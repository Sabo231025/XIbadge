/* 日志同时落 SD 卡: 通过 esp_log_set_vprintf() 挂钩子, 串口输出保持不变,
 * 格式化结果追加到 PSRAM 环形缓冲, 由低优先级任务周期性写入 /sdcard/log/boot.log。
 *
 * 设计约束(吧唧设备):
 *  - 内部 RAM 极紧(空闲约 14KB), 缓冲一律放 PSRAM; 任务栈 4KB 放内部 RAM;
 *  - 钩子可能被任意任务/中断上下文调用: 中断上下文只走串口, 不进缓冲;
 *  - 绝不能阻塞调用方: 环形缓冲用 0 超时取锁, 忙则丢弃本条;
 *  - 绝不能死锁: fatfs 写入整段持 fatfs_lock(), 但只在本模块的后台任务里做。
 * 本文件内不允许使用 ESP_LOG(会重入钩子)。
 */
#include "log_sd.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_log.h"
#include "esp_system.h"   /* esp_reset_reason: 启动头写复位原因 */
#include "esp_heap_caps.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include "fatfs.h"
#include "audio.h"   /* audio_is_playing: 播放期间避让 SD 写, 防止抢锁导致音频断供 */

#define LOG_SD_CAP          (16 * 1024)      /* PSRAM 环形缓冲 */
#define LOG_SD_FLUSH_TH     (8 * 1024)       /* 缓冲达到该值立即落盘 */
#define LOG_SD_CHUNK        (4 * 1024)       /* 每次从环形缓冲取出的块大小(PSRAM) */
#define LOG_SD_PERIOD_MS    2000             /* 周期落盘 */
#define LOG_SD_RETRY_MS     5000             /* 写失败后的降频重试间隔 */
#define LOG_SD_MAX_BYTES    (512 * 1024)     /* 单文件轮转阈值 */
#define LOG_SD_DIR          "/sdcard/log"
#define LOG_SD_PATH         "/sdcard/log/boot.log"
#define LOG_SD_OLD_PATH     "/sdcard/log/boot.old.log"
#define LOG_SD_NVS_NS       "log_sd"
#define LOG_SD_NVS_KEY      "boot_cnt"
#define LOG_SD_LINE_MAX     256              /* 单行落盘长度上限(栈上, 超出截断) */

static vprintf_like_t     s_orig_vprintf = NULL;
static uint8_t           *s_ring = NULL;     /* PSRAM: 环形缓冲 */
static uint8_t           *s_chunk = NULL;    /* PSRAM: 落盘中转块 */
static size_t             s_head = 0;        /* 写入位置 */
static size_t             s_used = 0;        /* 已用字节数 */
static SemaphoreHandle_t  s_ring_mutex = NULL;
static SemaphoreHandle_t  s_wake = NULL;
static bool               s_header_done = false;
static uint32_t           s_boot_no = 0;
static bool               s_inited = false;

/* 开机序号: NVS 读取并自增; NVS 不可用时退化为 1 */
static uint32_t log_sd_next_boot_no(void)
{
    uint32_t n = 0;
    nvs_handle_t h;
    if (nvs_open(LOG_SD_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        if (nvs_get_u32(h, LOG_SD_NVS_KEY, &n) != ESP_OK) {
            n = 0;
        }
        n++;
        if (nvs_set_u32(h, LOG_SD_NVS_KEY, n) == ESP_OK) {
            (void)nvs_commit(h);
        }
        nvs_close(h);
    }
    return (n > 0) ? n : 1;
}

/* 把一段已格式化文本追加到环形缓冲(满则丢最旧)。
 * 0 超时取锁: 取不到说明别的任务正在写, 直接丢弃本条, 保证钩子不阻塞。 */
static void log_sd_append(const char *data, size_t len)
{
    if (s_ring == NULL || s_ring_mutex == NULL) {
        return;
    }
    if (xSemaphoreTake(s_ring_mutex, 0) != pdTRUE) {
        return;
    }
    if (len > LOG_SD_CAP) {
        data += len - LOG_SD_CAP;
        len = LOG_SD_CAP;
    }
    size_t w = LOG_SD_CAP - s_head;
    if (w > len) {
        w = len;
    }
    memcpy(s_ring + s_head, data, w);
    if (w < len) {
        memcpy(s_ring, data + w, len - w);
    }
    s_head = (s_head + len) % LOG_SD_CAP;
    s_used += len;
    if (s_used > LOG_SD_CAP) {
        s_used = LOG_SD_CAP;
    }
    bool wake = (s_used >= LOG_SD_FLUSH_TH);
    xSemaphoreGive(s_ring_mutex);

    if (wake) {
        xSemaphoreGive(s_wake);
    }
}

/* 从环形缓冲取最多 max 字节到 dst */
static size_t log_sd_pop(uint8_t *dst, size_t max)
{
    if (s_ring_mutex == NULL) {
        return 0;
    }
    xSemaphoreTake(s_ring_mutex, portMAX_DELAY);
    size_t n = (s_used < max) ? s_used : max;
    if (n > 0) {
        size_t tail = (s_head + LOG_SD_CAP - s_used) % LOG_SD_CAP;
        size_t r = LOG_SD_CAP - tail;
        if (r > n) {
            r = n;
        }
        memcpy(dst, s_ring + tail, r);
        if (r < n) {
            memcpy(dst + r, s_ring, n - r);
        }
        s_used -= n;
    }
    xSemaphoreGive(s_ring_mutex);
    return n;
}

static size_t log_sd_pending(void)
{
    if (s_ring_mutex == NULL) {
        return 0;
    }
    xSemaphoreTake(s_ring_mutex, portMAX_DELAY);
    size_t n = s_used;
    xSemaphoreGive(s_ring_mutex);
    return n;
}

static void log_sd_drop_all(void)
{
    if (s_ring_mutex == NULL) {
        return;
    }
    xSemaphoreTake(s_ring_mutex, portMAX_DELAY);
    s_used = 0;
    xSemaphoreGive(s_ring_mutex);
}

/* 把缓冲内容一次性写到 SD(整段持 fatfs_lock)。成功返回 true。
 * 失败(未挂载/写错误)时丢弃已取出的内容并返回 false, 由调用方降频重试。 */
static bool log_sd_flush(void)
{
    if (!fatfs_lock_timeout(2000)) {
        return false;   /* 别的任务长时间占用 SD, 本轮跳过 */
    }
    if (!fatfs_is_mounted()) {
        fatfs_unlock();
        log_sd_drop_all();   /* 卡不在: 静默丢弃, 避免写旧数据 */
        return false;
    }

    (void)mkdir(LOG_SD_DIR, 0777);

    struct stat st;
    if (stat(LOG_SD_PATH, &st) == 0 && st.st_size >= (long)LOG_SD_MAX_BYTES) {
        remove(LOG_SD_OLD_PATH);
        rename(LOG_SD_PATH, LOG_SD_OLD_PATH);
    }

    FILE *f = fopen(LOG_SD_PATH, "ab");
    if (f == NULL) {
        fatfs_unlock();
        return false;
    }

    bool ok = true;
    if (!s_header_done) {
        /* 取证: 复位原因 + 启动序号写进日志头。拔卡即可判断上次是欠压(0x9)、
         * 看门狗还是软件重启, 不依赖串口。esp_reset_reason 与 boot# 同源, 一行内。 */
        const char *rs = "?";
        switch (esp_reset_reason()) {
        case ESP_RST_POWERON:   rs = "上电";       break;
        case ESP_RST_EXT:       rs = "外部复位";   break;
        case ESP_RST_SW:        rs = "软件重启";   break;
        case ESP_RST_PANIC:     rs = "panic";      break;
        case ESP_RST_INT_WDT:   rs = "中断看门狗"; break;
        case ESP_RST_TASK_WDT:  rs = "任务看门狗"; break;
        case ESP_RST_WDT:       rs = "看门狗";     break;
        case ESP_RST_BROWNOUT:  rs = "欠压复位!!"; break;
        case ESP_RST_SDIO:      rs = "SDIO";       break;
        default:                rs = "未知";       break;
        }
        char hdr[96];
        int n = snprintf(hdr, sizeof(hdr), "==== 日志开始 启动#%lu 复位原因=%s ====\n",
                         (unsigned long)s_boot_no, rs);
        if (n > 0 && fwrite(hdr, 1, (size_t)n, f) == (size_t)n) {
            s_header_done = true;
        } else {
            ok = false;
        }
    }

    while (ok) {
        size_t n = log_sd_pop(s_chunk, LOG_SD_CHUNK);
        if (n == 0) {
            break;
        }
        if (fwrite(s_chunk, 1, n, f) != n) {
            ok = false;
        }
    }

    if (fflush(f) != 0) {
        ok = false;
    }
    if (fclose(f) != 0) {
        ok = false;
    }
    fatfs_unlock();
    return ok;
}

static void log_sd_task(void *arg)
{
    (void)arg;
    for (;;) {
        /* 2s 周期落盘; 缓冲达到 8KB 时钩子会提前唤醒 */
        xSemaphoreTake(s_wake, pdMS_TO_TICKS(LOG_SD_PERIOD_MS));

        if (log_sd_pending() == 0) {
            continue;
        }
        /* 音频播放期间不写卡: SD 写入(fopen/fwrite/fflush)会长时间占用 FATFS 卷锁
         * 与 SPI 总线, 实测把 MP3 环形预读的 8KB 读拖到 300ms~2s, 造成音频断供。
         * SD 日志本身是"尽力而为"(缓冲满即丢), 播放结束后下一轮会立即补写。 */
        while (audio_is_playing()) {
            vTaskDelay(pdMS_TO_TICKS(200));
        }
        if (!log_sd_flush()) {
            vTaskDelay(pdMS_TO_TICKS(LOG_SD_RETRY_MS));   /* 降频重试 */
        }
    }
}

/* 钩子: 串口输出走原始 vprintf(内容/顺序完全不变), 同时把格式化结果入缓冲 */
static int log_sd_vprintf(const char *fmt, va_list ap)
{
    va_list ap2;
    va_copy(ap2, ap);
    int ret = s_orig_vprintf(fmt, ap);

    if (s_ring != NULL && xPortInIsrContext() == 0) {
        char line[LOG_SD_LINE_MAX];
        int n = vsnprintf(line, sizeof(line), fmt, ap2);
        if (n > 0) {
            size_t len = (size_t)n;
            if (len >= sizeof(line)) {
                len = sizeof(line) - 1;
                line[len - 1] = '\n';   /* 被截断时补换行, 避免行粘连 */
            }
            log_sd_append(line, len);
        }
    }
    va_end(ap2);
    return ret;
}

void log_sd_init(void)
{
    if (s_inited) {
        return;
    }
    s_inited = true;

    s_ring = heap_caps_malloc(LOG_SD_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_chunk = heap_caps_malloc(LOG_SD_CHUNK, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_ring == NULL || s_chunk == NULL) {
        if (s_ring) { free(s_ring); s_ring = NULL; }
        if (s_chunk) { free(s_chunk); s_chunk = NULL; }
        return;   /* PSRAM 不足: 放弃落盘, 不影响串口日志 */
    }

    s_ring_mutex = xSemaphoreCreateMutex();
    s_wake = xSemaphoreCreateBinary();
    if (s_ring_mutex == NULL || s_wake == NULL) {
        if (s_ring_mutex) { vSemaphoreDelete(s_ring_mutex); s_ring_mutex = NULL; }
        if (s_wake) { vSemaphoreDelete(s_wake); s_wake = NULL; }
        free(s_ring); s_ring = NULL;
        free(s_chunk); s_chunk = NULL;
        return;
    }

    s_boot_no = log_sd_next_boot_no();

    /* 栈 4KB 内部 RAM, 优先级 1, 绑 core 0 */
    if (xTaskCreatePinnedToCore(log_sd_task, "log_sd", 4096, NULL, 1, NULL, 0) != pdPASS) {
        vSemaphoreDelete(s_ring_mutex); s_ring_mutex = NULL;
        vSemaphoreDelete(s_wake); s_wake = NULL;
        free(s_ring); s_ring = NULL;
        free(s_chunk); s_chunk = NULL;
        return;
    }

    s_orig_vprintf = esp_log_set_vprintf(log_sd_vprintf);
    if (s_orig_vprintf == NULL) {
        s_orig_vprintf = vprintf;
    }
}
