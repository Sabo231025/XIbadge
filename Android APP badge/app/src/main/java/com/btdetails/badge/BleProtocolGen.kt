@file:Suppress("unused", "MemberVisibilityCanBePrivate")

package com.btdetails.badge

import java.util.UUID

/**
 * 本文件由 tools/gen_ble_protocol.py 从 tools/ble_protocol.json 自动生成。
 * !!! 禁止手动修改 !!! 协议变更请改 ble_protocol.json 后重新生成。
 * 与固件 program/main/ble/include/ble_protocol.h 严格同步 (协议版本: v1.7)。
 *
 * 帧构建逻辑(非常量)见 [BleProtocol]。
 */
object BleProtocolGen {

    /** 设备 BLE 广播名称 */
    const val DEVICE_NAME: String = "XI-BADGE"

    // ================== 服务/特征 UUID ==================
    val SERVICE_IMAGE: UUID = short128(0x0B00)
    val CHAR_IMAGE_WRITE: UUID = short128(0x0B01)
    val CHAR_IMAGE_EDIT: UUID = short128(0x0B02)
    val SERVICE_VOICE: UUID = short128(0x0C00)
    val CHAR_VOICE_TX: UUID = short128(0x0C01)
    val CHAR_VOICE_RX: UUID = short128(0x0C02)
    val CHAR_VOICE_AI_CTRL: UUID = short128(0x0C03)
    val CHAR_VOICE_AI_STATE: UUID = short128(0x0C04)
    val SERVICE_MEDIA: UUID = short128(0x0D00)
    val CHAR_MEDIA_CTRL: UUID = short128(0x0D01)
    val SERVICE_WIFICFG: UUID = short128(0x0E00)
    val CHAR_WIFICFG_WRITE: UUID = short128(0x0E01)
    val SERVICE_TIMESYNC: UUID = short128(0x0F00)
    val CHAR_TIMESYNC_WRITE: UUID = short128(0x0F01)
    val SERVICE_DEVINFO: UUID = short128(0x1000)
    val CHAR_DEVINFO_READ: UUID = short128(0x1001)
    val SERVICE_NOTIFY: UUID = short128(0x1100)
    val CHAR_NOTIFY_TEXT: UUID = short128(0x1101)
    val CHAR_NOTIFY_CAT: UUID = short128(0x1102)
    val CHAR_NOTIFY_ACK: UUID = short128(0x1103)
    val SERVICE_NFCEDIT: UUID = short128(0x1200)
    val CHAR_NFCEDIT_FILE_READ: UUID = short128(0x1201)
    val CHAR_NFCEDIT_FILE_WRITE: UUID = short128(0x1202)
    val CHAR_NFCEDIT_CAPTURE_UID: UUID = short128(0x1203)
    val CHAR_NFCEDIT_EXEC_UID: UUID = short128(0x1204)
    val SERVICE_CONFIG: UUID = short128(0x1400)
    val CHAR_CONFIG_WRITE: UUID = short128(0x1401)
    val DESC_CCC: UUID = short128(0x2902)            // CCC 描述符

    /**
     * 16-bit UUID → 128-bit UUID (蓝牙 SIG 基础 UUID 扩展)。
     * LSB 用十进制补码表示 0x800000805F9B34FB, 避免 Long 字面量溢出。
     */
    fun short128(short: Int): UUID {
        val hi = 0x00000000_0000_1000L or ((short.toLong() and 0xFFFFL) shl 32)
        val lo = -9223371485494954757L
        return UUID(hi, lo)
    }

    /** 从 128-bit 形式的 16-bit UUID 中还原短 UUID 值 (能力集上报用) */
    fun shortOf(uuid: UUID): Int = ((uuid.mostSignificantBits shr 32) and 0xFFFF).toInt()

    // ================== 图传协议 ==================
    const val IMG_TYPE_HEADER: Int = 253
    const val IMG_HDR_LEGACY_SIZE: Int = 26   // 旧版头包(无 flags)总长
    const val IMG_HDR_V13_SIZE: Int = 27   // v1.3 头包(type+flags+name+len)总长
    const val IMG_HDR_FLAGS_RESUME: Int = 1   // 头包 flags bit0: 支持断点续传
    const val IMG_TYPE_SWITCH: Int = 255
    const val IMG_TYPE_DELETE: Int = 241
    const val IMG_TYPE_LIST: Int = 242   // 文件列表请求(mtu 内分片回传)
    const val IMG_TYPE_READ: Int = 243   // 打开读会话 / 数据帧首字节
    const val IMG_TYPE_READ_ACK: Int = 244   // 读帧 ACK [0xF4][seq][status][0]
    const val IMG_READ_OVERHEAD: Int = 13
    const val IMG_READ_CHUNK_MAX: Int = 480
    const val IMG_READ_FLAG_LAST: Int = 1
    const val IMG_READ_ERR_FLAG: Int = 128
    const val IMG_READ_ERR_NOT_FOUND: Int = 1
    const val IMG_READ_ERR_OPEN: Int = 2
    const val IMG_READ_ERR_TOO_BIG: Int = 3
    const val IMG_READ_ERR_SD: Int = 4
    const val IMG_READ_ACK_OK: Int = 0
    const val IMG_READ_ACK_CRC: Int = 1
    const val IMG_READ_ACK_ABORT: Int = 2
    const val IMG_DEL_OK: Int = 0
    const val IMG_DEL_NOT_FOUND: Int = 1
    const val IMG_DEL_BUSY: Int = 2
    const val IMG_DEL_FAILED: Int = 3
    const val IMG_DEL_IS_DIR: Int = 4
    const val IMG_TYPE_CRC: Int = 252
    const val IMG_FILENAME_MAX: Int = 22
    const val IMG_EDIT_NAME_MAX: Int = 23
    const val IMG_HDR_SIZE: Int = 26
    const val IMG_EDIT_SIZE: Int = 24
    const val IMG_MAX_SIZE: Int = 5242880          // 图片上限 5MB
    const val IMG_CRC_TIMEOUT_MS: Long = 3000L
    const val IMG_RES_OK: Int = 0
    const val IMG_RES_CRC_MISMATCH: Int = 1
    const val IMG_RES_WRITE_FAILED: Int = 2
    const val IMG_RES_INCOMPLETE: Int = 3
    const val IMG_RES_OVERFLOW: Int = 4
    const val IMG_RES_SEQ_ERROR: Int = 5
    const val IMG_RES_NO_CRC: Int = 6
    const val IMG_RES_EXT_UNSUPPORTED: Int = 8
    const val IMG_RES_RESUME: Int = 7       // 断点续传, offset 4B LE 随后

    // ================== 语音协议 ==================
    const val VOICE_MAGIC: Int = 16726      // 'V'(0x56) 'A'(0x41) 小端
    const val VOICE_HDR_SIZE: Int = 10
    const val VOICE_UPLINK_SR: Int = 16000
    const val VOICE_UPLINK_CH: Int = 1
    const val VOICE_DOWNLINK_SR: Int = 44100
    const val VOICE_DOWNLINK_CH: Int = 2
    const val VOICE_RX_BUFFER_MAX: Int = 1048576  // 下行重组缓冲上限 1MB

    // ================== AI 对话流式语音 0x0C01/0x0C02 (v1.6) ==================
    const val VS_MAGIC0: Int = 86   // 'V'
    const val VS_MAGIC1: Int = 83   // 'S', 与旧 VA(0x41) 区分
    const val VS_HDR_SIZE: Int = 16
    const val VS_FLAG_FIRST: Int = 1   // bit0 本句首帧
    const val VS_FLAG_LAST: Int = 2   // bit1 本句末帧
    const val VS_SAMPLE_RATE: Int = 16000
    const val VS_CHANNELS: Int = 1
    const val VS_CODEC_PCM16: Int = 0
    const val VS_MAX_PAYLOAD: Int = 493   // MTU 512 - 3B ATT - 16B VS 头
    const val AI_TURN_MAX_MS: Long = 30000L
    const val AI_TURN_MAX_BYTES: Int = 983040

    // ================== AI 会话 0x0C03 ai_ctrl / 0x0C04 ai_state (v1.6) ==================
    const val AI_MSG_HDR_SIZE: Int = 2   // [type 1B][len 1B]
    const val AI_PAYLOAD_MAX: Int = 238
    const val AI_CTRL_SESSION_ACK: Int = 1
    const val AI_CTRL_STATE: Int = 2
    const val AI_CTRL_TTS_BEGIN: Int = 3
    const val AI_CTRL_TTS_END: Int = 4
    const val AI_CTRL_INTERRUPT: Int = 5
    const val AI_CTRL_SESSION_END: Int = 6
    const val AI_CTRL_ERROR: Int = 7
    const val AI_STATE_SESSION_BEGIN: Int = 135
    const val AI_STATE_SESSION_END: Int = 136
    const val AI_STATE_SPEECH_START: Int = 137
    const val AI_STATE_SPEECH_END: Int = 138
    const val AI_STATE_MODE_CHANGED: Int = 139
    const val AI_STATE_BARGE_IN: Int = 140
    const val AI_STATE_ERROR: Int = 141
    const val AI_STATE_TTS_DONE: Int = 142
    const val AI_MODE_REALTIME: Int = 0
    const val AI_MODE_PTT: Int = 1
    const val AI_PHASE_LISTEN: Int = 0
    const val AI_PHASE_THINK: Int = 1
    const val AI_PHASE_SPEAK: Int = 2
    const val AI_PHASE_ERROR: Int = 3
    const val AI_ACK_OK: Int = 0
    const val AI_ACK_UNSUPPORTED: Int = 1
    const val AI_ACK_BUSY: Int = 2
    const val AI_ACK_MTU_TOO_SMALL: Int = 3
    const val AI_SESSION_END_USER_EXIT: Int = 0
    const val AI_SESSION_END_DISCONNECT: Int = 1
    const val AI_SESSION_END_ERROR: Int = 2
    const val AI_SPEECH_END_VAD: Int = 0
    const val AI_SPEECH_END_PTT_RELEASE: Int = 1
    const val AI_SPEECH_END_MAX_DURATION: Int = 2
    const val AI_SPEECH_END_ABORTED: Int = 3
    const val AI_TTS_END_OK: Int = 0
    const val AI_TTS_END_INTERRUPTED: Int = 1
    const val AI_TTS_END_FAILED: Int = 2
    const val AI_TTS_END_TIMEOUT: Int = 3
    const val AI_BARGE_KEY: Int = 0
    const val AI_BARGE_TOUCH: Int = 1
    const val AI_ERR_NONE: Int = 0
    const val AI_ERR_MIC_FAIL: Int = 1
    const val AI_ERR_ASR_FAIL: Int = 2
    const val AI_ERR_LLM_FAIL: Int = 3
    const val AI_ERR_TTS_FAIL: Int = 4
    const val AI_ERR_TIMEOUT: Int = 5
    const val AI_ERR_STREAM_LOSS: Int = 6
    const val AI_ERR_BAD_FRAME: Int = 7
    const val AI_ERR_NO_SPEECH: Int = 8
    const val AI_ERR_BUSY: Int = 9
    const val AI_ERR_UNSUPPORTED: Int = 10
    const val AI_THINK_TIMEOUT_MS: Long = 20000L
    const val AI_SPEAK_STALL_MS: Long = 1500L
    const val AI_CAPTURE_TAIL_MS: Long = 2000L

    // ================== 媒体控制 ==================
    const val MEDIA_CMD_PLAY: Int = 242
    const val MEDIA_CMD_PLAY_AUDIO: Int = 243  // 播放 SD 卡 WAV 音频
    const val MEDIA_CMD_STOP: Int = 254
    const val MEDIA_CTRL_SIZE: Int = 23

    // ================== NFC 编辑错误码 0x1200 ==================
    const val NFCEDIT_ERR_OK: Int = 0
    const val NFCEDIT_ERR_PATH: Int = 1  // 文件不在白名单
    const val NFCEDIT_ERR_TOO_BIG: Int = 2  // 内容超 64KB
    const val NFCEDIT_ERR_SD: Int = 3  // SD 打开/写入失败
    const val NFCEDIT_ERR_RELOAD: Int = 4  // 写入后规则热重载失败
    const val NFCEDIT_ERR_FRAME: Int = 5  // 帧格式非法
    const val NFCEDIT_ERR_BUSY: Int = 6  // 上一次文件任务未完成
    const val NFCEDIT_ERR_TIMEOUT: Int = 7  // 分片会话整帧超时
    const val NFCEDIT_ERR_SEQ: Int = 8  // 分片乱序/丢片/重复
    const val NFCEDIT_ERR_NO_SESSION: Int = 9  // 无重组会话却收到 seq>0
    const val NFCEDIT_ERR_VER: Int = 10  // 分片版本不支持
    const val NFCEDIT_ERR_OVERFLOW: Int = 11  // 总长/累计长度越界
    const val NFCEDIT_ERR_NO_RULE: Int = 12  // 未命中任何规则
    const val NFCEDIT_ERR_BAD_UID: Int = 13  // uid_hex 格式非法
    const val NFCEDIT_ERR_TAG: Int = 14  // 写卡内唯一 ID 失败(卡不在场/不可写)

    // ================== NFC 0x1202 分片写入 v1 (v1.4) ==================
    const val NFC_CHUNK_MAGIC0: Int = 66   // 'B'
    const val NFC_CHUNK_MAGIC1: Int = 49   // '1'
    const val NFC_CHUNK_VER: Int = 1
    const val NFC_CHUNK_HDR_SIZE: Int = 14
    const val NFC_CHUNK_FLAG_LAST: Int = 1   // bit0 末片
    const val NFC_CHUNK_FLAG_ABORT: Int = 2   // bit1 APP 主动放弃
    const val NFC_CHUNK_MAX_TOTAL: Int = 65604
    const val NFC_CHUNK_TIMEOUT_MS: Long = 10000L
    const val BLE_CAP_NFC_CHUNK: Int = 1   // dev_info JSON 'ble_caps' bit0

    // ================== NFC 0x1204 按 UID 执行规则 (v1.5) ==================
    const val NFC_EXEC_UID_MAX: Int = 20   // 单个 UID 十六进制长度上限
    const val NFC_EXEC_SEP: Char = '+'   // COMBO 双 UID 分隔符
    const val NFC_EXEC_PAYLOAD_MAX: Int = 41   // 写入值总长上限

    // ================== WiFi 配置 ==================
    const val WIFI_SSID_MAX: Int = 32
    const val WIFI_PWD_MAX: Int = 64
    const val WIFI_CFG_MAX: Int = 99

    // ================== 时间同步 ==================
    const val TIME_SYNC_MIN_TS: Long = 1577836800L
    const val TIME_SYNC_MAX_TS: Long = 4102444800L

    // ================== 设备配置 0x1400 ==================
    const val CONFIG_CMD_BRIGHTNESS_SET: Int = 1
    const val CONFIG_CMD_ROTATION_SET: Int = 2
    const val CONFIG_CMD_THEME_SET: Int = 3
    const val CONFIG_CMD_REFRESH_SET: Int = 4
    const val CONFIG_CMD_POWER_OFF: Int = 5
    const val CONFIG_CMD_REBOOT: Int = 6
    const val CONFIG_CMD_BEEP: Int = 7
    const val CONFIG_CMD_READ_FW_VERSION: Int = 8
    const val CONFIG_CMD_VOLUME_SET: Int = 9
    const val CONFIG_CMD_BACKLIGHT_SET: Int = 10
    const val CONFIG_CMD_TIME_FORMAT_SET: Int = 11
    const val CONFIG_CMD_SLEEP_TIMEOUT_SET: Int = 12
    const val CONFIG_HEADER_SIZE: Int = 2
    const val CONFIG_PAYLOAD_MAX: Int = 58
    const val CONFIG_MAX_SIZE: Int = 64

    // ================== 通知类别 ==================
    const val NOTIFY_CAT_WECHAT  : Int = 1
    const val NOTIFY_CAT_QQ      : Int = 2
    const val NOTIFY_CAT_CALL    : Int = 3
    const val NOTIFY_CAT_SMS     : Int = 4
    const val NOTIFY_CAT_SYSTEM  : Int = 5
    const val NOTIFY_CAT_CALENDAR: Int = 6
    const val NOTIFY_CAT_DINGTALK: Int = 7
    const val NOTIFY_CAT_OTHER   : Int = 99
}
