/* ============================================================================
 * gif_wallpaper.c — NFC/APP 触发的 GIF 独立全屏展示层
 *
 * 行为: GIF 作为独立动态壁纸层显示, 默认隐藏底图/时间/日期/顶部状态栏等 UI;
 *       长按 GIF 层可切换 UI 显示/隐藏; GIF 素材端预处理为 360x360, 固件不实时缩放。
 *
 * 为什么不用 video_player 那套"裸 LCD blit":
 *   视频解码后直接 lcd_blit_rgb565 会覆盖 LVGL 状态栏/控件, 必须自己算安全区,
 *   且动画节奏靠任务 vTaskDelay 控时。GIF 走 LVGL 自带的 lv_gif 部件
 *   (内部是 Larry Bank 的 AnimatedGIF 解码器), 由 LVGL 定时器驱动逐帧解码,
 *   表现就是一个普通的 LVGL 图片对象 —— 层级、缩放、锁屏刷新都由 LVGL 托管。
 *
 * 为什么整文件读进 PSRAM 再交给解码器:
 *   AnimatedGIF 的 GIF_openRAM() 要求数据整体可随机访问(帧间要回退重定位),
 *   而 SD 卡 SPI 每次 fseek/fread 都有毫秒级开销, 逐帧 I/O 会拖垮帧率。
 *   8MB PSRAM 下 3MB 的 GIF 上限是安全的。
 *
 * 内存账本(以 360x360 为例):
 *   GIF 原始文件  ~ 200KB ~ 3MB   (PSRAM)
 *   解码帧缓冲    360*360*(4+1) = 648KB (lv_malloc → PSRAM, ARGB8888 保留透明)
 *   总计远低于 PSRAM 容量, 但必须避开内部 RAM(内部仅 ~245KB 且要留给 DMA/BLE)。
 * ==========================================================================*/

#include "gif_wallpaper.h"

#include "lvgl.h"
#include "esp_lvgl_port.h"
#include "gui_guider.h"
#include "gpio.h"       /* LCD_WID, LCD_HIGH */
#include "fatfs.h"      /* fatfs_lock/unlock (SD 卡互斥) */
#include "power.h"      /* power_busy_lock/unlock */
#include "pages.h"      /* ui_status_bar_set_visible */

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "GIFWALL";

/* GIF 文件读入上限: AnimatedGIF 要求整体随机访问, 只能整文件缓存 */
#define GIF_MAX_FILE_BYTES   (3ULL * 1024 * 1024)
/* 画布边长上限: 解码帧缓冲 = w*h*(RGB565 2B + 1B), 480*480*3 ≈ 691KB */
#define GIF_MAX_CANVAS_EDGE  480
/* 拿 LVGL 锁的最长等待(ms): 拿不到就本次放弃, 绝不在 NFC 任务里死等 */
#define LVGL_LOCK_TIMEOUT_MS 300
/* 分块读大小: 每块读完后释放 fatfs_lock, 让图片解码/BLE/音频插入;
 * 3MB 的 GIF 不会再把整卷独占一次长事务 */
#define GIF_READ_CHUNK       (64 * 1024)

/* ---------------- 模块状态 (全部由 s_mux 保护) ---------------- */
static SemaphoreHandle_t s_mux  = NULL;
static lv_obj_t         *s_layer = NULL;   /* 独立 GIF 全屏展示层(黑底, 覆盖普通壁纸/UI) */
static lv_obj_t         *s_gif   = NULL;   /* 当前 lv_gif 对象 */
static uint8_t          *s_blob  = NULL;   /* GIF 原始文件数据(PSRAM) */
static lv_image_dsc_t    s_dsc;            /* 交给 lv_gif 的描述符(静态, 引用 s_blob) */
static char              s_path[64];       /* 当前文件路径, 用于"重复刷卡同一文件"判定 */
static bool              s_ui_visible = false;  /* GIF 模式下时间/日期/状态栏等 UI 是否显示 */
static bool              s_root_long_cb_added = false; /* 主屏 root 是否已挂长按回调 */

/* ==========================================================================
 *  文件加载
 * ========================================================================*/

static esp_err_t load_gif_file(const char *path, uint8_t **out_blob, size_t *out_size)
{
    uint8_t *blob = NULL;

    fatfs_lock();
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        fatfs_unlock();
        ESP_LOGE(TAG, "打开失败: %s", path);
        return ESP_ERR_NOT_FOUND;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        fatfs_unlock();
        return ESP_FAIL;
    }
    long sz = ftell(f);
    rewind(f);
    if (sz <= 0) {
        fclose(f);
        fatfs_unlock();
        ESP_LOGE(TAG, "文件为空或长度异常: %s", path);
        return ESP_ERR_INVALID_SIZE;
    }
    if ((unsigned long long)sz > GIF_MAX_FILE_BYTES) {
        fclose(f);
        fatfs_unlock();
        ESP_LOGE(TAG, "GIF 过大: %ld 字节 (上限 %u): %s",
                 sz, (unsigned)GIF_MAX_FILE_BYTES, path);
        return ESP_ERR_INVALID_SIZE;
    }

    /* 优先 PSRAM: 内部 RAM 仅 ~245KB, 一个 200KB 的 GIF 就能把 DMA/BLE 挤爆 */
    blob = (uint8_t *)heap_caps_malloc((size_t)sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (blob == NULL) {
        blob = (uint8_t *)malloc((size_t)sz);
    }
    if (blob == NULL) {
        fclose(f);
        fatfs_unlock();
        ESP_LOGE(TAG, "GIF 缓冲分配失败: %ld 字节", sz);
        return ESP_ERR_NO_MEM;
    }
    fatfs_unlock();

    /* 分块读取: 原实现一次 fread(≤3MB) 全程持 fatfs_lock, 慢卡上会独占卷
     * 数十~数百 ms(期间相册解码、BLE 写卡、音频读全被卡住)。这里每块最多
     * GIF_READ_CHUNK, 块间放锁。放锁期间若 SD 监控发起卸载, 因本文件仍打开,
     * unmount 会失败并保留挂载(见 fatfs.c 的 sd_monitor 处理), 下一次 fread
     * 若失败则按"读取不完整"返回。 */
    size_t rd = 0;
    while (rd < (size_t)sz) {
        size_t chunk = (size_t)sz - rd;
        if (chunk > GIF_READ_CHUNK) {
            chunk = GIF_READ_CHUNK;
        }
        fatfs_lock();
        size_t n = fread(blob + rd, 1, chunk, f);
        fatfs_unlock();
        if (n != chunk) {
            break;
        }
        rd += n;
    }

    fatfs_lock();
    fclose(f);
    fatfs_unlock();

    if (rd != (size_t)sz) {
        heap_caps_free(blob);
        ESP_LOGE(TAG, "读取不完整: %u/%ld 字节: %s", (unsigned)rd, sz, path);
        return ESP_FAIL;
    }

    *out_blob = blob;
    *out_size = (size_t)sz;
    return ESP_OK;
}

/* 直接解析 GIF 头部拿画布尺寸(逻辑屏幕描述符: 偏移6=宽LE, 偏移8=高LE)。
 * 在分配帧缓冲之前先做尺寸准入, 避免为一个 1000x1000 的图白花几 MB。 */
static bool gif_canvas_size(const uint8_t *d, size_t n, int *w, int *h)
{
    if (n < 10 || d == NULL) return false;
    if (memcmp(d, "GIF8", 4) != 0) return false;
    if (d[4] != '7' && d[4] != '9') return false;
    if (d[5] != 'a' && d[5] != 'A') return false;

    *w = (int)d[6] | ((int)d[7] << 8);
    *h = (int)d[8] | ((int)d[9] << 8);
    return (*w > 0 && *h > 0);
}

/* ==========================================================================
 *  展示层 / UI / 适配
 * ========================================================================*/

static void apply_gif_ui_visibility(bool visible)
{
    s_ui_visible = visible;

    /* GIF 是独立展示层: 底图永远隐藏, 长按只切换时间/日期/顶部状态栏这类 UI 叠加显示。 */
    if (guider_ui.image_img_1) lv_obj_add_flag(guider_ui.image_img_1, LV_OBJ_FLAG_HIDDEN);
    ui_status_bar_set_visible(visible);

    if (guider_ui.image_time) {
        if (visible) {
            lv_obj_remove_flag(guider_ui.image_time, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(guider_ui.image_time);   /* 显示 UI 时压到 GIF 层之上 */
        } else {
            lv_obj_add_flag(guider_ui.image_time, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (guider_ui.image_data) {
        if (visible) {
            lv_obj_remove_flag(guider_ui.image_data, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(guider_ui.image_data);   /* 显示 UI 时压到 GIF 层之上 */
        } else {
            lv_obj_add_flag(guider_ui.image_data, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void restore_normal_ui(void)
{
    if (guider_ui.image_img_1) lv_obj_remove_flag(guider_ui.image_img_1, LV_OBJ_FLAG_HIDDEN);
    if (guider_ui.image_time)  lv_obj_remove_flag(guider_ui.image_time, LV_OBJ_FLAG_HIDDEN);
    if (guider_ui.image_data)  lv_obj_remove_flag(guider_ui.image_data, LV_OBJ_FLAG_HIDDEN);
    ui_status_bar_set_visible(true);
    s_ui_visible = false;
}

static void gif_layer_long_press_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code != LV_EVENT_LONG_PRESSED) return;
    if (s_layer == NULL && s_gif == NULL) return;

    apply_gif_ui_visibility(!s_ui_visible);
    if (!s_ui_visible && s_layer) lv_obj_move_foreground(s_layer);  /* 纯 GIF 模式把展示层压回最前 */
    ESP_LOGI(TAG, "GIF 长按: UI -> %s", s_ui_visible ? "显示" : "隐藏");
}

/* ==========================================================================
 *  启停 (调用方已持有 s_mux)
 * ========================================================================*/

/* 返回值: true=已完整拆卸(调用方可继续复用 s_blob/s_gif 槽位);
 *         false=拿不到 LVGL 锁, 状态原样保留(对象还在引用 s_blob, 绝不能此时释放)。 */
static bool stop_locked(void)
{
    if (s_layer != NULL || s_gif != NULL) {
        if (!lvgl_port_lock(LVGL_LOCK_TIMEOUT_MS)) {
            ESP_LOGW(TAG, "拿不到 LVGL 锁, 本次不拆除(避免释放仍在被引用的缓冲)");
            return false;
        }
        if (s_layer != NULL) {
            lv_obj_delete(s_layer);       /* 会递归删除 s_gif, 析构里 GIF_close + 释放帧缓冲 */
        } else if (s_gif != NULL) {
            lv_obj_delete(s_gif);
        }
        restore_normal_ui();
        lvgl_port_unlock();
        s_layer = NULL;
        s_gif = NULL;
    }

    if (s_blob != NULL) {
        heap_caps_free(s_blob);
        s_blob = NULL;
    }
    memset(&s_dsc, 0, sizeof(s_dsc));        /* magic 归零, 防止被误判为有效图源 */
    s_path[0] = '\0';

    power_busy_unlock();                     /* 与 show 里的 lock 配对 */
    return true;
}

/* ==========================================================================
 *  对外 API
 * ========================================================================*/

void gif_wallpaper_init(void)
{
    if (s_mux == NULL) {
        s_mux = xSemaphoreCreateMutex();
    }
    memset(&s_dsc, 0, sizeof(s_dsc));
}

bool gif_wallpaper_is_active(void)
{
    return (s_gif != NULL);
}

bool gif_wallpaper_is_gif_name(const char *filename)
{
    if (filename == NULL || filename[0] == '\0') return false;
    const char *dot = strrchr(filename, '.');
    if (dot == NULL) return false;
    return (strcasecmp(dot, ".gif") == 0);
}

esp_err_t gif_wallpaper_show(const char *path)
{
    if (path == NULL || path[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_mux == NULL) {
        ESP_LOGE(TAG, "未初始化: 请先调用 gif_wallpaper_init()");
        return ESP_ERR_INVALID_STATE;
    }

    /* 快路径: 同一文件已在显示时直接重启播放, 不必先把 ≤3MB 读进 PSRAM 再
     * 比对路径(重复刷卡/重复触发是常态)。这里只做一次短持锁与路径比较。 */
    if (xSemaphoreTake(s_mux, pdMS_TO_TICKS(3000)) != pdTRUE) {
        ESP_LOGE(TAG, "拿不到模块锁, 放弃本次加载");
        return ESP_ERR_TIMEOUT;
    }
    if (s_gif != NULL && strncmp(s_path, path, sizeof(s_path) - 1) == 0) {
        if (lvgl_port_lock(LVGL_LOCK_TIMEOUT_MS)) {
            apply_gif_ui_visibility(false);      /* 重刷同一 GIF: 回到沉浸隐藏 UI */
            if (s_layer) lv_obj_move_foreground(s_layer);
            lv_gif_restart(s_gif);
            lvgl_port_unlock();
        }
        xSemaphoreGive(s_mux);
        return ESP_OK;
    }
    xSemaphoreGive(s_mux);

    /* 加载文件(耗时)放在锁外: 避免刷同一张卡时后面的调用干等几百毫秒 */
    uint8_t *blob = NULL;
    size_t   size = 0;
    esp_err_t err = load_gif_file(path, &blob, &size);
    if (err != ESP_OK) {
        return err;
    }

    if (xSemaphoreTake(s_mux, pdMS_TO_TICKS(3000)) != pdTRUE) {
        heap_caps_free(blob);
        ESP_LOGE(TAG, "拿不到模块锁, 放弃本次加载");
        return ESP_ERR_TIMEOUT;
    }

    /* 复核: 等锁/读文件的期间可能已有别的调用把同一文件显示出来了 */
    if (s_gif != NULL && strncmp(s_path, path, sizeof(s_path) - 1) == 0) {
        heap_caps_free(blob);
        if (lvgl_port_lock(LVGL_LOCK_TIMEOUT_MS)) {
            apply_gif_ui_visibility(false);      /* 重刷同一 GIF: 回到沉浸隐藏 UI */
            if (s_layer) lv_obj_move_foreground(s_layer);
            lv_gif_restart(s_gif);
            lvgl_port_unlock();
        }
        xSemaphoreGive(s_mux);
        return ESP_OK;
    }

    /* 切换: 先停旧的(内部会删对象 + 释放旧 blob)。
     * 若拿不到 LVGL 锁, 旧对象仍在引用旧缓冲, 此刻绝不能覆盖状态 —— 直接放弃本次。 */
    if (s_gif != NULL || s_blob != NULL) {
        if (!stop_locked()) {
            heap_caps_free(blob);
            xSemaphoreGive(s_mux);
            return ESP_ERR_TIMEOUT;
        }
    }

    int w = 0, h = 0;
    if (!gif_canvas_size(blob, size, &w, &h)) {
        heap_caps_free(blob);
        xSemaphoreGive(s_mux);
        ESP_LOGE(TAG, "不是合法的 GIF 文件头: %s", path);
        return ESP_ERR_INVALID_ARG;
    }
    if (w > GIF_MAX_CANVAS_EDGE || h > GIF_MAX_CANVAS_EDGE) {
        heap_caps_free(blob);
        xSemaphoreGive(s_mux);
        ESP_LOGE(TAG, "画布过大 %dx%d (上限 %dx%d): %s",
                 w, h, GIF_MAX_CANVAS_EDGE, GIF_MAX_CANVAS_EDGE, path);
        return ESP_ERR_INVALID_SIZE;
    }

    /* 构造交给 lv_gif 的描述符。注意: 必须是静态/常驻内存 —— lv_gif 会长期持有
     * 这个指针, 且 lv_image_src_get_type() 靠 header.magic 判定"变量型图源"。 */
    memset(&s_dsc, 0, sizeof(s_dsc));
    s_dsc.header.magic    = LV_IMAGE_HEADER_MAGIC;
    s_dsc.header.cf       = LV_COLOR_FORMAT_UNKNOWN;  /* 由 lv_gif 内部按 GIF 数据解释 */
    s_dsc.header.w        = (uint32_t)w;
    s_dsc.header.h        = (uint32_t)h;
    s_dsc.data            = blob;
    s_dsc.data_size       = (uint32_t)size;

    if (guider_ui.image == NULL || guider_ui.image_img_1 == NULL) {
        heap_caps_free(blob);
        memset(&s_dsc, 0, sizeof(s_dsc));
        xSemaphoreGive(s_mux);
        ESP_LOGE(TAG, "主屏尚未创建, 无法显示 GIF");
        return ESP_ERR_INVALID_STATE;
    }

    if (!lvgl_port_lock(LVGL_LOCK_TIMEOUT_MS)) {
        heap_caps_free(blob);
        memset(&s_dsc, 0, sizeof(s_dsc));
        xSemaphoreGive(s_mux);
        ESP_LOGE(TAG, "拿不到 LVGL 锁, 放弃显示: %s", path);
        return ESP_ERR_TIMEOUT;
    }

    if (!s_root_long_cb_added) {
        lv_obj_add_flag(guider_ui.image, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(guider_ui.image, gif_layer_long_press_cb, LV_EVENT_LONG_PRESSED, NULL);
        s_root_long_cb_added = true;
    }

    lv_obj_t *layer = lv_obj_create(guider_ui.image);
    if (layer == NULL) {
        lvgl_port_unlock();
        heap_caps_free(blob);
        memset(&s_dsc, 0, sizeof(s_dsc));
        xSemaphoreGive(s_mux);
        return ESP_ERR_NO_MEM;
    }
    lv_obj_set_pos(layer, 0, 0);
    lv_obj_set_size(layer, LCD_WID, LCD_HIGH);
    lv_obj_set_style_bg_color(layer, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(layer, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(layer, 0, 0);
    lv_obj_set_style_radius(layer, 0, 0);
    lv_obj_set_style_pad_all(layer, 0, 0);
    lv_obj_remove_flag(layer, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(layer, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(layer, gif_layer_long_press_cb, LV_EVENT_LONG_PRESSED, NULL);

    lv_obj_t *obj = lv_gif_create(layer);
    if (obj == NULL) {
        lv_obj_delete(layer);
        lvgl_port_unlock();
        heap_caps_free(blob);
        memset(&s_dsc, 0, sizeof(s_dsc));
        xSemaphoreGive(s_mux);
        return ESP_ERR_NO_MEM;
    }
    lv_obj_add_flag(obj, LV_OBJ_FLAG_CLICKABLE);       /* 长按 GIF 本体也能切换 UI */
    lv_obj_add_event_cb(obj, gif_layer_long_press_cb, LV_EVENT_LONG_PRESSED, NULL);
    /* 固件不再做实时缩放: GIF 素材请用 convert_gif_360.py 预处理成 360x360。
     * 实时缩放(尤其 ARGB8888 + alpha + 2x)会拖慢逐帧刷新, 导致播放一卡一卡。 */
    lv_obj_set_size(obj, w, h);
    lv_image_set_scale(obj, LV_SCALE_NONE);
    lv_image_set_antialias(obj, false);
    lv_obj_center(obj);
    /* 保留默认 ARGB8888: GIF 透明像素需要 alpha 通道; 透明区域显示独立展示层黑底。 */
    lv_gif_set_color_format(obj, LV_COLOR_FORMAT_ARGB8888);
    lv_obj_set_style_bg_opa(obj, LV_OPA_TRANSP, 0);
    lv_gif_set_src(obj, &s_dsc);

    if (!lv_gif_is_loaded(obj)) {
        /* 删除必须仍在锁内: lv_obj_delete 会走 lv_gif 析构并触碰 LVGL 对象树 */
        lv_obj_delete(layer);
        lvgl_port_unlock();
        heap_caps_free(blob);
        memset(&s_dsc, 0, sizeof(s_dsc));
        xSemaphoreGive(s_mux);
        ESP_LOGE(TAG, "GIF 解码器打开失败(文件损坏或非 GIF): %s", path);
        return ESP_FAIL;
    }

    apply_gif_ui_visibility(false);       /* 独立显示: 默认隐藏底图/时间/日期 */
    lv_obj_move_foreground(layer);
    lvgl_port_unlock();

    s_blob  = blob;
    s_layer = layer;
    s_gif   = obj;
    snprintf(s_path, sizeof(s_path), "%s", path);

    /* 播放期间禁止闲置自动深睡; 锁自带 10 分钟僵死保护, 循环 GIF 也不会锁死 */
    power_busy_lock();

    ESP_LOGI(TAG, "GIF 独立展示已显示: %s (%dx%d, scale=none, %u 字节, 长按切换UI)",
             path, w, h, (unsigned)size);
    xSemaphoreGive(s_mux);
    return ESP_OK;
}

void gif_wallpaper_stop(void)
{
    if (s_mux == NULL) return;
    if (xSemaphoreTake(s_mux, pdMS_TO_TICKS(2000)) != pdTRUE) {
        ESP_LOGW(TAG, "stop 拿不到模块锁, 跳过");
        return;
    }
    if (s_layer == NULL && s_gif == NULL && s_blob == NULL) {
        xSemaphoreGive(s_mux);
        return;
    }
    if (stop_locked()) {
        ESP_LOGI(TAG, "GIF 动态壁纸已停止");
    }
    xSemaphoreGive(s_mux);
}
