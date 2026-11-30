package com.btdetails.badge

import java.util.UUID
import kotlin.math.min

/**
 * BLE 协议常量与帧构建（v1.2 扩展版）
 *
 * 与固件 program/main/ble/ble.c 严格匹配。
 * 常量单一真源: tools/ble_protocol.json -> [BleProtocolGen] (自动生成)，
 * 本对象保留: ① 历史命名别名(向后兼容 BleService 等调用点) ② 帧构建逻辑
 * ③ APP 本地策略常量(运行时 MTU 相关)。
 *
 * v1.2 新增：
 *  - 设备配置协议（亮度/旋转/主题色/刷新模式）
 *  - 扩展 NotifyCategory（来电/微信/QQ/钉钉/日历/系统）
 *  - CRC32 工具、分包序号+CRC 组合帧
 *
 * 注：v1.2 移除了电量读取功能（吧唧硬件不支持）
 * 注：OTA 固件升级已于 2026-11-04 整体下线（仅保留 USB 烧录），相关常量与帧构建已删除。
 */
object BleProtocol {

    /** 设备 BLE 广播名称 */
    val DEVICE_NAME = BleProtocolGen.DEVICE_NAME

    /**
     * 协议版本（**仅用于 UI 展示**，不参与任何帧结构）。
     * 真源是 `BleProtocolGen` 头注释与固件 `program/main/ble/include/ble_protocol.h`
     * 的同步关系；升级协议时两处一并更新。
     */
    const val VERSION: String = "1.7"

    // ================== 服务/特征 UUID (真源: BleProtocolGen) ==================
    /** 图片传输服务 UUID (16-bit 0x0B00) */
    val SERVICE_IMAGE: UUID = BleProtocolGen.SERVICE_IMAGE
    val CHAR_IMAGE_WRITE: UUID = BleProtocolGen.CHAR_IMAGE_WRITE   // 写：头包 + 数据包
    val CHAR_IMAGE_EDIT:  UUID = BleProtocolGen.CHAR_IMAGE_EDIT    // 写：切换 / 删除

    /** 语音对话服务 UUID (0x0C00) */
    val SERVICE_VOICE: UUID = BleProtocolGen.SERVICE_VOICE
    val CHAR_VOICE_TX: UUID = BleProtocolGen.CHAR_VOICE_TX   // Notify 设备→手机 16k 单声道
    val CHAR_VOICE_RX: UUID = BleProtocolGen.CHAR_VOICE_RX   // Write  手机→设备 44.1k 立体声
    /** v1.6 AI 会话控制 APP→设备 (Write 有响应) */
    val CHAR_VOICE_AI_CTRL: UUID = BleProtocolGen.CHAR_VOICE_AI_CTRL
    /** v1.6 AI 会话语义状态 设备→APP (Notify) */
    val CHAR_VOICE_AI_STATE: UUID = BleProtocolGen.CHAR_VOICE_AI_STATE
    val DESC_CCC: UUID = BleProtocolGen.DESC_CCC             // CCC 描述符

    /** 媒体控制服务 UUID (0x0D00) */
    val SERVICE_MEDIA: UUID = BleProtocolGen.SERVICE_MEDIA
    val CHAR_MEDIA_CTRL: UUID = BleProtocolGen.CHAR_MEDIA_CTRL  // 写：播放 / 停止

    /** WiFi 配置服务 UUID (0x0E00) — 固件未实现时 APP 侧空实现降级 */
    val SERVICE_WIFI_CFG:   UUID = BleProtocolGen.SERVICE_WIFICFG
    val CHAR_WIFI_CFG_WRITE: UUID = BleProtocolGen.CHAR_WIFICFG_WRITE

    /** 时间同步服务 UUID (0x0F00) */
    val SERVICE_TIME_SYNC:     UUID = BleProtocolGen.SERVICE_TIMESYNC
    val CHAR_TIME_SYNC_WRITE:  UUID = BleProtocolGen.CHAR_TIMESYNC_WRITE

    /** 设备信息服务 UUID (0x1000) */
    val SERVICE_DEV_INFO:    UUID = BleProtocolGen.SERVICE_DEVINFO
    val CHAR_DEV_INFO_READ:  UUID = BleProtocolGen.CHAR_DEVINFO_READ

    /** 手机消息通知推送服务 UUID (0x1100) — Phase 2 预留 */
    val SERVICE_NOTIFY:    UUID = BleProtocolGen.SERVICE_NOTIFY
    val CHAR_NOTIFY_TEXT:  UUID = BleProtocolGen.CHAR_NOTIFY_TEXT   // Write: UTF-8 摘要
    val CHAR_NOTIFY_CAT:   UUID = BleProtocolGen.CHAR_NOTIFY_CAT    // Write: 分类 1B
    val CHAR_NOTIFY_ACK:   UUID = BleProtocolGen.CHAR_NOTIFY_ACK    // Notify: 显示完成

    /** NFC 映射编辑服务 UUID (0x1200) — Phase 2 预留 */
    val SERVICE_NFC_EDIT:   UUID = BleProtocolGen.SERVICE_NFCEDIT
    val CHAR_FILE_READ:     UUID = BleProtocolGen.CHAR_NFCEDIT_FILE_READ
    val CHAR_FILE_WRITE:    UUID = BleProtocolGen.CHAR_NFCEDIT_FILE_WRITE
    val CHAR_CAPTURE_UID:   UUID = BleProtocolGen.CHAR_NFCEDIT_CAPTURE_UID
    /** v1.5: 按 UID 执行规则（写入纯 ASCII UID / UID1+UID2） */
    val CHAR_EXEC_UID:      UUID = BleProtocolGen.CHAR_NFCEDIT_EXEC_UID

    // OTA 固件升级已于 2026-11-04 整体下线（仅保留 USB 烧录），服务与特征定义已删除。

    /** 设备配置服务 UUID (0x1400) — v1.2 新增 */
    val SERVICE_CONFIG:      UUID = BleProtocolGen.SERVICE_CONFIG
    val CHAR_CONFIG_WRITE:   UUID = BleProtocolGen.CHAR_CONFIG_WRITE // Write: 配置数据包

    /** 16-bit → 128-bit UUID 扩展与还原 (历史命名, 实现见 BleProtocolGen) */
    fun shortOf(uuid: UUID): Int = BleProtocolGen.shortOf(uuid)

    // ================== 图传常量 + 防御性阈值 ==================
    // 类型字节/包长/上限真源: BleProtocolGen (ble_protocol.json)
    val TYPE_IMAGE_HEADER: Int = BleProtocolGen.IMG_TYPE_HEADER
    val TYPE_EDIT_SWITCH:   Int = BleProtocolGen.IMG_TYPE_SWITCH
    val TYPE_EDIT_DELETE:   Int = BleProtocolGen.IMG_TYPE_DELETE

    // ================== v1.7 设备文件: 列表 / 读取 / 删除 ==================
    const val IMG_TYPE_LIST: Int = BleProtocolGen.IMG_TYPE_LIST
    const val IMG_TYPE_READ: Int = BleProtocolGen.IMG_TYPE_READ
    const val IMG_TYPE_READ_ACK: Int = BleProtocolGen.IMG_TYPE_READ_ACK
    const val IMG_TYPE_DELETE: Int = BleProtocolGen.IMG_TYPE_DELETE
    const val IMG_EDIT_NAME_MAX: Int = BleProtocolGen.IMG_EDIT_NAME_MAX
    const val IMG_READ_OVERHEAD: Int = BleProtocolGen.IMG_READ_OVERHEAD
    const val IMG_READ_CHUNK_MAX: Int = BleProtocolGen.IMG_READ_CHUNK_MAX
    const val IMG_READ_FLAG_LAST: Int = BleProtocolGen.IMG_READ_FLAG_LAST
    const val IMG_READ_ERR_FLAG: Int = BleProtocolGen.IMG_READ_ERR_FLAG
    const val IMG_READ_ERR_NOT_FOUND: Int = BleProtocolGen.IMG_READ_ERR_NOT_FOUND
    const val IMG_READ_ERR_OPEN: Int = BleProtocolGen.IMG_READ_ERR_OPEN
    const val IMG_READ_ERR_TOO_BIG: Int = BleProtocolGen.IMG_READ_ERR_TOO_BIG
    const val IMG_READ_ERR_SD: Int = BleProtocolGen.IMG_READ_ERR_SD
    const val IMG_READ_ACK_OK: Int = BleProtocolGen.IMG_READ_ACK_OK
    const val IMG_READ_ACK_CRC: Int = BleProtocolGen.IMG_READ_ACK_CRC
    const val IMG_READ_ACK_ABORT: Int = BleProtocolGen.IMG_READ_ACK_ABORT
    const val IMG_DEL_OK: Int = BleProtocolGen.IMG_DEL_OK
    const val IMG_DEL_NOT_FOUND: Int = BleProtocolGen.IMG_DEL_NOT_FOUND
    const val IMG_DEL_BUSY: Int = BleProtocolGen.IMG_DEL_BUSY
    const val IMG_DEL_FAILED: Int = BleProtocolGen.IMG_DEL_FAILED
    const val IMG_DEL_IS_DIR: Int = BleProtocolGen.IMG_DEL_IS_DIR
    /** CRC 校验尾包首字节魔数（固件按 [0xFC][0xFC][crc32 4B LE] 识别，避免与 seq=0xFC 的数据包混淆） */
    val TYPE_IMAGE_CRC: Int = BleProtocolGen.IMG_TYPE_CRC

    /**
     * 文件名最大长度。
     * 固件头包文件名字段为 22B+NUL（ble.c: memcpy 22 后 filename[22]='\0'），编辑包为 23B+NUL；
     * 为保证"头包声明的文件名"与"编辑包引用的文件名"完全一致，统一按 22 字符截断。
     */
    const val FILENAME_MAX: Int = BleProtocolGen.IMG_FILENAME_MAX

    /** 图片大小上限 5MB，超过时 APP 侧直接拒绝不入队（防止固件 firstMeg.len 超大导致 malloc 耗尽） */
    const val MAX_IMAGE_SIZE: Int = BleProtocolGen.IMG_MAX_SIZE
    /** 最小图片字节数（至少1字节有效JPEG）—— APP 本地策略，非协议常量 */
    const val MIN_IMAGE_SIZE: Int = 4

    /** 数据包 payload 最大值(MTU 247-3ATT-2协议=242)；实际用运行时协商值计算 —— APP 本地策略 */
    const val MAX_PAYLOAD_DEFAULT: Int = 242
    val HEADER_SIZE: Int = BleProtocolGen.IMG_HDR_SIZE         // 头包总长
    val EDIT_PACKET_SIZE: Int = BleProtocolGen.IMG_EDIT_SIZE   // 切图/删除包总长
    val MEDIA_CTRL_SIZE: Int = BleProtocolGen.MEDIA_CTRL_SIZE

    // ================== 语音协议 ==================
    val VOICE_MAGIC: Int = BleProtocolGen.VOICE_MAGIC  // 'V'(0x56) 'A'(0x41) 小端
    val VOICE_HDR_SIZE: Int = BleProtocolGen.VOICE_HDR_SIZE
    val VOICE_UPLINK_SR: Int = BleProtocolGen.VOICE_UPLINK_SR
    val VOICE_UPLINK_CH: Int = BleProtocolGen.VOICE_UPLINK_CH
    val VOICE_DOWNLINK_SR: Int = BleProtocolGen.VOICE_DOWNLINK_SR
    val VOICE_DOWNLINK_CH: Int = BleProtocolGen.VOICE_DOWNLINK_CH
    /** 下行单帧 PCM 最大值(MTU-3-10)，实际由运行时 MTU 动态计算 —— APP 本地策略 */
    const val VOICE_MAX_PCM_DEFAULT: Int = 234
    /** 下行重组缓冲上限 1MB（与固件下行 1MB 上限匹配，防 OOM） */
    const val VOICE_RX_BUFFER_MAX: Int = BleProtocolGen.VOICE_RX_BUFFER_MAX

    // ================== AI 对话流式语音 (v1.6) ==================
    /* 16B VS 头: [magic 'VS' 2B][session_id u32 LE][seq u16 LE][flags 1B]
     *            [payload_len u16 LE][sr u16 LE][ch 1B][codec 1B][rsv 1B] + PCM
     * 上行 0x0C01 notify(设备麦克风→APP) / 下行 0x0C02 write(APP TTS→设备喇叭)。
     * 与旧 VA 头并存, 按 magic 第二位区分; 不再预给 total_len。 */
    val VS_MAGIC0: Int = BleProtocolGen.VS_MAGIC0
    val VS_MAGIC1: Int = BleProtocolGen.VS_MAGIC1
    val VS_HDR_SIZE: Int = BleProtocolGen.VS_HDR_SIZE
    val VS_FLAG_FIRST: Int = BleProtocolGen.VS_FLAG_FIRST
    val VS_FLAG_LAST: Int = BleProtocolGen.VS_FLAG_LAST
    val VS_SAMPLE_RATE: Int = BleProtocolGen.VS_SAMPLE_RATE
    val VS_CHANNELS: Int = BleProtocolGen.VS_CHANNELS
    val VS_CODEC_PCM16: Int = BleProtocolGen.VS_CODEC_PCM16
    /** MTU 512 时单帧最大 PCM 字节数；运行时按协商 MTU 收窄 */
    val VS_MAX_PAYLOAD: Int = BleProtocolGen.VS_MAX_PAYLOAD
    /** 单句上限 30s / 960KB，超限整句作废 */
    val AI_TURN_MAX_MS: Long = BleProtocolGen.AI_TURN_MAX_MS
    val AI_TURN_MAX_BYTES: Int = BleProtocolGen.AI_TURN_MAX_BYTES

    // ================== AI 会话 0x0C03/0x0C04 (v1.6) ==================
    val AI_MSG_HDR_SIZE: Int = BleProtocolGen.AI_MSG_HDR_SIZE
    val AI_PAYLOAD_MAX: Int = BleProtocolGen.AI_PAYLOAD_MAX

    object AiCtrlType {
        val SESSION_ACK: Int = BleProtocolGen.AI_CTRL_SESSION_ACK
        val STATE: Int = BleProtocolGen.AI_CTRL_STATE
        val TTS_BEGIN: Int = BleProtocolGen.AI_CTRL_TTS_BEGIN
        val TTS_END: Int = BleProtocolGen.AI_CTRL_TTS_END
        val INTERRUPT: Int = BleProtocolGen.AI_CTRL_INTERRUPT
        val SESSION_END: Int = BleProtocolGen.AI_CTRL_SESSION_END
        val ERROR: Int = BleProtocolGen.AI_CTRL_ERROR
    }

    object AiStateType {
        val SESSION_BEGIN: Int = BleProtocolGen.AI_STATE_SESSION_BEGIN
        val SESSION_END: Int = BleProtocolGen.AI_STATE_SESSION_END
        val SPEECH_START: Int = BleProtocolGen.AI_STATE_SPEECH_START
        val SPEECH_END: Int = BleProtocolGen.AI_STATE_SPEECH_END
        val MODE_CHANGED: Int = BleProtocolGen.AI_STATE_MODE_CHANGED
        val BARGE_IN: Int = BleProtocolGen.AI_STATE_BARGE_IN
        val ERROR: Int = BleProtocolGen.AI_STATE_ERROR
        val TTS_DONE: Int = BleProtocolGen.AI_STATE_TTS_DONE
    }

    object AiPhase {
        val LISTEN: Int = BleProtocolGen.AI_PHASE_LISTEN
        val THINK: Int = BleProtocolGen.AI_PHASE_THINK
        val SPEAK: Int = BleProtocolGen.AI_PHASE_SPEAK
        val ERROR: Int = BleProtocolGen.AI_PHASE_ERROR
    }

    object AiErr {
        val NONE: Int = BleProtocolGen.AI_ERR_NONE
        val MIC_FAIL: Int = BleProtocolGen.AI_ERR_MIC_FAIL
        val ASR_FAIL: Int = BleProtocolGen.AI_ERR_ASR_FAIL
        val LLM_FAIL: Int = BleProtocolGen.AI_ERR_LLM_FAIL
        val TTS_FAIL: Int = BleProtocolGen.AI_ERR_TTS_FAIL
        val TIMEOUT: Int = BleProtocolGen.AI_ERR_TIMEOUT
        val STREAM_LOSS: Int = BleProtocolGen.AI_ERR_STREAM_LOSS
        val BAD_FRAME: Int = BleProtocolGen.AI_ERR_BAD_FRAME
        val NO_SPEECH: Int = BleProtocolGen.AI_ERR_NO_SPEECH
        val BUSY: Int = BleProtocolGen.AI_ERR_BUSY
        val UNSUPPORTED: Int = BleProtocolGen.AI_ERR_UNSUPPORTED
    }

    /** APP 侧错误码 → 用户可读文案（日志/提示用，不进协议） */
    fun aiErrorText(code: Int): String = when (code) {
        AiErr.MIC_FAIL -> "设备麦克风异常"
        AiErr.ASR_FAIL -> "语音识别失败"
        AiErr.LLM_FAIL -> "模型回复失败"
        AiErr.TTS_FAIL -> "语音合成失败"
        AiErr.TIMEOUT -> "响应超时"
        AiErr.STREAM_LOSS -> "语音数据丢帧"
        AiErr.BAD_FRAME -> "语音帧格式非法"
        AiErr.NO_SPEECH -> "没有听清"
        AiErr.BUSY -> "设备忙"
        AiErr.UNSUPPORTED -> "设备/APP 版本不支持"
        else -> "未知错误($code)"
    }

    // ================== 媒体控制 ==================
    val MEDIA_CMD_PLAY: Int = BleProtocolGen.MEDIA_CMD_PLAY
    val MEDIA_CMD_PLAY_AUDIO: Int = BleProtocolGen.MEDIA_CMD_PLAY_AUDIO
    val MEDIA_CMD_STOP: Int = BleProtocolGen.MEDIA_CMD_STOP

    // ================== 设备配置协议 (v1.2 新增) ==================
    /** 配置数据包类型 */
    object ConfigCmd {
        val BRIGHTNESS_SET: Int = BleProtocolGen.CONFIG_CMD_BRIGHTNESS_SET  // 亮度设置 [0..100]
        val ROTATION_SET: Int = BleProtocolGen.CONFIG_CMD_ROTATION_SET      // 旋转 [0=0°, 1=90°, 2=180°, 3=270°]
        val THEME_SET: Int = BleProtocolGen.CONFIG_CMD_THEME_SET            // 主题色 [R, G, B]
        val REFRESH_SET: Int = BleProtocolGen.CONFIG_CMD_REFRESH_SET        // 刷新模式 [0=全屏, 1=局刷]
        val POWER_OFF: Int = BleProtocolGen.CONFIG_CMD_POWER_OFF            // 关机
        val REBOOT: Int = BleProtocolGen.CONFIG_CMD_REBOOT                  // 重启
        val BEEP: Int = BleProtocolGen.CONFIG_CMD_BEEP                      // 蜂鸣 [ms]
        val READ_FW_VERSION: Int = BleProtocolGen.CONFIG_CMD_READ_FW_VERSION // 读取固件版本（Notify 回传）
        val VOLUME_SET: Int = BleProtocolGen.CONFIG_CMD_VOLUME_SET          // 提示音音量 [1B 0..100]
        val BACKLIGHT_SET: Int = BleProtocolGen.CONFIG_CMD_BACKLIGHT_SET    // 背光阈值 [dim_s 2B][off_s 2B][pct 1B]
        val TIME_FORMAT_SET: Int = BleProtocolGen.CONFIG_CMD_TIME_FORMAT_SET // 时间制式 [1B 0=12h 1=24h]
        val SLEEP_TIMEOUT_SET: Int = BleProtocolGen.CONFIG_CMD_SLEEP_TIMEOUT_SET // 深睡超时 [min 2B LE]
    }
    /** 配置包最小 3B: [cmd:1B][len:1B][payload...][crc32 4B LE] */
    val CONFIG_HEADER_SIZE: Int = BleProtocolGen.CONFIG_HEADER_SIZE
    val CONFIG_PAYLOAD_MAX: Int = BleProtocolGen.CONFIG_PAYLOAD_MAX
    val CONFIG_MAX_SIZE: Int = BleProtocolGen.CONFIG_MAX_SIZE

    // OTA 固件升级已于 2026-11-04 整体下线（仅保留 USB 烧录），协议常量已删除。

    // ================== 通知类别 (v1.2 扩展) ==================
    enum class NotifyCategory(val code: Int) {
        WeChat(BleProtocolGen.NOTIFY_CAT_WECHAT), QQ(BleProtocolGen.NOTIFY_CAT_QQ),
        Call(BleProtocolGen.NOTIFY_CAT_CALL), Sms(BleProtocolGen.NOTIFY_CAT_SMS),
        System(BleProtocolGen.NOTIFY_CAT_SYSTEM), Calendar(BleProtocolGen.NOTIFY_CAT_CALENDAR),
        DingTalk(BleProtocolGen.NOTIFY_CAT_DINGTALK), Other(BleProtocolGen.NOTIFY_CAT_OTHER)
    }

    // ================== CRC32 ==================
    /** 标准 CRC32 (IEEE 802.3) 表驱动实现 */
    object Crc32 {
        private val table = IntArray(256) { i ->
            var c = i
            repeat(8) {
                c = if (c and 1 != 0) (c ushr 1) xor 0xEDB88320.toInt() else c ushr 1
            }
            c
        }

        fun calc(data: ByteArray, offset: Int = 0, len: Int = data.size): Int {
            var c = 0xFFFFFFFF.toInt()
            for (i in offset until offset + len) {
                c = table[(c xor data[i].toInt()) and 0xFF] xor (c ushr 8)
            }
            return c xor 0xFFFFFFFF.toInt()
        }

        /** 把 CRC32 以小端 4 字节写入 buf */
        fun writeLe(crc: Int, buf: ByteArray, offset: Int) {
            buf[offset] = (crc and 0xFF).toByte()
            buf[offset + 1] = ((crc shr 8) and 0xFF).toByte()
            buf[offset + 2] = ((crc shr 16) and 0xFF).toByte()
            buf[offset + 3] = ((crc shr 24) and 0xFF).toByte()
        }
    }

    // ================== 帧构建函数 ==================

    /**
     * 构建语音帧
     * [VA][total_len 4B LE][codec 1B][sr 2B LE][ch 1B] + PCM
     * @param totalPcmLen 整段 PCM 字节数（不含 10B 头）。与固件 ble.h voice_hdr_t 语义一致；
     *   分片推流时首包必须声明整段长度，固件按累计 PCM 字节数判定重组完成
     */
    fun buildVoiceFrame(
        pcm: ByteArray,
        sampleRate: Int,
        channels: Int,
        codec: Int = 0,
        totalPcmLen: Int = pcm.size
    ): ByteArray {
        val frame = ByteArray(VOICE_HDR_SIZE + pcm.size)
        frame[0] = 0x56 // 'V'
        frame[1] = 0x41 // 'A'
        val totalLen = totalPcmLen
        frame[2] = (totalLen and 0xFF).toByte()
        frame[3] = ((totalLen shr 8) and 0xFF).toByte()
        frame[4] = ((totalLen shr 16) and 0xFF).toByte()
        frame[5] = ((totalLen shr 24) and 0xFF).toByte()
        frame[6] = codec.toByte()
        frame[7] = (sampleRate and 0xFF).toByte()
        frame[8] = ((sampleRate shr 8) and 0xFF).toByte()
        frame[9] = channels.toByte()
        System.arraycopy(pcm, 0, frame, VOICE_HDR_SIZE, pcm.size)
        return frame
    }

    // ================== AI 流式语音帧 (v1.6) ==================

    /** 解析后的 16B VS 头（纯数据，不含 PCM） */
    data class VoiceStreamHeader(
        val sessionId: Int,
        val seq: Int,
        val flags: Int,
        val payloadLen: Int,
        val sampleRate: Int,
        val channels: Int,
        val codec: Int
    ) {
        val isFirst: Boolean get() = flags and BleProtocolGen.VS_FLAG_FIRST != 0
        val isLast: Boolean get() = flags and BleProtocolGen.VS_FLAG_LAST != 0
    }

    /**
     * 构建 VS 流式语音帧。
     * @param sessionId 会话号（设备下发，原样回传）
     * @param seq 本句内从 0 递增的序号
     * @param first/last 本句首帧/末帧标记
     * @throws IllegalArgumentException PCM 超过单帧上限或字节数为奇数（PCM16 单声道）
     */
    fun buildVoiceStreamFrame(
        sessionId: Int,
        seq: Int,
        pcm: ByteArray,
        first: Boolean,
        last: Boolean,
        sampleRate: Int = VS_SAMPLE_RATE,
        channels: Int = VS_CHANNELS,
        codec: Int = VS_CODEC_PCM16
    ): ByteArray {
        require(pcm.size <= VS_MAX_PAYLOAD) { "PCM ${pcm.size}B 超过单帧上限 $VS_MAX_PAYLOAD" }
        require(pcm.size % 2 == 0) { "PCM16 单声道帧字节数必须为偶数: ${pcm.size}" }
        val frame = ByteArray(VS_HDR_SIZE + pcm.size)
        frame[0] = VS_MAGIC0.toByte()          // 'V'
        frame[1] = VS_MAGIC1.toByte()          // 'S'
        writeLe32(frame, 2, sessionId)
        writeLe16(frame, 6, seq and 0xFFFF)
        var flags = 0
        if (first) flags = flags or BleProtocolGen.VS_FLAG_FIRST
        if (last) flags = flags or BleProtocolGen.VS_FLAG_LAST
        frame[8] = flags.toByte()
        writeLe16(frame, 9, pcm.size)
        writeLe16(frame, 11, sampleRate)
        frame[13] = channels.toByte()
        frame[14] = codec.toByte()
        frame[15] = 0   // rsv
        pcm.copyInto(frame, destinationOffset = VS_HDR_SIZE)
        return frame
    }

    /**
     * 解析 VS 头并做结构校验。
     * @return 合法时返回头信息；magic/长度/采样率/声道/编解码任一不符返回 null（调用方按 BAD_FRAME 处理）
     */
    fun parseVoiceStreamHeader(data: ByteArray): VoiceStreamHeader? {
        if (data.size < VS_HDR_SIZE) return null
        if ((data[0].toInt() and 0xFF) != VS_MAGIC0) return null
        if ((data[1].toInt() and 0xFF) != VS_MAGIC1) return null
        val sessionId = readLe32(data, 2)
        val seq = readLe16(data, 6)
        val flags = data[8].toInt() and 0xFF
        val payloadLen = readLe16(data, 9)
        val sr = readLe16(data, 11)
        val ch = data[13].toInt() and 0xFF
        val codec = data[14].toInt() and 0xFF
        if (payloadLen != data.size - VS_HDR_SIZE) return null
        if (sr != VS_SAMPLE_RATE || ch != VS_CHANNELS || codec != VS_CODEC_PCM16) return null
        if (payloadLen % 2 != 0) return null
        return VoiceStreamHeader(sessionId, seq, flags, payloadLen, sr, ch, codec)
    }

    /** 是否是 VS 帧（供 BleService 分流旧 VA / 新 AI 链路） */
    fun isVoiceStreamFrame(data: ByteArray): Boolean =
        data.size >= VS_HDR_SIZE &&
            (data[0].toInt() and 0xFF) == VS_MAGIC0 &&
            (data[1].toInt() and 0xFF) == VS_MAGIC1

    // ================== AI 会话消息 0x0C03/0x0C04 (v1.6) ==================

    /** 解析后的 0x0C04 消息：type + 原始 payload */
    data class AiStateMessage(val type: Int, val payload: ByteArray)

    /** 结构校验 0x0C04 消息：[type 1B][len 1B][payload]；非法返回 null */
    fun parseAiStateMessage(data: ByteArray): AiStateMessage? {
        if (data.size < AI_MSG_HDR_SIZE) return null
        val len = data[1].toInt() and 0xFF
        if (len > AI_PAYLOAD_MAX) return null
        if (data.size != AI_MSG_HDR_SIZE + len) return null
        return AiStateMessage(data[0].toInt() and 0xFF, data.copyOfRange(AI_MSG_HDR_SIZE, data.size))
    }

    /** 构建 0x0C03 控制消息：[type 1B][len 1B][payload] */
    fun buildAiCtrlFrame(type: Int, payload: ByteArray): ByteArray {
        require(payload.size <= AI_PAYLOAD_MAX) {
            "AI 控制负载 ${payload.size}B 超过上限 $AI_PAYLOAD_MAX"
        }
        val frame = ByteArray(AI_MSG_HDR_SIZE + payload.size)
        frame[0] = type.toByte()
        frame[1] = payload.size.toByte()
        payload.copyInto(frame, destinationOffset = AI_MSG_HDR_SIZE)
        return frame
    }

    fun buildAiCtrlSessionAck(sessionId: Int, ok: Boolean, reason: Int): ByteArray =
        buildAiCtrlFrame(AiCtrlType.SESSION_ACK, ByteArray(6).also {
            writeLe32(it, 0, sessionId)
            it[4] = if (ok) BleProtocolGen.AI_ACK_OK.toByte() else reason.toByte()
            it[5] = reason.toByte()
        })

    fun buildAiCtrlState(sessionId: Int, turnId: Int, phase: Int, code: Int): ByteArray =
        buildAiCtrlFrame(AiCtrlType.STATE, ByteArray(8).also {
            writeLe32(it, 0, sessionId)
            writeLe16(it, 4, turnId)
            it[6] = phase.toByte()
            it[7] = code.toByte()
        })

    fun buildAiCtrlTtsBegin(sessionId: Int, turnId: Int): ByteArray =
        buildAiCtrlFrame(AiCtrlType.TTS_BEGIN, ByteArray(6).also {
            writeLe32(it, 0, sessionId)
            writeLe16(it, 4, turnId)
        })

    fun buildAiCtrlTtsEnd(sessionId: Int, turnId: Int, reason: Int): ByteArray =
        buildAiCtrlFrame(AiCtrlType.TTS_END, ByteArray(7).also {
            writeLe32(it, 0, sessionId)
            writeLe16(it, 4, turnId)
            it[6] = reason.toByte()
        })

    fun buildAiCtrlInterrupt(sessionId: Int, turnId: Int, reason: Int): ByteArray =
        buildAiCtrlFrame(AiCtrlType.INTERRUPT, ByteArray(7).also {
            writeLe32(it, 0, sessionId)
            writeLe16(it, 4, turnId)
            it[6] = reason.toByte()
        })

    fun buildAiCtrlSessionEnd(sessionId: Int, reason: Int): ByteArray =
        buildAiCtrlFrame(AiCtrlType.SESSION_END, ByteArray(5).also {
            writeLe32(it, 0, sessionId)
            it[4] = reason.toByte()
        })

    fun buildAiCtrlError(sessionId: Int, code: Int): ByteArray =
        buildAiCtrlFrame(AiCtrlType.ERROR, ByteArray(5).also {
            writeLe32(it, 0, sessionId)
            it[4] = code.toByte()
        })

    /** 0x0C04 payload 读取工具（controller 用，避免重复手写位运算） */
    fun aiMsgSessionId(m: AiStateMessage): Int = readLe32(m.payload, 0)
    fun aiMsgTurnId(m: AiStateMessage): Int = readLe16(m.payload, 4)
    /** SPEECH_END 的已收帧数（payload: sid u32, turn u16, frames u16, dur u16, reason u8） */
    fun aiMsgFrames(m: AiStateMessage): Int =
        if (m.payload.size >= 8) readLe16(m.payload, 6) else 0
    fun aiMsgMode(m: AiStateMessage): Int = m.payload[4].toInt() and 0xFF
    fun aiMsgVer(m: AiStateMessage): Int = m.payload[5].toInt() and 0xFF

    private fun writeLe16(buf: ByteArray, at: Int, v: Int) {
        buf[at] = (v and 0xFF).toByte()
        buf[at + 1] = ((v shr 8) and 0xFF).toByte()
    }

    private fun writeLe32(buf: ByteArray, at: Int, v: Int) {
        buf[at] = (v and 0xFF).toByte()
        buf[at + 1] = ((v shr 8) and 0xFF).toByte()
        buf[at + 2] = ((v shr 16) and 0xFF).toByte()
        buf[at + 3] = ((v shr 24) and 0xFF).toByte()
    }

    private fun readLe16(buf: ByteArray, at: Int): Int =
        (buf[at].toInt() and 0xFF) or ((buf[at + 1].toInt() and 0xFF) shl 8)

    private fun readLe32(buf: ByteArray, at: Int): Int =
        (buf[at].toInt() and 0xFF) or
            ((buf[at + 1].toInt() and 0xFF) shl 8) or
            ((buf[at + 2].toInt() and 0xFF) shl 16) or
            ((buf[at + 3].toInt() and 0xFF) shl 24)

    /**
     * 构建图片头包 [0xFD][filename 22B][len 3B BE] = 26B
     * 固件按 value[23]<<16 | value[24]<<8 | value[25] 解析长度（大端 3 字节），
     * 文件名字段 22 字节（固件读取后补 '\0'）
     * @throws IllegalArgumentException 长度越界时（防御固件 P0 C1）
     */
    fun buildHeader(filename: String, imageLen: Int): ByteArray {
        require(imageLen in MIN_IMAGE_SIZE..MAX_IMAGE_SIZE) {
            "图片长度非法: $imageLen (允许 $MIN_IMAGE_SIZE-$MAX_IMAGE_SIZE)"
        }
        val buf = ByteArray(HEADER_SIZE)
        buf[0] = TYPE_IMAGE_HEADER.toByte()
        val nameBytes = filename.toByteArray(Charsets.US_ASCII)
        val copyLen = min(nameBytes.size, FILENAME_MAX)
        System.arraycopy(nameBytes, 0, buf, 1, copyLen)
        buf[23] = ((imageLen shr 16) and 0xFF).toByte()
        buf[24] = ((imageLen shr 8) and 0xFF).toByte()
        buf[25] = (imageLen and 0xFF).toByte()
        return buf
    }

    /**
     * v1.3 头包 [0xFD][flags 1B][filename 22B][len 3B BE] = 27B
     * flags bit0 = RESUME_CAPABLE: 固件收到后建立断点续传会话, 按 SD 临时文件
     * 已有大小回 RESUME(offset) 通知, APP 从 offset 起以 seq=0 重新连续发送。
     * 旧版 26B 头包见 [buildHeader] (兼容保留)。
     */
    fun buildHeaderV13(filename: String, imageLen: Int): ByteArray {
        require(imageLen in MIN_IMAGE_SIZE..MAX_IMAGE_SIZE) {
            "图片长度非法: $imageLen (允许 $MIN_IMAGE_SIZE-$MAX_IMAGE_SIZE)"
        }
        val buf = ByteArray(BleProtocolGen.IMG_HDR_V13_SIZE)
        buf[0] = TYPE_IMAGE_HEADER.toByte()
        buf[1] = BleProtocolGen.IMG_HDR_FLAGS_RESUME.toByte()
        val nameBytes = filename.toByteArray(Charsets.US_ASCII)
        val copyLen = min(nameBytes.size, FILENAME_MAX)
        System.arraycopy(nameBytes, 0, buf, 2, copyLen)
        buf[24] = ((imageLen shr 16) and 0xFF).toByte()
        buf[25] = ((imageLen shr 8) and 0xFF).toByte()
        buf[26] = (imageLen and 0xFF).toByte()
        return buf
    }

    /** 构建图片数据包 [seq 1B][isEnd 1B][payload...] */
    fun buildDataPacket(
        seq: Int, isEnd: Boolean,
        payload: ByteArray, offset: Int, len: Int
    ): ByteArray {
        require(len >= 0 && offset >= 0 && offset + len <= payload.size)
        val buf = ByteArray(2 + len)
        buf[0] = (seq and 0xFF).toByte()
        buf[1] = if (isEnd) 1 else 0
        if (len > 0) System.arraycopy(payload, offset, buf, 2, len)
        return buf
    }

    /** 构建图片编辑包 [filename 23B][type 1B] = 24B */
    fun buildEditPacket(filename: String, type: Int): ByteArray {
        val buf = ByteArray(EDIT_PACKET_SIZE)
        val nameBytes = filename.toByteArray(Charsets.US_ASCII)
        val copyLen = min(nameBytes.size, FILENAME_MAX)
        System.arraycopy(nameBytes, 0, buf, 0, copyLen)
        buf[23] = type.toByte()
        return buf
    }

    /** 构建图传 CRC 校验尾包 [0xFC][0xFC][crc32 4B LE] = 6B */
    fun buildImageCrcTrailer(imageData: ByteArray): ByteArray {
        val buf = ByteArray(6)
        buf[0] = TYPE_IMAGE_CRC.toByte()
        buf[1] = TYPE_IMAGE_CRC.toByte()
        Crc32.writeLe(Crc32.calc(imageData), buf, 2)
        return buf
    }

    /** 图传结果 notify（固件 0x0B02 → APP）帧格式 [0xFC][status 1B] */
    object ImageResult {
        val MARKER: Int = BleProtocolGen.IMG_TYPE_CRC
        val OK: Int = BleProtocolGen.IMG_RES_OK            // 校验通过，已写入 SD 并切换显示
        val CRC_MISMATCH: Int = BleProtocolGen.IMG_RES_CRC_MISMATCH  // CRC32 不符（传输丢包/损坏）
        val WRITE_FAILED: Int = BleProtocolGen.IMG_RES_WRITE_FAILED  // SD 卡写入失败
        val INCOMPLETE: Int = BleProtocolGen.IMG_RES_INCOMPLETE      // 实收字节数与声明长度不符
        val OVERFLOW: Int = BleProtocolGen.IMG_RES_OVERFLOW          // 数据包溢出声明长度
        val SEQ_ERROR: Int = BleProtocolGen.IMG_RES_SEQ_ERROR        // 数据包序号不连续（丢包）
        val NO_CRC: Int = BleProtocolGen.IMG_RES_NO_CRC              // 超时未收到 CRC 尾包（按旧协议落盘）
        val RESUME: Int = BleProtocolGen.IMG_RES_RESUME              // v1.3: 断点续传应答（offset 4B LE 随后）
    }

    /** 媒体控制包 [cmd 1B][name 22B] = 23B */
    fun buildMediaCtrlPacket(cmd: Int, name: String = ""): ByteArray {
        val buf = ByteArray(MEDIA_CTRL_SIZE)
        buf[0] = cmd.toByte()
        val nameBytes = name.toByteArray(Charsets.US_ASCII)
        val copyLen = min(nameBytes.size, 22)
        System.arraycopy(nameBytes, 0, buf, 1, copyLen)
        return buf
    }

    /**
     * 文件名白名单校验：仅 [A-Za-z0-9._-]，非空且不以 '.' 开头。
     * 与固件 img_filename_valid 规则一致；编辑包/媒体控制发送前拦截，
     * 防路径穿越与临时文件（.tmp_*）注入。
     */
    fun isFilenameSafe(name: String): Boolean {
        if (name.isEmpty() || name[0] == '.') return false
        return name.all {
            it in 'a'..'z' || it in 'A'..'Z' || it in '0'..'9' ||
            it == '.' || it == '_' || it == '-'
        }
    }

    // ==================== NFC 0x1204 exec_uid（协议 v1.5） ====================

    /**
     * exec_uid 允许的单段 UID 十六进制长度：4~20 位。
     * 既覆盖 4/7/10 字节物理 UID(8/14/20 位)，也覆盖卡内 NDEF `ID=` 生成的伪 UID(4~20 位)；
     * 上界与 [BleProtocolGen.NFC_EXEC_UID_MAX] 对齐。
     */
    private const val EXEC_UID_MIN_HEX = 4
    private const val EXEC_UID_MAX_HEX = 20

    /** 单段 UID 是否为合法的 4~20 位十六进制（大小写均可） */
    fun isExecUid(hex: String): Boolean =
        hex.length in EXEC_UID_MIN_HEX..EXEC_UID_MAX_HEX &&
            hex.all { it in '0'..'9' || it in 'a'..'f' || it in 'A'..'F' }

    /**
     * 构造 0x1204 exec_uid 的写入值（**纯 ASCII，无帧头/长度/flags**）。
     *
     * @param uid1 单卡 UID，或 COMBO 的第一段
     * @param uid2 COMBO 第二段；null 表示单卡
     * @return 合法时返回 ASCII 字节；非十六进制、长度不在 4~20、总长超
     *         [BleProtocolGen.NFC_EXEC_PAYLOAD_MAX] 或空串时返回 null（固件回 13 BAD_UID 的本地前置拦截）
     */
    fun buildExecUidPayload(uid1: String, uid2: String? = null): ByteArray? {
        val a = uid1.trim()
        if (a.isEmpty() || !isExecUid(a)) return null
        val text = if (uid2 == null) {
            a
        } else {
            val b = uid2.trim()
            if (b.isEmpty() || !isExecUid(b)) return null
            "$a${BleProtocolGen.NFC_EXEC_SEP}$b"
        }
        if (text.length > BleProtocolGen.NFC_EXEC_PAYLOAD_MAX) return null
        return text.toByteArray(Charsets.US_ASCII)
    }

    /**
     * 从规则头部 UID 段构造 exec 载荷：支持单卡 `UID` 与 COMBO `UID1+UID2`
     * （与 nfc_map.txt 中 COMBO 规则的头部写法一致）。非法返回 null。
     */
    fun buildExecUidPayloadFromRule(uidField: String): ByteArray? {
        val parts = uidField.trim().split(BleProtocolGen.NFC_EXEC_SEP)
        return when (parts.size) {
            1 -> buildExecUidPayload(parts[0])
            2 -> buildExecUidPayload(parts[0], parts[1])
            else -> null
        }
    }

    /**
     * 按 UTF-8 字节数安全截断字符串（不切断多字节字符，不拆散代理对）。
     * P0 修复：SSID/密码按 802.11 标准为字节上限（SSID≤32B、密码≤64B），
     * 中文等多字节字符下 `take(n)` 按字符数截断会造成实际字节数超限，
     * 原实现 `require` 抛异常且在 BleService 协程内未捕获 → APP 崩溃。
     * P5.1 修复：emoji 等增补平面字符为 UTF-16 代理对，原实现按两个独立
     * char 各计 4B 且会在对中间截断，产生非法孤立代理项。
     */
    fun truncateUtf8Bytes(s: String, maxBytes: Int): String {
        if (maxBytes <= 0) return ""
        var acc = 0
        val sb = StringBuilder()
        var i = 0
        while (i < s.length) {
            val ch = s[i]
            // 代理对作为一个整体计 4 字节
            val isPair = ch.isHighSurrogate() && i + 1 < s.length && s[i + 1].isLowSurrogate()
            val n = when {
                isPair -> 4
                ch.code <= 0x7F -> 1
                ch.code <= 0x7FF -> 2
                ch.code <= 0xFFFF -> 3
                else -> 4
            }
            if (acc + n > maxBytes) break
            sb.append(ch)
            acc += n
            i++
            if (isPair) {
                sb.append(s[i])
                i++
            }
        }
        return sb.toString()
    }

    /** WiFi 配置包 [ssid_len:1B][ssid:N][password:M]（SSID ≤32B、密码 ≤64B，按 UTF-8 字节计） */
    fun buildWifiCfgPacket(ssid: String, password: String): ByteArray {
        // 按字节安全截断（防御层）；空 SSID 属调用方错误，仍以异常显式暴露
        val ssidBytes = truncateUtf8Bytes(ssid, 32).toByteArray(Charsets.UTF_8)
        val pwdBytes = truncateUtf8Bytes(password, 64).toByteArray(Charsets.UTF_8)
        require(ssidBytes.isNotEmpty()) { "SSID 不能为空" }
        val buf = ByteArray(1 + ssidBytes.size + pwdBytes.size)
        buf[0] = ssidBytes.size.toByte()
        System.arraycopy(ssidBytes, 0, buf, 1, ssidBytes.size)
        System.arraycopy(pwdBytes, 0, buf, 1 + ssidBytes.size, pwdBytes.size)
        return buf
    }

    /** 时间同步包 [timestamp 8B LE Unix秒数] */
    fun buildTimeSyncPacket(timestampSec: Long): ByteArray {
        val buf = ByteArray(8)
        var v = timestampSec
        for (i in 0 until 8) {
            buf[i] = (v and 0xFF).toByte()
            v = v shr 8
        }
        return buf
    }

    /** 消息通知推送 [cat:1B][text… UTF-8 最多199B]（P5.1: 按字符边界截断，不产生撕裂 UTF-8） */
    fun buildNotifyPacket(category: NotifyCategory, text: String): ByteArray {
        val truncated = truncateUtf8Bytes(text, 199).toByteArray(Charsets.UTF_8)
        val buf = ByteArray(1 + truncated.size)
        buf[0] = category.code.toByte()
        System.arraycopy(truncated, 0, buf, 1, truncated.size)
        return buf
    }

    // ================== 设备配置帧 (v1.2 新增) ==================

    /**
     * 构建设备配置包：[cmd:1B][len:1B][payload...]
     * 并附带 CRC32 校验。最大 CONFIG_MAX_SIZE 字节。
     */
    fun buildConfigPacket(cmd: Int, payload: ByteArray): ByteArray {
        require(payload.size <= CONFIG_PAYLOAD_MAX) {
            "配置 payload 过长: ${payload.size} (上限 $CONFIG_PAYLOAD_MAX)"
        }
        val buf = ByteArray(CONFIG_HEADER_SIZE + payload.size + 4)
        buf[0] = cmd.toByte()
        buf[1] = payload.size.toByte()
        System.arraycopy(payload, 0, buf, CONFIG_HEADER_SIZE, payload.size)
        val crc = Crc32.calc(buf, 0, CONFIG_HEADER_SIZE + payload.size)
        Crc32.writeLe(crc, buf, CONFIG_HEADER_SIZE + payload.size)
        return buf
    }

    /** 亮度配置 payload [brightness:1B (0..100)] */
    fun buildBrightnessPayload(brightness: Int): ByteArray {
        val b = brightness.coerceIn(0, 100)
        return byteArrayOf(b.toByte())
    }

    /** 旋转配置 payload [rotation:1B] */
    fun buildRotationPayload(rotation: Int): ByteArray {
        val r = rotation.coerceIn(0, 3)
        return byteArrayOf(r.toByte())
    }

    /** 主题色配置 payload [R, G, B] 各 1B */
    fun buildThemePayload(r: Int, g: Int, b: Int): ByteArray {
        return byteArrayOf(
            r.coerceIn(0, 255).toByte(),
            g.coerceIn(0, 255).toByte(),
            b.coerceIn(0, 255).toByte()
        )
    }

    /** 刷新模式配置 payload [mode:1B] (0=全屏, 1=局刷) */
    fun buildRefreshPayload(mode: Int): ByteArray {
        return byteArrayOf(mode.coerceIn(0, 1).toByte())
    }

    /** 音量配置 payload [volume:1B 0..100]; 固件输出满幅硬顶 80%(喇叭供电上限) */
    fun buildVolumePayload(volume: Int): ByteArray {
        return byteArrayOf(volume.coerceIn(0, 100).toByte())
    }

    /** 背光阈值 payload [dim_s 2B LE][off_s 2B LE][dim_pct 1B] */
    fun buildBacklightPayload(dimSec: Int, offSec: Int, dimPct: Int): ByteArray {
        val d = dimSec.coerceIn(5, 1800)
        val o = offSec.coerceIn(10, 3600)
        return byteArrayOf(
            (d and 0xFF).toByte(), ((d shr 8) and 0xFF).toByte(),
            (o and 0xFF).toByte(), ((o shr 8) and 0xFF).toByte(),
            dimPct.coerceIn(1, 100).toByte()
        )
    }

    /** 时间制式 payload [1B: 0=12h, 1=24h] */
    fun buildTimeFormatPayload(use24h: Boolean): ByteArray {
        return byteArrayOf(if (use24h) 1 else 0)
    }

    /** 闲置自动深睡超时 payload [minutes 2B LE, 1..720] */
    fun buildSleepTimeoutPayload(minutes: Int): ByteArray {
        val m = minutes.coerceIn(1, 720)
        return byteArrayOf(
            (m and 0xFF).toByte(),
            ((m shr 8) and 0xFF).toByte()
        )
    }

    /** 蜂鸣配置 payload [duration_ms:2B LE] */
    fun buildBeepPayload(durationMs: Int): ByteArray {
        val d = durationMs.coerceIn(0, 65535)
        return byteArrayOf(
            (d and 0xFF).toByte(),
            ((d shr 8) and 0xFF).toByte()
        )
    }

    // OTA 固件升级已于 2026-11-04 整体下线（仅保留 USB 烧录），START/DATA/END/ABORT 帧构建已删除。

    // ================== NFC 0x1202 分片写入 (v1.4) ==================
    /* 契约真源: tools/ble_protocol.json → nfc_chunk → BleProtocolGen。
     * 逻辑整帧: [4B namelen][name][4B content_len][content]（最大 NFC_CHUNK_MAX_TOTAL）
     * 分片: 每片前置 14B 帧头, 片上限 = MTU - ATT3B - HDR14B = mtu - 17。
     * 14B 帧头: magic0=0x42 'B' | magic1=0x31 '1' | ver(1) | flags(1)
     *            | session_id(u16 LE) | seq(u16 LE) | total_len(u32 LE) | chunk_len(u16 LE) */

    /** 单片 payload 上限（mtu - 17）。MTU 未协商时 negotiatedMtu=23 → 6B（BLE 默认 ATT MTU 的保守值） */
    fun nfcChunkMaxPayload(mtu: Int): Int =
        (mtu - 3 - BleProtocolGen.NFC_CHUNK_HDR_SIZE).coerceAtLeast(1)

    /** 构建 NFC 写入逻辑整帧 [namelen 4B LE][name][content_len 4B LE][content] */
    fun buildNfcFileFrame(nameBytes: ByteArray, content: ByteArray): ByteArray {
        require(nameBytes.isNotEmpty() && nameBytes.size <= 22) {
            "NFC 文件名长度 ${nameBytes.size} 超出 [1,22]"
        }
        val total = 4 + nameBytes.size + 4 + content.size
        require(total <= BleProtocolGen.NFC_CHUNK_MAX_TOTAL) {
            "NFC 帧 ${total}B 超过上限 ${BleProtocolGen.NFC_CHUNK_MAX_TOTAL}"
        }
        val frame = ByteArray(total)
        var p = 0
        frame[p++] = (nameBytes.size and 0xFF).toByte()
        frame[p++] = ((nameBytes.size shr 8) and 0xFF).toByte()
        frame[p++] = ((nameBytes.size shr 16) and 0xFF).toByte()
        frame[p++] = ((nameBytes.size shr 24) and 0xFF).toByte()
        nameBytes.copyInto(frame, destinationOffset = p)
        p += nameBytes.size
        frame[p++] = (content.size and 0xFF).toByte()
        frame[p++] = ((content.size shr 8) and 0xFF).toByte()
        frame[p++] = ((content.size shr 16) and 0xFF).toByte()
        frame[p++] = ((content.size shr 24) and 0xFF).toByte()
        content.copyInto(frame, destinationOffset = p)
        return frame
    }

    /**
     * 构建单个分片：[14B 帧头][payload 连续切片]。
     * @param totalLen 逻辑整帧长度，每片都必须携带同一个值
     * @param last true 时置 flags bit0=LAST
     * @param abort true 时置 flags bit1=ABORT（此时 payloadLen 应为 0）
     */
    fun buildNfcChunkFrame(
        sessionId: Int,
        seq: Int,
        totalLen: Int,
        payload: ByteArray,
        payloadOffset: Int,
        payloadLen: Int,
        last: Boolean = false,
        abort: Boolean = false
    ): ByteArray {
        require(totalLen in 8..BleProtocolGen.NFC_CHUNK_MAX_TOTAL) {
            "NFC 分片 total_len=$totalLen 超出 [8,${BleProtocolGen.NFC_CHUNK_MAX_TOTAL}]"
        }
        require(payloadLen >= 0 && payloadOffset >= 0 &&
                payloadOffset + payloadLen <= payload.size) {
            "NFC 分片切片越界 offset=$payloadOffset len=$payloadLen size=${payload.size}"
        }
        require(payloadLen <= 0xFFFF) { "NFC 分片 chunk_len=$payloadLen 超过 u16" }
        val flags = (if (last) BleProtocolGen.NFC_CHUNK_FLAG_LAST else 0) or
                (if (abort) BleProtocolGen.NFC_CHUNK_FLAG_ABORT else 0)
        val out = ByteArray(BleProtocolGen.NFC_CHUNK_HDR_SIZE + payloadLen)
        out[0] = BleProtocolGen.NFC_CHUNK_MAGIC0.toByte()   // 'B'
        out[1] = BleProtocolGen.NFC_CHUNK_MAGIC1.toByte()   // '1'
        out[2] = BleProtocolGen.NFC_CHUNK_VER.toByte()
        out[3] = flags.toByte()
        out[4] = (sessionId and 0xFF).toByte()
        out[5] = ((sessionId shr 8) and 0xFF).toByte()
        out[6] = (seq and 0xFF).toByte()
        out[7] = ((seq shr 8) and 0xFF).toByte()
        out[8] = (totalLen and 0xFF).toByte()
        out[9] = ((totalLen shr 8) and 0xFF).toByte()
        out[10] = ((totalLen shr 16) and 0xFF).toByte()
        out[11] = ((totalLen shr 24) and 0xFF).toByte()
        out[12] = (payloadLen and 0xFF).toByte()
        out[13] = ((payloadLen shr 8) and 0xFF).toByte()
        if (payloadLen > 0) payload.copyInto(out, destinationOffset = 14, startIndex = payloadOffset,
            endIndex = payloadOffset + payloadLen)
        return out
    }

    /** 构建 ABORT 分片（14B，flags bit1，chunk_len=0），固件收到后静默释放会话且不回包 */
    fun buildNfcChunkAbort(sessionId: Int): ByteArray =
        buildNfcChunkFrame(sessionId, 0, 8, ByteArray(0), 0, 0, last = false, abort = true)

    /** 分片错误后的重发策略：立即重发 / 退避 1s 后重发 / 不重发（终态） */
    enum class NfcChunkRetry { NONE, IMMEDIATE, AFTER_BUSY_BACKOFF }

    /**
     * 依据固件错误码决定是否从 seq=0 整帧重发。
     * - err_busy(6): 退避 1s（上一次落盘任务未结束）
     * - err_frame(5)/timeout(7)/seq(8)/no_session(9)/overflow(11): 会话状态可重建，立即重发
     * - err_path(1)/too_big(2)/sd(3)/reload(4)/ver(10): 终态，重发无意义
     * @param attemptsSoFar 已重发次数（0 表示首次失败）
     */
    fun nfcChunkRetryDecision(
        errorCode: Int,
        attemptsSoFar: Int,
        maxAttempts: Int = 2
    ): NfcChunkRetry {
        if (attemptsSoFar >= maxAttempts) return NfcChunkRetry.NONE
        return when (errorCode) {
            BleProtocolGen.NFCEDIT_ERR_BUSY -> NfcChunkRetry.AFTER_BUSY_BACKOFF
            BleProtocolGen.NFCEDIT_ERR_FRAME,
            BleProtocolGen.NFCEDIT_ERR_TIMEOUT,
            BleProtocolGen.NFCEDIT_ERR_SEQ,
            BleProtocolGen.NFCEDIT_ERR_NO_SESSION,
            BleProtocolGen.NFCEDIT_ERR_OVERFLOW -> NfcChunkRetry.IMMEDIATE
            else -> NfcChunkRetry.NONE
        }
    }

    private val BLE_CAPS_REGEX = Regex("\"ble_caps\"\\s*:\\s*(\\d+)")

    /**
     * 解析 0x1001 设备信息 JSON 的 ble_caps。
     * @return 能力位；字段缺失/非法返回 -1（调用方必须按"未知"处理，不得启用分片）
     */
    fun parseBleCaps(devInfoJson: String?): Int {
        if (devInfoJson.isNullOrBlank()) return -1
        val v = BLE_CAPS_REGEX.find(devInfoJson)?.groupValues?.getOrNull(1)?.toIntOrNull()
            ?: return -1
        return if (v in 0..0xFFFF) v else -1
    }
}
