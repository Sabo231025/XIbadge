#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/time.h>
#include <errno.h>
#include "sys/stat.h"
#include "dirent.h"
#include "esp_log.h"
#include "esp_bt.h"
#include "esp_heap_caps.h"   /* P4.2: 图传大缓冲显式 PSRAM 分配 */
#include "esp_system.h"      /* 堆内存预检 esp_get_free_heap_size */
#include "esp_gap_ble_api.h"
#include "esp_gatts_api.h"
// #include "esp_bt_defs.h"
#include "esp_bt_main.h"
#include "esp_bt_device.h"
#include "esp_gatt_common_api.h"
#include "esp_mac.h"
#include "esp_app_desc.h"
#include "esp_timer.h"
#include "esp_chip_info.h"
#include "esp_netif.h"
#include "fatfs.h"
#include "gpio.h"
#include "pages.h"
#include "power.h"
#include "ble.h"
#include "ble_protocol.h"   /* 协议常量单一真源(tools/ble_protocol.json 生成), 双端同步 */
#include "video_player.h"   /* video_play_file / video_play_stop (媒体控制服务) */
#include "nfc_action.h"     /* nfc_action_reload / nfc_action_start_capture_ext / capture callback */
#include "audio.h"          /* audio_play_beep (配置服务 cmd_beep) */
#include "backlight.h"      /* backlight_set_percent/set_idle_thresholds (配置服务) */
#include "gif_wallpaper.h"  /* gif_wallpaper_show (通用文件上传 .gif) */
#include "custom.h"         /* custom_set_time_format (配置服务 cmd_time_format) */
#include "nvs.h"            /* 音量持久化 (配置服务 cmd_volume) */
#include "esp_system.h"     /* esp_restart (配置服务 cmd_reboot) */
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"   /* P1-04: 分片重组会话互斥 */
#include "freertos/queue.h"    /* P2-26: BLE 后台动作队列 */


#define APP_ID_PLACEHOLDER 0

/* ---------------- P1-14: BLE 配对安全模式开关 ----------------
 * 0 (默认) = Bonding + Just Works, 与现有 APP(未适配配对码输入)保持完全兼容;
 * 1       = Secure Connections + MITM, 设备 IO 能力为 DISP_ONLY, 由协议栈生成
 *           6 位配对码并通过 PASSKEY_NOTIF 事件显示在屏幕上(见 esp_gap_cb).
 * 开启 1 会改变新配对流程: 老 APP/已配对设备需要重新配对并输入配对码, 在 APP 侧
 * 完成配对码输入 UI 之前不要打开. 该开关只影响新配对, 已存在的绑定不会立即失效,
 * 但安全等级仍取决于对端; 详见审查报告 P1-14. */
#ifndef BLE_PAIRING_REQUIRE_MITM
#define BLE_PAIRING_REQUIRE_MITM 0
#endif

/* 服务/特征 UUID、协议常量均来自 ble_protocol.h (自动生成, 与 APP 端 BleProtocolGen.kt 同源) */

static uint16_t image_service_handle = 0;
static uint16_t image_write_handle = 0;
static uint16_t image_edit_handle = 0;
/* 图传结果回传通道: 0x0B02 具备 notify 属性后, 需挂 CCC(0x2902) 让 APP 订阅。
 * s_img_notify_enabled 由 APP 写 CCC 时置位; 未订阅时结果码只记日志不发送。 */
static uint16_t image_edit_ccc_handle = 0;
static bool     s_img_notify_enabled  = false;
static esp_bt_uuid_t image_edit_ccc_uuid = {
    .len = ESP_UUID_LEN_16, .uuid.uuid16 = BLE_CCC_UUID };
/* P0 修复: IDF v5.5.5 的 esp_ble_gatts_add_char_desc_param_check() 规定,
 * control 非 NULL 且 auto_rsp == ESP_GATT_AUTO_RSP 时, attr_value 必须非 NULL
 * 且 attr_max_len != 0, 否则同步返回 ESP_ERR_INVALID_ARG 且不产生任何 GATT 事件——
 * 建库链会在此静默断裂(表现为手机能配对但连不上)。
 * CCC 内容仍由协议栈自动维护, 这里只是提供一个 2 字节占位缓冲。 */
static uint8_t attr_value_image_edit_ccc[2] = {0};
static esp_attr_value_t char_val_image_edit_ccc = {
    .attr_max_len = 2, .attr_len = 2, .attr_value = attr_value_image_edit_ccc };
static esp_attr_control_t control_image_edit_ccc = { .auto_rsp = ESP_GATT_AUTO_RSP };

/* P1-16: 0xF2 文件列表请求入口(实现在文件后部, 需要 s_voice_gatts_if 等全局) */
static void img_list_request(void);
/* P1-17 (v1.7): 0xF3 读文件 / 0xF4 ACK / 0xF1 删除回执, 实现见文件后部 */
static void img_read_request(const char *name);
static void img_read_on_ack(const uint8_t *v, size_t len);
static void img_read_cancel(void);
static void img_delete_request(const char *name);

static void esp_gap_cb(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param);
static void gatts_event_handler(esp_gatts_cb_event_t event, esp_gatt_if_t gatts_if, esp_ble_gatts_cb_param_t *param);


static const char *CONN_TAG = "CONN_BLE";
static const char device_name[] = BLE_DEVICE_NAME;

/* ---------------- 建库调用统一校验包装 ----------------
 * IDF 的 create_service / add_char / add_char_descr 在参数非法时**同步返回错误码,
 * 且不产生任何 GATT 事件**。本文件建库是"上一事件触发下一服务"的链式结构,
 * 任何一步静默失败都会让后续全部服务缺失 —— 历史上正是 add_char_descr 参数非法
 * 导致 9 个服务未创建, 表现为"手机能配对但 APP 连不上", 日志里却看不到任何错误。
 * 这里统一记录返回值, 让断链点在第一时间暴露。 */
static void ble_gatts_chk(const char *what, const char *who, esp_err_t r)
{
    if (r != ESP_OK) {
        ESP_LOGE(CONN_TAG, "建库失败: %s(%s) 返回 0x%x —— 后续服务将全部缺失",
                 what, who, (unsigned)r);
    }
}
#define GATTS_CREATE_SVC(_if, _id, _n) \
    ble_gatts_chk("create_service", #_id, esp_ble_gatts_create_service(_if, _id, _n))
#define GATTS_ADD_CHAR(_svc, _uuid, _perm, _prop, _val, _ctl) \
    ble_gatts_chk("add_char", #_uuid, \
        esp_ble_gatts_add_char(_svc, _uuid, _perm, _prop, _val, _ctl))
#define GATTS_ADD_DESCR(_svc, _uuid, _perm, _val, _ctl) \
    ble_gatts_chk("add_char_descr", #_uuid, \
        esp_ble_gatts_add_char_descr(_svc, _uuid, _perm, _val, _ctl))

/** 全部 BLE 服务构建完成的标志(建库链最后一环 0x1100 通知服务启动时置位) */
static volatile bool s_gatt_db_ready = false;

static uint16_t conn_id;

static char ble_img_path[64];

typedef struct 
{
    uint8_t type;
    char filename[23];
    uint32_t len;
} Megtype;

/* 图传接收状态机:
 *   isSend=false          -- 空闲, 下一个包应为头包
 *   isSend=true,waitCrc=false -- 收数据包中
 *   isSend=true,waitCrc=true  -- 已收完(isEnd), 等 CRC 尾包校验后才落盘
 * 引入 waitCrc 的原因: 旧实现在收到 isEnd 时立即落盘, 图传中途丢包/错包毫无察觉,
 * 坏图被直接写入 SD 卡并切换显示。改为先校验整文件 CRC32 再落盘。
 *
 * 两种会话模式 (P2):
 *   legacy  -- 头包 26B(旧版 APP): 整图缓存在 RAM, 行为与 P1 前完全一致
 *   resumable -- 头包 27B(flags bit0=1, v1.3 APP): 数据攒满 IMG_FLUSH_SIZE
 *               逐段追加到 SD 临时文件 .tmp_<name>, 断连/丢包后可续传:
 *               APP 重发头包 -> 固件按临时文件大小回 RESUME(offset) -> APP 从 offset 续发 */
typedef struct{
    bool     isSend;
    bool     waitCrc;    /* true: 数据已收完, 等 CRC 尾包 */
    bool     resumable;  /* true: v1.3 断点续传会话(临时文件逐段落盘) */
    FILE    *tmpFile;    /* resumable 会话的临时文件句柄("ab" 追加模式) */
    uint32_t port;       /* 已收字节数 */
    uint8_t  lastSeq;    /* 上一包序号, 初值 0xFF -> 期望首包 seq=0 */
    int64_t  endUs;      /* 收到 isEnd 的时间戳, 用于 CRC 等待超时降级 */
} MegStatus;

Megtype firstMeg;
MegStatus SendStatus = {false, false, false, NULL, 0, 0xFF, 0};

/* ---------------- 图传收尾互斥 (P1-05) ----------------
 * 收尾可由三条路径发起: CRC 尾包(BTC 回调)、3s 超时(esp_timer)、写事件内联超时检查。
 * "进入收尾"必须是**一次性 CAS**: 两条路径同时进入会并行 fclose/rename 并各自 notify。
 * 这里用 portMUX 临界区实现 claim/release, 语义等同原子 test-and-set。
 *
 * 同一把标志也保护"作废/挂起": 收尾作业运行期间它在回读 5MB 临时文件并可能 rename,
 * 若外部 abort/suspend 并发释放 img_data、删除临时文件, 就是 UAF / 中途删文件。
 * 因此外部 abort/suspend 也必须先 claim, claim 失败即让路给收尾作业。 */
static portMUX_TYPE s_img_finish_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool s_img_finishing = false;
/* 临时文件句柄的摘取/关闭也走临界区, 保证任何并发调用只可能 close 一次 */
static portMUX_TYPE s_img_tmp_mux = portMUX_INITIALIZER_UNLOCKED;

/* 原子抢占"收尾权"; 已有收尾在跑返回 false */
static bool img_finish_claim(void)
{
    bool claimed = false;
    portENTER_CRITICAL(&s_img_finish_mux);
    if (!s_img_finishing) {
        s_img_finishing = true;
        claimed = true;
    }
    portEXIT_CRITICAL(&s_img_finish_mux);
    return claimed;
}

/* 释放"收尾权" */
static void img_finish_release(void)
{
    portENTER_CRITICAL(&s_img_finish_mux);
    s_img_finishing = false;
    portEXIT_CRITICAL(&s_img_finish_mux);
}

/* 查询是否有收尾作业在跑 */
static bool img_is_finishing(void)
{
    bool v;
    portENTER_CRITICAL(&s_img_finish_mux);
    v = s_img_finishing;
    portEXIT_CRITICAL(&s_img_finish_mux);
    return v;
}

static bool img_flush_to_tmp(void);   /* 前置声明: img_tx_suspend 会提前用到 */

/* P3.2: CRC 超时定时器 + 降级收尾的前置声明
 * (img_session_end 先于实际定义引用 timer_stop; img_crc_timeout_cb 先于 img_finish_no_crc 定义) */
static void img_crc_timer_stop(void);
static void img_finish_no_crc(void);
static void img_finish_with_crc(const uint8_t *crc_le);
static void img_finish_submit(bool with_crc, const uint8_t *crc_le);

uint8_t *img_data = 0;

/* 断点续传临时文件路径 (".tmp_" 前缀避免被图库/相册遍历逻辑当成正常图片) */
static char ble_img_tmp_path[96];

/* ---------------- 临时文件幂等收尾 (P1-05) ----------------
 * 图传有 5 处以上会关闭/改名/删除 SendStatus.tmpFile 的路径(正常收尾/超时降级/
 * 断连挂起/作废/从头重传)。散落的裸 fclose 只要有一处漏判空, newlib 的 fclose(NULL)
 * 就是 panic。这里统一收口, 保证重复调用安全。 */

/* 幂等关闭临时文件: 临界区里先摘成 NULL 再 fclose。
 * 返回 0 表示成功或本就无句柄可关; 非 0 为 fclose 失败。 */
static int img_tmp_close(void)
{
    FILE *f;
    portENTER_CRITICAL(&s_img_tmp_mux);
    f = SendStatus.tmpFile;
    SendStatus.tmpFile = NULL;
    portEXIT_CRITICAL(&s_img_tmp_mux);
    if (f == NULL) {
        return 0;
    }
    return fclose(f);
}

/* 幂等转正(rename): 成功后清空临时路径, 于是任何路径都不可能对同一 tmp 再做一次
 * rename(第二次调用直接返回 0), 也不会在后续 abort 里把已转正的目标文件删掉。
 * 返回 0 成功; 非 0 失败, 由调用方 abort + remove。 */
static int img_tmp_commit(const char *dst)
{
    if (ble_img_tmp_path[0] == '\0') {
        return 0;   /* 无待转正文件/已转正过 */
    }
    int r = rename(ble_img_tmp_path, dst);
    if (r == 0) {
        ble_img_tmp_path[0] = '\0';
    }
    return r;
}

/* 幂等删除临时文件: 仅 resumable 会话删除(legacy abort 不能误删上次续传进度),
 * 文件不存在时 remove 静默失败。路径缓冲保留, 供"长度超限后原地重开"复用。 */
static void img_tmp_remove(void)
{
    if (SendStatus.resumable && ble_img_tmp_path[0]) {
        remove(ble_img_tmp_path);
    }
}

/* resumable 会话的 SD 落盘缓冲: 攒满一整块再写, 减少逐包小 IO 写放大。
 * 改为运行时从 PSRAM 分配(首次图传时 lazy 分配, 之后常驻):
 * 内部 RAM 仅约 245KB, 要同时供养 Bluedroid/WiFi/LVGL/SD 卡 DMA buffer,
 * 这块 8KB 常驻静态数组没必要占内部 RAM —— 它不参与 DMA(fwrite 内部会再拷进
 * 真正的 DMA buffer)。挪到 PSRAM 后释放出来的内部 RAM 正是 SD DMA 需要的。 */
#define IMG_FLUSH_SIZE (8 * 1024)
static uint8_t *img_flush_buf = NULL;
static size_t  img_flush_len = 0;

/* 确保落盘缓冲已就绪; 失败返回 false */
static bool img_flush_buf_ensure(void)
{
    if (img_flush_buf != NULL) {
        return true;
    }
    img_flush_buf = heap_caps_malloc(IMG_FLUSH_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (img_flush_buf == NULL) {
        img_flush_buf = malloc(IMG_FLUSH_SIZE);
    }
    if (img_flush_buf == NULL) {
        ESP_LOGE(CONN_TAG, "落盘缓冲分配失败(%d 字节)", IMG_FLUSH_SIZE);
        return false;
    }
    return true;
}

/* 内存水位诊断: 内部 RAM / DMA 最大连续块 / PSRAM。
 * 用于定位 "sdmmc: allocate_dma_buf not enough mem" 这类内存不足故障。 */
static void img_mem_dump(const char *where)
{
    ESP_LOGI(CONN_TAG, "[内存] %s: 内部空闲=%uB DMA最大块=%uB PSRAM空闲=%uB",
             where,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

/* 图传会话收尾(不分模式): 释放忙碌锁 + 复位状态。
 * 调用方负责先处理 img_data / tmpFile / 临时文件。 */
static void img_session_end(void)
{
    if (SendStatus.isSend) {
        power_busy_unlock();
    }
    img_crc_timer_stop();   /* P3.2: 正常/异常结束时停止 CRC 超时定时器 */
    SendStatus.isSend = false;
    SendStatus.waitCrc = false;
    SendStatus.port = 0;
}

/* 图传状态彻底重置: 关闭并删除临时文件 + 释放接收缓冲 + 释放忙碌锁。
 * 用于"本次传输作废"场景(CRC 不符/SD 写失败/legacy 断连)。
 * 所有正常/异常退出路径统一走这里, 保证 power_busy_lock/unlock 严格配对,
 * 避免对端中途断连或校验失败时锁泄漏(设备将永远无法进入低功耗)。
 * 仅供收尾作业内部 img_finish_with_crc/img_finish_no_crc 调用;
 * 外部入口是 img_tx_abort(), 它在调用本函数前先与收尾作业互斥。 */
static void img_tx_abort_raw(void)
{
    img_tmp_close();
    img_flush_len = 0;
    /* 仅 resumable 会话才允许删除临时文件: legacy 会话的 abort 若无条件 remove,
     * 会误删上次 v1.3 续传会话遗留的进度文件(路径残留在静态缓冲中) */
    img_tmp_remove();
    if (img_data) {
        free(img_data);
        img_data = NULL;
    }
    img_session_end();
}

/* 外部 abort 入口 (P1-05): 先原子抢占"收尾权"再作废。
 * 若已有收尾作业在跑(可能正在回读 5MB 算 CRC/rename), 直接让路 —— 它会释放
 * img_data、关闭临时文件并结束会话; 若这里并发执行, 会造成 UAF 或中途删文件。
 * 返回 false 表示本次请求被忽略(收尾作业负责完成清理)。 */
static bool img_tx_abort(void)
{
    if (!img_finish_claim()) {
        ESP_LOGW(CONN_TAG, "图传收尾进行中, 忽略 abort 请求(由收尾作业完成清理)");
        return false;
    }
    img_tx_abort_raw();
    img_finish_release();   /* 复位收尾标志: 后续会话仍可正常发起收尾 */
    return true;
}

/* resumable 会话中止但保留进度: 刷盘 + 关文件 + 释放忙碌锁, 临时文件留着下次续传。
 * 用于断连与序号错误——APP 重发头包后固件回 RESUME(offset) 继续传输。
 * 返回 false 表示收尾作业在跑, 本次 suspend 让路(由作业统一完成清理与 notify)。 */
static bool img_tx_suspend(void)
{
    if (!img_finish_claim()) {
        ESP_LOGW(CONN_TAG, "图传收尾进行中, 忽略 suspend 请求(由收尾作业完成清理)");
        return false;
    }
    img_flush_to_tmp();
    img_tmp_close();
    img_flush_len = 0;
    img_session_end();
    img_finish_release();
    return true;
}

/* 断连清理入口: resumable 会话保进度, legacy 会话直接丢弃 */
static void img_tx_on_disconnect(void)
{
    if (SendStatus.resumable) {
        img_tx_suspend();
    } else {
        img_tx_abort();
    }
}

/* ---------------- 临时文件辅助 (stdio 经 VFS 读写 FATFS 分区) ---------------- */

/* 生成临时文件路径: IMG_BASE_PATH/.tmp_<filename> */
static void img_tmp_path_of(const char *filename)
{
    snprintf(ble_img_tmp_path, sizeof(ble_img_tmp_path), IMG_BASE_PATH "/.tmp_%s", filename);
}

/* 查询文件大小; 文件不存在时 *exists=false 并返回 0 */
static size_t img_file_size(const char *path, bool *exists)
{
    *exists = false;
    FILE *f = fopen(path, "rb");
    if (!f) {
        return 0;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fclose(f);
    *exists = true;
    return (sz > 0) ? (size_t)sz : 0;
}

/* SPI 模式 SD 卡写入会偶发 FR_DISK_ERR(映射为 errno=5), 单次失败直接判死太脆。
 * 这里重试若干次再放弃。仅在失败路径上延时, 正常情况零开销。 */
#define IMG_FOPEN_RETRY  3
static FILE *img_fopen_retry(const char *path, const char *mode)
{
    for (int i = 1; i <= IMG_FOPEN_RETRY; i++) {
        FILE *f = fopen(path, mode);
        if (f != NULL) {
            if (i > 1) {
                ESP_LOGW(CONN_TAG, "文件打开重试 %d 次后成功: %s", i - 1, path);
            }
            return f;
        }
        ESP_LOGW(CONN_TAG, "文件打开失败(%d/%d): %s errno=%d",
                 i, IMG_FOPEN_RETRY, path, errno);
        /* 此回调运行在 Bluedroid 的 GATT 事件任务上下文, 但只在失败时阻塞,
         * 单次 20ms、最多 60ms, 远小于连接超时(实测 timeout=500 即 5s) */
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    return NULL;
}

/* 流式计算整文件 CRC32 (与 img_crc32 同多项式, 分块读取避免大文件占 RAM) */
static esp_err_t img_crc32_file(const char *path, uint32_t *out)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        ESP_LOGE(CONN_TAG, "CRC: fopen(rb) 失败 %s (errno=%d)", path, errno);
        return ESP_FAIL;
    }
    /* 读块缓冲不参与 DMA, 放 PSRAM: 避免与 SD 卡的 DMA buffer 争抢紧张的内部 RAM */
    uint8_t *blk = heap_caps_malloc(4096, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!blk) blk = malloc(4096);
    if (!blk) {
        fclose(f);
        return ESP_ERR_NO_MEM;
    }
    uint32_t crc = 0xFFFFFFFFu;
    size_t n;
    size_t total = 0;
    while ((n = fread(blk, 1, 4096, f)) > 0) {
        total += n;
        for (size_t i = 0; i < n; i++) {
            crc ^= blk[i];
            for (int b = 0; b < 8; b++) {
                crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1u)));
            }
        }
    }
    free(blk);
    fclose(f);
    *out = crc ^ 0xFFFFFFFFu;
    /* 诊断: 读回 0 字节会让 CRC 恒为 0, 与"内容损坏"无法区分, 必须打出来 */
    ESP_LOGI(CONN_TAG, "CRC: 读回 %s 共 %u 字节 -> crc=%08lX",
             path, (unsigned)total, (unsigned long)*out);
    return ESP_OK;
}

/* 把落盘缓冲刷入临时文件; 成功返回 true */
static bool img_flush_to_tmp(void)
{
    if (!SendStatus.tmpFile || img_flush_len == 0 || img_flush_buf == NULL) {
        return true;
    }
    /* SPI SD 卡偶发 FR_DISK_ERR 会造成"部分写入"。这里重试补齐剩余部分:
     * 注意不能整块重写 —— 文件以 "ab" 追加模式打开, 重写会把重复数据追加到末尾,
     * 导致文件长度超过声明长度、CRC 必然校验失败。故只补写未落盘的那一截。 */
    size_t done = 0;
    for (int i = 1; i <= 3; i++) {
        size_t w = fwrite(img_flush_buf + done, 1, img_flush_len - done, SendStatus.tmpFile);
        done += w;
        if (done == img_flush_len) {
            break;
        }
        ESP_LOGW(CONN_TAG, "临时文件写入不完整: 已落盘 %u/%u (第 %d 次), 补写剩余",
                 (unsigned)done, (unsigned)img_flush_len, i);
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (done != img_flush_len) {
        ESP_LOGE(CONN_TAG, "临时文件写入失败: %u/%u",
                 (unsigned)done, (unsigned)img_flush_len);
        img_flush_len = 0;
        return false;
    }
    img_flush_len = 0;
    return true;
}

/* 数据追加进落盘缓冲, 攒满整块自动刷盘 */
static bool img_tmp_append(const uint8_t *data, size_t len)
{
    if (img_flush_buf == NULL) {
        return false;
    }
    while (len > 0) {
        size_t space = IMG_FLUSH_SIZE - img_flush_len;
        size_t copy = (len < space) ? len : space;
        memcpy(img_flush_buf + img_flush_len, data, copy);
        img_flush_len += copy;
        data += copy;
        len -= copy;
        if (img_flush_len == IMG_FLUSH_SIZE && !img_flush_to_tmp()) {
            return false;
        }
    }
    return true;
}

/* 图传结果码 IMG_RES_* 来自 ble_protocol.h —— 与 APP 端 BleProtocol.ImageResult 严格一致 */

/* 等待 CRC 尾包的超时: 超时后按"无校验"模式落盘, 兼容不发送 CRC 尾包的旧版 APP。
 * 正常情况下 CRC 尾包紧跟末包到达(毫秒级), 不会触发。 */
#define IMG_CRC_TIMEOUT_US    ((int64_t)IMG_CRC_TIMEOUT_MS * 1000)

/* P3.2: CRC 超时改为 esp_timer 一次性定时器主动触发(替代"下次写事件触发检查").
 * 原被动检查的问题: APP 收完数据后不发 CRC 尾包且不再发任何写 → 忙碌锁/缓冲永久滞留.
 * 新行为: isSend 转为 waitCrc 时启动 3s 一次性定时器, 超时回调直接调 img_finish_no_crc();
 *          正常收到 CRC 尾包或 img_tx_abort 时停止定时器, 避免重复收尾. */
static esp_timer_handle_t s_img_crc_timer = NULL;
static volatile bool s_img_crc_timer_pending = false;
static void img_crc_timeout_cb(void *arg)
{
    (void)arg;
    s_img_crc_timer_pending = false;
    if (SendStatus.isSend && SendStatus.waitCrc) {
        ESP_LOGW(CONN_TAG, "CRC 超时(esp_timer), 按无校验模式收尾");
        /* P1-05: 收尾已由 CRC 尾包路径发起时直接让路, 避免第二次 rename/notify */
        if (!img_is_finishing()) {
            img_finish_submit(false, NULL);
        }
    }
}
static void img_crc_timer_start(void)
{
    if (!s_img_crc_timer) {
        const esp_timer_create_args_t targs = {
            .callback = &img_crc_timeout_cb,
            .name = "img_crc_to"
        };
        if (esp_timer_create(&targs, &s_img_crc_timer) != ESP_OK) {
            ESP_LOGE(CONN_TAG, "CRC 定时器创建失败");
            return;
        }
    }
    if (s_img_crc_timer_pending) {
        esp_timer_stop(s_img_crc_timer); /* 重传场景: 停旧的, 开新的 */
    }
    if (esp_timer_start_once(s_img_crc_timer, IMG_CRC_TIMEOUT_US) == ESP_OK) {
        s_img_crc_timer_pending = true;
    }
}
static void img_crc_timer_stop(void)
{
    if (s_img_crc_timer && s_img_crc_timer_pending) {
        esp_timer_stop(s_img_crc_timer);
        s_img_crc_timer_pending = false;
    }
}

/* 标准 CRC32 (IEEE 802.3, 多项式 0xEDB88320), 与 APP 端 Crc32.calc 一致 */
static uint32_t img_crc32(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1u)));
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

/* 文件名白名单校验: 仅 [A-Za-z0-9._-], 非空且不以 '.' 开头。
 * 防路径穿越(/ \ ..)与临时/隐藏文件注入(.tmp_*); APP 端 BleProtocol.isFilenameSafe 同规则。
 * 所有 BLE 传入文件名拼 SD 路径前必须先过此校验。 */
static bool img_filename_valid(const char *name)
{
    if (name == NULL || name[0] == '\0' || name[0] == '.') {
        return false;
    }
    for (const char *p = name; *p != '\0'; p++) {
        char c = *p;
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')) {
            return false;
        }
    }
    return true;
}

/* 通用文件上传允许的扩展名: 按扩展名决定存储后动作
 * (.jpg/.jpeg 切壁纸, .gif 切动态壁纸, .mp3/.wav/.avi/.mjpeg 供规则/媒体引用,
 *  .txt 映射表热重载; 其他扩展名在头包阶段即拒绝 IMG_RES_EXT_UNSUPPORTED) */
static bool img_ext_allowed(const char *fn)
{
    static const char *const exts[] = {
        ".jpg", ".jpeg", ".gif", ".mp3", ".wav", ".avi", ".mjpeg", ".txt",
    };
    const char *dot = strrchr(fn, '.');
    if (dot == NULL) return false;
    for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i++) {
        if (strcasecmp(dot, exts[i]) == 0) return true;
    }
    return false;
}

/* 上传落盘成功后按扩展名执行动作(两条完成路径共用: CRC 通过 / NO_CRC 降级) */
static void img_apply_stored_file(const char *fn)
{
    const char *dot = strrchr(fn, '.');
    if (dot != NULL && (strcasecmp(dot, ".jpg") == 0 || strcasecmp(dot, ".jpeg") == 0)) {
        /* APP 手动换壁纸 = 显式取消点, 与相册/首页滑动同语义 */
        nfc_action_cancel_current();
        nvs_change_img((char *)fn);
        app_img_change();
    } else if (dot != NULL && strcasecmp(dot, ".gif") == 0) {
        char gpath[96];
        snprintf(gpath, sizeof(gpath), IMG_BASE_PATH "/%s", fn);
        if (gif_wallpaper_show(gpath) != ESP_OK) {
            ESP_LOGW(CONN_TAG, "GIF 动态壁纸显示失败: %s", gpath);
        }
    } else if (dot != NULL && strcasecmp(dot, ".txt") == 0 &&
               strcasecmp(fn, "nfc_map.txt") == 0) {
        int n = nfc_action_reload();
        ESP_LOGI(CONN_TAG, "nfc_map.txt 已上传并热重载: %d 条规则", n);
    }
    /* 其余扩展名: 仅存储, 由 NFC 规则/媒体控制按名引用 */
}

/* 图传收尾串行化 (P1-05):
 *   - "进入收尾"只能成功一次: img_finish_claim() 是 portMUX 临界区内的原子 CAS。
 *   - CRC 尾包与 3s 超时并发时, 后到者在 submit 入口直接返回, 不再触发第二次 notify。
 *   - 收尾含数秒级 SD IO(5MB CRC 回读+落盘+GIF 显示), 不能在回调上下文执行,
 *     提交到一次性任务; 任务结束统一 img_finish_release() 复位标志。 */
typedef struct { bool with_crc; uint8_t crc[4]; } img_fin_job_t;
static void img_finish_job_task(void *arg)
{
    img_fin_job_t *j = arg;
    if (j->with_crc) img_finish_with_crc(j->crc);
    else img_finish_no_crc();
    img_finish_release();
    free(j);
    vTaskDelete(NULL);
}
static void img_finish_submit(bool with_crc, const uint8_t *crc_le)
{
    if (!img_finish_claim()) {
        ESP_LOGW(CONN_TAG, "图传收尾已在进行, 忽略重复提交(with_crc=%d)", (int)with_crc);
        return;
    }
    img_fin_job_t *j = malloc(sizeof(*j));
    if (j == NULL) {
        /* 分配失败回落旧行为: 当前上下文直接收尾(仍只有这一次) */
        if (with_crc) img_finish_with_crc(crc_le);
        else img_finish_no_crc();
        img_finish_release();
        return;
    }
    j->with_crc = with_crc;
    if (crc_le) memcpy(j->crc, crc_le, 4);
    else       memset(j->crc, 0, sizeof(j->crc));
    if (xTaskCreate(img_finish_job_task, "img_fin", 12288, j, 5, NULL) != pdPASS) {
        /* 创建失败回落: 仍用作业里有副本的 CRC, 保证只收尾一次 */
        if (with_crc) img_finish_with_crc(j->crc);
        else img_finish_no_crc();
        img_finish_release();
        free(j);
        return;
    }
}

/* 回传图传结果 [0xFC][status 1B]; APP 未订阅 notify 时静默跳过 */
/* 前向声明: 实现见文件后部(语音服务变量之后)——函数体需要 s_voice_gatts_if
 * 与 s_voice_connected, 二者在本文件更靠后才定义。 */
static void img_notify_result(uint8_t status);
static void img_notify_result_off(uint8_t status, uint32_t offset);

/* 收到 CRC 尾包: 校验通过才落盘。
 * resumable 会话校验对象是 SD 临时文件(流式 CRC), 通过后改名转正;
 * legacy 会话校验 RAM 缓冲后整块写入。 */
static void img_finish_with_crc(const uint8_t *crc_le)
{
    /* P1-05: 收尾只允许发生一次。第二次调用(理论上已被 claim 拦住, 这里再兜底)
     * 直接返回, 不允许再次 notify / 再次 rename / 再次结束会话。 */
    if (!SendStatus.isSend) {
        ESP_LOGW(CONN_TAG, "CRC 收尾重复调用(会话已结束), 直接返回");
        return;
    }
    uint32_t want = (uint32_t)crc_le[0] | ((uint32_t)crc_le[1] << 8) |
                    ((uint32_t)crc_le[2] << 16) | ((uint32_t)crc_le[3] << 24);
    if (SendStatus.resumable) {
        if (!img_flush_to_tmp()) {
            img_notify_result(IMG_RES_WRITE_FAILED);
            img_tx_abort_raw();
            return;
        }
        /* 关键: 读回校验前必须先关闭写句柄, 不能只 fflush。
         * 以 "ab" 打开的句柄未关闭时, 再用另一个 FILE* 打开同一文件, FATFS 从目录项
         * 读到的文件大小仍是旧值(0), 于是 fread 立即返回 EOF → 实算 CRC 恒为 0 →
         * 整张好图被判 CRC_MISMATCH 丢弃。
         * 实测现象: 每次图传都 "实算 00000000" 且 sdmmc 层零报错 —— 不是内存/DMA 问题。
         *
         * P1-05 句柄所有权说明: 写句柄由 img_tmp_close() 在临界区内"先摘 NULL 再 fclose",
         * 因此重复调用/失败路径都不可能二次关闭; 随后 CRC 回读由 img_crc32_file()
         * 自己 fopen("rb") 一个新的只读句柄并在内部关闭 —— 写/读两个句柄生命周期不重叠。
         * 所以"先关后算"顺序保持不变(这是 FATFS 目录项大小刷新的前提), 只是收口成幂等函数。 */
        if (img_tmp_close() != 0) {
            ESP_LOGE(CONN_TAG, "临时文件关闭失败(数据可能未落盘): %s", ble_img_tmp_path);
            img_notify_result(IMG_RES_WRITE_FAILED);
            img_tx_abort_raw();
            return;
        }
        uint32_t got = 0;
        img_mem_dump("CRC 校验前");
        esp_err_t crc_err = ESP_FAIL;
        for (int i = 1; i <= 3; i++) {
            crc_err = img_crc32_file(ble_img_tmp_path, &got);
            if (crc_err == ESP_OK) {
                break;
            }
            ESP_LOGW(CONN_TAG, "CRC 计算失败(第 %d 次), 50ms 后重试", i);
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        if (crc_err != ESP_OK) {
            ESP_LOGE(CONN_TAG, "临时文件 CRC 计算失败");
            img_notify_result(IMG_RES_WRITE_FAILED);
            img_tx_abort_raw();
            return;
        }
        if (want != got) {
            if (got == 0) {
                ESP_LOGE(CONN_TAG, "实算 CRC 为 0: 文件读回 0 字节(声明 %lu 字节), "
                         "检查上方 'CRC: 读回' 日志确认实际读到多少",
                         (unsigned long)firstMeg.len);
            }
            ESP_LOGE(CONN_TAG, "图传 CRC 不符, 丢弃临时文件: 期望 %08lX 实算 %08lX",
                     (unsigned long)want, (unsigned long)got);
            img_notify_result(IMG_RES_CRC_MISMATCH);
            img_tx_abort_raw();   /* CRC 错说明内容已损坏, 丢弃临时文件从头重传 */
            return;
        }
        if (img_tmp_commit(ble_img_path) != 0) {
            ESP_LOGE(CONN_TAG, "临时文件改名失败: %s -> %s", ble_img_tmp_path, ble_img_path);
            img_notify_result(IMG_RES_WRITE_FAILED);
            img_tx_abort_raw();
            return;
        }
        ESP_LOGI(CONN_TAG, "图片接收成功(CRC 校验通过, 落盘 %lu 字节): %s",
                 (unsigned long)SendStatus.port, firstMeg.filename);
        img_apply_stored_file(firstMeg.filename);
        img_notify_result(IMG_RES_OK);
        img_session_end();
        return;
    }

    uint32_t got  = img_crc32(img_data, SendStatus.port);
    if (want != got) {
        ESP_LOGE(CONN_TAG, "图传 CRC 不符, 放弃写入: 期望 %08lX 实算 %08lX",
                 (unsigned long)want, (unsigned long)got);
        img_notify_result(IMG_RES_CRC_MISMATCH);
        img_tx_abort_raw();
        return;
    }
    if (fatfs_write_file(ble_img_path, img_data, SendStatus.port) != ESP_OK) {
        ESP_LOGE(CONN_TAG, "图片写入失败");
        img_notify_result(IMG_RES_WRITE_FAILED);
    } else {
        ESP_LOGI(CONN_TAG, "图片接收成功(CRC 校验通过): %s", firstMeg.filename);
        img_apply_stored_file(firstMeg.filename);
        img_notify_result(IMG_RES_OK);
    }
    img_tx_abort_raw();
}

/* 超时降级: 旧版 APP 不发 CRC 尾包, 按原行为落盘并回 NO_CRC 提示 */
static void img_finish_no_crc(void)
{
    /* P1-05: 同 img_finish_with_crc —— 第二次调用直接返回, 保证只 notify 一次 */
    if (!SendStatus.isSend) {
        ESP_LOGW(CONN_TAG, "NO_CRC 收尾重复调用(会话已结束), 直接返回");
        return;
    }
    ESP_LOGW(CONN_TAG, "未收到 CRC 尾包(旧版 APP?), 按无校验模式落盘: %s", firstMeg.filename);
    if (SendStatus.resumable) {
        img_flush_to_tmp();
        /* P1-05: 这里原先是裸 fclose(SendStatus.tmpFile) —— 若 CRC 路径已把
         * tmpFile 置 NULL, 就是 fclose(NULL) panic。统一走幂等收口。 */
        img_tmp_close();
        if (img_tmp_commit(ble_img_path) != 0) {
            ESP_LOGE(CONN_TAG, "临时文件改名失败: %s -> %s", ble_img_tmp_path, ble_img_path);
            img_notify_result(IMG_RES_WRITE_FAILED);
            img_tx_abort_raw();
            return;
        }
        img_apply_stored_file(firstMeg.filename);
        img_notify_result(IMG_RES_NO_CRC);
        img_session_end();
        return;
    }
    if (fatfs_write_file(ble_img_path, img_data, SendStatus.port) != ESP_OK) {
        ESP_LOGE(CONN_TAG, "图片写入失败");
        img_notify_result(IMG_RES_WRITE_FAILED);
    } else {
        img_apply_stored_file(firstMeg.filename);
        img_notify_result(IMG_RES_NO_CRC);
    }
    img_tx_abort_raw();
}

static uint8_t attr_value_write[512] = {0};
/* 编辑包固定 24B([filename 23B][type 1B], 与 APP BleProtocol.EDIT_PACKET_SIZE 一致);
 * 容量必须 >= 24, 否则 AUTO_RSP 下 24B 写入在 ATT 层即被拒, 切换/删除全部失败 */
static uint8_t attr_value_edit[32] = {0};

static esp_attr_value_t char_val_image_write = {
    .attr_max_len = 512,
    .attr_len = 512,
    .attr_value = attr_value_write
} ;
static esp_attr_value_t char_val_image_edit = {
    .attr_max_len = 32,
    .attr_len = 32,
    .attr_value = attr_value_edit
} ;


static esp_attr_control_t control_image_write = {
    .auto_rsp = ESP_GATT_AUTO_RSP
};
static esp_attr_control_t control_image_edit = {
    .auto_rsp = ESP_GATT_AUTO_RSP
};

//图片传输服务
static esp_gatt_srvc_id_t server_id_image = {
    .id.uuid.len = ESP_UUID_LEN_16,
    .id.uuid.uuid.uuid16 = IMAGE_SERVICE_UUID,
    .id.inst_id = IMAGE_SERVICE_INSTID,
    .is_primary = true,
};
static esp_bt_uuid_t image_write_uuid = {
    .len = ESP_UUID_LEN_16,
    .uuid.uuid16 = IMAGE_WRITE_UUID,
};
static esp_bt_uuid_t image_edit_uuid = {
    .len = ESP_UUID_LEN_16,
    .uuid.uuid16 = IMAGE_EDIT_UUID,
};

/* ---------------- 语音对话服务 (设备<->手机, BLE 中继) ----------------
 * TX(0x0C01, notify): 设备->手机 音频上行(16k 单声道 PCM)
 * RX(0x0C02, write):  手机->设备 音频下行/控制(44.1k 立体声 PCM)
 * 帧格式(双向一致): [magic 'VA' 2B][total_len 4B LE][codec 1B][sr 2B LE][ch 1B] + PCM 数据
 * UUID/帧常量见 ble_protocol.h */

static uint16_t voice_service_handle = 0;
static uint16_t voice_tx_handle = 0;
static uint16_t voice_rx_handle = 0;
static esp_gatt_if_t s_voice_gatts_if = 0;
static bool     s_voice_connected = false;
static esp_bd_addr_t s_peer_addr = {0};   /* 当前已连对端 MAC(仅连接时有效) */
/* AI 会话期是否已请求"短连接间隔"(7.5~11.25ms): 仅用于协商结果诊断 */
static volatile bool s_ai_fast_link = false;

/* ---------------- 连接加密时序 ----------------
 * 旧实现在 ESP_GATTS_CONNECT_EVT 内**立即** esp_ble_set_encryption(), 而手机侧
 * (APP BleService.ensureBonded) 也几乎同时 createBond() —— 双端同时发起 SMP 会
 * 碰撞, 表现为配对失败 / status 133/137 / 刚连上就断。
 * 新策略: 连接后延迟 1.2s 再发起加密, 且若期间对端已先完成配对(AUTH_CMPL)则跳过,
 * 保证任意时刻只有一端是 SMP 发起方。 */
#define BLE_ENC_RETRY_DELAY_US  (1200 * 1000)
static esp_timer_handle_t s_enc_timer = NULL;
static volatile bool s_bond_done = false;   /* 对端已完成配对/加密(由 AUTH_CMPL 置位) */

static void ble_enc_timer_cb(void *arg)
{
    (void)arg;
    if (s_bond_done) {
        return;   /* 手机侧已先行发起并完成配对, 本端不再发起, 避免 SMP 碰撞 */
    }
    if (!s_voice_connected) {
        return;   /* 期间已断连 */
    }
    esp_err_t r = esp_ble_set_encryption((uint8_t *)s_peer_addr, ESP_BLE_SEC_ENCRYPT);
    if (r != ESP_OK) {
        ESP_LOGW(CONN_TAG, "延迟发起链路加密失败: %s", esp_err_to_name(r));
    }
}

static void ble_encryption_schedule(void)
{
    s_bond_done = false;
    if (!s_enc_timer) {
        const esp_timer_create_args_t args = {
            .callback = &ble_enc_timer_cb, .name = "ble_enc" };
        if (esp_timer_create(&args, &s_enc_timer) != ESP_OK) {
            ESP_LOGE(CONN_TAG, "加密定时器创建失败");
            return;
        }
    }
    esp_timer_stop(s_enc_timer);
    esp_timer_start_once(s_enc_timer, BLE_ENC_RETRY_DELAY_US);
}

/* 手机->设备的音频下行回调(由 voice_capture 注册) */
static void (*s_voice_rx_cb)(const uint8_t *data, size_t len) = NULL;

static esp_gatt_srvc_id_t server_id_voice = {
    .id.uuid.len = ESP_UUID_LEN_16,
    .id.uuid.uuid.uuid16 = VOICE_SERVICE_UUID,
    .id.inst_id = VOICE_SERVICE_INSTID,
    .is_primary = true,
};
static esp_bt_uuid_t voice_tx_uuid = { .len = ESP_UUID_LEN_16, .uuid.uuid16 = VOICE_TX_UUID };
static esp_bt_uuid_t voice_rx_uuid = { .len = ESP_UUID_LEN_16, .uuid.uuid16 = VOICE_RX_UUID };
static esp_bt_uuid_t voice_ai_ctrl_uuid = { .len = ESP_UUID_LEN_16, .uuid.uuid16 = VOICE_AI_CTRL_UUID };
static esp_bt_uuid_t voice_ai_state_uuid = { .len = ESP_UUID_LEN_16, .uuid.uuid16 = VOICE_AI_STATE_UUID };
static esp_bt_uuid_t voice_ccc_uuid = { .len = ESP_UUID_LEN_16, .uuid.uuid16 = BLE_CCC_UUID };

static uint8_t attr_value_voice_tx[512] = {0};
static uint8_t attr_value_voice_rx[512] = {0};
static esp_attr_value_t char_val_voice_tx = {
    .attr_max_len = 512, .attr_len = 512, .attr_value = attr_value_voice_tx };
static esp_attr_value_t char_val_voice_rx = {
    .attr_max_len = 512, .attr_len = 512, .attr_value = attr_value_voice_rx };
static esp_attr_control_t control_voice_tx  = { .auto_rsp = ESP_GATT_AUTO_RSP };
static esp_attr_control_t control_voice_rx  = { .auto_rsp = ESP_GATT_AUTO_RSP };
static esp_attr_control_t control_voice_ccc = { .auto_rsp = ESP_GATT_AUTO_RSP };
/* P1-B: 0x0C03 控制包最大 2B 信封 + 238B 负载 = 240B, 属性上限留 4 字节余量 */
static uint8_t attr_value_voice_ai_ctrl[244] = {0};
static esp_attr_value_t char_val_voice_ai_ctrl = {
    .attr_max_len = 244, .attr_len = 244, .attr_value = attr_value_voice_ai_ctrl };
static esp_attr_control_t control_voice_ai_ctrl = { .auto_rsp = ESP_GATT_AUTO_RSP };
static uint8_t attr_value_voice_ai_state[240] = {0};
static esp_attr_value_t char_val_voice_ai_state = {
    .attr_max_len = 240, .attr_len = 240, .attr_value = attr_value_voice_ai_state };
static esp_attr_control_t control_voice_ai_state = { .auto_rsp = ESP_GATT_AUTO_RSP };
/* 同 image_edit_ccc: AUTO_RSP 的 CCC 必须带 attr_max_len != 0 的值缓冲 */
static uint8_t attr_value_voice_ai_state_ccc[2] = {0};
static esp_attr_value_t char_val_voice_ai_state_ccc = {
    .attr_max_len = 2, .attr_len = 2, .attr_value = attr_value_voice_ai_state_ccc };
static esp_attr_control_t control_voice_ai_state_ccc = { .auto_rsp = ESP_GATT_AUTO_RSP };
/* 同 image_edit_ccc: AUTO_RSP 的 CCC 必须带 attr_max_len != 0 的值缓冲 */
static uint8_t attr_value_voice_ccc[2] = {0};
static esp_attr_value_t char_val_voice_ccc = {
    .attr_max_len = 2, .attr_len = 2, .attr_value = attr_value_voice_ccc };

static uint16_t voice_ccc_handle = 0;
static bool     s_voice_svc_ready = false;

/* P1-B: AI 会话特征 0x0C03(APP->设备, Write 有响应) / 0x0C04(设备->APP, Notify) */
static uint16_t voice_ai_ctrl_handle = 0;
static uint16_t voice_ai_state_handle = 0;
static uint16_t voice_ai_state_ccc_handle = 0;
static bool     s_ai_state_notify_enabled = false;
/* 语音服务有两个 CCC(TX 与 ai_state), 建库回调无特征句柄可依据, 只能靠步骤计数区分:
 * 0 = 刚完成 TX CCC, 1 = 刚完成 ai_state CCC */
static uint8_t  s_voice_descr_step = 0;
/* AI 控制包回调与断链回调(由 ai_session 注册; 只在 GATTS 回调内触发) */
static void (*s_ai_ctrl_cb)(const uint8_t *data, size_t len) = NULL;
static void (*s_ble_disconnect_cb)(void) = NULL;
/* 0x0C04 CCC 重新订阅回调: 服务发现完成 + MTU 已协商 + 通知通道就绪, 用于重建 AI 会话 */
static void (*s_ai_ready_cb)(void) = NULL;

/* ---------------- 媒体控制服务 0x0D00 (App 触发 SD 卡视频播放/停止) ----------------
 * 写特征 0x0D01: [cmd 1B][name 22B]
 *   cmd 0xF2 = 播放视频 IMG_BASE_PATH/<name>        (MEDIA_CMD_PLAY)
 *   cmd 0xF3 = 播放音频 IMG_BASE_PATH/<name> (WAV)  (MEDIA_CMD_PLAY_AUDIO, worker 异步)
 *   cmd 0xFE = 停止播放                              (MEDIA_CMD_STOP) */

static uint16_t media_service_handle = 0;
static uint16_t media_ctrl_handle = 0;
static esp_gatt_if_t s_media_gatts_if = 0;
static bool     s_media_svc_ready = false;
static bool     s_media_playing   = false;  /* 是否处于"APP 触发的视频播放"中(持有忙碌锁) */
/* v1.7: 当前 APP 触发的媒体播放路径, 供删除前"占用"判断使用(空串=无) */
static char     s_media_cur_path[96] = {0};
static void ble_video_end_cb(void);
static bool media_release_busy(void);   /* 定义见 s_ble_job_mux 之后的媒体服务段 */
static uint8_t  media_ctrl_buf[23] = {0};
static esp_attr_value_t char_val_media_ctrl = {
    .attr_max_len = sizeof(media_ctrl_buf),
    .attr_len = sizeof(media_ctrl_buf),
    .attr_value = media_ctrl_buf,
};
static esp_attr_control_t control_media_ctrl = { .auto_rsp = ESP_GATT_AUTO_RSP };
static esp_bt_uuid_t media_ctrl_uuid = {
    .len = ESP_UUID_LEN_16,
    .uuid.uuid16 = MEDIA_CTRL_UUID,
};

static esp_gatt_srvc_id_t server_id_media = {
    .id.uuid.len = ESP_UUID_LEN_16,
    .id.uuid.uuid.uuid16 = MEDIA_SERVICE_UUID,
    .id.inst_id = MEDIA_SERVICE_INSTID,
    .is_primary = true,
};

/* ---------------- WiFi 配置服务 0x0E00 (App 下发 WiFi 凭证) ----------------
 * 写特征 0x0E01: [ssid_len:1B][ssid:33B][password:65B] (最多 99 字节)
 *   ssid_len = SSID 实际长度; password 为空表示开放网络 */

static uint16_t wifi_cfg_service_handle = 0;
static uint16_t wifi_cfg_write_handle = 0;
static uint8_t  wifi_cfg_write_buf[WIFI_CFG_MAX + 1] = {0};   /* 协议上限 99 + '\0' 余量 */
static esp_attr_value_t char_val_wifi_cfg_write = {
    .attr_max_len = sizeof(wifi_cfg_write_buf),
    .attr_len = sizeof(wifi_cfg_write_buf),
    .attr_value = wifi_cfg_write_buf,
};
static esp_attr_control_t control_wifi_cfg_write = { .auto_rsp = ESP_GATT_AUTO_RSP };
static esp_gatt_srvc_id_t server_id_wifi_cfg = {
    .id.uuid.len = ESP_UUID_LEN_16,
    .id.uuid.uuid.uuid16 = WIFI_CFG_SERVICE_UUID,
    .id.inst_id = WIFI_CFG_SERVICE_INSTID,
    .is_primary = true,
};
static esp_bt_uuid_t wifi_cfg_write_uuid = {
    .len = ESP_UUID_LEN_16,
    .uuid.uuid16 = WIFI_CFG_WRITE_UUID,
};

/* ---------------- 时间同步服务 0x0F00 (App 下发 Unix 时间戳) ----------------
 * 写特征 0x0F01: [timestamp:8B LE] (Unix 秒数, 1970-01-01 起)
 *   设备调用 settimeofday 设置系统时间 */

static uint16_t time_sync_service_handle = 0;
static uint16_t time_sync_write_handle = 0;
static uint8_t  time_sync_write_buf[8] = {0};
static esp_attr_value_t char_val_time_sync_write = {
    .attr_max_len = sizeof(time_sync_write_buf),
    .attr_len = sizeof(time_sync_write_buf),
    .attr_value = time_sync_write_buf,
};
static esp_attr_control_t control_time_sync_write = { .auto_rsp = ESP_GATT_AUTO_RSP };
static esp_gatt_srvc_id_t server_id_time_sync = {
    .id.uuid.len = ESP_UUID_LEN_16,
    .id.uuid.uuid.uuid16 = TIME_SYNC_SERVICE_UUID,
    .id.inst_id = TIME_SYNC_SERVICE_INSTID,
    .is_primary = true,
};
static esp_bt_uuid_t time_sync_write_uuid = {
    .len = ESP_UUID_LEN_16,
    .uuid.uuid16 = TIME_SYNC_WRITE_UUID,
};

/* ---------------- 设备信息服务 0x1000 (App 读取设备诊断信息) ----------------
 * 读特征 0x1001: 返回 JSON 格式设备信息 (固件版本/芯片/MAC/IP/SD/堆/运行时长)
 *   最大 512 字节, 读取时动态生成 */

static uint16_t dev_info_service_handle = 0;
static uint16_t dev_info_read_handle = 0;
static uint8_t  dev_info_read_buf[512] = {0};
static esp_attr_value_t char_val_dev_info_read = {
    .attr_max_len = sizeof(dev_info_read_buf),
    .attr_len = sizeof(dev_info_read_buf),
    .attr_value = dev_info_read_buf,
};
/* 0x1001 是动态 JSON(堆/运行时长每次读都变), 必须由应用回响应:
 * AUTO_RSP 下协议栈发的是建库时缓存的旧值, 在读回调里改 attr_len 不会生效,
 * APP 只能拿到 512 字节空缓冲 → 解析不到 ble_caps。 */
static esp_attr_control_t control_dev_info_read = { .auto_rsp = ESP_GATT_RSP_BY_APP };
static esp_gatt_srvc_id_t server_id_dev_info = {
    .id.uuid.len = ESP_UUID_LEN_16,
    .id.uuid.uuid.uuid16 = DEV_INFO_SERVICE_UUID,
    .id.inst_id = DEV_INFO_SERVICE_INSTID,
    .is_primary = true,
};
static esp_bt_uuid_t dev_info_read_uuid = {
    .len = ESP_UUID_LEN_16,
    .uuid.uuid16 = DEV_INFO_READ_UUID,
};

/* ---------------- NFC 编辑服务 0x1200 (Phase 2: 手机端 NFC 规则编辑器) ----------------
 * 四特征:
 *   0x1201 file_read     WRITE: 文件名(≤22B)      → NOTIFY 分片内容 + 最后 0 长包 EOF
 *   0x1202 file_write    WRITE: [namelen 4B LE][name≤22B][contentlen 4B LE][content]
 *                                                    → NOTIFY 1B 状态码 (0 成功)
 *   0x1203 capture_uid   WRITE: 0x01               → NOTIFY [uidlen 1B][UID 4/7/10B]
 *   0x1204 exec_uid      WRITE: UID ASCII(8/14/20) 或 UID1+UID2 → NOTIFY [0xFD][状态码]
 *                                                    (v1.5 按 UID 手动触发规则, 无卡联调)
 * 所有写入仅加密链路允许 (P0 安全基线, 防止任意 BLE 设备读/改 NFC 规则文件)。
 * file_read/file_write 仅接受 SD 根目录白名单文件 (nfc_map.txt / nfc_punch.log), 杜绝任意路径穿越。 */

static uint16_t nfc_edit_service_handle = 0;
static uint16_t nfc_edit_file_read_handle = 0;
static uint16_t nfc_edit_file_write_handle = 0;
static uint16_t nfc_edit_capture_handle = 0;
static uint16_t nfc_edit_exec_handle = 0;         /* 0x1204 按 UID 执行规则 (v1.5) */
static uint16_t nfc_edit_ccc_read_handle = 0;     /* file_read CCC (0x2902) */
static uint16_t nfc_edit_ccc_capture_handle = 0;  /* capture_uid CCC */
static bool     s_nfc_read_notify_enabled = false;
static bool     s_nfc_capture_notify_enabled = false;
static bool     s_nfc_write_pending = false;   /* 0x1202 Long Write 会话进行中 */
static bool     s_nfc_write_discard = false;   /* 会话超时作废, 即使 EXEC 也不落盘 */
static TickType_t s_nfc_write_start_tick = 0;  /* 首片到达时刻, 用于丢弃超时的半成品会话 */
#define NFC_EDIT_LONGWRITE_TIMEOUT_MS 10000    /* prepare write 会话超过 10s 未 EXEC 即视为失效 */

/* file_read / capture_uid 结果 NOTIFY 需要较大缓冲, 且属性值在运行期可变,
 * 所以使用 esp_attr_value_t 指向一个可变缓冲区 (AUTO_RSP 仍可写)。 */
#define NFC_EDIT_FILE_RD_MAX    64   /* 单次写的文件名最大长度 (实际白名单限制 ≤22) */
#define NFC_EDIT_FILE_WR_MAX    65536 /* nfc_map.txt 上限 64KB (打卡日志读端允许更大, 但 APP 写端不允许写打卡日志) */
#define NFC_EDIT_WRITE_BUF_CAP  (4 + NFC_EDIT_FILE_RD_MAX + 4 + NFC_EDIT_FILE_WR_MAX)

static uint8_t  nfc_edit_file_rd_buf[NFC_EDIT_FILE_RD_MAX] = {0};
static uint8_t  nfc_edit_capture_buf[1] = {0};
/* 0x1202 属性值缓冲: ESP_GATT_AUTO_RSP 下, 协议栈负责对 prepare write 逐片校验
 * 并累积到这里 —— 每片只回调 WRITE_EVT(is_prep=true), 只有收到 EXEC_WRITE(commit)
 * 才是完整帧, 因此业务处理必须放到 EXEC_WRITE 里读缓冲, 不能把 is_prep 单片当帧。
 * 512 是 ATT 规范允许的属性值上限(Vol 3 Part F 3.2.9), 也是 Android 客户端
 * btif_gattc_write_char 的硬上限(超过即截断), 再放大缓冲也不会收到更多数据。
 * 普通单包写(≤MTU-3)不经过 prepare write, 仍直接走 WRITE_EVT。 */
static uint8_t  nfc_edit_write_stub[512] = {0};
static esp_attr_value_t char_val_nfc_edit_file_read = {
    .attr_max_len = sizeof(nfc_edit_file_rd_buf),
    .attr_len = sizeof(nfc_edit_file_rd_buf),
    .attr_value = nfc_edit_file_rd_buf,
};
static esp_attr_value_t char_val_nfc_edit_file_write = {
    .attr_max_len = sizeof(nfc_edit_write_stub),
    .attr_len = sizeof(nfc_edit_write_stub),
    .attr_value = nfc_edit_write_stub,
};
static esp_attr_value_t char_val_nfc_edit_capture = {
    .attr_max_len = sizeof(nfc_edit_capture_buf),
    .attr_len = sizeof(nfc_edit_capture_buf),
    .attr_value = nfc_edit_capture_buf,
};
/* 0x1204 写入值: 纯 ASCII UID 串(或 UID1+UID2), 无帧头; AUTO_RSP 直接收完整值 */
static uint8_t nfc_edit_exec_buf[NFC_EXEC_PAYLOAD_MAX] = {0};
static esp_attr_value_t char_val_nfc_edit_exec = {
    .attr_max_len = sizeof(nfc_edit_exec_buf),
    .attr_len = sizeof(nfc_edit_exec_buf),
    .attr_value = nfc_edit_exec_buf,
};
static esp_attr_control_t control_nfc_edit_file_read = { .auto_rsp = ESP_GATT_AUTO_RSP };
static esp_attr_control_t control_nfc_edit_file_write = { .auto_rsp = ESP_GATT_AUTO_RSP };
static esp_attr_control_t control_nfc_edit_capture = { .auto_rsp = ESP_GATT_AUTO_RSP };
static esp_attr_control_t control_nfc_edit_exec = { .auto_rsp = ESP_GATT_AUTO_RSP };
static esp_attr_control_t control_nfc_edit_read_ccc = { .auto_rsp = ESP_GATT_AUTO_RSP };
static esp_attr_control_t control_nfc_edit_capture_ccc = { .auto_rsp = ESP_GATT_AUTO_RSP };
/* CCC 描述符 UUID 0x2902: 与 image_edit/voice_tx 同一个 BLE_CCC_UUID。
 * GATTS 添加 CCC 时通过所属 service_handle 区分归属。 */
static esp_bt_uuid_t nfc_edit_ccc_uuid_ro = {
    .len = ESP_UUID_LEN_16,
    .uuid.uuid16 = BLE_CCC_UUID,
};
static esp_bt_uuid_t nfc_edit_ccc_uuid_cap = {
    .len = ESP_UUID_LEN_16,
    .uuid.uuid16 = BLE_CCC_UUID,
};
/* 同 image_edit_ccc: AUTO_RSP 的 CCC 必须带 attr_max_len != 0 的值缓冲 */
static uint8_t attr_value_nfc_read_ccc[2] = {0};
static esp_attr_value_t char_val_nfc_read_ccc = {
    .attr_max_len = 2, .attr_len = 2, .attr_value = attr_value_nfc_read_ccc };
static uint8_t attr_value_nfc_cap_ccc[2] = {0};
static esp_attr_value_t char_val_nfc_cap_ccc = {
    .attr_max_len = 2, .attr_len = 2, .attr_value = attr_value_nfc_cap_ccc };
static esp_gatt_srvc_id_t server_id_nfc_edit = {
    .id.uuid.len = ESP_UUID_LEN_16,
    .id.uuid.uuid.uuid16 = NFC_EDIT_SERVICE_UUID,
    .id.inst_id = NFC_EDIT_SERVICE_INSTID,
    .is_primary = true,
};
static esp_bt_uuid_t nfc_edit_file_read_uuid = {
    .len = ESP_UUID_LEN_16,
    .uuid.uuid16 = NFC_EDIT_FILE_READ_UUID,
};
static esp_bt_uuid_t nfc_edit_file_write_uuid = {
    .len = ESP_UUID_LEN_16,
    .uuid.uuid16 = NFC_EDIT_FILE_WRITE_UUID,
};
static esp_bt_uuid_t nfc_edit_capture_uuid = {
    .len = ESP_UUID_LEN_16,
    .uuid.uuid16 = NFC_EDIT_CAPTURE_UID_UUID,
};
static esp_bt_uuid_t nfc_edit_exec_uuid = {
    .len = ESP_UUID_LEN_16,
    .uuid.uuid16 = NFC_EDIT_EXEC_UID_UUID,
};

/* NFC 编辑器允许读写的 SD 根目录白名单 (大小写敏感, 仅文件名, 禁止路径分隔符) */
static const char *const s_nfc_whitelist[] = { "nfc_map.txt", "nfc_punch.log" };
#define NFC_WHITELIST_COUNT   (sizeof(s_nfc_whitelist) / sizeof(s_nfc_whitelist[0]))

static bool img_filename_valid(const char *fn);   /* 图传模块里已定义的字符集检查复用 */

static bool nfc_filename_whitelisted(const char *fn)
{
    if (fn == NULL || *fn == '\0') return false;
    /* 禁止路径穿越: 出现 '/' 或 '\\' 一律拒绝 (虽然后缀 fopen("/sdcard/%s") 仍在根目录, 但防未来修改) */
    for (const char *p = fn; *p; ++p) {
        if (*p == '/' || *p == '\\') return false;
    }
    /* 调用图传的字符集检查 ([A-Za-z0-9._-]) + 不以 '.' 开头, 与 IMG_FILENAME 一致 */
    if (!img_filename_valid(fn)) return false;
    for (size_t i = 0; i < NFC_WHITELIST_COUNT; ++i) {
        if (strcmp(fn, s_nfc_whitelist[i]) == 0) return true;
    }
    return false;
}

/* capture_uid 结果 NOTIFY 回传: [uid_len 1B][UID bytes] */
static void nfc_edit_on_captured(const char *uid_hex, const ndef_record_t *ndef)
{
    (void)ndef;   /* 当前 BLE 协议只回传 UID 原始字节 (十六进制字符串即 UID 字节串 ASCII) */
    if (!s_nfc_capture_notify_enabled || nfc_edit_capture_handle == 0 || !s_voice_connected) {
        ESP_LOGW(CONN_TAG, "NFC capture 完成但未订阅 notify, 丢弃");
        return;
    }
    /* 转换 UID 十六进制字符串 → 原始字节 (BLE 协议定义传 UID 原始字节, 非 ASCII) */
    uint8_t uid_raw[10] = {0};
    uint8_t uid_len = 0;
    if (uid_hex != NULL) {
        size_t hexlen = strlen(uid_hex);
        uid_len = (uint8_t)(hexlen / 2);
        if (uid_len > 10) uid_len = 10;
        for (uint8_t i = 0; i < uid_len; ++i) {
            char b[3] = { uid_hex[2 * i], uid_hex[2 * i + 1], '\0' };
            uid_raw[i] = (uint8_t)strtoul(b, NULL, 16);
        }
    }
    uint8_t pkt[1 + 10] = { uid_len };
    memcpy(pkt + 1, uid_raw, uid_len);
    uint16_t pkt_len = (uint16_t)(1 + uid_len);
    esp_err_t r = esp_ble_gatts_send_indicate(s_voice_gatts_if, conn_id,
                                              nfc_edit_capture_handle, pkt_len, pkt, false);
    if (r != ESP_OK) ESP_LOGW(CONN_TAG, "NFC capture uid notify 失败: %s", esp_err_to_name(r));
}

/* file_write 结果 NOTIFY: 单字节状态码 (码表单一真源: ble_protocol.json nfc_edit_errs
 * → 生成常量 NFCEDIT_ERR_*, APP 侧 BleProtocolGen.kt 同名常量对齐显示文案) */

static void nfc_edit_notify_write_result(uint8_t code)
{
    /* file_write 特征未配置 NOTIFY 属性, 所以使用 file_read notify 通道回传 2 字节魔法
     * 头 [0xFD][status], 并在 APP 侧按 magic 分流。为简单兼容, 直接在 capture 通道
     * 走 1 字节: capture CCC 写状态时 APP 收到 1 字节且 capture 未开启则按 write result。
     * 由于协议 APP 端 readNfcFile 返回靠 file_read notify, writeNfcFile 返回靠
     * requestNfcCapture 返回通道。为了避免冲突, 我们复用 capture notify 通道: APP 端
     * readNfcFile() / writeNfcFile() / requestNfcCapture() 的结果都集中在
     * file_read notify 接收更合理 —— 所以这里改为统一走 file_read notify:
     *   write result 包格式: [0xFD][status 1B]     (与 capture 长 1~11 字节区分; 与
     *   file_read 分片 0..MTU 但非首字节 0xFD(UTF-8 文本首字节 ASCII) 区分)
     *
     * 0xFD 不是合法 ASCII, nfc_map.txt 以 '#'/'C'/'R'/'W' 等 ASCII 开头, 打卡日志以
     * ISO 日期数字开头, 因此 0xFD 可作为 write result 魔法。*/
    if (!s_nfc_read_notify_enabled || nfc_edit_file_read_handle == 0 || !s_voice_connected) {
        ESP_LOGI(CONN_TAG, "NFC file_write 结果 %u (APP 未订阅 file_read notify, 只记日志)", code);
        return;
    }
    uint8_t pkt[2] = { 0xFD, code };
    esp_err_t r = esp_ble_gatts_send_indicate(s_voice_gatts_if, conn_id,
                                              nfc_edit_file_read_handle, 2, pkt, false);
    if (r != ESP_OK) ESP_LOGW(CONN_TAG, "NFC file_write 结果 notify 失败: %s", esp_err_to_name(r));
}

/* file_read: 分片 notify 发送文件内容 (最大 64KB 循环), 发送完发 0 长包 EOF。
 * 打开失败或白名单拒绝: 直接发 [0xFD][0x01~0x03] 状态包 (NFCEDIT_ERR_* 复用) 代替 EOF,
 * APP 端按 "首包长度=2 && 首字节=0xFD" 判定为错误, 不合并到内容里。
 * 注意: 本函数在 nfc_file worker 任务中执行 (SD IO + 每片 10ms 流控, 64KB 文件 >1s,
 * 若在 GATTS 回调内执行会阻塞蓝牙协议栈任务); fatfs_lock 只包住单个 fs 调用,
 * notify 与流控延时在锁外, 避免长持锁阻塞图传/NFC 编辑器写路径。*/
static uint32_t s_biggest_ble_mtu = 20;   /* 保守默认, 协商后变大 */
/* P1-16: 当前连接协商到的 MTU(每次 MTU_EVT 覆盖更新, 断开回落到 23).
 * s_biggest_ble_mtu 只增不减, 跨连接重连到小 MTU 时会高估, 因此列表分包单独用这个值. */
static volatile uint16_t s_img_list_mtu = 23;

static void nfc_edit_notify_error(uint8_t code)
{
    if (!s_nfc_read_notify_enabled || nfc_edit_file_read_handle == 0 || !s_voice_connected) return;
    uint8_t pkt[2] = { 0xFD, code };
    esp_ble_gatts_send_indicate(s_voice_gatts_if, conn_id,
                                nfc_edit_file_read_handle, 2, pkt, false);
}

static void nfc_edit_do_file_read(const char *filename)
{
    if (!nfc_filename_whitelisted(filename)) {
        nfc_edit_notify_error(NFCEDIT_ERR_PATH);
        return;
    }
    char path[96];
    snprintf(path, sizeof(path), IMG_BASE_PATH "/%s", filename);
    fatfs_lock();
    FILE *f = fopen(path, "rb");
    fatfs_unlock();
    if (f == NULL) {
        nfc_edit_notify_error(NFCEDIT_ERR_SD);
        return;
    }
    /* 以 ATT MTU - 3 作为分片上限 (ATT 头占用 3); s_biggest_ble_mtu 取 20 (最小),
     * 实际 MTU 协商后通过 ESP_GATTS_MTU_EVT 更新, 保守取值 512 - 3。 */
    size_t chunk = (s_biggest_ble_mtu > 23) ? (size_t)(s_biggest_ble_mtu - 3) : 20;
    if (chunk > 512) chunk = 512;
    uint8_t *buf = malloc(chunk);
    if (buf == NULL) {
        fatfs_lock(); fclose(f); fatfs_unlock();
        nfc_edit_notify_error(NFCEDIT_ERR_SD);
        return;
    }
    size_t n;
    bool ok = true;
    while (ok) {
        fatfs_lock();
        n = fread(buf, 1, chunk, f);
        fatfs_unlock();
        if (n == 0) break;
        esp_err_t r = esp_ble_gatts_send_indicate(s_voice_gatts_if, conn_id,
                                                  nfc_edit_file_read_handle, (uint16_t)n, buf, false);
        if (r != ESP_OK) {
            ESP_LOGW(CONN_TAG, "NFC file_read 分片 notify 失败: %s", esp_err_to_name(r));
            ok = false;
        } else {
            vTaskDelay(pdMS_TO_TICKS(10));  /* 流控, 避免 notify 队列积压 */
        }
    }
    fatfs_lock();
    fclose(f);
    fatfs_unlock();
    free(buf);
    /* EOF 0 长包: 仅在未发送过错误时才发 */
    if (ok && s_nfc_read_notify_enabled && nfc_edit_file_read_handle != 0 && s_voice_connected) {
        esp_ble_gatts_send_indicate(s_voice_gatts_if, conn_id,
                                    nfc_edit_file_read_handle, 0, NULL, false);
    }
}

/* file_write: 解析 [namelen LE][name][contentlen LE][content] → 原子 tmp+rename → reload
 * 在 nfc_file worker 任务中执行 (SD 写 + reload 解析有几十 ms 级 IO, 不占 GATTS 回调),
 * 结果通过 NOTIFY 回传。*/
static void nfc_edit_do_file_write(const uint8_t *data, size_t len)
{
    if (len < 8) {   /* 至少 4B namelen + 0B name + 4B contentlen */
        nfc_edit_notify_write_result(NFCEDIT_ERR_FRAME);
        return;
    }
    uint32_t nlen = 0;
    memcpy(&nlen, data, 4);
    if (nlen > NFC_EDIT_FILE_RD_MAX || 4 + nlen + 4 > len) {
        nfc_edit_notify_write_result(NFCEDIT_ERR_FRAME);
        return;
    }
    char filename[NFC_EDIT_FILE_RD_MAX + 1] = {0};
    memcpy(filename, data + 4, nlen);
    filename[nlen] = '\0';
    uint32_t clen = 0;
    memcpy(&clen, data + 4 + nlen, 4);
    size_t head = 4 + nlen + 4;
    if (head + clen > len) {
        nfc_edit_notify_write_result(NFCEDIT_ERR_FRAME);
        return;
    }
    if (clen > NFC_EDIT_FILE_WR_MAX) {
        nfc_edit_notify_write_result(NFCEDIT_ERR_TOO_BIG);
        return;
    }
    if (!nfc_filename_whitelisted(filename)) {
        nfc_edit_notify_write_result(NFCEDIT_ERR_PATH);
        return;
    }
    /* 安全: 文件写只允许 nfc_map.txt (打日志是 append-only, 不允许整覆改写) */
    if (strcmp(filename, "nfc_map.txt") != 0) {
        nfc_edit_notify_write_result(NFCEDIT_ERR_PATH);
        return;
    }
    /* 空内容不是合法规则文件: APP 在"从未读取成功"时编辑框为空, 一次误点
     * "写回固件"就会把已有规则覆盖成 0 字节(现场已出现)。直接拒绝, 文件不动。 */
    if (clen == 0) {
        ESP_LOGW(CONN_TAG, "NFC editor: %s 内容为 0 字节, 拒绝覆盖(保留原文件)", filename);
        nfc_edit_notify_write_result(NFCEDIT_ERR_FRAME);
        return;
    }
    const uint8_t *content = data + head;
    /* 原子写: .tmp → rename → reload */
    char tmppath[128];
    char realpath[128];
    snprintf(tmppath, sizeof(tmppath), IMG_BASE_PATH "/.nfc_%s.tmp", filename);
    snprintf(realpath, sizeof(realpath), IMG_BASE_PATH "/%s", filename);
    fatfs_lock();
    errno = 0;
    FILE *f = fopen(tmppath, "wb");
    if (f == NULL) {
        int e = errno;
        fatfs_unlock();
        ESP_LOGE(CONN_TAG, "NFC editor: fopen(%s) 失败 errno=%d", tmppath, e);
        nfc_edit_notify_write_result(NFCEDIT_ERR_SD);
        return;
    }
    size_t written = fwrite(content, 1, clen, f);
    int ferr = ferror(f);
    int ce = fclose(f);
    if (written != clen || ferr != 0 || ce != 0) {
        ESP_LOGE(CONN_TAG, "NFC editor: 写临时文件失败 fwrite=%u/%u ferror=%d fclose=%d",
                 (unsigned)written, (unsigned)clen, ferr, ce);
        remove(tmppath);
        fatfs_unlock();
        nfc_edit_notify_write_result(NFCEDIT_ERR_SD);
        return;
    }
    /* FatFs 的 f_rename 不复刻 POSIX 的"覆盖"语义: 目标已存在时直接返回
     * FR_EXIST(VFS 转成 errno=EEXIST), 不删旧文件。nfc_map.txt 必然已存在,
     * 所以裸 rename 会让每一次"写回固件"都报 SD 错。
     * 处理: 旧文件先挪到 .bak(同目录、同一 FAT 卷, f_rename 允许), 新文件就位后
     * 再删备份; 若新文件就位失败, 把 .bak 改回去, 避免新内容没写成、旧规则也没了。 */
    char bakpath[128];
    snprintf(bakpath, sizeof(bakpath), IMG_BASE_PATH "/.nfc_%s.bak", filename);
    remove(bakpath);   /* 清掉上次异常残留的备份 */
    errno = 0;
    bool had_old = (rename(realpath, bakpath) == 0);
    if (!had_old && errno != ENOENT) {
        int e = errno;
        remove(tmppath);
        fatfs_unlock();
        ESP_LOGE(CONN_TAG, "NFC editor: 备份旧 %s 失败 errno=%d", realpath, e);
        nfc_edit_notify_write_result(NFCEDIT_ERR_SD);
        return;
    }
    errno = 0;
    if (rename(tmppath, realpath) != 0) {
        int e = errno;
        if (had_old) rename(bakpath, realpath);   /* 回滚: 恢复旧规则 */
        remove(tmppath);
        fatfs_unlock();
        ESP_LOGE(CONN_TAG, "NFC editor: 换名到 %s 失败 errno=%d%s",
                 realpath, e, had_old ? "(旧文件已回滚)" : "");
        nfc_edit_notify_write_result(NFCEDIT_ERR_SD);
        return;
    }
    fatfs_unlock();
    /* 旧文件先留在 .bak, 直到 reload 证明新内容里确实有可解析的规则。
     * 空内容/全非法内容在 reload 时会返回 -1; 此时把 .bak 换回来, 避免
     * "一次误写把用户规则永久清空"(现场 nfc_map.txt 变成 0 字节即此路径)。 */
    int loaded = nfc_action_reload();
    if (loaded < 0) {
        bool restored = false;
        int e = 0;
        fatfs_lock();
        remove(realpath);
        if (had_old) {
            errno = 0;
            restored = (rename(bakpath, realpath) == 0);
            e = errno;
        }
        fatfs_unlock();
        if (restored) {
            ESP_LOGE(CONN_TAG, "NFC editor: %s reload 失败, 已回滚旧文件", filename);
        } else if (had_old) {
            ESP_LOGE(CONN_TAG, "NFC editor: %s reload 失败且回滚失败 errno=%d", filename, e);
        } else {
            ESP_LOGE(CONN_TAG, "NFC editor: %s reload 失败(无旧文件可回滚), 已删除非法文件", filename);
        }
        (void)nfc_action_reload();   /* 让内存规则与恢复后的文件内容一致 */
        nfc_edit_notify_write_result(NFCEDIT_ERR_RELOAD);
        return;
    }
    if (had_old) {
        fatfs_lock();
        remove(bakpath);
        fatfs_unlock();
    }
    ESP_LOGI(CONN_TAG, "NFC editor: %s 写入成功, reload %d rules", filename, loaded);
    nfc_edit_notify_write_result(NFCEDIT_ERR_OK);
}

/* ---------------- BLE 耗时作业派发 (NFC 文件读写 / 音频播放) ----------------
 * 这些作业含 SD IO、notify 流控延时或秒级音频播放, 绝不能在 GATTS 回调
 * (BTC 协议栈任务) 上下文执行, 否则阻塞协议栈致连接失稳。参照通用一次性 worker
 * 模式: 回调只做帧拷贝, 瞬态 worker 任务执行完自删。in-flight 忙判断防止:
 * 并发 file_write 交错写同一 .tmp 文件 / 并发音频播放交叉写 I2S。 */
typedef struct {
    bool    is_write;                 /* true=file_write, false=file_read */
    size_t  len;                      /* data 长度 (read=文件名长, write=帧长) */
    uint8_t data[];                   /* 柔性数组: 帧数据深拷贝 */
} ble_file_job_t;

static portMUX_TYPE s_ble_job_mux = portMUX_INITIALIZER_UNLOCKED;

/* "APP 触发的视频播放"忙碌锁的唯一释放点: 临界区内 check-and-clear,
 * 只有真正持有锁的那一次调用才 power_busy_unlock。
 * 修复 P2-28: 原来 STOP 分支先解锁并清标志, 视频任务随后退出又无条件解锁,
 * 计数被多减一次, 会"吃掉"图传/GIF/音频持有的锁导致传输中被深度休眠;
 * NFC 触发的播放未持锁, 结束回调同样会误减。 */
static bool media_release_busy(void)
{
    bool held = false;
    portENTER_CRITICAL(&s_ble_job_mux);
    if (s_media_playing) {
        s_media_playing = false;
        held = true;
    }
    portEXIT_CRITICAL(&s_ble_job_mux);
    if (held) {
        power_busy_unlock();
    }
    s_media_cur_path[0] = '\0';   /* v1.7: 释放后不再标记占用 */
    return held;
}
static bool s_nfc_file_job_active = false;
static bool s_media_audio_active  = false;

static void nfc_file_job_task(void *arg)
{
    ble_file_job_t *job = arg;
    if (job->is_write) {
        nfc_edit_do_file_write(job->data, job->len);
    } else {
        char filename[NFC_EDIT_FILE_RD_MAX + 1] = {0};
        memcpy(filename, job->data, job->len < NFC_EDIT_FILE_RD_MAX ? job->len : NFC_EDIT_FILE_RD_MAX);
        nfc_edit_do_file_read(filename);
    }
    portENTER_CRITICAL(&s_ble_job_mux);
    s_nfc_file_job_active = false;
    portEXIT_CRITICAL(&s_ble_job_mux);
    free(job);
    vTaskDelete(NULL);
}

/* NFC 文件作业入队: 忙/内存不足/任务创建失败返回 false (调用方回 BUSY 状态包) */
static bool nfc_file_job_submit(bool is_write, const uint8_t *data, size_t len)
{
    bool busy;
    portENTER_CRITICAL(&s_ble_job_mux);
    busy = s_nfc_file_job_active;
    if (!busy) s_nfc_file_job_active = true;
    portEXIT_CRITICAL(&s_ble_job_mux);
    if (busy) return false;

    ble_file_job_t *job = malloc(sizeof(ble_file_job_t) + len);
    if (job == NULL) goto fail;
    job->is_write = is_write;
    job->len = len;
    memcpy(job->data, data, len);
    if (xTaskCreate(nfc_file_job_task, "nfc_file", 6144, job, 5, NULL) == pdPASS) {
        return true;
    }
    free(job);
fail:
    portENTER_CRITICAL(&s_ble_job_mux);
    s_nfc_file_job_active = false;
    portEXIT_CRITICAL(&s_ble_job_mux);
    return false;
}

/* ==================== P1-04: 0x1202 分片写入 v1 (固件侧) ====================
 * 背景: Android JNI 把写入值 resize 到 GATT_MAX_ATTR_LEN(512), 而 0x1202 的
 * attr_max_len 也是 512, 因此“单包整帧”实际可用只有约 480B; 固件侧单独调大
 * attr_max_len 毫无意义, 必须靠分片协议把上限推到 ~496B/片。
 *
 * 契约真源: tools/ble_protocol.json → nfc_chunk (生成 NFC_CHUNK_* 常量)。
 *   帧头 14B: [0]0x42 'B' [1]0x31 '1' [2]ver(1) [3]flags
 *             [4..5]session u16 LE [6..7]seq u16 LE
 *             [8..11]total_len u32 LE(逻辑整帧长) [12..13]chunk_len u16 LE
 *   片上限 chunk_max = MTU - 3(ATT 头) - 14(本帧头); MTU=512 时为 495B。
 *   seq 从 0 连续递增; flags bit0=LAST(末片), bit1=ABORT(APP 主动放弃)。
 *   重组出的“逻辑整帧”就是老 APP 的 [4B namelen][name][4B clen][content],
 *   末片到达后交给原有 nfc_edit_do_file_write 路径, 解析/落盘语义完全不变。
 *
 * 向后兼容: 老 APP 整帧首字节是 namelen 低字节且 namelen<=64, 第 2/3 字节恒为 0,
 * 不可能是 'B''1'(0x3142=12610>64), 因此 magic 判定不会误伤老帧; 新 APP 只在
 * 整帧 > MTU-3 时改发分片帧。
 *
 * 失败策略: 全部回明确状态码(经 file_read notify 的 [0xFD][code]), 并作废会话,
 * APP 从 seq=0 整帧重发; 固件不做逐片重传(BLE 链路层已保证单片完整)。
 * 并发: 仅一个重组会话, 落盘仍由 s_nfc_file_job_active 串行化。
 * 本函数只在 GATTS 回调里做“校验帧头 + memcpy + 判序”, 不做解析、不碰 SD。 */
static SemaphoreHandle_t s_nfc_chunk_mutex = NULL;
static esp_timer_handle_t s_nfc_chunk_timer = NULL;
static uint8_t  *s_nfc_chunk_buf = NULL;
static uint32_t  s_nfc_chunk_total = 0;
static uint32_t  s_nfc_chunk_used = 0;
static uint16_t  s_nfc_chunk_session = 0;
static uint16_t  s_nfc_chunk_next_seq = 0;
static bool      s_nfc_chunk_active = false;

static bool nfc_chunk_is_frame(const uint8_t *value, uint16_t len)
{
    return len >= NFC_CHUNK_HDR_SIZE &&
           value[0] == NFC_CHUNK_MAGIC0 && value[1] == NFC_CHUNK_MAGIC1;
}

/* 释放会话资源; 调用方必须已持 s_nfc_chunk_mutex */
static void nfc_chunk_reset_locked(void)
{
    free(s_nfc_chunk_buf);
    s_nfc_chunk_buf = NULL;
    s_nfc_chunk_total = 0;
    s_nfc_chunk_used = 0;
    s_nfc_chunk_session = 0;
    s_nfc_chunk_next_seq = 0;
    s_nfc_chunk_active = false;
}

static void nfc_chunk_abort(const char *why, uint8_t err_code)
{
    bool had_session = false;
    if (s_nfc_chunk_mutex != NULL &&
        xSemaphoreTake(s_nfc_chunk_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        had_session = s_nfc_chunk_active;
        nfc_chunk_reset_locked();
        if (s_nfc_chunk_timer != NULL) esp_timer_stop(s_nfc_chunk_timer);
        xSemaphoreGive(s_nfc_chunk_mutex);
    }
    if (had_session) {
        ESP_LOGW(CONN_TAG, "NFC chunk: 会话作废(%s), 状态码 %u", why, (unsigned)err_code);
        /* 0xFF 表示不需要回包(断连/APP 主动放弃) */
        if (err_code != 0xFF) nfc_edit_notify_write_result(err_code);
    }
}

static void nfc_chunk_timeout_cb(void *arg)
{
    (void)arg;
    nfc_chunk_abort("整帧超时", NFCEDIT_ERR_TIMEOUT);
}

/* 开启新会话: 按 total 申请重组缓冲(优先 PSRAM, 退化到内部堆, 再失败回错误码) */
static bool nfc_chunk_begin_locked(uint16_t session, uint32_t total)
{
    nfc_chunk_reset_locked();
    uint8_t *buf = heap_caps_malloc(total, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        buf = heap_caps_malloc(total, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (buf == NULL) return false;
    s_nfc_chunk_buf = buf;
    s_nfc_chunk_total = total;
    s_nfc_chunk_used = 0;
    s_nfc_chunk_session = session;
    s_nfc_chunk_next_seq = 0;
    s_nfc_chunk_active = true;
    return true;
}

static void nfc_chunk_on_write(const uint8_t *value, uint16_t len)
{
    /* 懒创建: 只有真正用到分片协议才付出这 2 个对象的内存 */
    if (s_nfc_chunk_mutex == NULL) {
        s_nfc_chunk_mutex = xSemaphoreCreateMutex();
        if (s_nfc_chunk_mutex == NULL) {
            ESP_LOGE(CONN_TAG, "NFC chunk: 创建互斥量失败, 拒绝分片写入");
            nfc_edit_notify_write_result(NFCEDIT_ERR_BUSY);
            return;
        }
    }
    if (s_nfc_chunk_timer == NULL) {
        esp_timer_create_args_t args = {
            .callback = nfc_chunk_timeout_cb,
            .name = "nfc_chunk",
        };
        if (esp_timer_create(&args, &s_nfc_chunk_timer) != ESP_OK) {
            s_nfc_chunk_timer = NULL;   /* 无超时兜底, 但整帧仍可正常重组 */
            ESP_LOGW(CONN_TAG, "NFC chunk: 创建超时定时器失败, 仅靠断连兜底");
        }
    }

    uint8_t  ver     = value[2];
    uint8_t  flags   = value[3];
    uint16_t session = (uint16_t)(value[4] | ((uint16_t)value[5] << 8));
    uint16_t seq     = (uint16_t)(value[6] | ((uint16_t)value[7] << 8));
    uint32_t total   = (uint32_t)value[8] | ((uint32_t)value[9] << 8) |
                       ((uint32_t)value[10] << 16) | ((uint32_t)value[11] << 24);
    uint16_t clen    = (uint16_t)(value[12] | ((uint16_t)value[13] << 8));

    if (ver != NFC_CHUNK_VER) {
        ESP_LOGE(CONN_TAG, "NFC chunk: 不支持的版本 %u", (unsigned)ver);
        nfc_chunk_abort("版本不支持", NFCEDIT_ERR_VER);
        return;
    }
    if ((uint32_t)clen + NFC_CHUNK_HDR_SIZE != (uint32_t)len) {
        ESP_LOGE(CONN_TAG, "NFC chunk: 帧头 chunk_len=%u 与实际负载 %u 不符",
                 (unsigned)clen, (unsigned)(len - NFC_CHUNK_HDR_SIZE));
        nfc_chunk_abort("片长不符", NFCEDIT_ERR_FRAME);
        return;
    }

    uint8_t  notify_code = 0xFF;   /* 0xFF = 中间片正常, 不回包 */
    uint8_t *submit_buf  = NULL;
    uint32_t submit_len  = 0;

    xSemaphoreTake(s_nfc_chunk_mutex, portMAX_DELAY);

    if ((flags & NFC_CHUNK_FLAG_ABORT) != 0) {
        if (s_nfc_chunk_active) {
            ESP_LOGW(CONN_TAG, "NFC chunk: APP 放弃会话 %u (%u/%u 字节)",
                     (unsigned)s_nfc_chunk_session,
                     (unsigned)s_nfc_chunk_used, (unsigned)s_nfc_chunk_total);
        }
        nfc_chunk_reset_locked();
        if (s_nfc_chunk_timer != NULL) esp_timer_stop(s_nfc_chunk_timer);
        goto done;
    }

    if (seq == 0) {
        if (s_nfc_chunk_active) {
            ESP_LOGW(CONN_TAG, "NFC chunk: 新会话 %u 替换未完成的旧会话 %u (%u/%u 字节)",
                     (unsigned)session, (unsigned)s_nfc_chunk_session,
                     (unsigned)s_nfc_chunk_used, (unsigned)s_nfc_chunk_total);
        }
        if (total < 8 || total > NFC_CHUNK_MAX_TOTAL) {
            ESP_LOGE(CONN_TAG, "NFC chunk: 整帧长度非法 %u (上限 %u)",
                     (unsigned)total, (unsigned)NFC_CHUNK_MAX_TOTAL);
            nfc_chunk_reset_locked();
            if (s_nfc_chunk_timer != NULL) esp_timer_stop(s_nfc_chunk_timer);
            notify_code = NFCEDIT_ERR_OVERFLOW;
            goto done;
        }
        if (!nfc_chunk_begin_locked(session, total)) {
            ESP_LOGE(CONN_TAG, "NFC chunk: 申请 %u 字节重组缓冲失败", (unsigned)total);
            notify_code = NFCEDIT_ERR_OVERFLOW;
            goto done;
        }
        if (s_nfc_chunk_timer != NULL) {
            esp_timer_stop(s_nfc_chunk_timer);
            esp_timer_start_once(s_nfc_chunk_timer, (uint64_t)NFC_CHUNK_TIMEOUT_MS * 1000ULL);
        }
        ESP_LOGI(CONN_TAG, "NFC chunk: 会话 %u 开始, 整帧 %u 字节, 首片 %u 字节",
                 (unsigned)session, (unsigned)total, (unsigned)clen);
    } else {
        if (!s_nfc_chunk_active) {
            notify_code = NFCEDIT_ERR_NO_SESSION;
            goto done;
        }
        if (session != s_nfc_chunk_session) {
            /* 不清现有会话: 可能是上一次传输的残包, 让当前会话继续 */
            ESP_LOGW(CONN_TAG, "NFC chunk: 收到陌生会话 %u (当前 %u)",
                     (unsigned)session, (unsigned)s_nfc_chunk_session);
            notify_code = NFCEDIT_ERR_NO_SESSION;
            goto done;
        }
        if (total != s_nfc_chunk_total) {
            ESP_LOGE(CONN_TAG, "NFC chunk: total_len 中途变化 %u → %u",
                     (unsigned)s_nfc_chunk_total, (unsigned)total);
            nfc_chunk_reset_locked();
            if (s_nfc_chunk_timer != NULL) esp_timer_stop(s_nfc_chunk_timer);
            notify_code = NFCEDIT_ERR_FRAME;
            goto done;
        }
        if (seq != s_nfc_chunk_next_seq) {
            ESP_LOGW(CONN_TAG, "NFC chunk: 序号异常, 期望 %u 实收 %u(乱序/丢片/重复)",
                     (unsigned)s_nfc_chunk_next_seq, (unsigned)seq);
            nfc_chunk_reset_locked();
            if (s_nfc_chunk_timer != NULL) esp_timer_stop(s_nfc_chunk_timer);
            notify_code = NFCEDIT_ERR_SEQ;
            goto done;
        }
    }

    if (s_nfc_chunk_used + clen > s_nfc_chunk_total) {
        ESP_LOGE(CONN_TAG, "NFC chunk: 累计 %u + %u 超过整帧 %u",
                 (unsigned)s_nfc_chunk_used, (unsigned)clen, (unsigned)s_nfc_chunk_total);
        nfc_chunk_reset_locked();
        if (s_nfc_chunk_timer != NULL) esp_timer_stop(s_nfc_chunk_timer);
        notify_code = NFCEDIT_ERR_OVERFLOW;
        goto done;
    }

    memcpy(s_nfc_chunk_buf + s_nfc_chunk_used, value + NFC_CHUNK_HDR_SIZE, clen);
    s_nfc_chunk_used += clen;
    s_nfc_chunk_next_seq++;

    if ((flags & NFC_CHUNK_FLAG_LAST) != 0) {
        if (s_nfc_chunk_used != s_nfc_chunk_total) {
            ESP_LOGE(CONN_TAG, "NFC chunk: 末片到达但累计 %u != 整帧 %u",
                     (unsigned)s_nfc_chunk_used, (unsigned)s_nfc_chunk_total);
            nfc_chunk_reset_locked();
            if (s_nfc_chunk_timer != NULL) esp_timer_stop(s_nfc_chunk_timer);
            notify_code = NFCEDIT_ERR_FRAME;
            goto done;
        }
        if (s_nfc_chunk_timer != NULL) esp_timer_stop(s_nfc_chunk_timer);
        submit_buf = s_nfc_chunk_buf;   /* 所有权移交, worker 深拷贝后由本函数释放 */
        submit_len = s_nfc_chunk_used;
        s_nfc_chunk_buf = NULL;
        s_nfc_chunk_active = false;
        s_nfc_chunk_total = 0;
        s_nfc_chunk_used = 0;
        s_nfc_chunk_session = 0;
        s_nfc_chunk_next_seq = 0;
        ESP_LOGI(CONN_TAG, "NFC chunk: 会话 %u 重组完成, 整帧 %u 字节, 派发落盘",
                 (unsigned)session, (unsigned)submit_len);
    }

done:
    xSemaphoreGive(s_nfc_chunk_mutex);

    if (submit_buf != NULL) {
        if (!nfc_file_job_submit(true, submit_buf, submit_len)) {
            nfc_edit_notify_write_result(NFCEDIT_ERR_BUSY);
        }
        free(submit_buf);
    } else if (notify_code != 0xFF) {
        nfc_edit_notify_write_result(notify_code);
    }
}

/* 音频播放 (0xF3): 直投音频任务, 不再每次 xTaskCreate, 也不经后台 worker。
 * audio_play_file() 只做入队(真正的读卡/解码在常驻音频任务里), 且在队列长度为 1
 * 时用覆盖写, 因此"播放中再点另一条"天然表现为打断切换。播放期间的电源忙碌锁
 * 由音频任务自己在 audio_play_internal() 里持有, 覆盖"预读 + 播放"完整区间。 */


/* ---------------- P2-26: BLE 后台动作队列 ----------------
 * GATTS 写回调运行在 BTC 协议栈任务上, 在回调里直接做阻塞动作会卡住 BT 栈
 * (表现: 写响应延迟、连接超时/断开)。以下动作统一投递到独立 worker, 回调只入队:
 *   · 蜂鸣: audio_play_beep 最长 500ms 的 I2S 写 + 延时
 *   · 停止视频: video_play_stop 最多忙等 1s 等播放任务退出
 *   · WiFi 连接: wifi_connect_ap 内含 50ms vTaskDelay 且会触发扫描/连接
 * 每个 job 自带数据副本, 队列深度 6; 队列/任务在 ble_init() 里创建, 未就绪时
 * 记录日志并丢弃(此时 BLE 本身也没有在跑)。 */
typedef enum {
    BLE_BG_BEEP = 0,
    BLE_BG_VIDEO_STOP,
    BLE_BG_WIFI_CONNECT,
    BLE_BG_GIF_SHOW,     /* 动态壁纸(GIF)上屏: 读整文件+等 LVGL 锁, 不能占用 BT 回调 */
} ble_bg_kind_t;

typedef struct {
    ble_bg_kind_t kind;
    uint32_t      beep_ms;
    char          ssid[33];
    char          password[65];
    char          path[96];   /* BLE_BG_GIF_SHOW 用: 完整 SD 路径 */
} ble_bg_job_t;

#define BLE_BG_QUEUE_DEPTH 6
static QueueHandle_t s_bg_queue = NULL;

static void ble_bg_worker(void *arg)
{
    (void)arg;
    ble_bg_job_t job;
    for (;;) {
        if (xQueueReceive(s_bg_queue, &job, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        switch (job.kind) {
        case BLE_BG_BEEP:
            audio_play_beep(880, job.beep_ms, 70);
            break;
        case BLE_BG_VIDEO_STOP:
            if (video_play_stop() != ESP_OK) {
                ESP_LOGW(CONN_TAG, "视频停止超时: 任务未在 1s 内退出");
            }
            break;
        case BLE_BG_WIFI_CONNECT: {
            extern esp_err_t wifi_connect_ap(const char *ssid, const char *password);
            extern esp_err_t wifi_store_credentials(const char *ssid, const char *password);
            esp_err_t serr = wifi_store_credentials(job.ssid, job.password);
            if (serr != ESP_OK) {
                ESP_LOGE(CONN_TAG, "WiFi 凭据保存失败: %s", esp_err_to_name(serr));
            }
            esp_err_t cerr = wifi_connect_ap(job.ssid, job.password);
            if (cerr != ESP_OK) {
                /* 凭据已保存但协议栈/连接没起来: 必须留痕, 避免"配好网但不通"静默发生 */
                ESP_LOGE(CONN_TAG, "WiFi 连接启动失败(凭据已保存, 下次开机重试): %s",
                         esp_err_to_name(cerr));
            }
            memset(&job, 0, sizeof(job));   /* 明文只在本任务栈上短暂存在 */
            break;
        }
        case BLE_BG_GIF_SHOW:
            if (gif_wallpaper_show(job.path) != ESP_OK) {
                ESP_LOGW(CONN_TAG, "GIF 动态壁纸显示失败: %s", job.path);
            }
            break;
        default:
            break;
        }
    }
}

static bool ble_bg_submit(const ble_bg_job_t *job)
{
    if (s_bg_queue == NULL) {
        ESP_LOGW(CONN_TAG, "后台动作队列未就绪, 丢弃 kind=%d", (int)job->kind);
        return false;
    }
    if (xQueueSend(s_bg_queue, job, 0) != pdTRUE) {
        ESP_LOGW(CONN_TAG, "后台动作队列已满, 丢弃 kind=%d", (int)job->kind);
        return false;
    }
    return true;
}

/* 在 ble_init() 中调用: 创建队列与单实例 worker */
static bool ble_bg_start(void)
{
    if (s_bg_queue != NULL) {
        return true;
    }
    s_bg_queue = xQueueCreate(BLE_BG_QUEUE_DEPTH, sizeof(ble_bg_job_t));
    if (s_bg_queue == NULL) {
        ESP_LOGE(CONN_TAG, "后台动作队列创建失败");
        return false;
    }
    if (xTaskCreate(ble_bg_worker, "ble_bg", 4096, NULL, 4, NULL) != pdPASS) {
        ESP_LOGE(CONN_TAG, "后台动作任务创建失败");
        vQueueDelete(s_bg_queue);
        s_bg_queue = NULL;
        return false;
    }
    return true;
}

/* 上一次音频请求的提交时刻: 用于"播放已结束"的惰性判定 */
static int64_t s_media_audio_t0_us;

/* 提交一次音频播放 (0xF3)。直投音频任务, 不经 ble_bg worker:
 * audio_play_file() 只做一次队列覆盖(长度 1) + 置中断标志, 无 IO、无阻塞,
 * 不会卡住 BTC 回调; 也不会被 worker 上的 GIF 上屏/上传收尾排到后面。
 * 打断语义: 播放中收到新请求一律接受 —— 音频任务在当前块内看到中断标志后
 * 退出旧文件(关 PA/关文件/释放解码上下文), 再领取这条新请求接管。
 * 去重: 只拦"已提交、还没开始播、且不足 1s"的重复包(同一次点击的重发)。 */
static bool media_audio_job_submit(const char *path)
{
    bool dup = false;
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_ble_job_mux);
    if (s_media_audio_active && !audio_is_playing() &&
        (now - s_media_audio_t0_us) <= 1000000) {
        dup = true;   /* 在途未开播: 视为重复提交 */
    }
    if (!dup) {
        s_media_audio_active = true;
        s_media_audio_t0_us = now;
    }
    portEXIT_CRITICAL(&s_ble_job_mux);
    if (dup) {
        ESP_LOGW(CONN_TAG, "音频请求重复(1s 内未开播), 忽略: %s", path);
        return false;
    }

    if (audio_play_file(path) != ESP_OK) {
        portENTER_CRITICAL(&s_ble_job_mux);
        s_media_audio_active = false;
        portEXIT_CRITICAL(&s_ble_job_mux);
        ESP_LOGW(CONN_TAG, "音频播放失败(%s)", path);
        return false;
    }
    return true;
}

/* MTU 协商事件记录: 用于调整 file_read 分片大小 */
static void nfc_edit_update_mtu(uint16_t mtu)
{
    if (mtu > s_biggest_ble_mtu) s_biggest_ble_mtu = mtu;
}

/* 时间制式切换的 UI 侧回调: custom_set_time_format 内部会写 NVS 并直接改 LVGL
 * 标签, 必须在 LVGL 线程执行(BLE GATTS 回调线程禁止直接碰 LVGL) */
static void time_format_async_cb(void *arg)
{
    custom_set_time_format((uintptr_t)arg != 0);
}

/* ---------------- 设备配置服务 0x1400 (APP 下发亮度/蜂鸣/重启/关机等) ------------------------
 * 写特征 0x1401: [cmd 1B][len 1B][payload len B][crc32 4B LE]
 *   CRC 覆盖 cmd+len+payload (多项式 0xEDB88320, 复用 img_crc32);
 *   整包上限 CFG_MAX_SIZE(64B), payload 上限 CFG_PAYLOAD_MAX(58B)。
 * 命令实现情况:
 *   亮度[1B 0..100] → backlight_set_percent; 蜂鸣[ms 2B LE] → 投递 ble_bg 队列异步 audio_play_beep(限幅 500ms);
 *   重启/关机[len=0] → esp_timer 延迟 500ms 执行(让 write response 先发出), 关机=深度睡眠(无 PMIC, KEY/触摸可唤醒);
 *   读版本[len=0] → 日志(版本可经 0x1001 dev_info JSON 获取);
 *   旋转/主题/刷新 → 帧校验通过但设备端暂无对应实现(已知限制, 仅日志) */
static uint16_t config_service_handle = 0;
static uint16_t config_write_handle = 0;
static uint8_t  config_write_buf[CFG_MAX_SIZE + 1] = {0};   /* 协议上限 64 + '\0' 余量 */
static esp_attr_value_t char_val_config_write = {
    .attr_max_len = sizeof(config_write_buf),
    .attr_len = sizeof(config_write_buf),
    .attr_value = config_write_buf,
};
static esp_attr_control_t control_config_write = { .auto_rsp = ESP_GATT_AUTO_RSP };
static esp_gatt_srvc_id_t server_id_config = {
    .id.uuid.len = ESP_UUID_LEN_16,
    .id.uuid.uuid.uuid16 = CONFIG_SERVICE_UUID,
    .id.inst_id = CONFIG_SERVICE_INSTID,
    .is_primary = true,
};
static esp_bt_uuid_t config_write_uuid = {
    .len = ESP_UUID_LEN_16,
    .uuid.uuid16 = CONFIG_WRITE_UUID,
};

/* 延迟执行重启/关机: 在 GATS 写回调(BTC 任务上下文)中不能阻塞, 也不能立即
 * esp_restart(写 response 可能来不及发出), 用一次性 esp_timer 延迟 500ms。 */
#define CFG_EXEC_DELAY_US  (500 * 1000)
#define CFG_BEEP_MAX_MS    500      /* audio_play_beep 为阻塞式整段 malloc+写 I2S, 限幅防堵 BT 任务/防大内存 */
static esp_timer_handle_t s_cfg_exec_timer = NULL;
static int s_cfg_pending_action = 0;   /* 1=重启 2=深度睡眠 */

static void cfg_exec_timer_cb(void *arg)
{
    (void)arg;
    int act = s_cfg_pending_action;
    s_cfg_pending_action = 0;
    if (act == 1) {
        ESP_LOGW(CONN_TAG, "执行 APP 请求的重启");
        esp_restart();
    } else if (act == 2) {
        ESP_LOGW(CONN_TAG, "执行 APP 请求的关机(进入深度睡眠, KEY/触摸可唤醒)");
        power_enter_deep_sleep();
    }
}

static void cfg_schedule_action(int action)
{
    s_cfg_pending_action = action;
    if (s_cfg_exec_timer == NULL) {
        const esp_timer_create_args_t targs = {
            .callback = cfg_exec_timer_cb,
            .name = "cfg_exec",
        };
        if (esp_timer_create(&targs, &s_cfg_exec_timer) != ESP_OK) {
            ESP_LOGE(CONN_TAG, "cfg_exec timer 创建失败, 改为立即执行");
            s_cfg_pending_action = 0;
            if (action == 1) esp_restart();
            else power_enter_deep_sleep();
            return;
        }
    }
    esp_timer_stop(s_cfg_exec_timer);   /* 幂等: 重复下发以最后一次为准 */
    esp_timer_start_once(s_cfg_exec_timer, CFG_EXEC_DELAY_US);
}

static void config_handle_write(const uint8_t *data, size_t len)
{
    /* 帧: [cmd 1B][len 1B][payload len B][crc32 4B LE], CRC 覆盖 cmd+len+payload */
    if (len < (size_t)(CFG_HDR_SIZE + 4) || len > CFG_MAX_SIZE) {
        ESP_LOGW(CONN_TAG, "config: 帧长非法 %d", (int)len);
        return;
    }
    uint8_t cmd  = data[0];
    uint8_t plen = data[1];
    if ((size_t)plen + CFG_HDR_SIZE + 4 != len) {
        ESP_LOGW(CONN_TAG, "config: cmd=%u len 字段与帧长不符(plen=%u)", cmd, plen);
        return;
    }
    uint32_t want = (uint32_t)data[2 + plen] | ((uint32_t)data[3 + plen] << 8) |
                    ((uint32_t)data[4 + plen] << 16) | ((uint32_t)data[5 + plen] << 24);
    uint32_t got  = img_crc32(data, (size_t)plen + CFG_HDR_SIZE);
    if (want != got) {
        ESP_LOGW(CONN_TAG, "config: cmd=%u CRC 校验失败(want=%08lx got=%08lx)", cmd,
                 (unsigned long)want, (unsigned long)got);
        return;
    }
    const uint8_t *pl = &data[2];
    switch (cmd) {
        case CFG_CMD_BRIGHTNESS:
            if (plen != 1 || pl[0] > 100) {
                ESP_LOGW(CONN_TAG, "config: 亮度 payload 非法(plen=%u v=%u)", plen, plen ? pl[0] : 0);
                return;
            }
            backlight_set_percent(pl[0]);
            ESP_LOGI(CONN_TAG, "config: 亮度 → %u%%", pl[0]);
            break;
        case CFG_CMD_BEEP: {
            /* APP buildBeepPayload 为 2B LE (0..65535ms); 兼容 1B 旧格式。阻塞式实现限幅。
             * plen 白名单: plen==0 时 pl 指向 CRC 字段, 会把校验码当时长(越界语义)。 */
            if (plen != 1 && plen != 2) {
                ESP_LOGW(CONN_TAG, "config: 蜂鸣 payload 非法(plen=%u)", plen);
                return;
            }
            uint32_t ms = (plen >= 2) ? ((uint32_t)pl[0] | ((uint32_t)pl[1] << 8)) : (uint32_t)pl[0];
            if (ms == 0) ms = 200;
            if (ms > CFG_BEEP_MAX_MS) {
                ESP_LOGW(CONN_TAG, "config: 蜂鸣 %lu ms 超限, 限幅为 %d ms", (unsigned long)ms, CFG_BEEP_MAX_MS);
                ms = CFG_BEEP_MAX_MS;
            }
            ble_bg_job_t job = { .kind = BLE_BG_BEEP, .beep_ms = ms };
            ble_bg_submit(&job);   /* 不在 BTC 任务里阻塞 500ms 写 I2S */
            ESP_LOGI(CONN_TAG, "config: 蜂鸣 %lu ms", (unsigned long)ms);
            break;
        }
        case CFG_CMD_REBOOT:
            ESP_LOGW(CONN_TAG, "config: 收到重启请求, %d ms 后执行", (int)(CFG_EXEC_DELAY_US / 1000));
            cfg_schedule_action(1);
            break;
        case CFG_CMD_POWER_OFF:
            ESP_LOGW(CONN_TAG, "config: 收到关机请求(无 PMIC, 深度睡眠代替), %d ms 后执行",
                     (int)(CFG_EXEC_DELAY_US / 1000));
            cfg_schedule_action(2);
            break;
        case CFG_CMD_READ_FW_VER:
            ESP_LOGI(CONN_TAG, "config: APP 读取固件版本 = %s (完整信息可经 0x1001 获取)",
                     esp_app_get_description()->version);
            break;
        case CFG_CMD_VOLUME: {
            /* 提示音音量 0..100: 更新 audio 缓存并持久化(与设置页同一 NVS 键)。
             * 注意: 固件音量曲线满幅已硬顶 80%(喇叭供电上限), 100 档 = 80% 输出。 */
            if (plen != 1 || pl[0] > 100) {
                ESP_LOGW(CONN_TAG, "config: 音量 payload 非法(plen=%u)", plen);
                return;
            }
            audio_set_beep_volume(pl[0]);
            nvs_handle_t vh;
            if (nvs_open("settings", NVS_READWRITE, &vh) == ESP_OK) {
                nvs_set_u16(vh, "beep_vol", (uint16_t)pl[0]);
                nvs_commit(vh);
                nvs_close(vh);
            }
            ESP_LOGI(CONN_TAG, "config: 提示音音量 → %u%%", pl[0]);
            break;
        }
        case CFG_CMD_BACKLIGHT: {
            /* 背光阈值: [dim_s 2B LE][off_s 2B LE][dim_pct 1B], 内部限幅并持久化 */
            if (plen != 5) {
                ESP_LOGW(CONN_TAG, "config: 背光 payload 非法(plen=%u)", plen);
                return;
            }
            uint32_t dim_s = (uint32_t)pl[0] | ((uint32_t)pl[1] << 8);
            uint32_t off_s = (uint32_t)pl[2] | ((uint32_t)pl[3] << 8);
            backlight_set_idle_thresholds(dim_s * 1000, off_s * 1000, pl[4]);
            ESP_LOGI(CONN_TAG, "config: 背光 → 调光 %lus / 熄灭 %lus / 调光亮度 %u%%",
                     (unsigned long)(dim_s > 1800 ? 1800 : dim_s),
                     (unsigned long)(off_s > 3600 ? 3600 : off_s), pl[4]);
            break;
        }
        case CFG_CMD_TIME_FORMAT:
            if (plen != 1) {
                ESP_LOGW(CONN_TAG, "config: 时间制式 payload 非法(plen=%u)", plen);
                return;
            }
            /* custom_set_time_format 会写 NVS 并直接改 LVGL 标签, 必须转回 LVGL 线程 */
            if (!ui_async_call(time_format_async_cb, (void *)(uintptr_t)(pl[0] ? 1u : 0u))) {
                ESP_LOGW(CONN_TAG, "config: 时间制式 UI 派发失败(UI 忙)");
            }
            ESP_LOGI(CONN_TAG, "config: 时间制式 → %s", pl[0] ? "24h" : "12h");
            break;
        case CFG_CMD_SLEEP_TIMEOUT:
            /* 本设备没有"闲置自动深睡"功能(旧设置已废弃), 仅保留协议枚举兼容 APP */
            ESP_LOGW(CONN_TAG, "config: cmd=%u(深睡超时) 帧校验通过, 该设备不支持此设置", cmd);
            break;
        case CFG_CMD_THEME:
            /* 主题强调色 [R G B]: 持久化并实时应用到状态栏底色 */
            if (plen != 3) {
                ESP_LOGW(CONN_TAG, "config: 主题色 payload 非法(plen=%u)", plen);
                return;
            }
            ui_theme_accent_set(pl[0], pl[1], pl[2]);
            ESP_LOGI(CONN_TAG, "config: 主题色 → R%u G%u B%u (状态栏)", pl[0], pl[1], pl[2]);
            break;
        case CFG_CMD_ROTATION:
        case CFG_CMD_REFRESH:
            /* 圆屏 LCD 无旋转/刷新模式概念, APP 端已按能力隐藏 */
            ESP_LOGW(CONN_TAG, "config: cmd=%u 帧校验通过, 该设备不支持此设置", cmd);
            break;
        default:
            ESP_LOGW(CONN_TAG, "config: 未知 cmd=%u", cmd);
            break;
    }
}

/* ---------------- 通知推送服务 0x1100 (APP 系统/社交通知上屏) ----------------
 * text 0x1101 WRITE: [cat 1B][text ≤199B UTF-8]   (APP BleProtocol.buildNotifyPacket)
 * cat  0x1102 WRITE: 预留独立分类帧(APP 当前未用, 收到仅记录)
 * ack  0x1103 NOTIFY: [cat 1B][status 1B: 1=已显示] (APP parseNotifyAck 订阅 0x1103 CCC)
 * 显示: LVGL ui_toast(2.6s); GATS 回调在 BTC 任务上下文, 经 lv_async_call 转入
 *      LVGL 线程(strdup 载荷, 回调内释放, 与 nfc_action.c 同一模式)。
 * 已知限制: 中文字体为 149 字符子集, 通知正文生僻字/emoji 将缺字形(空白)。 */
#define NOTIFY_TEXT_MAX     199     /* UTF-8 字节上限(与 APP truncateUtf8Bytes(…,199) 一致) */
static uint16_t notify_service_handle = 0;
static uint16_t notify_text_handle = 0;
static uint16_t notify_cat_handle = 0;
static uint16_t notify_ack_handle = 0;
static uint16_t notify_ack_ccc_handle = 0;
static bool     s_notify_ack_enabled = false;
static uint8_t  notify_text_buf[1 + NOTIFY_TEXT_MAX] = {0};
static uint8_t  notify_cat_buf[1] = {0};
static uint8_t  notify_ack_buf[2] = {0};
static esp_attr_value_t char_val_notify_text = {
    .attr_max_len = sizeof(notify_text_buf), .attr_len = sizeof(notify_text_buf),
    .attr_value = notify_text_buf };
static esp_attr_value_t char_val_notify_cat = {
    .attr_max_len = sizeof(notify_cat_buf), .attr_len = sizeof(notify_cat_buf),
    .attr_value = notify_cat_buf };
static esp_attr_value_t char_val_notify_ack = {
    .attr_max_len = sizeof(notify_ack_buf), .attr_len = sizeof(notify_ack_buf),
    .attr_value = notify_ack_buf };
static esp_attr_control_t control_notify_text = { .auto_rsp = ESP_GATT_AUTO_RSP };
static esp_attr_control_t control_notify_cat  = { .auto_rsp = ESP_GATT_AUTO_RSP };
static esp_attr_control_t control_notify_ack  = { .auto_rsp = ESP_GATT_AUTO_RSP };
static esp_attr_control_t control_notify_ccc  = { .auto_rsp = ESP_GATT_AUTO_RSP };
static esp_gatt_srvc_id_t server_id_notify = {
    .id.uuid.len = ESP_UUID_LEN_16,
    .id.uuid.uuid.uuid16 = NOTIFY_SERVICE_UUID,
    .id.inst_id = NOTIFY_SERVICE_INSTID,
    .is_primary = true,
};
static esp_bt_uuid_t notify_text_uuid = { .len = ESP_UUID_LEN_16, .uuid.uuid16 = NOTIFY_TEXT_UUID };
static esp_bt_uuid_t notify_cat_uuid  = { .len = ESP_UUID_LEN_16, .uuid.uuid16 = NOTIFY_CAT_UUID };
static esp_bt_uuid_t notify_ack_uuid  = { .len = ESP_UUID_LEN_16, .uuid.uuid16 = NOTIFY_ACK_UUID };
static esp_bt_uuid_t notify_ccc_uuid  = { .len = ESP_UUID_LEN_16, .uuid.uuid16 = BLE_CCC_UUID };
/* 同 image_edit_ccc: AUTO_RSP 的 CCC 必须带 attr_max_len != 0 的值缓冲 */
static uint8_t attr_value_notify_ccc[2] = {0};
static esp_attr_value_t char_val_notify_ccc = {
    .attr_max_len = 2, .attr_len = 2, .attr_value = attr_value_notify_ccc };

static void notify_toast_cb(void *p)
{
    ui_toast((const char *)p);
    free(p);
}

/* P3-39: 按 UTF-8 字符边界截断, 避免 "%.180s" 直接把多字节汉字切成半个导致乱码。
 * 返回值 <= max_bytes, 且截断点一定落在某个字符的起始字节之前。 */
static size_t utf8_safe_prefix_len(const char *s, size_t len, size_t max_bytes)
{
    if (len <= max_bytes) {
        return len;
    }
    size_t n = max_bytes;
    /* 0x80..0xBF 是 UTF-8 续字节: 若 s[n] 是续字节, 说明它所属字符被切断, 继续前移 */
    while (n > 0 && (s[n] & 0xC0) == 0x80) {
        n--;
    }
    return n;
}

static void notify_handle_text(const uint8_t *data, size_t len)
{
    /* 帧: [cat 1B][text ≤199B UTF-8]; text 以 NUL 兜底截断 */
    if (len < 1 || len > sizeof(notify_text_buf)) {
        ESP_LOGW(CONN_TAG, "notify: 帧长非法 %d", (int)len);
        return;
    }
    uint8_t cat = data[0];
    char msg[1 + NOTIFY_TEXT_MAX + 12];
    static const char *const cat_names[] = {
        NULL, "微信", "QQ", "来电", "短信", "系统", "日历", "钉钉",
    };
    const char *label = (cat < sizeof(cat_names) / sizeof(cat_names[0]) && cat_names[cat])
                            ? cat_names[cat] : "通知";
    size_t text_len = len - 1;
    char text[NOTIFY_TEXT_MAX + 1];
    memcpy(text, &data[1], text_len);
    text[text_len] = '\0';
    size_t safe_len = utf8_safe_prefix_len(text, text_len, 180);
    snprintf(msg, sizeof(msg), "%s: %.*s", label, (int)safe_len, text);
    ESP_LOGI(CONN_TAG, "notify: cat=%u len=%d", cat, (int)text_len);
    /* 安全: 通知正文属用户隐私, 日志仅记录元数据(见 BadgeNotificationListenerService 同策略) */
    char *payload = strdup(msg);
    if (payload != NULL) {
        if (!ui_async_call(notify_toast_cb, payload)) {
            free(payload);   /* 调度失败必须释放, 防泄漏(项目约定) */
        }
    }
    /* ACK: [cat][status=1 已受理显示] — 仅在 APP 已订阅 0x1103 CCC 时发送 */
    if (s_notify_ack_enabled && notify_ack_handle != 0 && s_voice_connected) {
        uint8_t pkt[2] = { cat, 1 };
        esp_err_t err = esp_ble_gatts_send_indicate(s_voice_gatts_if, conn_id,
                                                    notify_ack_handle, sizeof(pkt), pkt, false);
        if (err != ESP_OK) {
            ESP_LOGW(CONN_TAG, "notify: ACK 发送失败 %s", esp_err_to_name(err));
        }
    }
}

/* ---------------- OTA 固件升级服务已下线 (2026-11-04) ----------------
 * 原 0x1300(数据 0x1301 / 控制 0x1302) 的 START/DATA/END/ABORT 分发、
 * PSRAM 整包缓冲、PROGRESS/RESULT notify 与 esp_ota_* 烧写流程已全部移除。
 * 下线原因: 产品决定取消 OTA, 固件统一由 USB 烧录升级, 避免保留无效入口。
 * 分区表 ota_0/ota_1 本次保留未改, 未来可回收。
 */

static esp_ble_adv_params_t adv_params = {
    .adv_int_min = 0x20,
    .adv_int_max = 0x20,
    .adv_type = ADV_TYPE_IND,
    .own_addr_type = BLE_ADDR_TYPE_PUBLIC,
    .channel_map = ADV_CHNL_ALL,
    .adv_filter_policy = ADV_FILTER_ALLOW_SCAN_ANY_CON_ANY,
};


static uint8_t adv_raw_data[] = {
    0x02, ESP_BLE_AD_TYPE_FLAG, 0x06,
    /* 广播名来自 ble_protocol.h 的 BLE_DEVICE_NAME(单一真源), 长度字段 = 1(type) + 名长 */
    0x09, ESP_BLE_AD_TYPE_NAME_CMPL, 'X','I','-','B','A','D','G','E',
    0x02, ESP_BLE_AD_TYPE_TX_PWR, 0x09,
    0x05, ESP_BLE_AD_TYPE_16SRV_CMPL, 0x00, 0x0B, 0x00, 0x0C,
    0x07, ESP_BLE_AD_MANUFACTURER_SPECIFIC_TYPE,0x4C,0x44,0x64,0x7A,0x62,0x6A
};


/* ---------------- BLE 安全 (P0: 链路加密 + 绑定) ----------------
 * 设备无输入/显示配对能力 → Just Works 配对 + 绑定: 首次连接自动建立
 * 加密链路, 之后凭绑定信息自动重连加密, 手机侧基本无感知。
 * 敏感特征(WiFi 凭证 0x0E01 / 时间同步 0x0F01)要求加密链路才可写,
 * 防止任意 BLE 设备明文嗅探 WiFi 密码或越权篡改系统时间。 */
static void ble_video_end_cb(void)
{
    /* 仅 APP 触发的播放持有忙碌锁; NFC 触发/已 STOP 的播放不再重复释放 */
    if (media_release_busy()) {
        ESP_LOGI(CONN_TAG, "视频播放结束, 忙碌状态已释放");
    } else {
        ESP_LOGI(CONN_TAG, "视频播放结束(未持忙碌锁, 跳过释放)");
    }
}

static void ble_security_init(void)
{
#if BLE_PAIRING_REQUIRE_MITM
    /* P1-14: MITM 模式(默认关闭). 设备无键盘, 只能"显示"配对码,
     * 由手机输入; 需要 APP 配合, 否则新配对无法完成. */
    esp_ble_auth_req_t auth_req = ESP_LE_AUTH_REQ_SC_MITM_BOND;
    esp_ble_io_cap_t  io_cap   = ESP_IO_CAP_DISP_ONLY;
    ESP_LOGW(CONN_TAG, "BLE 配对模式: SC+MITM(DISP_ONLY), 需 APP 输入屏幕配对码");
#else
    esp_ble_auth_req_t auth_req = ESP_LE_AUTH_BOND;                 /* 绑定(重连免再配对) */
    esp_ble_io_cap_t  io_cap   = ESP_IO_CAP_NONE;                  /* 无IO能力 → Just Works */
#endif
    uint8_t key_size = 16;
    uint8_t init_key = ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK;  /* 交换加密/身份密钥 */
    uint8_t rsp_key  = ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK;

    esp_err_t r = ESP_OK;
    if ((r = esp_ble_gap_set_security_param(ESP_BLE_SM_AUTHEN_REQ_MODE, &auth_req, sizeof(auth_req))) != ESP_OK ||
        (r = esp_ble_gap_set_security_param(ESP_BLE_SM_IOCAP_MODE, &io_cap, sizeof(io_cap))) != ESP_OK ||
        (r = esp_ble_gap_set_security_param(ESP_BLE_SM_MAX_KEY_SIZE, &key_size, sizeof(key_size))) != ESP_OK ||
        (r = esp_ble_gap_set_security_param(ESP_BLE_SM_SET_INIT_KEY, &init_key, sizeof(init_key))) != ESP_OK ||
        (r = esp_ble_gap_set_security_param(ESP_BLE_SM_SET_RSP_KEY, &rsp_key, sizeof(rsp_key))) != ESP_OK) {
        ESP_LOGE(CONN_TAG, "BLE 安全参数设置失败: %s(链路将无法加密)", esp_err_to_name(r));
    }
}

/* 建库看门狗: 广播启动早于 GATT 服务构建完成(链式异步)。中途静默失败时
 * 手机照样能配对、能连上, 只是服务不全 —— 现象(APP 连不上)与根因(某个
 * add_char_descr 参数非法)相距很远, 极难定位。这里在广播开始后 5s 做一次
 * 统一体检, 未建完就直接报错, 提示去看上方的 "建库失败" 日志。 */
static void ble_gatts_db_watchdog_cb(void *arg)
{
    (void)arg;
    if (!s_gatt_db_ready) {
        ESP_LOGE(CONN_TAG, "BLE 服务 5s 内未构建完成: 手机可配对但 APP 将无法连接, "
                 "请检查上方 '建库失败' 日志定位断链点");
    }
}
static void ble_gatts_db_watchdog_arm(void)
{
    static esp_timer_handle_t t = NULL;
    static bool armed = false;
    if (armed) {
        return;
    }
    const esp_timer_create_args_t args = {
        .callback = &ble_gatts_db_watchdog_cb, .name = "gatts_db_wd" };
    if (esp_timer_create(&args, &t) != ESP_OK) {
        return;
    }
    armed = true;
    esp_timer_start_once(t, 5 * 1000000);
}

void ble_init(void)
{
    esp_err_t ret;
    /* P0: BLE 控制器(ROM)在内部堆不足时 malloc 失败后直接 assert(emi.c),
     * 无法拦截, 只能提前预检. 控制器 MAX_ACT=6 约需 38KB + Bluedroid 宿主栈,
     * 预检阈值取 80KB, 不够则跳过 BLE, 保证显示/音频/NFC 等其余功能可正常启动 */
    size_t free_heap = esp_get_free_heap_size();
    if (free_heap < 80 * 1024) {
        ESP_LOGE(CONN_TAG, "空闲堆仅 %u 字节, BLE 初始化跳过(避免 ROM assert 重启循环). "
                 "需启用 PSRAM 或降低 BLE/WiFi 内存占用后重试", (unsigned)free_heap);
        return;
    }
    /* P2-26: 建后台动作队列(蜂鸣/停止视频/WiFi 连接), 失败只降级为"回调内直接丢弃",
     * 不影响 BLE 本体启动 */
    ble_bg_start();
    /* P3.2: 释放经典 BT 内存失败不再 abort.
     * mem_release 仅当双模式控制器已启用时才可能返回错误; 单 BLE 模式忽略不影响后续 */
    ret = esp_bt_controller_mem_release(ESP_BT_MODE_CLASSIC_BT);
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(CONN_TAG, "%s mem_release CLASSIC_BT 返回: %s (忽略, 继续 BLE)",
                 __func__, esp_err_to_name(ret));
    }
    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ret = esp_bt_controller_init(&bt_cfg);
    if (ret) {
        ESP_LOGE(CONN_TAG, "%s initialize controller failed: %s", __func__, esp_err_to_name(ret));
        return;
    }
    ret = esp_bt_controller_enable(ESP_BT_MODE_BLE);
    if (ret) {
        ESP_LOGE(CONN_TAG, "%s enable controller failed: %s", __func__, esp_err_to_name(ret));
        return;
    }
    ret = esp_bluedroid_init();
    if (ret) {
        ESP_LOGE(CONN_TAG, "%s init bluetooth failed: %s", __func__, esp_err_to_name(ret));
        return;
    }
    ret = esp_bluedroid_enable();
    if (ret) {
        ESP_LOGE(CONN_TAG, "%s enable bluetooth failed: %s", __func__, esp_err_to_name(ret));
        return;
    }
    ret = esp_ble_gap_register_callback(esp_gap_cb);
    if (ret) {
        ESP_LOGE(CONN_TAG, "%s gap register failed, error code = %x", __func__, ret);
        return;
    }

    ret = esp_ble_gatts_register_callback(gatts_event_handler);
    if (ret) {
        ESP_LOGE(CONN_TAG, "%s gatts register failed, error code = %x", __func__, ret);
        return;
    }
    ret = esp_ble_gatts_app_register(APP_ID_PLACEHOLDER);
    if (ret) {
        ESP_LOGE(CONN_TAG, "%s gatts app register failed, error code = %x", __func__, ret);
        return;
    }
    ret = esp_ble_gatt_set_local_mtu(512);
    if (ret) {
        ESP_LOGE(CONN_TAG, "set local  MTU failed, error code = %x", ret);
        return;
    }
    ret = esp_ble_gap_set_device_name(device_name);
    if (ret) {
        ESP_LOGE(CONN_TAG, "set device name failed, error code = %x", ret);
        return;
    }
    /* P0: BLE 安全——绑定 + 链路加密(Just Works), 需在广播前配置 */
    ble_security_init();
    /* 视频自然播完/失败时清媒体标志与忙碌锁(否则自动深睡被永久抑制) */
    video_set_end_callback(ble_video_end_cb);
    ret = esp_ble_gap_config_adv_data_raw(adv_raw_data, sizeof(adv_raw_data));
    if (ret) {
        ESP_LOGE(CONN_TAG, "config adv data failed, error code = %x", ret);
    }
    ble_gatts_db_watchdog_arm();
}



/* ---------------- 广播恢复兜底 + 断连诊断 ----------------
 * 只做"恢复广播"与诊断日志, 不改变正常路径行为, 也不新增常驻任务:
 * 失败重试用一次性 esp_timer(200~500ms 区间, 取 300ms), 最多 5 次。
 * 触发点: 断连后、广播启动完成事件回报失败、start_advertising 同步返回错误。 */
#define ADV_RETRY_MAX        5
#define ADV_RETRY_DELAY_MS   300

static esp_timer_handle_t s_adv_retry_timer;
static bool               s_adv_retry_timer_ok;
static volatile bool      s_adv_retry_pending;
static uint32_t           s_adv_retry_count;

static void adv_retry_timer_cb(void *arg)
{
    (void)arg;
    s_adv_retry_pending = false;
    esp_err_t r = esp_ble_gap_start_advertising(&adv_params);
    ESP_LOGW(CONN_TAG, "广播重试(定时器) 第 %u/%u 次 -> %s",
             (unsigned)s_adv_retry_count, (unsigned)ADV_RETRY_MAX, esp_err_to_name(r));
}

static void adv_retry_schedule(const char *why)
{
    if (s_adv_retry_pending) {
        return;   /* 已排一次, 不重复排 */
    }
    if (s_adv_retry_count >= ADV_RETRY_MAX) {
        ESP_LOGE(CONN_TAG, "广播恢复失败: 已重试 %u 次仍失败(%s), 本次放弃",
                 (unsigned)s_adv_retry_count, why);
        s_adv_retry_count = 0;
        return;
    }
    if (!s_adv_retry_timer_ok) {
        esp_timer_create_args_t a = { .callback = adv_retry_timer_cb, .name = "adv_retry" };
        if (esp_timer_create(&a, &s_adv_retry_timer) != ESP_OK) {
            ESP_LOGE(CONN_TAG, "广播重试定时器创建失败(%s), 无法自动恢复广播", why);
            return;
        }
        s_adv_retry_timer_ok = true;
    }
    s_adv_retry_count++;
    s_adv_retry_pending = true;
    esp_timer_stop(s_adv_retry_timer);
    esp_timer_start_once(s_adv_retry_timer, ADV_RETRY_DELAY_MS * 1000ULL);
    ESP_LOGW(CONN_TAG, "广播启动失败(%s) -> 第 %u/%u 次退避重试(%dms 后)",
             why, (unsigned)s_adv_retry_count, (unsigned)ADV_RETRY_MAX, ADV_RETRY_DELAY_MS);
}

/* 统一发起广播并记录同步返回值; 同步失败立刻进入退避重试 */
static esp_err_t adv_start_now(const char *why)
{
    esp_err_t r = esp_ble_gap_start_advertising(&adv_params);
    ESP_LOGI(CONN_TAG, "广播启动请求(%s): %s", why, esp_err_to_name(r));
    if (r != ESP_OK) {
        adv_retry_schedule(why);
    }
    return r;
}

/* 事件现场快照: 连接态、AI notify、内部堆。
 * connected/ai_notify 由调用方显式传入: 断连路径需要在清理标志前取"断前值"。 */
static void adv_diag_dump(const char *where, int connected, int ai_notify)
{
    ESP_LOGI(CONN_TAG, "[诊断] %s: connected=%d ai_notify=%d 内部空闲=%uKB 最大连续=%uKB",
             where, connected, ai_notify,
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024));
}

static void esp_gap_cb(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param)
{
    switch (event) {
        case ESP_GAP_BLE_ADV_DATA_RAW_SET_COMPLETE_EVT:
            ESP_LOGI(CONN_TAG, "Advertising data set, status %d", param->adv_data_raw_cmpl.status);
            adv_start_now("广播数据就绪");
            break;
        case ESP_GAP_BLE_ADV_START_COMPLETE_EVT:
            if (param->adv_start_cmpl.status != ESP_BT_STATUS_SUCCESS) {
                ESP_LOGE(CONN_TAG, "Advertising start failed, status %d",
                         param->adv_start_cmpl.status);
                adv_diag_dump("广播启动失败", 0, 0);
                adv_retry_schedule("广播启动完成事件失败");
                break;
            }
            s_adv_retry_count = 0;       /* 成功即清零, 下次断连重新计数 */
            s_adv_retry_pending = false;
            ESP_LOGI(CONN_TAG, "Advertising start successfully");
            adv_diag_dump("广播启动成功", 0, 0);
            break;
        case ESP_GAP_BLE_ADV_STOP_COMPLETE_EVT:
            if (param->adv_stop_cmpl.status != ESP_BT_STATUS_SUCCESS) {
                ESP_LOGE(CONN_TAG, "Advertising stop failed, status %d", param->adv_stop_cmpl.status);
            }
            ESP_LOGI(CONN_TAG, "Advertising stop successfully");
            break;
        case ESP_GAP_BLE_UPDATE_CONN_PARAMS_EVT:
            ESP_LOGI(CONN_TAG, "Connection params update, status %d, conn_int %d, latency %d, timeout %d",
                        param->update_conn_params.status,
                        param->update_conn_params.conn_int,
                        param->update_conn_params.latency,
                        param->update_conn_params.timeout);
            /* 空口吞吐诊断: AI 会话期请求 6~9(7.5~11.25ms); 若手机仍给 18(22.5ms),
             * 单帧 493B 的 1 写/连接事件只有 21.9KB/s, 低于 16k 单声道所需的 32KB/s */
            if (s_ai_fast_link && param->update_conn_params.status == 0 &&
                param->update_conn_params.conn_int > 0) {
                if (param->update_conn_params.conn_int > 9) {
                    ESP_LOGW(CONN_TAG, "AI 加速未生效: 协商 conn_int=%d(%.2fms), 空口上限约 %uB/s",
                             param->update_conn_params.conn_int,
                             param->update_conn_params.conn_int * 1.25,
                             (unsigned)((uint64_t)VS_MAX_PAYLOAD * 1000u /
                                        (uint32_t)(param->update_conn_params.conn_int * 5 / 4)));
                } else {
                    ESP_LOGI(CONN_TAG, "AI 加速已生效: conn_int=%d(%.2fms), 空口上限约 %uB/s",
                             param->update_conn_params.conn_int,
                             param->update_conn_params.conn_int * 1.25,
                             (unsigned)((uint64_t)VS_MAX_PAYLOAD * 1000u /
                                        (uint32_t)(param->update_conn_params.conn_int * 5 / 4)));
                }
            }
            break;
        case ESP_GAP_BLE_PHY_UPDATE_COMPLETE_EVT:
            /* 空口吞吐排查: 记录协商后的 PHY(1=1M, 2=2M, 4=Coded) */
            ESP_LOGI(CONN_TAG, "PHY 更新完成: status %d tx %d rx %d",
                     param->phy_update.status,
                     (int)param->phy_update.tx_phy,
                     (int)param->phy_update.rx_phy);
            break;
        case ESP_GAP_BLE_SEC_REQ_EVT:
            /* 对端(手机)发起安全请求: 接受, 由协议栈完成配对加密 */
            ESP_LOGI(CONN_TAG, "BLE 安全请求, 接受");
            esp_ble_gap_security_rsp(param->ble_security.ble_req.bd_addr, true);
            break;
        case ESP_GAP_BLE_PASSKEY_NOTIF_EVT: {
            /* P1-14: 仅 MITM 模式会触发; Just Works 下协议栈不会产生该事件.
             * 串口日志 + 屏幕提示双通道, 便于现场核对 APP 输入的配对码. */
            unsigned passkey = (unsigned)param->ble_security.key_notif.passkey;
            ESP_LOGW(CONN_TAG, "BLE 配对码 %06u (请在 APP 输入)", passkey);
            char msg[40];
            snprintf(msg, sizeof(msg), "配对码 %06u", passkey);
            ui_toast_async(msg);
            break;
        }
        case ESP_GAP_BLE_AUTH_CMPL_EVT:
            if (param->ble_security.auth_cmpl.success) {
                s_bond_done = true;   /* 对端已先行完成配对 → 取消本端延迟发起 */
                ESP_LOGI(CONN_TAG, "BLE 配对/加密成功, 远端 "ESP_BD_ADDR_STR,
                         ESP_BD_ADDR_HEX(param->ble_security.auth_cmpl.bd_addr));
            } else {
                ESP_LOGW(CONN_TAG, "BLE 配对/加密失败(WiFi 凭证/时间同步特征将不可写)");
            }
            break;
        default:
            break;
    }
}

static void gatts_event_handler(esp_gatts_cb_event_t event, esp_gatt_if_t gatts_if, esp_ble_gatts_cb_param_t *param)
{
    switch (event) {
        case ESP_GATTS_REG_EVT:
            ESP_LOGI(CONN_TAG, "GATT server register, status %d, app_id %d",param->reg.status, param->reg.app_id);
            s_voice_gatts_if = gatts_if;
            s_media_gatts_if = gatts_if;
            // 创建图片传输服务
            GATTS_CREATE_SVC(gatts_if,&server_id_image,10);
            break;
        case ESP_GATTS_CREATE_EVT:
            if (param->create.status == ESP_GATT_OK) {
                // ESP_LOGI(CONN_TAG, "服务创建成功,句柄:0x%x,instid:0x%02x",param->create.service_handle,param->create.service_id.id.inst_id);
                if (param->create.service_id.id.inst_id == (uint16_t)IMAGE_SERVICE_INSTID) {
                    image_service_handle = param->create.service_handle;
                    GATTS_ADD_CHAR(
                        image_service_handle,
                        &image_write_uuid,
                        ESP_GATT_PERM_WRITE_ENCRYPTED,   /* 图片数据: 仅加密链路可写(防嗅探) */
                        ESP_GATT_CHAR_PROP_BIT_WRITE,
                        &char_val_image_write,
                        &control_image_write 
                    );
                    GATTS_ADD_CHAR(
                        image_service_handle,
                        &image_edit_uuid,
                        ESP_GATT_PERM_READ_ENCRYPTED | ESP_GATT_PERM_WRITE_ENCRYPTED,
                        /* P1: 增加 NOTIFY —— 图传校验结果(OK/CRC 不符/丢包)需回传 APP,
                         * 否则 APP 永远显示"推送成功", 实际坏图已写进 SD 卡 */
                        ESP_GATT_CHAR_PROP_BIT_WRITE | ESP_GATT_CHAR_PROP_BIT_NOTIFY,
                        &char_val_image_edit,
                        &control_image_edit
                    );
                    ESP_LOGI(CONN_TAG, "图片传输服务创建成功，句柄: %x", image_service_handle);
                } else if (param->create.service_id.id.inst_id == (uint16_t)VOICE_SERVICE_INSTID) {
                    voice_service_handle = param->create.service_handle;
                    GATTS_ADD_CHAR(
                        voice_service_handle,
                        &voice_tx_uuid,
                        ESP_GATT_PERM_READ,
                        ESP_GATT_CHAR_PROP_BIT_NOTIFY,
                        &char_val_voice_tx,
                        &control_voice_tx
                    );
                    ESP_LOGI(CONN_TAG, "语音对话服务创建成功，句柄: %x", voice_service_handle);
                } else if (param->create.service_id.id.inst_id == (uint16_t)MEDIA_SERVICE_INSTID) {
                    media_service_handle = param->create.service_handle;
                    GATTS_ADD_CHAR(
                        media_service_handle,
                        &media_ctrl_uuid,
                        ESP_GATT_PERM_WRITE_ENCRYPTED,   /* 媒体控制: 仅加密链路可写(防越权触发) */
                        ESP_GATT_CHAR_PROP_BIT_WRITE,
                        &char_val_media_ctrl,
                        &control_media_ctrl
                    );
                    ESP_LOGI(CONN_TAG, "媒体控制服务创建成功，句柄: %x", media_service_handle);
                } else if (param->create.service_id.id.inst_id == (uint16_t)WIFI_CFG_SERVICE_INSTID) {
                    wifi_cfg_service_handle = param->create.service_handle;
                    GATTS_ADD_CHAR(
                        wifi_cfg_service_handle,
                        &wifi_cfg_write_uuid,
                        ESP_GATT_PERM_WRITE_ENCRYPTED,   /* P0: WiFi 凭证仅加密链路可写 */
                        ESP_GATT_CHAR_PROP_BIT_WRITE,
                        &char_val_wifi_cfg_write,
                        &control_wifi_cfg_write
                    );
                    ESP_LOGI(CONN_TAG, "WiFi 配置服务创建成功，句柄: %x", wifi_cfg_service_handle);
                } else if (param->create.service_id.id.inst_id == (uint16_t)TIME_SYNC_SERVICE_INSTID) {
                    time_sync_service_handle = param->create.service_handle;
                    GATTS_ADD_CHAR(
                        time_sync_service_handle,
                        &time_sync_write_uuid,
                        ESP_GATT_PERM_WRITE_ENCRYPTED,   /* P0: 时间同步仅加密链路可写 */
                        ESP_GATT_CHAR_PROP_BIT_WRITE,
                        &char_val_time_sync_write,
                        &control_time_sync_write
                    );
                    ESP_LOGI(CONN_TAG, "时间同步服务创建成功，句柄: %x", time_sync_service_handle);
                } else if (param->create.service_id.id.inst_id == (uint16_t)DEV_INFO_SERVICE_INSTID) {
                    dev_info_service_handle = param->create.service_handle;
                    GATTS_ADD_CHAR(
                        dev_info_service_handle,
                        &dev_info_read_uuid,
                        ESP_GATT_PERM_READ,
                        ESP_GATT_CHAR_PROP_BIT_READ,
                        &char_val_dev_info_read,
                        &control_dev_info_read
                    );
                    ESP_LOGI(CONN_TAG, "设备信息服务创建成功，句柄: %x", dev_info_service_handle);
                } else if (param->create.service_id.id.inst_id == (uint16_t)NFC_EDIT_SERVICE_INSTID) {
                    nfc_edit_service_handle = param->create.service_handle;
                    /* 0x1201 file_read: WRITE + NOTIFY (写下发文件名; notify 回分片内容或结果) */
                    GATTS_ADD_CHAR(
                        nfc_edit_service_handle,
                        &nfc_edit_file_read_uuid,
                        ESP_GATT_PERM_WRITE_ENCRYPTED,   /* 白名单已防路径穿越, 但仅加密链路 */
                        ESP_GATT_CHAR_PROP_BIT_WRITE | ESP_GATT_CHAR_PROP_BIT_NOTIFY,
                        &char_val_nfc_edit_file_read,
                        &control_nfc_edit_file_read
                    );
                    ESP_LOGI(CONN_TAG, "NFC 编辑服务创建成功，句柄: %x", nfc_edit_service_handle);
                } else if (param->create.service_id.id.inst_id == (uint16_t)CONFIG_SERVICE_INSTID) {
                    config_service_handle = param->create.service_handle;
                    GATTS_ADD_CHAR(
                        config_service_handle,
                        &config_write_uuid,
                        ESP_GATT_PERM_WRITE_ENCRYPTED,   /* 设备配置: 仅加密链路可写(防越权重启/关机) */
                        ESP_GATT_CHAR_PROP_BIT_WRITE,
                        &char_val_config_write,
                        &control_config_write
                    );
                    ESP_LOGI(CONN_TAG, "设备配置服务创建成功，句柄: %x", config_service_handle);
                } else if (param->create.service_id.id.inst_id == (uint16_t)NOTIFY_SERVICE_INSTID) {
                    notify_service_handle = param->create.service_handle;
                    GATTS_ADD_CHAR(
                        notify_service_handle,
                        &notify_text_uuid,
                        ESP_GATT_PERM_WRITE_ENCRYPTED,   /* 通知内容: 仅加密链路可写(隐私) */
                        ESP_GATT_CHAR_PROP_BIT_WRITE,
                        &char_val_notify_text,
                        &control_notify_text
                    );
                    GATTS_ADD_CHAR(
                        notify_service_handle,
                        &notify_cat_uuid,
                        ESP_GATT_PERM_WRITE_ENCRYPTED,
                        ESP_GATT_CHAR_PROP_BIT_WRITE,
                        &char_val_notify_cat,
                        &control_notify_cat
                    );
                    GATTS_ADD_CHAR(
                        notify_service_handle,
                        &notify_ack_uuid,
                        ESP_GATT_PERM_READ,
                        ESP_GATT_CHAR_PROP_BIT_NOTIFY,
                        &char_val_notify_ack,
                        &control_notify_ack
                    );
                    ESP_LOGI(CONN_TAG, "通知推送服务创建成功，句柄: %x", notify_service_handle);
                }
            } else {
                ESP_LOGE(CONN_TAG, "服务创建失败，状态: %d", param->create.status);
            }
            break;

        case ESP_GATTS_ADD_CHAR_EVT:
            if (param->add_char.status == ESP_GATT_OK) {
                // ESP_LOGI(CONN_TAG, "特征创建成功,句柄:0x%x,UUID:0x%04x",param->add_char.attr_handle,param->add_char.char_uuid.uuid.uuid16);
                if (param->add_char.char_uuid.uuid.uuid16 == (uint16_t)IMAGE_WRITE_UUID) {
                    image_write_handle = param->add_char.attr_handle;
                    ESP_LOGI(CONN_TAG, "图片写入特征创建成功,句柄: %d", image_write_handle);
                }else if (param->add_char.char_uuid.uuid.uuid16 == (uint16_t)IMAGE_EDIT_UUID) {
                    image_edit_handle = param->add_char.attr_handle;
                    ESP_LOGI(CONN_TAG, "图片编辑特征创建成功,句柄: %d", image_edit_handle);
                    /* 先挂 CCC 描述符(支持结果 notify), 完成后再启动服务。
                     *
                     * 注意: CCC(0x2902) 只是通知开关, 不承载敏感数据, 故统一不要求
                     * 加密链路(本文件 6 个 CCC 全部如此)。原因: APP 在连接后约 400ms
                     * 就会写 CCC 订阅, 而链路加密(SMP)需要更长时间才就绪; 若要求加密,
                     * 订阅写会被 GATT 层以 INSUFFICIENT_ENCRYPTION 拒绝, 固件收不到订阅,
                     * 于是所有结果 notify 都不回传, 表现为 APP 收不到 RESUME 与图传校验
                     * 结果(只能靠 8s 超时降级判定)。真正的数据通道(0x0B01 / 0x0C02 /
                     * 0x0E01 / 0x1401) 仍为 WRITE_ENCRYPTED, 安全性不受影响。 */
                    GATTS_ADD_DESCR(
                        image_service_handle,
                        &image_edit_ccc_uuid,
                        ESP_GATT_PERM_READ | ESP_GATT_PERM_WRITE,
                        &char_val_image_edit_ccc,
                        &control_image_edit_ccc
                    );
                } else if (param->add_char.char_uuid.uuid.uuid16 == (uint16_t)VOICE_TX_UUID) {
                    voice_tx_handle = param->add_char.attr_handle;
                    ESP_LOGI(CONN_TAG, "语音 TX(notify)特征创建成功,句柄: %d", voice_tx_handle);
                    /* 为 TX 添加 CCC(0x2902) 描述符以允许通知。
                     * (权限与图传 CCC 一致, 不要求加密, 理由见 0x0B02 处注释) */
                    GATTS_ADD_DESCR(
                        voice_service_handle,
                        &voice_ccc_uuid,
                        ESP_GATT_PERM_READ | ESP_GATT_PERM_WRITE,
                        &char_val_voice_ccc,
                        &control_voice_ccc
                    );
                } else if (param->add_char.char_uuid.uuid.uuid16 == (uint16_t)VOICE_RX_UUID) {
                    voice_rx_handle = param->add_char.attr_handle;
                    ESP_LOGI(CONN_TAG, "语音 RX(write)特征创建成功,句柄: %d", voice_rx_handle);
                    /* P1-B: RX 之后继续加 ai_ctrl(0x0C03) -> ai_state(0x0C04) -> ai_state CCC,
                     * 全部就绪后才 start_service, 保证句柄表顺序稳定可预期。 */
                    GATTS_ADD_CHAR(
                        voice_service_handle,
                        &voice_ai_ctrl_uuid,
                        ESP_GATT_PERM_WRITE_ENCRYPTED,   /* AI 控制: 仅加密链路可写 */
                        ESP_GATT_CHAR_PROP_BIT_WRITE,     /* Write 有响应(APP 用 WRITE_TYPE_DEFAULT) */
                        &char_val_voice_ai_ctrl,
                        &control_voice_ai_ctrl
                    );
                } else if (param->add_char.char_uuid.uuid.uuid16 == (uint16_t)VOICE_AI_CTRL_UUID) {
                    voice_ai_ctrl_handle = param->add_char.attr_handle;
                    ESP_LOGI(CONN_TAG, "AI ctrl(write)特征创建成功,句柄: %d", voice_ai_ctrl_handle);
                    GATTS_ADD_CHAR(
                        voice_service_handle,
                        &voice_ai_state_uuid,
                        ESP_GATT_PERM_READ,
                        ESP_GATT_CHAR_PROP_BIT_NOTIFY,
                        &char_val_voice_ai_state,
                        &control_voice_ai_state
                    );
                } else if (param->add_char.char_uuid.uuid.uuid16 == (uint16_t)VOICE_AI_STATE_UUID) {
                    voice_ai_state_handle = param->add_char.attr_handle;
                    ESP_LOGI(CONN_TAG, "AI state(notify)特征创建成功,句柄: %d", voice_ai_state_handle);
                    GATTS_ADD_DESCR(
                        voice_service_handle,
                        &voice_ccc_uuid,
                        ESP_GATT_PERM_READ | ESP_GATT_PERM_WRITE,
                        &char_val_voice_ai_state_ccc,
                        &control_voice_ai_state_ccc
                    );
                } else if (param->add_char.char_uuid.uuid.uuid16 == (uint16_t)MEDIA_CTRL_UUID) {
                    media_ctrl_handle = param->add_char.attr_handle;
                    ESP_LOGI(CONN_TAG, "媒体控制特征创建成功,句柄: %d", media_ctrl_handle);
                    esp_ble_gatts_start_service(media_service_handle);
                    s_media_svc_ready = true;
                    ESP_LOGI(CONN_TAG, "媒体控制服务已启动");
                    /* 媒体服务就绪后, 创建 WiFi 配置服务 */
                    GATTS_CREATE_SVC(gatts_if, &server_id_wifi_cfg, 6);
                } else if (param->add_char.char_uuid.uuid.uuid16 == (uint16_t)WIFI_CFG_WRITE_UUID) {
                    wifi_cfg_write_handle = param->add_char.attr_handle;
                    ESP_LOGI(CONN_TAG, "WiFi 配置特征创建成功,句柄: %d", wifi_cfg_write_handle);
                    esp_ble_gatts_start_service(wifi_cfg_service_handle);
                    ESP_LOGI(CONN_TAG, "WiFi 配置服务已启动");
                    /* WiFi 配置服务就绪后, 创建时间同步服务 */
                    GATTS_CREATE_SVC(gatts_if, &server_id_time_sync, 6);
                } else if (param->add_char.char_uuid.uuid.uuid16 == (uint16_t)TIME_SYNC_WRITE_UUID) {
                    time_sync_write_handle = param->add_char.attr_handle;
                    ESP_LOGI(CONN_TAG, "时间同步特征创建成功,句柄: %d", time_sync_write_handle);
                    esp_ble_gatts_start_service(time_sync_service_handle);
                    ESP_LOGI(CONN_TAG, "时间同步服务已启动");
                    /* 时间同步服务就绪后, 创建设备信息服务 */
                    GATTS_CREATE_SVC(gatts_if, &server_id_dev_info, 6);
                } else if (param->add_char.char_uuid.uuid.uuid16 == (uint16_t)DEV_INFO_READ_UUID) {
                    dev_info_read_handle = param->add_char.attr_handle;
                    ESP_LOGI(CONN_TAG, "设备信息特征创建成功,句柄: %d", dev_info_read_handle);
                    esp_ble_gatts_start_service(dev_info_service_handle);
                    ESP_LOGI(CONN_TAG, "设备信息服务已启动");
                    /* 设备信息服务就绪后, 创建 NFC 编辑器服务 (Phase 2) */
                    /* v1.5: 服务属性数 10→12, 为 exec_uid(声明+值) 留出空间 */
                    GATTS_CREATE_SVC(gatts_if, &server_id_nfc_edit, 12);
                } else if (param->add_char.char_uuid.uuid.uuid16 == (uint16_t)NFC_EDIT_FILE_READ_UUID) {
                    nfc_edit_file_read_handle = param->add_char.attr_handle;
                    ESP_LOGI(CONN_TAG, "NFC file_read 特征创建成功,句柄: %d", nfc_edit_file_read_handle);
                    /* 挂 CCC(0x2902) 让 APP 订阅分片内容与错误/写入结果 */
                    GATTS_ADD_DESCR(
                        nfc_edit_service_handle,
                        &nfc_edit_ccc_uuid_ro,
                        ESP_GATT_PERM_READ | ESP_GATT_PERM_WRITE,
                        &char_val_nfc_read_ccc,
                        &control_nfc_edit_read_ccc
                    );
                } else if (param->add_char.char_uuid.uuid.uuid16 == (uint16_t)NFC_EDIT_FILE_WRITE_UUID) {
                    nfc_edit_file_write_handle = param->add_char.attr_handle;
                    ESP_LOGI(CONN_TAG, "NFC file_write 特征创建成功,句柄: %d", nfc_edit_file_write_handle);
                    /* file_write 无 NOTIFY, 结果经 file_read 通道 notify。当前特征就绪后
                     * 再添加 capture_uid 特征, 保证顺序。*/
                    GATTS_ADD_CHAR(
                        nfc_edit_service_handle,
                        &nfc_edit_capture_uuid,
                        ESP_GATT_PERM_WRITE_ENCRYPTED,
                        ESP_GATT_CHAR_PROP_BIT_WRITE | ESP_GATT_CHAR_PROP_BIT_NOTIFY,
                        &char_val_nfc_edit_capture,
                        &control_nfc_edit_capture
                    );
                } else if (param->add_char.char_uuid.uuid.uuid16 == (uint16_t)NFC_EDIT_CAPTURE_UID_UUID) {
                    nfc_edit_capture_handle = param->add_char.attr_handle;
                    ESP_LOGI(CONN_TAG, "NFC capture_uid 特征创建成功,句柄: %d", nfc_edit_capture_handle);
                    /* 挂 capture CCC 后加 exec_uid(0x1204), 再启动服务 */
                    GATTS_ADD_DESCR(
                        nfc_edit_service_handle,
                        &nfc_edit_ccc_uuid_cap,
                        ESP_GATT_PERM_READ | ESP_GATT_PERM_WRITE,
                        &char_val_nfc_cap_ccc,
                        &control_nfc_edit_capture_ccc
                    );
                } else if (param->add_char.char_uuid.uuid.uuid16 == (uint16_t)NFC_EDIT_EXEC_UID_UUID) {
                    nfc_edit_exec_handle = param->add_char.attr_handle;
                    ESP_LOGI(CONN_TAG, "NFC exec_uid 特征创建成功,句柄: %d → 启动 NFC 编辑服务", nfc_edit_exec_handle);
                    esp_ble_gatts_start_service(nfc_edit_service_handle);
                    /* NFC 编辑服务就绪后, 创建设备配置服务 (0x1400) */
                    GATTS_CREATE_SVC(gatts_if, &server_id_config, 6);
                } else if (param->add_char.char_uuid.uuid.uuid16 == (uint16_t)CONFIG_WRITE_UUID) {
                    config_write_handle = param->add_char.attr_handle;
                    ESP_LOGI(CONN_TAG, "设备配置写入特征创建成功,句柄: %d", config_write_handle);
                    esp_ble_gatts_start_service(config_service_handle);
                    ESP_LOGI(CONN_TAG, "设备配置服务已启动");
                    /* 设备配置服务就绪后, 创建通知推送服务 (0x1100) */
                    GATTS_CREATE_SVC(gatts_if, &server_id_notify, 8);
                } else if (param->add_char.char_uuid.uuid.uuid16 == (uint16_t)NOTIFY_TEXT_UUID) {
                    notify_text_handle = param->add_char.attr_handle;
                    ESP_LOGI(CONN_TAG, "通知 text 特征创建成功,句柄: %d", notify_text_handle);
                } else if (param->add_char.char_uuid.uuid.uuid16 == (uint16_t)NOTIFY_CAT_UUID) {
                    notify_cat_handle = param->add_char.attr_handle;
                    ESP_LOGI(CONN_TAG, "通知 cat 特征创建成功,句柄: %d", notify_cat_handle);
                } else if (param->add_char.char_uuid.uuid.uuid16 == (uint16_t)NOTIFY_ACK_UUID) {
                    notify_ack_handle = param->add_char.attr_handle;
                    ESP_LOGI(CONN_TAG, "通知 ack 特征创建成功,句柄: %d", notify_ack_handle);
                    /* ack 是设备→APP 的 notify 通道, 挂 CCC 供 APP 订阅 */
                    GATTS_ADD_DESCR(
                        notify_service_handle,
                        &notify_ccc_uuid,
                        ESP_GATT_PERM_READ | ESP_GATT_PERM_WRITE,
                        &char_val_notify_ccc,
                        &control_notify_ccc
                    );
                }
            } else {
                ESP_LOGE(CONN_TAG, "特征创建失败，状态: %d", param->add_char.status);
            }
            break;
        case ESP_GATTS_ADD_CHAR_DESCR_EVT:
            if (param->add_char_descr.status == ESP_GATT_OK) {
                /* 注意: 图片服务与语音服务的 CCC 都是 0x2902, 只能靠所属服务句柄区分 */
                if (param->add_char_descr.service_handle == image_service_handle) {
                    image_edit_ccc_handle = param->add_char_descr.attr_handle;
                    ESP_LOGI(CONN_TAG, "图传结果 CCC 描述符创建成功,句柄: %d", image_edit_ccc_handle);
                    esp_ble_gatts_start_service(image_service_handle);
                    /* 图片服务就绪后, 创建语音对话服务
                     * P1-B: 句柄数 10 -> 12 (服务声明1 + TX2+CCC1 + RX2 + ai_ctrl2 + ai_state2+CCC1 = 11) */
                    GATTS_CREATE_SVC(gatts_if, &server_id_voice, 12);
                } else if (param->add_char_descr.service_handle == voice_service_handle) {
                    /* P1-B: 语音服务有两个 CCC, 用步骤计数区分 */
                    if (s_voice_descr_step == 0) {
                        voice_ccc_handle = param->add_char_descr.attr_handle;
                        s_voice_descr_step = 1;
                        ESP_LOGI(CONN_TAG, "语音 TX CCC 描述符创建成功,句柄: %d", voice_ccc_handle);
                        /* 添加语音 RX(write)特征 */
                        GATTS_ADD_CHAR(
                            voice_service_handle,
                            &voice_rx_uuid,
                            ESP_GATT_PERM_WRITE_ENCRYPTED,   /* 下行音频: 仅加密链路可写(防窃听/伪造) */
                            ESP_GATT_CHAR_PROP_BIT_WRITE,
                            &char_val_voice_rx,
                            &control_voice_rx
                        );
                    } else {
                        voice_ai_state_ccc_handle = param->add_char_descr.attr_handle;
                        ESP_LOGI(CONN_TAG, "AI state CCC 描述符创建成功,句柄: %d", voice_ai_state_ccc_handle);
                        esp_ble_gatts_start_service(voice_service_handle);
                        s_voice_svc_ready = true;
                        ESP_LOGI(CONN_TAG, "语音对话服务已启动(含 AI 会话特征), 可双向传输");
                        /* 语音服务就绪后, 创建媒体控制服务 */
                        GATTS_CREATE_SVC(gatts_if, &server_id_media, 6);
                    }
                } else if (param->add_char_descr.service_handle == nfc_edit_service_handle) {
                    /* file_read CCC 与 capture_uid CCC 通过 char_handle 区分,
                     * 但此处没有直接的 char 句柄字段, 所以利用句柄数值:
                     * 由于 file_read 先建, CCC 句柄更小; capture 后建, CCC 句柄更大,
                     * 用 "哪个特征句柄为 0 就代表哪个刚完成" 判定 */
                    if (nfc_edit_file_write_handle == 0) {
                        nfc_edit_ccc_read_handle = param->add_char_descr.attr_handle;
                        ESP_LOGI(CONN_TAG, "NFC file_read CCC 创建成功,句柄: %d", nfc_edit_ccc_read_handle);
                        /* file_read + CCC 就绪 → 加 file_write (仅 WRITE, 结果 notify 走 file_read) */
                        GATTS_ADD_CHAR(
                            nfc_edit_service_handle,
                            &nfc_edit_file_write_uuid,
                            ESP_GATT_PERM_WRITE_ENCRYPTED,
                            ESP_GATT_CHAR_PROP_BIT_WRITE,
                            &char_val_nfc_edit_file_write,
                            &control_nfc_edit_file_write
                        );
                    } else {
                        nfc_edit_ccc_capture_handle = param->add_char_descr.attr_handle;
                        ESP_LOGI(CONN_TAG, "NFC capture_uid CCC 创建成功,句柄: %d", nfc_edit_ccc_capture_handle);
                        /* CCC 必须紧跟所属特征, 所以 exec_uid 只能加在 capture CCC 之后 */
                        GATTS_ADD_CHAR(
                            nfc_edit_service_handle,
                            &nfc_edit_exec_uuid,
                            ESP_GATT_PERM_WRITE_ENCRYPTED,
                            ESP_GATT_CHAR_PROP_BIT_WRITE,
                            &char_val_nfc_edit_exec,
                            &control_nfc_edit_exec
                        );
                    }
                } else if (param->add_char_descr.service_handle == notify_service_handle) {
                    notify_ack_ccc_handle = param->add_char_descr.attr_handle;
                    ESP_LOGI(CONN_TAG, "通知 ack CCC 创建成功,句柄: %d → 启动通知推送服务",
                             notify_ack_ccc_handle);
                    esp_ble_gatts_start_service(notify_service_handle);
                    ESP_LOGI(CONN_TAG, "通知推送服务已启动");
                    /* 通知推送服务是建库链最后一环(OTA 0x1300 已下线), 到此全部服务就绪 */
                    s_gatt_db_ready = true;
                }
            } else {
                ESP_LOGE(CONN_TAG, "描述符创建失败，状态: %d", param->add_char_descr.status);
            }
            break;
        case ESP_GATTS_READ_EVT:
            /* 设备信息读取: 动态生成 JSON 返回 */
            if (param->read.handle == dev_info_read_handle) {
                extern esp_err_t fatfs_get_space(uint64_t *total, uint64_t *free);
                char *p = (char *)dev_info_read_buf;
                char *end = p + sizeof(dev_info_read_buf);
                const esp_app_desc_t *app = esp_app_get_description();
                esp_chip_info_t chip;
                esp_chip_info(&chip);
                uint8_t wmac[6] = {0};
                esp_read_mac(wmac, ESP_MAC_WIFI_STA);
                esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
                esp_netif_ip_info_t ip = {0};
                if (sta) esp_netif_get_ip_info(sta, &ip);
                uint64_t sd_total = 0, sd_free = 0;
                fatfs_get_space(&sd_total, &sd_free);
                uint64_t up_s = (uint64_t)(esp_timer_get_time() / 1000000);
                p += snprintf(p, end - p,
                    "{\"fw\":\"%s\",\"idf\":\"%s\",\"chip\":\"ESP32-S3 rev%d\",\"cores\":%d,"
                    "\"mac\":\"%02X:%02X:%02X:%02X:%02X:%02X\","
                    "\"ip\":\"" IPSTR "\",\"sd_total\":%llu,\"sd_free\":%llu,"
                    "\"heap\":%lu,\"uptime\":%llu,\"ble_caps\":%u}",
                    app->version, esp_get_idf_version(), chip.revision, chip.cores,
                    wmac[0],wmac[1],wmac[2],wmac[3],wmac[4],wmac[5],
                    IP2STR(&ip.ip), sd_total, sd_free,
                    (unsigned long)esp_get_free_heap_size(), up_s,
                    (unsigned)BLE_CAP_NFC_CHUNK);
                /* RSP_BY_APP: 手动回当前 JSON(长度按实际内容, 不带尾部空缓冲) */
                uint16_t len = (uint16_t)(p - (char *)dev_info_read_buf);
                if (len > sizeof(((esp_gatt_rsp_t *)0)->attr_value.value)) {
                    len = sizeof(((esp_gatt_rsp_t *)0)->attr_value.value);
                }
                esp_gatt_rsp_t rsp;
                memset(&rsp, 0, sizeof(rsp));
                rsp.attr_value.handle = param->read.handle;
                rsp.attr_value.len = len;
                memcpy(rsp.attr_value.value, dev_info_read_buf, len);
                esp_err_t rr = esp_ble_gatts_send_response(gatts_if, param->read.conn_id,
                                                           param->read.trans_id,
                                                           ESP_GATT_OK, &rsp);
                if (rr != ESP_OK) {
                    ESP_LOGE(CONN_TAG, "设备信息响应发送失败: %s", esp_err_to_name(rr));
                }
                ESP_LOGI(CONN_TAG, "设备信息读取: 返回 %u 字节 (ble_caps=%u)",
                         (unsigned)len, (unsigned)BLE_CAP_NFC_CHUNK);
                break;
            }
            break;
        case ESP_GATTS_WRITE_EVT:
            if(param->write.handle == image_write_handle){
                uint8_t *value = param->write.value;
                /* 上一轮数据已收完但迟迟未等到 CRC 尾包(旧版 APP 不发):
                 * 在本次写入前先按无校验模式收尾, 避免缓冲与忙碌锁长期滞留。
                 * P1-05: 不再直接调 img_finish_no_crc()(绕过防重入), 统一走 submit;
                 * 若已有收尾作业在跑则让路, 第二次调用不会再 notify。 */
                if (SendStatus.isSend && SendStatus.waitCrc &&
                    (esp_timer_get_time() - SendStatus.endUs) > IMG_CRC_TIMEOUT_US) {
                    if (!img_is_finishing()) {
                        img_finish_submit(false, NULL);
                    }
                }
                /* 等待 CRC 尾包期间收到数据包: 校验通过后才落盘 */
                if (SendStatus.isSend && SendStatus.waitCrc) {
                    /* P1-05: 收尾作业正在回读 5MB/落盘时, APP 的重发包一律忽略。
                     * 此时若继续走下面的 INCOMPLETE suspend/abort, 会与作业并发操作
                     * 同一临时文件, 并产生第二次 notify(作业已会给出最终结果)。 */
                    if (img_is_finishing()) {
                        ESP_LOGW(CONN_TAG, "图传收尾进行中, 忽略写入(%u 字节)",
                                 (unsigned)param->write.len);
                        break;
                    }
                    if (param->write.len == 6 && value[0] == IMG_TYPE_CRC && value[1] == IMG_TYPE_CRC) {
                        img_finish_submit(true, value + 2);
                    } else {
                        ESP_LOGE(CONN_TAG, "等待 CRC 尾包期间收到异常包(%u 字节)",
                                 (unsigned)param->write.len);
                        /* P1-05: 先原子抢占收尾权, 抢占成功才发 INCOMPLETE;
                         * 抢不到说明收尾作业已经在跑, 通知由它统一发出。 */
                        bool handled = SendStatus.resumable ? img_tx_suspend() : img_tx_abort();
                        if (handled) {
                            img_notify_result(IMG_RES_INCOMPLETE);
                        }
                    }
                    break;
                }
                if(!SendStatus.isSend){
                    /* 头包两种格式:
                     *   legacy 26B: [type 1B][filename 22B][len 3B BE]
                     *   v1.3   27B: [type 1B][flags 1B][filename 22B][len 3B BE] */
                    if (param->write.len < IMG_HDR_LEGACY_SIZE) {
                        ESP_LOGE(CONN_TAG, "图传头包过短 %u", (unsigned)param->write.len);
                        break;
                    }
                    bool is_v13 = (param->write.len >= IMG_HDR_LEGACY_SIZE + 1);
                    size_t name_off = is_v13 ? 2 : 1;
                    /* v1.3: [type 1B][flags 1B][name 22B][len 3B] -> len 起始于 24
                     * legacy: [type 1B][name 22B][len 3B]            -> len 起始于 23 */
                    size_t len_off  = is_v13 ? (IMG_HDR_LEGACY_SIZE - 2) : (IMG_HDR_LEGACY_SIZE - 3);
                    ESP_LOGI(CONN_TAG, "处理前序数据");
                    firstMeg.type = value[0];
                    SendStatus.resumable = false;   /* 每个头包都重新判定会话模式 */
                    if (is_v13) {
                        SendStatus.resumable = (value[1] & IMG_HDR_FLAGS_RESUME) != 0;
                    }
                    memcpy(firstMeg.filename, value + name_off, 22);
                    firstMeg.filename[22] = '\0';
                    firstMeg.len = ((uint32_t)value[len_off] << 16) |
                                   ((uint32_t)value[len_off + 1] << 8) | value[len_off + 2];
                    ESP_LOGI(CONN_TAG, "图片数据长度：%d, %s会话", (int)firstMeg.len,
                             SendStatus.resumable ? "断点续传" : "legacy");
                    img_mem_dump("收到头包");
                    if(firstMeg.type == IMG_TYPE_HEADER){
                        if (firstMeg.len == 0 || firstMeg.len > IMG_MAX_SIZE) {
                            ESP_LOGE(CONN_TAG, "图传长度非法 %lu", (unsigned long)firstMeg.len);
                            break;
                        }
                        if (!img_flush_buf_ensure()) {
                            /* 落盘缓冲都分不出来, 继续收数据只会写坏临时文件 */
                            img_notify_result(IMG_RES_WRITE_FAILED);
                            break;
                        }
                        if (!img_filename_valid(firstMeg.filename)) {
                            ESP_LOGE(CONN_TAG, "图传文件名非法: %s", firstMeg.filename);
                            break;
                        }
                        if (!img_ext_allowed(firstMeg.filename)) {
                            ESP_LOGE(CONN_TAG, "图传扩展名不支持: %s", firstMeg.filename);
                            img_notify_result(IMG_RES_EXT_UNSUPPORTED);
                            break;
                        }
                        SendStatus.isSend = true;
                        SendStatus.waitCrc = false;
                        SendStatus.lastSeq = 0xFF;   /* 期望首个数据包 seq = 0 */
                        power_busy_lock();   /* 传输期间禁止自动深度睡眠 */
                        snprintf(ble_img_path, sizeof(ble_img_path), IMG_BASE_PATH "/%s", firstMeg.filename);
                        if (SendStatus.resumable) {
                            /* 断点续传会话: 打开(或创建)临时文件, 按已有大小回 RESUME */
                            SendStatus.tmpFile = NULL;
                            SendStatus.port = 0;
                            img_flush_len = 0;
                            img_tmp_path_of(firstMeg.filename);
                            bool exists = false;
                            size_t tsz = img_file_size(ble_img_tmp_path, &exists);
                            if (tsz > firstMeg.len) {
                                ESP_LOGW(CONN_TAG, "临时文件(%lu)超过声明长度(%lu), 丢弃重来",
                                         (unsigned long)tsz, (unsigned long)firstMeg.len);
                                img_tmp_remove();   /* 保留路径缓冲, 下面原地重开 */
                                tsz = 0;
                            }
                            SendStatus.tmpFile = img_fopen_retry(ble_img_tmp_path, "ab");
                            if (SendStatus.tmpFile == NULL) {
                                ESP_LOGE(CONN_TAG, "临时文件打开失败: %s (errno=%d)",
                                         ble_img_tmp_path, errno);
                                /* 必须回报失败: 否则 APP 收不到任何结果码, 只能靠超时
                                 * 判定, 于是反复重发头包 → 固件侧每次都走这条失败分支,
                                 * 表现为日志里刷屏的 "处理前序数据/头包过短"。 */
                                img_notify_result(IMG_RES_WRITE_FAILED);
                                img_tx_abort();   /* 释放忙碌锁 */
                                break;
                            }
                            SendStatus.port = (uint32_t)tsz;
                            ESP_LOGI(CONN_TAG, "传输通道建立(续传),文件名称:%s,文件大小:%d,已有:%u",
                                     firstMeg.filename, (int)firstMeg.len, (unsigned)tsz);
                            if (tsz == firstMeg.len) {
                                /* 数据已完整(上次断在 CRC 校验阶段): 直接进入等 CRC 状态,
                                 * 否则紧随其后的 CRC 尾包会被当成数据包拒收, 造成续传死循环 */
                                SendStatus.waitCrc = true;
                                SendStatus.endUs = esp_timer_get_time();
                                img_crc_timer_start();   /* P3.2: 主动超时避免永久等待 */
                            }
                            img_notify_result_off(IMG_RES_RESUME, (uint32_t)tsz);
                        } else {
                            SendStatus.port = 0;
                            /* P4.2: 图传缓冲最大 5MB, 显式走 PSRAM(8MB), 不与 WiFi/BT
                             * 抢内部 RAM; PSRAM 不足时退回 malloc(≥16KB 自动路由 PSRAM) */
                            img_data = heap_caps_malloc((size_t)firstMeg.len, MALLOC_CAP_SPIRAM);
                            if (img_data == NULL) img_data = malloc((size_t)firstMeg.len);
                            if (img_data == NULL) {
                                ESP_LOGE(CONN_TAG, "图片缓冲区分配失败(%luB)", (unsigned long)firstMeg.len);
                                img_notify_result(IMG_RES_WRITE_FAILED);   /* 同 fopen 失败: 必须让 APP 立刻知晓 */
                                img_tx_abort();   /* 释放忙碌锁(此时无 tmpFile/img_data, 副作用安全) */
                                break;
                            }
                            ESP_LOGI(CONN_TAG, "传输通道建立成功,文件名称:%s,文件大小:%d",
                                     firstMeg.filename, (int)firstMeg.len);
                        }
                    }
                }else if(SendStatus.isSend){
                    /* 数据包: [seq 1B][isEnd 1B][payload...] 最小 2 字节 */
                    if (param->write.len < 2) {
                        ESP_LOGE(CONN_TAG, "图传数据包过短 %u", (unsigned)param->write.len);
                        break;
                    }
                    power_busy_touch();   /* 证明传输仍在进行, 防被判为僵死 */
                    uint8_t seq = *value;
                    uint8_t isEnd = *(value + 1);
                    uint8_t *data = value + 2;
                    size_t incoming = (size_t)param->write.len - 2;
                    /* 丢包检测: APP 每包带 mod 256 递增的序号, 不连续说明中途丢包。
                     * 旧实现从未校验, 丢包后仍会凑够长度并把错位的坏图写进 SD 卡。
                     * resumable 会话不再作废整传: 回报 SEQ_ERROR+已收 offset,
                     * APP 重发头包触发 RESUME(offset) 后续传。 */
                    if (seq != (uint8_t)(SendStatus.lastSeq + 1u)) {
                        ESP_LOGE(CONN_TAG, "图传序号不连续: 期望 %u 实收 %u (已收 %lu 字节)",
                                 (unsigned)(uint8_t)(SendStatus.lastSeq + 1u), (unsigned)seq,
                                 (unsigned long)SendStatus.port);
                        if (SendStatus.resumable) {
                            uint32_t good = SendStatus.port;
                            img_notify_result_off(IMG_RES_SEQ_ERROR, good);
                            img_tx_suspend();   /* 保留临时文件, 等 APP 重发头包续传 */
                        } else {
                            img_notify_result(IMG_RES_SEQ_ERROR);
                            img_tx_abort();
                        }
                        break;
                    }
                    SendStatus.lastSeq = seq;
                    /* 溢出校验: port + incoming 不得超过声明长度 */
                    if ((size_t)SendStatus.port + incoming > (size_t)firstMeg.len) {
                        ESP_LOGE(CONN_TAG, "图传溢出: port=%lu + %u > len=%lu",
                                 (unsigned long)SendStatus.port, (unsigned)incoming,
                                 (unsigned long)firstMeg.len);
                        img_notify_result(IMG_RES_OVERFLOW);
                        img_tx_abort();   /* 溢出属协议级错误, 连续传也没有意义 */
                        break;
                    }
                    if (SendStatus.resumable) {
                        /* v1.7 修复: APP 每次会话的 seq 都从 0 开始(与是否续传无关),
                         * 因此"seq==0 且 port>0"是**正常续传**的首包, 不能当成从头重传去截断
                         * 临时文件 —— 旧逻辑会清空已收进度(port=0), 后续 isEnd 时必然
                         * 报 INCOMPLETE, 导致任何中断过的传输永远无法续传成功。
                         * 真正的"从头重传"若发生, 长度会超过声明值并由下方溢出校验中止。 */
                        if (!img_tmp_append(data, incoming)) {
                            img_notify_result(IMG_RES_WRITE_FAILED);
                            img_tx_abort();
                            break;
                        }
                    } else {
                        memcpy(img_data + SendStatus.port, data, incoming);
                    }
                    SendStatus.port += (uint32_t)incoming;
                    if(isEnd){
                        if (SendStatus.port != firstMeg.len) {
                            ESP_LOGE(CONN_TAG, "图片不完整 %lu/%lu",
                                     (unsigned long)SendStatus.port, (unsigned long)firstMeg.len);
                            img_notify_result(IMG_RES_INCOMPLETE);
                            if (SendStatus.resumable) {
                                img_tx_suspend();   /* 保进度, APP 可从头包重试续传 */
                            } else {
                                img_tx_abort();
                            }
                            break;
                        }
                        if (SendStatus.resumable) {
                            img_flush_to_tmp();   /* 把缓冲剩余数据全部落盘 */
                        }
                        /* 数据收齐, 但不立即落盘: 等 APP 的 CRC 尾包校验通过再写,
                         * 避免把丢包产生的坏图写进 SD 卡并切换显示。
                         * 旧版 APP 不发 CRC 时由 esp_timer 超时降级收尾。 */
                        SendStatus.waitCrc = true;
                        SendStatus.endUs = esp_timer_get_time();
                        img_crc_timer_start();   /* P3.2: 主动超时避免永久等待 */
                    }
                }
            }else if(param->write.handle == image_edit_handle){
                uint8_t *value = param->write.value;
                /* v1.7: 4B 读帧 ACK [0xF4][seq][status][0] 共用本特征,
                 * 必须在下面 24B 编辑包长度检查之前分流, 否则会被当成过短包丢弃 */
                if (param->write.len == 4 && value[0] == IMG_TYPE_READ_ACK) {
                    img_read_on_ack(value, param->write.len);
                    break;
                }
                /* 编辑包: [filename 23B][type 1B] = 24 字节 */
                if (param->write.len < 24) {
                    ESP_LOGE(CONN_TAG, "图传编辑包过短 %u", (unsigned)param->write.len);
                    break;
                }
                char imgName[24];
                uint8_t type = *(value + param->write.len - 1);
                memcpy(imgName, value, 23);
                imgName[23] = '\0';
                if (type == IMG_TYPE_LIST) {
                    /* P1-16: 文件列表请求. 编辑包里的 23B 文件名只是占位,
                     * 不参与校验; 真正的目录遍历放到独立任务, 不阻塞 GATTS 回调. */
                    img_list_request();
                } else if (!img_filename_valid(imgName)) {
                    ESP_LOGE(CONN_TAG, "编辑包文件名非法: %s", imgName);
                    break;
                } else if(type == IMG_TYPE_SWITCH){
                    if (gif_wallpaper_is_gif_name(imgName)) {
                        /* v1.7 修复: .gif 必须走动态壁纸层。旧实现无条件进 JPEG 壁纸链路,
                         * nvs_change_img() 会以"拒绝非 JPEG 壁纸名"直接丢掉, 表现为点了没反应。
                         * gif_wallpaper_show() 要整文件读入 PSRAM 并等 LVGL 锁, 不能跑在 BTC 回调,
                         * 统一投递给后台 worker。
                         * 切到另一张 GIF 时不拆展示层(show 会复用): 拆层会触发 LVGL 整屏重绘,
                         * 期间后台 worker 的 show 拿不到锁 -> 黑屏。 */
                        nfc_action_cancel_for_next_rule();
                        ble_bg_job_t gif_job = { .kind = BLE_BG_GIF_SHOW };
                        snprintf(gif_job.path, sizeof(gif_job.path), IMG_BASE_PATH "/%s", imgName);
                        if (!ble_bg_submit(&gif_job)) {
                            ESP_LOGW(CONN_TAG, "GIF 显示请求投递失败: %s", imgName);
                        }
                    } else {
                        /* APP 手动切回 JPEG 壁纸 = 显式取消点(必须拆掉 GIF 层) */
                        nfc_action_cancel_current();
                        nvs_change_img(imgName);
                        app_img_change();
                    }
                } else if(type == IMG_TYPE_READ) {
                    /* v1.7: 打开读会话, 分片发送与逐帧停等在独立任务里执行 */
                    img_read_request(imgName);
                }else if(type == IMG_TYPE_DELETE){
                    /* v1.7: 删除统一走 img_delete_request, 回 [0xF1][status][name],
                     * 并区分不存在/目录/占用(正在播放或正在读) */
                    img_delete_request(imgName);
                }

            } else if (param->write.handle == voice_rx_handle) {
                /* 手机->设备: 下行音频(TTS, 44.1k 立体声 PCM / P1-B 16k VS 帧)或控制帧。
                 * P1-B 的 VS 帧每 15ms 一包, 逐包 INFO 会刷屏拖慢串口, 故降为 DEBUG。 */
                ESP_LOGD(CONN_TAG, "语音 RX 收到 %d 字节", param->write.len);
                /* 快照回调指针避免与 voice_set_rx_callback 竞争(注册期一般在初始化阶段,
                 * 但 voice_capture_set_state_cb 等可能在运行期被调用) */
                void (*rx_cb)(const uint8_t *, size_t) = s_voice_rx_cb;
                if (rx_cb) {
                    rx_cb(param->write.value, param->write.len);
                }
            } else if (param->write.handle == voice_ai_ctrl_handle) {
                /* P1-B: 0x0C03 AI 控制包. GATTS 回调运行在 BTC_TASK(~4KB 栈),
                 * 这里只做回调投递(ai_session 内部只做结构校验+入队), 不解析重活。 */
                void (*ai_cb)(const uint8_t *, size_t) = s_ai_ctrl_cb;
                if (ai_cb) {
                    ai_cb(param->write.value, param->write.len);
                }
            } else if (param->write.handle == media_ctrl_handle) {
                /* 手机->设备: 媒体控制 [cmd 1B][name 22B] = 23 字节 */
                if (param->write.len < 23) {
                    ESP_LOGE(CONN_TAG, "媒体控制包过短 %u", (unsigned)param->write.len);
                    break;
                }
                uint8_t cmd = param->write.value[0];
                char mname[23];
                memcpy(mname, param->write.value + 1, 22);
                mname[22] = '\0';
                if (cmd == MEDIA_CMD_PLAY) {      /* 播放视频 */
                    if (!img_filename_valid(mname)) {
                        ESP_LOGE(CONN_TAG, "媒体播放文件名非法: %s", mname);
                        break;
                    }
                    char mpath[96];
                    snprintf(mpath, sizeof(mpath), IMG_BASE_PATH "/%s", mname);
                    ESP_LOGI(CONN_TAG, "媒体控制: 播放视频 %s", mpath);
                    strlcpy(s_media_cur_path, mpath, sizeof(s_media_cur_path));  /* v1.7 占用标记 */
                    if (!s_media_playing) {
                        power_busy_lock();   /* 播放期间禁止自动深度睡眠 */
                        s_media_playing = true;
                    }
                    if (video_play_file(mpath) != ESP_OK) {
                        ESP_LOGW(CONN_TAG, "视频启动失败(上一段可能未及时退出): %s", mpath);
                        s_media_cur_path[0] = '\0';
                        if (s_media_playing) {
                            /* 启动失败不会有播放结束回调, 自己释放忙碌锁 */
                            power_busy_unlock();
                            s_media_playing = false;
                        }
                    }
                } else if (cmd == MEDIA_CMD_PLAY_AUDIO) { /* 播放音频文件 (WAV, worker 任务异步) */
                    if (!img_filename_valid(mname)) {
                        ESP_LOGE(CONN_TAG, "媒体音频文件名非法: %s", mname);
                        break;
                    }
                    char mpath[96];
                    snprintf(mpath, sizeof(mpath), IMG_BASE_PATH "/%s", mname);
                    ESP_LOGI(CONN_TAG, "媒体控制: 播放音频 %s", mpath);
                    if (media_audio_job_submit(mpath)) {
                        strlcpy(s_media_cur_path, mpath, sizeof(s_media_cur_path));  /* v1.7 占用标记 */
                    }
                } else if (cmd == MEDIA_CMD_STOP) { /* 停止播放 */
                    ESP_LOGI(CONN_TAG, "媒体控制: 停止播放");
                    /* 释放动作与结束回调共用 media_release_busy(), 保证只减一次 */
                    media_release_busy();
                    /* video_play_stop 会忙等播放任务退出(最多 1s), 转后台执行,
                     * 避免 GATTS 回调阻塞导致写响应超时/断链 */
                    ble_bg_job_t stop_job = { .kind = BLE_BG_VIDEO_STOP };
                    ble_bg_submit(&stop_job);
                }
            } else if (param->write.handle == wifi_cfg_write_handle) {
                /* WiFi 配置: [ssid_len:1B][ssid:33B][password:65B] */
                if (param->write.len < 2 || param->write.len > 99) {
                    ESP_LOGE(CONN_TAG, "WiFi 配置包长度异常 %u", (unsigned)param->write.len);
                    break;
                }
                uint8_t ssid_len = param->write.value[0];
                if (ssid_len == 0 || ssid_len > 32 || 1 + ssid_len > param->write.len) {
                    ESP_LOGE(CONN_TAG, "WiFi SSID 长度异常 %u", ssid_len);
                    break;
                }
                char ssid[33] = {0};
                char password[65] = {0};
                memcpy(ssid, param->write.value + 1, ssid_len);
                ssid[ssid_len] = '\0';
                uint8_t pwd_len = param->write.len - 1 - ssid_len;
                if (pwd_len > 64) pwd_len = 64;
                memcpy(password, param->write.value + 1 + ssid_len, pwd_len);
                password[pwd_len] = '\0';
                /* P0 安全: 日志不再输出 SSID 明文, 只输出长度 */
                ESP_LOGI(CONN_TAG, "BLE 下发 WiFi: ssid_len=%u, pwd_len=%u", ssid_len, pwd_len);
                /* 存凭据 + 发起连接都放后台: wifi_connect_ap 内含 50ms vTaskDelay
                 * 且会触发扫描/连接, 在 GATTS 回调里执行会卡住 BT 栈 */
                ble_bg_job_t wifi_job = { .kind = BLE_BG_WIFI_CONNECT };
                strlcpy(wifi_job.ssid, ssid, sizeof(wifi_job.ssid));
                strlcpy(wifi_job.password, password, sizeof(wifi_job.password));
                ble_bg_submit(&wifi_job);
            } else if (param->write.handle == time_sync_write_handle) {
                /* 时间同步: [timestamp:8B LE] (Unix 秒数) */
                if (param->write.len < 8) {
                    ESP_LOGE(CONN_TAG, "时间同步包过短 %u", (unsigned)param->write.len);
                    break;
                }
                uint64_t ts = 0;
                memcpy(&ts, param->write.value, 8);
                /* P0: 时间戳合法性校验(2020-01-01 ~ 2100-01-01), 防越权篡改为离谱值 */
                if (ts < 1577836800ULL || ts > 4102444800ULL) {
                    ESP_LOGE(CONN_TAG, "时间戳非法 %llu, 忽略", (unsigned long long)ts);
                    break;
                }
                struct timeval tv = { .tv_sec = (time_t)ts, .tv_usec = 0 };
                settimeofday(&tv, NULL);
                ESP_LOGI(CONN_TAG, "BLE 时间同步: %llu", (unsigned long long)ts);
            } else if (param->write.handle == voice_ccc_handle) {
                ESP_LOGI(CONN_TAG, "语音 TX CCC 写(启用/禁用通知): %d 字节", param->write.len);
            } else if (param->write.handle == voice_ai_state_ccc_handle) {
                if (param->write.len >= 2) {
                    bool was = s_ai_state_notify_enabled;
                    s_ai_state_notify_enabled = (param->write.value[0] & 0x01) != 0;
                    ESP_LOGI(CONN_TAG, "AI state notify %s",
                             s_ai_state_notify_enabled ? "已启用" : "已关闭");
                    /* 0->1 才视为"新连接就绪": 重连后 APP 会重新订阅, 此刻服务发现/MTU 均已完成 */
                    if (s_ai_state_notify_enabled && !was) {
                        void (*rcb)(void) = s_ai_ready_cb;
                        if (rcb) rcb();
                    }
                }
            } else if (param->write.handle == image_edit_ccc_handle) {
                /* APP 订阅/取消图传结果通知 */
                if (param->write.len >= 2) {
                    s_img_notify_enabled = (param->write.value[0] & 0x01) != 0;
                    ESP_LOGI(CONN_TAG, "图传结果通知 %s",
                             s_img_notify_enabled ? "已启用" : "已关闭");
                }
            } else if (param->write.handle == nfc_edit_ccc_read_handle) {
                if (param->write.len >= 2) {
                    s_nfc_read_notify_enabled = (param->write.value[0] & 0x01) != 0;
                    ESP_LOGI(CONN_TAG, "NFC file_read notify %s", s_nfc_read_notify_enabled ? "已启用" : "已关闭");
                }
            } else if (param->write.handle == nfc_edit_ccc_capture_handle) {
                if (param->write.len >= 2) {
                    s_nfc_capture_notify_enabled = (param->write.value[0] & 0x01) != 0;
                    ESP_LOGI(CONN_TAG, "NFC capture notify %s", s_nfc_capture_notify_enabled ? "已启用" : "已关闭");
                }
            } else if (param->write.handle == notify_ack_ccc_handle) {
                if (param->write.len >= 2) {
                    s_notify_ack_enabled = (param->write.value[0] & 0x01) != 0;
                    ESP_LOGI(CONN_TAG, "通知 ACK notify %s", s_notify_ack_enabled ? "已启用" : "已关闭");
                }
            } else if (param->write.handle == nfc_edit_file_read_handle) {
                /* 0x1201 WRITE: 文件名 ASCII (≤NFC_EDIT_FILE_RD_MAX), 触发分片 NOTIFY */
                if (param->write.len == 0 || param->write.len > NFC_EDIT_FILE_RD_MAX) {
                    ESP_LOGW(CONN_TAG, "NFC file_read 文件名过长 %u", (unsigned)param->write.len);
                    nfc_edit_notify_error(NFCEDIT_ERR_PATH);
                    break;
                }
                char filename[NFC_EDIT_FILE_RD_MAX + 1];
                memcpy(filename, param->write.value, param->write.len);
                filename[param->write.len] = '\0';
                ESP_LOGI(CONN_TAG, "NFC file_read: %s", filename);
                /* 派发到 worker 任务执行 (SD IO + 分片流控 >1s, 不可阻塞 GATTS 回调) */
                if (!nfc_file_job_submit(false, param->write.value, param->write.len)) {
                    nfc_edit_notify_error(NFCEDIT_ERR_BUSY);
                }
            } else if (param->write.handle == nfc_edit_file_write_handle) {
                /* 0x1202 WRITE: [namelen 4B LE][name][contentlen 4B LE][content]
                 * 超过 MTU-3 的写入由客户端拆成 prepare write, 每片都会回调
                 * WRITE_EVT(is_prep=true); 此时缓冲尚未拼完, 绝不能当完整帧解析。
                 * 完整帧在 EXEC_WRITE(commit) 时从属性缓冲取出后提交写入任务。 */
                if (param->write.is_prep) {
                    TickType_t now = xTaskGetTickCount();
                    if (!s_nfc_write_pending) {
                        s_nfc_write_pending = true;
                        s_nfc_write_discard = false;
                        s_nfc_write_start_tick = now;
                        ESP_LOGI(CONN_TAG, "NFC file_write: Long Write 首片 %u 字节, 等待 EXEC 提交",
                                 (unsigned)param->write.len);
                    } else if (!s_nfc_write_discard &&
                               (now - s_nfc_write_start_tick) > pdMS_TO_TICKS(NFC_EDIT_LONGWRITE_TIMEOUT_MS)) {
                        /* 防御: 会话迟迟不 EXEC(客户端异常/半途放弃), 标记为作废;
                         * 后续分片继续忽略, EXEC 到达时也不落盘。正常链路下监督超时
                         * (4s) 会先断连, 这里是兜底。 */
                        s_nfc_write_discard = true;
                        ESP_LOGW(CONN_TAG, "NFC file_write: Long Write 超过 %dms 未提交, 丢弃半成品",
                                 NFC_EDIT_LONGWRITE_TIMEOUT_MS);
                    }
                    break;
                }
                ESP_LOGI(CONN_TAG, "NFC file_write: 收到 %u 字节", (unsigned)param->write.len);
                /* P1-04: 分片帧优先 —— 首两字节 'B''1' 与老整帧的 namelen 低字节
                 * (namelen<=64, 第 2/3 字节为 0) 不可能碰撞; 命中则只入缓冲/判序,
                 * 末片重组完成后在 nfc_chunk_on_write 内派发到原落盘路径。 */
                if (nfc_chunk_is_frame(param->write.value, param->write.len)) {
                    nfc_chunk_on_write(param->write.value, param->write.len);
                    break;
                }
                if (!nfc_file_job_submit(true, param->write.value, param->write.len)) {
                    nfc_edit_notify_write_result(NFCEDIT_ERR_BUSY);
                }
            } else if (param->write.handle == nfc_edit_capture_handle) {
                /* 0x1203 WRITE: 单字节 0x01 → 启用一次 capture 模式;
                 * 若已订阅 capture notify 则回调 nfc_edit_on_captured, 否则仅走 file_read 通道。*/
                if (param->write.len < 1 || param->write.value[0] != 0x01) {
                    ESP_LOGW(CONN_TAG, "NFC capture 命令非法 %uB/%u", (unsigned)param->write.len,
                             param->write.len > 0 ? param->write.value[0] : 0);
                    break;
                }
                ESP_LOGI(CONN_TAG, "NFC capture_uid: 进入一次性捕获模式");
                nfc_action_start_capture_ext(nfc_edit_on_captured);
            } else if (param->write.handle == nfc_edit_exec_handle) {
                /* 0x1204 WRITE: 纯 ASCII UID (8/14/20 hex) 或 UID1+UID2 → 执行规则
                 * 结果经 file_read notify 回 [0xFD][NFCEDIT_ERR_*]。
                 * 重要: 本回调运行在 BTC_TASK(栈约 4KB), 绝不能在这里直接调
                 * nfc_action_execute_uid() —— 动作链会碰 audio/video/LVGL/fatfs,
                 * 曾实测 BTC_TASK 栈溢出 PANIC 重启。
                 * 这里只做"校验 + 投递": 同步校验 UID 格式与规则存在性(轻量),
                 * 命中则投递给 nfc_card 工作任务(32KB 栈), 与真实刷卡同一条执行路径。 */
                if (param->write.len == 0 || param->write.len > NFC_EXEC_PAYLOAD_MAX) {
                    ESP_LOGW(CONN_TAG, "NFC exec_uid: 长度非法 %u (上限 %d)",
                             (unsigned)param->write.len, NFC_EXEC_PAYLOAD_MAX);
                    nfc_edit_notify_write_result(NFCEDIT_ERR_BAD_UID);
                    break;
                }
                char uidbuf[NFC_EXEC_PAYLOAD_MAX + 1];
                memcpy(uidbuf, param->write.value, param->write.len);
                uidbuf[param->write.len] = '\0';
                ESP_LOGI(CONN_TAG, "NFC exec_uid(来源=APP 手动触发): '%s' (%uB)",
                         uidbuf, (unsigned)param->write.len);

                esp_err_t chk = nfc_action_check_uid(uidbuf);
                if (chk == ESP_ERR_INVALID_ARG) {
                    nfc_edit_notify_write_result(NFCEDIT_ERR_BAD_UID);
                    ESP_LOGW(CONN_TAG, "NFC exec_uid 拒绝: UID 格式非法");
                    break;
                }
                if (chk == ESP_ERR_NOT_FOUND) {
                    nfc_edit_notify_write_result(NFCEDIT_ERR_NO_RULE);
                    ESP_LOGW(CONN_TAG, "NFC exec_uid 拒绝: 未命中规则");
                    break;
                }
                if (chk != ESP_OK) {
                    nfc_edit_notify_write_result(NFCEDIT_ERR_FRAME);
                    ESP_LOGW(CONN_TAG, "NFC exec_uid 校验失败: %s", esp_err_to_name(chk));
                    break;
                }

                esp_err_t q = nfc_post_manual_uid(uidbuf);
                if (q == ESP_OK) {
                    nfc_edit_notify_write_result(NFCEDIT_ERR_OK);
                    ESP_LOGI(CONN_TAG, "NFC exec_uid 已投递到 nfc_card 任务执行");
                } else {
                    nfc_edit_notify_write_result(NFCEDIT_ERR_BUSY);
                    ESP_LOGW(CONN_TAG, "NFC exec_uid 投递失败: %s", esp_err_to_name(q));
                }
            } else if (param->write.handle == notify_text_handle) {
                /* 0x1101 WRITE: [cat 1B][text ≤199B UTF-8] → 上屏 + ACK */
                notify_handle_text(param->write.value, param->write.len);
            } else if (param->write.handle == notify_cat_handle) {
                /* 0x1102 WRITE: 预留独立分类帧, APP 当前未用 */
                ESP_LOGI(CONN_TAG, "notify cat(预留): %u", param->write.len ? param->write.value[0] : 0);
            } else if (param->write.handle == config_write_handle) {
                /* 0x1401 WRITE: [cmd 1B][len 1B][payload][crc32 4B LE] */
                config_handle_write(param->write.value, param->write.len);
            }
            break;
        case ESP_GATTS_EXEC_WRITE_EVT: {
            /* Long Write 收尾: 协议栈在这里把 prepare write 的逐片数据拼成完整值。
             * 只有 commit 才提交落盘; cancel 或超时作废则直接丢弃, 不产生半截文件。 */
            bool commit = (param->exec_write.exec_write_flag == ESP_GATT_PREP_WRITE_EXEC);
            if (!s_nfc_write_pending) {
                ESP_LOGD(CONN_TAG, "EXEC_WRITE: 无 0x1202 待提交会话 (flag=%u)",
                         (unsigned)param->exec_write.exec_write_flag);
                break;
            }
            bool discard = s_nfc_write_discard;
            s_nfc_write_pending = false;
            s_nfc_write_discard = false;
            if (!commit || discard) {
                ESP_LOGW(CONN_TAG, "NFC file_write: Long Write %s, 丢弃缓冲",
                         discard ? "超时作废" : "被客户端取消");
                nfc_edit_notify_write_result(NFCEDIT_ERR_FRAME);
                break;
            }
            uint16_t flen = 0;
            const uint8_t *fval = NULL;
            esp_gatt_status_t gst = esp_ble_gatts_get_attr_value(nfc_edit_file_write_handle, &flen, &fval);
            if (gst != ESP_GATT_OK || fval == NULL || flen == 0) {
                ESP_LOGW(CONN_TAG, "NFC file_write: EXEC 取完整帧失败 status=%d len=%u",
                         (int)gst, (unsigned)flen);
                nfc_edit_notify_write_result(NFCEDIT_ERR_FRAME);
                break;
            }
            ESP_LOGI(CONN_TAG, "NFC file_write: Long Write 完成, 完整帧 %u 字节", (unsigned)flen);
            /* nfc_file_job_submit 会深拷贝帧数据, 之后协议栈复用属性缓冲不影响落盘;
             * 忙标志保证同一时刻只有一路写入作业在跑。 */
            if (!nfc_file_job_submit(true, fval, flen)) {
                nfc_edit_notify_write_result(NFCEDIT_ERR_BUSY);
            }
            break;
        }
        case ESP_GATTS_CONNECT_EVT:
            esp_ble_conn_update_params_t conn_params = {0};
            memcpy(conn_params.bda, param->connect.remote_bda, sizeof(esp_bd_addr_t));
            conn_params.latency = 0;
            /* P2: 15ms~30ms 连接间隔 —— 相比旧值(20ms~40ms)提升图传/语音吞吐,
             * 15ms 仍在 Android 允许的常见区间内; 语音与媒体播放同样受益 */
            conn_params.max_int = 24;
            conn_params.min_int = 12;
            conn_params.timeout = 400;
            conn_id =  param->connect.conn_id;
            memcpy(s_peer_addr, param->connect.remote_bda, sizeof(esp_bd_addr_t));
            s_voice_connected = true;
            s_ai_fast_link = false;     /* 新连接先按 15~30ms, 会话开始后再请求加速 */
            ESP_LOGI(CONN_TAG, "Connected, conn_id %u, remote "ESP_BD_ADDR_STR"",
                    param->connect.conn_id, ESP_BD_ADDR_HEX(param->connect.remote_bda));
            esp_ble_gap_update_conn_params(&conn_params);
            /* P0: 链路加密(Just Works, 绑定后自动完成), 未加密链路上 WiFi 凭证/
             * 时间同步等 WRITE_ENCRYPTED 特征写入会被 GATT 权限拒绝。
             * 这里**不再立即发起**: 手机侧 APP 会同时 createBond(), 双端同时发
             * SMP 必碰撞。改为延迟 1.2s 且对端先行配对时自动跳过。 */
            ble_encryption_schedule();
            break;
        case ESP_GATTS_DISCONNECT_EVT:
            ESP_LOGI(CONN_TAG, "Disconnected, remote "ESP_BD_ADDR_STR", reason 0x%02x",
            ESP_BD_ADDR_HEX(param->disconnect.remote_bda), param->disconnect.reason);
            /* 断前快照: 连接态/AI notify 是否已订阅, 用于区分"对端掉线"与"设备主动清链" */
            bool had_conn = s_voice_connected;
            bool had_ai_notify = s_ai_state_notify_enabled;
            s_voice_connected = false;
            s_bond_done = false;
            s_ai_fast_link = false;
            s_ai_state_notify_enabled = false;   /* 重连后需 APP 重新订阅 0x0C04 CCC */
            /* P1-B: 通知 ai_session 丢弃组句缓冲/结束会话(不回包, 链路已断) */
            void (*dcb)(void) = s_ble_disconnect_cb;
            if (dcb) {
                dcb();
            }
            if (s_enc_timer) {
                esp_timer_stop(s_enc_timer);   /* 断连后不再对旧地址发起加密 */
            }
            s_img_notify_enabled = false;   /* 重连后需 APP 重新订阅 */
            img_read_cancel();              /* v1.7: 唤醒阻塞在等 ACK 的读会话任务 */
            s_nfc_read_notify_enabled = false;
            s_nfc_capture_notify_enabled = false;
            s_nfc_write_pending = false;
            s_nfc_write_discard = false;
            /* P1-04: 断连即释放分片重组缓冲并停超时定时器(不回包, 链路已断) */
            nfc_chunk_abort("断开连接", 0xFF);
            /* 断连即放弃未提交的 Long Write: 半成品只存在于协议栈属性缓冲,
             * 不会落盘; 重连后第一片 prepare write 会把 attr_len 归零重新累积。 */
            s_nfc_write_start_tick = 0;
            s_notify_ack_enabled = false;
            memset(s_peer_addr, 0, sizeof(s_peer_addr));
            /* 断连时若用户未刷到卡, 退出 capture 模式, 避免下一次连接仍处于 capture 态 */
            nfc_action_stop_capture();
            /* P3-39: MTU 缓存按连接复位, 防止重连后、新 MTU 协商前仍按上一连接的
             * 大 MTU 分包(会超出对端实际 ATT 上限)。 */
            s_biggest_ble_mtu = 20;
            s_img_list_mtu = 23;
            /* 释放图传中途断连遗留的缓冲与忙碌锁, 避免堆泄漏与无法休眠。
             * resumable 会话保留临时文件进度, 重连后发头包即可 RESUME 续传 */
            img_tx_on_disconnect();
            media_release_busy();
            /* 清连接句柄(0xFFFF = 无效), 防止断连后残留的 notify 仍按旧 conn_id 发送 */
            conn_id = 0xFFFF;
            /* 断连现场快照: 断前连接态/ai_notify/内部堆(定位 status=8 与后续 147 的现场) */
            adv_diag_dump("断连(断前快照)", (int)had_conn, (int)had_ai_notify);
            adv_start_now("断连后恢复");
            break;
        case ESP_GATTS_MTU_EVT:
            /* MTU 协商结果: 用于 NFC file_read 分片尺寸调优 / 0xF2 列表分包 */
            ESP_LOGI(CONN_TAG, "GATT MTU 协商更新 mtu=%u", (unsigned)param->mtu.mtu);
            nfc_edit_update_mtu((uint16_t)param->mtu.mtu);
            s_img_list_mtu = (uint16_t)param->mtu.mtu;
            break;
        default:
            break;
    }
}

/* ---------------- 图传结果回传实现 ---------------- */

/* 回传图传结果 [0xFC][status 1B]; APP 未订阅 notify 或未连接时静默跳过。
 * 放在此处是因为函数体依赖语音服务的 gatts_if 与连接状态变量。 */
static void img_notify_result(uint8_t status)
{
    img_notify_result_off(status, 0);
}

/* 带偏移量的结果回传: [0xFC][status 1B][offset 4B LE]
 *   IMG_RES_RESUME    -- offset = 临时文件已有大小, APP 从该处续发
 *   IMG_RES_SEQ_ERROR -- offset = 最后一个正确包的末尾, APP 重发头包触发续传
 * 仅 2 字节兼容旧版 APP 解析: 旧 APP 只读前 2 字节, 多余字节被忽略 */
static void img_notify_result_off(uint8_t status, uint32_t offset)
{
    if (!s_img_notify_enabled || image_edit_handle == 0 || !s_voice_connected) {
        ESP_LOGD(CONN_TAG, "图传结果未回传(未订阅/未连接): status=%u", (unsigned)status);
        return;
    }
    uint8_t pkt[6] = { IMG_TYPE_CRC, status,
                       (uint8_t)(offset), (uint8_t)(offset >> 8),
                       (uint8_t)(offset >> 16), (uint8_t)(offset >> 24) };
    esp_err_t r = esp_ble_gatts_send_indicate(s_voice_gatts_if, conn_id,
                                              image_edit_handle, sizeof(pkt), pkt, false);
    if (r != ESP_OK) {
        ESP_LOGW(CONN_TAG, "图传结果回传失败: %s", esp_err_to_name(r));
    }
}

/* ---------------- P1-16: 0xF2 文件列表 ----------------
 * 请求: 编辑包 [filename 23B][type=0xF2] (filename 为占位, 不校验)
 * 响应 notify: [0xF2][seq 1B][isLast 1B][count 1B][entry...]
 *   entry = [filename 23B][size 4B LE]
 * 字段与 ble_protocol.json 的 IMG_TYPE_LIST / IMG_EDIT_NAME_MAX 对齐.
 *
 * 纪律:
 *  - FAT 遍历 + stat 全部在 fatfs_lock 内完成快照, 放锁后再发 BLE,
 *    避免持锁做 20ms 级流控;
 *  - 每包最多 8 条(4 + 8*27 = 220B, 适配 MTU>=247 时的 242B payload),
 *    包间 20ms 流控; 最多 200 条, 超出截断并日志;
 *  - 目录遍历放在独立任务, GATTS 回调只做状态检查/建任务, 不阻塞协议栈. */
#define IMG_LIST_MAX_ENTRIES   200
#define IMG_LIST_PER_PKT       8
#define IMG_LIST_ENTRY_BYTES   (IMG_EDIT_NAME_MAX + 4)
#define IMG_LIST_PKT_HEAD      4
#define IMG_LIST_FLOW_DELAY_MS 20
#define IMG_LIST_FAT_LOCK_MS   3000
#define IMG_LIST_TASK_STACK    6144

typedef struct {
    char     name[IMG_EDIT_NAME_MAX + 1];
    uint32_t size;
} img_list_entry_t;

static portMUX_TYPE s_img_list_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool s_img_list_running = false;

/* 发送一个空列表(isLast=1), 用于 SD 不可用等降级, 避免 APP 干等 5s */
static void img_list_send_empty(const char *why)
{
    if (!s_voice_connected || image_edit_handle == 0 || !s_img_notify_enabled) {
        ESP_LOGW(CONN_TAG, "0xF2 空列表无法回传(%s): 未连接/未订阅", why);
        return;
    }
    uint8_t pkt[IMG_LIST_PKT_HEAD] = { IMG_TYPE_LIST, 0, 1, 0 };
    esp_err_t r = esp_ble_gatts_send_indicate(s_voice_gatts_if, conn_id,
                                              image_edit_handle, sizeof(pkt), pkt, false);
    if (r != ESP_OK) {
        ESP_LOGW(CONN_TAG, "0xF2 空列表回传失败: %s", esp_err_to_name(r));
    }
}

static void img_list_task(void *arg)
{
    (void)arg;
    img_list_entry_t *entries = malloc(IMG_LIST_MAX_ENTRIES * sizeof(img_list_entry_t));
    int count = 0;
    bool truncated = false;
    bool fat_ok = false;

    if (entries == NULL) {
        ESP_LOGE(CONN_TAG, "0xF2 列表缓冲分配失败(%u 条)",
                 (unsigned)IMG_LIST_MAX_ENTRIES);
        img_list_send_empty("OOM");
        goto done;
    }

    if (!fatfs_lock_timeout(IMG_LIST_FAT_LOCK_MS)) {
        ESP_LOGW(CONN_TAG, "0xF2 文件列表获取 fatfs 锁超时(%dms), 返回空列表",
                 IMG_LIST_FAT_LOCK_MS);
        img_list_send_empty("FAT lock timeout");
        goto done;
    }

    DIR *dir = opendir(IMG_BASE_PATH);
    if (dir == NULL) {
        fatfs_unlock();
        ESP_LOGW(CONN_TAG, "0xF2 无法打开目录 %s, 返回空列表", IMG_BASE_PATH);
        img_list_send_empty("opendir failed");
        goto done;
    }

    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        const char *n = de->d_name;
        /* 跳过 "."、".."、隐藏文件与 .tmp_ 临时文件 */
        if (n[0] == '.' || !img_filename_valid(n)) {
            continue;
        }
        if (strlen(n) > IMG_EDIT_NAME_MAX) {
            ESP_LOGD(CONN_TAG, "0xF2 跳过超长文件名: %s", n);
            continue;
        }
        if (count >= IMG_LIST_MAX_ENTRIES) {
            truncated = true;
            break;
        }
        char path[128];
        snprintf(path, sizeof(path), IMG_BASE_PATH "/%s", n);
        struct stat st;
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
            continue;
        }
        memset(&entries[count], 0, sizeof(entries[count]));
        strncpy(entries[count].name, n, IMG_EDIT_NAME_MAX);
        entries[count].name[IMG_EDIT_NAME_MAX] = '\0';
        /* off_t 在 ESP-IDF 下是 32 位有符号, 不能把它和 (off_t)UINT32_MAX 比较
         * (转换后是 -1, 任何正常文件都会命中 "超限" 而被写成 0xFFFFFFFF)。
         * 用无符号 64 位宽度比较, 兼容将来 off_t 变 64 位的情况。 */
        entries[count].size = (st.st_size < 0) ? 0u
                            : ((uint64_t)st.st_size > (uint64_t)UINT32_MAX) ? UINT32_MAX
                            : (uint32_t)st.st_size;
        count++;
    }
    closedir(dir);
    fatfs_unlock();
    fat_ok = true;

    if (fat_ok) {
        /* 按当前连接实际协商的 MTU 计算每包条数(ATT 头 3B), 上限 8 条;
         * MTU 23 时 payload 仅 20B, 放不下 27B 的 entry, 退化为空列表并日志. */
        size_t payload = (s_img_list_mtu > 23) ? (size_t)(s_img_list_mtu - 3) : 20;
        int per_pkt = (payload > IMG_LIST_PKT_HEAD)
                    ? (int)((payload - IMG_LIST_PKT_HEAD) / IMG_LIST_ENTRY_BYTES) : 0;
        if (per_pkt > IMG_LIST_PER_PKT) {
            per_pkt = IMG_LIST_PER_PKT;
        }
        if (per_pkt <= 0) {
            ESP_LOGW(CONN_TAG, "0xF2 MTU=%u 不足以承载 27B entry, 返回空列表",
                     (unsigned)s_img_list_mtu);
            img_list_send_empty("MTU too small");
            goto done;
        }

        uint8_t pkt[IMG_LIST_PKT_HEAD + IMG_LIST_PER_PKT * IMG_LIST_ENTRY_BYTES];
        int seq = 0;
        if (count == 0) {
            img_list_send_empty("empty dir");
        }
        for (int i = 0; i < count; i += per_pkt) {
            if (!s_voice_connected || !s_img_notify_enabled || image_edit_handle == 0) {
                ESP_LOGW(CONN_TAG, "0xF2 列表发送中断: 连接/订阅已失效");
                break;
            }
            int n = (count - i > per_pkt) ? per_pkt : (count - i);
            pkt[0] = IMG_TYPE_LIST;
            pkt[1] = (uint8_t)seq++;
            pkt[2] = (i + n >= count) ? 1 : 0;
            pkt[3] = (uint8_t)n;
            uint8_t *p = pkt + IMG_LIST_PKT_HEAD;
            for (int j = 0; j < n; j++) {
                memset(p, 0, IMG_EDIT_NAME_MAX);
                size_t nl = strlen(entries[i + j].name);
                if (nl > IMG_EDIT_NAME_MAX) nl = IMG_EDIT_NAME_MAX;
                memcpy(p, entries[i + j].name, nl);
                uint32_t sz = entries[i + j].size;
                p[IMG_EDIT_NAME_MAX + 0] = (uint8_t)(sz);
                p[IMG_EDIT_NAME_MAX + 1] = (uint8_t)(sz >> 8);
                p[IMG_EDIT_NAME_MAX + 2] = (uint8_t)(sz >> 16);
                p[IMG_EDIT_NAME_MAX + 3] = (uint8_t)(sz >> 24);
                p += IMG_LIST_ENTRY_BYTES;
            }
            size_t len = (size_t)IMG_LIST_PKT_HEAD + (size_t)n * IMG_LIST_ENTRY_BYTES;
            esp_err_t r = esp_ble_gatts_send_indicate(s_voice_gatts_if, conn_id,
                                                      image_edit_handle, len, pkt, false);
            if (r != ESP_OK) {
                ESP_LOGW(CONN_TAG, "0xF2 列表分包发送失败(seq=%d): %s",
                         pkt[1], esp_err_to_name(r));
                break;
            }
            if (i + n < count) {
                vTaskDelay(pdMS_TO_TICKS(IMG_LIST_FLOW_DELAY_MS));
            }
        }
        ESP_LOGI(CONN_TAG, "0xF2 文件列表已回传 %d 条%s", count,
                 truncated ? "(达到上限, 已截断)" : "");
    }

done:
    free(entries);
    portENTER_CRITICAL(&s_img_list_mux);
    s_img_list_running = false;
    portEXIT_CRITICAL(&s_img_list_mux);
    vTaskDelete(NULL);
}

/* GATTS 回调入口: 只做状态检查与建任务, 不在此做任何 FAT I/O */
static void img_list_request(void)
{
    if (!s_voice_connected || image_edit_handle == 0 || !s_img_notify_enabled) {
        ESP_LOGW(CONN_TAG, "0xF2 文件列表: 未连接/未订阅 notify, 拒绝请求");
        return;
    }
    if (SendStatus.isSend || SendStatus.waitCrc) {
        ESP_LOGW(CONN_TAG, "0xF2 文件列表: 图传进行中, 忽略本次请求");
        return;
    }
    bool claimed = false;
    portENTER_CRITICAL(&s_img_list_mux);
    if (!s_img_list_running) {
        s_img_list_running = true;
        claimed = true;
    }
    portEXIT_CRITICAL(&s_img_list_mux);
    if (!claimed) {
        ESP_LOGW(CONN_TAG, "0xF2 文件列表: 上一次请求仍在执行, 忽略");
        return;
    }
    if (xTaskCreate(img_list_task, "img_list", IMG_LIST_TASK_STACK, NULL, 3, NULL) != pdPASS) {
        portENTER_CRITICAL(&s_img_list_mux);
        s_img_list_running = false;
        portEXIT_CRITICAL(&s_img_list_mux);
        ESP_LOGE(CONN_TAG, "0xF2 文件列表任务创建失败");
        img_list_send_empty("task create failed");
    }
}

/* ---------------- v1.7: 0xF3 读文件 / 0xF4 ACK / 0xF1 删除回执 ----------------
 * 读会话设计要点:
 *  · 逐帧停等: 固件每发一帧等 APP 回 4B ACK, 100ms 未到重发, 最多 3 次;
 *  · 帧格式 13B 固定开销: [0xF3][seq][flags][offset u32 LE][len u16 LE][payload][crc32 u32 LE],
 *    crc32 覆盖 type+seq+flags+offset+len+payload(即 crc 之前全部字节);
 *  · flags bit0=LAST, bit7=ERR(低 7 位为错误码); 空文件发一帧 len=0 且 LAST;
 *  · 不整包载入内存: fopen + fseek(offset) + 480B 小块 fread, 每块单独取 fatfs 锁;
 *  · 会话期间拒绝列表请求; 删除/上传命中同一文件按"忙"处理. */
#define IMG_READ_HDR_BEFORE_PAYLOAD 9
#define IMG_READ_TASK_STACK         6144
#define IMG_READ_ACK_TIMEOUT_MS     100
#define IMG_READ_MAX_RETRY          3
#define IMG_READ_FAT_LOCK_MS        3000
#define IMG_READ_MAX_BYTES          (32u * 1024u * 1024u)   /* 超过 32MB 拒绝, 避免长时间占用链路 */

typedef struct {
    SemaphoreHandle_t sem;        /* 创建后常驻, 不在任务里删除, 避免与 GATTS 回调竞态 */
    volatile bool     active;
    volatile uint8_t  expect_seq;
    volatile uint8_t  ack_status;
    volatile bool     ack_ok;
} img_read_ctx_t;

static img_read_ctx_t s_img_read;
static portMUX_TYPE s_img_read_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool s_img_read_running = false;
static char s_img_read_path[96];

/* 发错误帧: [0xF3][0][0x80|err][offset=0][len=0][crc32] 共 13B */
static void img_read_send_err(uint8_t err)
{
    if (!s_voice_connected || image_edit_handle == 0 || !s_img_notify_enabled) {
        ESP_LOGW(CONN_TAG, "0xF3 错误帧无法回传(err=%u): 未连接/未订阅", err);
        return;
    }
    uint8_t pkt[IMG_READ_OVERHEAD];
    memset(pkt, 0, sizeof(pkt));
    pkt[0] = IMG_TYPE_READ;
    pkt[2] = (uint8_t)(IMG_READ_ERR_FLAG | (err & 0x7F));
    uint32_t crc = img_crc32(pkt, IMG_READ_HDR_BEFORE_PAYLOAD);
    pkt[IMG_READ_HDR_BEFORE_PAYLOAD + 0] = (uint8_t)(crc);
    pkt[IMG_READ_HDR_BEFORE_PAYLOAD + 1] = (uint8_t)(crc >> 8);
    pkt[IMG_READ_HDR_BEFORE_PAYLOAD + 2] = (uint8_t)(crc >> 16);
    pkt[IMG_READ_HDR_BEFORE_PAYLOAD + 3] = (uint8_t)(crc >> 24);
    esp_err_t r = esp_ble_gatts_send_indicate(s_voice_gatts_if, conn_id,
                                              image_edit_handle, sizeof(pkt), pkt, false);
    if (r != ESP_OK) {
        ESP_LOGW(CONN_TAG, "0xF3 错误帧发送失败: %s", esp_err_to_name(r));
    }
}

/* APP 4B ACK: [0xF4][seq][status][0] */
static void img_read_on_ack(const uint8_t *v, size_t len)
{
    if (v == NULL || len < 4) {
        return;
    }
    uint8_t seq = v[1];
    uint8_t st  = v[2];
    bool match;
    portENTER_CRITICAL(&s_img_read_mux);
    match = s_img_read.active && (seq == s_img_read.expect_seq);
    if (match) {
        s_img_read.ack_status = st;
        s_img_read.ack_ok = true;
    }
    portEXIT_CRITICAL(&s_img_read_mux);
    if (match && s_img_read.sem != NULL) {
        xSemaphoreGive(s_img_read.sem);
    }
}

/* 断连/订阅失效时取消读会话: 置 active=false 并唤醒等待 ACK 的任务 */
static void img_read_cancel(void)
{
    portENTER_CRITICAL(&s_img_read_mux);
    s_img_read.active = false;
    portEXIT_CRITICAL(&s_img_read_mux);
    if (s_img_read.sem != NULL) {
        xSemaphoreGive(s_img_read.sem);
    }
}

/* 删除前"占用"判断: 正在被读 / 正在上传 / 正在播放 */
static bool img_target_in_use(const char *path)
{
    if (s_img_read_running && strcmp(s_img_read_path, path) == 0) {
        return true;
    }
    if (SendStatus.isSend && strcmp(ble_img_path, path) == 0) {
        return true;
    }
    if (s_media_cur_path[0] != '\0' &&
        (s_media_playing || s_media_audio_active || audio_is_playing()) &&
        strcmp(s_media_cur_path, path) == 0) {
        return true;
    }
    /* 播放已结束: 清掉过期标记, 避免同路径后续被永远判为占用 */
    if (s_media_cur_path[0] != '\0' && !s_media_playing &&
        !s_media_audio_active && !audio_is_playing()) {
        s_media_cur_path[0] = '\0';
    }
    return false;
}

static void img_read_task(void *arg)
{
    (void)arg;
    char path[96];
    strlcpy(path, s_img_read_path, sizeof(path));

    FILE    *f = NULL;
    uint32_t size = 0;
    uint8_t  err = 0;
    uint8_t *buf = NULL;
    size_t   chunk = 0;

    if (!fatfs_lock_timeout(IMG_READ_FAT_LOCK_MS)) {
        err = IMG_READ_ERR_SD;
    } else {
        struct stat st;
        if (stat(path, &st) != 0) {
            err = IMG_READ_ERR_NOT_FOUND;
        } else if (!S_ISREG(st.st_mode)) {
            err = IMG_READ_ERR_OPEN;      /* 目录/特殊文件不允许读 */
        } else if (st.st_size < 0 || (uint64_t)st.st_size > IMG_READ_MAX_BYTES) {
            err = IMG_READ_ERR_TOO_BIG;
        } else {
            size = (uint32_t)st.st_size;
            f = fopen(path, "rb");
            if (f == NULL) {
                err = IMG_READ_ERR_OPEN;
            }
        }
        fatfs_unlock();
    }

    /* 帧 payload = min(480, MTU-3-13); MTU 过小时无法承载 */
    if (err == 0) {
        chunk = IMG_READ_CHUNK_MAX;
        if (s_img_list_mtu > 23) {
            size_t m = (size_t)s_img_list_mtu - 3 - IMG_READ_OVERHEAD;
            if (m < chunk) {
                chunk = m;
            }
        } else {
            chunk = 0;
        }
        if (chunk == 0) {
            err = IMG_READ_ERR_OPEN;
        } else {
            buf = malloc(chunk + IMG_READ_OVERHEAD);
            if (buf == NULL) {
                err = IMG_READ_ERR_SD;
            }
        }
    }

    uint32_t off = 0;
    uint8_t  seq = 0;
    while (err == 0) {
        if (!s_voice_connected || !s_img_notify_enabled || image_edit_handle == 0) {
            ESP_LOGW(CONN_TAG, "0xF3 读会话中断: 连接/订阅已失效");
            break;
        }
        size_t want = size - off;
        if (want > chunk) {
            want = chunk;
        }
        size_t got = 0;
        if (!fatfs_lock_timeout(IMG_READ_FAT_LOCK_MS)) {
            err = IMG_READ_ERR_SD;
            break;
        }
        if (fseek(f, (long)off, SEEK_SET) == 0) {
            got = fread(buf + IMG_READ_HDR_BEFORE_PAYLOAD, 1, want, f);
        }
        fatfs_unlock();
        if (got != want) {
            ESP_LOGE(CONN_TAG, "0xF3 读取失败 off=%u want=%u got=%u",
                     (unsigned)off, (unsigned)want, (unsigned)got);
            err = IMG_READ_ERR_SD;
            break;
        }

        buf[0] = IMG_TYPE_READ;
        buf[1] = seq;
        buf[2] = (off + got >= size) ? IMG_READ_FLAG_LAST : 0;
        buf[3] = (uint8_t)(off);
        buf[4] = (uint8_t)(off >> 8);
        buf[5] = (uint8_t)(off >> 16);
        buf[6] = (uint8_t)(off >> 24);
        buf[7] = (uint8_t)(got);
        buf[8] = (uint8_t)(got >> 8);
        uint32_t crc = img_crc32(buf, IMG_READ_HDR_BEFORE_PAYLOAD + got);
        uint8_t *pc = buf + IMG_READ_HDR_BEFORE_PAYLOAD + got;
        pc[0] = (uint8_t)(crc);
        pc[1] = (uint8_t)(crc >> 8);
        pc[2] = (uint8_t)(crc >> 16);
        pc[3] = (uint8_t)(crc >> 24);

        bool acked = false;
        bool aborted = false;
        for (int attempt = 0; attempt < IMG_READ_MAX_RETRY; attempt++) {
            portENTER_CRITICAL(&s_img_read_mux);
            s_img_read.expect_seq = seq;
            s_img_read.ack_ok = false;
            s_img_read.ack_status = 0xFF;
            portEXIT_CRITICAL(&s_img_read_mux);
            xSemaphoreTake(s_img_read.sem, 0);   /* 清掉上一帧可能残留的信号 */
            esp_err_t r = esp_ble_gatts_send_indicate(s_voice_gatts_if, conn_id,
                                                      image_edit_handle,
                                                      IMG_READ_HDR_BEFORE_PAYLOAD + got + 4,
                                                      buf, false);
            if (r != ESP_OK) {
                ESP_LOGW(CONN_TAG, "0xF3 帧发送失败(seq=%u): %s", seq, esp_err_to_name(r));
                vTaskDelay(pdMS_TO_TICKS(20));
                continue;
            }
            if (xSemaphoreTake(s_img_read.sem, pdMS_TO_TICKS(IMG_READ_ACK_TIMEOUT_MS)) == pdTRUE) {
                uint8_t st;
                bool ok;
                portENTER_CRITICAL(&s_img_read_mux);
                st = s_img_read.ack_status;
                ok = s_img_read.ack_ok;
                portEXIT_CRITICAL(&s_img_read_mux);
                if (ok && st == IMG_READ_ACK_OK) {
                    acked = true;
                    break;
                }
                if (ok && st == IMG_READ_ACK_ABORT) {
                    aborted = true;
                    break;
                }
                ESP_LOGW(CONN_TAG, "0xF3 seq=%u ACK 异常 status=%u, 重发(%d/%d)",
                         seq, st, attempt + 1, IMG_READ_MAX_RETRY);
            }
        }
        if (aborted) {
            ESP_LOGI(CONN_TAG, "0xF3 读会话被 APP 中止(seq=%u)", seq);
            break;
        }
        if (!acked) {
            ESP_LOGW(CONN_TAG, "0xF3 读会话超时(seq=%u, 重试 %d 次), 放弃",
                     seq, IMG_READ_MAX_RETRY);
            break;
        }
        off += (uint32_t)got;
        seq++;
        if (off >= size) {
            break;
        }
    }

    if (f != NULL) {
        if (fatfs_lock_timeout(IMG_READ_FAT_LOCK_MS)) {
            fclose(f);
            fatfs_unlock();
        }
    }
    free(buf);
    if (err != 0) {
        img_read_send_err(err);
    }
    ESP_LOGI(CONN_TAG, "0xF3 读会话结束: %s, %u/%u 字节, err=%u",
             path, (unsigned)off, (unsigned)size, err);

    portENTER_CRITICAL(&s_img_read_mux);
    s_img_read.active = false;
    portEXIT_CRITICAL(&s_img_read_mux);
    s_img_read_path[0] = '\0';
    s_img_read_running = false;
    vTaskDelete(NULL);
}

static void img_read_request(const char *name)
{
    if (!s_voice_connected || image_edit_handle == 0 || !s_img_notify_enabled) {
        ESP_LOGW(CONN_TAG, "0xF3 读请求: 未连接/未订阅 notify, 拒绝");
        return;
    }
    if (SendStatus.isSend || SendStatus.waitCrc || s_img_list_running) {
        ESP_LOGW(CONN_TAG, "0xF3 读请求: 图传/列表进行中, 返回忙");
        img_read_send_err(IMG_READ_ERR_OPEN);
        return;
    }
    bool claimed = false;
    portENTER_CRITICAL(&s_img_read_mux);
    if (!s_img_read_running) {
        s_img_read_running = true;
        claimed = true;
    }
    portEXIT_CRITICAL(&s_img_read_mux);
    if (!claimed) {
        ESP_LOGW(CONN_TAG, "0xF3 读请求: 上一次会话未结束, 返回忙");
        img_read_send_err(IMG_READ_ERR_OPEN);
        return;
    }
    snprintf(s_img_read_path, sizeof(s_img_read_path), IMG_BASE_PATH "/%s", name);
    if (s_img_read.sem == NULL) {
        s_img_read.sem = xSemaphoreCreateBinary();
    }
    portENTER_CRITICAL(&s_img_read_mux);
    s_img_read.active = true;
    s_img_read.ack_ok = false;
    portEXIT_CRITICAL(&s_img_read_mux);
    if (s_img_read.sem == NULL ||
        xTaskCreate(img_read_task, "img_read", IMG_READ_TASK_STACK, NULL, 4, NULL) != pdPASS) {
        portENTER_CRITICAL(&s_img_read_mux);
        s_img_read.active = false;
        portEXIT_CRITICAL(&s_img_read_mux);
        s_img_read_running = false;
        ESP_LOGE(CONN_TAG, "0xF3 读任务创建失败");
        img_read_send_err(IMG_READ_ERR_SD);
    }
}

/* 删除回执: [0xF1][status][filename 23B] = 25B */
static void img_delete_notify(uint8_t status, const char *name)
{
    if (!s_voice_connected || image_edit_handle == 0 || !s_img_notify_enabled) {
        ESP_LOGW(CONN_TAG, "0xF1 删除回执无法回传: 未连接/未订阅");
        return;
    }
    uint8_t pkt[2 + IMG_EDIT_NAME_MAX];
    memset(pkt, 0, sizeof(pkt));
    pkt[0] = IMG_TYPE_DELETE;
    pkt[1] = status;
    size_t nl = strlen(name);
    if (nl > IMG_EDIT_NAME_MAX) {
        nl = IMG_EDIT_NAME_MAX;
    }
    memcpy(pkt + 2, name, nl);
    esp_err_t r = esp_ble_gatts_send_indicate(s_voice_gatts_if, conn_id,
                                              image_edit_handle, sizeof(pkt), pkt, false);
    if (r != ESP_OK) {
        ESP_LOGW(CONN_TAG, "0xF1 删除回执发送失败: %s", esp_err_to_name(r));
    }
}

static void img_delete_request(const char *name)
{
    char dpath[96];
    snprintf(dpath, sizeof(dpath), IMG_BASE_PATH "/%s", name);
    uint8_t status;

    if (img_target_in_use(dpath)) {
        status = IMG_DEL_BUSY;
        ESP_LOGW(CONN_TAG, "0xF1 删除被拒绝(正在使用): %s", dpath);
    } else if (!fatfs_lock_timeout(IMG_READ_FAT_LOCK_MS)) {
        status = IMG_DEL_FAILED;
        ESP_LOGE(CONN_TAG, "0xF1 删除取 fatfs 锁超时: %s", dpath);
    } else {
        struct stat st;
        if (stat(dpath, &st) != 0) {
            status = (errno == ENOENT) ? IMG_DEL_NOT_FOUND : IMG_DEL_FAILED;
        } else if (S_ISDIR(st.st_mode)) {
            status = IMG_DEL_IS_DIR;      /* 目录一律拒绝, 不做递归删除 */
        } else if (remove(dpath) != 0) {
            status = IMG_DEL_FAILED;
        } else {
            status = IMG_DEL_OK;
        }
        fatfs_unlock();
    }

    ESP_LOGI(CONN_TAG, "0xF1 删除 %s -> status=%u", dpath, status);
    /* 只有删除目标正是当前图传文件时才中止, 避免误杀另一文件的续传 */
    if (status == IMG_DEL_OK && SendStatus.isSend && strcmp(ble_img_path, dpath) == 0) {
        img_tx_abort();
    }
    img_delete_notify(status, name);
}

/* ---------------- 语音服务对外 API ---------------- */

void voice_set_rx_callback(void (*cb)(const uint8_t *data, size_t len))
{
    s_voice_rx_cb = cb;
}

/* 内部实现: 真正的分片发送逻辑(调用方已持有忙碌锁) */
static esp_err_t voice_send_audio_inner(const uint8_t *pcm, size_t len)
{
    if (!s_voice_connected || !s_voice_svc_ready || voice_tx_handle == 0) {
        ESP_LOGE(CONN_TAG, "voice_send_audio: 未就绪(连接=%d 服务=%d tx=0x%x)",
                 s_voice_connected, s_voice_svc_ready, voice_tx_handle);
        return ESP_FAIL;
    }
    if (pcm == NULL || len == 0) return ESP_ERR_INVALID_ARG;
    if (len > VOICE_RX_BUF_CAP) {
        ESP_LOGE(CONN_TAG, "voice_send_audio: 音频过大 %u > %d", (unsigned)len, VOICE_RX_BUF_CAP);
        return ESP_ERR_INVALID_SIZE;
    }

    voice_hdr_t hdr;
    hdr.magic[0] = 'V'; hdr.magic[1] = 'A';
    hdr.total_len = (uint32_t)len;   /* 上行 PCM 字节数(不含头) */
    hdr.codec = 0;                   /* 0 = PCM16 */
    hdr.sr = 16000;                  /* 上行 16k 单声道 */
    hdr.ch = 1;

    uint8_t pkt[VOICE_MAX_PAYLOAD + VOICE_HDR_SIZE];
    memcpy(pkt, &hdr, VOICE_HDR_SIZE);

    size_t first_payload = (len > VOICE_MAX_PAYLOAD - VOICE_HDR_SIZE)
                                ? (VOICE_MAX_PAYLOAD - VOICE_HDR_SIZE) : len;
    if (first_payload > 0) memcpy(pkt + VOICE_HDR_SIZE, pcm, first_payload);
    size_t pkt_len = VOICE_HDR_SIZE + first_payload;

    esp_err_t r = esp_ble_gatts_send_indicate(s_voice_gatts_if, conn_id,
                                            voice_tx_handle, (uint16_t)pkt_len, pkt, false);
    if (r != ESP_OK) {
        ESP_LOGE(CONN_TAG, "voice_send_audio: 首包发送失败 %s", esp_err_to_name(r));
        return r;
    }
    vTaskDelay(pdMS_TO_TICKS(10));

    size_t off = first_payload;
    while (off < len) {
        size_t chunk = len - off;
        if (chunk > VOICE_MAX_PAYLOAD) chunk = VOICE_MAX_PAYLOAD;
        memcpy(pkt, pcm + off, chunk);
        r = esp_ble_gatts_send_indicate(s_voice_gatts_if, conn_id,
                                      voice_tx_handle, (uint16_t)chunk, pkt, false);
        if (r != ESP_OK) {
            ESP_LOGE(CONN_TAG, "voice_send_audio: 续传失败 off=%u %s", (unsigned)off, esp_err_to_name(r));
            return r;
        }
        off += chunk;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    ESP_LOGI(CONN_TAG, "voice_send_audio: 上行完成 %u 字节", (unsigned)len);
    return ESP_OK;
}

/* 对外接口: 上行期间持有忙碌锁, 防止长音频推送中途被强制深度睡眠 */
esp_err_t voice_send_audio(const uint8_t *pcm, size_t len)
{
    power_busy_lock();
    esp_err_t r = voice_send_audio_inner(pcm, len);
    power_busy_unlock();
    return r;
}

bool ble_is_connected(void)
{
    return s_voice_connected;
}

/* ---------------- P1-B: AI 会话对外 API (v1.6) ----------------
 * 0x0C03/0x0C04 由 ai_session 独占使用; 这里只做"通道是否可用"的最终把关,
 * 保证会话外(未连接/APP 未订阅)不会把手里的消息发出去。 */

void ble_ai_set_ctrl_callback(void (*cb)(const uint8_t *data, size_t len))
{
    s_ai_ctrl_cb = cb;
}

void ble_set_disconnect_callback(void (*cb)(void))
{
    s_ble_disconnect_cb = cb;
}

void ble_set_ai_ready_callback(void (*cb)(void))
{
    s_ai_ready_cb = cb;
}

uint16_t ble_get_conn_mtu(void)
{
    return s_img_list_mtu;
}

esp_err_t ble_ai_state_notify(const uint8_t *msg, size_t len)
{
    if (!s_voice_connected || !s_voice_svc_ready || voice_ai_state_handle == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!s_ai_state_notify_enabled) {
        return ESP_ERR_INVALID_STATE;   /* APP 未订阅 0x0C04 CCC */
    }
    if (msg == NULL || len < AI_MSG_HDR_SIZE ||
        len > (size_t)(AI_MSG_HDR_SIZE + AI_PAYLOAD_MAX)) {
        return ESP_ERR_INVALID_ARG;
    }
    return esp_ble_gatts_send_indicate(s_voice_gatts_if, conn_id,
                                       voice_ai_state_handle, (uint16_t)len,
                                       (uint8_t *)msg, false);
}

esp_err_t ble_voice_vs_notify(const uint8_t *frame, size_t len)
{
    if (!s_voice_connected || !s_voice_svc_ready || voice_tx_handle == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    if (frame == NULL || len < VS_HDR_SIZE || len > (size_t)VOICE_MAX_PAYLOAD) {
        return ESP_ERR_INVALID_ARG;
    }
    return esp_ble_gatts_send_indicate(s_voice_gatts_if, conn_id,
                                       voice_tx_handle, (uint16_t)len,
                                       (uint8_t *)frame, false);
}

bool ble_get_peer_addr(uint8_t out_mac[6])
{
    if (!s_voice_connected) return false;
    memcpy(out_mac, s_peer_addr, 6);
    return true;
}

void ble_request_ai_link_params(bool fast)
{
    s_ai_fast_link = fast;
    if (!s_voice_connected) {
        /* 未连接时只置标志: 重连后的 ACK/重建路径会再次请求 */
        return;
    }
    esp_ble_conn_update_params_t p = {0};
    memcpy(p.bda, s_peer_addr, sizeof(esp_bd_addr_t));
    p.latency = 0;
    /* 16k 单声道 PCM16 = 32000B/s, 单帧 ≤493B 需约 65 帧/s。手机侧 GATT
     * 同一时刻只允许一个未完成写, 实测吞吐 ≈ 1 帧/连接间隔:
     *   22.5ms(interval 18) → 21.9KB/s, 必然抽干播放缓冲;
     *   7.5~11.25ms(interval 6~9) → 43.8~65.8KB/s, 可覆盖 32KB/s。
     * 只在 AI 会话期使用; 会话结束恢复 15~30ms, 避免空闲功耗上升。 */
    p.min_int = fast ? 6 : 12;
    p.max_int = fast ? 9 : 24;
    p.timeout = 400;
    esp_err_t r = esp_ble_gap_update_conn_params(&p);
    ESP_LOGI(CONN_TAG, "AI 链路参数请求: %s min=%ums max=%ums -> %s",
             fast ? "加速" : "恢复",
             (unsigned)(p.min_int * 5 / 4), (unsigned)(p.max_int * 5 / 4),
             esp_err_to_name(r));
}

esp_err_t ble_disconnect(void)
{
    if (!s_voice_connected) return ESP_FAIL;
    /* 主动断开后 GAP 回调会自动重启广播, 等待手机重连 */
    return esp_ble_gap_disconnect(s_peer_addr);
}