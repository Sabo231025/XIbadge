/* =====================================================================
 * 本文件由 tools/gen_ble_protocol.py 从 tools/ble_protocol.json 自动生成。
 * !!! 禁止手动修改 !!! 协议变更请改 ble_protocol.json 后重新生成。
 * 与 APP 端 BleProtocolGen.kt 严格同步 (协议版本: v1.7)。
 * ===================================================================== */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 基本信息 ---- */
#define BLE_PROTO_VERSION      "v1.7"
#define BLE_DEVICE_NAME        "XI-BADGE"

/* ---- 服务/特征 UUID (16-bit) ---- */
#define IMAGE_SERVICE_UUID   0x0B00
#define IMAGE_SERVICE_INSTID 0x0B
#define IMAGE_WRITE_UUID      0x0B01
#define IMAGE_EDIT_UUID      0x0B02

#define VOICE_SERVICE_UUID   0x0C00
#define VOICE_SERVICE_INSTID 0x0C
#define VOICE_TX_UUID      0x0C01
#define VOICE_RX_UUID      0x0C02
#define VOICE_AI_CTRL_UUID      0x0C03
#define VOICE_AI_STATE_UUID      0x0C04

#define MEDIA_SERVICE_UUID   0x0D00
#define MEDIA_SERVICE_INSTID 0x0D
#define MEDIA_CTRL_UUID      0x0D01

#define WIFI_CFG_SERVICE_UUID   0x0E00
#define WIFI_CFG_SERVICE_INSTID 0x0E
#define WIFI_CFG_WRITE_UUID      0x0E01

#define TIME_SYNC_SERVICE_UUID   0x0F00
#define TIME_SYNC_SERVICE_INSTID 0x0F
#define TIME_SYNC_WRITE_UUID      0x0F01

#define DEV_INFO_SERVICE_UUID   0x1000
#define DEV_INFO_SERVICE_INSTID 0x10
#define DEV_INFO_READ_UUID      0x1001

#define NOTIFY_SERVICE_UUID   0x1100
#define NOTIFY_SERVICE_INSTID 0x11
#define NOTIFY_TEXT_UUID      0x1101
#define NOTIFY_CAT_UUID      0x1102
#define NOTIFY_ACK_UUID      0x1103

#define NFC_EDIT_SERVICE_UUID   0x1200
#define NFC_EDIT_SERVICE_INSTID 0x12
#define NFC_EDIT_FILE_READ_UUID      0x1201
#define NFC_EDIT_FILE_WRITE_UUID      0x1202
#define NFC_EDIT_CAPTURE_UID_UUID      0x1203
#define NFC_EDIT_EXEC_UID_UUID      0x1204

#define CONFIG_SERVICE_UUID   0x1400
#define CONFIG_SERVICE_INSTID 0x14
#define CONFIG_WRITE_UUID      0x1401

#define BLE_CCC_UUID           0x2902   /* CCC 描述符 */
/* ---- 图传协议 ---- */
#define IMG_TYPE_HEADER        0xFD   /* 头包首字节 */
#define IMG_HDR_LEGACY_SIZE    26   /* 旧版头包(无 flags)总长 */
#define IMG_HDR_V13_SIZE       27   /* v1.3 头包(type+flags+name+len)总长 */
#define IMG_HDR_FLAGS_RESUME   1   /* 头包 flags bit0: APP 支持断点续传 */
#define IMG_TYPE_SWITCH        0xFF   /* 编辑包: 切换显示 */
#define IMG_TYPE_DELETE        0xF1   /* 编辑包: 删除 */
#define IMG_TYPE_LIST          0xF2   /* 编辑包: 请求 SD 文件列表(mtu 内分片回传) */
#define IMG_TYPE_READ          0xF3   /* 编辑包: 打开读会话 / 数据帧首字节 */
#define IMG_TYPE_READ_ACK      0xF4   /* APP 回执: 读帧 ACK [0xF4][seq][status][0] */
#define IMG_READ_OVERHEAD      13   /* 读帧固定开销: type+seq+flags+offset4+len2+crc4 */
#define IMG_READ_CHUNK_MAX     480   /* 单帧 payload 上限 */
#define IMG_READ_FLAG_LAST     1   /* bit0: 末帧 */
#define IMG_READ_ERR_FLAG      128   /* bit7: 错误帧, 低 7 位为错误码 */
#define IMG_READ_ERR_NOT_FOUND 1
#define IMG_READ_ERR_OPEN      2   /* 打开失败/忙/是目录 */
#define IMG_READ_ERR_TOO_BIG   3
#define IMG_READ_ERR_SD        4   /* SD 不可用/读失败 */
#define IMG_READ_ACK_OK        0
#define IMG_READ_ACK_CRC       1   /* CRC 或序号错, 需重发 */
#define IMG_READ_ACK_ABORT     2   /* APP 中止会话 */
#define IMG_DEL_OK             0
#define IMG_DEL_NOT_FOUND      1
#define IMG_DEL_BUSY           2   /* 正在播放/正在读/正在上传 */
#define IMG_DEL_FAILED         3
#define IMG_DEL_IS_DIR         4   /* 目标是目录, 拒绝删除 */
#define IMG_TYPE_CRC           0xFC   /* CRC 尾包/结果 notify 魔数 */
#define IMG_FILENAME_MAX       22   /* 头包文件名字段(不含 NUL) */
#define IMG_EDIT_NAME_MAX      23   /* 编辑包文件名字段(不含 NUL) */
#define IMG_HDR_SIZE           26   /* 头包总长 */
#define IMG_EDIT_SIZE          24   /* 编辑包总长 */
#define IMG_MAX_SIZE           5242880   /* 图片上限 5MB */
#define IMG_CRC_TIMEOUT_MS     3000   /* 等 CRC 尾包超时 */
#define IMG_RES_OK             0
#define IMG_RES_CRC_MISMATCH   1
#define IMG_RES_WRITE_FAILED   2
#define IMG_RES_INCOMPLETE     3
#define IMG_RES_OVERFLOW       4
#define IMG_RES_SEQ_ERROR      5
#define IMG_RES_NO_CRC         6
#define IMG_RES_EXT_UNSUPPORTED 8
#define IMG_RES_RESUME         7   /* 通知 APP 断点续传, offset 4B LE 随后 */

/* ---- 语音协议 ---- */
#define VOICE_MAGIC            0x4156   /* 'V''A' 小端 */
#define VOICE_HDR_SIZE         10
#define VOICE_UPLINK_SR        16000
#define VOICE_UPLINK_CH        1
#define VOICE_DOWNLINK_SR      44100
#define VOICE_DOWNLINK_CH      2
#define VOICE_MAX_PAYLOAD      509   /* MTU 512 - 3B notify 头 */
#define VOICE_RX_BUF_CAP       1048576   /* 下行重组缓冲上限 1MB */

/* ---- AI 对话流式语音 0x0C01/0x0C02 (v1.6) ---- */
#define VS_MAGIC0              0x56   /* 'V' */
#define VS_MAGIC1              0x53   /* 'S', 与旧 VA(0x41) 区分 */
#define VS_HDR_SIZE            16   /* magic 2 + session 4 + seq 2 + flags + len 2 + sr 2 + ch + codec + rsv */
#define VS_FLAG_FIRST          1   /* bit0 本句首帧 */
#define VS_FLAG_LAST           2   /* bit1 本句末帧 */
#define VS_SAMPLE_RATE         16000
#define VS_CHANNELS            1
#define VS_CODEC_PCM16         0
#define VS_MAX_PAYLOAD         493   /* MTU 512 - 3B ATT - 16B VS 头 */
#define AI_TURN_MAX_MS         30000   /* 单句上限 30s */
#define AI_TURN_MAX_BYTES      983040   /* 单句上限 960KB */

/* ---- AI 会话 0x0C03 ai_ctrl / 0x0C04 ai_state (v1.6) ---- */
#define AI_MSG_HDR_SIZE        2   /* [type 1B][len 1B] */
#define AI_PAYLOAD_MAX         238
#define AI_CTRL_SESSION_ACK    0x01
#define AI_CTRL_STATE          0x02
#define AI_CTRL_TTS_BEGIN      0x03
#define AI_CTRL_TTS_END        0x04
#define AI_CTRL_INTERRUPT      0x05
#define AI_CTRL_SESSION_END    0x06
#define AI_CTRL_ERROR          0x07
#define AI_STATE_SESSION_BEGIN  0x87
#define AI_STATE_SESSION_END    0x88
#define AI_STATE_SPEECH_START   0x89
#define AI_STATE_SPEECH_END     0x8A
#define AI_STATE_MODE_CHANGED   0x8B
#define AI_STATE_BARGE_IN       0x8C
#define AI_STATE_ERROR          0x8D
#define AI_STATE_TTS_DONE       0x8E
#define AI_MODE_REALTIME        0
#define AI_MODE_PTT             1
#define AI_PHASE_LISTEN         0
#define AI_PHASE_THINK          1
#define AI_PHASE_SPEAK          2
#define AI_PHASE_ERROR          3
#define AI_ACK_OK               0
#define AI_ACK_UNSUPPORTED      1
#define AI_ACK_BUSY             2
#define AI_ACK_MTU_TOO_SMALL    3
#define AI_SESSION_END_USER_EXIT 0
#define AI_SESSION_END_DISCONNECT 1
#define AI_SESSION_END_ERROR    2
#define AI_SPEECH_END_VAD       0
#define AI_SPEECH_END_PTT_RELEASE 1
#define AI_SPEECH_END_MAX_DURATION 2
#define AI_SPEECH_END_ABORTED   3
#define AI_TTS_END_OK           0
#define AI_TTS_END_INTERRUPTED  1
#define AI_TTS_END_FAILED       2
#define AI_TTS_END_TIMEOUT      3
#define AI_BARGE_KEY           0
#define AI_BARGE_TOUCH         1
#define AI_ERR_NONE            0
#define AI_ERR_MIC_FAIL        1
#define AI_ERR_ASR_FAIL        2
#define AI_ERR_LLM_FAIL        3
#define AI_ERR_TTS_FAIL        4
#define AI_ERR_TIMEOUT         5
#define AI_ERR_STREAM_LOSS     6
#define AI_ERR_BAD_FRAME       7
#define AI_ERR_NO_SPEECH       8
#define AI_ERR_BUSY            9
#define AI_ERR_UNSUPPORTED     10
#define AI_THINK_TIMEOUT_MS    20000
#define AI_SPEAK_STALL_MS      1500
#define AI_CAPTURE_TAIL_MS     2000

/* ---- 媒体控制 ---- */
#define MEDIA_CMD_PLAY         0xF2
#define MEDIA_CMD_PLAY_AUDIO   0xF3   /* 播放 SD 卡 WAV 音频 */
#define MEDIA_CMD_STOP         0xFE
#define MEDIA_CTRL_SIZE        23

/* ---- NFC 编辑错误码 0x1200 ---- */
#define NFCEDIT_ERR_OK           0
#define NFCEDIT_ERR_PATH         1   /* 文件不在白名单 */
#define NFCEDIT_ERR_TOO_BIG      2   /* 内容超 64KB */
#define NFCEDIT_ERR_SD           3   /* SD 打开/写入失败 */
#define NFCEDIT_ERR_RELOAD       4   /* 写入后规则热重载失败 */
#define NFCEDIT_ERR_FRAME        5   /* 帧格式非法 */
#define NFCEDIT_ERR_BUSY         6   /* 上一次文件任务未完成 */
#define NFCEDIT_ERR_TIMEOUT      7   /* 分片会话整帧超时 */
#define NFCEDIT_ERR_SEQ          8   /* 分片乱序/丢片/重复 */
#define NFCEDIT_ERR_NO_SESSION   9   /* 无重组会话却收到 seq>0 */
#define NFCEDIT_ERR_VER          10   /* 分片版本不支持 */
#define NFCEDIT_ERR_OVERFLOW     11   /* 总长/累计长度越界 */
#define NFCEDIT_ERR_NO_RULE      12   /* 未命中任何规则 */
#define NFCEDIT_ERR_BAD_UID      13   /* uid_hex 格式非法 */
#define NFCEDIT_ERR_TAG          14   /* 写卡内唯一 ID 失败(卡不在场/不可写) */

/* ---- NFC 0x1202 分片写入 v1 (v1.4) ---- */
#define NFC_CHUNK_MAGIC0       0x42   /* 'B' */
#define NFC_CHUNK_MAGIC1       0x31   /* '1' */
#define NFC_CHUNK_VER          1
#define NFC_CHUNK_HDR_SIZE     14   /* magic 2B + ver + flags + session 2B + seq 2B + total 4B + chunk_len 2B */
#define NFC_CHUNK_FLAG_LAST    1   /* bit0 末片 */
#define NFC_CHUNK_FLAG_ABORT   2   /* bit1 APP 主动放弃 */
#define NFC_CHUNK_MAX_TOTAL    65604   /* 重组上限 = 4+64+4+65536, 与 NFC_EDIT_WRITE_BUF_CAP 一致 */
#define NFC_CHUNK_TIMEOUT_MS   10000   /* 单帧总超时(从 seq=0 起算) */
#define BLE_CAP_NFC_CHUNK      1   /* 0x1001 dev_info JSON 'ble_caps' bit0 */

/* ---- NFC 0x1204 按 UID 执行规则 (v1.5) ---- */
#define NFC_EXEC_UID_MAX       20   /* 单个 UID 的十六进制长度上限 (10 字节 UID) */
#define NFC_EXEC_SEP           '+'   /* COMBO 双 UID 分隔符 */
#define NFC_EXEC_PAYLOAD_MAX   41   /* 写入值总长上限 = 20 + 1 + 20 */

/* ---- WiFi 配置 ---- */
#define WIFI_SSID_MAX          32
#define WIFI_PWD_MAX           64
#define WIFI_CFG_MAX           99

/* ---- 时间同步 ---- */
#define TIME_SYNC_MIN_TS       1577836800ULL
#define TIME_SYNC_MAX_TS       4102444800ULL

/* ---- 设备配置 0x1400 ---- */
#define CFG_CMD_BRIGHTNESS     1
#define CFG_CMD_ROTATION       2
#define CFG_CMD_THEME          3
#define CFG_CMD_REFRESH        4
#define CFG_CMD_POWER_OFF      5
#define CFG_CMD_REBOOT         6
#define CFG_CMD_BEEP           7
#define CFG_CMD_READ_FW_VER    8
#define CFG_CMD_VOLUME         9
#define CFG_CMD_BACKLIGHT      10
#define CFG_CMD_TIME_FORMAT    11
#define CFG_CMD_SLEEP_TIMEOUT  12
#define CFG_HDR_SIZE           2
#define CFG_PAYLOAD_MAX        58
#define CFG_MAX_SIZE           64

/* ---- 通知类别 ---- */
#define NOTIFY_CAT_WECHAT     1
#define NOTIFY_CAT_QQ         2
#define NOTIFY_CAT_CALL       3
#define NOTIFY_CAT_SMS        4
#define NOTIFY_CAT_SYSTEM     5
#define NOTIFY_CAT_CALENDAR   6
#define NOTIFY_CAT_DINGTALK   7
#define NOTIFY_CAT_OTHER      99

#ifdef __cplusplus
}
#endif
