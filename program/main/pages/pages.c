#include "lvgl.h"
#include "pages.h"
#include "fatfs.h"
#include "driver/ledc.h"
#include "gpio.h"
#include "wifi.h"
#include "jpeg_decoder.h"
#include "gui_guider.h"
#include "esp_lvgl_port.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "fonts.h"
#include "lcd.h"
#include "backlight.h"
#include "power.h"
#include "audio.h"
#include "ble.h"
#include "nfc.h"
#include "nfc_action.h"
#include "voice_capture.h"
#include "video_player.h"
#include "time.h"
#include "time_sync.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_chip_info.h"
#include "esp_mac.h"
#include "esp_idf_version.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_app_desc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "pages_internal.h"

/* ===================================================================
 * P4.1: pages 后台工作线程池
 * -------------------------------------------------------------------
 * 原实现: 相册缩略图/大图解码/列表重载/首页图片四类后台工作均为
 * "每次 xTaskCreate + 完成后 vTaskDelete", 频繁翻页/切图时反复做
 * 4~8KB 栈的堆分配/释放, 产生堆碎片且任务创建/删除本身有开销。
 *
 * 改为常驻 2 个 worker + 工作队列: 调用点的 busy/pending 串行化语义
 * 全部保留(不变), 仅执行载体从一次性任务换成池内 worker。
 * 注意: 提交给池的函数体内不允许 vTaskDelete(NULL) —— 完成即 return,
 * worker 继续处理下一项。
 * =================================================================== */
typedef struct {
    void (*fn)(void *arg);
    void *arg;
} pages_work_item_t;

#define PAGES_WORKER_COUNT    2
#define PAGES_WORKER_STACK    8192   /* 取原 gal_dec/img_dec 最大栈 */
#define PAGES_WORKER_PRIO     3      /* 与原任务一致 */
#define PAGES_WORK_QUEUE_LEN  8

static QueueHandle_t s_pages_work_q;

static void pages_worker_loop(void *arg)
{
    (void)arg;
    pages_work_item_t item;
    for (;;) {
        if (xQueueReceive(s_pages_work_q, &item, portMAX_DELAY) != pdTRUE) continue;
        item.fn(item.arg);
    }
}

void pages_worker_init(void)
{
    if (s_pages_work_q != NULL) return;
    s_pages_work_q = xQueueCreate(PAGES_WORK_QUEUE_LEN, sizeof(pages_work_item_t));
    if (s_pages_work_q == NULL) {
        ESP_LOGE("PAGES", "工作队列创建失败");
        return;
    }
    for (int i = 0; i < PAGES_WORKER_COUNT; i++) {
        if (xTaskCreate(pages_worker_loop, "pages_wrk", PAGES_WORKER_STACK,
                        NULL, PAGES_WORKER_PRIO, NULL) != pdPASS) {
            ESP_LOGE("PAGES", "worker 任务创建失败 (%d/%d)", i + 1, PAGES_WORKER_COUNT);
        }
    }
    ESP_LOGI("PAGES", "worker 池就绪: %d×%dB 栈, 队列%d", PAGES_WORKER_COUNT,
             PAGES_WORKER_STACK, PAGES_WORK_QUEUE_LEN);
}

/* 失败返回 false: 调用点按原 xTaskCreate 失败路径处理(复位 busy 标志) */
bool pages_worker_submit(void (*fn)(void *arg), void *arg)
{
    if (fn == NULL || s_pages_work_q == NULL) return false;
    pages_work_item_t item = { .fn = fn, .arg = arg };
    return xQueueSend(s_pages_work_q, &item, 0) == pdTRUE;
}


static void ui_obj_round_clip(lv_obj_t *obj)
{
    if (obj == NULL) {
        return;
    }
    lv_obj_set_size(obj, LCD_WID, LCD_HIGH);
    /* 360x360 方形 + 半径180 圆角 => 内切圆遮罩，裁掉圆屏四角不可见区域 */
    lv_obj_set_style_radius(obj, LCD_WID / 2, 0);
    lv_obj_set_style_clip_corner(obj, true, 0);
}

void ui_apply_round_clip(void)
{
    ui_obj_round_clip(guider_ui.image);
}

/* 统一返回手势: 在子页根对象上检测右滑, 触发对应的 close 函数。
 * user_data 为 void(*)(void) 类型的关闭函数指针。 */
static void page_gesture_back_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_GESTURE) return;
    lv_dir_t dir = lv_indev_get_gesture_dir(lv_indev_active());
    if (dir == LV_DIR_RIGHT) {
        void (*close_fn)(void) = (void (*)(void))lv_event_get_user_data(e);
        if (close_fn) close_fn();
    }
}

/* 在对象上启用右滑返回手势 (pages_wifi/settings/ui 共用, 声明见 pages_internal.h) */
void page_enable_swipe_back(lv_obj_t *obj, void (*close_fn)(void))
{
    if (obj == NULL || close_fn == NULL) return;
    lv_obj_add_flag(obj, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(obj, page_gesture_back_cb, LV_EVENT_GESTURE, (void *)close_fn);
}

void pwm_init(void)
{
    /* 背光管理统一收口到 backlight 模块（含 LEDC 配置、空闲调光、亮度持久化） */
    backlight_init();
}


/* ---------------- 首页壁纸共享状态 (P5.3: 自 pages_wifi 区段归位至此) ---------------- */
char img_path[64];   /* 原 40: 8B 前缀后仅余 31 字节, 长文件名截断 */
char *img_filename;         /* 相册页读取用于高亮当前壁纸 (pages_internal.h extern) */
lv_obj_t *app_img;
uint8_t *app_img_data = 0;
esp_jpeg_image_output_t outdata;
lv_image_dsc_t image;

typedef struct {
    uint8_t *data;
    uint16_t w;
    uint16_t h;
} app_img_apply_t;

static volatile bool s_app_img_decode_busy;
static volatile bool s_app_img_decode_pending;
/* 轮播"仅 RAM"标记: 自动切图只改 img_filename, 不写 NVS; 待关键时刻
 * (关闭轮播/熄屏/关机/手动切换)再统一落盘一次, 减少 Flash 写次数。 */
static volatile bool s_img_persist_pending;
/* 自旋锁: busy/pending 的 test-and-set 与清零必须原子化。BLE(BTC)/NFC/LVGL/
 * img_dec 多任务并发调用 app_img_change() 时, 无锁竞态可创建两个 img_dec
 * 任务 → 并发 nvs_read_img() 双 free img_filename */
static portMUX_TYPE s_app_img_lock = portMUX_INITIALIZER_UNLOCKED;

/* P2-29: img_filename 读侧安全拷贝。
 * 临界区内只做定长拷贝(最多 cap-1 字节, 不调用 malloc/free/日志), 副本由调用方
 * 在锁外使用; 写者改为"锁内换指针, 锁外 free 旧值"。这样读者既不会拿到即将被
 * 释放的指针(UAF), 也不会在关中断期间做堆操作。返回拷贝长度(0=当前无壁纸名)。 */
size_t nvs_img_filename_copy(char *out, size_t cap)
{
    if (out == NULL || cap == 0) {
        return 0;
    }
    size_t n = 0;
    taskENTER_CRITICAL(&s_app_img_lock);
    const char *src = img_filename;
    if (src != NULL) {
        while (n + 1 < cap && src[n] != '\0') {
            out[n] = src[n];
            n++;
        }
    }
    out[n] = '\0';
    taskEXIT_CRITICAL(&s_app_img_lock);
    return n;
}

static esp_err_t nvs_load_img_filename_fallback(void)
{
    char names[1][FAT_IMG_NAME_LEN];

    if (fat_get_all_img_names(names, 1) == 0) {
        ESP_LOGW("NVS", "NVS 无壁纸记录，Flash 中也无图片");
        return ESP_ERR_NOT_FOUND;
    }

    esp_err_t err = nvs_change_img(names[0]);
    if (err != ESP_OK) {
        return err;
    }

    /* P2-29: 堆操作全部在锁外; 锁内只换指针, 旧值锁外释放 */
    char *new_name = strdup(names[0]);
    if (new_name == NULL) {
        return ESP_ERR_NO_MEM;
    }
    char *old = NULL;
    taskENTER_CRITICAL(&s_app_img_lock);
    old = img_filename;
    img_filename = new_name;
    taskEXIT_CRITICAL(&s_app_img_lock);
    free(old);

    ESP_LOGI("NVS", "使用 Flash 默认图片: %s", new_name);
    return ESP_OK;
}

esp_err_t nvs_read_img(void)
{
    /* 有"仅内存"的待落盘壁纸时, 以 RAM 为准: 若继续读 NVS 会把刚切的
     * 名字覆盖回旧值, 轮播就白切了。 */
    taskENTER_CRITICAL(&s_app_img_lock);
    bool pending = s_img_persist_pending;
    taskEXIT_CRITICAL(&s_app_img_lock);
    if (pending && img_filename != NULL) return ESP_OK;
    nvs_handle_t nvs_handle;
    esp_err_t err = nvs_open("config", NVS_READONLY, &nvs_handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return nvs_load_img_filename_fallback();
    }
    if (err != ESP_OK) {
        return err;
    }

    size_t imgname_len = 0;
    err = nvs_get_str(nvs_handle, "img_filename", NULL, &imgname_len);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        nvs_close(nvs_handle);
        return nvs_load_img_filename_fallback();
    }
    if (err != ESP_OK) {
        nvs_close(nvs_handle);
        return err;
    }

    char *name = malloc(imgname_len);
    if (name == NULL) {
        nvs_close(nvs_handle);
        return ESP_ERR_NO_MEM;
    }

    err = nvs_get_str(nvs_handle, "img_filename", name, &imgname_len);
    nvs_close(nvs_handle);
    if (err != ESP_OK) {
        free(name);
        return err;
    }

    /* P2-29: 锁内只换指针, free 旧值放到锁外(关中断期间不做堆操作) */
    char *old = NULL;
    taskENTER_CRITICAL(&s_app_img_lock);
    old = img_filename;
    img_filename = name;
    taskEXIT_CRITICAL(&s_app_img_lock);
    free(old);
    ESP_LOGI("NVS", "img_filename: %s", name);
    return ESP_OK;
}


esp_err_t nvs_change_img(char *imgname) {
    /* 防御: 拒绝隐藏文件(图传 .tmp_ 中断残留)与带路径分隔符的名字,
     * 否则 NVS 壁纸名指向 0 字节临时文件, 开机解码失败 → 无壁纸 */
    if (imgname == NULL || imgname[0] == '.' || strchr(imgname, '/') != NULL) {
        ESP_LOGW("NVS", "拒绝非法壁纸名: %s", imgname ? imgname : "(null)");
        return ESP_ERR_INVALID_ARG;
    }
    size_t name_len = strlen(imgname);
    bool is_jpg = name_len > 4 &&
                  (strcasecmp(imgname + name_len - 4, ".jpg") == 0 ||
                   strcasecmp(imgname + name_len - 4, ".jpeg") == 0);
    if (!is_jpg) {
        ESP_LOGW("NVS", "拒绝非 JPEG 壁纸名: %s", imgname);
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t nvs_handle;
    esp_err_t err;
    err = nvs_open("config", NVS_READWRITE, &nvs_handle);
    if (err != ESP_OK) goto close_handle; 
    err = nvs_set_str(nvs_handle, "img_filename", imgname);
    if (err != ESP_OK) goto close_handle;
    err = nvs_commit(nvs_handle);
    if (err != ESP_OK) goto close_handle;
    close_handle:
        nvs_close(nvs_handle);
        /* 任何显式落盘都让"仅内存"的 pending 失效(已持久化最新名字) */
        if (err == ESP_OK) {
            taskENTER_CRITICAL(&s_app_img_lock);
            s_img_persist_pending = false;
            taskEXIT_CRITICAL(&s_app_img_lock);
        }
        return err;
}

/* 轮播运行期切图: 只更新内存中的当前壁纸名, 不写 NVS。
 * 校验规则与 nvs_change_img 一致, 避免把隐藏文件/非法扩展名写进 img_filename。 */
esp_err_t app_img_set_current_ram(const char *name)
{
    if (name == NULL || name[0] == '\0' || name[0] == '.' || strchr(name, '/') != NULL) {
        ESP_LOGW("NVS", "拒绝非法壁纸名(仅内存): %s", name ? name : "(null)");
        return ESP_ERR_INVALID_ARG;
    }
    size_t name_len = strlen(name);
    bool is_jpg = name_len > 4 &&
                  (strcasecmp(name + name_len - 4, ".jpg") == 0 ||
                   strcasecmp(name + name_len - 4, ".jpeg") == 0);
    if (!is_jpg) {
        ESP_LOGW("NVS", "拒绝非 JPEG 壁纸名(仅内存): %s", name);
        return ESP_ERR_INVALID_ARG;
    }
    char *copy = strdup(name);
    if (copy == NULL) return ESP_ERR_NO_MEM;

    char *old = NULL;
    taskENTER_CRITICAL(&s_app_img_lock);
    old = img_filename;
    img_filename = copy;
    s_img_persist_pending = true;
    taskEXIT_CRITICAL(&s_app_img_lock);
    free(old);
    return ESP_OK;
}

/* 把"仅内存"的当前壁纸写回 NVS; 无 pending 时直接成功。 */
esp_err_t app_img_flush_pending(void)
{
    char name[FAT_IMG_NAME_LEN];
    bool pending = false;

    taskENTER_CRITICAL(&s_app_img_lock);
    pending = s_img_persist_pending;
    if (pending) {
        size_t n = 0;
        const char *src = img_filename;
        if (src != NULL) {
            while (n + 1 < sizeof(name) && src[n] != '\0') {
                name[n] = src[n];
                n++;
            }
        }
        name[n] = '\0';
        if (n == 0) pending = false;
    }
    taskEXIT_CRITICAL(&s_app_img_lock);

    if (!pending) return ESP_OK;

    esp_err_t err = nvs_change_img(name);
    if (err != ESP_OK) {
        /* 落盘失败: 恢复 pending, 下次落盘点再试 */
        taskENTER_CRITICAL(&s_app_img_lock);
        s_img_persist_pending = true;
        taskEXIT_CRITICAL(&s_app_img_lock);
        ESP_LOGW("NVS", "壁纸落盘失败: %s (%s)", name, esp_err_to_name(err));
    }
    return err;
}

static void app_img_flush_job(void *arg)
{
    LV_UNUSED(arg);
    app_img_flush_pending();
}

/* 异步落盘(worker 线程): 关闭轮播等 UI 回调里调用, 不阻塞 LVGL */
void app_img_flush_pending_async(void)
{
    if (!pages_worker_submit(app_img_flush_job, NULL)) {
        app_img_flush_pending();   /* 池满/未初始化: 同步兜底 */
    }
}

static void app_img_apply_ui_cb(void *arg)
{
    app_img_apply_t *pkt = arg;
    if (pkt == NULL || guider_ui.image_img_1 == NULL || pkt->data == NULL) {
        if (pkt) {
            free(pkt->data);
            free(pkt);
        }
        /* 临界区: 清 busy + 取走 pending 原子化, 补跑放在锁外 */
        bool rerun = false;
        taskENTER_CRITICAL(&s_app_img_lock);
        s_app_img_decode_busy = false;
        if (s_app_img_decode_pending) {
            s_app_img_decode_pending = false;
            rerun = true;
        }
        taskEXIT_CRITICAL(&s_app_img_lock);
        if (rerun) app_img_change();
        return;
    }

    uint8_t *old_data = app_img_data;
    app_img_data = pkt->data;

    image.header.cf = LV_COLOR_FORMAT_RGB565;
    image.header.magic = LV_IMAGE_HEADER_MAGIC;
    image.header.w = pkt->w;
    image.header.h = pkt->h;
    image.data_size = (uint32_t)pkt->w * pkt->h * 2;
    image.data = app_img_data;

    if (lvgl_port_lock(0)) {
        /* TEMP-LCD: 壁纸整屏刷新耗时取证。lv_refr_now 会同步等所有条带 flush
         * 完成, 因此 t1-t0 就是"从设置图源到最后一像素上屏"的真实耗时。 */
        int64_t t0 = esp_timer_get_time();
        /* COVER: 非 360 比例的壁纸等比铺满 360x360 视口(超出部分裁掉),
         * 否则 LVGL 按原始像素左上角起画, 1080p 只能看到左上角一块 */
        lv_image_set_inner_align(guider_ui.image_img_1, LV_IMAGE_ALIGN_COVER);
        lv_image_set_src(guider_ui.image_img_1, &image);
        lv_obj_invalidate(guider_ui.image_img_1);
        lv_refr_now(NULL);
        int64_t t1 = esp_timer_get_time();
        lvgl_port_unlock();
        ESP_LOGI("PAGES", "TEMP-LCD 壁纸整屏刷新: %lld ms (%ux%u)", 
                 (long long)(t1 - t0) / 1000, (unsigned)pkt->w, (unsigned)pkt->h);
    }

    free(old_data);
    free(pkt);

    /* 临界区: 清 busy + 取走 pending 原子化, 补跑放在锁外 */
    bool rerun = false;
    taskENTER_CRITICAL(&s_app_img_lock);
    s_app_img_decode_busy = false;
    if (s_app_img_decode_pending) {
        s_app_img_decode_pending = false;
        rerun = true;
    }
    taskEXIT_CRITICAL(&s_app_img_lock);
    if (rerun) app_img_change();
}

static void app_img_decode_task(void *arg)
{
    LV_UNUSED(arg);

    esp_err_t ret_nvs = nvs_read_img();
    if (ret_nvs != ESP_OK) {
        ESP_LOGE("NVS", "图片路径获取失败");
        /* 临界区: 清 busy + 取走 pending 原子化, 补跑放在锁外 */
        bool rerun = false;
        taskENTER_CRITICAL(&s_app_img_lock);
        s_app_img_decode_busy = false;
        if (s_app_img_decode_pending) {
            s_app_img_decode_pending = false;
            rerun = true;
        }
        taskEXIT_CRITICAL(&s_app_img_lock);
        if (rerun) app_img_change();
        return;   /* P4.1: 池内执行, 不可 vTaskDelete */
    }

    /* 拷贝当前壁纸名: 统一走 nvs_img_filename_copy(临界区内无堆操作),
     * 避免与另一 worker 并发切图时的 use-after-free */
    {
        char local_name[FAT_IMG_NAME_LEN];
        nvs_img_filename_copy(local_name, sizeof(local_name));
        snprintf(img_path, sizeof(img_path), IMG_BASE_PATH "/%s", local_name);
    }

    app_img_apply_t *pkt = calloc(1, sizeof(*pkt));
    if (pkt == NULL) {
        ESP_LOGE("IMG", "apply packet alloc failed");
        taskENTER_CRITICAL(&s_app_img_lock);
        s_app_img_decode_busy = false;
        taskEXIT_CRITICAL(&s_app_img_lock);
        return;
    }

    /* 壁纸按源图尺寸自动选 1/2、1/4、1/8 档位解码: 全尺寸解码 1080p 要 4MB、
     * 4K 要 24MB(必失败); 长边保持在 ≥360 以减少缩放损失 */
    esp_err_t ret = DecodeImgScaledAuto(img_path, 360, &pkt->data, &outdata);
    if (ret != ESP_OK) {
        ESP_LOGE("IMG", "图片解码失败: %s", img_path);
        /* 自愈: NVS 壁纸名可能指向被清理/损坏的文件(如图传中断残留的 0 字节
         * .tmp 文件)。回退到 SD 卡里第一张有效 JPG, 恢复壁纸显示。 */
        char cur_name[FAT_IMG_NAME_LEN];
        const char *failed_name = img_path + strlen(IMG_BASE_PATH) + 1;
        if (nvs_read_img() == ESP_OK &&
            nvs_img_filename_copy(cur_name, sizeof(cur_name)) > 0 &&
            strcasecmp(cur_name, failed_name) == 0) {
            char names[8][FAT_IMG_NAME_LEN];
            uint8_t n = fat_get_all_img_names(names, 8);
            for (uint8_t i = 0; i < n; i++) {
                if (strcasecmp(names[i], failed_name) == 0) continue;  /* 跳过刚失败的, 防循环 */
                ESP_LOGW("IMG", "壁纸自愈: 回退到 %s", names[i]);
                if (nvs_change_img(names[i]) == ESP_OK) {
                    free(pkt);
                    taskENTER_CRITICAL(&s_app_img_lock);
                    s_app_img_decode_busy = false;
                    s_app_img_decode_pending = false;
                    taskEXIT_CRITICAL(&s_app_img_lock);
                    app_img_change();   /* busy 已清, 直接重跑解码 */
                    return;
                }
            }
            ESP_LOGE("IMG", "壁纸自愈失败: SD 卡无可用 JPG");
        }
        free(pkt);
        /* 临界区: 清 busy + 取走 pending 原子化, 补跑放在锁外 */
        bool rerun = false;
        taskENTER_CRITICAL(&s_app_img_lock);
        s_app_img_decode_busy = false;
        if (s_app_img_decode_pending) {
            s_app_img_decode_pending = false;
            rerun = true;
        }
        taskEXIT_CRITICAL(&s_app_img_lock);
        if (rerun) app_img_change();
        return;   /* P4.1: 池内执行, 不可 vTaskDelete */
    }

    pkt->w = outdata.width > 0 ? outdata.width : 360;
    pkt->h = outdata.height > 0 ? outdata.height : 360;
    /* P2-35: 投递失败 → 回调不会运行, 这里补做同样的释放与流水线复位,
     * 否则 s_app_img_decode_busy 永久为 true, 后续换壁纸全部不生效。 */
    if (!ui_async_call(app_img_apply_ui_cb, pkt)) {
        free(pkt->data);
        free(pkt);
        bool rerun = false;
        taskENTER_CRITICAL(&s_app_img_lock);
        s_app_img_decode_busy = false;
        if (s_app_img_decode_pending) {
            s_app_img_decode_pending = false;
            rerun = true;
        }
        taskEXIT_CRITICAL(&s_app_img_lock);
        if (rerun) app_img_change();
        ESP_LOGW("IMG", "壁纸 UI 投递失败, 已复位解码流水线");
    }
    /* P4.1: 池内执行, return 即交还 worker */
}

void app_img_change(void)
{
    /* 临界区: busy 的 test-and-set 原子化, 防止并发创建两个 img_dec 任务 */
    bool start = false;
    taskENTER_CRITICAL(&s_app_img_lock);
    if (s_app_img_decode_busy) {
        s_app_img_decode_pending = true;
    } else {
        s_app_img_decode_busy = true;
        start = true;
    }
    taskEXIT_CRITICAL(&s_app_img_lock);

    if (!start) return;

    /* P4.1: 一次性任务 → worker 池 */
    if (!pages_worker_submit(app_img_decode_task, NULL)) {
        taskENTER_CRITICAL(&s_app_img_lock);
        s_app_img_decode_busy = false;
        taskEXIT_CRITICAL(&s_app_img_lock);
        ESP_LOGE("IMG", "解码任务提交失败");
    }
}
