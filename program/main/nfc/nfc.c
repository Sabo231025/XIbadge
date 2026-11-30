#include "nfc.h"
#include "gpio.h"

#include "driver/gpio.h"
#include "driver/i2c.h"
#include "esp_log.h"
#include "esp_task_wdt.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/idf_additions.h"
#include "string.h"

static const char *TAG = "NFC";

/* NFC 子系统是否初始化成功(芯片在线) */
static bool s_nfc_ready = false;

/* 当前激活的逻辑目标号(InListPassiveTarget 返回, InDataExchange 使用) */
static uint8_t s_active_tg = 1;

/* ---------------- NFC 总线互斥 ----------------
 * 保护 PN532 的 I2C 事务("写命令 + 读应答")以及 s_active_tg。
 *
 * 锁纪律(自外向内): fatfs_lock / s_action_mutex / LVGL 锁 -> NFC 总线锁。
 * NFC 总线锁是叶子锁: 持有它时禁止调用任何会取其他锁的函数(文件/音频/LVGL)。
 * nfc.c 内的持锁区间只做 I2C 读写与 NTAG 写页要求的 10ms 间隔, 不做解析、
 * 文件 IO、UI 或音频操作; 解析/动作分发均在释放锁之后进行。
 * 所有取锁点都在任务上下文, 中断里不取锁。
 * 本模块无 nfc_deinit(): 锁随进程生命周期存在; 若未来新增反初始化, 需在
 * 其中 vSemaphoreDelete(s_nfc_mutex) 并置 NULL。
 *
 * 并发策略: 单次事务由 nfc_transact 整体持锁; 轮询(nfc_task)用 0 超时取锁,
 * 遇到 NDEF 多页序列持锁时直接让路(返回 ESP_ERR_TIMEOUT), 不阻塞、不计失败。 */
static SemaphoreHandle_t s_nfc_mutex = NULL;

/* 普通事务取锁超时: 单次轮询事务通常 <50ms, 500ms 足以兜住一次完整写+读;
 * 超时即放弃本次操作, 由调用方按原有错误路径重试(不会无限等待拖死任务)。 */
#define NFC_LOCK_TIMEOUT_MS 500

static esp_err_t nfc_lock(TickType_t timeout)
{
    if (s_nfc_mutex == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(s_nfc_mutex, timeout) != pdTRUE) {
        /* timeout==0 是轮询的"让路"取锁, 属正常并发路径, 不打日志避免刷屏 */
        if (timeout != 0) {
            ESP_LOGW(TAG, "NFC 总线锁获取超时(%ums), 放弃本次事务",
                     (unsigned)(timeout * 1000 / configTICK_RATE_HZ));
        }
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

static void nfc_unlock(void)
{
    if (s_nfc_mutex != NULL) {
        xSemaphoreGive(s_nfc_mutex);
    }
}

/* ---------------- 内存闸门与 I2C 预分配 ----------------
 * 旧闸门用"内部堆总空闲 < 3KB 就暂停 1s"判断: 动作开始前只剩 2.5KB 时,
 * 每轮都停在暂停分支 —— 从保护变成了死锁。现改为:
 *   1) 只看"最大连续 DMA 块"(I2C 命令链/驱动缓冲真正需要的连续内部内存),
 *      不看被碎片化后的总空闲;
 *   2) 双门限滞回(3KB 进降级 / 6KB 退降级), 门限附近不再反复告警;
 *   3) 探测不足时降级(缩短 I2C 应答分包、降低空轮询密度), 不阻断动作;
 *   4) I2C 命令链与收发帧静态预分配, 动作期零堆分配, 从根上消除
 *      "命令链分配失败 → head=NULL → cmd_begin 解引用崩溃"这条路径。 */
#define NFC_DMA_ENTER_DEGRADE  (3 * 1024)
#define NFC_DMA_EXIT_DEGRADE   (6 * 1024)

#define NFC_RX_CHUNK_NORMAL    64
#define NFC_RX_CHUNK_DEGRADED  32

/* 命令链承载缓冲: 最大事务(start+地址+写/读+NACK读+stop)约 5 个节点,
 * 512B 足够且留足余量。必须是内部 RAM 且 4 字节对齐(i2c 驱动按指针结构体解释)。 */
#define NFC_I2C_LINK_BUF_SIZE  512
static uint8_t s_i2c_link_buf[NFC_I2C_LINK_BUF_SIZE] __attribute__((aligned(4)));

/* 收发帧缓冲: 由 s_nfc_mutex 串行化, 同一时刻只有一个事务在使用。
 * 放 .bss(内部 RAM) 而非任务栈: 既避免 nfc_card 任务栈退回 PSRAM 时
 * i2c 驱动因"数据缓冲不在内部 RAM"拒绝事务, 也省掉调用方约 330B 栈占用。 */
static uint8_t s_tx_frame[2 + 3 + 1 + 254 + 2];
static uint8_t s_rx_frame[NFC_RX_CHUNK_NORMAL];
static uint8_t s_status_byte;

static volatile bool s_mem_degraded = false;

static size_t nfc_dma_largest_block(void)
{
    return heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
}

/* 探测一次内存并按滞回更新降级状态; 只在跨门限时打印一行日志 */
static bool nfc_mem_probe(void)
{
    size_t largest = nfc_dma_largest_block();
    static bool baseline_logged = false;
    if (!baseline_logged) {
        /* 首轮打印一次基线, 便于和旧版 3KB 硬闸门日志对比 */
        baseline_logged = true;
        ESP_LOGI(TAG, "内存闸门基线: 最大连续 DMA 块=%uB 内部空闲=%uB "
                 "(进降级<%uB, 退降级>=%uB)",
                 (unsigned)largest,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)NFC_DMA_ENTER_DEGRADE,
                 (unsigned)NFC_DMA_EXIT_DEGRADE);
    }
    if (!s_mem_degraded) {
        if (largest < NFC_DMA_ENTER_DEGRADE) {
            s_mem_degraded = true;
            ESP_LOGW(TAG, "最大连续 DMA 块不足(%uB < %uB), 进入降级: "
                     "I2C 应答分包 %d→%dB, 空轮询 30→60ms (内部空闲=%uB)",
                     (unsigned)largest, (unsigned)NFC_DMA_ENTER_DEGRADE,
                     NFC_RX_CHUNK_NORMAL, NFC_RX_CHUNK_DEGRADED,
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        }
    } else if (largest >= NFC_DMA_EXIT_DEGRADE) {
        s_mem_degraded = false;
        ESP_LOGI(TAG, "最大连续 DMA 块恢复(%uB >= %uB), 退出降级 (内部空闲=%uB)",
                 (unsigned)largest, (unsigned)NFC_DMA_EXIT_DEGRADE,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    }
    return s_mem_degraded;
}

/* 在预分配缓冲上新建一条命令链: 不产生任何堆分配 */
static i2c_cmd_handle_t nfc_link_begin(void)
{
    return i2c_cmd_link_create_static(s_i2c_link_buf, sizeof(s_i2c_link_buf));
}

/* PN532 I2C 帧常量 */
#define PN532_PREAMBLE       0x00
#define PN532_STARTCODE1     0x00
#define PN532_STARTCODE2     0xFF
#define PN532_POSTAMBLE      0x00
#define PN532_HOSTTOPN532    0xD4
#define PN532_PN532TOHOST    0xD5

#define PN532_I2C_READBIT    0x01
#define PN532_I2C_BUSY       0x00
#define PN532_I2C_READY      0x01

/* 等待 PN532 就绪 (IRQ 拉低) 或超时 */
static esp_err_t pn532_wait_ready(TickType_t timeout)
{
    /* 不依赖 IRQ 引脚: 直接轮询 I2C 状态字节 (Adafruit 库做法)。
     * PN532 I2C 读时第1字节是状态: 0x00=忙, 0x01=有响应数据。
     * 某些克隆芯片 IRQ 不拉低, 轮询状态字节更可靠。 */
    TickType_t start = xTaskGetTickCount();
    while ((xTaskGetTickCount() - start) < timeout) {
        s_status_byte = 0;
        i2c_cmd_handle_t h = nfc_link_begin();
        if (h == NULL) {
            /* 静态缓冲异常(不应发生): 跳过本轮, 绝不用 NULL 句柄调 cmd_begin */
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        i2c_master_start(h);
        i2c_master_write_byte(h, (PN532_I2C_ADDR << 1) | I2C_MASTER_READ, true);
        i2c_master_read_byte(h, &s_status_byte, I2C_MASTER_NACK);
        i2c_master_stop(h);
        esp_err_t ret = i2c_master_cmd_begin(I2C_MASTER_NUM, h, pdMS_TO_TICKS(50));
        i2c_cmd_link_delete_static(h);
        if (ret == ESP_OK && s_status_byte == PN532_I2C_READY) {
            return ESP_OK;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return ESP_ERR_TIMEOUT;
}

/* 计算帧校验和 LCS/DCS */
static uint8_t pn532_checksum(uint8_t *buf, uint8_t len)
{
    uint8_t sum = 0;
    for (uint8_t i = 0; i < len; i++) {
        sum += buf[i];
    }
    return (uint8_t)(~sum + 1);
}

esp_err_t nfc_write_command(const uint8_t *cmd, uint8_t len)
{
    /* 帧: 00 00 FF LEN LCS D4 <cmd...> DCS 00
     * LEN = TFI(1) + cmd数据长度, 必须包含 TFI 字节! */
    uint8_t *frame = s_tx_frame;   /* 静态复用: 总线锁保证单事务 */
    if (len > 250) return ESP_ERR_INVALID_SIZE;

    uint8_t idx = 0;
    uint8_t len_field = len + 1;  /* TFI + cmd */
    frame[idx++] = PN532_PREAMBLE;
    frame[idx++] = PN532_STARTCODE1;
    frame[idx++] = PN532_STARTCODE2;
    frame[idx++] = len_field;
    frame[idx++] = pn532_checksum(&len_field, 1);
    frame[idx++] = PN532_HOSTTOPN532;
    for (uint8_t i = 0; i < len; i++) {
        frame[idx++] = cmd[i];
    }
    uint8_t dcs = pn532_checksum(&frame[5], len + 1); /* D4 + cmd */
    frame[idx++] = dcs;
    frame[idx++] = PN532_POSTAMBLE;

    i2c_cmd_handle_t h = nfc_link_begin();
    if (h == NULL) {
        ESP_LOGE(TAG, "I2C 命令链缓冲不可用, 本次发送放弃");
        return ESP_ERR_NO_MEM;
    }
    i2c_master_start(h);
    i2c_master_write_byte(h, (PN532_I2C_ADDR << 1) | I2C_MASTER_WRITE, true);
    i2c_master_write(h, frame, idx, true);
    i2c_master_stop(h);
    esp_err_t ret = i2c_master_cmd_begin(I2C_MASTER_NUM, h, pdMS_TO_TICKS(100));
    i2c_cmd_link_delete_static(h);
    return ret;
}

int nfc_read_response(uint8_t *buf, size_t maxlen)
{
    /* PN532 I2C 协议: 发命令后先回 ACK 帧, 处理完再回响应帧。
     * 关键: 必须一次性读完整帧! 分两次读会让 PN532 清空缓冲区。 */
    TickType_t start = xTaskGetTickCount();
    int poll_count = 0;
    bool got_ack = false;

    while ((xTaskGetTickCount() - start) < pdMS_TO_TICKS(1500)) {
        poll_count++;
        /* 一次性读完整帧: [状态][00][00][FF][LEN][LCS][TFI][data...][DCS][00]
         * 正常读 64 字节足够覆盖最长响应(InListPassiveTarget ~20B), 避免克隆芯片
         * 在大长度读取时出现异常。降级模式改为 32 字节分包: 本模块用到的响应
         * (InList/固件版本/InDataExchange READ 的 19 字节 LEN) 都 < 26 字节,
         * 32 字节仍能收全整帧, 同时减少单次 I2C 传输与 RX FIFO 压力。 */
        memset(s_rx_frame, 0, sizeof(s_rx_frame));
        uint8_t *full = s_rx_frame;
        size_t chunk = s_mem_degraded ? NFC_RX_CHUNK_DEGRADED : NFC_RX_CHUNK_NORMAL;
        i2c_cmd_handle_t h = nfc_link_begin();
        if (h == NULL) {
            /* 静态缓冲异常(不应发生): 跳过本轮, 循环有 1.5s 总超时兜底 */
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        i2c_master_start(h);
        i2c_master_write_byte(h, (PN532_I2C_ADDR << 1) | I2C_MASTER_READ, true);
        i2c_master_read(h, full, chunk, I2C_MASTER_LAST_NACK);
        i2c_master_stop(h);
        esp_err_t ret = i2c_master_cmd_begin(I2C_MASTER_NUM, h, pdMS_TO_TICKS(300));
        i2c_cmd_link_delete_static(h);

        if (ret != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        if (full[0] != PN532_I2C_READY) {
            if (poll_count % 100 == 0) {
                ESP_LOGW(TAG, "PN532 等待中 status=0x%02X (轮询%d)", full[0], poll_count);
            }
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        /* ACK 帧: 01 00 00 FF 00 FF 00 */
        if (full[1] == 0x00 && full[2] == 0x00 && full[3] == 0xFF &&
            full[4] == 0x00 && full[5] == 0xFF && full[6] == 0x00) {
            if (!got_ack) {
                ESP_LOGD(TAG, "PN532 收到 ACK 帧, 等待响应...");
                got_ack = true;
            }
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        /* 响应帧: 00 00 FF, LEN>0 */
        if (full[1] == 0x00 && full[2] == 0x00 && full[3] == 0xFF && full[4] > 0) {
            uint8_t len = full[4];
            /* 校验 LCS 与 DCS, 避免把噪声帧/错位帧当成有效响应解析。
             * PN532 帧: [00 00 FF][LEN][LCS][TFI..data][DCS][00]。LEN **不含 DCS**,
             * 只统计 TFI 到最后一个数据字节(与 nfc_write_command() 的
             * len_field = TFI + cmd 口径一致)。因此 DCS 下标 = 6 + LEN。
             * (原实现写成 5 + LEN, 把最后一个数据字节当成 DCS, 求和区间也少了
             *  DCS 本身 → 所有合法帧必然校验失败, 2026-11-05 修正。) */
            if ((uint8_t)(len + full[5]) != 0) {
                ESP_LOGW(TAG, "PN532 响应 LCS 校验失败: LEN=%u LCS=0x%02X", len, full[5]);
                vTaskDelay(pdMS_TO_TICKS(20));
                continue;
            }
            uint8_t dcs_pos = (uint8_t)(6 + len);
            if (dcs_pos < sizeof(s_rx_frame)) {
                uint8_t sum = 0;
                for (uint8_t i = 6; i <= dcs_pos; i++) {
                    sum += full[i];
                }
                if (sum != 0) {
                    ESP_LOGW(TAG, "PN532 响应 DCS 校验失败: LEN=%u DCS=0x%02X 累加和=0x%02X",
                             len, full[dcs_pos], sum);
                    vTaskDelay(pdMS_TO_TICKS(20));
                    continue;
                }
            }
            /* 调试: 转储完整帧前 24 字节 */
            char hex[120] = {0};
            int hp = 0;
            for (int i = 0; i < 24 && i < (int)sizeof(s_rx_frame) && hp < (int)sizeof(hex)-4; i++) {
                hp += snprintf(hex + hp, sizeof(hex) - hp, "%02X ", full[i]);
            }
            ESP_LOGD(TAG, "PN532 原始帧: %s", hex);
            /* full[6]=TFI, full[7]=cmd, full[8..]起是payload */
            uint8_t skip = 2;  /* TFI + cmd */
            uint8_t avail = (len > skip) ? (len - skip) : 0;
            /* 卡侧可控的 LEN 最大 255, 而 full[] 只有 64B —— 越界钳制防 OOB 读 */
            uint8_t cap = (uint8_t)(sizeof(s_rx_frame) - 8);
            if (avail > cap) avail = cap;
            uint8_t n = (avail > maxlen) ? (uint8_t)maxlen : avail;
            for (uint8_t i = 0; i < n; i++) {
                buf[i] = full[8 + i];  /* full[6]=TFI, full[7]=cmd, full[8]起payload */
            }
            ESP_LOGD(TAG, "PN532 第%d次轮询收到响应, LEN=%d, payload=%d字节", poll_count, len, n);
            return n;
        }

        /* 非 ACK 非响应帧: 打印原始字节便于诊断 */
        if (full[1] != 0x00 || full[2] != 0x00 || full[3] != 0xFF) {
            char hex[120] = {0};
            int hp = 0;
            for (int i = 0; i < 16 && hp < (int)sizeof(hex)-4; i++) {
                hp += snprintf(hex + hp, sizeof(hex) - hp, "%02X ", full[i]);
            }
            ESP_LOGW(TAG, "PN532 非标准帧: %s", hex);
        }

        vTaskDelay(pdMS_TO_TICKS(20));
    }

    ESP_LOGD(TAG, "PN532 等待响应超时 (轮询%d次, ACK=%d)", poll_count, got_ack);
    return -1;
}

/* 写命令 + 读应答, 调用方必须已持有 s_nfc_mutex (多事务序列内部使用)。 */
static esp_err_t nfc_transact_locked(const uint8_t *cmd, uint8_t cmd_len,
                                     uint8_t *resp, size_t resp_cap,
                                     int *resp_len)
{
    if (resp_len != NULL) *resp_len = -1;
    esp_err_t err = nfc_write_command(cmd, cmd_len);
    if (err != ESP_OK) {
        return err;
    }
    int n = nfc_read_response(resp, resp_cap);
    if (resp_len != NULL) *resp_len = n;
    return (n < 0) ? ESP_ERR_TIMEOUT : ESP_OK;
}

/* 单次不可分割事务: 取锁 -> 写命令 -> 读应答 -> 放锁。
 * 所有"写+读"调用点统一走这里, 避免 A 的命令被 B 读走应答。 */
static esp_err_t nfc_transact(const uint8_t *cmd, uint8_t cmd_len,
                              uint8_t *resp, size_t resp_cap,
                              int *resp_len, TickType_t lock_timeout)
{
    esp_err_t err = nfc_lock(lock_timeout);
    if (err != ESP_OK) {
        if (resp_len != NULL) *resp_len = -1;
        return err;
    }
    err = nfc_transact_locked(cmd, cmd_len, resp, resp_cap, resp_len);
    nfc_unlock();
    return err;
}

/* 深睡前让 PN532 进入 PowerDown, 避免其待机/轮询电流。
 * 0x16 0x00: 不使能任何唤醒源(深睡后系统重启, 不需要 PN532 唤醒)。
 * 若命令失败(总线忙/芯片异常), 回退为 RST 拉低并 hold 住。 */
void nfc_power_down_for_sleep(void)
{
    uint8_t cmd[] = {0x16, 0x00};
    uint8_t resp[8] = {0};
    int n = -1;
    esp_err_t err = nfc_transact(cmd, sizeof(cmd), resp, sizeof(resp), &n,
                                 pdMS_TO_TICKS(200));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "PN532 PowerDown 失败(%s), 回退 RST 拉低", esp_err_to_name(err));
        gpio_set_level(PIN_NFC_RST, 0);
        vTaskDelay(pdMS_TO_TICKS(5));
        gpio_hold_en(PIN_NFC_RST);
    } else {
        ESP_LOGW(TAG, "PN532 已进入 PowerDown");
    }
    /* IRQ 内部上拉在 PN532 停机后可能经其输出/漏电产生电流, 深睡前改浮空 */
    gpio_set_pull_mode(PIN_NFC_IRQ, GPIO_FLOATING);
    s_nfc_ready = false;
}

esp_err_t nfc_get_firmware_version(uint8_t *buf)
{
    uint8_t cmd[] = {0x02}; /* GetFirmwareVersion */

    /* 分步日志 + 重试: 用于区分三类硬件故障
     *   ESP_FAIL         -> 地址阶段收到 NACK, 芯片根本没应答(供电/复位/时钟/焊接)
     *   ESP_ERR_TIMEOUT  -> SCL 被从机拉低不放(时钟拉伸卡死) 或总线被钳位
     *   写成功但读失败    -> 芯片在线但响应异常(协议/固件问题) */
    for (int attempt = 0; attempt < 3; attempt++) {
        int n = -1;
        esp_err_t err = nfc_transact(cmd, sizeof(cmd), buf, 4, &n,
                                     pdMS_TO_TICKS(NFC_LOCK_TIMEOUT_MS));
        if (err == ESP_OK && n >= 4) return ESP_OK;
        ESP_LOGW(TAG, "GetFirmwareVersion 第%d次事务失败: %s(%d), n=%d, IRQ=%d",
                 attempt + 1, esp_err_to_name(err), (int)err, n,
                 gpio_get_level(PIN_NFC_IRQ));
        vTaskDelay(pdMS_TO_TICKS(50 * (attempt + 1)));
    }
    return ESP_ERR_INVALID_RESPONSE;
}

esp_err_t nfc_init(void)
{
    /* 总线互斥量: 必须在任何事务之前创建。重复调用 nfc_init 不会重复创建。 */
    if (s_nfc_mutex == NULL) {
        s_nfc_mutex = xSemaphoreCreateMutex();
        if (s_nfc_mutex == NULL) {
            ESP_LOGE(TAG, "NFC 总线互斥量创建失败(内存不足)");
            return ESP_ERR_NO_MEM;
        }
    }

    /* RST 推挽输出, IRQ 输入上拉 */
    gpio_config_t rst = {
        .pin_bit_mask = (1ULL << PIN_NFC_RST),
        /* INPUT_OUTPUT 而非 OUTPUT: 纯 OUTPUT 模式下输入缓冲被关闭,
         * gpio_get_level() 恒返回 0, 会让诊断日志误报"复位脚被钳低"。
         * 开启输入缓冲后可真实回读 RSTPD_N 电平(R39 10k 上拉 + GPIO8 驱动)。 */
        .mode = GPIO_MODE_INPUT_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&rst);
    gpio_set_level(PIN_NFC_RST, 1); /* 默认不复位 */

    gpio_config_t irq = {
        .pin_bit_mask = (1ULL << PIN_NFC_IRQ),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&irq);

    /* 硬件复位: RST 拉低 ~10ms 再拉高 */
    gpio_set_level(PIN_NFC_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(PIN_NFC_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(100)); /* 等待 PN532 启动 */

    /* 手焊板诊断: RST 读回应=1(R39 10k 上拉+GPIO8 驱动); 若=0 说明 U6-38 被钳低或虚焊 */
    ESP_LOGI(TAG, "PN532 硬件线电平: RST/GPIO8=%d (应=1), IRQ/GPIO40=%d",
             gpio_get_level(PIN_NFC_RST), gpio_get_level(PIN_NFC_IRQ));
    ESP_LOGI(TAG, "PN532 硬件初始化完成 (I2C 0x%02X, RST=%d, IRQ=%d)",
             PN532_I2C_ADDR, PIN_NFC_RST, PIN_NFC_IRQ);

    /* 读取固件版本验证在线 (P2-19: 只有版本读取成功才置 ready, 否则 UI 会
     * 误显示"NFC 已就绪"而刷卡无反应; 失败返回 ESP_ERR_NOT_FOUND 供上层提示) */
    uint8_t fw[4] = {0};
    if (nfc_get_firmware_version(fw) == ESP_OK) {
        ESP_LOGI(TAG, "PN532 固件: IC=0x%02X Ver=%d.%d", fw[0], fw[1], fw[2]);
        s_nfc_ready = true;

        /* SAMConfiguration: 设置 SAM 为 Normal 模式 (克隆芯片 mode=0x00 报错,
         * mode=0x01 返回成功 D5 15, 与 Adafruit 库一致). */
        uint8_t sam_cmd[] = {0x14, 0x01, 0x14, 0x01};
        uint8_t sam_resp[4] = {0};
        int sn = -1;
        esp_err_t se = nfc_transact(sam_cmd, sizeof(sam_cmd), sam_resp,
                                    sizeof(sam_resp), &sn,
                                    pdMS_TO_TICKS(NFC_LOCK_TIMEOUT_MS));
        if (se == ESP_OK) {
            ESP_LOGI(TAG, "PN532 SAMConfiguration 成功 (n=%d)", sn);
        } else {
            ESP_LOGW(TAG, "PN532 SAMConfiguration 失败: %s (n=%d)",
                     esp_err_to_name(se), sn);
        }

        /* GetGeneralStatus (0x04): 诊断 RF 字段/错误标志
         * 响应: D5 05 Err Field NbTg Tg
         * 用于判断 RF 前端是否正常起振 (Field=1 表示有 RF 场) */
        uint8_t gs_cmd[] = {0x04};
        uint8_t gs_resp[8] = {0};
        int gn = -1;
        esp_err_t ge = nfc_transact(gs_cmd, sizeof(gs_cmd), gs_resp,
                                    sizeof(gs_resp), &gn,
                                    pdMS_TO_TICKS(NFC_LOCK_TIMEOUT_MS));
        if (ge == ESP_OK && gn >= 2) {
            ESP_LOGI(TAG, "PN532 GeneralStatus: Err=0x%02X Field=%d (n=%d)",
                     gs_resp[0], gs_resp[1], gn);
        } else {
            ESP_LOGW(TAG, "PN532 GeneralStatus 失败: %s (n=%d)",
                     esp_err_to_name(ge), gn);
        }
    } else {
        /* 额外诊断: 只发地址不写数据, 直接读 1 字节。
         * 若这里仍 NACK, 说明芯片连自己的 I2C 地址都不应答,
         * 与命令帧内容无关 -> 问题锁定在供电/复位/时钟/焊接 */
        s_status_byte = 0;
        esp_err_t e;
        i2c_cmd_handle_t h = nfc_link_begin();
        if (h == NULL) {
            e = ESP_ERR_NO_MEM;   /* 静态缓冲异常, 跳过探测 */
        } else {
            i2c_master_start(h);
            i2c_master_write_byte(h, (PN532_I2C_ADDR << 1) | I2C_MASTER_READ, true);
            i2c_master_read(h, &s_status_byte, 1, I2C_MASTER_LAST_NACK);
            i2c_master_stop(h);
            e = i2c_master_cmd_begin(I2C_MASTER_NUM, h, pdMS_TO_TICKS(100));
            i2c_cmd_link_delete_static(h);
        }
        ESP_LOGW(TAG, "未读到 PN532 固件版本 (检查连线/地址)");
        ESP_LOGW(TAG, "PN532 地址探测: err=%s(%d) 读到status=0x%02X RST=%d IRQ=%d",
                 esp_err_to_name(e), (int)e, s_status_byte,
                 gpio_get_level(PIN_NFC_RST), gpio_get_level(PIN_NFC_IRQ));
        return ESP_ERR_NOT_FOUND;   /* P2-19: 芯片不在线, UI 显示"NFC 未连接" */
    }

    return ESP_OK;
}

/* ---------------- 卡片检测 ---------------- */

static void (*s_card_cb)(const uint8_t *uid, uint8_t uid_len) = NULL;
static void (*s_leave_cb)(void) = NULL;   /* P2-37: 真离场回调(在检测任务上下文调用) */
static esp_err_t (*s_manual_cb)(const char *uid_hex) = NULL;  /* APP 手动触发(在 nfc_card 任务上下文) */

void nfc_set_card_callback(void (*cb)(const uint8_t *uid, uint8_t uid_len))
{
    s_card_cb = cb;
}

void nfc_set_card_leave_callback(void (*cb)(void))
{
    s_leave_cb = cb;
}

/* ---------------- 卡片回调派发 ----------------
 * 回调(nfc_action)内部要做 NDEF 解析、文件读写、snprintf、LVGL 交互,
 * 栈需求远超 nfc_task 的 4KB, 直接在检测任务里调用会栈溢出重启。
 * 因此改用独立任务执行, 栈从 PSRAM 分配(内部 RAM 剩余不足)。 */
typedef struct {
    uint8_t len;
    uint8_t uid[10];
    bool manual;              /* true = APP 手动触发事件(uid 字段无效) */
    char uid_hex[42];         /* 协议上限 41B(UID1+UID2), 留 1B NUL */
} nfc_card_evt_t;

/* 卡片处理任务栈: 原本 8KB 在播放音频时不够。
 * 8KB 仅够 WAV 路径的 fopen/VFS/FATFS; 但 MP3 解码(drmp3_init_file 调用链比 WAV 深
 * 得多)会溢出栈、踩坏栈上的队列句柄, 触发 xQueueIsQueueFullFromISR 断言并 PANIC 重启,
 * 表现就是"刷卡直接崩、连 GIF 都不切"。32KB 给 MP3 解码 + stdio 留足余量
 * (PSRAM 共 8MB, 32KB 微不足道)。 */
#define NFC_CARD_STACK   (32 * 1024)
#define NFC_CARD_Q_LEN   4

static QueueHandle_t s_card_q = NULL;

static void nfc_card_worker(void *arg)
{
    (void)arg;
    nfc_card_evt_t evt;
    while (1) {
        if (xQueueReceive(s_card_q, &evt, portMAX_DELAY) == pdTRUE) {
            if (evt.manual) {
                /* APP 手动触发: 与真实刷卡同一个工作线程, 但走 nfc_action_execute_uid */
                if (s_manual_cb) s_manual_cb(evt.uid_hex);
            } else if (s_card_cb) {
                s_card_cb(evt.uid, evt.len);
            }
        }
    }
}

void nfc_set_manual_uid_callback(esp_err_t (*cb)(const char *uid_hex))
{
    s_manual_cb = cb;
}

esp_err_t nfc_post_manual_uid(const char *uid_hex)
{
    if (uid_hex == NULL) return ESP_ERR_INVALID_ARG;
    if (s_card_q == NULL) return ESP_ERR_INVALID_STATE;
    size_t n = strlen(uid_hex);
    if (n == 0 || n >= 42) return ESP_ERR_INVALID_ARG;
    nfc_card_evt_t evt = {0};
    evt.manual = true;
    memcpy(evt.uid_hex, uid_hex, n + 1);
    /* 非阻塞: BLE/GATTS 回调里绝不能再跑动作分发 */
    return (xQueueSend(s_card_q, &evt, 0) == pdTRUE) ? ESP_OK : ESP_ERR_TIMEOUT;
}

/**
 * @brief 被动轮询并读取一张 ISO14443A 卡片的 UID
 *
 * InListPassiveTarget 命令载荷: {0x4A, MaxTg=0x01, BaudRate=0x00(106kbps Type A)}
 * 应答 (去掉 TFI 0xD5 后) 布局:
 *   [0]=0x4B, [1]=NbTg, [2]=Tg, [3..4]=SENS_RES, [5]=SEL_RES,
 *   [6]=NFCIDLen, [7..]=NFCID(UID)
 */
esp_err_t nfc_read_passive_target(uint8_t *uid, uint8_t *uid_len)
{
    if (uid == NULL || uid_len == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    /* 轮询用 0 超时取锁: NDEF 读写序列持锁时立即让路, 绝不等待, 也不阻塞
     * 检测任务。返回 ESP_ERR_TIMEOUT 与"无卡"(ESP_ERR_NOT_FOUND) 区分,
     * nfc_task 据此不把本次跳过计入失败连击(否则会把正在读写的卡误判离场)。 */
    if (nfc_lock(0) != ESP_OK) {
        return ESP_ERR_TIMEOUT;
    }

    uint8_t cmd[] = {0x4A, 0x01, 0x00};
    uint8_t resp[64] = {0};
    int n = -1;
    esp_err_t result = ESP_ERR_NOT_FOUND;

    do {
        if (nfc_transact_locked(cmd, sizeof(cmd), resp, sizeof(resp), &n) != ESP_OK) {
            result = ESP_ERR_INVALID_RESPONSE;
            break;
        }
        /* 响应载荷布局 (已跳过 TFI=D5 和 cmd=4B):
         *   [0]=NbTg, [1]=Tg, [2..3]=SENS_RES, [4]=SEL_RES,
         *   [5]=NFCIDLen, [6..]=NFCID(UID) */
        if (n < 6) break;

        /* 调试: 打印响应原始字节 (便于排查 NbTg/UID 偏移) */
        char dbg[128] = {0};
        int pos = 0;
        for (int i = 0; i < n && i < 16 && pos < (int)sizeof(dbg) - 4; i++) {
            pos += snprintf(dbg + pos, sizeof(dbg) - pos, "%02X ", resp[i]);
        }
        ESP_LOGD(TAG, "InListPassiveTarget resp(%dB): %s", n, dbg);

        /* NbTg=0 表示本轮未检测到卡片 */
        if (resp[0] == 0) break;

        uint8_t nfcid_len = resp[5];
        if (nfcid_len == 0 || nfcid_len > 10) {
            ESP_LOGW(TAG, "卡片响应异常 NbTg=%d NFCIDLen=%d", resp[0], nfcid_len);
            break;
        }
        /* P2-20: UID 字段必须整段落在实际响应长度内。原来只判 n<6, 当
         * n==6 而 NFCIDLen 声称 10 时, resp[6..] 是零填充/残留, 会把无效
         * UID 上报出去(匹配错规则); 此处直接按长度拒绝, 避免误触发。 */
        if (6 + (int)nfcid_len > n) {
            ESP_LOGW(TAG, "卡片响应长度不足: n=%d NFCIDLen=%d, 丢弃本次读取",
                     n, nfcid_len);
            break;
        }

        memcpy(uid, &resp[6], nfcid_len);
        *uid_len = nfcid_len;
        s_active_tg = resp[1];   /* 记录逻辑目标号, 供 InDataExchange 使用 */

        /* 卡型诊断: 同一张卡只打印一次。SEL_RES(SAK)=0x00 多为 NTAG/Ultralight
         * (可写 NDEF, 支持 APP 写唯一 ID); 0x08 为 MIFARE Classic(本固件无认证,
         * 不能写)。仅用于选型判断, 不影响读卡流程。 */
        static uint8_t log_uid[10];
        static uint8_t log_len = 0, log_sens = 0, log_sel = 0;
        if (nfcid_len != log_len || memcmp(uid, log_uid, nfcid_len) != 0 ||
            resp[2] != log_sens || resp[4] != log_sel) {
            ESP_LOGI(TAG, "卡型: SENS_RES=%02X%02X SEL_RES=%02X (%s)",
                     resp[2], resp[3], resp[4],
                     (resp[4] == 0x00) ? "NTAG/Ultralight, 可写 NDEF"
                                       : "MIFARE Classic/其他, 不支持写入");
            memcpy(log_uid, uid, nfcid_len);
            log_len = nfcid_len;
            log_sens = resp[2];
            log_sel = resp[4];
        }

        char uidstr[32] = {0};
        for (uint8_t i = 0; i < nfcid_len; i++) {
            snprintf(uidstr + i * 3, sizeof(uidstr) - i * 3, "%02X ", uid[i]);
        }
        ESP_LOGD(TAG, "检测到卡片 UID: %s(NbTg=%d Tg=%d)", uidstr, resp[0], resp[1]);
        result = ESP_OK;
    } while (0);

    nfc_unlock();
    return result;
}

/* 同卡重复上报守护窗(ms): 天线带病时读卡会间歇性失败, 连续 2 次失败(仅 60ms)
 * 就把 card_present 错误复位, 贴着的同一张卡被当作"重新刷入"再次上报,
 * 导致 execute_action 重演(GIF 重载 + audio_play_file 先掐掉正在播的音频再从头播,
 * 即"播 1 秒就断、断断续续")。窗口内的同 UID 事件直接吞掉;
 * 正常"拿开再刷"的间隔远大于此, 不受影响。 */
#define NFC_RETRIG_GUARD_MS 1200

/* P2-37: 真离场判定阈值。30ms 空轮询下 10 次 ≈ 300ms 未读到才算卡已拿开;
 * 仅 2 次(60ms)就发离场事件会让 PN532 偶发丢帧把正在播的视频/音频误停。 */
#define NFC_LEAVE_FAIL_STREAK 10

static void nfc_task(void *arg)
{
    (void)arg;

    uint8_t uid[10];
    uint8_t uid_len;
    uint8_t last_uid[10] = {0};
    uint8_t last_len = 0;
    bool card_present = false;
    bool card_seen = false;     /* P2-37: 本轮是否真的读到过卡(离场事件只在"见→无"发一次) */
    int fail_streak = 0;
    uint32_t absent_since_ms = 0;   /* 判定离场的时刻, 用于区分毛刺与真实移走 */
    /* 守护窗状态: 最近一次真正上报的 UID + 时间戳 */
    uint8_t evt_last_uid[10] = {0};
    uint8_t evt_last_len = 0;
    uint32_t evt_last_ms = 0;

#ifdef CONFIG_ESP_TASK_WDT_EN
    /* 常驻任务注册看门狗: 本任务卡死则刷卡功能静默失效, 用户无从察觉 */
    esp_task_wdt_add(NULL);
#endif
    ESP_LOGI(TAG, "NFC 检测任务已启动");
    while (1) {
#ifdef CONFIG_ESP_TASK_WDT_EN
        esp_task_wdt_reset();
#endif
        /* 内存闸门(最大连续 DMA 块 + 滞回): 命令链/帧缓冲已静态预分配,
         * 动作期零堆分配, 分配失败崩溃路径已消除。因此内存不足只降级
         * (缩短 I2C 应答分包、降低空轮询密度), 不再暂停动作 —— 旧逻辑按
         * 内部堆总空闲 <3KB 硬停, 动作前只剩 2.5KB 时会永远卡在暂停分支。 */
        bool degraded = nfc_mem_probe();
        esp_err_t ret = nfc_read_passive_target(uid, &uid_len);
        if (ret == ESP_OK) {
            fail_streak = 0;
            /* 去抖: 同一张卡在停留期间只触发一次, 直到卡片移走 */
            bool same = (uid_len == last_len) && (memcmp(uid, last_uid, uid_len) == 0);
            if (!card_present || !same) {
                bool evt_same = (uid_len == evt_last_len) &&
                                (memcmp(uid, evt_last_uid, uid_len) == 0);
                uint32_t now_ms = (uint32_t)esp_log_timestamp();
                /* 毛刺恢复: 卡片"离场"不足 2s 又被读到 = PN532 偶发丢帧(卡没动),
                 * 不是新的刷卡 —— 不重触发, 否则正在播的音频/视频会被从头重启
                 * (实测表现为"播放时好时坏")。真实移走再贴(离场 >= 2s)才重新触发。 */
                uint32_t absent_ms = absent_since_ms ? (now_ms - absent_since_ms) : 0xFFFFFFFFu;
                if (!card_present && evt_same && absent_ms < 2000 &&
                    (now_ms - evt_last_ms) >= NFC_RETRIG_GUARD_MS) {
                    /* 恢复在场状态, 不上报事件(音频/视频继续播放不打断) */
                    memcpy(last_uid, uid, uid_len);
                    last_len = uid_len;
                    card_present = true;
                    card_seen = true;
                    fail_streak = 0;
                    evt_last_ms = now_ms;
                    vTaskDelay(pdMS_TO_TICKS(120));
                    continue;
                }
                if (evt_same && (now_ms - evt_last_ms) < NFC_RETRIG_GUARD_MS) {
                    /* 抑制重复触发, 只刷新守护窗(卡仍在场, 后续丢读再恢复也不重报) */
                    evt_last_ms = now_ms;
                } else {
                    nfc_card_evt_t evt;
                    evt.len = (uid_len > sizeof(evt.uid)) ? (uint8_t)sizeof(evt.uid) : uid_len;
                    memcpy(evt.uid, uid, evt.len);
                    if (xQueueSend(s_card_q, &evt, 0) != pdTRUE) {
                        ESP_LOGW(TAG, "卡片事件队列已满, 丢弃本次事件");
                    }
                    evt_last_ms = now_ms;
                    memcpy(evt_last_uid, uid, uid_len);
                    evt_last_len = uid_len;
                }
                memcpy(last_uid, uid, uid_len);
                last_len = uid_len;
                card_present = true;
                card_seen = true;
            }
            vTaskDelay(pdMS_TO_TICKS(120)); /* 卡片在场: 原 400ms 太慢, 短贴期间几乎采不到样 */
        } else if (ret == ESP_ERR_TIMEOUT) {
            /* 总线被 NDEF 读写序列占用(轮询取锁失败): 本轮跳过, 不累加
             * fail_streak —— 该卡正在被读写, 绝不能误判为"已离场" */
            vTaskDelay(pdMS_TO_TICKS(30));
        } else {
            /* 克隆芯片偶发丢帧: 连续 2 次失败才判定卡片移走,
             * 否则静止的卡会被反复重复触发回调 */
            if (++fail_streak >= 2) {
                if (card_present) absent_since_ms = (uint32_t)esp_log_timestamp();
                card_present = false;
                last_len = 0;
            }
            /* P2-37: 真离场事件(见→无 只发一次)。放在 >=2 的毛刺判定之后、用独立的
             * 更长阈值, 这样 60~300ms 的偶发丢帧不会停播, 真拿开约 300ms 后停止。 */
            if (fail_streak == NFC_LEAVE_FAIL_STREAK && card_seen) {
                card_seen = false;
                if (s_leave_cb) s_leave_cb();
            }
            vTaskDelay(pdMS_TO_TICKS(degraded ? 60 : 30));  /* 空轮询: 原 150ms。
                                             * 短贴之所以抓不到, 就因为卡只在
                                             * nfc_read_passive_target() 真正读的那一瞬
                                             * 才可能被采到, 其余时间全在延时里空转。
                                             * 压到 30ms 后 ~150ms 的短贴也能命中。
                                             * 代价: 空轮询 I2C 次数 ×5, 但换来了可用性。
                                             * 降级模式放慢到 60ms: 少一半事务与中断,
                                             * 仍足够覆盖常见贴卡时长。*/
        }
    }
}

esp_err_t nfc_start_task(void)
{
    static bool started = false;
    if (started) {
        return ESP_OK;
    }
    started = true;

    s_card_q = xQueueCreate(NFC_CARD_Q_LEN, sizeof(nfc_card_evt_t));
    if (s_card_q == NULL) {
        ESP_LOGE(TAG, "卡片事件队列创建失败");
        return ESP_ERR_NO_MEM;
    }

    /* 卡片处理任务: 优先级低于检测任务。
     * 栈放内部 RAM(放不下降到 16KB, 再不行退回 PSRAM 并告警)。注意: 该任务历史上
     * 会在动作链里直接 nvs_change_img / backlight_set_percent 写 flash, 栈在 PSRAM
     * 时会命中 spi_flash_disable... 断言重启; 现在这些落盘已统一转交 nfc_action.c 的
     * nfc_persist 任务(内部 RAM 栈), 因此退回 PSRAM 只影响性能, 不再触发该重启。 */
    BaseType_t r2 = xTaskCreateWithCaps(nfc_card_worker, "nfc_card",
                                        NFC_CARD_STACK, NULL, 4, NULL,
                                        MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (r2 != pdPASS) {
        r2 = xTaskCreateWithCaps(nfc_card_worker, "nfc_card",
                                 NFC_CARD_STACK / 2, NULL, 4, NULL,
                                 MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (r2 != pdPASS) {
        r2 = xTaskCreateWithCaps(nfc_card_worker, "nfc_card",
                                 NFC_CARD_STACK, NULL, 4, NULL,
                                 MALLOC_CAP_SPIRAM);
        if (r2 == pdPASS) {
            ESP_LOGW(TAG, "内部 RAM 不足, NFC 卡片任务栈退回 PSRAM(存在缓存禁用窗口重启风险)");
        }
    }
    if (r2 != pdPASS) {
        ESP_LOGE(TAG, "卡片处理任务创建失败");
        return ESP_ERR_NO_MEM;
    }

    BaseType_t r = xTaskCreate(nfc_task, "nfc_task", 4096, NULL, 5, NULL);
    return (r == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}

bool nfc_is_ready(void)
{
    return s_nfc_ready;
}

/* ==================== NTAG/NDEF 扩展 ==================== */

/* InDataExchange: 与已激活的卡片交换数据
 * 命令格式: InDataExchange(0x40) + Tg(1B) + data
 * 要求调用方已持有 s_nfc_mutex(NDEF 多页序列内部使用)。 */
static esp_err_t nfc_in_data_exchange_locked(const uint8_t *data, uint8_t len,
                                             uint8_t *resp, uint8_t *resp_len)
{
    if (data == NULL || resp == NULL || resp_len == NULL || len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t maxlen = *resp_len;
    if (maxlen == 0) return ESP_ERR_INVALID_ARG;

    uint8_t cmd[2 + 64];
    if (len > 64) return ESP_ERR_INVALID_SIZE;
    cmd[0] = 0x40;            /* InDataExchange */
    cmd[1] = s_active_tg;     /* 逻辑目标号(读锁内读取, 不会被轮询改掉) */
    memcpy(&cmd[2], data, len);

    uint8_t buf[80];
    int n = -1;
    if (nfc_transact_locked(cmd, len + 2, buf, sizeof(buf), &n) != ESP_OK) {
        return ESP_FAIL;
    }
    if (n < 1) return ESP_FAIL;
    /* nfc_read_response() 返回的 payload 已剥离 TFI(0xD5) 与响应命令码(0x41),
     * 因此 buf[0] 就是 InDataExchange 的 Status(0x00=成功), 数据从 buf[1] 起。
     * 原实现把 buf[0] 当命令码 0x41 校验、数据从 buf[2] 起, 导致每次交换都判失败,
     * NDEF 读取永远 ESP_FAIL, 刷卡只能退回物理 UID(同批克隆卡无法区分)。 */
    if (buf[0] != 0x00) {
        ESP_LOGW(TAG, "InDataExchange 失败: PN532 状态=0x%02X (n=%d)", buf[0], n);
        return ESP_FAIL;
    }
    uint8_t avail = (uint8_t)(n - 1);
    if (avail > maxlen) avail = maxlen;
    memcpy(resp, &buf[1], avail);
    *resp_len = avail;
    return ESP_OK;
}

esp_err_t nfc_in_data_exchange(const uint8_t *data, uint8_t len,
                                uint8_t *resp, uint8_t *resp_len)
{
    if (nfc_lock(pdMS_TO_TICKS(NFC_LOCK_TIMEOUT_MS)) != ESP_OK) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t ret = nfc_in_data_exchange_locked(data, len, resp, resp_len);
    nfc_unlock();
    return ret;
}

/* 读 NTAG 指定页: READ 命令 0x30, 返回连续 4 页 = 16 字节
 * 要求调用方已持有 s_nfc_mutex。 */
static esp_err_t ntag_read_page_locked(uint8_t page, uint8_t buf[16])
{
    if (buf == NULL) return ESP_ERR_INVALID_ARG;
    uint8_t cmd[2] = {0x30, page};
    uint8_t resp[20] = {0};
    uint8_t resp_len = sizeof(resp);
    esp_err_t ret = nfc_in_data_exchange_locked(cmd, 2, resp, &resp_len);
    if (ret != ESP_OK) return ret;
    if (resp_len < 16) return ESP_ERR_INVALID_RESPONSE;
    memcpy(buf, resp, 16);
    return ESP_OK;
}

esp_err_t ntag_read_page(uint8_t page, uint8_t buf[16])
{
    if (buf == NULL) return ESP_ERR_INVALID_ARG;
    if (nfc_lock(pdMS_TO_TICKS(NFC_LOCK_TIMEOUT_MS)) != ESP_OK) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t ret = ntag_read_page_locked(page, buf);
    nfc_unlock();
    return ret;
}

/* 写 NTAG 指定页: WRITE 命令 0xA2, 4 字节数据, 响应 ACK(0x0A)
 * 要求调用方已持有 s_nfc_mutex。 */
static esp_err_t ntag_write_page_locked(uint8_t page, const uint8_t data[4])
{
    if (data == NULL) return ESP_ERR_INVALID_ARG;
    uint8_t cmd[6] = {0xA2, page, data[0], data[1], data[2], data[3]};
    uint8_t resp[4] = {0};
    uint8_t resp_len = sizeof(resp);
    esp_err_t ret = nfc_in_data_exchange_locked(cmd, 6, resp, &resp_len);
    if (ret != ESP_OK) return ret;
    /* ACK = 0x0A */
    if (resp_len < 1 || resp[0] != 0x0A) return ESP_FAIL;
    return ESP_OK;
}

esp_err_t ntag_write_page(uint8_t page, const uint8_t data[4])
{
    if (data == NULL) return ESP_ERR_INVALID_ARG;
    if (nfc_lock(pdMS_TO_TICKS(NFC_LOCK_TIMEOUT_MS)) != ESP_OK) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t ret = ntag_write_page_locked(page, data);
    nfc_unlock();
    return ret;
}

/* ---- NDEF 解析 ---- */

/* NDEF URI 前缀表(标准 NFC Forum URI identifier codes) */
static const char *uri_prefix_table[36] = {
    "",                         /* 0x00 */
    "http://www.",              /* 0x01 */
    "https://",                 /* 0x02 */
    "http://",                  /* 0x03 */
    "https://",                 /* 0x04 */
    "tel:",                     /* 0x05 */
    "mailto:",                  /* 0x06 */
    "ftp://anonymous:anonymous@",/* 0x07 */
    "ftp://ftp.",               /* 0x08 */
    "ftps://",                  /* 0x09 */
    "sftp://",                  /* 0x0A */
    "smb://",                   /* 0x0B */
    "nfs://",                   /* 0x0C */
    "ftp://",                   /* 0x0D */
    "dav://",                   /* 0x0E */
    "news:",                    /* 0x0F */
    "telnet://",                /* 0x10 */
    "imap:",                    /* 0x11 */
    "rtsp://",                  /* 0x12 */
    "urn:",                     /* 0x13 */
    "pop:",                     /* 0x14 */
    "sip:",                     /* 0x15 */
    "sips:",                    /* 0x16 */
    "tftp:",                    /* 0x17 */
    "btspp://",                 /* 0x18 */
    "btl2cap://",               /* 0x19 */
    "btgoep://",                /* 0x1A */
    "tcpobex://",               /* 0x1B */
    "irdaobex://",              /* 0x1C */
    "file://",                  /* 0x1D */
    "urn:epc:id:",              /* 0x1E */
    "urn:epc:tag:",             /* 0x1F */
    "urn:epc:pat:",             /* 0x20 */
    "urn:epc:raw:",             /* 0x21 */
    "urn:epc:",                 /* 0x22 */
    "urn:nfc:",                 /* 0x23 */
};

/* 从原始 NDEF 消息(已去掉 TLV 包装)解析第一条 Text/URI 记录 */
static esp_err_t ndef_parse_message(const uint8_t *msg, uint8_t msg_len, ndef_record_t *out)
{
    if (msg == NULL || out == NULL || msg_len < 3) {
        return ESP_ERR_INVALID_ARG;
    }

    uint16_t idx = 0;   /* P3-42: 用 16bit 防止 type_len/id_len 累加时 uint8 回绕 */
    /* 记录头: MB ME CF SR IL TNF(3bit) */
    uint8_t header = msg[idx++];
    bool sr = (header & 0x10) != 0;   /* Short Record */
    bool il = (header & 0x08) != 0;   /* ID Length present */
    uint8_t tnf = header & 0x07;      /* Type Name Formant */

    uint8_t type_len = msg[idx++];
    uint8_t id_len = 0;
    if (il) {
        if (idx >= msg_len) return ESP_ERR_INVALID_RESPONSE;
        id_len = msg[idx++];
    }
    uint32_t payload_len = 0;
    if (sr) {
        if (idx >= msg_len) return ESP_ERR_INVALID_RESPONSE;
        payload_len = msg[idx++];
    } else {
        if (idx + 4 > msg_len) return ESP_ERR_INVALID_RESPONSE;
        payload_len = (msg[idx] << 24) | (msg[idx+1] << 16) |
                      (msg[idx+2] << 8) | msg[idx+3];
        idx += 4;
    }

    /* P3-42: Type/ID 长度累加前先校验, 防止 idx 越过 msg_len 后继续读 */
    if ((uint32_t)idx + type_len + id_len > msg_len) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    /* Type */
    idx += type_len;
    /* ID */
    idx += id_len;

    if (idx + payload_len > msg_len) {
        return ESP_ERR_INVALID_RESPONSE;
    }

    const uint8_t *payload = &msg[idx];

    /* TNF=1 (NFC Forum Well-Known Type), Type='T'(0x54) = Text */
    if (tnf == 1 && type_len == 1 && msg[idx - type_len] == 0x54) {
        if (payload_len < 2) return ESP_ERR_INVALID_RESPONSE;
        uint8_t status = payload[0];
        uint8_t lang_len = status & 0x3F;
        if (1 + lang_len >= payload_len) return ESP_ERR_INVALID_RESPONSE;
        uint8_t text_len = payload_len - 1 - lang_len;
        if (text_len >= sizeof(out->text)) text_len = sizeof(out->text) - 1;
        memcpy(out->text, &payload[1 + lang_len], text_len);
        out->text[text_len] = '\0';
        out->type = NDEF_TEXT;
        return ESP_OK;
    }

    /* TNF=1, Type='U'(0x55) = URI */
    if (tnf == 1 && type_len == 1 && msg[idx - type_len] == 0x55) {
        if (payload_len < 1) return ESP_ERR_INVALID_RESPONSE;
        uint8_t prefix_code = payload[0];
        const char *prefix = "";
        if (prefix_code < 36) {
            prefix = uri_prefix_table[prefix_code];
        }
        uint8_t uri_len = payload_len - 1;
        int prefix_len = (int)strlen(prefix);
        if (prefix_len + uri_len >= (int)sizeof(out->text)) {
            uri_len = sizeof(out->text) - 1 - prefix_len;
        }
        memcpy(out->text, prefix, prefix_len);
        memcpy(out->text + prefix_len, &payload[1], uri_len);
        out->text[prefix_len + uri_len] = '\0';
        out->type = NDEF_URI;
        return ESP_OK;
    }

    /* TNF=2 (Media), 不解析但可扩展 */
    out->type = NDEF_NONE;
    return ESP_ERR_NOT_FOUND;
}

#define NDEF_MSG_CAP 128

/* 读 NDEF 消息的 I2C 部分: 要求调用方已持有 s_nfc_mutex。
 * 成功时把去掉 TLV 包装的 NDEF 消息写入 msg_buf 并回填长度;
 * 解析在释放锁之后由 ndef_read 完成, 持锁期间不做解析/字符串处理。 */
static esp_err_t ndef_read_locked(uint8_t *msg_buf, uint16_t *msg_len_out)
{
    /* 读页 3: Capability Container */
    uint8_t cc_buf[16] = {0};
    if (ntag_read_page_locked(3, cc_buf) != ESP_OK) {
        return ESP_FAIL;
    }
    /* CC[0] 应为 0xE1 (NFC Forum magic) */
    if (cc_buf[0] != 0xE1) {
        return ESP_ERR_NOT_FOUND;   /* 非 NDEF 卡 */
    }

    /* 读页 4 开始: NDEF Message TLV */
    uint8_t page_buf[16] = {0};
    if (ntag_read_page_locked(4, page_buf) != ESP_OK) {
        return ESP_FAIL;
    }

    /* 查找 NDEF Message TLV (0x03) */
    /* 用 16 位索引: 8 位累加会回绕(tlv_idx+2+len 最长 272), 恶意卡可造死循环 */
    uint16_t tlv_idx = 0;
    while (tlv_idx < 16 && page_buf[tlv_idx] != 0x03) {
        if (page_buf[tlv_idx] == 0xFE) {
            return ESP_ERR_NOT_FOUND;   /* 终止符, 无 NDEF */
        }
        /* 跳过其他 TLV */
        if (page_buf[tlv_idx] == 0x00) {
            tlv_idx++;
            continue;
        }
        /* 非 NDEF TLV: 解析长度并跳过 */
        if (page_buf[tlv_idx] == 0xFF) {
            /* 3 字节长度格式: 0xFF + 2B BE 长度 */
            if (tlv_idx + 3 > 16) break;   /* 跨页, 简化处理 */
            uint16_t tlv_len = ((uint16_t)page_buf[tlv_idx + 1] << 8) |
                               page_buf[tlv_idx + 2];
            tlv_idx += 3 + tlv_len;
            if (tlv_idx >= 16) break;   /* 累加越页, 交由循环外翻页处理 */
        } else {
            /* 长度字节须在页内: tlv_idx==15 时读 page_buf[16] 会越栈 1 字节 */
            if (tlv_idx + 1 >= 16) {
                tlv_idx = 16;           /* 视为跨页, 交由循环外翻页处理 */
                break;
            }
            tlv_idx += 2 + page_buf[tlv_idx + 1];
            if (tlv_idx >= 16) break;   /* 累加越页, 防回绕死循环 */
        }
    }
    /* READ(0x30) 一次返回 4 页 = 16 字节, 所以"续读页"必须跳过已读过的 4 页,
     * 否则会把已收集的字节再读一遍拼进消息(实测 "ID=F2F4648D" 变成
     * "ID=F2F4648DID=F2F4648D", 匹配键超长被丢弃, 刷卡退回物理 UID)。 */
    uint8_t next_page = 8;   /* 页 4 的读已覆盖页 4~7, 续读从页 8 起 */
    if (tlv_idx >= 16) {
        /* 需要读更多页寻找 NDEF TLV, 简化处理: 读页 5 */
        if (ntag_read_page_locked(5, page_buf) != ESP_OK) return ESP_FAIL;
        if (page_buf[0] != 0x03) return ESP_ERR_NOT_FOUND;
        /* P2-18: 回退分支必须跳过本页第 0 字节的 0x03 标签, 否则会把标签值
         * 当成长度(得到 3), 且从 start=1 起收集, 交给 ndef_parse_message 必然
         * 解析失败; 同时续读页应顺延到页 9(页 5 的读覆盖页 5~8)。 */
        tlv_idx = 1;
        next_page = 9;
    } else {
        tlv_idx++;  /* 跳过 0x03 标签 */
        if (tlv_idx >= 16) {
            /* 0x03 位于页尾时长度字段在下一页, 当前实现不支持, 返回错误 */
            return ESP_ERR_INVALID_RESPONSE;
        }
    }

    /* TLV 长度: 单字节或 0xFF + 2B BE 大端 */
    uint16_t ndef_len;
    uint8_t  start;
    if (page_buf[tlv_idx] == 0xFF) {
        /* 3 字节长度格式: 0xFF 0xHH 0xLL */
        if (tlv_idx + 2 >= 16) {
            /* 长度字段跨页, 当前实现不支持, 返回错误 */
            return ESP_ERR_INVALID_RESPONSE;
        }
        ndef_len = ((uint16_t)page_buf[tlv_idx + 1] << 8) | page_buf[tlv_idx + 2];
        start = tlv_idx + 3;
    } else {
        ndef_len = page_buf[tlv_idx];
        start = tlv_idx + 1;
    }

    /* 收集 NDEF 消息(可能跨页) */
    if (ndef_len == 0 || ndef_len > NDEF_MSG_CAP) {
        return ESP_ERR_INVALID_SIZE;
    }
    uint16_t collected = 0;
    /* 从当前页剩余数据开始 */
    uint8_t avail = (start < 16) ? (16 - start) : 0;
    if (avail > 0) {
        uint16_t copy = avail < ndef_len ? avail : ndef_len;
        memcpy(msg_buf, &page_buf[start], copy);
        collected = copy;
    }
    /* 如果不够, 继续读后续页 (起始页见上方 next_page) */
    while (collected < ndef_len && next_page < 40) {
        uint8_t pbuf[16] = {0};
        if (ntag_read_page_locked(next_page, pbuf) != ESP_OK) break;
        uint16_t need = ndef_len - collected;
        uint16_t copy = need < 16 ? need : 16;
        memcpy(&msg_buf[collected], pbuf, copy);
        collected += copy;
        next_page++;
    }

    if (collected < ndef_len) {
        return ESP_ERR_INVALID_RESPONSE;
    }

    *msg_len_out = ndef_len;
    return ESP_OK;
}

esp_err_t ndef_read(ndef_record_t *out)
{
    if (out == NULL) return ESP_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));

    uint8_t msg_buf[NDEF_MSG_CAP] = {0};
    uint16_t msg_len = 0;

    /* 整个多页读序列持一锁: 页间若被轮询插入 InListPassiveTarget, 卡片会被
     * 重新激活并覆盖 s_active_tg, 后续页会读到别的目标/残留 ACK。
     * 锁内只做 I2C 事务; NDEF 解析放到放锁之后。 */
    if (nfc_lock(pdMS_TO_TICKS(NFC_LOCK_TIMEOUT_MS)) != ESP_OK) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t ret = ndef_read_locked(msg_buf, &msg_len);
    nfc_unlock();
    if (ret != ESP_OK) {
        return ret;
    }

    return ndef_parse_message(msg_buf, (uint8_t)msg_len, out);
}

/* ---- NDEF 写入 ---- */

/* 构建 NDEF Text 记录到 buf, 返回总长度 */
static uint8_t ndef_build_text(const char *text, uint8_t *buf, uint8_t buf_size)
{
    /* Payload: status(1) + lang("en" 2) + text
     * P3-42: 用 size_t 计算, 超长时明确返回 0, 不再 uint8 静默截断 */
    uint8_t lang_len = 2;
    size_t text_len = strlen(text);
    size_t payload_len = 1 + lang_len + text_len;

    /* Record: header(1) + type_len(1) + payload_len(1,SR) + type(1) + payload */
    size_t total = 1 + 1 + 1 + 1 + payload_len;
    if (total > buf_size) return 0;
    uint8_t total_u8 = (uint8_t)total;

    uint8_t idx = 0;
    buf[idx++] = 0xD1;   /* MB=1 ME=1 CF=0 SR=1 IL=0 TNF=001(Well-Known) */
    buf[idx++] = 1;       /* Type length */
    buf[idx++] = (uint8_t)payload_len;
    buf[idx++] = 0x54;    /* Type = 'T' */
    buf[idx++] = lang_len; /* Status: UTF-8, lang len=2 */
    buf[idx++] = 'e';
    buf[idx++] = 'n';
    memcpy(&buf[idx], text, text_len);
    return total_u8;
}

/* 构建 NDEF URI 记录 */
static uint8_t ndef_build_uri(const char *uri, uint8_t *buf, uint8_t buf_size)
{
    /* 匹配最短前缀 */
    uint8_t prefix_code = 0;
    const char *suffix = uri;
    for (int i = 1; i < 36; i++) {
        const char *p = uri_prefix_table[i];
        int plen = (int)strlen(p);
        if (strncmp(uri, p, plen) == 0) {
            prefix_code = (uint8_t)i;
            suffix = uri + plen;
            break;
        }
    }
    /* P3-42: 同 text, 用 size_t 计算避免 uint8 静默截断 */
    size_t uri_len = strlen(suffix);
    size_t payload_len = 1 + uri_len;

    size_t total = 1 + 1 + 1 + 1 + payload_len;
    if (total > buf_size) return 0;
    uint8_t total_u8 = (uint8_t)total;

    uint8_t idx = 0;
    buf[idx++] = 0xD1;   /* MB=1 ME=1 CF=0 SR=1 IL=0 TNF=001 */
    buf[idx++] = 1;
    buf[idx++] = (uint8_t)payload_len;
    buf[idx++] = 0x55;   /* Type = 'U' */
    buf[idx++] = prefix_code;
    memcpy(&buf[idx], suffix, uri_len);
    return total_u8;
}

esp_err_t ndef_write_text(const char *text)
{
    if (text == NULL) return ESP_ERR_INVALID_ARG;

    uint8_t ndef_msg[128];
    uint8_t msg_len = ndef_build_text(text, ndef_msg, sizeof(ndef_msg));
    if (msg_len == 0) return ESP_ERR_INVALID_SIZE;

    /* 包装为 NDEF Message TLV: 0x03 + len + msg + 0xFE */
    uint8_t tlv[134];
    uint8_t tlv_len = 0;
    tlv[tlv_len++] = 0x03;
    /* P3-42: msg_len 是 uint8, 恒 <255, 原 else 分支永不可达; 直接写短格式 */
    tlv[tlv_len++] = msg_len;
    memcpy(&tlv[tlv_len], ndef_msg, msg_len);
    tlv_len += msg_len;
    tlv[tlv_len++] = 0xFE;  /* Terminator */

    /* 写入: 从页 4 开始, 每 4 字节一页。
     * 整个多页序列持一锁: 页间若被轮询插入 InListPassiveTarget, 卡片会重新
     * 激活、s_active_tg 被覆盖, 后续页会写到错误目标或丢 ACK。
     * 锁内只有 I2C 事务与 NTAG 要求的 10ms 写间隔, 不做解析/文件/LVGL/音频。 */
    if (nfc_lock(pdMS_TO_TICKS(NFC_LOCK_TIMEOUT_MS)) != ESP_OK) {
        return ESP_ERR_TIMEOUT;
    }
    uint8_t page = 4;
    esp_err_t ret = ESP_OK;
    for (uint8_t i = 0; i < tlv_len; i += 4) {
        uint8_t data[4] = {0};
        uint8_t copy = tlv_len - i;
        if (copy > 4) copy = 4;
        memcpy(data, &tlv[i], copy);
        ret = ntag_write_page_locked(page, data);
        if (ret != ESP_OK) break;
        page++;
        vTaskDelay(pdMS_TO_TICKS(10));  /* NTAG 写需要短暂间隔 */
    }
    nfc_unlock();
    return ret;
}

esp_err_t ndef_write_uri(const char *uri)
{
    if (uri == NULL) return ESP_ERR_INVALID_ARG;

    uint8_t ndef_msg[128];
    uint8_t msg_len = ndef_build_uri(uri, ndef_msg, sizeof(ndef_msg));
    if (msg_len == 0) return ESP_ERR_INVALID_SIZE;

    uint8_t tlv[134];
    uint8_t tlv_len = 0;
    tlv[tlv_len++] = 0x03;
    /* P3-42: msg_len 恒 <255, 删除不可达的长格式分支 */
    tlv[tlv_len++] = msg_len;
    memcpy(&tlv[tlv_len], ndef_msg, msg_len);
    tlv_len += msg_len;
    tlv[tlv_len++] = 0xFE;

    /* 同 ndef_write_text: 多页写序列整体持 NFC 总线锁, 防止轮询插队 */
    if (nfc_lock(pdMS_TO_TICKS(NFC_LOCK_TIMEOUT_MS)) != ESP_OK) {
        return ESP_ERR_TIMEOUT;
    }
    uint8_t page = 4;
    esp_err_t ret = ESP_OK;
    for (uint8_t i = 0; i < tlv_len; i += 4) {
        uint8_t data[4] = {0};
        uint8_t copy = tlv_len - i;
        if (copy > 4) copy = 4;
        memcpy(data, &tlv[i], copy);
        ret = ntag_write_page_locked(page, data);
        if (ret != ESP_OK) break;
        page++;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    nfc_unlock();
    return ret;
}
