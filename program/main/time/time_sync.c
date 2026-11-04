#include "time_sync.h"
#include "esp_log.h"
#include "esp_sntp.h"
#include <string.h>
#include <time.h>

static const char *TAG = "TIME";
static bool s_started = false;
static bool s_time_synced = false;
static time_sync_cb_t s_synced_cb = NULL;

static void sync_notification_cb(struct timeval *tv)
{
    (void)tv;
    s_time_synced = true;
    ESP_LOGI(TAG, "Time synchronized");
    if (s_synced_cb) {
        s_synced_cb();
    }
}

void time_sync_init(void)
{
    setenv("TZ", "CST-8", 1);
    tzset();
}

void time_sync_set_synced_cb(time_sync_cb_t cb)
{
    s_synced_cb = cb;
}

void time_sync_start(void)
{
    if (s_started) {
        esp_sntp_restart();
        ESP_LOGI(TAG, "SNTP restarted");
        return;
    }

    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_set_sync_mode(SNTP_SYNC_MODE_IMMED);
    esp_sntp_setservername(0, "ntp.aliyun.com");
    esp_sntp_set_time_sync_notification_cb(sync_notification_cb);
    esp_sntp_init();
    s_started = true;
    ESP_LOGI(TAG, "SNTP started");
}

bool time_sync_is_valid(void)
{
    /* 有效性以系统时间本身为准: SNTP 回调置位 s_time_synced, 但 BLE 时间同步
     * (0x0F01 → settimeofday) 不经过该回调 —— 若只认标志, 蓝牙对时后中央时钟
     * 会永远显示"等待同步"。系统时间已过 2020-01-01 即视为已对时。 */
    time_t now = 0;
    time(&now);
    return now > 1577836800;
}
