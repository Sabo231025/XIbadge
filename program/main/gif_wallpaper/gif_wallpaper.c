/* ============================================================================
 * gif_wallpaper.c — NFC/APP 触发的 GIF 独立全屏展示层
 *
 * 行为: GIF 作为独立动态壁纸层显示, 默认隐藏底图/时间/日期/顶部状态栏等 UI;
 *       长按 GIF 层可切换 UI 显示/隐藏; GIF 素材端预处理为 360x360, 固件不实时缩放。
 *
 * 为什么不再用 lv_gif(走 LVGL 定时器解码 + LVGL 绘制):
 *   音频播放任务钉在核1且优先级 8, MP3 解码+供数几乎占满核1(实测单次供数
 *   解码 15ms + 写 7ms, 每 23ms 一轮)。LVGL 任务同核同优先级 4, 只能抢到
 *   个位数百分比的 CPU: 叠加音频时 GIF 渲染被拉长到 1~2.6s/帧(≈0.5fps),
 *   而此时音频本身是正常的 —— 瓶颈纯粹是"GIF 解码+软件绘制也在核1"。
 *
 * 现方案: 解码与呈现都脱离 LVGL
 *   - 独立任务钉在核1、优先级 3(低于音频 8 与 LVGL 4), 用 AnimatedGIF 直接
 *     解码出 RGB565 整帧(PSRAM); 音频任务随时可抢占它, GIF 只吃剩下的 CPU;
 *   - 通过 lcd_blit_rgb565() 把中心区域直接刷到面板(与 LVGL flush 由同一把
 *     LVGL 锁 + DMA 完成信号量串行, 互不踩踏);
 *   - LVGL 只负责一次性的全屏黑底、UI 显隐与长按交互, 播放期间零刷新。
 *   这样音频供数节奏不受影响, GIF 也不再被 LVGL 的整帧重绘卡住。
 *
 * 为什么整文件读进 PSRAM 再交给解码器:
 *   AnimatedGIF 的 GIF_openRAM() 要求数据整体可随机访问(帧间要回退重定位),
 *   而 SD 卡 SPI 每次 fseek/fread 都有毫秒级开销, 逐帧 I/O 会拖垮帧率。
 *   8MB PSRAM 下 3MB 的 GIF 上限是安全的。
 *
 * 内存账本(以 360x360 为例):
 *   GIF 原始文件  ~ 200KB ~ 3MB        (PSRAM)
 *   解码状态机     sizeof(GIFIMAGE)≈23KB (PSRAM, 与旧 lv_gif 一致)
 *   解码帧缓冲    w*h*(2+1) = 97KB@180x180 (PSRAM, ARGB8888 时为 4+1 倍)
 *   总计远低于 PSRAM 容量, 但必须避开内部 RAM(内部仅 ~44KB 且要留给 DMA/BLE)。
 * ==========================================================================*/

#include "gif_wallpaper.h"

#include "lvgl.h"
#include "esp_lvgl_port.h"
#include "gui_guider.h"
#include "gpio.h"       /* LCD_WID, LCD_HIGH */
#include "fatfs.h"      /* fatfs_lock/unlock (SD 卡互斥) */
#include "pages.h"      /* ui_status_bar_set_visible */
#include "lcd.h"        /* lcd_blit_rgb565 */

#include "libs/gif/AnimatedGIF/src/AnimatedGIF.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "GIFWALL";

/* 内部 RAM 占用追踪: 与 AUDIO 的 [HEAP] 行配套, 区分"换图"与"播音频"各吃掉多少 */
static void gif_heap_dbg(const char *stage)
{
    ESP_LOGI(TAG, "[HEAP] %s: 内部空闲=%uB 最大块=%uB PSRAM空闲=%uKB",
             stage,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
}

/* GIF 文件读入上限: AnimatedGIF 要求整体随机访问, 只能整文件缓存 */
#define GIF_MAX_FILE_BYTES   (3ULL * 1024 * 1024)
/* 画布边长上限: 解码帧缓冲 = w*h*(RGB565 2B + 1B), 480*480*3 ≈ 691KB */
#define GIF_MAX_CANVAS_EDGE  480
/* 拿 LVGL 锁的最长等待(ms): 切图/停止会触发一次整屏重绘(含圆角遮罩),
 * 实测可超过 300ms; 拿不到就本次放弃, 绝不在 NFC 任务里死等 */
#define LVGL_LOCK_TIMEOUT_MS 800
/* 分块读大小: 每块读完后释放 fatfs_lock, 让图片解码/BLE/音频插入;
 * 3MB 的 GIF 不会再把整卷独占一次长事务 */
#define GIF_READ_CHUNK       (64 * 1024)
/* 解码任务: 钉核1、优先级 3(低于音频 8、也低于 LVGL 4)。
 * 音频任务永远能抢占它, 所以 MP3 解码/供数不会被 GIF 拖慢; GIF 只吃音频吃剩的
 * CPU。放核0 实测会与核1的 MP3 解码互抢 PSRAM/flash 带宽(MP3 单块解码 15→27ms,
 * 供数从 84 次/2s 掉到 70 次/2s, 已经跟不上实时)。 */
#define GIF_TASK_CORE        1
#define GIF_TASK_PRIO        3
#define GIF_TASK_STACK       6144
/* Turbo 解码缓冲区布局(注意不是 LZW_BUF_SIZE_TURBO):
 *   [0, w*h)                      解压后的整帧像素
 *   [w*h+256, +4096*4)            pSymbols: 每个码 32bit 偏移
 *   [... , +4096*2)               pLengths: 每个码 16bit 长度
 * 180x180 的图需要 32400+24832 ≈ 57KB; 只按 LZW_BUF_SIZE_TURBO(≈18KB) 分配会
 * 越界写坏堆(实测触发 tlsf assert: block_size(block) >= *size)。 */
#define GIF_TURBO_EXTRA_BYTES (256 + 4096 * 4 + 4096 * 2 + 256)

/* ---------------- 模块状态 (全部由 s_mux 保护) ---------------- */
static SemaphoreHandle_t s_mux  = NULL;
static lv_obj_t         *s_layer = NULL;   /* 独立 GIF 全屏展示层(黑底, 覆盖普通壁纸/UI) */
static uint8_t          *s_blob  = NULL;   /* GIF 原始文件数据(PSRAM) */
static GIFIMAGE         *s_dec   = NULL;   /* AnimatedGIF 解码状态机(PSRAM) */
static uint8_t          *s_turbo = NULL;   /* Turbo 模式的扩展 LZW 缓冲(PSRAM, 解码提速) */
static uint8_t          *s_canvas = NULL;  /* 解码画布: [w*h 索引平面][w*h*2 RGB565 平面] */
static TaskHandle_t      s_task  = NULL;   /* 解码+刷屏任务(核1) */
static volatile bool     s_playing = false;
static int               s_gw = 0, s_gh = 0, s_gx = 0, s_gy = 0;  /* GIF 显示区 */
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

    /* 圆形主屏开了 radius+clip_corner: 只要屏幕有子对象重绘, LVGL 就会为每条
     * 刷新条建一个 ARGB8888 子层 + 圆角遮罩再混合(实测每条 +2.4ms, 每帧约 10 条)。
     * 面板本身就是圆形、展示层又是不透明全屏黑底, 圆角遮罩在视觉上没有区别,
     * 因此隐藏 UI 时关掉, 恢复 UI 时再打开。 */
    if (guider_ui.image) {
        lv_obj_set_style_clip_corner(guider_ui.image, visible, 0);
    }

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
            lv_obj_move_foreground(guider_ui.image_data);
        } else {
            lv_obj_add_flag(guider_ui.image_data, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

/* 恢复普通 UI(LVGL 侧)。GIF 区域的像素由壁纸图重绘覆盖, 这里补一次整屏无效化,
 * 避免停止后中心区还留着最后一帧 GIF。 */
static void restore_normal_ui(void)
{
    if (guider_ui.image) {
        lv_obj_set_style_clip_corner(guider_ui.image, true, 0);
        lv_obj_invalidate(guider_ui.image);
    }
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
    if (s_layer == NULL) return;

    apply_gif_ui_visibility(!s_ui_visible);
    if (!s_ui_visible && s_layer) lv_obj_move_foreground(s_layer);  /* 纯 GIF 模式把展示层压回最前 */
    ESP_LOGI(TAG, "GIF 长按: UI -> %s", s_ui_visible ? "显示" : "隐藏");
}

/* ==========================================================================
 *  解码 + 直刷(独立任务, 钉核1; 不持 LVGL 锁, blit 内部自己串行)
 * ========================================================================*/

/* Turbo 模式的行回调 —— 必须注册, 否则画面全黑:
 * AnimatedGIF 的 DecodeLZWTurbo() 只在 `pfnDraw != NULL` 时才执行 cooked 输出
 * (它把每行转换结果写进 turbo 缓冲尾部, 再回调 pfnDraw; 不提供回调就只留下
 * 索引平面, 成品 RGB565 平面保持全 0)。普通模式 DecodeLZW() 则会自己写成品
 * 平面, 所以旧 lv_gif(不传回调、也不开 Turbo)是正常的。
 *
 * Turbo 下每行 cooked 结果在 turbo 缓冲的临时行里, 透明像素(无 disposal)不会
 * 被写入该临时行, 直接整行拷贝会带上上一行的残留。因此这里不信临时行, 而是
 * 从画布索引平面取"已按 GIF 语义合并好"的索引, 再按当前调色板写成 RGB565 ——
 * 索引平面由 DrawCooked() 维护, 透明/背景/交错都已处理正确。 */
static void gif_draw_line_cb(GIFDRAW *d)
{
    if (s_canvas == NULL || s_dec == NULL || s_dec->pTurboBuffer == NULL) {
        return;   /* 普通模式: 成品平面已由解码器直接写好, 无需处理 */
    }
    if (d == NULL || d->pPalette == NULL) return;

    int y = d->iY + d->y;
    if (y < 0 || y >= s_gh) return;

    int x = d->iX;
    int n = d->iWidth;
    if (x < 0) { n += x; x = 0; }
    if (x >= s_gw || n <= 0) return;
    if (x + n > s_gw) n = s_gw - x;

    const uint8_t *idx = s_canvas + (size_t)y * (size_t)s_gw + (size_t)x;
    uint16_t *out = (uint16_t *)(s_canvas + (size_t)s_gw * (size_t)s_gh)
                  + (size_t)y * (size_t)s_gw + (size_t)x;
    for (int i = 0; i < n; i++) {
        out[i] = d->pPalette[idx[i]];
    }
}

static void gif_decode_blit_task(void *arg)
{
    (void)arg;

    /* 画布布局由 AnimatedGIF 的 cooked 模式决定:
     *   [0 .. w*h)          8bit 调色板索引平面(解码中间结果)
     *   [w*h .. w*h*3)      RGB565 成品平面(可直接送屏) */
    const uint8_t *rgb_plane = s_canvas + (size_t)s_gw * (size_t)s_gh;
    int delay_ms = 100;

    while (s_playing) {
        /* UI 叠加显示时暂停推送: 时间/日期压在中心区, 继续 blit 会把文字盖掉。
         * 面板保留最后一帧, 不闪不抖。 */
        if (s_ui_visible) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        int64_t t0 = esp_timer_get_time();
        int next_delay = 0;
        /* 返回值只表示"后面还有没有帧"; 到文件尾时解码器会自动 seek 回 0,
         * 所以这里不需要据此退出。 */
        (void)GIF_playFrame(s_dec, &next_delay, NULL);
        if (next_delay > 0) delay_ms = next_delay;

        if (!s_playing || s_ui_visible) continue;

        lcd_blit_rgb565(s_gx, s_gy, s_gw, s_gh, (const uint16_t *)rgb_plane);

        int wait_ms = delay_ms - (int)((esp_timer_get_time() - t0) / 1000);
        if (wait_ms < 2) wait_ms = 2;
        vTaskDelay(pdMS_TO_TICKS(wait_ms));
    }

    s_task = NULL;
    vTaskDelete(NULL);
}

/* ==========================================================================
 *  启停 (调用方已持有 s_mux)
 * ========================================================================*/

/* 停止解码任务: 置标志后最多等 500ms(任务可能正卡在 blit 的 LVGL 锁等待上)。
 * 返回时任务已退出, 可以安全释放 s_dec/s_canvas。 */
static void stop_decode_task(void)
{
    if (s_task == NULL) return;
    s_playing = false;
    for (int i = 0; i < 50 && s_task != NULL; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (s_task != NULL) {
        ESP_LOGW(TAG, "解码任务未在 500ms 内退出(bilt 锁等待中), 强制删除");
        vTaskDelete(s_task);
        s_task = NULL;
    }
}

/* 返回值: true=已完整拆卸(调用方可继续复用 s_blob/s_layer 槽位);
 *         false=拿不到 LVGL 锁, 状态原样保留(对象还在引用 s_blob, 绝不能此时释放)。 */
static bool stop_locked(void)
{
    /* 先拿 LVGL 锁再停解码任务: 顺序反过来会出现"任务已停、层还在"的黑屏 ——
     * 解码任务停掉后不会再刷帧, 黑色全屏层就永久留在最上面。拿不到锁就原样保留
     * (解码任务继续出帧, 画面不会黑), 由调用方重试。 */
    if (s_layer != NULL && !lvgl_port_lock(LVGL_LOCK_TIMEOUT_MS)) {
        ESP_LOGW(TAG, "拿不到 LVGL 锁, 本次不拆除(GIF 继续播放, 不制造黑屏)");
        return false;
    }

    /* 持锁期间解码任务的 blit 会拿锁超时并返回, 之后看到 s_playing=false 退出,
     * 因此不会再往面板写最后一帧。 */
    stop_decode_task();

    if (s_layer != NULL) {
        lv_obj_delete(s_layer);
        restore_normal_ui();
        lvgl_port_unlock();
        s_layer = NULL;
    }

    if (s_dec != NULL) {
        GIF_close(s_dec);
        heap_caps_free(s_dec);
        s_dec = NULL;
    }
    if (s_canvas != NULL) {
        heap_caps_free(s_canvas);
        s_canvas = NULL;
    }
    if (s_turbo != NULL) {
        heap_caps_free(s_turbo);
        s_turbo = NULL;
    }
    if (s_blob != NULL) {
        heap_caps_free(s_blob);
        s_blob = NULL;
    }
    s_path[0] = '\0';
    s_gw = s_gh = s_gx = s_gy = 0;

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
}

bool gif_wallpaper_is_active(void)
{
    return (s_layer != NULL);
}

bool gif_wallpaper_is_gif_name(const char *filename)
{
    if (filename == NULL || filename[0] == '\0') return false;
    const char *dot = strrchr(filename, '.');
    if (dot == NULL) return false;
    return (strcasecmp(dot, ".gif") == 0);
}

/* 已在显示同一文件: 回到沉浸模式并确保展示层在最前, 不重读文件 */
static void resume_same_locked(void)
{
    if (lvgl_port_lock(LVGL_LOCK_TIMEOUT_MS)) {
        apply_gif_ui_visibility(false);
        if (s_layer) lv_obj_move_foreground(s_layer);
        lvgl_port_unlock();
    }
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

    /* 快路径: 同一文件已在显示时直接恢复沉浸, 不必先把 ≤3MB 读进 PSRAM 再
     * 比对路径(重复刷卡/重复触发是常态)。 */
    if (xSemaphoreTake(s_mux, pdMS_TO_TICKS(3000)) != pdTRUE) {
        ESP_LOGE(TAG, "拿不到模块锁, 放弃本次加载");
        return ESP_ERR_TIMEOUT;
    }
    if (s_layer != NULL && strncmp(s_path, path, sizeof(s_path) - 1) == 0) {
        resume_same_locked();
        xSemaphoreGive(s_mux);
        return ESP_OK;
    }
    xSemaphoreGive(s_mux);

    /* 加载文件(耗时)放在锁外: 避免刷同一张卡时后面的调用干等几百毫秒 */
    gif_heap_dbg("gif 进入");
    uint8_t *blob = NULL;
    size_t   size = 0;
    esp_err_t err = load_gif_file(path, &blob, &size);
    if (err != ESP_OK) {
        return err;
    }
    gif_heap_dbg("gif 文件已读入 PSRAM");

    if (xSemaphoreTake(s_mux, pdMS_TO_TICKS(3000)) != pdTRUE) {
        heap_caps_free(blob);
        ESP_LOGE(TAG, "拿不到模块锁, 放弃本次加载");
        return ESP_ERR_TIMEOUT;
    }

    /* 复核: 等锁/读文件的期间可能已有别的调用把同一文件显示出来了 */
    if (s_layer != NULL && strncmp(s_path, path, sizeof(s_path) - 1) == 0) {
        heap_caps_free(blob);
        resume_same_locked();
        xSemaphoreGive(s_mux);
        return ESP_OK;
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

    if (guider_ui.image == NULL || guider_ui.image_img_1 == NULL) {
        heap_caps_free(blob);
        xSemaphoreGive(s_mux);
        ESP_LOGE(TAG, "主屏尚未创建, 无法显示 GIF");
        return ESP_ERR_INVALID_STATE;
    }

    /* 解码状态机 + 画布: 都放 PSRAM(内部 RAM 只剩 ~44KB, 不能占)。
     * 画布布局见解码任务里的说明: 索引平面 + RGB565 平面, 共 w*h*3 字节。 */
    GIFIMAGE *dec = (GIFIMAGE *)heap_caps_malloc(sizeof(GIFIMAGE),
                                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t *canvas = (uint8_t *)heap_caps_malloc((size_t)w * (size_t)h * 3,
                                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    /* Turbo 模式的扩展 LZW 缓冲: 让解码器一次处理更大的数据块(AnimatedGIF 文档
     * 称可快数倍), 单帧解码从 ~15ms 降到个位数毫秒, 同时减少对 PSRAM/flash 的
     * 占用时间 —— 这对与核1音频抢带宽的改善同样重要。分配失败则退回普通模式。 */
    uint8_t *turbo = (uint8_t *)heap_caps_malloc((size_t)w * (size_t)h + GIF_TURBO_EXTRA_BYTES,
                                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (dec == NULL || canvas == NULL) {
        if (dec) heap_caps_free(dec);
        if (canvas) heap_caps_free(canvas);
        if (turbo) heap_caps_free(turbo);
        heap_caps_free(blob);
        xSemaphoreGive(s_mux);
        ESP_LOGE(TAG, "解码器/画布分配失败: %dx%d", w, h);
        return ESP_ERR_NO_MEM;
    }
    memset(dec, 0, sizeof(*dec));
    /* 清零: GIF 的透明像素不写入画布, 首帧若不清零会露出 PSRAM 随机内容 */
    memset(canvas, 0, (size_t)w * (size_t)h * 3);

    GIF_begin(dec, GIF_PALETTE_RGB565_LE);
    /* 回调只在 Turbo 路径下需要: 普通模式下库自己在成品平面上写好每一行,
     * 若此时仍注册回调, 库会改成"每行写给回调"(成品平面只留一行临时数据),
     * 反而拿不到完整帧。所以 turbo 分配失败时明确退回无回调模式。 */
    if (GIF_openRAM(dec, blob, (int)size, turbo ? gif_draw_line_cb : NULL) == 0) {
        heap_caps_free(dec);
        heap_caps_free(canvas);
        if (turbo) heap_caps_free(turbo);
        heap_caps_free(blob);
        xSemaphoreGive(s_mux);
        ESP_LOGE(TAG, "GIF 解码器打开失败(文件损坏或非 GIF): %s", path);
        return ESP_FAIL;
    }
    dec->pFrameBuffer = canvas;
    dec->ucDrawType = GIF_DRAW_COOKED;   /* 直接产出 RGB565; Turbo 下由行回调落盘 */
    if (turbo) dec->pTurboBuffer = turbo; /* 非空即启用 Turbo 解码路径 */

    int cw = GIF_getCanvasWidth(dec);
    int ch = GIF_getCanvasHeight(dec);
    if (cw <= 0 || ch <= 0 || cw > GIF_MAX_CANVAS_EDGE || ch > GIF_MAX_CANVAS_EDGE) {
        GIF_close(dec);
        heap_caps_free(dec);
        heap_caps_free(canvas);
        if (turbo) heap_caps_free(turbo);
        heap_caps_free(blob);
        xSemaphoreGive(s_mux);
        ESP_LOGE(TAG, "画布尺寸异常 %dx%d: %s", cw, ch, path);
        return ESP_ERR_INVALID_SIZE;
    }

    /* 展示层只在第一次创建; 切换 GIF 时复用同一层。删除全屏黑层会让 LVGL 立刻
     * 整屏重绘壁纸(实测 600ms 纯 CPU, 与音频抢核时被拉长到数秒), 这段时间 LVGL
     * 一直持锁 —— 新 GIF 的 show 拿不到锁就返回超时, 画面停在全黑层上, 表现为
     * "切换/播放后黑屏很久不恢复"。复用层则完全不惊动 LVGL。 */
    if (s_layer == NULL) {
        if (!lvgl_port_lock(LVGL_LOCK_TIMEOUT_MS)) {
            GIF_close(dec);
            heap_caps_free(dec);
            heap_caps_free(canvas);
            if (turbo) heap_caps_free(turbo);
            heap_caps_free(blob);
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
            GIF_close(dec);
            heap_caps_free(dec);
            heap_caps_free(canvas);
            if (turbo) heap_caps_free(turbo);
            heap_caps_free(blob);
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

        apply_gif_ui_visibility(false);   /* 独立显示: 默认隐藏底图/时间/日期 */
        lv_obj_move_foreground(layer);
        s_layer = layer;
        lvgl_port_unlock();
    }

    /* 新解码器已经建好, 现在才拆旧的: 新文件解析/分配失败时旧 GIF 继续播, 不黑屏。
     * 只停任务 + 释放旧缓冲, 展示层保持不动(LVGL 无感知, 不触发重绘)。 */
    if (s_task != NULL || s_dec != NULL || s_canvas != NULL || s_blob != NULL) {
        stop_decode_task();
        /* 旧 GIF 区域先刷黑: 新旧尺寸不同时, 直接叠新帧会在四边留下上一张的残影 */
        if (s_canvas != NULL && s_gw > 0 && s_gh > 0) {
            uint16_t *plane = (uint16_t *)(s_canvas + (size_t)s_gw * (size_t)s_gh);
            memset(plane, 0, (size_t)s_gw * (size_t)s_gh * sizeof(uint16_t));
            lcd_blit_rgb565(s_gx, s_gy, s_gw, s_gh, plane);
        }
        if (s_dec != NULL)    { GIF_close(s_dec); heap_caps_free(s_dec); s_dec = NULL; }
        if (s_canvas != NULL) { heap_caps_free(s_canvas); s_canvas = NULL; }
        if (s_turbo != NULL)  { heap_caps_free(s_turbo);  s_turbo = NULL; }
        if (s_blob != NULL)   { heap_caps_free(s_blob);   s_blob = NULL; }
        s_gw = s_gh = s_gx = s_gy = 0;
        s_path[0] = '\0';
    }

    /* 上一张可能被长按切到"显示 UI", 换新图时恢复沉浸并保证层在最前。
     * 拿不到锁不影响播放(层本来就在最前), 只是 UI 可能还压在 GIF 上。 */
    if (s_ui_visible && lvgl_port_lock(LVGL_LOCK_TIMEOUT_MS)) {
        apply_gif_ui_visibility(false);
        if (s_layer != NULL) lv_obj_move_foreground(s_layer);
        lvgl_port_unlock();
    }

    s_blob   = blob;
    s_dec    = dec;
    s_canvas = canvas;
    s_turbo  = turbo;
    s_gw = cw;
    s_gh = ch;
    s_gx = (LCD_WID - cw) / 2;
    s_gy = (LCD_HIGH - ch) / 2;
    snprintf(s_path, sizeof(s_path), "%s", path);

    s_playing = true;
    if (xTaskCreatePinnedToCore(gif_decode_blit_task, "gif_render", GIF_TASK_STACK,
                                NULL, GIF_TASK_PRIO, &s_task, GIF_TASK_CORE) != pdPASS) {
        s_playing = false;
        s_task = NULL;
        ESP_LOGE(TAG, "解码任务创建失败, 回滚");
        stop_locked();
        xSemaphoreGive(s_mux);
        return ESP_ERR_NO_MEM;
    }
    /* P2-37 之后 GIF 壁纸会长期保持(直到再次刷卡/手动换壁纸/睡眠), 因此不再持
     * power_busy 锁: 否则闲置自动睡眠会一直被压到 10 分钟的僵死保护才生效。
     * 加载期短、且睡眠本身就是允许的停止点, 不需要用忙碌锁兜底。 */

    ESP_LOGI(TAG, "GIF 独立展示已显示: %s (%dx%d @%d,%d, 解码任务核%d, %u 字节, 长按切换UI)",
             path, cw, ch, s_gx, s_gy, GIF_TASK_CORE, (unsigned)size);
    gif_heap_dbg("gif 已显示(解码器已建)");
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
    if (s_layer == NULL && s_dec == NULL && s_blob == NULL) {
        xSemaphoreGive(s_mux);
        return;
    }
    if (stop_locked()) {
        ESP_LOGI(TAG, "GIF 动态壁纸已停止");
        gif_heap_dbg("gif 已停止(解码器已释放)");
    }
    xSemaphoreGive(s_mux);
}
