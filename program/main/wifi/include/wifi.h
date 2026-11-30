#include "esp_err.h"
#include "esp_wifi.h"
#include <stddef.h>
#include <stdbool.h>

typedef enum {
    WIFI_UI_EVENT_SCAN_DONE,
    WIFI_UI_EVENT_CONNECTED,
    WIFI_UI_EVENT_DISCONNECTED,
    WIFI_UI_EVENT_GOT_IP,
    WIFI_UI_EVENT_NEED_PASSWORD,
} wifi_ui_event_t;

typedef struct {
    char ssid[33];
} wifi_need_password_t;

typedef void (*wifi_ui_event_cb_t)(wifi_ui_event_t event, void *data);

/* WiFi 生命周期状态:
 *   NOT_STARTED  —— 协议栈未初始化(开机无凭据时不启动, 不占 WiFi/lwIP 内存)
 *   STARTING     —— 协议栈已启动, 正在连接或等待 DHCP 获取 IP
 *   CONNECTED    —— 已拿到 IP, 网络可用
 *   DISCONNECTED —— 协议栈已启动但当前未连接(连接失败/掉线/仅扫描)
 * 只有 CONNECTED 才代表"能通", 关联成功但未拿到 IP 仍算 STARTING. */
typedef enum {
    WIFI_STATE_NOT_STARTED = 0,
    WIFI_STATE_STARTING,
    WIFI_STATE_CONNECTED,
    WIFI_STATE_DISCONNECTED,
} wifi_state_t;

void wifi_init(void);
void wifi_set_ui_callback(wifi_ui_event_cb_t cb);
esp_err_t wifi_scan_refresh(void);
esp_err_t wifi_scan_list(uint16_t *num, wifi_ap_record_t **list);
esp_err_t wifi_connect_ap(const char *ssid, const char *password);
esp_err_t wifi_disconnect_ap(void);
bool wifi_is_connected(void);
wifi_state_t wifi_get_state(void);
const char *wifi_get_connected_ssid(void);

esp_err_t wifi_store_credentials(const char *ssid, const char *password);
bool wifi_load_password(const char *ssid, char *password, size_t password_len);
esp_err_t wifi_clear_credentials(void);
