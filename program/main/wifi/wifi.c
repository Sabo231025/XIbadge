#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "wifi.h"
#include "time_sync.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_heap_caps.h"
#include "aes/esp_aes.h"
#include "mbedtls/sha256.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <stdlib.h>
#include <string.h>

static const char *TAG = "WIFI";
static const char *NVS_NS = "wifi_store";
static const char *NVS_KEY = "creds";

#define WIFI_STORE_MAX 8

/* 本板 3.3V 电源带不动满功率发射的瞬时电流(300mA+): 认证帧变残包,
 * AP 无回应 → AUTH_EXPIRE(reason=2), 进 WiFi 页屏幕闪烁也是同一症状.
 * 实测 2dBm 可稳定连接; 硬件改进电源(换 LDO/加储能电容)后可调高,
 * 满功率 = 80 (20dBm). */
#define WIFI_TX_POWER_RAW  8

typedef struct {
    char ssid[33];
    char password[65];
} wifi_store_entry_t;

typedef struct {
    uint8_t count;
    wifi_store_entry_t entries[WIFI_STORE_MAX];
} wifi_store_t;

static wifi_ui_event_cb_t s_ui_cb = NULL;
static bool s_connected = false;
static bool s_connecting = false;
/* 本次连接由用户手动发起. 手动连接失败后不启动自动重连:
 * 否则后台会静默连续重试 10 次, 期间用户再点"连接"全是 ESP_ERR_WIFI_STATE,
 * 表现就是"输完密码点连接, 没有任何反应". */
static bool s_manual_connect = false;
static char s_connected_ssid[33] = {0};
static char s_last_password[65] = {0};
static wifi_store_t s_store = {0};

/* ---------------- 惰性初始化状态 ----------------
 * 无凭据开机时完全不碰 esp_netif/esp_wifi, 省下 WiFi 驱动 + lwIP 的内部 RAM;
 * 首次配网(或用户主动扫描)时再由 wifi_ensure_started() 拉起协议栈.
 * 状态与 s_connected 分离: s_connected 表示"已关联 AP", 而对外状态只有拿到
 * IP 才是 CONNECTED —— 避免"配好网但 DHCP 没通"却显示已连接. */
static wifi_state_t s_state = WIFI_STATE_NOT_STARTED;
static portMUX_TYPE s_state_mux = portMUX_INITIALIZER_UNLOCKED;
static bool s_stack_started = false;
static SemaphoreHandle_t s_lifecycle_mutex = NULL;
static bool s_netif_created = false;
static bool s_wifi_inited = false;
static bool s_wifi_started = false;
static bool s_handlers_registered = false;

/* 连接看门狗: 启动/关联成功但迟迟拿不到 IP 时主动判失败, 防止界面永远停在"启动中". */
#define WIFI_CONNECT_TIMEOUT_MS 20000
static esp_timer_handle_t s_conn_timeout_timer = NULL;
static volatile bool s_timeout_disconnect = false;

static void wifi_state_set(wifi_state_t st)
{
    taskENTER_CRITICAL(&s_state_mux);
    s_state = st;
    taskEXIT_CRITICAL(&s_state_mux);
}

wifi_state_t wifi_get_state(void)
{
    wifi_state_t st;
    taskENTER_CRITICAL(&s_state_mux);
    st = s_state;
    taskEXIT_CRITICAL(&s_state_mux);
    return st;
}

static const char *wifi_state_name(wifi_state_t st)
{
    switch (st) {
    case WIFI_STATE_NOT_STARTED: return "未启动";
    case WIFI_STATE_STARTING:    return "启动中";
    case WIFI_STATE_CONNECTED:   return "已连接";
    case WIFI_STATE_DISCONNECTED:return "未连接";
    default:                     return "未知";
    }
}

/* 凭据表互斥: s_store/s_last_password 会被三处并发访问 ——
 *   · WiFi 事件任务(IP_EVENT_STA_GOT_IP → wifi_store_credentials + 清密码)
 *   · BLE GATTS 回调任务(ble.c:2929 wifi_store_credentials + wifi_connect_ap)
 *   · LVGL 线程(WiFi 页 wifi_load_password/wifi_clear_credentials/wifi_connect_ap)
 * 原实现完全无锁: 一个线程在改 entries 的同时另一个线程在序列化 blob,
 * 会把"半新半旧"的凭据写进 NVS(下次开机 SSID 有、密码没有)。 */
static SemaphoreHandle_t s_store_mutex = NULL;
static void wifi_store_lock(void)
{
    if (s_store_mutex != NULL) {
        xSemaphoreTake(s_store_mutex, portMAX_DELAY);
    }
}
static void wifi_store_unlock(void)
{
    if (s_store_mutex != NULL) {
        xSemaphoreGive(s_store_mutex);
    }
}

/* ---------------- P1-14: WiFi 凭据加密存储 ----------------
 * 原实现把 SSID/密码明文 blob 写进 NVS, 拆机 dump NVS 即可直接读出.
 * 现改为 AES-256-CTR 加密 blob:
 *   - 密钥: SHA-256(设备 eFuse MAC || 固定盐), 启动时现算, 不落盘;
 *   - 每次保存随机生成 16B nonce, 随密文一起存 NVS (CTR 不要求 nonce 保密);
 *   - 旧版明文 blob (size == sizeof(wifi_store_t)) 兼容读取, 并在下次保存时迁移.
 * 必须如实说明: 密钥派生自可公开读取的 MAC + 代码内固定盐, 没有任何秘密根,
 * 因此这只是"提高门槛"(不能直接 strings/nvs 读出), 不是抗取证的真加密.
 * 真要达到该目标需 eFuse 烧录 HMAC/密钥 + flash encryption 或 NVS 加密分区,
 * 属于生产决策, 见审查报告 P1-14 方案与代价.
 * 另: esp_wifi_set_storage(WIFI_STORAGE_RAM) 阻止 WiFi 驱动再往 nvs.net80211
 * 写一份明文副本, 使本 blob 成为唯一持久化凭据. */
#define WIFI_STORE_ENC_MAGIC 0x57454331u   /* "WEC1" */
#define WIFI_STORE_ENC_VER   1u
#define WIFI_STORE_ENC_SALT  "badge-wifi-store-v1"

typedef struct {
    uint32_t magic;
    uint8_t  version;
    uint8_t  reserved[3];
    uint8_t  nonce[16];
} wifi_store_enc_hdr_t;

static void wifi_store_key(uint8_t key[32])
{
    uint8_t mac[6] = {0};
    (void)esp_efuse_mac_get_default(mac);
    static const uint8_t salt[] = WIFI_STORE_ENC_SALT;
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts(&ctx, 0);
    mbedtls_sha256_update(&ctx, mac, sizeof(mac));
    mbedtls_sha256_update(&ctx, salt, sizeof(salt) - 1);
    mbedtls_sha256_finish(&ctx, key);
    mbedtls_sha256_free(&ctx);
}

/* 加密 s_store 到 out(out 容量至少 hdr+store). 成功返回 true. */
static bool wifi_store_encrypt(const wifi_store_t *src, uint8_t *out, size_t out_cap)
{
    if (out_cap < sizeof(wifi_store_enc_hdr_t) + sizeof(wifi_store_t)) {
        return false;
    }
    wifi_store_enc_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = WIFI_STORE_ENC_MAGIC;
    hdr.version = WIFI_STORE_ENC_VER;
    esp_fill_random(hdr.nonce, sizeof(hdr.nonce));

    uint8_t key[32];
    wifi_store_key(key);
    esp_aes_context aes;
    esp_aes_init(&aes);
    bool ok = false;
    if (esp_aes_setkey(&aes, key, 256) == 0) {
        uint8_t nonce_counter[16];
        uint8_t stream_block[16] = {0};
        size_t nc_off = 0;
        memcpy(nonce_counter, hdr.nonce, sizeof(nonce_counter));
        ok = esp_aes_crypt_ctr(&aes, sizeof(wifi_store_t), &nc_off,
                               nonce_counter, stream_block,
                               (const uint8_t *)src, out + sizeof(hdr)) == 0;
    }
    esp_aes_free(&aes);
    memset(key, 0, sizeof(key));
    if (!ok) {
        return false;
    }
    memcpy(out, &hdr, sizeof(hdr));
    return true;
}

/* 解密 out 指向的完整 blob 到 dst. 成功返回 true. */
static bool wifi_store_decrypt(const uint8_t *in, size_t in_len, wifi_store_t *dst)
{
    if (in_len != sizeof(wifi_store_enc_hdr_t) + sizeof(wifi_store_t)) {
        return false;
    }
    const wifi_store_enc_hdr_t *hdr = (const wifi_store_enc_hdr_t *)in;
    if (hdr->magic != WIFI_STORE_ENC_MAGIC || hdr->version != WIFI_STORE_ENC_VER) {
        return false;
    }

    uint8_t key[32];
    wifi_store_key(key);
    esp_aes_context aes;
    esp_aes_init(&aes);
    bool ok = false;
    if (esp_aes_setkey(&aes, key, 256) == 0) {
        uint8_t nonce_counter[16];
        uint8_t stream_block[16] = {0};
        size_t nc_off = 0;
        memcpy(nonce_counter, hdr->nonce, sizeof(nonce_counter));
        ok = esp_aes_crypt_ctr(&aes, sizeof(wifi_store_t), &nc_off,
                               nonce_counter, stream_block,
                               in + sizeof(*hdr), (uint8_t *)dst) == 0;
    }
    esp_aes_free(&aes);
    memset(key, 0, sizeof(key));
    return ok;
}

/* P3.2: WiFi 断线指数退避自动重连 (3s → 6s → 12s → 24s → 60s max, 最多 10 次).
 * WIFI_REASON_ASSOC_LEAVE 视为正常主动断开, 不重连. 掉线期间仍允许 APP 手动配网覆盖. */
#define WIFI_RECONN_START_MS   3000
#define WIFI_RECONN_MAX_MS     60000
#define WIFI_RECONN_MAX_ATTEMPTS 10
static uint8_t s_reconn_attempts = 0;
static uint32_t s_reconn_backoff_ms = WIFI_RECONN_START_MS;
static esp_timer_handle_t s_reconn_timer = NULL;
static void wifi_reconn_timer_cb(void *arg)
{
    (void)arg;
    if (s_connected || s_reconn_attempts >= WIFI_RECONN_MAX_ATTEMPTS) return;
    if (s_connecting) return;   /* APP 侧已发起连接, 不重复 */
    s_reconn_attempts++;
    ESP_LOGW(TAG, "自动重连 (尝试 %u/%u, 等待 %u ms)", s_reconn_attempts,
             WIFI_RECONN_MAX_ATTEMPTS, (unsigned)s_reconn_backoff_ms);
    esp_err_t err = esp_wifi_connect();
    if (err == ESP_OK) {
        s_connecting = true;
    } else {
        ESP_LOGW(TAG, "esp_wifi_connect 失败: %s, %u ms 后重试",
                 esp_err_to_name(err), (unsigned)s_reconn_backoff_ms);
        /* esp_wifi_connect 失败(接口未就绪等)重新排队 */
        if (s_reconn_timer) {
            esp_timer_start_once(s_reconn_timer, (uint64_t)s_reconn_backoff_ms * 1000ULL);
        }
        return;
    }
    /* 指数退避翻倍, 夹到上限 */
    uint32_t next = s_reconn_backoff_ms * 2;
    if (next < WIFI_RECONN_START_MS) next = WIFI_RECONN_START_MS;
    if (next > WIFI_RECONN_MAX_MS) next = WIFI_RECONN_MAX_MS;
    s_reconn_backoff_ms = next;
}
static void wifi_schedule_reconnect(void)
{
    if (s_reconn_attempts >= WIFI_RECONN_MAX_ATTEMPTS) {
        ESP_LOGW(TAG, "自动重连达到上限 %u 次, 停止, 等待手动配网", WIFI_RECONN_MAX_ATTEMPTS);
        return;
    }
    if (!s_reconn_timer) {
        const esp_timer_create_args_t targs = { .callback = &wifi_reconn_timer_cb, .name = "wifi_reconn" };
        if (esp_timer_create(&targs, &s_reconn_timer) != ESP_OK) return;
    }
    esp_timer_stop(s_reconn_timer);
    esp_timer_start_once(s_reconn_timer, (uint64_t)s_reconn_backoff_ms * 1000ULL);
}
static void wifi_reset_reconn_state(void)
{
    s_reconn_attempts = 0;
    s_reconn_backoff_ms = WIFI_RECONN_START_MS;
    if (s_reconn_timer) esp_timer_stop(s_reconn_timer);
}

static void notify_ui(wifi_ui_event_t event, void *data)
{
    if (s_ui_cb) {
        s_ui_cb(event, data);
    }
}

static void wifi_conn_timeout_cb(void *arg)
{
    (void)arg;
    if (wifi_get_state() != WIFI_STATE_STARTING) {
        return;
    }
    ESP_LOGW(TAG, "连接超时(%d ms): 未获取 IP, 判为失败并重试", WIFI_CONNECT_TIMEOUT_MS);
    wifi_state_set(WIFI_STATE_DISCONNECTED);
    notify_ui(WIFI_UI_EVENT_DISCONNECTED, NULL);
    /* 关联成功但 DHCP 未完成时也必须断开重来, 否则会永久卡在"启动中" */
    s_timeout_disconnect = true;
    s_connecting = false;
    s_manual_connect = false;
    s_connected = false;
    esp_err_t err = esp_wifi_disconnect();
    if (err != ESP_OK) {
        /* 没有可断开的连接(或驱动已复位), 直接排队重连 */
        s_timeout_disconnect = false;
        wifi_schedule_reconnect();
    }
}

static void wifi_conn_timeout_start(void)
{
    if (s_conn_timeout_timer == NULL) {
        const esp_timer_create_args_t targs = {
            .callback = &wifi_conn_timeout_cb,
            .name = "wifi_conn_to",
        };
        if (esp_timer_create(&targs, &s_conn_timeout_timer) != ESP_OK) {
            return;
        }
    }
    esp_timer_stop(s_conn_timeout_timer);
    esp_timer_start_once(s_conn_timeout_timer, (uint64_t)WIFI_CONNECT_TIMEOUT_MS * 1000ULL);
}

static void wifi_conn_timeout_stop(void)
{
    if (s_conn_timeout_timer) {
        esp_timer_stop(s_conn_timeout_timer);
    }
}

static esp_err_t wifi_store_save_locked(void);

/* 假定调用方已持 s_store_mutex: 互斥量非递归, load 内部的明文迁移不能再加锁 */
static esp_err_t wifi_store_load_locked(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NS, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        return err;
    }

    size_t cap = sizeof(wifi_store_enc_hdr_t) + sizeof(wifi_store_t);
    uint8_t *raw = malloc(cap);
    if (raw == NULL) {
        nvs_close(handle);
        return ESP_ERR_NO_MEM;
    }

    size_t size = cap;
    err = nvs_get_blob(handle, NVS_KEY, raw, &size);
    nvs_close(handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        memset(&s_store, 0, sizeof(s_store));
        free(raw);
        return ESP_OK;
    }
    if (err != ESP_OK) {
        free(raw);
        return err;
    }

    if (size == sizeof(wifi_store_t)) {
        /* 兼容升级前写入的明文 blob: 读出后立即重写为加密格式, 避免明文长期留存 */
        memcpy(&s_store, raw, sizeof(s_store));
        if (s_store.count > WIFI_STORE_MAX) {
            s_store.count = 0;
        }
        free(raw);
        ESP_LOGW(TAG, "检测到旧版明文 WiFi 凭据, 已迁移为加密存储");
        return wifi_store_save_locked();
    }

    bool ok = wifi_store_decrypt(raw, size, &s_store);
    free(raw);
    if (!ok) {
        memset(&s_store, 0, sizeof(s_store));
        ESP_LOGE(TAG, "WiFi 凭据解密失败(blob 长度=%u), 已清空, 需重新配网",
                 (unsigned)size);
        return ESP_ERR_INVALID_STATE;
    }
    if (s_store.count > WIFI_STORE_MAX) {
        s_store.count = 0;
    }
    return ESP_OK;
}

static esp_err_t wifi_store_save_locked(void)
{
    size_t cap = sizeof(wifi_store_enc_hdr_t) + sizeof(wifi_store_t);
    uint8_t *raw = malloc(cap);
    if (raw == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (!wifi_store_encrypt(&s_store, raw, cap)) {
        free(raw);
        ESP_LOGE(TAG, "WiFi 凭据加密失败, 本次不写 NVS");
        return ESP_FAIL;
    }

    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        err = nvs_set_blob(handle, NVS_KEY, raw, cap);
        if (err == ESP_OK) {
            err = nvs_commit(handle);
        }
        nvs_close(handle);
    }
    free(raw);
    return err;
}

/* ---------------- P2③: nvs.net80211 遗留明文凭据清理 ----------------
 * 历史固件使用 esp_wifi 默认的 WIFI_STORAGE_FLASH, 驱动会把 SSID/密码以及由密码
 * 推导的 PMK 以**明文**写进命名空间 "nvs.net80211"(键名 sta.ssid / sta.pswd /
 * sta.pmk / ap.ssid / ap.passwd / ap.pmk)。P1-14 改为加密 blob + WIFI_STORAGE_RAM
 * 之后, 驱动不再新增明文副本, 但存量设备里的旧键仍在, 拆机 dump NVS 依然可读。
 * 因此这里做开机一次性清理:
 *   · 仅在加密 blob 已存在(长度与加密格式一致)时才擦除 —— 保证清理不会删掉设备
 *     唯一一份可用凭据, 否则跳过并等下次开机;
 *   · 只擦凭据类键, 不动 wifi.opmode / wifi.country 等驱动参数, 更不整片擦 NVS
 *     (PHY 校准等数据位于其它命名空间, 整片擦除只会带来无谓损失);
 *   · 失败只记日志、不阻塞启动; 擦除是幂等的, 未清掉的键会在下次开机重试
 *     (已不存在的键返回 ESP_ERR_NVS_NOT_FOUND, 视为正常)。 */
#define WIFI_LEGACY_NVS_NS   "nvs.net80211"
static const char *const WIFI_LEGACY_CRED_KEYS[] = {
    "sta.ssid", "sta.pswd", "sta.pmk",
    "ap.ssid",  "ap.passwd", "ap.pmk",
};

static bool wifi_store_has_encrypted_blob(void)
{
    nvs_handle_t handle;
    if (nvs_open(NVS_NS, NVS_READONLY, &handle) != ESP_OK) {
        return false;
    }
    size_t size = 0;
    esp_err_t err = nvs_get_blob(handle, NVS_KEY, NULL, &size);
    nvs_close(handle);
    return err == ESP_OK &&
           size == sizeof(wifi_store_enc_hdr_t) + sizeof(wifi_store_t);
}

/* 上板复测用: 枚举 nvs.net80211 现存键(最多 16 条), 便于确认明文键已消失。 */
static void wifi_log_legacy_ns_keys(void)
{
    nvs_iterator_t it = NULL;
    esp_err_t err = nvs_entry_find("nvs", WIFI_LEGACY_NVS_NS, NVS_TYPE_ANY, &it);
    if (err != ESP_OK) {
        ESP_LOGI(TAG, "NVS 遍历: nvs.net80211 已无任何键");
        return;
    }
    int n = 0;
    while (it != NULL && n < 16) {
        nvs_entry_info_t info;
        nvs_entry_info(it, &info);
        ESP_LOGI(TAG, "NVS 遍历: nvs.net80211 残留键 '%s' (type=%d)",
                 info.key, (int)info.type);
        n++;
        if (nvs_entry_next(&it) != ESP_OK) {
            break;
        }
    }
    nvs_release_iterator(it);
}

static void wifi_purge_legacy_plaintext_creds(void)
{
    if (!wifi_store_has_encrypted_blob()) {
        ESP_LOGW(TAG, "明文凭据清理: 无加密 blob, 跳过 nvs.net80211 擦除(保留旧键以免丢失凭据)");
        return;
    }

    nvs_handle_t handle;
    esp_err_t err = nvs_open(WIFI_LEGACY_NVS_NS, NVS_READWRITE, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGI(TAG, "明文凭据清理: nvs.net80211 命名空间不存在, 无需处理");
        return;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "明文凭据清理: 打开 nvs.net80211 失败(%s), 下次开机重试",
                 esp_err_to_name(err));
        return;
    }

    int erased = 0;
    int failed = 0;
    for (size_t i = 0; i < sizeof(WIFI_LEGACY_CRED_KEYS) / sizeof(WIFI_LEGACY_CRED_KEYS[0]); i++) {
        err = nvs_erase_key(handle, WIFI_LEGACY_CRED_KEYS[i]);
        if (err == ESP_OK) {
            erased++;
            ESP_LOGW(TAG, "明文凭据清理: 已擦除 nvs.net80211:%s", WIFI_LEGACY_CRED_KEYS[i]);
        } else if (err != ESP_ERR_NVS_NOT_FOUND) {
            failed++;
            ESP_LOGE(TAG, "明文凭据清理: 擦除 nvs.net80211:%s 失败(%s), 下次开机重试",
                     WIFI_LEGACY_CRED_KEYS[i], esp_err_to_name(err));
        }
    }

    if (erased > 0) {
        err = nvs_commit(handle);
        if (err != ESP_OK) {
            failed++;
            ESP_LOGE(TAG, "明文凭据清理: nvs.net80211 提交失败(%s), 擦除结果可能未落盘",
                     esp_err_to_name(err));
        }
    }
    nvs_close(handle);

    if (failed > 0) {
        ESP_LOGW(TAG, "明文凭据清理: 擦除 %d 项, 失败 %d 项(不阻塞启动, 下次开机重试)",
                 erased, failed);
    } else if (erased > 0) {
        ESP_LOGW(TAG, "明文凭据清理: 完成, 共擦除 %d 项旧键", erased);
    } else {
        ESP_LOGI(TAG, "明文凭据清理: 未发现遗留明文凭据键");
    }
    wifi_log_legacy_ns_keys();
}

esp_err_t wifi_store_credentials(const char *ssid, const char *password)
{
    if (ssid == NULL || ssid[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    const char *pwd = password ? password : "";
    wifi_store_lock();

    int found = -1;
    for (int i = 0; i < s_store.count && i < WIFI_STORE_MAX; i++) {
        if (strcmp(s_store.entries[i].ssid, ssid) == 0) {
            found = i;
            break;
        }
    }

    wifi_store_entry_t *entry = NULL;
    bool new_entry = false;
    if (found >= 0) {
        entry = &s_store.entries[found];
    } else if (s_store.count < WIFI_STORE_MAX) {
        entry = &s_store.entries[s_store.count];
        new_entry = true;
    } else {
        entry = &s_store.entries[WIFI_STORE_MAX - 1];
    }

    bool changed = new_entry;   /* 新条目必须落盘 */
    if (new_entry) {
        strncpy(entry->ssid, ssid, sizeof(entry->ssid) - 1);
        entry->ssid[sizeof(entry->ssid) - 1] = '\0';
        entry->password[0] = '\0';   /* 覆盖最旧条目时先清掉它的旧密码 */
        s_store.count++;
    }
    /* 空密码不覆盖: GOT_IP 后 s_last_password 已被 memset 清零,
     * 若掉线自动重连再次 GOT_IP, 会把空密码写回 NVS 导致下次无法自动连接.
     * (开放网络 pwd 本为空, 首次存 ssid 时 entry->password 也是空, 不受影响) */
    if (pwd[0] != '\0' || entry->password[0] == '\0') {
        if (strncmp(entry->password, pwd, sizeof(entry->password)) != 0) {
            changed = true;
        }
        strncpy(entry->password, pwd, sizeof(entry->password) - 1);
        entry->password[sizeof(entry->password) - 1] = '\0';
    }

    esp_err_t err = ESP_OK;
    if (changed) {
        err = wifi_store_save_locked();
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "Saved WiFi credentials: %s", ssid);
        } else {
            ESP_LOGE(TAG, "WiFi 凭据写入 NVS 失败: %s", esp_err_to_name(err));
        }
    } else {
        /* 原实现每次 GOT_IP 都 nvs_set_blob+nvs_commit, 凭据没变也磨损 flash */
        ESP_LOGI(TAG, "WiFi 凭据未变化, 跳过 NVS 写入: %s", ssid);
    }
    wifi_store_unlock();
    return err;
}

esp_err_t wifi_clear_credentials(void)
{
    wifi_store_lock();
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        wifi_store_unlock();
        return err;
    }
    err = nvs_erase_key(handle, NVS_KEY);
    if (err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND) {
        nvs_commit(handle);
        err = ESP_OK;
    }
    memset(&s_store, 0, sizeof(s_store));
    nvs_close(handle);
    wifi_store_unlock();
    ESP_LOGI(TAG, "Cleared saved WiFi credentials");
    return err;
}

bool wifi_load_password(const char *ssid, char *password, size_t password_len)
{
    if (ssid == NULL || password == NULL || password_len == 0) {
        return false;
    }

    bool found = false;
    wifi_store_lock();
    for (int i = 0; i < s_store.count && i < WIFI_STORE_MAX; i++) {
        if (strcmp(s_store.entries[i].ssid, ssid) == 0) {
            strncpy(password, s_store.entries[i].password, password_len - 1);
            password[password_len - 1] = '\0';
            found = true;
            break;
        }
    }
    wifi_store_unlock();
    return found;
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT) {
        switch (event_id) {
        case WIFI_EVENT_SCAN_DONE:
            /* 注意: 这里不要再自动连最强 AP。
             * 之前在这里调 wifi_try_connect_strongest(): 它会在事件任务里取走扫描结果
             * (WiFi 页随后读到 0 条 → 列表空白), 并且对未保存密码的网络直接弹出
             * 密码面板(用户根本没选中任何网络)。选网连接统一由 WiFi 页面驱动。 */
            notify_ui(WIFI_UI_EVENT_SCAN_DONE, NULL);
            break;
        case WIFI_EVENT_STA_CONNECTED: {
            wifi_event_sta_connected_t *event = (wifi_event_sta_connected_t *)event_data;
            s_connected = true;
            strncpy(s_connected_ssid, (char *)event->ssid, sizeof(s_connected_ssid) - 1);
            s_connected_ssid[sizeof(s_connected_ssid) - 1] = '\0';
            ESP_LOGI(TAG, "已关联 %s 信道=%u authmode=%d",
                     s_connected_ssid, (unsigned)event->channel, (int)event->authmode);
            /* 本板 3.3V 电源带不动 modem 周期睡醒的电流浪涌(实测: 省电模式下
             * 屏幕周期性闪烁)。wifi_init 里未连接时设的 PS_NONE 不生效
             * (日志 pm start type:0), 连接后再设一次才稳。 */
            esp_wifi_set_ps(WIFI_PS_NONE);
            {
                wifi_ps_type_t ps_now = WIFI_PS_MIN_MODEM;
                if (esp_wifi_get_ps(&ps_now) == ESP_OK) {
                    ESP_LOGI(TAG, "WiFi 省电模式=%d (0=NONE 已关闭)", (int)ps_now);
                }
            }
            wifi_reset_reconn_state();   /* P3.2: 连接成功, 清退避计数 */
            /* 关联成功 ≠ 能通: 拿到 IP 前仍保持 STARTING, 看门狗继续计时 */
            wifi_state_set(WIFI_STATE_STARTING);
            notify_ui(WIFI_UI_EVENT_CONNECTED, event_data);
            break;
        }
        case WIFI_EVENT_STA_DISCONNECTED: {
            wifi_event_sta_disconnected_t *event = (wifi_event_sta_disconnected_t *)event_data;
            s_connected = false;
            s_connected_ssid[0] = '\0';
            if (s_connecting && event->reason == WIFI_REASON_ASSOC_LEAVE) {
                /* 这是 wifi_connect_ap 为切换配置主动断开产生的过渡事件,
                 * 新的连接尝试已经/即将发起, 不能把它当失败处理. */
                break;
            }
            wifi_conn_timeout_stop();
            s_connecting = false;
            bool manual = s_manual_connect;
            s_manual_connect = false;
            bool timeout_retry = s_timeout_disconnect;
            s_timeout_disconnect = false;
            wifi_state_set(WIFI_STATE_DISCONNECTED);
            notify_ui(WIFI_UI_EVENT_DISCONNECTED, event_data);
            /* P3.2: 非主动断开时启动指数退避自动重连.
             * 首次 3s → 6s → 12s → 24s → 60s, 最多 10 次. */
            if (event->reason == WIFI_REASON_ASSOC_LEAVE) {
                if (timeout_retry) {
                    ESP_LOGW(TAG, "连接超时后已断开, 启动自动重连");
                    wifi_schedule_reconnect();
                } else {
                    /* 主动断开, 不重连 */
                    wifi_reset_reconn_state();
                }
            } else if (manual) {
                /* 用户手动配网失败: 不自动重连, 让用户看清失败原因后重试 */
                ESP_LOGW(TAG, "手动连接失败 reason=%u, 停止自动重连, 等待用户重试",
                         (unsigned)event->reason);
                wifi_reset_reconn_state();
            } else {
                ESP_LOGW(TAG, "WiFi 掉线 reason=%u, 启动自动重连", (unsigned)event->reason);
                wifi_schedule_reconnect();
            }
            break;
        }
        default:
            break;
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        s_connecting = false;
        s_manual_connect = false;
        s_timeout_disconnect = false;
        wifi_conn_timeout_stop();
        wifi_state_set(WIFI_STATE_CONNECTED);
        char ssid_buf[33] = {0};
        char pwd_buf[65] = {0};
        /* 在锁内把"当前 SSID + 本次密码"快照出来, 并清掉内存明文;
         * NVS 写入放在锁外, 避免在 WiFi 事件任务里长时间持有凭据锁 */
        wifi_store_lock();
        strlcpy(ssid_buf, s_connected_ssid, sizeof(ssid_buf));
        strlcpy(pwd_buf, s_last_password, sizeof(pwd_buf));
        memset(s_last_password, 0, sizeof(s_last_password));
        wifi_store_unlock();

        if (ssid_buf[0] != '\0') {
            /* P0 安全: 持久化完成后立即清除内存中的明文密码, 缩小暴露面
             * (重连失败/掉线时 esp_wifi 内部仍持有凭证, 无需本备份) */
            wifi_store_credentials(ssid_buf, pwd_buf);
        }
        memset(pwd_buf, 0, sizeof(pwd_buf));
        time_sync_start();
        notify_ui(WIFI_UI_EVENT_GOT_IP, event_data);
    }
}

void wifi_set_ui_callback(wifi_ui_event_cb_t cb)
{
    s_ui_cb = cb;
}

/* 真正拉起协议栈. 调用方必须持有 s_lifecycle_mutex.
 * 逐级记录已完成步骤: 某一步失败后再次配网可继续重试, 不会重复 esp_wifi_init. */
static esp_err_t wifi_stack_start_locked(void)
{
    esp_err_t ret;

    wifi_state_set(WIFI_STATE_STARTING);
    ESP_LOGI(TAG, "惰性启动 WiFi 协议栈...");

    ret = esp_netif_init();
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "esp_netif_init 失败: %s", esp_err_to_name(ret));
        goto fail;
    }
    ret = esp_event_loop_create_default();
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "esp_event_loop_create_default 失败: %s", esp_err_to_name(ret));
        goto fail;
    }

    if (!s_netif_created) {
        if (esp_netif_create_default_wifi_sta() == NULL) {
            ret = ESP_FAIL;
            ESP_LOGE(TAG, "创建默认 STA netif 失败");
            goto fail;
        }
        s_netif_created = true;
    }

    if (!s_wifi_inited) {
        wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
        init_cfg.ampdu_rx_enable = 0;
        init_cfg.ampdu_tx_enable = 0;
        /* 惰性启动发生在 UI/语音初始化之后, 内部 RAM 只剩 ~50KB、最大连续块 ~31KB.
         * 默认配置里 mgmt_sbuf_num=32 单项就要 ~50KB, 实测 esp_wifi_init 直接
         * ESP_ERR_NO_MEM(还会把驱动半初始化后泄漏 16KB). 本机 WiFi 只承担 SNTP/
         * 时间同步和少量状态查询, 不需要高吞吐, 收窄到最小可用缓冲即可. */
        init_cfg.static_rx_buf_num = 2;
        init_cfg.dynamic_rx_buf_num = 4;
        init_cfg.static_tx_buf_num = 2;
        init_cfg.dynamic_tx_buf_num = 4;
        init_cfg.rx_mgmt_buf_num = 1;
        init_cfg.mgmt_sbuf_num = 6;     /* 驱动允许的最小值 */
        init_cfg.cache_tx_buf_num = 0;
        ret = esp_wifi_init(&init_cfg);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "esp_wifi_init 失败: %s", esp_err_to_name(ret));
            goto fail;
        }
        s_wifi_inited = true;

        /* P1-14: 只存 RAM, 凭据由加密 blob 持久化, 避免驱动再写明文副本 */
        ret = esp_wifi_set_storage(WIFI_STORAGE_RAM);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "esp_wifi_set_storage(RAM) 失败: %s, 驱动可能仍会写明文配置",
                     esp_err_to_name(ret));
        }
    }

    if (!s_handlers_registered) {
        ret = esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                  &wifi_event_handler, NULL, NULL);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "注册 WiFi 事件处理器失败: %s", esp_err_to_name(ret));
            goto fail;
        }
        ret = esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                  &wifi_event_handler, NULL, NULL);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "注册 IP 事件处理器失败: %s", esp_err_to_name(ret));
            goto fail;
        }
        s_handlers_registered = true;
    }

    if (!s_wifi_started) {
        ret = esp_wifi_set_mode(WIFI_MODE_STA);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "esp_wifi_set_mode 失败: %s", esp_err_to_name(ret));
            goto fail;
        }
        ret = esp_wifi_start();
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "esp_wifi_start 失败: %s", esp_err_to_name(ret));
            goto fail;
        }
        s_wifi_started = true;
    }

    /* 关闭省电: 省电模式下射频周期休眠, 部分 AP 收不到认证帧(扫描正常但 auth 超时) */
    esp_wifi_set_ps(WIFI_PS_NONE);

    int8_t txp = 0;
    if (esp_wifi_get_max_tx_power(&txp) != ESP_OK) {
        ESP_LOGW(TAG, "读取最大发射功率失败");
    }
    /* 供电受限(见 WIFI_TX_POWER_RAW 注释), 限功率发射 */
    esp_wifi_set_max_tx_power(WIFI_TX_POWER_RAW);

    /* 不设国家码默认 "01", 12/13 信道只能被动扫描; 按中国区配置 */
    if (esp_wifi_set_country_code("CN", true) != ESP_OK) {
        ESP_LOGW(TAG, "设置国家码 CN 失败");
    }

    s_stack_started = true;
    wifi_state_set(WIFI_STATE_DISCONNECTED);
    ESP_LOGI(TAG, "WiFi 协议栈启动完成(惰性), 状态=%s, 内部空闲=%uKB 最大连续=%uKB",
             wifi_state_name(wifi_get_state()),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024));
    return ESP_OK;

fail:
    /* 允许下次配网继续尝试: 已完成步骤由上面的标志跳过 */
    wifi_state_set(WIFI_STATE_NOT_STARTED);
    ESP_LOGE(TAG, "WiFi 协议栈启动失败, 保持未启动以便重试");
    return ret;
}

/* 惰性拉起协议栈(幂等). 首次配网/主动扫描时调用. */
static esp_err_t wifi_ensure_started(void)
{
    if (s_lifecycle_mutex == NULL) {
        s_lifecycle_mutex = xSemaphoreCreateMutex();
        if (s_lifecycle_mutex == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    xSemaphoreTake(s_lifecycle_mutex, portMAX_DELAY);
    esp_err_t err = s_stack_started ? ESP_OK : wifi_stack_start_locked();
    xSemaphoreGive(s_lifecycle_mutex);
    return err;
}

esp_err_t wifi_scan_refresh(void)
{
    esp_err_t err = wifi_ensure_started();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "扫描前启动 WiFi 失败: %s", esp_err_to_name(err));
        return err;
    }

    wifi_scan_config_t scan_cfg = {
        .show_hidden = false,
    };
    err = esp_wifi_scan_start(&scan_cfg, false);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "开始扫描 WiFi");
    }
    return err;
}

esp_err_t wifi_scan_list(uint16_t *num, wifi_ap_record_t **list)
{
    if (wifi_get_state() == WIFI_STATE_NOT_STARTED) {
        return ESP_ERR_WIFI_STATE;
    }
    esp_wifi_scan_get_ap_num(num);
    if (*num == 0) {
        *list = NULL;
        return ESP_OK;
    }
    *list = malloc(sizeof(wifi_ap_record_t) * (*num));
    if (*list == NULL) {
        return ESP_ERR_NO_MEM;
    }
    return esp_wifi_scan_get_ap_records(num, *list);
}

esp_err_t wifi_connect_ap(const char *ssid, const char *password)
{
    if (ssid == NULL || ssid[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    wifi_config_t wifi_config = {0};
    strncpy((char *)wifi_config.sta.ssid, ssid, sizeof(wifi_config.sta.ssid) - 1);
    if (password != NULL) {
        strncpy((char *)wifi_config.sta.password, password, sizeof(wifi_config.sta.password) - 1);
    }
    wifi_config.sta.threshold.authmode = WIFI_AUTH_OPEN;
    /* PMF 保持不支持(全 0): 之前设 capable=true 后, 会在关联请求里声明 MFPC 位,
     * 部分只支持 WPA2 的路由会直接拒绝/不回认证. 回到能连上的基线配置. */
    wifi_config.sta.pmf_cfg.capable = false;
    wifi_config.sta.pmf_cfg.required = false;

    wifi_store_lock();
    strncpy(s_last_password, password ? password : "", sizeof(s_last_password) - 1);
    s_last_password[sizeof(s_last_password) - 1] = '\0';
    wifi_store_unlock();

    /* 惰性初始化: 无凭据开机时协议栈未启动, 此处先拉起再连接.
     * 启动失败必须把错误返回给调用方, 不能"凭据已存但 WiFi 没起来". */
    esp_err_t err = wifi_ensure_started();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "连接 %s 失败: WiFi 协议栈无法启动(%s)", ssid, esp_err_to_name(err));
        return err;
    }

    esp_wifi_scan_stop();   /* 扫描过程中不允许改配置; 不在扫描时返回错误可忽略 */

    /* 上一次连接还没结束就再次点"连接": esp_wifi_set_config/connect 会返回
     * ESP_ERR_WIFI_STATE(sta is connecting), 用户看到的就是"点了没反应".
     * 先主动断开把状态机拉回 idle, 再下新配置. */
    if (s_connecting) {
        ESP_LOGW(TAG, "上一次连接未结束, 先断开再重新连接");
        esp_wifi_disconnect();
        s_connecting = false;
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    s_manual_connect = true;
    s_connecting = true;
    s_timeout_disconnect = false;
    wifi_state_set(WIFI_STATE_STARTING);
    err = esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
    if (err != ESP_OK) {
        s_connecting = false;
        s_manual_connect = false;
        wifi_state_set(WIFI_STATE_DISCONNECTED);
        ESP_LOGE(TAG, "连接 %s 失败: set_config %s", ssid, esp_err_to_name(err));
        return err;
    }
    err = esp_wifi_connect();
    if (err != ESP_OK) {
        s_connecting = false;
        s_manual_connect = false;
        wifi_state_set(WIFI_STATE_DISCONNECTED);
        ESP_LOGE(TAG, "连接 %s 失败: esp_wifi_connect %s", ssid, esp_err_to_name(err));
        return err;
    }
    wifi_conn_timeout_start();
    ESP_LOGI(TAG, "开始连接 %s (密码 %s), 状态=%s", ssid,
             (password && password[0]) ? "已填" : "空",
             wifi_state_name(wifi_get_state()));
    return err;
}

esp_err_t wifi_disconnect_ap(void)
{
    if (wifi_get_state() == WIFI_STATE_NOT_STARTED) {
        return ESP_ERR_WIFI_STATE;
    }
    return esp_wifi_disconnect();
}

bool wifi_is_connected(void)
{
    /* 只有拿到 IP 才算"能通"; 关联成功但 DHCP 未完成仍为 STARTING */
    return wifi_get_state() == WIFI_STATE_CONNECTED;
}

const char *wifi_get_connected_ssid(void)
{
    return s_connected_ssid;
}

void wifi_init(void)
{
    /* 凭据锁/生命周期锁必须最先创建: 后续 BLE 配网与 LVGL 扫描都可能并发调用 */
    if (s_store_mutex == NULL) {
        s_store_mutex = xSemaphoreCreateMutex();
    }
    if (s_lifecycle_mutex == NULL) {
        s_lifecycle_mutex = xSemaphoreCreateMutex();
    }
    if (s_store_mutex == NULL || s_lifecycle_mutex == NULL) {
        ESP_LOGE(TAG, "WiFi 互斥量创建失败, WiFi 不可用");
        return;
    }

    wifi_store_entry_t first = {0};
    wifi_store_lock();
    esp_err_t err = wifi_store_load_locked();
    if (s_store.count > 0) {
        memcpy(&first, &s_store.entries[0], sizeof(first));
    }
    wifi_store_unlock();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "WiFi 凭据加载失败: %s", esp_err_to_name(err));
    }

    /* P2③: 存量设备升级后的自愈清理 —— 加密 blob 就绪后擦掉 nvs.net80211 里的
     * 历史明文凭据键(详见 wifi_purge_legacy_plaintext_creds 注释)。 */
    wifi_purge_legacy_plaintext_creds();

    /* 无凭据: 完全不启动 esp_netif/lwIP/WiFi 驱动, 等 BLE 配网或用户在设置页扫描时
     * 由 wifi_ensure_started() 惰性拉起. */
    if (first.ssid[0] == '\0') {
        wifi_state_set(WIFI_STATE_NOT_STARTED);
        ESP_LOGI(TAG, "无已保存 WiFi 凭据: WiFi 协议栈未启动(惰性), 内部空闲=%uKB 最大连续=%uKB",
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                 (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024));
        return;
    }

    ESP_LOGI(TAG, "检测到已保存 WiFi 凭据, 启动协议栈并自动连接: SSID='%s'", first.ssid);
    err = wifi_ensure_started();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "WiFi 协议栈启动失败, 本次开机 WiFi 不可用: %s", esp_err_to_name(err));
        return;
    }

    /* 开机自动连接: 用第一条凭据立即发起连接.
     * 后续失败由 WIFI_EVENT_STA_DISCONNECTED 驱动的指数退避重连接管 (最多 10 次). */
    wifi_config_t cfg = {0};
    strlcpy((char *)cfg.sta.ssid, first.ssid, sizeof(cfg.sta.ssid));
    strlcpy((char *)cfg.sta.password, first.password, sizeof(cfg.sta.password));
    cfg.sta.threshold.authmode = WIFI_AUTH_OPEN;
    /* PMF 保持不支持, 原因见 wifi_connect_ap() */
    cfg.sta.pmf_cfg.capable = false;
    cfg.sta.pmf_cfg.required = false;
    ESP_LOGI(TAG, "开机自动连接: SSID='%s' 密码长度=%u", first.ssid,
             (unsigned)strlen(first.password));
    err = esp_wifi_set_config(WIFI_IF_STA, &cfg);
    if (err == ESP_OK) {
        err = esp_wifi_connect();
    }
    if (err == ESP_OK) {
        s_connecting = true;
        s_timeout_disconnect = false;
        wifi_state_set(WIFI_STATE_STARTING);
        wifi_conn_timeout_start();
        wifi_store_lock();
        strlcpy(s_last_password, first.password, sizeof(s_last_password));
        wifi_store_unlock();
        ESP_LOGI(TAG, "开机自动连接已发起, 状态=%s", wifi_state_name(wifi_get_state()));
    } else {
        ESP_LOGW(TAG, "开机自动连接失败: %s", esp_err_to_name(err));
        wifi_state_set(WIFI_STATE_DISCONNECTED);
    }
}
