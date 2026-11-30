#pragma once

#include "esp_err.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* PN532 I2C 从机地址 (7-bit) */
#define PN532_I2C_ADDR 0x24

/**
 * @brief NFC (PN532) 子系统初始化
 *        - 配置 RST (PIN_NFC_RST) / IRQ (PIN_NFC_IRQ) GPIO
 *        - 硬件复位 PN532
 *        - 读取固件版本验证芯片在线 (仅打印日志, 不致命)
 *
 * @return ESP_OK 表示初始化流程执行完毕
 */
esp_err_t nfc_init(void);

/**
 * @brief 读取 PN532 固件版本 (IC, Ver, Rev)
 * @param buf 输出缓冲, 至少 4 字节: [IC, Ver, Rev, Support]
 * @return ESP_OK 成功
 */
esp_err_t nfc_get_firmware_version(uint8_t *buf);

/**
 * @brief 通过 I2C 向 PN532 发送一帧命令 (内部自动加帧头/校验)
 * @param cmd  命令载荷 (不含 TFI), 例如 {0x4A, 0x01} 表示 InListPassiveTarget
 * @param len  载荷长度
 */
esp_err_t nfc_write_command(const uint8_t *cmd, uint8_t len);

/**
 * @brief 从 PN532 读取一帧应答数据
 * @param buf   输出缓冲 (调用方保证足够大)
 * @param maxlen 缓冲最大长度
 * @return 实际读取字节数, <0 表示失败
 */
int nfc_read_response(uint8_t *buf, size_t maxlen);

/**
 * @brief 被动目标轮询: 检测并读取一张 ISO14443A (MIFARE) 卡片的 UID
 *
 * 通过 InListPassiveTarget 命令轮询 106kbps Type A 卡片。
 *
 * @param[out] uid     输出缓冲, 至少 10 字节
 * @param[out] uid_len 返回 UID 实际长度 (4 / 7 / 10 字节)
 * @return ESP_OK 读到卡片; ESP_ERR_NOT_FOUND 当前无卡; 其他为通信错误
 */
esp_err_t nfc_read_passive_target(uint8_t *uid, uint8_t *uid_len);

/**
 * @brief 设置卡片检测回调 (须在 nfc_start_task 之前调用)
 * @param cb 检测到新卡片时调用的回调 (uid + 长度)
 */
void nfc_set_card_callback(void (*cb)(const uint8_t *uid, uint8_t uid_len));

/**
 * @brief 设置卡片离场回调 (须在 nfc_start_task 之前调用)
 *
 * 轮询任务在“曾经在场”的卡连续多次读不到(≈300ms)后判定为真实移走,
 * 并调用一次回调; 仅 PN532 偶发丢帧(同一张静置卡)不会触发。
 * 回调运行在 NFC 检测任务上下文, 必须短且无副作用(当前实现只累计在场时长并打日志,
 * 媒体由自然播完或显式取消点收尾)。
 */
void nfc_set_card_leave_callback(void (*cb)(void));

/**
 * @brief 启动 NFC 轮询任务
 *
 * 任务持续轮询卡片; 检测到新卡片 (含去抖, 同一张卡在停留期间只触发一次)
 * 后调用已注册的回调。重复调用安全 (仅启动一次)。
 *
 * @return ESP_OK 任务已启动; 其他为失败
 */
esp_err_t nfc_start_task(void);

/**
 * @brief 注册 "APP 手动按 UID 执行" 回调 (须在 nfc_start_task 之前调用)
 *
 * 回调运行在 nfc_card 工作任务(内部 RAM 32KB 栈)里, 而不是 BLE/GATTS 回调上下文,
 * 与真实刷卡共用同一条执行路径; 回调内可安全调用 audio/video/LVGL/SD。
 */
void nfc_set_manual_uid_callback(esp_err_t (*cb)(const char *uid_hex));

/**
 * @brief 投递一次手动 UID 执行请求(非阻塞, 立即返回)
 *
 * 只做入队, 实际规则查找/动作分发由 nfc_card 任务执行。
 * @param uid_hex  8/14/20 位十六进制, 或 "UID1+UID2" 组合串
 * @return ESP_OK 已入队; ESP_ERR_INVALID_ARG 参数非法; ESP_ERR_INVALID_STATE 任务未启动;
 *         ESP_ERR_TIMEOUT 队列满(上一次请求尚未取走)
 */
esp_err_t nfc_post_manual_uid(const char *uid_hex);

/* NFC 子系统是否已初始化成功(芯片在线) */
bool nfc_is_ready(void);

/* ==================== NTAG/NDEF 扩展 ==================== */

/* InDataExchange: 与已激活的卡片交换数据(发送 APDU/CAPDU, 接收响应)
 * 须在 nfc_read_passive_target 成功后、卡片仍在场时调用。
 * @param data     发送数据(不含 Tg)
 * @param len      发送数据长度
 * @param resp     响应缓冲(调用方保证足够大, 建议 ≥16)
 * @param resp_len [in] 缓冲最大长度 [out] 实际响应长度
 * @return ESP_OK 成功 */
esp_err_t nfc_in_data_exchange(const uint8_t *data, uint8_t len,
                                uint8_t *resp, uint8_t *resp_len);

/* 读 NTAG/Ultralight 指定页(返回连续 4 页 = 16 字节)
 * @param page   起始页地址(0..)
 * @param buf    输出缓冲, 至少 16 字节
 * @return ESP_OK 成功 */
esp_err_t ntag_read_page(uint8_t page, uint8_t buf[16]);

/* 写 NTAG/Ultralight 指定页(4 字节)
 * @param page   页地址(NTAG 用户区通常从 4 开始)
 * @param data   4 字节数据
 * @return ESP_OK 成功 */
esp_err_t ntag_write_page(uint8_t page, const uint8_t data[4]);

/* ---- NDEF 记录类型 ---- */
typedef enum {
    NDEF_NONE = 0,
    NDEF_TEXT,    /* 文本记录 */
    NDEF_URI,     /* URI/URL 记录 */
} ndef_type_t;

typedef struct {
    ndef_type_t type;
    char text[160];   /* TEXT 内容 或 URI 完整地址(含前缀) */
} ndef_record_t;

/* 读取并解析 NDEF 消息(仅支持第一条 Text/URI 记录)
 * 须在卡片激活状态下调用(回调中或紧跟 nfc_read_passive_target 后)
 * @param out 输出 NDEF 记录
 * @return ESP_OK 成功; ESP_ERR_NOT_FOUND 无 NDEF; 其他错误 */
esp_err_t ndef_read(ndef_record_t *out);

/* 写入 NDEF 文本记录到 NTAG(覆盖原有 NDEF 区域)
 * @param text UTF-8 文本(建议 ≤120 字节)
 * @return ESP_OK 成功 */
esp_err_t ndef_write_text(const char *text);

/* 写入 NDEF URI 记录到 NTAG
 * @param uri 完整 URI(如 "https://example.com")
 * @return ESP_OK 成功 */
esp_err_t ndef_write_uri(const char *uri);

/**
 * @brief 深睡前让 PN532 进入 PowerDown
 *
 * PN532 正常/待机时仍有 mA 级电流; 发 PowerDown(0x16) 并关闭 IRQ 内部上拉,
 * 可把它降到 µA 级。若命令失败则回退为 RST 拉低并保持。唤醒后系统重启,
 * nfc_init() 会重新复位/初始化, 不影响功能。
 */
void nfc_power_down_for_sleep(void);

#ifdef __cplusplus
}
#endif
