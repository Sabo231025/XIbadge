package com.btdetails.badge

import android.annotation.SuppressLint
import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.bluetooth.BluetoothAdapter
import android.bluetooth.BluetoothDevice
import android.bluetooth.BluetoothGatt
import android.bluetooth.BluetoothGattCallback
import android.bluetooth.BluetoothGattCharacteristic
import android.bluetooth.BluetoothGattDescriptor
import android.bluetooth.BluetoothManager
import android.bluetooth.BluetoothProfile
import android.bluetooth.le.ScanCallback
import android.bluetooth.le.ScanFilter
import android.bluetooth.le.ScanResult
import android.bluetooth.le.ScanSettings
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.pm.ServiceInfo
import android.os.Binder
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.os.ParcelUuid
import android.os.SystemClock
import android.os.IBinder
import android.widget.Toast
import android.util.Log
import androidx.core.app.NotificationCompat
import androidx.core.content.ContextCompat
import androidx.datastore.core.DataStore
import androidx.datastore.core.handlers.ReplaceFileCorruptionHandler
import androidx.datastore.preferences.core.Preferences
import androidx.datastore.preferences.core.edit
import androidx.datastore.preferences.core.emptyPreferences
import androidx.datastore.preferences.core.stringPreferencesKey
import androidx.datastore.preferences.preferencesDataStore
import com.btdetails.badge.cloud.CloudDefaults
import com.btdetails.badge.notify.BadgeNotificationListenerService
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.SharedFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asSharedFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.withTimeoutOrNull
import kotlinx.coroutines.asCoroutineDispatcher
import java.util.concurrent.Executors
import java.util.UUID
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.io.ByteArrayOutputStream
import kotlin.math.max
import kotlin.math.min

// -------------------- 状态数据类 --------------------

sealed class BleState {
    data object Idle : BleState()
    data object Scanning : BleState()
    data object Connecting : BleState()
    data class Connected(val deviceName: String, val mac: String, val rssi: Int = -1) : BleState()
    data class Disconnected(val reason: String, val autoReconnecting: Boolean = false) : BleState()
}

sealed class TransferState {
    data object Idle : TransferState()
    data class Sending(
        val filename: String,
        val progress: Float,
        val bytesSent: Int,
        val totalBytes: Int,
        val bps: Int = 0
    ) : TransferState()
    data class Success(val filename: String, val bytesTotal: Int, val elapsedMs: Long) : TransferState()
    data class Failed(val filename: String, val reason: String) : TransferState()
}

// OTA 固件升级已于 2026-11-04 整体下线（仅保留 USB 烧录），升级状态机已删除。

/** v1.7 设备端 SD 文件条目（列表回执解析结果） */
data class DeviceFile(val name: String, val size: Long)

/** v1.7 读文件会话状态（读回内容保存到应用私有目录，可分享） */
sealed class FileReadState {
    data object Idle : FileReadState()
    data class Running(
        val filename: String,
        val bytes: Long,
        val total: Long?,
        val bps: Int
    ) : FileReadState()
    data class Done(
        val filename: String,
        val file: java.io.File,
        val bytes: Long,
        val elapsedMs: Long
    ) : FileReadState()
    data class Failed(val filename: String, val reason: String) : FileReadState()
}

/** v1.7 删除回执：[0xF1][status][name]，status 见 BleProtocol.IMG_DEL_* */
data class DeleteResult(val filename: String, val status: Int)

data class RssiLevel(val level: Int, val label: String) {
    companion object {
        fun from(rssi: Int): RssiLevel = when {
            rssi >= -55 -> RssiLevel(4, "极强")
            rssi >= -65 -> RssiLevel(3, "强")
            rssi >= -75 -> RssiLevel(2, "中")
            rssi >= -85 -> RssiLevel(1, "弱")
            else -> RssiLevel(0, "极差")
        }
    }
}

val Context.settingsDataStore: DataStore<Preferences> by preferencesDataStore(
    name = "badge_settings",
    /* 配置文件损坏(断电写坏/磁盘满)时返回空 Preferences 并重建文件,
     * 避免 data.first() 抛 CorruptionException 导致每次启动都崩。 */
    corruptionHandler = ReplaceFileCorruptionHandler { emptyPreferences() }
)
private val KEY_LAST_MAC = stringPreferencesKey("last_connected_mac")
private val KEY_LAST_NAME = stringPreferencesKey("last_connected_name")
/* AI 会话配置：与 MainActivity.BadgeViewModel 的 DataStore 键名保持一致（同一份 settings） */
private val KEY_AI_API_KEY = stringPreferencesKey("dashscope_api_key")
private val KEY_AI_SYSTEM_PROMPT = stringPreferencesKey("dashscope_system_prompt")
private val KEY_AI_TTS_VOICE = stringPreferencesKey("dashscope_tts_voice")
private val KEY_AI_ENABLE = stringPreferencesKey("enable_cloud_ai") // "1"/"0"

/**
 * BLE 前台服务（v1.1 重构版）
 *
 * 改进点:
 * 1. 自动重连（指数退避：3s→6s→12s→24s→60s，最多10次）
 * 2. 最近连接MAC持久化：启动后自动尝试后台重连
 * 3. 固件P0防御：图传APP侧校验 MIN..MAX 5MB；编辑包写入前校验24字节
 * 4. 吞吐优化：WRITE_NO_RESPONSE 模式 + Channel 令牌桶 + 协程 delay 替代 Thread.sleep
 * 5. RSSI 信号值定时读取（UI显示 4 档图标）
 * 6. 连接参数协商超时保护（5s 服务发现/MTU超时）
 * 7. 预留 0x1100 通知 / 0x1200 NFC 两服务特征发现（OTA 服务已于 2026-11-04 下线）
 *
 * 权限说明：本服务只能在 MainActivity.maybeStartBleService() 通过
 * PermissionManager.hasBlePermissions() 校验后才会启动/绑定，
 * 因此所有 BLUETOOTH_SCAN/CONNECT API 在此范围内必然已授权，
 * 统一在类级别抑制 lint MissingPermission（运行时无二次校验路径）。
 */
@SuppressLint("MissingPermission")
class BleService : Service() {

    companion object {
        private const val TAG = "BleService"
        private const val CHANNEL_ID = "badge_ble_channel"
        private const val NOTIFICATION_ID = 1
        private const val SCAN_TIMEOUT_MS = 10_000L
        private const val MTU_REQUESTED = 512        // 先主动请求大值
        private const val MTU_RETRY_DELAY_MS = 300L  // 协商失败重试等待
        private const val IMAGE_RESUME_WAIT_MS = 800L // 头包后等固件 RESUME 通知的超时
        private const val SERVICE_DISCOVERY_MS = 8000L
        /* 固件在 ESP_GATTS_CONNECT_EVT 内即主动 set_encryption，主机侧链路加密需要
         * 几十~几百 ms 才就绪；连接后立刻 discoverServices 会与其竞争，表现为
         * 发现回调丢失/status 133 → APP 误判"服务发现超时"。先留稳定窗口再发现。 */
        private const val DISCOVER_SETTLE_MS = 400L
        private const val DISCOVER_ATTEMPTS = 2
        private const val DISCOVER_RETRY_DELAY_MS = 800L
        private const val WRITE_TOKEN_MS = 2L       // NO_RESPONSE 最小间隔，相比旧20ms快10倍
        /* Android 13+ (API 33) 起, 同一 BluetoothGatt 上同一时刻只允许一个未完成的
         * 写操作; 超前发起会被系统以 ERROR_GATT_WRITE_REQUEST_BUSY(201) 直接拒绝
         * (不排队)。链路拥塞时为 GATT_CONGESTED(143)。二者都应退避重试, 而非判失败。
         * 这里用字面量而非常量引用, 避免依赖 API 33 才存在的 BluetoothGatt 字段。 */
        private const val GATT_STATUS_CONGESTED = 143    // BluetoothGatt.GATT_CONGESTED
        private const val GATT_STATUS_WRITE_BUSY = 201   // BluetoothStatusCodes.ERROR_GATT_WRITE_REQUEST_BUSY
        private const val WRITE_BUSY_RETRY_MAX = 8
        private const val WRITE_BUSY_BACKOFF_MS = 25L
        /* AI 语音下行(16k 单声道, 约 65 帧/s)专用节拍:
         * - 单帧写完成回调等待上限。有回调即立刻发下一帧(连续流水); 个别 ROM 对
         *   NO_RESPONSE 不回调, 超时后按"已发出"继续, 由下一帧的 201/143 退避兜底。
         * - 遇忙退避基数远小于图传的 25ms: 25ms 已超过一个连接间隔, 直接把帧率
         *   钳到 ~40 帧/s(约 19.6KB/s), 低于 16k 单声道所需的 32KB/s。 */
        private const val AI_WRITE_ACK_MS = 15L
        private const val AI_BUSY_BACKOFF_MS = 5L
        /* 订阅 / MTU 的回调等待上限: 正常毫秒级返回; 超时按"未确认"处理并继续,
         * 避免个别 ROM 不回调时整个连接流程卡死。 */
        private const val CCC_WRITE_TIMEOUT_MS = 3000L
        private const val MTU_TIMEOUT_MS = 3000L
        /* P4 性能: 图传令牌流水线深度 1→16. 旧实现每写一包等 2ms 再发令牌,
         * 吞吐被钳在 ~1 包/2ms; 16 深度允许连续入队 16 包由 BLE 协议栈按连接
         * 事件批量发出, 实测瓶颈多在 conn interval。
         * 固件侧写路径仅 memcpy 进 PSRAM 缓冲, 偶发 8KB SD 刷盘由流水线吸收。 */
        private const val IMG_WRITE_TOKENS = 16
        private const val RSSI_POLL_MS = 4000L      // 4s轮询一次RSSI
        private const val SCAN_LOW_LATENCY_MS = 3_000L  // P4.3: 扫描前3s LOW_LATENCY 后降 BALANCED
        private const val RECONNECT_MAX = 10
        // OTA 固件升级已于 2026-11-04 整体下线（仅保留 USB 烧录），写入令牌与超时常量已删除。
        /* P3.4: 写令牌单包超时。
         * 原值 2000ms 有严重副作用: WRITE_TYPE_NO_RESPONSE 在不少 ROM 上根本不回调
         * onCharacteristicWrite, 令牌等不到是常态而非异常。一张 26KB 的图有 52 包,
         * 而预填充令牌只有 IMG_WRITE_TOKENS=16 个 —— 后 36 包每包干等 2s ≈ 72 秒,
         * 固件侧 3s CRC 超时早已触发, 传输必然降级/失败。
         * 降到 30ms: 有回调就立刻推进(快), 没回调也只是每包多 30ms(52 包约 1.5s)。 */
        private const val WRITE_TOKEN_RECV_MS = 30L
        /* TTS 下行合并目标长度: 约 100ms @44.1k 立体声 16bit = 17640 字节。
         * 太小 → 固件每段都要开关功放(爆音/断续); 太大 → 播报延迟明显。 */
        private const val VOICE_MERGE_BYTES = 17640
        /* 语音页下行(文本朗读/PTT)默认改走 16k 单声道 VS 帧(0x0C02), 带宽从
         * 176.4KB/s 降到 32KB/s。置 false 可回退到旧 44.1k 立体声 VA 帧。
         * 非 AI 会话的 VS 帧由设备侧放行(见 device 侧 ai_session.c)。 */
        private const val VOICE_DOWNLINK_16K = true
        /** 非 AI 会话下发的 VS session_id(设备侧对会话外帧忽略该字段) */
        private const val VOICE_VS_SESSION_ID = 0
        /* 下行按时长匀速节流: 目标 1.02×实时(16k mono 32KB/s → 32.64KB/s)。
         * 实测 2~2.5× 突发会打满设备 VS 队列(48 帧≈0.27s)/待播队列(16 句≈2.7s),
         * 触发 seq 断裂整句作废; 1.25× 仍会让待播队列以约 2.7 句/s 增长, 故压到
         * 略高于实时: 只留 2% 余量给链路抖动, 不再持续积压。 */
        private const val DL_RATE_BYTES_PER_SEC = 32_640
        /** 起步加速段: 2.5×实时(80KB/s), 发满 39KB(约 1.2s 音频)后回落稳态。
         * 1.2s 音频在 2.45× 下约 0.49s 发完, 可在设备侧垫出约 700ms 余量,
         * 正好等于固件环的 lookahead 上限; 峰值积压约 23KB, 低于设备 65KB 收包队列,
         * 不会触发 seq 断裂整句作废(历史 64KB 突发曾打满队列)。 */
        private const val DL_BOOST_BYTES_PER_SEC = 80_000
        private const val DL_BOOST_BYTES = 68_000
        /** 轮间静默超过该时长, 下一轮 TTS 重新进入起步加速(否则一次连接里只加速一次) */
        private const val DL_BOOST_REARM_IDLE_MS = 700L
        /** 每句起播预灌 200ms 音频(计入预算, 不额外抬高平均速率) */
        private const val DL_PREFILL_BYTES = 6_400
        private const val DL_PREFILL_MS = 200
        /** 设备报 AI_ERR_BUSY 后的下行退避时长(帧留在队列, 不丢句) */
        private const val DOWNLINK_BUSY_BACKOFF_MS = 300L
        /** P3.4: 图传整体超时下限/每 MB 附加时间(粗略, 防止 1MB 图也等 180s). 正常 1MB≈30s, ×3 作为兜底 */
        private const val IMG_XFER_BASE_MS = 30_000L
        private const val IMG_XFER_PER_MB_MS = 90_000L
        /** P3.4: PTT 单次最长 60s, 到点强制结束防止用户遗忘按住一直录音 */
        const val PTT_MAX_DURATION_MS = 60_000L

        // ---- NFC 0x1202 分片写入 (v1.4) 本地策略 ----
        /** 单片 Write Request 等待 onCharacteristicWrite 确认的上限（超时视为写失败） */
        private const val NFC_CHUNK_ACK_TIMEOUT_MS = 1_000L
        /** 整帧（所有分片 + 固件落盘回包）的本地总超时，与固件 NFC_CHUNK_TIMEOUT_MS(10s) 严格对齐 */
        private const val NFC_CHUNK_TOTAL_TIMEOUT_MS = BleProtocolGen.NFC_CHUNK_TIMEOUT_MS
        /** 末片发出后等待 [0xFD,0] 落盘结果的额外预算（仍在总超时内） */
        private const val NFC_CHUNK_RESULT_TIMEOUT_MS = 5_000L
        /** 错误后整帧重发的最多次数（不含首次） */
        private const val NFC_CHUNK_MAX_RETRY = 2
        /** err_busy 重发前退避 */
        private const val NFC_CHUNK_BUSY_BACKOFF_MS = 1_000L
        /** 会话作废后留给固件回包的静默窗口，避免上一轮的迟到状态被误判为新一轮结果 */
        private const val NFC_CHUNK_RETRY_SETTLE_MS = 80L
        /** 0x1204 exec_uid 写入等待 onCharacteristicWrite 的上限（超时视为"无回调"，继续等 notify） */
        private const val NFC_EXEC_WRITE_ACK_MS = 1_000L
        /** 逐包写入的特征：写日志过密，只在失败时记录（诊断日志降噪） */
        private val QUIET_WRITE_UUIDS = setOf(
            BleProtocol.CHAR_IMAGE_WRITE, BleProtocol.CHAR_VOICE_TX
        )

        /**
         * 是否需要"清空 GATT 缓存 + 重新发现服务"：
         * 0x1200 已发现但 0x1204 缺失，且本次连接尚未重试过（防止 refresh/discover 无限循环）。
         */
        private fun shouldRefreshGattCache(
            nfcServiceFound: Boolean,
            execUidFound: Boolean,
            alreadyRetried: Boolean
        ): Boolean = nfcServiceFound && !execUidFound && !alreadyRetried

        // APP 侧失败码（<0，不会与固件 NFCEDIT_ERR_* 冲突）
        private const val NFC_LOCAL_ABORT = -1
        private const val NFC_LOCAL_WRITE_FAIL = -2
        private const val NFC_LOCAL_TIMEOUT = -3
    }

    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)

    /* GATT 单线程调度器: Android 的 BluetoothGatt 不是线程安全的, 而 Dispatchers.IO
     * 是多线程池——多个协程并发调用 writeCharacteristic 会让底层命令队列交错, 表现为
     * 偶发 GATT_WRITE_NOT_PERMITTED、丢包、写入乱序(进而触发固件 CRC 校验失败)。
     * 官方建议所有 GATT 操作在同一线程执行, 故这里单独开一个单线程 executor。 */
    private val gattDispatcher = Executors.newSingleThreadExecutor { r ->
        Thread(r, "badge-gatt").apply { isDaemon = true }
    }.asCoroutineDispatcher()

    /** 串行化整段传输: 同一时刻只允许图传/语音/通知中的一段占用 GATT 队列 */
    private val gattTransferMutex = Mutex()

    /**
     * 在 GATT 单线程上下文 + 互斥保护下执行一段传输。
     * 已有传输在跑时直接回调 onBusy 并返回(不排队), 避免 UI 长时间无反馈。
     */
    private inline fun runTransfer(onBusy: () -> Unit, crossinline block: suspend () -> Unit) {
        if (!gattTransferMutex.tryLock()) { onBusy(); return }
        scope.launch(gattDispatcher) {
            try { block() } finally { gattTransferMutex.unlock() }
        }
    }

    /**
     * P7-D: 大流量传输(图传)期间将连接优先级提升到 HIGH 以提升吞吐,
     * 结束(含异常)后恢复 BALANCED 平衡功耗。请求失败不影响传输流程。
     */
    private suspend fun <T> BluetoothGatt.withHighConnPriority(block: suspend () -> T): T {
        runCatching { requestConnectionPriority(BluetoothGatt.CONNECTION_PRIORITY_HIGH) }
        return try {
            block()
        } finally {
            runCatching { requestConnectionPriority(BluetoothGatt.CONNECTION_PRIORITY_BALANCED) }
        }
    }

    /* -------------------- GATT 写兼容封装 (P2.5) --------------------
     * 三参 writeCharacteristic(char, byte[], int) 与两参 writeDescriptor(desc, byte[])
     * 均为 API 33+ 新增重载: minSdk 28 下 Android 9-12 运行期按签名解析失败,
     * 抛 NoSuchMethodError → 图传/语音/配置/通知全部必崩。
     * 低版本必须走 setValue + 旧单参重载。所有 GATT 写一律经由 safeWrite。 */

    /** 兼容 API 28-32 的特征写入; 返回 GATT 状态码 (GATT_SUCCESS=0 成功, 其余失败) */
    /* 写入 + 对 201(WRITE_REQUEST_BUSY)/143(CONGESTED) 退避重试, 返回最终状态码。
     * 必须让 CRC 尾包也走这里: 刚写完几十个数据包时 GATT 写队列最忙, 尾包最容易撞 201;
     * 而旧实现只对数据包做重试, 尾包失败时把状态置 Failed 却不打日志(静默失败),
     * 现象是"数据明明全发完了, 固件却等 3s 收不到尾包 → 降级按无校验落盘"。 */
    private suspend fun BluetoothGatt.writeWithBackoff(
        ch: BluetoothGattCharacteristic,
        data: ByteArray,
        writeType: Int = BluetoothGattCharacteristic.WRITE_TYPE_NO_RESPONSE
    ): Int {
        var st = safeWrite(ch, data, writeType)
        var retry = 0
        while ((st == GATT_STATUS_WRITE_BUSY || st == GATT_STATUS_CONGESTED) &&
            retry < WRITE_BUSY_RETRY_MAX
        ) {
            retry++
            delay(WRITE_BUSY_BACKOFF_MS * retry)
            st = safeWrite(ch, data, writeType)
        }
        if (retry > 0) {
            Log.w(TAG, "写入遇忙(${WRITE_BUSY_RETRY_MAX} 上限内重试 $retry 次), 最终 status=$st")
        }
        return st
    }

    private fun BluetoothGatt.safeWrite(
        ch: BluetoothGattCharacteristic,
        data: ByteArray,
        writeType: Int
    ): Int = runCatching {
        /* 诊断日志: 点击执行/订阅/配置写入时, 打印手机栈实际使用的 uuid/instanceId/handle,
         * 便于与固件串口侧 "gatts_write_attr_perm_check - GATT_WRITE_NOT_PERMIT, handle ..."
         * 对照, 直接判断是否写到了错误句柄。图传/语音逐包特征不打印(仅失败时由回调记录)。 */
        if (ch.uuid !in QUIET_WRITE_UUIDS) {
            Log.i(TAG, "GATT 写请求 ${gattTarget(ch)} writeType=$writeType len=${data.size}")
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            writeCharacteristic(ch, data, writeType)   // API 33+: 返回状态码
        } else {
            @Suppress("DEPRECATION")
            ch.writeType = writeType
            @Suppress("DEPRECATION")
            // 旧 API writeCharacteristic 返回 Boolean(仅表示入队), 细分结果走回调
            if (ch.setValue(data) && writeCharacteristic(ch)) {
                BluetoothGatt.GATT_SUCCESS
            } else {
                -1
            }
        }
    }.getOrDefault(-1)

    private var scanJob: Job? = null
    private var reconnectJob: Job? = null
    private var rssiJob: Job? = null

    private var bluetoothAdapter: BluetoothAdapter? = null
    private var gatt: BluetoothGatt? = null
    @Volatile private var negotiatedMtu: Int = 23

    // ---- 已发现特征 ----
    private var charWrite: BluetoothGattCharacteristic? = null
    private var charEdit: BluetoothGattCharacteristic? = null
    private var charMediaCtrl: BluetoothGattCharacteristic? = null
    private var charWifiCfg: BluetoothGattCharacteristic? = null
    private var charTimeSync: BluetoothGattCharacteristic? = null
    private var charDevInfo: BluetoothGattCharacteristic? = null
    private var charVoiceTx: BluetoothGattCharacteristic? = null
    private var charVoiceRx: BluetoothGattCharacteristic? = null
    /** v1.6 AI 会话控制（APP→设备）与状态（设备→APP） */
    private var charAiCtrl: BluetoothGattCharacteristic? = null
    private var charAiState: BluetoothGattCharacteristic? = null
    // Phase 2 预留（发现后即可用）
    private var charNotifyText: BluetoothGattCharacteristic? = null
    private var charNotifyAck: BluetoothGattCharacteristic? = null
    private var charCaptureUid: BluetoothGattCharacteristic? = null
    // Phase 2 NFC 编辑服务 (0x1200): 文件读写 + UID 捕获
    private var charFileRead: BluetoothGattCharacteristic? = null
    private var charFileWrite: BluetoothGattCharacteristic? = null
    // v1.5 按 UID 执行规则
    private var charExecUid: BluetoothGattCharacteristic? = null
    // v1.2 新增（OTA 已于 2026-11-04 下线，相关特征字段已删除）
    private var charConfigWrite: BluetoothGattCharacteristic? = null

    /** 运行时 MTU 对应的图传 payload (=mtu-ATT3-协议2)。
     * 不设 20 下限: MTU<27 时 sendImage 已在入口拒绝, floor 反而会写出超 ATT 上限的整包 */
    private val dataPayloadPerPacket: Int
        get() = (negotiatedMtu - 3 - 2).coerceIn(0, 507)

    val voiceManager = VoiceManager()

    private val _state = MutableStateFlow<BleState>(BleState.Idle)
    val state: StateFlow<BleState> = _state.asStateFlow()

    private val _transferState = MutableStateFlow<TransferState>(TransferState.Idle)
    val transferState: StateFlow<TransferState> = _transferState.asStateFlow()

    /* ---------------- v1.7 设备文件: 列表 / 读取 / 删除 ---------------- */
    /** null = 尚未请求过列表 */
    private val _deviceFiles = MutableStateFlow<List<DeviceFile>?>(null)
    val deviceFiles: StateFlow<List<DeviceFile>?> = _deviceFiles.asStateFlow()
    private val _fileRead = MutableStateFlow<FileReadState>(FileReadState.Idle)
    val fileRead: StateFlow<FileReadState> = _fileRead.asStateFlow()
    private val _deleteEvents = MutableSharedFlow<DeleteResult>(extraBufferCapacity = 16)
    val deleteEvents: SharedFlow<DeleteResult> = _deleteEvents.asSharedFlow()

    private val deviceFileList = mutableListOf<DeviceFile>()
    @Volatile private var readSession: ReadSession? = null

    /** 一次读会话: 逐帧校验 + 顺序写盘 */
    private class ReadSession(
        val name: String,
        val file: java.io.File,
        val out: java.io.BufferedOutputStream
    ) {
        var expectedSeq = 0
        var bytes = 0L
        val startMs = System.currentTimeMillis()
        var lastEmitMs = 0L
    }

    private val _devInfoResult = MutableStateFlow<String?>(null)
    val devInfoResult: StateFlow<String?> = _devInfoResult.asStateFlow()

    // v1.2 新增状态（OTA 升级状态已于 2026-11-04 下线）
    private val _configResult = MutableStateFlow<String?>(null)
    val configResult: StateFlow<String?> = _configResult.asStateFlow()

    // ---- NFC 编辑器 Phase 2：结构化结果（替代纯字符串 _configResult，UI 可直接消费）----
    /**
     * 0x1201 file_read 结果：成功返回 ByteArray（文件原始字节，通常是 UTF-8 CSV/日志）；
     * 失败返回 [Result.isFailure]，异常 message 即固件 NFCEDIT_ERR_* 状态码文字。
     * 每次发起 readNfcFile() 前由调用方置 null，等 Notify 到达后填入。
     */
    private val _nfcReadResult = MutableStateFlow<Result<ByteArray>?>(null)
    val nfcReadResult: StateFlow<Result<ByteArray>?> = _nfcReadResult.asStateFlow()

    /**
     * 0x1202 file_write 结果：成功 [Result.success]；失败带 NFCEDIT_ERR_* 状态码文字。
     * 每次发起 writeNfcFile() 前由调用方置 null。
     */
    private val _nfcWriteResult = MutableStateFlow<Result<Unit>?>(null)
    val nfcWriteResult: StateFlow<Result<Unit>?> = _nfcWriteResult.asStateFlow()

    /**
     * 0x1203 capture_uid 一次性捕获结果：成功为 UID 大写十六进制（与固件 s_capture_cb_ext uid_hex 格式一致，如 "0412ABCD567890"）；
     * 未捕获时为 null。每次发起 requestNfcCapture() 前由调用方置 null。
     */
    private val _nfcCapturedUid = MutableStateFlow<String?>(null)
    val nfcCapturedUid: StateFlow<String?> = _nfcCapturedUid.asStateFlow()

    /**
     * 0x1204 exec_uid 结果：success = **已命中并开始执行**（不等于已执行完，长 CHAIN 会继续跑）；
     * failure = 携带固件错误码文案（12 未命中 / 13 UID 非法）或本地校验/下发失败。
     * 每次 execNfcUid() 前置 null。
     */
    private val _nfcExecResult = MutableStateFlow<Result<Unit>?>(null)
    val nfcExecResult: StateFlow<Result<Unit>?> = _nfcExecResult.asStateFlow()

    /** exec_uid 是否有请求在等 [0xFD, code]（该包与读写结果共用 0x1201 通道，靠它归位） */
    private val nfcExecPending = AtomicBoolean(false)

    /** 0x1201 file_read 分片重组缓冲：按调用前 reset → append(piece) → EOF/错误 流程使用 */
    private var nfcReadBuffer: ByteArrayOutputStream? = null
    private val NFC_READ_MAX_BYTES = 128 * 1024   // 防固件异常分片越写越大，128KB 足够 nfc_map+nfc_punch.log

    /** 固件 0x1201 结果包首字节（与内容分片天然区分，因为内容 ASCII 不会出现 0xFD 作为首字节） */
    private val NFC_STATUS_MAGIC = 0xFD.toByte()

    /** 固件 0x1200 状态码 (BleProtocolGen.NFCEDIT_ERR_*, 单一真源 ble_protocol.json, 缺省时退化为数值) */
    private fun nfcStatusString(code: Int): String = when (code) {
        BleProtocolGen.NFCEDIT_ERR_OK -> "OK"
        BleProtocolGen.NFCEDIT_ERR_PATH -> "PATH_INVALID(文件不在白名单)"
        BleProtocolGen.NFCEDIT_ERR_TOO_BIG -> "SIZE_LIMIT(文件过大, >64KB)"
        BleProtocolGen.NFCEDIT_ERR_SD -> "SD_ERROR(SD卡打开/写入失败)"
        BleProtocolGen.NFCEDIT_ERR_RELOAD -> "RELOAD_FAIL(规则热重载失败)"
        BleProtocolGen.NFCEDIT_ERR_TAG -> "TAG_WRITE(写卡内唯一 ID 失败: 卡不在场或不可写)"
        BleProtocolGen.NFCEDIT_ERR_FRAME -> "FORMAT_ERR(帧格式错误)"
        BleProtocolGen.NFCEDIT_ERR_BUSY -> "BUSY(上一次文件操作未完成)"
        BleProtocolGen.NFCEDIT_ERR_TIMEOUT -> "TIMEOUT(分片会话超时)"
        BleProtocolGen.NFCEDIT_ERR_SEQ -> "SEQ_ERROR(分片乱序/丢片)"
        BleProtocolGen.NFCEDIT_ERR_NO_SESSION -> "NO_SESSION(分片会话不存在)"
        BleProtocolGen.NFCEDIT_ERR_VER -> "VERSION(固件不支持该分片版本)"
        BleProtocolGen.NFCEDIT_ERR_OVERFLOW -> "OVERFLOW(分片长度越界)"
        else -> "UNKNOWN($code)"
    }

    /** 设备能力集：固件实际暴露的 16-bit 服务 UUID 短值集合（UI 据此隐藏未实现的功能入口） */
    private val _capabilities = MutableStateFlow<Set<Int>>(emptySet())
    val capabilities: StateFlow<Set<Int>> = _capabilities.asStateFlow()

    /* ---- AI 对话会话 (v1.6) ---- */
    /** 设备 AI 会话是否占用 0x0C02 下行；为 true 时旧语音页的 PTT/文本朗读必须让路 */
    private val _aiSessionActive = MutableStateFlow(false)
    val aiSessionActive: StateFlow<Boolean> = _aiSessionActive.asStateFlow()

    /** 由 AiSessionController 在 SESSION_BEGIN/SESSION_END 时更新（唯一写入点） */
    fun setAiSessionActive(active: Boolean) {
        _aiSessionActive.value = active
        val g = gatt ?: return
        /* 链路参数只在 AI 会话期间提升: 图传有自己的 withHighConnPriority,
         * 常驻 HIGH 会影响功耗/与其它业务的共存。请求是异步的, PHY 落地结果
         * 由 onPhyUpdate 记录。 */
        scope.launch(gattDispatcher) {
            if (active) {
                requestAiLinkTuning(g)
            } else {
                val ok = runCatching {
                    g.requestConnectionPriority(BluetoothGatt.CONNECTION_PRIORITY_BALANCED)
                }.getOrDefault(false)
                DiagLog.i(TAG, "AI 会话结束: 恢复连接优先级 BALANCED 结果=$ok")
            }
        }
    }

    /**
     * AI 会话期间提升链路参数: 短连接间隔(HIGH) + 2M PHY。
     *
     * 16k 单声道 16bit 需要 32KB/s; 单帧 ≤492B 则需约 65 帧/s。
     * 默认(BALANCED)连接间隔 30~50ms 且每个连接事件只发 1 包时上限仅 20~33 帧/s
     * (10~16KB/s), 必然追不上实时 → 设备侧缓冲耗尽断流。
     */
    private fun requestAiLinkTuning(g: BluetoothGatt) {
        val ok = runCatching {
            g.requestConnectionPriority(BluetoothGatt.CONNECTION_PRIORITY_HIGH)
        }.getOrDefault(false)
        DiagLog.i(TAG, "AI 会话开始: 请求连接优先级 HIGH 结果=$ok (MTU=$negotiatedMtu)")
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            /* 1M PHY 下一包 492B 约占 4ms 空口; 2M PHY 减半, 同一连接事件内可塞入
             * 更多包。设备不支持时由协议栈回落到 1M(状态在 onPhyUpdate 中记录)。 */
            val phy = runCatching {
                g.setPreferredPhy(
                    BluetoothDevice.PHY_LE_2M,
                    BluetoothDevice.PHY_LE_2M,
                    BluetoothDevice.PHY_OPTION_NO_PREFERRED
                )
                true
            }.getOrDefault(false)
            DiagLog.i(TAG, "AI 会话开始: 请求 2M PHY 结果=$phy")
        }
    }

    // ---- AI 会话控制器（v1.6，设备发起）: 0x0C04 状态 + 0x0C02 VS 上行 → 云端 → 下行 ----
    private val aiController = AiSessionController(
        scope = scope,
        transport = object : AiSessionController.Transport {
            override fun sendCtrl(frame: ByteArray) = sendAiCtrl(frame)
            override fun sendPcm(sessionId: Int, pcm: ByteArray, last: Boolean) =
                sendAiPcm(sessionId, pcm, last)
            override fun flush() = flushAiTx()
            override fun setSessionActive(active: Boolean) = setAiSessionActive(active)
            override fun notifyDownlinkBusy() {
                val until = SystemClock.elapsedRealtime() + DOWNLINK_BUSY_BACKOFF_MS
                if (until > downlinkBusyUntilMs) downlinkBusyUntilMs = until
            }
            override val supportsAi: Boolean
                get() = charAiCtrl != null && charAiState != null
            override val mtu: Int get() = negotiatedMtu
        },
        loadConfig = { loadAiConfig() }
    )

    /** APP AI 页可观察的会话状态（设备页由 STATE 消息驱动，两者一致） */
    val aiSessionUi: StateFlow<AiSessionController.UiState> get() = aiController.uiState

    private suspend fun loadAiConfig(): AiSessionController.AiConfig {
        val p = settingsDataStore.data.first()
        val stored = p[KEY_AI_API_KEY].orEmpty()
        val apiKey = if (stored.startsWith(CryptoManager.PREFIX)) {
            CryptoManager.decrypt(stored).orEmpty()
        } else {
            stored
        }
        return AiSessionController.AiConfig(
            enabled = p[KEY_AI_ENABLE] == "1",
            apiKey = apiKey,
            systemPrompt = p[KEY_AI_SYSTEM_PROMPT].orEmpty().ifBlank { CloudDefaults.SYSTEM_PROMPT },
            ttsVoice = p[KEY_AI_TTS_VOICE].orEmpty().ifBlank { CloudDefaults.TTS_VOICE },
            onVoiceFallback = { invalidVoice ->
                Log.w(TAG, "复刻音色 $invalidVoice 已失效, 持久化回退默认音色")
                scope.launch {
                    runCatching {
                        settingsDataStore.edit { it[KEY_AI_TTS_VOICE] = CloudDefaults.TTS_VOICE }
                    }
                    Handler(Looper.getMainLooper()).post {
                        Toast.makeText(
                            this@BleService,
                            "复刻音色已失效，已自动切回默认音色",
                            Toast.LENGTH_LONG
                        ).show()
                    }
                }
            }
        )
    }

    // ---- 上行语音重组状态（固件 voice_send_audio：首包带 VA 头，续传包为纯 PCM）----
    @Volatile private var voiceRxExpectedTotal = 0
    @Volatile private var voiceRxGot = 0

    // 本次图传开始时间（固件结果 notify 回来时计算耗时用）
    @Volatile private var transferStartMs = 0L

    /** v1.3 断点续传握手: sendImage 发完头包后挂起等待, parseImageResult 收到 RESUME 时以偏移量 complete */
    @Volatile private var resumeDeferred: CompletableDeferred<Int>? = null

    /**
     * 图传终态等待槽: parseImageResult 收到 OK / 校验失败时 complete, doSendImageBody 不再死等固定 8s。
     * 成功路径下 UI 状态早已置 Success, 旧实现仍占着 gattTransferMutex 睡满 8s, 用户连续上传会被"已有传输"误拦。
     */
    @Volatile private var imageResultDeferred: CompletableDeferred<Boolean>? = null

    /** MTU 协商是否已重试过(每连接最多重试一次, 防循环) */
    @Volatile private var mtuRetryDone = false

    /**
     * 当前活跃的 GATT 写完成令牌通道。图传/NFC 分片在开始传输时把自己的令牌 Channel
     * 注册到这里, [gattCallback.onCharacteristicWrite] 回调发放令牌(携带真实 status), 传输结束置空。
     */
    @Volatile private var activeWriteToken: Channel<Int>? = null

    /** 当前令牌对应的特征 UUID：只接收该特征的回调，避免后台写（配置/时间同步）误触发确认 */
    @Volatile private var activeWriteChar: UUID? = null

    // ---- NFC 0x1202 分片写入 (v1.4) 运行时状态 ----
    /** 固件 0x1001 JSON 的 ble_caps；-1=尚未读取/字段缺失（未知），0=无能力 */
    @Volatile private var bleCaps: Int = -1

    /** 是否有分片写入会话在进行（保证同一时间只有一个 session，重复请求幂等） */
    private val nfcChunkActive = AtomicBoolean(false)

    /** 用户取消/页面离开/断连时置位，发送循环在每个分片前检查 */
    @Volatile private var nfcAbortRequested = false

    /** 当前分片会话使用的 session_id（保留到 finally 供 ABORT 复用） */
    @Volatile private var nfcSessionInUse = 0

    /** 递增 session_id（u16） */
    private val nfcSessionCounter = AtomicInteger(0)

    /**
     * 分片写入期间由 [gattCallback.parseNfcFileReadNotify] 投递固件状态：
     * 0=成功；>0=NFCEDIT_ERR_*；<0=APP 本地失败。
     * 仅当 [nfcChunkActive] 为 true 时使用，避免影响旧的整帧路径。
     */
    @Volatile private var nfcChunkEvents: Channel<Int>? = null

    /** 挂起的 CCC 订阅写回调（由 [gattCallback.onDescriptorWrite] 完成） */
    private var cccWriteCb: CompletableDeferred<Int>? = null
    /** 挂起的 MTU 协商回调（由 [gattCallback.onMtuChanged] 完成） */
    private var mtuCb: CompletableDeferred<Int>? = null
    /** 挂起的 0x1204 exec_uid 写回调（由 [gattCallback.onCharacteristicWrite] 完成，用于写失败快速反馈） */
    @Volatile private var execWriteCb: CompletableDeferred<Int>? = null

    /**
     * 本次连接是否已因"0x1204 缺失"触发过 GATT 缓存刷新。
     * 每连接只允许一次，避免 refresh/discover 无限循环。
     */
    @Volatile private var cacheRefreshRetried = false

    /**
     * 固件是否支持图传结果回传（0x0B02 具备 CCC 且订阅成功）。
     * true 时 sendImage 发完最后一包后要等固件回 [0xFC][status]，由 parseImageResult
     * 覆盖为 Success/Failed；false 时（旧固件）直接判定成功，避免出现"已推送成功但
     * 设备显示的是坏图/旧图"却无人知晓的情况无法被发现。
     */
    @Volatile private var imageResultSupported = false

    /** 等待固件校验结果的超时；固件侧 CRC 等待超时为 3s，这里留足余量 */
    private val imageResultTimeoutMs = 8_000L

    // ---- 绑定(加密链路)保障 ----
    /** 等待配对完成的超时。设备无 IO 能力(Just Works)，配对无用户交互，通常数百毫秒 */
    private val bondTimeoutMs = 5_000L

    /** 配对结果通知通道（CONFLATED：只关心最新一次结果） */
    @Volatile private var bondStateChannel: Channel<Boolean>? = null

    private val bondReceiver = object : BroadcastReceiver() {
        override fun onReceive(ctx: Context?, intent: Intent?) {
            if (intent?.action != BluetoothDevice.ACTION_BOND_STATE_CHANGED) return
            when (intent.getIntExtra(BluetoothDevice.EXTRA_BOND_STATE, BluetoothDevice.BOND_NONE)) {
                BluetoothDevice.BOND_BONDED -> bondStateChannel?.trySend(true)
                BluetoothDevice.BOND_NONE,
                BluetoothDevice.BOND_BONDING -> Unit
            }
        }
    }

    /**
     * 确保与设备已建立绑定（即链路已加密）。
     *
     * 固件把图传(0x0B01)/图编辑(0x0B02)/语音下行(0x0C02)/媒体控制(0x0D01)全部设为
     * WRITE_ENCRYPTED，未加密时写入会被 GATT 层以 GATT_INSUFFICIENT_ENCRYPTION 或
     * GATT_AUTH_FAIL 拒绝，表现为"图传第一包就失败"。
     * 设备无 IO 能力(Just Works)，配对过程无用户交互，通常数百毫秒内完成。
     * 等待超时不阻断流程，仅记录日志——个别 ROM 可能不回调配对广播。
     */
    private suspend fun ensureBonded(device: BluetoothDevice): Boolean {
        if (device.bondState == BluetoothDevice.BOND_BONDED) return true
        val ch = Channel<Boolean>(capacity = Channel.CONFLATED)
        bondStateChannel = ch
        return try {
            if (!device.createBond()) {
                Log.w(TAG, "createBond() 调用失败，继续服务发现")
                return false
            }
            withTimeoutOrNull(bondTimeoutMs) {
                while (!ch.receive()) { /* 直到收到 BOND_BONDED */ }
                true
            } ?: run {
                Log.w(TAG, "等待绑定超时(${bondTimeoutMs}ms)，继续服务发现")
                false
            }
        } finally {
            bondStateChannel = null
        }
    }

    private val binder = LocalBinder()
    inner class LocalBinder : Binder() {
        fun getService(): BleService = this@BleService
    }

    // 重连计数器
    private val reconnectCount = AtomicInteger(0)
    // 用户主动断开标志：true 时断开不触发自动重连
    @Volatile private var userDisconnect = false
    // 最近一次尝试的 MAC（自动重连用）
    @Volatile private var lastTargetMac: String? = null

    // -------------------- Service 生命周期 --------------------

    override fun onBind(intent: Intent?): IBinder = binder

    override fun onCreate() {
        super.onCreate()
        createNotificationChannel()
        startForegroundCompat()
        bluetoothAdapter = (getSystemService(BLUETOOTH_SERVICE) as BluetoothManager).adapter
        // 监听配对状态：固件敏感特征要求加密链路，需等绑定完成再写入
        ContextCompat.registerReceiver(
            this, bondReceiver,
            IntentFilter(BluetoothDevice.ACTION_BOND_STATE_CHANGED),
            ContextCompat.RECEIVER_NOT_EXPORTED
        )
        // 自动重连：从 DataStore 加载上次 MAC，后台静默尝试连接
        scope.launch {
            val prefs = settingsDataStore.data.first()
            val mac = prefs[KEY_LAST_MAC]
            val name = prefs[KEY_LAST_NAME] ?: BleProtocol.DEVICE_NAME
            if (!mac.isNullOrBlank()) {
                lastTargetMac = mac
                Log.i(TAG, "自动重连上次设备：$name $mac")
                scheduleReconnect(mac, initialDelay = 1500L)
            }
        }
        // 通知推送：收集通知监听服务的 Flow → BLE 下发（P2.5: 迁入服务自身作用域,
        // 不再依赖 Activity 生命周期, 退后台/销毁后链路不断）
        scope.launch {
            // SharedFlow(replay=0) 不会重放历史值，无需再维护 firstNotify 去重状态
            BadgeNotificationListenerService.notifyFlow.collect { ev ->
                runCatching { pushNotification(ev.category, ev.text) }
            }
        }
    }

    override fun onDestroy() {
        userDisconnect = true
        internalDisconnect()
        voiceManager.release()
        rssiJob?.cancel()
        reconnectJob?.cancel()
        // 注销配对广播（放在 scope.cancel() 之前，避免服务销毁后残留监听）
        runCatching { unregisterReceiver(bondReceiver) }
            .onFailure { Log.w(TAG, "注销配对广播失败: ${it.message}") }
        runCatching { gattDispatcher.close() }
        scope.cancel()
        super.onDestroy()
    }

    private fun startForegroundCompat() {
        val title = "吧唧 BLE 服务运行中"
        val text = when (val s = _state.value) {
            is BleState.Connected -> "已连接 ${s.deviceName}"
            is BleState.Scanning -> "正在扫描设备…"
            is BleState.Connecting -> "正在连接…"
            else -> "等待连接电子吧唧"
        }
        /* Android 13+ 缺少 POST_NOTIFICATIONS、或 14+ 前台服务类型被系统判定不合规时,
         * startForeground 会抛 SecurityException。若任其抛出, 服务会在启动阶段直接崩溃
         * 并断开 BLE, 表现为"一连上就闪退"。这里降级为仅记录日志, 保证 BLE 主功能可用。 */
        try {
            val n = buildNotification(title, text)
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
                startForeground(NOTIFICATION_ID, n,
                    ServiceInfo.FOREGROUND_SERVICE_TYPE_CONNECTED_DEVICE or
                            ServiceInfo.FOREGROUND_SERVICE_TYPE_SPECIAL_USE)
            } else {
                startForeground(NOTIFICATION_ID, n)
            }
        } catch (t: Throwable) {
            Log.w(TAG, "前台服务通知启动失败(缺少通知权限?): ${t.message}")
        }
    }

    // -------------------- 扫描 & 连接 --------------------

    /**
     * 用户主动取消扫描。
     *
     * 原先扫描一旦开始只能等 [SCAN_TIMEOUT_MS] 超时，期间按钮全部置灰、用户无法中断。
     * 这里停扫描 + 取消扫描协程（其子 timeoutJob 一并取消），状态回到 Disconnected，
     * 便于用户确认设备已亮屏广播后再次点击扫描。
     */
    fun cancelScan() {
        val scanning = _state.value is BleState.Scanning
        runCatching { bluetoothAdapter?.bluetoothLeScanner?.stopScan(scanCallback) }
        scanJob?.cancel()
        scanJob = null
        if (scanning) _state.value = BleState.Disconnected("已取消扫描")
    }

    fun scanAndConnect() {
        val adapter = bluetoothAdapter
        if (adapter == null || !adapter.isEnabled) {
            _state.value = BleState.Disconnected("蓝牙未启用")
            return
        }
        val cur = _state.value
        if (cur is BleState.Connected || cur is BleState.Connecting || cur is BleState.Scanning) return
        userDisconnect = false
        _state.value = BleState.Scanning
        val scanner = adapter.bluetoothLeScanner
        if (scanner == null) {
            _state.value = BleState.Disconnected("BluetoothLeScanner 不可用")
            return
        }
        reconnectJob?.cancel()   /* 重连等待期用户主动扫描: 停掉挂着的重连, 防双 GATT */
        gatt?.let { old -> runCatching { old.disconnect(); old.close() } }
        gatt = null
        scanJob?.cancel()
        scanJob = scope.launch {
            val timeoutJob = launch {
                delay(SCAN_TIMEOUT_MS)
                runCatching { scanner.stopScan(scanCallback) }
                if (_state.value is BleState.Scanning) {
                    _state.value = BleState.Disconnected(
                        "扫描超时，未找到 ${BleProtocol.DEVICE_NAME}。请确保吧唧屏幕亮屏处于广播状态。")
                }
            }
            runCatching {
                // P4.3 耗电: 前 3s 用 LOW_LATENCY 快速发现, 之后降为 BALANCED。
                // ScanFilter 按固件广播的 16-bit 服务 UUID 0x0B00 过滤,
                // 扫描不再全量接收(系统层过滤, 显著降低蓝牙芯片功耗)。
                val filter = ScanFilter.Builder()
                    .setServiceUuid(ParcelUuid(BleProtocol.SERVICE_IMAGE))
                    .build()
                scanner.startScan(listOf(filter),
                    ScanSettings.Builder()
                        .setScanMode(ScanSettings.SCAN_MODE_LOW_LATENCY)
                        .build(),
                    scanCallback)
            }.onFailure {
                _state.value = BleState.Disconnected("启动扫描失败: ${it.message}")
            }
            launch {
                delay(SCAN_LOW_LATENCY_MS)
                if (_state.value is BleState.Scanning) {
                    runCatching { scanner.stopScan(scanCallback) }
                    runCatching {
                        val filter = ScanFilter.Builder()
                            .setServiceUuid(ParcelUuid(BleProtocol.SERVICE_IMAGE))
                            .build()
                        scanner.startScan(listOf(filter),
                            ScanSettings.Builder()
                                .setScanMode(ScanSettings.SCAN_MODE_BALANCED)
                                .build(),
                            scanCallback)
                    }
                    Log.d(TAG, "扫描模式切换: LOW_LATENCY → BALANCED")
                }
            }
            timeoutJob.join()
        }
    }

    private val scanCallback = object : ScanCallback() {
        override fun onScanResult(callbackType: Int, result: ScanResult) {
            val device = result.device
            val name = device.name ?: result.scanRecord?.deviceName
            if (name == BleProtocol.DEVICE_NAME) {
                Log.i(TAG, "发现设备: $name (${device.address}), RSSI=${result.rssi}")
                runCatching { bluetoothAdapter?.bluetoothLeScanner?.stopScan(this) }
                scanJob?.cancel()
                connectToDevice(device, isReconnect = false)
            }
        }

        override fun onScanFailed(errorCode: Int) {
            Log.e(TAG, "BLE 扫描失败: errorCode=$errorCode")
            _state.value = BleState.Disconnected("扫描失败: errorCode=$errorCode")
        }
    }

    /** 诊断日志用: 反射读取 GATT 对象的协议栈句柄(公开 API 不暴露, 取不到返回 -1) */
    private fun handleOf(target: Any): Int = runCatching {
        target.javaClass.getDeclaredField("mHandle").apply { isAccessible = true }.getInt(target)
    }.getOrElse { -1 }

    private fun gattTarget(ch: BluetoothGattCharacteristic): String =
        "uuid=${ch.uuid} iid=${ch.instanceId} handle=${handleOf(ch)}"

    private fun gattTarget(d: BluetoothGattDescriptor): String =
        "desc=${d.uuid} owner=${d.characteristic?.uuid} handle=${handleOf(d)}"

    /**
     * 清空手机端 GATT 服务缓存(隐藏 API `BluetoothGatt#refresh`)。
     *
     * 固件升级新增特征后句柄布局整体变化, 但 Android 蓝牙栈按 MAC 缓存了上一次的服务表:
     *  - `getCharacteristic(0x1204)` 返回 null(现场日志 "未暴露 0x1204");
     *  - CCC/配置写入落到旧句柄, 被固件协议栈在进回调前拒绝
     *    (串口 "GATT_WRITE_NOT_PERMIT, handle 0060 / 006b")。
     * refresh 只丢弃缓存, 必须随后重新 `discoverServices()` 才能拿到新表。
     * 部分 ROM 在非 SDK 接口名单里屏蔽该隐藏方法, 此时返回 false 并交给用户侧重新配对。
     */
    private fun BluetoothGatt.refreshGattCache(): Boolean = runCatching {
        val m = BluetoothGatt::class.java.getDeclaredMethod("refresh")
        m.isAccessible = true
        m.invoke(this) as Boolean
    }.getOrElse {
        Log.w(TAG, "GATT 缓存刷新不可用: ${it.javaClass.simpleName}: ${it.message}")
        false
    }

    /** 服务表刷新后旧 characteristic 对象全部失效, 统一清空等待重新发现 */
    private fun clearDiscoveredCharacteristics() {
        charWrite = null; charEdit = null; charMediaCtrl = null
        charWifiCfg = null; charTimeSync = null; charDevInfo = null
        charVoiceTx = null; charVoiceRx = null; charNotifyText = null
        charAiCtrl = null; charAiState = null
        charNotifyAck = null; charCaptureUid = null
        charFileRead = null; charFileWrite = null; charExecUid = null
        charConfigWrite = null
        _capabilities.value = emptySet()
    }

    private fun connectToDevice(device: BluetoothDevice, isReconnect: Boolean = false) {
        _state.value = BleState.Connecting
        if (!isReconnect) reconnectCount.set(0)   /* 仅新扫描连接清零; 重连路径保持退避计数 */
        lastTargetMac = device.address
        cacheRefreshRetried = false   // 新链路: 允许一次缓存自愈
        // TRANSPORT_LE：强制 BLE，部分手机默认BREDR会失败
        gatt = device.connectGatt(this, false, gattCallback, BluetoothDevice.TRANSPORT_LE)
    }

    // -------------------- GATT 回调 --------------------

    private val gattCallback = object : BluetoothGattCallback() {
        override fun onConnectionStateChange(g: BluetoothGatt, status: Int, newState: Int) {
            when (newState) {
                BluetoothProfile.STATE_CONNECTED -> {
                    // status != SUCCESS 时即使 newState 是 CONNECTED, 链路实际不可用
                    // (典型 133), 此时 discoverServices 必然失败, 直接丢弃重连
                    if (status != BluetoothGatt.GATT_SUCCESS) {
                        Log.w(TAG, "GATT 连接异常(status=$status)，丢弃该链路并重连")
                        runCatching { g.close() }
                        handleUnexpectedDisconnect("连接异常 status=$status")
                        return
                    }
                    Log.i(TAG, "GATT 已连接(status=$status)")
                    scope.launch {
                        // 固件把图传/语音下行/媒体控制特征设为 WRITE_ENCRYPTED，
                        // 未绑定时先配对(Just Works，无用户交互)再发现服务，
                        // 否则写入会被 GATT 层以"加密不足"拒绝。
                        ensureBonded(g.device)
                        // 让固件侧并发发起的链路加密先就绪, 避免与发现服务竞争
                        delay(DISCOVER_SETTLE_MS)
                        var discovered = charWrite != null
                        var attempt = 0
                        while (!discovered && attempt < DISCOVER_ATTEMPTS) {
                            attempt++
                            val started = runCatching { g.discoverServices() }.getOrDefault(false)
                            if (!started) {
                                Log.w(TAG, "discoverServices 调用失败(第${attempt}次)")
                            } else {
                                discovered = withTimeoutOrNull(SERVICE_DISCOVERY_MS) {
                                    repeat(80) {
                                        if (charWrite != null) return@withTimeoutOrNull true
                                        delay(100)
                                    }
                                    false
                                } == true
                            }
                            if (!discovered && attempt < DISCOVER_ATTEMPTS) {
                                Log.w(TAG, "服务发现未完成(第${attempt}次)，重试")
                                delay(DISCOVER_RETRY_DELAY_MS)
                            }
                        }
                        if (!discovered && charWrite == null) {
                            Log.w(TAG, "服务发现失败(${DISCOVER_ATTEMPTS}次尝试)，断开重连")
                            runCatching { g.close() }
                            handleUnexpectedDisconnect("服务发现超时")
                        }
                    }
                }
                BluetoothProfile.STATE_DISCONNECTED -> {
                    val reason = "GATT 断开 (status=$status)"
                    Log.w(TAG, reason)
                    handleUnexpectedDisconnect(reason)
                }
            }
        }

        override fun onServicesDiscovered(g: BluetoothGatt, status: Int) {
            if (status != BluetoothGatt.GATT_SUCCESS) {
                // 首连/配对后这一帧失败很常见(133/137: 链路加密尚未就绪)。
                // 不立即断开, 交由 onConnectionStateChange 侧的重试逻辑再发起一次发现
                Log.w(TAG, "服务发现回调失败: status=$status，等待重试")
                return
            }
            // === 必选服务：图传 0x0B00 ===
            val imgService = g.getService(BleProtocol.SERVICE_IMAGE)
            if (imgService == null) {
                handleUnexpectedDisconnect("固件未暴露图片服务，版本过低？")
                return
            }
            charWrite = imgService.getCharacteristic(BleProtocol.CHAR_IMAGE_WRITE)
            charEdit = imgService.getCharacteristic(BleProtocol.CHAR_IMAGE_EDIT)
            if (charWrite == null || charEdit == null) {
                handleUnexpectedDisconnect("图传特征不完整")
                return
            }
            // === 可选服务：媒体 ===
            g.getService(BleProtocol.SERVICE_MEDIA)?.let {
                charMediaCtrl = it.getCharacteristic(BleProtocol.CHAR_MEDIA_CTRL)
            }
            // === 可选服务：语音 ===
            g.getService(BleProtocol.SERVICE_VOICE)?.let {
                charVoiceTx = it.getCharacteristic(BleProtocol.CHAR_VOICE_TX)
                charVoiceRx = it.getCharacteristic(BleProtocol.CHAR_VOICE_RX)
                charAiCtrl = it.getCharacteristic(BleProtocol.CHAR_VOICE_AI_CTRL)
                charAiState = it.getCharacteristic(BleProtocol.CHAR_VOICE_AI_STATE)
            }
            // === 可选服务：WiFi / 时间 / 设备信息（固件未实现则为null，调用处null安全降级） ===
            g.getService(BleProtocol.SERVICE_WIFI_CFG)?.let {
                charWifiCfg = it.getCharacteristic(BleProtocol.CHAR_WIFI_CFG_WRITE)
            }
            g.getService(BleProtocol.SERVICE_TIME_SYNC)?.let {
                charTimeSync = it.getCharacteristic(BleProtocol.CHAR_TIME_SYNC_WRITE)
            }
            g.getService(BleProtocol.SERVICE_DEV_INFO)?.let {
                charDevInfo = it.getCharacteristic(BleProtocol.CHAR_DEV_INFO_READ)
            }
            // === Phase 2 预留：通知推送 / NFC编辑 ===
            g.getService(BleProtocol.SERVICE_NOTIFY)?.let {
                charNotifyText = it.getCharacteristic(BleProtocol.CHAR_NOTIFY_TEXT)
                charNotifyAck = it.getCharacteristic(BleProtocol.CHAR_NOTIFY_ACK)
            }
            g.getService(BleProtocol.SERVICE_NFC_EDIT)?.let {
                charCaptureUid = it.getCharacteristic(BleProtocol.CHAR_CAPTURE_UID)
                charFileRead = it.getCharacteristic(BleProtocol.CHAR_FILE_READ)
                charFileWrite = it.getCharacteristic(BleProtocol.CHAR_FILE_WRITE)
                charExecUid = it.getCharacteristic(BleProtocol.CHAR_EXEC_UID)
            }
            // === v1.2 新增：设备配置（OTA 服务已于 2026-11-04 下线） ===
            g.getService(BleProtocol.SERVICE_CONFIG)?.let {
                charConfigWrite = it.getCharacteristic(BleProtocol.CHAR_CONFIG_WRITE)
            }
            /* ---- 陈旧 GATT 缓存自愈 (2026-11-05 上机问题) ----
             * 固件新增 0x1204 后句柄表整体变化, 但 Android 蓝牙栈按 MAC 缓存了旧服务表:
             * 这里会查不到 0x1204, 且随后的 CCC/配置写会落到旧句柄, 被固件在回调前拒绝
             * (串口 GATT_WRITE_NOT_PERMIT handle 0060/006b)。仅在"0x1200 存在但 0x1204
             * 缺失"时 refresh 一次并重新发现, 每连接最多一次, 不会无限循环。 */
            val nfcService = g.getService(BleProtocol.SERVICE_NFC_EDIT)
            if (shouldRefreshGattCache(nfcService != null, charExecUid != null, cacheRefreshRetried)) {
                cacheRefreshRetried = true
                Log.w(TAG, "0x1200 已发现但 0x1204 缺失: 疑似手机端 GATT 缓存陈旧, 尝试 refresh + 重新发现")
                if (g.refreshGattCache()) {
                    clearDiscoveredCharacteristics()
                    Log.i(TAG, "已清空旧服务表, 重新发起服务发现")
                    val restarted = runCatching { g.discoverServices() }.getOrDefault(false)
                    Log.i(TAG, "refresh 后 discoverServices: started=$restarted")
                    return
                }
                Log.e(TAG, "GATT 缓存刷新失败, 无法自愈: 请在系统蓝牙设置里取消配对本设备后重连")
            }
            // 诊断: 手机栈实际使用的 instanceId/句柄, 与固件启动日志(服务/特征句柄)可直接对照
            Log.i(TAG, "特征发现: exec=${charExecUid?.let { "${it.instanceId}/${handleOf(it)}" } ?: "null"}, " +
                "file_read=${charFileRead?.let { "${it.instanceId}/${handleOf(it)}" } ?: "null"}, " +
                "capture=${charCaptureUid?.let { "${it.instanceId}/${handleOf(it)}" } ?: "null"}, " +
                "config=${charConfigWrite?.let { "${it.instanceId}/${handleOf(it)}" } ?: "null"}")
            // 能力集上报：记录固件实际暴露的服务
            _capabilities.value = setOfNotNull(
                charWrite?.let { BleProtocol.shortOf(BleProtocol.SERVICE_IMAGE) },
                charVoiceTx?.let { BleProtocol.shortOf(BleProtocol.SERVICE_VOICE) },
                charMediaCtrl?.let { BleProtocol.shortOf(BleProtocol.SERVICE_MEDIA) },
                charWifiCfg?.let { BleProtocol.shortOf(BleProtocol.SERVICE_WIFI_CFG) },
                charTimeSync?.let { BleProtocol.shortOf(BleProtocol.SERVICE_TIME_SYNC) },
                charDevInfo?.let { BleProtocol.shortOf(BleProtocol.SERVICE_DEV_INFO) },
                charNotifyText?.let { BleProtocol.shortOf(BleProtocol.SERVICE_NOTIFY) },
                (charCaptureUid ?: charFileRead ?: charFileWrite)?.let {
                    BleProtocol.shortOf(BleProtocol.SERVICE_NFC_EDIT)
                },
                charConfigWrite?.let { BleProtocol.shortOf(BleProtocol.SERVICE_CONFIG) },
            )
            /* ---- 订阅 + MTU 协商：必须串行执行 ----
             * Android 同一 BluetoothGatt 上同一时刻只允许一个未完成的 GATT 操作。
             * 旧实现在本回调里 13ms 内连发 5 个 writeDescriptor + 1 个 requestMtu,
             * 实测只有第一个(0x1103)真正生效, 其余被静默丢弃 —— 其中 0x0B02 正是
             * 图传结果通道, 于是固件从不回传 RESUME / 校验结果, APP 只能靠 8s 超时
             * 降级判定。这里改为逐个发起并等待 onDescriptorWrite / onMtuChanged 回调。 */
            scope.launch(gattDispatcher) {
                val nfcReadSub = charFileRead?.let { g.subscribeNotify(it) } ?: false
                val nfcCapSub = charCaptureUid?.let { g.subscribeNotify(it) } ?: false
                Log.i(TAG, "NFC_EDIT 订阅: file_read=$nfcReadSub, capture_uid=$nfcCapSub")
                charNotifyAck?.let { g.subscribeNotify(it) }
                // 是否订阅成功决定 sendImage 末尾要不要等固件回传的校验结果
                imageResultSupported = charEdit?.let { g.subscribeNotify(it) } ?: false
                Log.i(TAG, "图传结果回传: ${if (imageResultSupported) "已订阅" else "订阅失败，将按超时判定"}")
                g.negotiateMtu()
                charVoiceTx?.let { g.subscribeNotify(it) }
                charAiState?.let { g.subscribeNotify(it) }
                finishConnection(g)
            }
        }

        override fun onMtuChanged(g: BluetoothGatt, mtu: Int, status: Int) {
            if (status == BluetoothGatt.GATT_SUCCESS && mtu > 23) {
                negotiatedMtu = mtu
                Log.i(TAG, "MTU 协商: $mtu")
            } else {
                negotiatedMtu = 23
                Log.w(TAG, "MTU 协商失败 status=$status mtu=$mtu, 回退 23")
            }
            mtuCb?.complete(status)   // 唤醒 negotiateMtu()
        }

        /** PHY 的实际落地值: 是"请求了 2M 到底有没有生效"的唯一证据 */
        override fun onPhyUpdate(g: BluetoothGatt, txPhy: Int, rxPhy: Int, status: Int) {
            DiagLog.i(TAG, "PHY 更新: tx=$txPhy rx=$rxPhy status=$status (1=1M 2=2M)")
        }

        /** 连接收尾：置 Connected、持久化 MAC、启动 RSSI 轮询、自动时间同步 */
        private fun finishConnection(g: BluetoothGatt) {
            if (gatt !== g) {
                Log.w(TAG, "finishConnection: gatt 已被断连清理, 忽略幻影连接")
                return
            }
            val name = g.device.name ?: BleProtocol.DEVICE_NAME
            val mac = g.device.address
            _state.value = BleState.Connected(name, mac, rssi = -1)
            persistLastDevice(name, mac)
            userDisconnect = false
            reconnectCount.set(0)
            rssiJob?.cancel()
            rssiJob = scope.launch {
                while (gatt != null && _state.value is BleState.Connected) {
                    runCatching { gatt?.readRemoteRssi() }
                    delay(RSSI_POLL_MS)
                }
            }
            startForegroundCompat()
            // 时间自动同步: 连接建立后主动把手机时间推给设备(0x0F01)，
            // 设备没有 WiFi 也能靠蓝牙保持时钟正确；深睡重启后 BLE 重连同样触发。
            // 设备特征要求加密链路，配对已在连接流程完成；稍等让加密协商稳定。
            scope.launch {
                delay(500)
                if (_state.value is BleState.Connected && gatt === g) {
                    runCatching { sendTimeSync() }
                }
                /* v1.4: 自动读取 0x1001，拿到 ble_caps 才能判断 0x1202 是否支持分片。
                 * 先等 0x0F01 写回调完成，避免与 readCharacteristic 竞争同一 GATT 队列
                 * (Android 同一时刻只允许一个未完成操作, 竞争会直接丢请求)。 */
                delay(400)
                if (_state.value is BleState.Connected && gatt === g) {
                    runCatching { readDeviceInfo() }
                }
            }
        }

        override fun onReadRemoteRssi(g: BluetoothGatt, rssi: Int, status: Int) {
            if (status == BluetoothGatt.GATT_SUCCESS) {
                val s = _state.value
                if (s is BleState.Connected) {
                    _state.value = s.copy(rssi = rssi)
                }
            }
        }

        override fun onCharacteristicChanged(
            g: BluetoothGatt,
            characteristic: BluetoothGattCharacteristic,
            value: ByteArray
        ) {
            handleNotify(characteristic.uuid, value)
        }

        /**
         * 旧版 2 参签名（Android 12/API 32 及以下系统只回调此版本；targetSdk 33+ 时
         * Android 13+ 系统只回调上面的新版签名，两版互不代理）。
         * 必须同时 override，否则 Android 9-12 设备上收不到任何 notify（语音上行全丢）。
         */
        @Suppress("DEPRECATION", "OverridingDeprecatedMember")
        override fun onCharacteristicChanged(
            g: BluetoothGatt,
            characteristic: BluetoothGattCharacteristic
        ) {
            handleNotify(characteristic.uuid, characteristic.value ?: return)
        }

        private fun handleNotify(uuid: UUID, value: ByteArray) {
            when (uuid) {
                /* v1.6: 0x0C04 AI 状态消息 → 控制器消费者协程; 0x0C02 上按 magic 分流
                 * VS(AI 上行) / VA(旧语音链路)，旧路径行为不变。 */
                BleProtocol.CHAR_VOICE_AI_STATE -> aiController.onStateNotify(value)
                BleProtocol.CHAR_VOICE_TX ->
                    if (BleProtocol.isVoiceStreamFrame(value)) {
                        aiController.onAudioNotify(value)
                    } else {
                        parseVoiceFrame(value)
                    }
                BleProtocol.CHAR_NOTIFY_ACK -> parseNotifyAck(value)
                BleProtocol.CHAR_IMAGE_EDIT -> parseImageResult(value)
                BleProtocol.CHAR_FILE_READ -> parseNfcFileReadNotify(value)
                BleProtocol.CHAR_CAPTURE_UID -> parseNfcCaptureUidNotify(value)
            }
        }

        /**
         * 解析 0x1201 file_read Notify：
         *  - 空包：EOF，拼接所有分片后 emit _nfcReadResult.success
         *  - data.size>=2 && data[0]==0xFD：status 包（读/写结果）。写结果走 _nfcWriteResult，读结果走 _nfcReadResult.failure
         *  - 其它：内容分片，append 到 ByteArrayOutputStream（防超过 NFC_READ_MAX_BYTES）
         * 说明：固件约定「写结果通过 file_read 通道 notify [0xFD, status]」，调用上下文由 _nfcWriteResult 是否在 pending(null) 状态区分。
         */
        private fun parseNfcFileReadNotify(data: ByteArray) {
            val svc = this@BleService  // 显式绑定外部 BleService, 消除成员/作用域歧义
            // 1) 空包 EOF → 发射读结果
            if (data.isEmpty()) {
                val buf: ByteArrayOutputStream? = svc.nfcReadBuffer
                if (buf != null) {
                    svc.nfcReadBuffer = null
                    val bytes: ByteArray = buf.toByteArray()
                    Log.i(TAG, "NFC file_read EOF: 收到 ${bytes.size} B")
                    svc._nfcReadResult.value = Result.success(bytes)
                } else if (svc._nfcReadResult.value == null) {
                    /* 空文件/文件不存在: 固件只回一个空包 EOF, 没有内容分片缓冲。
                     * 必须显式回 success(0 B), 否则 UI 的 readBusy 永远等不到结果（P2-04）。 */
                    Log.i(TAG, "NFC file_read EOF: 空文件, 回 success(0 B)")
                    svc._nfcReadResult.value = Result.success(ByteArray(0))
                } else {
                    Log.w(TAG, "NFC file_read EOF: 无缓冲且无挂起读, 忽略")
                }
                return
            }
            // 2) Status 包：[0xFD, status 1B]
            if (data.size >= 2 && data[0] == svc.NFC_STATUS_MAGIC) {
                val status = data[1].toInt() and 0xFF
                val msg = svc.nfcStatusString(status)
                Log.i(TAG, "NFC file_read status: 0xFD $msg")
                /* v1.5 exec_uid: 结果复用同一 [0xFD][code] 通道，有挂起执行时优先归还，
                 * 否则会被下面的读写结果分支当作"意外状态"污染 _nfcReadResult。 */
                if (svc.nfcExecPending.get()) {
                    svc.nfcExecPending.set(false)
                    svc._nfcExecResult.value = if (status == 0) {
                        Result.success(Unit)
                    } else {
                        Result.failure(IllegalStateException(svc.nfcExecStatusText(status)))
                    }
                    return
                }
                /* v1.4 分片会话: 所有状态(含成功)都交给发送协程统一处理,
                 * 因为 seq/错误的判定与"从 seq=0 重发"只发生在发送侧。
                 * 不能写进 _nfcWriteResult, 否则 UI 会先看到中间态失败。 */
                if (svc.nfcChunkActive.get()) {
                    svc.nfcChunkEvents?.trySend(status)
                    svc.nfcReadBuffer = null
                    return
                }
                if (status == 0) {
                    // OK：优先视为 writeNfcFile 成功（读成功的 EOF 走上面空包分支）
                    if (svc._nfcWriteResult.value == null) {
                        svc._nfcWriteResult.value = Result.success(Unit)
                    } else {
                        Log.w(TAG, "NFC status=OK 但 writeResult 已非 null, 可能是乱序; 不覆盖")
                    }
                } else {
                    val exc = IllegalStateException("NFC 错误 $msg")
                    // 挂起中的写优先于挂起中的读（写挂起返回写错误, 读挂起返回读错误, 都挂起返回读错误）
                    when {
                        svc._nfcWriteResult.value == null && svc._nfcReadResult.value == null ->
                            svc._nfcReadResult.value = Result.failure(exc)
                        svc._nfcWriteResult.value == null ->
                            svc._nfcWriteResult.value = Result.failure(exc)
                        else ->
                            svc._nfcReadResult.value = Result.failure(exc)
                    }
                    svc.nfcReadBuffer = null
                }
                return
            }
            // 3) 普通分片：追加到缓冲（朴素写法，避免 also/扩展函数作用域冲突）
            var buf: ByteArrayOutputStream? = svc.nfcReadBuffer
            if (buf == null) {
                buf = ByteArrayOutputStream(4096)
                svc.nfcReadBuffer = buf
            }
            if (buf.size() + data.size > svc.NFC_READ_MAX_BYTES) {
                svc.nfcReadBuffer = null
                Log.e(TAG, "NFC file_read 分片超过 ${svc.NFC_READ_MAX_BYTES} 上限, 丢弃已收")
                svc._nfcReadResult.value = Result.failure(
                    IllegalStateException("SIZE_LIMIT(超过 ${svc.NFC_READ_MAX_BYTES} 上限)"))
                return
            }
            buf.write(data)
        }

        /**
         * 解析 0x1203 capture_uid Notify：[uid_len 1B][UID raw bytes] → 转大写十六进制（与固件 uid_to_hex 同格式）
         */
        private fun parseNfcCaptureUidNotify(data: ByteArray) {
            if (data.isEmpty()) {
                Log.w(TAG, "NFC capture_uid: 空包忽略")
                return
            }
            val len = data[0].toInt() and 0xFF
            if (data.size < 1 + len) {
                Log.w(TAG, "NFC capture_uid: 数据不足 (len=$len, 实际=${data.size-1})")
                _nfcCapturedUid.value = ""
                return
            }
            val hex = buildString(capacity = len * 2) {
                val chars = "0123456789ABCDEF".toCharArray()
                for (i in 1..len) {
                    val b = data[i].toInt() and 0xFF
                    append(chars[b ushr 4])
                    append(chars[b and 0x0F])
                }
            }
            Log.i(TAG, "NFC capture_uid: ${hex} (len=$len)")
            _nfcCapturedUid.value = hex
        }

        /**
         * 上行语音重组：固件 voice_send_audio 首包带 VA 头（total_len=纯 PCM 总字节数），
         * 续传包为纯 PCM。旧实现把无 VA 头的续传包全部丢弃，导致上行只剩首包约 499 字节。
         */
        private fun parseVoiceFrame(data: ByteArray) {
            if (voiceRxExpectedTotal == 0) {
                // 等待新帧：必须以 VA 头开始
                if (data.size < BleProtocol.VOICE_HDR_SIZE) return
                if (data[0] != 0x56.toByte() || data[1] != 0x41.toByte()) return
                val total = (data[2].toInt() and 0xFF) or
                        ((data[3].toInt() and 0xFF) shl 8) or
                        ((data[4].toInt() and 0xFF) shl 16) or
                        ((data[5].toInt() and 0xFF) shl 24)
                val pcm = data.copyOfRange(BleProtocol.VOICE_HDR_SIZE, data.size)
                if (pcm.isNotEmpty()) voiceManager.feedUplinkPcm(pcm)
                if (total > pcm.size) {
                    voiceRxExpectedTotal = total
                    voiceRxGot = pcm.size
                }
            } else {
                // 续传包：纯 PCM。丢包后 total 永远凑不齐 → 上行永久错位,
                // 因此续传中检测到新的 VA 头则按新会话重新开始(固件有效 PCM
                // 首字节恰为 'V''A' 的概率可忽略)。
                if (data.size >= BleProtocol.VOICE_HDR_SIZE &&
                    data[0] == 0x56.toByte() && data[1] == 0x41.toByte()) {
                    voiceRxExpectedTotal = 0
                    voiceRxGot = 0
                }
                voiceManager.feedUplinkPcm(data)
                voiceRxGot += data.size
                if (voiceRxGot >= voiceRxExpectedTotal) {
                    voiceRxExpectedTotal = 0
                    voiceRxGot = 0
                }
            }
        }

        // OTA 进度/结果 notify 解析已于 2026-11-04 整体下线（仅保留 USB 烧录）。

        private fun parseNotifyAck(data: ByteArray) {
            if (data.size < 2) return
            val category = data[0].toInt() and 0xFF
            val status = data[1].toInt() and 0xFF
            Log.d(TAG, "通知 ACK: cat=$category status=$status (1=已显示)")
            _configResult.value = "notify_ack: cat=$category shown=$status"
        }

        /**
         * 图传结果 notify（0x0B02）:
         *   2B 帧 [0xFC][status 1B]                          -- 最终结果(旧格式)
         *   6B 帧 [0xFC][status 1B][offset 4B LE]            -- v1.3: RESUME/SEQ_ERROR 附带偏移
         */
        private fun parseImageResult(data: ByteArray) {
            if (data.isEmpty()) return
            val marker = data[0].toInt() and 0xFF
            /* v1.7: 0x0B02 notify 通道复用于三种新回执, 旧 APP 因只认 0xFC 不受影响 */
            if (marker == BleProtocol.IMG_TYPE_LIST) {
                handleFileListFrame(data)
                return
            }
            if (marker == BleProtocol.IMG_TYPE_READ) {
                handleReadFrame(data)
                return
            }
            if (marker == BleProtocol.IMG_TYPE_DELETE) {
                handleDeleteAck(data)
                return
            }
            if (data.size < 2) return
            if (marker != BleProtocol.ImageResult.MARKER) return
            val status = data[1].toInt() and 0xFF
            val offset = if (data.size >= 6) {
                (data[2].toInt() and 0xFF) or
                ((data[3].toInt() and 0xFF) shl 8) or
                ((data[4].toInt() and 0xFF) shl 16) or
                ((data[5].toInt() and 0xFF) shl 24)
            } else 0
            // RESUME: 头包握手应答, 交给 sendImage 中的 deferred, 不改变传输状态
            if (status == BleProtocol.ImageResult.RESUME) {
                Log.i(TAG, "固件 RESUME: 已有 $offset 字节, 断点续传")
                resumeDeferred?.complete(offset)
                return
            }
            val cur = _transferState.value
            if (cur !is TransferState.Sending) return
            if (status == BleProtocol.ImageResult.OK) {
                _transferState.value = TransferState.Success(
                    cur.filename, cur.totalBytes, System.currentTimeMillis() - transferStartMs)
                imageResultDeferred?.complete(true)
                Log.i(TAG, "固件校验通过，图片已写入 ${cur.filename}")
            } else {
                val hint = if (status == BleProtocol.ImageResult.SEQ_ERROR && data.size >= 6) {
                    " (固件已保留 $offset 字节进度, 点击重试将自动续传)"
                } else ""
                _transferState.value = TransferState.Failed(
                    cur.filename, "固件校验未通过: ${imageResultText(status)}$hint")
                imageResultDeferred?.complete(false)
                Log.e(TAG, "图传被固件拒绝 status=$status offset=$offset")
            }
        }

        private fun imageResultText(status: Int) = when (status) {
            BleProtocol.ImageResult.CRC_MISMATCH -> "CRC 校验失败（丢包或数据损坏）"
            BleProtocol.ImageResult.WRITE_FAILED -> "SD 卡写入失败"
            BleProtocol.ImageResult.INCOMPLETE -> "接收不完整"
            BleProtocol.ImageResult.OVERFLOW -> "数据溢出"
            BleProtocol.ImageResult.SEQ_ERROR -> "包序号不连续（丢包）"
            BleProtocol.ImageResult.NO_CRC -> "未收到 CRC 尾包"
            else -> "未知错误(status=$status)"
        }

        override fun onCharacteristicRead(
            g: BluetoothGatt,
            characteristic: BluetoothGattCharacteristic,
            value: ByteArray,
            status: Int
        ) {
            if (status != BluetoothGatt.GATT_SUCCESS) {
                Log.w(TAG, "特征读取失败: ${characteristic.uuid} status=$status")
                return
            }
            handleReadValue(characteristic, value)
        }

        /** 旧版 3 参读回调（Android 12 及以下只回调此版本） */
        @Suppress("DEPRECATION", "OverridingDeprecatedMember")
        override fun onCharacteristicRead(
            g: BluetoothGatt,
            characteristic: BluetoothGattCharacteristic,
            status: Int
        ) {
            if (status != BluetoothGatt.GATT_SUCCESS) return
            handleReadValue(characteristic, characteristic.value ?: return)
        }

        /**
         * GATT 写完成回调 —— 写令牌流水线真正的节奏来源。
         *
         * Android 要求同一 BluetoothGatt 上同一时刻只能有一个未完成的写操作; 即使
         * WRITE_TYPE_NO_RESPONSE, 系统也会在本地发送完成后回调本方法。旧实现**从不
         * 等待本回调**, 只靠 delay(2ms) 猜节奏 —— 连接间隔 15ms 时每连接事件只能发
         * 出几包, 2ms 远超链路真实能力, 请求持续超前, 最终被系统以
         * ERROR_GATT_WRITE_REQUEST_BUSY(201) 拒绝, 表现为"图传传到一半 status=201"。
         */
        override fun onCharacteristicWrite(
            g: BluetoothGatt,
            characteristic: BluetoothGattCharacteristic,
            status: Int
        ) {
            /* 诊断: 记录每次非逐包特征的写完成状态, 是"写请求是否真正被固件接受"的唯一 APP 侧证据。
             * 固件侧返回 GATT_WRITE_NOT_PERMIT 时, 这里会拿到 status=3。 */
            if (characteristic.uuid != BleProtocol.CHAR_IMAGE_WRITE || status != BluetoothGatt.GATT_SUCCESS) {
                Log.i(TAG, "GATT 写回调 ${gattTarget(characteristic)} status=$status")
            }
            if (status != BluetoothGatt.GATT_SUCCESS) {
                Log.w(TAG, "特征写入失败: ${characteristic.uuid} status=$status")
            }
            // 0x1204 执行写: 单独唤醒等待方, 写被拒可立即反馈, 不必等 6s 超时
            if (characteristic.uuid == BleProtocol.CHAR_EXEC_UID) {
                execWriteCb?.complete(status)
            }
            // 只回给当前注册令牌的特征, 避免并发的配置/时间同步写入误触发图传/NFC 分片的确认
            if (characteristic.uuid == activeWriteChar) {
                activeWriteToken?.trySend(status)
            }
            /* 0x0C02 语音/PTT 下行的写完成令牌: 写真正完成后才允许发下一帧(AI 与语音页各一份) */
            if (characteristic.uuid == BleProtocol.CHAR_VOICE_RX) {
                aiPacer.onWriteComplete(status)
                voicePacer.onWriteComplete(status)
            }
        }

        /**
         * CCC 描述符写入回调 —— 订阅是否真正生效的唯一可靠证据。
         *
         * 旧实现的 writeDescriptor 返回值只表示"入队", 不代表对端接受。
         * 若服务端把 CCC 设为 WRITE_ENCRYPTED 而链路加密尚未就绪, 这里会返回
         * GATT_INSUFFICIENT_ENCRYPTION(15) / GATT_AUTH_FAIL(137), 表现就是
         * "APP 以为订阅了、固件却从不回传 notify"。
         */
        override fun onDescriptorWrite(
            g: BluetoothGatt,
            descriptor: BluetoothGattDescriptor,
            status: Int
        ) {
            cccWriteCb?.complete(status)
            if (status != BluetoothGatt.GATT_SUCCESS) {
                Log.e(TAG, "CCC 写入回调异常: ${descriptor.characteristic.uuid} status=$status " +
                    "(15=INSUFFICIENT_ENCRYPTION 137=AUTH_FAIL)")
            }
        }

        private fun handleReadValue(characteristic: BluetoothGattCharacteristic, value: ByteArray) {
            when (characteristic.uuid) {
                BleProtocol.CHAR_DEV_INFO_READ -> {
                    val json = value.toString(Charsets.UTF_8)
                    _devInfoResult.value = json
                    // v1.4: 解析 "ble_caps"，bit0=BLE_CAP_NFC_CHUNK。缺失/非法按"未知"处理
                    val caps = BleProtocol.parseBleCaps(json)
                    if (caps >= 0) {
                        bleCaps = caps
                        Log.i(TAG, "设备能力 ble_caps=$caps, NFC分片=${caps and BleProtocolGen.BLE_CAP_NFC_CHUNK != 0}")
                    } else {
                        Log.w(TAG, "设备信息缺少 ble_caps 字段, 按不支持分片处理(回退整帧)")
                    }
                }
                else -> {
                    _configResult.value = value.toString(Charsets.UTF_8)
                }
            }
        }
    }

    // -------------------- 断连 & 自动重连 --------------------

    private fun handleUnexpectedDisconnect(reason: String) {
        // 清空引用
        clearDiscoveredCharacteristics()
        negotiatedMtu = 23             // 链路已断, 协商结果作废; 否则新连接 MTU 回调丢失时会沿用旧大值发包
        imageResultSupported = false   // 重连后需重新订阅图传结果通知
        voiceRxExpectedTotal = 0
        voiceRxGot = 0
        runCatching { gatt?.close() }
        gatt = null
        // 通知UI
        val mac = lastTargetMac
        val name = BleProtocol.DEVICE_NAME
        val shouldReconnect = !userDisconnect && !mac.isNullOrBlank()
                && reconnectCount.get() < RECONNECT_MAX
        _state.value = BleState.Disconnected(reason, autoReconnecting = shouldReconnect)
        // 链路已断: 分片会话不可能再收到回包, 立刻唤醒发送协程退出并释放互斥锁
        abortNfcChunkSession()
        bleCaps = -1
        // 链路已断: AI 会话不可达, 直接回 Idle（重连后由设备重新 SESSION_BEGIN）
        runCatching { aiController.onBleDisconnected() }
        voiceManager.stopRecording()
        voiceManager.stopPlayback()
        startForegroundCompat()
        // 触发指数退避重连
        if (shouldReconnect) {
            val cnt = reconnectCount.incrementAndGet()
            // 指数退避：3s * 2^(cnt-1)，上限60s
            val base = 3000L
            val waitMs = min(60_000L, base * (1L shl (cnt - 1).coerceAtMost(5)))
            Log.i(TAG, "触发自动重连(第${cnt}次), 延迟${waitMs}ms")
            scheduleReconnect(mac!!, waitMs)
        } else {
            reconnectJob?.cancel()
        }
    }

    private fun scheduleReconnect(mac: String, initialDelay: Long) {
        reconnectJob?.cancel()
        reconnectJob = scope.launch {
            delay(initialDelay)
            val adapter = bluetoothAdapter
            if (adapter == null || !adapter.isEnabled) {
                /* 蓝牙已关: 走 handleUnexpectedDisconnect 会再次调度重连 → 3s 死循环。
                 * 这里直接终止重连流程, 等用户开蓝牙后手动/首次扫描恢复。 */
                reconnectJob = null
                _state.value = BleState.Disconnected("蓝牙已关闭，已停止自动重连", autoReconnecting = false)
                return@launch
            }
            if (userDisconnect) return@launch
            val device = runCatching { adapter.getRemoteDevice(mac) }.getOrNull()
            if (device == null) {
                handleUnexpectedDisconnect("MAC $mac 无效")
                return@launch
            }
            _state.value = BleState.Connecting
            connectToDevice(device, isReconnect = true)
        }
    }

    fun disconnect() {
        userDisconnect = true
        reconnectJob?.cancel()
        internalDisconnect()
        _state.value = BleState.Idle
    }

    private fun internalDisconnect() {
        enableVoiceNotify(false)
        runCatching { bluetoothAdapter?.bluetoothLeScanner?.stopScan(scanCallback) }
        scanJob?.cancel()
        gatt?.let {
            runCatching { it.disconnect() }
            runCatching { it.close() }
        }
        gatt = null
        clearDiscoveredCharacteristics()
        cacheRefreshRetried = false
        // NFC 编辑器: 断开清理三路结构化结果与缓冲, 避免重连后读到旧值 (与固件 DISCONNECT_EVT 自动 stop_capture 对称)
        abortNfcChunkSession()   // 链路已断, 只唤醒协程退出, 不再写 ABORT
        negotiatedMtu = 23                        // 同 handleUnexpectedDisconnect: 协商结果随连接失效
        bleCaps = -1                              // 能力位随连接失效, 重连后重新读 0x1001
        _nfcReadResult.value = null
        _nfcWriteResult.value = null
        _nfcCapturedUid.value = null
        _nfcExecResult.value = null
        nfcExecPending.set(false)
        if (nfcReadBuffer != null) { try { nfcReadBuffer!!.reset() } finally { nfcReadBuffer = null } } else { nfcReadBuffer = null }
        rssiJob?.cancel()
    }

    private fun persistLastDevice(name: String, mac: String) {
        scope.launch {
            settingsDataStore.edit {
                it[KEY_LAST_MAC] = mac
                it[KEY_LAST_NAME] = name
            }
        }
    }

    // -------------------- 图传：固件 P0(C1) 防御 + 吞吐优化 --------------------

    /**
     * 推送图片到设备 (v1.3: 支持断点续传)
     *
     * 流程:
     *   1. 发 v1.3 头包(27B, flags=RESUME_CAPABLE)
     *   2. 等固件 RESUME(offset) 应答(超时按 0 = 从头传)
     *   3. 从 offset 起按 seq=0 连续发送数据包, 末包 isEnd
     *   4. 发 CRC 尾包(整文件 CRC32), 等固件最终结果
     *
     * 防御项：
     * - imageSize 不在 MIN..MAX 5MB 时，直接拒绝入队
     * - 使用协商 MTU 计算单包 payload（协商失败自动重试一次，仍失败回退保守值）
     * - 每写入间隔用 Channel+协程 delay(WRITE_TOKEN_MS)，替代 Thread.sleep
     * - 传输中途若连接断开立即停止
     */
    fun sendImage(filename: String, imageData: ByteArray) {
        val safeFilename = filename.take(BleProtocol.FILENAME_MAX)
        /* 发送侧兜底校验: 非法名(空串/以 '.' 开头/含空格等)固件 img_filename_valid() 会直接拒绝,
         * 但回调只给"传输失败", 用户无从判断是名字问题。这里提前失败并给出明确原因。 */
        if (!BleProtocol.isFilenameSafe(safeFilename)) {
            _transferState.value = TransferState.Failed(
                safeFilename, "文件名非法: ${safeFilename.ifBlank { "(空)" }} (仅允许字母/数字/_/-/. 且不能以 . 开头)")
            return
        }
        val g = gatt; val ch = charWrite
        if (g == null || ch == null) {
            _transferState.value = TransferState.Failed(safeFilename, "BLE 未连接")
            return
        }
        if (imageData.size !in BleProtocol.MIN_IMAGE_SIZE..BleProtocol.MAX_IMAGE_SIZE) {
            _transferState.value = TransferState.Failed(safeFilename,
                "图片大小非法 ${imageData.size} 字节 (允许 ${BleProtocol.MIN_IMAGE_SIZE}-${BleProtocol.MAX_IMAGE_SIZE})")
            return
        }
        // v1.3 头包 27B + ATT 3B 头: MTU 不足时头包都写不进去, 直接拒绝而非让固件收到残包
        if (negotiatedMtu < BleProtocolGen.IMG_HDR_V13_SIZE + 3) {
            _transferState.value = TransferState.Failed(safeFilename,
                "MTU 过小(${negotiatedMtu})，无法开始传输，请重连设备后重试")
            return
        }
        runTransfer(
            onBusy = { _transferState.value = TransferState.Failed(safeFilename, "已有传输在进行中，请稍候") }
        ) {
            val payload = dataPayloadPerPacket
            val startMs = System.currentTimeMillis()
            transferStartMs = startMs
            val imageBytesTotal = imageData.size
            _transferState.value = TransferState.Sending(safeFilename, 0.01f, 0, imageBytesTotal, 0)

            // P3.4: 图传整体超时 (30s 基准 + 90s/MB, 保证小图不会等太久, 大图留有 BLE 慢速余量)
            val overallTimeoutMs = IMG_XFER_BASE_MS +
                    ((imageBytesTotal.toLong() * IMG_XFER_PER_MB_MS) / (1024 * 1024))
            val done = g.withHighConnPriority {
                withTimeoutOrNull(overallTimeoutMs) {
                    doSendImageBody(g, ch, safeFilename, imageBytesTotal, imageData, payload, startMs)
                }
            }
            if (done == null) {
                Log.e(TAG, "图传整体超时(${overallTimeoutMs}ms): $safeFilename")
                if (_transferState.value is TransferState.Sending || _transferState.value == TransferState.Idle) {
                    _transferState.value = TransferState.Failed(safeFilename,
                        "图传整体超时(${overallTimeoutMs / 1000}s), 请检查连接并重试")
                }
            }
        }
    }

    /**
     * P3.4 抽出: 图传主体 (头包握手 / 数据包循环 / CRC 尾包 / 等待固件校验结果)
     * @return true 表示流程已收尾(状态已在内部设置); false 表示入口级失败(调用方决定)
     */
    private suspend fun doSendImageBody(
        g: BluetoothGatt,
        ch: BluetoothGattCharacteristic,
        safeFilename: String,
        imageBytesTotal: Int,
        imageData: ByteArray,
        payload: Int,
        startMs: Long
    ): Boolean {
        // 1. v1.3 头包 + 2. RESUME 握手
        var resumeDef = CompletableDeferred<Int>()
        resumeDeferred = resumeDef
        var writeFail = false
        // 结果等待槽必须在 CRC 尾包写入前注册: 固件可能在写回调返回前就发出 0xFC 结果, 晚注册会错过并白等超时
        var resultDef: CompletableDeferred<Boolean>? = null
        try {
            val st = g.safeWrite(ch, BleProtocol.buildHeaderV13(safeFilename, imageBytesTotal),
                BluetoothGattCharacteristic.WRITE_TYPE_NO_RESPONSE)
            if (st != BluetoothGatt.GATT_SUCCESS) {
                _transferState.value = TransferState.Failed(safeFilename, "头包写入失败 status=$st")
                writeFail = true
            }
        } finally {
            if (writeFail) resumeDeferred = null
        }
        if (writeFail) return false
        var resumeOffset = runCatching {
            withTimeoutOrNull(IMAGE_RESUME_WAIT_MS) { resumeDef.await() }
        }.getOrNull()
        if (resumeOffset == null) {
            Log.w(TAG, "未收到 RESUME(${IMAGE_RESUME_WAIT_MS}ms), 重发头包重试握手")
            resumeDef = CompletableDeferred()
            resumeDeferred = resumeDef
            val st2 = g.safeWrite(ch, BleProtocol.buildHeaderV13(safeFilename, imageBytesTotal),
                BluetoothGattCharacteristic.WRITE_TYPE_NO_RESPONSE)
            resumeOffset = if (st2 == BluetoothGatt.GATT_SUCCESS) runCatching {
                withTimeoutOrNull(IMAGE_RESUME_WAIT_MS) { resumeDef.await() }
            }.getOrNull() else null
        }
        resumeOffset = resumeOffset ?: 0
        resumeDeferred = null
        if (resumeOffset > imageBytesTotal) {
            _transferState.value = TransferState.Failed(safeFilename,
                "续传偏移异常($resumeOffset > $imageBytesTotal), 请重试")
            return true
        }
        if (resumeOffset > 0) {
            Log.i(TAG, "断点续传: 跳过前 $resumeOffset 字节 (${imageBytesTotal - resumeOffset} 待传)")
        }

        // 3. 数据包 (从 resumeOffset 起)
        val writeToken = Channel<Int>(capacity = IMG_WRITE_TOKENS)
        try {
            activeWriteToken = writeToken       // 注册到 onCharacteristicWrite, 由真实写完成发令牌
            activeWriteChar = ch.uuid
            repeat(IMG_WRITE_TOKENS) { writeToken.trySend(BluetoothGatt.GATT_SUCCESS) }
            var seq = 0
            var offset = resumeOffset
            var bytesReported = 0
            var lastReportMs = System.currentTimeMillis()
            var tokenWarned = false   // 令牌超时警告只打一次, 避免刷屏

            while (offset < imageBytesTotal) {
                if (_state.value !is BleState.Connected) {
                    _transferState.value = TransferState.Failed(safeFilename,
                        "连接已断开 (进度 $offset/$imageBytesTotal 已保留, 重试可续传)")
                    return true
                }
                // P3.4: 单包写令牌超时. GATT 回调一般毫秒级返回, 2s 未到即卡死
                val got = withTimeoutOrNull(WRITE_TOKEN_RECV_MS) { writeToken.receiveCatching().getOrNull() }
                if (got == null) {
                    /* 降级而不是判失败: WRITE_TYPE_NO_RESPONSE 在不少 ROM 上不回调
                     * onCharacteristicWrite, 此时退回定时推进(比直接失败可靠)。
                     * 只打印首次, 否则每包一条会把 logcat 刷满。 */
                    if (!tokenWarned) {
                        tokenWarned = true
                        Log.w(TAG, "写完成回调超时(${WRITE_TOKEN_RECV_MS}ms), 降级为定时推进 " +
                            "(起始 offset=$offset, 后续同类不再重复打印)")
                    }
                    delay(WRITE_TOKEN_MS)
                }
                val chunkLen = min(payload, imageBytesTotal - offset)
                val isEnd = (offset + chunkLen) >= imageBytesTotal
                val pkt = BleProtocol.buildDataPacket(seq, isEnd, imageData, offset, chunkLen)
                /* 系统忙(201)/链路拥塞(143): 退避重试当前包, 不推进 offset */
                val st = g.writeWithBackoff(ch, pkt)
                if (st != BluetoothGatt.GATT_SUCCESS) {
                    _transferState.value = TransferState.Failed(safeFilename,
                        "写入失败 (offset=$offset status=$st)")
                    return true
                }
                offset += chunkLen
                seq = (seq + 1) and 0xFF
                bytesReported += chunkLen
                val now = System.currentTimeMillis()
                val dt = now - lastReportMs
                val bps = if (dt >= 200) {
                    val actual = (bytesReported.toDouble() / dt * 1000).toInt()
                    lastReportMs = now; bytesReported = 0
                    actual
                } else 0
                if (dt >= 200 || isEnd) {
                    _transferState.value = TransferState.Sending(
                        safeFilename, offset.toFloat() / imageBytesTotal,
                        offset, imageBytesTotal, bps)
                }
                /* 令牌不再由这里自行发放(那是盲猜节奏, 会导致 201 BUSY),
                 * 改由 onCharacteristicWrite 在本次写真正完成后补发。 */
            }

            // 4. CRC 尾包
            resultDef = if (imageResultSupported) CompletableDeferred<Boolean>().also { imageResultDeferred = it } else null
            val stCrc = g.writeWithBackoff(ch, BleProtocol.buildImageCrcTrailer(imageData))
            val elapsed = System.currentTimeMillis() - startMs
            /* 日志必须在失败分支之前打印: 旧代码把 Log 放在 if 之后, 尾包撞 201 时
             * 只置 Failed 状态不打日志, 排查时看到的是"数据发完了却无任何结果"的空白。 */
            Log.i(TAG, "数据发送完毕: $safeFilename, ${imageBytesTotal}B(本次 ${imageBytesTotal - resumeOffset}B), " +
                "耗时${elapsed}ms, CRC尾包 status=$stCrc")
            if (stCrc != BluetoothGatt.GATT_SUCCESS) {
                Log.e(TAG, "CRC 尾包写入失败 status=$stCrc (固件将等待 3s 后降级按无校验落盘)")
                _transferState.value = TransferState.Failed(safeFilename, "CRC 尾包写入失败 status=$stCrc")
                return true
            }
            val rd = resultDef
            if (rd != null) {
                // 固件结果到达即返回, 不再固定睡满 8s (成功时 UI 早已是 Success, 只留协程占锁)
                val got = withTimeoutOrNull(imageResultTimeoutMs) { rd.await() }
                if (got == null && _transferState.value is TransferState.Sending) {
                    Log.w(TAG, "等待固件校验结果超时(${imageResultTimeoutMs}ms), 降级判定为成功")
                    _transferState.value = TransferState.Success(
                        safeFilename, imageBytesTotal, System.currentTimeMillis() - startMs)
                }
            } else {
                _transferState.value = TransferState.Success(safeFilename, imageBytesTotal, elapsed)
            }
            return true
        } finally {
            // 任何退出路径(含 CRC 写失败提前 return / 协程取消)都要摘掉结果等待槽, 避免下一次传输误用旧 deferred
            if (resultDef != null && imageResultDeferred === resultDef) imageResultDeferred = null
            if (activeWriteToken === writeToken) {
                activeWriteToken = null
                activeWriteChar = null
            }
            // P3.4: 任何退出路径都 cancel channel. 保证挂起 receive 立刻抛 CancellationException,
            // 不会因整体 withTimeoutOrNull 取消而继续挂住 channel 资源
            writeToken.cancel()
        }
    }

    fun switchImage(filename: String) = sendEditPacket(filename, BleProtocol.TYPE_EDIT_SWITCH)
    fun deleteImage(filename: String) = sendEditPacket(filename, BleProtocol.TYPE_EDIT_DELETE)

    // -------------------- v1.7 设备文件: 列表 / 读取 / 删除 --------------------

    /** 请求 /sdcard 根目录列表(不按扩展名过滤); 结果经 deviceFiles 回传, null 表示请求中/未加载 */
    fun requestFileList(): Boolean {
        if (readSession != null) {
            Log.w(TAG, "读文件进行中, 暂不请求列表")
            return false
        }
        deviceFileList.clear()
        _deviceFiles.value = null
        return sendEditPacket("", BleProtocol.IMG_TYPE_LIST)
    }

    /** 读取设备文件到应用私有目录 files/device_files; 进度见 fileRead, 完成后可分享 */
    fun readDeviceFile(name: String): Boolean {
        if (!BleProtocol.isFilenameSafe(name)) return false
        if (readSession != null) {
            Log.w(TAG, "已有读会话进行中, 忽略 $name")
            return false
        }
        val dir = java.io.File(filesDir, "device_files").apply { mkdirs() }
        val f = java.io.File(dir, name)
        val out = try {
            java.io.BufferedOutputStream(java.io.FileOutputStream(f), 16 * 1024)
        } catch (e: Exception) {
            _fileRead.value = FileReadState.Failed(name, "无法创建本地文件：${e.message}")
            return false
        }
        readSession = ReadSession(name, f, out)
        _fileRead.value = FileReadState.Running(name, 0, null, 0)
        val ok = sendEditPacket(name, BleProtocol.IMG_TYPE_READ)
        if (!ok) {
            abortRead("发送读请求失败")
        }
        return ok
    }

    /** 中止当前读会话(固件收到 ABORT 后停止发送) */
    fun cancelRead() {
        val s = readSession ?: return
        sendReadAck(s.expectedSeq, BleProtocol.IMG_READ_ACK_ABORT)
        abortRead("已取消")
    }

    /** 删除设备文件; 结果经 deleteEvents 回传 */
    fun deleteDeviceFile(name: String) = sendEditPacket(name, BleProtocol.IMG_TYPE_DELETE)

    private fun handleDeleteAck(data: ByteArray) {
        if (data.size < 2) return
        val st = data[1].toInt() and 0xFF
        val nm = String(data, 2, min(BleProtocol.IMG_EDIT_NAME_MAX, data.size - 2), Charsets.UTF_8)
            .trimEnd('\u0000')
        _deleteEvents.tryEmit(DeleteResult(nm, st))
        Log.i(TAG, "删除回执: $nm status=$st")
    }

    /** [0xF2][seq][isLast][count][entry...], entry = [name 23B][size u32 LE] */
    private fun handleFileListFrame(data: ByteArray) {
        if (data.size < 4) return
        val last = (data[2].toInt() and 0xFF) != 0
        val count = data[3].toInt() and 0xFF
        val entry = BleProtocol.IMG_EDIT_NAME_MAX + 4
        var p = 4
        for (i in 0 until count) {
            if (p + entry > data.size) break
            val nm = String(data, p, BleProtocol.IMG_EDIT_NAME_MAX, Charsets.UTF_8)
                .trimEnd('\u0000')
            val q = p + BleProtocol.IMG_EDIT_NAME_MAX
            val sz = (data[q].toLong() and 0xFF) or
                     ((data[q + 1].toLong() and 0xFF) shl 8) or
                     ((data[q + 2].toLong() and 0xFF) shl 16) or
                     ((data[q + 3].toLong() and 0xFF) shl 24)
            if (nm.isNotEmpty()) deviceFileList.add(DeviceFile(nm, sz))
            p += entry
        }
        if (last) {
            _deviceFiles.value = deviceFileList.toList()
            Log.i(TAG, "设备文件列表: ${deviceFileList.size} 项")
        }
    }

    /** 读数据帧: [0xF3][seq][flags][offset u32][len u16][payload][crc32 u32] */
    private fun handleReadFrame(data: ByteArray) {
        val s = readSession ?: return
        if (data.size < BleProtocol.IMG_READ_OVERHEAD) return
        val seq = data[1].toInt() and 0xFF
        val flags = data[2].toInt() and 0xFF
        if (flags and BleProtocol.IMG_READ_ERR_FLAG != 0) {
            abortRead(readErrText(flags and 0x7F))
            return
        }
        val off = le32(data, 3)
        val len = (data[7].toInt() and 0xFF) or ((data[8].toInt() and 0xFF) shl 8)
        if (data.size != BleProtocol.IMG_READ_OVERHEAD + len) {
            sendReadAck(seq, BleProtocol.IMG_READ_ACK_CRC)
            return
        }
        // CRC32 覆盖 type..payload(crc 字段之前的全部字节)
        val crcPos = 9 + len
        val crcWant = le32(data, crcPos)
        val crcGot = java.util.zip.CRC32().apply { update(data, 0, crcPos) }.value.toInt()
        if (crcGot != crcWant) {
            Log.w(TAG, "读帧 CRC 不符 seq=$seq")
            sendReadAck(seq, BleProtocol.IMG_READ_ACK_CRC)
            return
        }
        if (seq != s.expectedSeq) {
            // 固件重发的上一帧: 数据已落盘, 直接回 OK; 其它乱序情况要求重发
            val dup = ((seq + 1) and 0xFF) == s.expectedSeq
            sendReadAck(seq, if (dup) BleProtocol.IMG_READ_ACK_OK else BleProtocol.IMG_READ_ACK_CRC)
            return
        }
        if (off.toLong() != s.bytes) {
            Log.w(TAG, "读帧偏移不连续: off=$off expect=${s.bytes}")
            sendReadAck(seq, BleProtocol.IMG_READ_ACK_CRC)
            return
        }
        try {
            s.out.write(data, 9, len)
        } catch (e: Exception) {
            sendReadAck(seq, BleProtocol.IMG_READ_ACK_ABORT)
            abortRead("写入本地文件失败：${e.message}")
            return
        }
        s.bytes += len
        s.expectedSeq = (s.expectedSeq + 1) and 0xFF
        sendReadAck(seq, BleProtocol.IMG_READ_ACK_OK)

        val now = System.currentTimeMillis()
        if (flags and BleProtocol.IMG_READ_FLAG_LAST != 0) {
            finishRead()
        } else if (now - s.lastEmitMs >= 200) {
            s.lastEmitMs = now
            val elapsed = (now - s.startMs).coerceAtLeast(1)
            _fileRead.value = FileReadState.Running(
                s.name, s.bytes, null, (s.bytes * 1000 / elapsed).toInt())
        }
    }

    private fun sendReadAck(seq: Int, status: Int) {
        val g = gatt ?: return
        val ch = charEdit ?: return
        val p = byteArrayOf(
            BleProtocol.IMG_TYPE_READ_ACK.toByte(), seq.toByte(), status.toByte(), 0)
        scope.launch(gattDispatcher) {
            g.safeWrite(ch, p, BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT)
        }
    }

    private fun finishRead() {
        val s = readSession ?: return
        readSession = null
        runCatching { s.out.flush() }
        runCatching { s.out.close() }
        val ms = System.currentTimeMillis() - s.startMs
        _fileRead.value = FileReadState.Done(s.name, s.file, s.bytes, ms)
        Log.i(TAG, "读文件完成: ${s.name} ${s.bytes}B / ${ms}ms -> ${s.file.absolutePath}")
    }

    private fun abortRead(reason: String) {
        val s = readSession ?: return
        readSession = null
        runCatching { s.out.close() }
        runCatching { s.file.delete() }
        _fileRead.value = FileReadState.Failed(s.name, reason)
        Log.w(TAG, "读文件失败: ${s.name} -> $reason")
    }

    private fun readErrText(err: Int) = when (err) {
        BleProtocol.IMG_READ_ERR_NOT_FOUND -> "设备上不存在该文件"
        BleProtocol.IMG_READ_ERR_OPEN -> "打开失败（可能是目录或设备忙）"
        BleProtocol.IMG_READ_ERR_TOO_BIG -> "文件超过 32MB，暂不支持读回"
        BleProtocol.IMG_READ_ERR_SD -> "SD 卡不可用或读取失败"
        else -> "读取出错（err=$err）"
    }

    private fun le32(a: ByteArray, p: Int): Int =
        (a[p].toInt() and 0xFF) or
        ((a[p + 1].toInt() and 0xFF) shl 8) or
        ((a[p + 2].toInt() and 0xFF) shl 16) or
        ((a[p + 3].toInt() and 0xFF) shl 24)

    /** @return 是否已成功入队(连接可用且文件名合法); 实际写结果由固件回执/日志体现 */
    private fun sendEditPacket(filename: String, type: Int): Boolean {
        val g = gatt; val ch = charEdit
        if (g == null || ch == null) return false
        /* v1.7: 列表请求(0xF2)不需要文件名, 允许空串 */
        if (filename.isNotEmpty() && !BleProtocol.isFilenameSafe(filename)) {
            Log.w(TAG, "拒绝发送编辑包：文件名非法 \"$filename\"")
            return false
        }
        scope.launch(gattDispatcher) {
            val data = BleProtocol.buildEditPacket(filename.take(BleProtocol.FILENAME_MAX), type)
            // 防御 H4/M1：长度校验 24B
            if (data.size != BleProtocol.EDIT_PACKET_SIZE) {
                Log.w(TAG, "编辑包长度异常: ${data.size}")
                return@launch
            }
            val st = g.safeWrite(ch, data,
                BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT)
            Log.i(TAG, "编辑包 type=0x${type.toString(16)} name=$filename status=$st")
        }
        return true
    }

    // -------------------- 媒体控制 --------------------
    fun playVideo(videoName: String) = sendMediaCtrl(BleProtocol.MEDIA_CMD_PLAY, videoName)
    fun playAudio(audioName: String) = sendMediaCtrl(BleProtocol.MEDIA_CMD_PLAY_AUDIO, audioName)
    fun stopVideo() = sendMediaCtrl(BleProtocol.MEDIA_CMD_STOP)

    private fun sendMediaCtrl(cmd: Int, name: String = "") {
        val g = gatt; val ch = charMediaCtrl
        if (g == null || ch == null) {
            Log.w(TAG, "媒体控制服务不可用（固件版本过低？）")
            return
        }
        if ((cmd == BleProtocol.MEDIA_CMD_PLAY || cmd == BleProtocol.MEDIA_CMD_PLAY_AUDIO) &&
            !BleProtocol.isFilenameSafe(name)) {
            Log.w(TAG, "拒绝发送媒体控制：文件名非法 \"$name\"")
            return
        }
        scope.launch(gattDispatcher) {
            val data = BleProtocol.buildMediaCtrlPacket(cmd, name)
            /* 媒体控制是"单向命令": 固件不回应答, 0xF2/0xF3 也没有回执通道。
             * 用 NO_RESPONSE 省掉一次写响应(约 1 个连接间隔 15–30ms), 直接体现在
             * "点播放到设备出声"的启动延迟里; 入队失败仍由 safeWrite 的状态码反映。 */
            val st = g.safeWrite(ch, data,
                BluetoothGattCharacteristic.WRITE_TYPE_NO_RESPONSE)
            Log.i(TAG, "媒体控制 cmd=0x${cmd.toString(16)} name=$name st=$st")
        }
    }

    // -------------------- WiFi 配置 --------------------
    /**
     * 下发 WiFi 配置。
     *
     * @return 是否已成功入队；固件未暴露 0x0E00 或 GATT 未就绪时返回 false，
     *         调用方据此提示"未发送"，而不是无条件报成功。
     */
    fun sendWifiConfig(ssid: String, password: String): Boolean {
        val g = gatt; val ch = charWifiCfg
        if (g == null || ch == null) {
            Log.w(TAG, "WiFi配置服务不可用：固件暂未暴露 0x0E00，请先升级吧唧固件")
            _configResult.value = "wifi_cfg_error: service not exposed"
            return false
        }
        scope.launch(gattDispatcher) {
            try {
                val data = BleProtocol.buildWifiCfgPacket(ssid, password)
                // P0 安全：日志不再输出 SSID 明文，只输出长度
                Log.i(TAG, "下发 WiFi 配置: ssid_len=${data[0].toInt() and 0xFF}, pwd_len=${data.size - 1 - (data[0].toInt() and 0xFF)}")
                val st = g.safeWrite(ch, data,
                    BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT)
                Log.i(TAG, "WiFi 配置已发送 st=$st")
                _configResult.value = "wifi_cfg st=$st"
            } catch (e: Exception) {
                // P0 修复：原实现 require() 异常在协程内未捕获 → APP 崩溃
                Log.e(TAG, "WiFi 配置构建失败", e)
                _configResult.value = "wifi_cfg_error: ${e.message}"
            }
        }
        return true
    }

    // -------------------- 时间同步 --------------------
    fun sendTimeSync(timestampSec: Long = System.currentTimeMillis() / 1000) {
        val g = gatt; val ch = charTimeSync
        if (g == null || ch == null) {
            Log.w(TAG, "时间同步服务不可用：固件暂未暴露 0x0F00，请先升级吧唧固件")
            return
        }
        scope.launch(gattDispatcher) {
            val data = BleProtocol.buildTimeSyncPacket(timestampSec)
            val st = g.safeWrite(ch, data,
                BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT)
            Log.i(TAG, "时间同步 ts=$timestampSec st=$st")
        }
    }

    // -------------------- 设备信息 --------------------
    fun readDeviceInfo() {
        val g = gatt; val ch = charDevInfo
        if (g == null || ch == null) {
            Log.w(TAG, "设备信息服务不可用：固件暂未暴露 0x1000，请先升级吧唧固件")
            _devInfoResult.value = null
            return
        }
        _devInfoResult.value = null
        runCatching { g.readCharacteristic(ch) }
    }

    // -------------------- 通知推送 (Phase 2 预留) --------------------
    fun pushNotification(category: BleProtocol.NotifyCategory, text: String): Boolean {
        val g = gatt ?: return false
        val ch = charNotifyText ?: return false
        scope.launch(gattDispatcher) {
            val data = BleProtocol.buildNotifyPacket(category, text)
            g.safeWrite(ch, data, BluetoothGattCharacteristic.WRITE_TYPE_NO_RESPONSE)
        }
        return true
    }

    // -------------------- 设备配置 (v1.2 新增) --------------------

    /** 发送配置包到设备（带 CRC32 校验） */
    private fun writeConfigPacket(cmd: Int, payload: ByteArray): Boolean {
        val g = gatt ?: return false
        val ch = charConfigWrite
        if (ch == null) {
            Log.w(TAG, "设备配置服务不可用：固件暂未暴露 0x1400，请升级固件")
            _configResult.value = "config_service_unavailable"
            return false
        }
        scope.launch(gattDispatcher) {
            val data = BleProtocol.buildConfigPacket(cmd, payload)
            val st = g.safeWrite(ch, data,
                BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT)
            Log.i(TAG, "配置包 cmd=0x${cmd.toString(16)} len=${data.size} status=$st")
            _configResult.value = "cmd=$cmd st=$st"
        }
        return true
    }

    /** 设置屏幕亮度 (0..100) */
    fun setBrightness(brightness: Int) = writeConfigPacket(
        BleProtocol.ConfigCmd.BRIGHTNESS_SET,
        BleProtocol.buildBrightnessPayload(brightness)
    )

    /** 设置屏幕旋转 (0=0°, 1=90°, 2=180°, 3=270°) */
    fun setRotation(rotation: Int) = writeConfigPacket(
        BleProtocol.ConfigCmd.ROTATION_SET,
        BleProtocol.buildRotationPayload(rotation)
    )

    /** 设置主题色 (R,G,B 各 0..255) */
    fun setThemeColor(r: Int, g: Int, b: Int) = writeConfigPacket(
        BleProtocol.ConfigCmd.THEME_SET,
        BleProtocol.buildThemePayload(r, g, b)
    )

    /** 设置刷新模式 (0=全屏, 1=局刷) */
    fun setRefreshMode(mode: Int) = writeConfigPacket(
        BleProtocol.ConfigCmd.REFRESH_SET,
        BleProtocol.buildRefreshPayload(mode)
    )

    /** 蜂鸣提示 (durationMs: 0..65535) */
    /** 设置提示音音量 (0..100; 设备输出满幅硬顶 80%) */
    fun setVolume(volume: Int) = writeConfigPacket(
        BleProtocol.ConfigCmd.VOLUME_SET,
        BleProtocol.buildVolumePayload(volume)
    )

    /** 设置背光阈值: 无操作 dimSec 秒后调光至 dimPct%, offSec 秒后熄灭 */
    fun setBacklightTimeouts(dimSec: Int, offSec: Int, dimPct: Int) = writeConfigPacket(
        BleProtocol.ConfigCmd.BACKLIGHT_SET,
        BleProtocol.buildBacklightPayload(dimSec, offSec, dimPct)
    )

    /** 设置时钟制式 (true=24h) */
    fun setTimeFormat(use24h: Boolean) = writeConfigPacket(
        BleProtocol.ConfigCmd.TIME_FORMAT_SET,
        BleProtocol.buildTimeFormatPayload(use24h)
    )

    /** 设置闲置自动深睡超时 (分钟, 1..720) */
    fun setSleepTimeout(minutes: Int) = writeConfigPacket(
        BleProtocol.ConfigCmd.SLEEP_TIMEOUT_SET,
        BleProtocol.buildSleepTimeoutPayload(minutes)
    )

    fun beep(durationMs: Int = 200) = writeConfigPacket(
        BleProtocol.ConfigCmd.BEEP,
        BleProtocol.buildBeepPayload(durationMs)
    )

    /** 关机 */
    fun powerOff() = writeConfigPacket(BleProtocol.ConfigCmd.POWER_OFF, byteArrayOf())

    /** 重启 */
    fun reboot() = writeConfigPacket(BleProtocol.ConfigCmd.REBOOT, byteArrayOf())

    /** 读取固件版本 */
    fun readFirmwareVersion() {
        writeConfigPacket(BleProtocol.ConfigCmd.READ_FW_VERSION, byteArrayOf())
    }

    // -------------------- NFC 编辑服务 (Phase 2 预留) --------------------
    // 协议: 单一真源 ble_protocol.json v1.3, 服务 0x1200
    //   CHAR_FILE_READ  (0x1201): 读 NFC 映射文件, APP 下发文件名(≤22B ASCII) -> 固件 Notify 回来
    //   CHAR_FILE_WRITE (0x1202): 写 NFC 映射文件, 协议帧 = [4B 路径长度 LE][UTF-8 文件名][4B 内容长度 LE][内容]
    //   CHAR_CAPTURE_UID(0x1203): 单字节 0x01 -> 固件进入 UID 捕获模式, 下次刷卡 Notify 回来

    /**
     * 请求固件进入 NFC UID 捕获模式（一次性）。
     * 结果通过 [nfcCapturedUid] StateFlow 回传: 成功=UID大写十六进制; 超时未刷到=值仍为null, 调用方自行加超时兜底。
     * @return true=指令已下发, false=服务不可用/GATT 断开
     */
    fun requestNfcCapture(): Boolean {
        val g = gatt; val ch = charCaptureUid
        if (g == null || ch == null) {
            Log.w(TAG, "NFC 捕获不可用：固件未暴露 0x1200 capture_uid 特征")
            return false
        }
        // P2: 先 reset, 保证 collectLatest 判断的是"本次请求"的结果
        _nfcCapturedUid.value = null
        scope.launch(gattDispatcher) {
            val st = g.safeWrite(ch, byteArrayOf(0x01),
                BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT)
            Log.i(TAG, "NFC 捕获请求 st=$st")
            if (st != BluetoothGatt.GATT_SUCCESS) {
                _nfcCapturedUid.value = ""   // 空串代表下发失败, UI 可区分"未抓到"
            }
        }
        return true
    }

    /**
     * 按 UID 执行规则（0x1204 exec_uid，协议 v1.5）。
     *
     * 写入值：单卡 `UID`（4~20 位 HEX，含物理 UID 8/14/20 与卡内 `ID=` 伪 UID），COMBO `UID1+UID2`，纯 ASCII、无帧头。
     * 固件查找优先级与真实刷卡一致（COMBO→COUNT→CAROUSEL→RANDOM→WHEN→CHAIN→NORMAL），
     * 且会先取消当前动作（最新动作接管，会打断正在播放的音频/视频）。
     * 结果通过 [nfcExecResult] 异步回传；0 仅表示"已触发"。
     *
     * @param uidField 规则头部 UID 段（可含 '+'）
     * @return true=已下发；false=参数非法或服务不可用（原因已写入 [nfcExecResult]）
     */
    fun execNfcUid(uidField: String): Boolean {
        // 先 reset：StateFlow 按相等性合并，同名错误连续两次若不清空就不会触发 UI 回调
        _nfcExecResult.value = null
        val payload = BleProtocol.buildExecUidPayloadFromRule(uidField)
        if (payload == null) {
            _nfcExecResult.value = Result.failure(
                IllegalArgumentException("UID 格式非法（应为 4~20 位 HEX，COMBO 用 + 连接）")
            )
            return false
        }
        val g = gatt; val ch = charExecUid
        if (g == null || ch == null) {
            val nfcSvcPresent = g?.getService(BleProtocol.SERVICE_NFC_EDIT) != null
            Log.w(TAG, "NFC 执行不可用: 0x1204 未发现 (gatt=${g != null}, 0x1200 存在=$nfcSvcPresent)")
            _nfcExecResult.value = Result.failure(
                IllegalStateException(
                    "未发现执行特征 0x1204：固件可能未升级到 v1.5；若已升级，请到系统蓝牙设置里" +
                        "「取消配对」本设备后重新连接（手机缓存了旧服务表）"
                )
            )
            return false
        }
        nfcExecPending.set(true)
        scope.launch(gattDispatcher) {
            val ack = CompletableDeferred<Int>()
            execWriteCb = ack
            try {
                val st = g.safeWrite(ch, payload, BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT)
                Log.i(TAG, "NFC exec_uid 写请求 ${gattTarget(ch)} st=$st len=${payload.size}")
                if (st != BluetoothGatt.GATT_SUCCESS) {
                    nfcExecPending.set(false)
                    _nfcExecResult.value = Result.failure(
                        IllegalStateException("执行命令下发失败 (st=$st)")
                    )
                    return@launch
                }
                val cb = withTimeoutOrNull(NFC_EXEC_WRITE_ACK_MS) { ack.await() }
                Log.i(TAG, "NFC exec_uid 写回调 status=${cb ?: "无回调(继续等 notify)"}")
                /* 固件拒写(如 GATT_WRITE_NOT_PERMIT=3/INSUFFICIENT_ENCRYPTION=15)时立即反馈，
                 * 不必让用户干等 UI 的 6s 超时；cb==null 表示部分 ROM 不回调，继续等 [0xFD][code]。 */
                if (cb != null && cb != BluetoothGatt.GATT_SUCCESS) {
                    nfcExecPending.set(false)
                    _nfcExecResult.value = Result.failure(
                        IllegalStateException("执行命令被设备拒绝 (GATT status=$cb)")
                    )
                }
            } finally {
                if (execWriteCb === ack) execWriteCb = null
            }
        }
        return true
    }

    /** 0x1204 exec_uid 的错误码文案（0 表示已触发，不在此列） */
    private fun nfcExecStatusText(code: Int): String = when (code) {
        BleProtocolGen.NFCEDIT_ERR_NO_RULE -> "未命中规则，请先刷新规则列表"
        BleProtocolGen.NFCEDIT_ERR_BAD_UID ->
            "UID 格式非法（应为 4~20 位 HEX，COMBO 用 + 连接）"
        else -> "执行失败（错误码 $code）"
    }

    /**
     * 读取 NFC 映射文件 (如 nfc_map.txt / nfc_punch.log)。
     * 读取到的原始字节通过 [nfcReadResult] StateFlow 异步回传。
     * @return true=读请求已入队, false=服务不可用或参数非法
     */
    fun readNfcFile(filename: String): Boolean {
        val g = gatt; val ch = charFileRead
        if (g == null || ch == null) {
            Log.w(TAG, "NFC 文件读取不可用：固件未暴露 0x1200 file_read 特征")
            _nfcReadResult.value = Result.failure(IllegalStateException("SERVICE_UNAVAILABLE(0x1200 未暴露)"))
            return false
        }
        val nameBytes = filename.toByteArray(Charsets.UTF_8)
        if (nameBytes.isEmpty() || nameBytes.size > 22) {
            val e = IllegalArgumentException("filename length ${nameBytes.size} out of [1,22]")
            _nfcReadResult.value = Result.failure(e)
            return false
        }
        // P2: reset 结构化结果 + 缓冲 (保证不会读到上一次读遗留的分片)
        _nfcReadResult.value = null
        if (nfcReadBuffer != null) { try { nfcReadBuffer!!.reset() } finally { nfcReadBuffer = null } } else { nfcReadBuffer = null }
        scope.launch(gattDispatcher) {
            val st = g.safeWrite(ch, nameBytes,
                BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT)
            Log.i(TAG, "NFC 文件读取请求 name=$filename st=$st")
            if (st != BluetoothGatt.GATT_SUCCESS) {
                _nfcReadResult.value = Result.failure(IllegalStateException("WRITE_ST=$st"))
                if (nfcReadBuffer != null) { try { nfcReadBuffer!!.reset() } finally { nfcReadBuffer = null } } else { nfcReadBuffer = null }
            }
            // 注意: 内容由 0x1201 Notify 分片回传 (见 parseNfcFileReadNotify)
        }
        return true
    }

    /**
     * 写入 NFC 映射文件（仅允许 nfc_map.txt；白名单与固件 NFC_WHITELIST 一致）。
     * 写结果通过 [nfcWriteResult] StateFlow 异步回传。写成功后固件会自动 nfc_action_reload() 热重载。
     * 协议帧: [4B 路径长度 (小端)][UTF-8 文件名][4B 内容长度 (小端)][内容字节]
     * @return true=写请求已入队, false=入参/服务不合法
     */
    fun writeNfcFile(filename: String, content: ByteArray): Boolean {
        val g = gatt; val ch = charFileWrite
        if (g == null || ch == null) {
            Log.w(TAG, "NFC 文件写入不可用：固件未暴露 0x1200 file_write 特征")
            _nfcWriteResult.value = Result.failure(IllegalStateException("SERVICE_UNAVAILABLE(0x1200 未暴露)"))
            return false
        }
        val nameBytes = filename.toByteArray(Charsets.UTF_8)
        if (nameBytes.isEmpty() || nameBytes.size > 22) {
            _nfcWriteResult.value = Result.failure(
                IllegalArgumentException("filename length ${nameBytes.size} out of [1,22]"))
            return false
        }
        if (content.size > 64 * 1024) {
            _nfcWriteResult.value = Result.failure(
                IllegalArgumentException("content ${content.size} B > 64KB 上限"))
            return false
        }
        val frame = runCatching { BleProtocol.buildNfcFileFrame(nameBytes, content) }
            .getOrElse {
                _nfcWriteResult.value = Result.failure(IllegalArgumentException("NFC 帧构建失败: ${it.message}"))
                return false
            }
        // P2: reset 写结果
        _nfcWriteResult.value = null

        // 已有分片会话在跑时，任何新写入（即使碰巧能整帧装下）都幂等忽略，避免两个会话交叉
        if (nfcChunkActive.get()) {
            Log.w(TAG, "NFC 分片写入已在进行中，忽略重复请求")
            return true
        }

        /* v1.4: 单帧能装进一次 ATT 写入时保持原路径（MTU512→509B；MTU247→244B）。
         * 超过 ATT 上限才考虑分片；Android JNI 的 GATT_MAX_ATTR_LEN(512) 会截断超长 value，
         * 分片后每片 ≤ mtu-3(≤509) 永远不会触发该截断。 */
        val mtu = negotiatedMtu
        val attLimit = (mtu - 3).coerceAtLeast(1)
        if (frame.size <= attLimit) {
            scope.launch(gattDispatcher) {
                val st = g.safeWrite(ch, frame,
                    BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT)
                Log.i(TAG, "NFC 文件写入(整帧) name=$filename bytes=${content.size} st=$st")
                if (st != BluetoothGatt.GATT_SUCCESS) {
                    _nfcWriteResult.value = Result.failure(IllegalStateException("WRITE_ST=$st"))
                }
                // 结果 [0xFD,status] 会从 0x1201 Notify 通道回来 (parseNfcFileReadNotify 中填 _nfcWriteResult)
            }
            return true
        }

        // 能力位缺失/为 0：老固件不支持分片，按契约回退整帧（可能被 Android 截断，交给固件报错）
        val chunkCapable = bleCaps >= 0 && (bleCaps and BleProtocolGen.BLE_CAP_NFC_CHUNK) != 0
        if (!chunkCapable) {
            Log.w(TAG, "NFC 帧 ${frame.size}B 超过 MTU-3($attLimit)，但 ble_caps=${bleCaps} 未置 bit0；" +
                    "回退整帧（>512B 会被 Android JNI 截断）")
            scope.launch(gattDispatcher) {
                val st = g.safeWrite(ch, frame,
                    BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT)
                Log.i(TAG, "NFC 文件写入(整帧回退) name=$filename bytes=${content.size} st=$st")
                if (st != BluetoothGatt.GATT_SUCCESS) {
                    _nfcWriteResult.value = Result.failure(IllegalStateException("WRITE_ST=$st"))
                }
            }
            return true
        }

        // 同一时间只允许一个分片会话；重复点击直接忽略，避免发出第二个 session_id
        if (!nfcChunkActive.compareAndSet(false, true)) {
            Log.w(TAG, "NFC 分片写入已在进行中，忽略重复请求")
            return true
        }
        nfcAbortRequested = false
        nfcChunkEvents = Channel<Int>(capacity = 16)
        _nfcWriteResult.value = null
        val chunkMax = BleProtocol.nfcChunkMaxPayload(mtu)
        Log.i(TAG, "NFC 分片写入开始: name=$filename frame=${frame.size}B mtu=$mtu chunkMax=$chunkMax" +
                if (mtu <= 23) "（MTU 未协商，使用 BLE 默认 23 的保守值，10s 内可能无法完成，建议重连）" else "")
        scope.launch(gattDispatcher) {
            var locked = false
            try {
                if (!gattTransferMutex.tryLock()) {
                    _nfcWriteResult.value = Result.failure(IllegalStateException("BUSY(已有传输在进行中)"))
                    return@launch
                }
                locked = true
                writeNfcChunked(g, ch, frame, chunkMax)
            } finally {
                if (locked) {
                    // 取消/离开页面时在同一协程内补发一次 ABORT，保证不会与其他 GATT 写并发
                    if (nfcAbortRequested && gatt === g && _state.value is BleState.Connected) {
                        runCatching {
                            g.safeWrite(ch, BleProtocol.buildNfcChunkAbort(nfcSessionInUse),
                                BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT)
                        }
                        Log.i(TAG, "NFC 分片会话 ABORT session=$nfcSessionInUse")
                    }
                    gattTransferMutex.unlock()
                }
                nfcChunkActive.set(false)
                nfcChunkEvents = null
                nfcAbortRequested = false
            }
        }
        return true
    }

    /** 让界面在离开 NFC 编辑页/用户取消时调用：置位中止标志，发送协程会在下一检查点退出并补发 ABORT */
    fun cancelNfcFileWrite() {
        if (!nfcChunkActive.get()) return
        nfcAbortRequested = true
        nfcChunkEvents?.trySend(NFC_LOCAL_ABORT)
        Log.i(TAG, "NFC 分片写入收到取消请求")
    }

    /**
     * 分片发送主循环：失败后按固件错误码决定从 seq=0 整帧重发（最多 [NFC_CHUNK_MAX_RETRY] 次）。
     * 只有本函数会写 [_nfcWriteResult]，保证 UI 不会看到中间态。
     */
    private suspend fun writeNfcChunked(
        g: BluetoothGatt,
        ch: BluetoothGattCharacteristic,
        frame: ByteArray,
        chunkMax: Int
    ) {
        var retries = 0
        while (true) {
            if (nfcAbortRequested || gatt !== g || _state.value !is BleState.Connected) {
                _nfcWriteResult.value = Result.failure(IllegalStateException("CANCELLED(已取消)"))
                return
            }
            drainNfcChunkEvents()
            nfcSessionInUse = nextNfcSessionId()
            val code = sendNfcChunkedFrame(g, ch, frame, chunkMax)
            if (code == 0) {
                _nfcWriteResult.value = Result.success(Unit)
                Log.i(TAG, "NFC 分片写入成功 frame=${frame.size}B session=$nfcSessionInUse retries=$retries")
                return
            }
            if (code < 0) {
                _nfcWriteResult.value = Result.failure(IllegalStateException(nfcLocalCodeString(code)))
                Log.w(TAG, "NFC 分片写入本地失败: ${nfcLocalCodeString(code)}")
                return
            }
            val retry = BleProtocol.nfcChunkRetryDecision(code, retries, NFC_CHUNK_MAX_RETRY)
            Log.w(TAG, "NFC 分片失败 session=$nfcSessionInUse code=${nfcStatusString(code)} " +
                    "retry=$retry attempts=$retries")
            if (retry == BleProtocol.NfcChunkRetry.NONE) {
                _nfcWriteResult.value = Result.failure(IllegalStateException(nfcStatusString(code)))
                return
            }
            retries++
            when (retry) {
                BleProtocol.NfcChunkRetry.AFTER_BUSY_BACKOFF -> delay(NFC_CHUNK_BUSY_BACKOFF_MS)
                else -> delay(NFC_CHUNK_RETRY_SETTLE_MS)
            }
        }
    }

    /**
     * 发一整帧的所有分片并等待落盘结果。
     * @return 0=成功；>0=固件 NFCEDIT_ERR_*；[NFC_LOCAL_*]=APP 侧失败
     */
    private suspend fun sendNfcChunkedFrame(
        g: BluetoothGatt,
        ch: BluetoothGattCharacteristic,
        frame: ByteArray,
        chunkMax: Int
    ): Int {
        val startMs = SystemClock.elapsedRealtime()
        var offset = 0
        var seq = 0
        while (offset < frame.size) {
            if (nfcAbortRequested) return NFC_LOCAL_ABORT
            nfcChunkEvents?.tryReceive()?.getOrNull()?.let { return it }
            val remainMs = NFC_CHUNK_TOTAL_TIMEOUT_MS - (SystemClock.elapsedRealtime() - startMs)
            if (remainMs <= 0) return NFC_LOCAL_TIMEOUT
            if (seq > 0xFFFF) return NFC_LOCAL_WRITE_FAIL
            val n = minOf(chunkMax, frame.size - offset)
            val last = offset + n >= frame.size
            val pkt = BleProtocol.buildNfcChunkFrame(
                sessionId = nfcSessionInUse,
                seq = seq,
                totalLen = frame.size,
                payload = frame,
                payloadOffset = offset,
                payloadLen = n,
                last = last
            )
            // Write Request(需要确认)：片间串行，确保固件按序拼接
            val st = writeNfcChunkWithAck(g, ch, pkt, minOf(NFC_CHUNK_ACK_TIMEOUT_MS, remainMs))
            if (st != BluetoothGatt.GATT_SUCCESS) {
                Log.w(TAG, "NFC 分片 seq=$seq 写入未确认 status=$st")
                return NFC_LOCAL_WRITE_FAIL
            }
            offset += n
            seq++
            // err_seq 可能在本片写回调之后立刻到达，下一片前再检查一次
            nfcChunkEvents?.tryReceive()?.getOrNull()?.let { return it }
        }
        // 末片已发：等固件落盘后回 [0xFD,0]（成功）或其他错误码
        val deadline = minOf(
            SystemClock.elapsedRealtime() + NFC_CHUNK_RESULT_TIMEOUT_MS,
            startMs + NFC_CHUNK_TOTAL_TIMEOUT_MS
        )
        while (SystemClock.elapsedRealtime() < deadline) {
            if (nfcAbortRequested) return NFC_LOCAL_ABORT
            nfcChunkEvents?.tryReceive()?.getOrNull()?.let { return it }
            delay(20)
        }
        return NFC_LOCAL_TIMEOUT
    }

    /** 单片 Write Request + 等待 onCharacteristicWrite 真实 status（超时返回 GATT_FAILURE） */
    private suspend fun writeNfcChunkWithAck(
        g: BluetoothGatt,
        ch: BluetoothGattCharacteristic,
        data: ByteArray,
        timeoutMs: Long
    ): Int {
        val token = Channel<Int>(capacity = 1)
        activeWriteToken = token
        activeWriteChar = ch.uuid
        return try {
            val st = g.safeWrite(ch, data, BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT)
            if (st != BluetoothGatt.GATT_SUCCESS) {
                st
            } else {
                withTimeoutOrNull(timeoutMs.coerceAtLeast(1L)) {
                    token.receiveCatching().getOrNull()
                } ?: BluetoothGatt.GATT_FAILURE
            }
        } finally {
            if (activeWriteToken === token) {
                activeWriteToken = null
                activeWriteChar = null
            }
            token.cancel()
        }
    }

    private fun drainNfcChunkEvents() {
        val events = nfcChunkEvents ?: return
        while (events.tryReceive().isSuccess) { /* 丢弃上一轮迟到的状态 */ }
    }

    private fun nextNfcSessionId(): Int = nfcSessionCounter.incrementAndGet() and 0xFFFF

    private fun nfcLocalCodeString(code: Int): String = when (code) {
        NFC_LOCAL_ABORT -> "CANCELLED(已取消)"
        NFC_LOCAL_WRITE_FAIL -> "WRITE_FAIL(分片写入未确认)"
        NFC_LOCAL_TIMEOUT -> "TIMEOUT(10s 分片会话超时)"
        else -> "LOCAL_ERROR($code)"
    }

    /** 断连/销毁时终止分片会话；链路已断不写 ABORT，只唤醒协程退出并释放互斥锁 */
    private fun abortNfcChunkSession() {
        if (!nfcChunkActive.get()) return
        nfcAbortRequested = true
        nfcChunkEvents?.trySend(NFC_LOCAL_ABORT)
    }

    // OTA 固件升级已于 2026-11-04 整体下线（仅保留 USB 烧录），升级入口/主体/中止函数已删除。

    // -------------------- 语音对话 --------------------

    /** 兼容 API 28-32 的描述符写入; 返回 GATT 状态码 (GATT_SUCCESS=0 成功, 其余失败) */
    private fun BluetoothGatt.safeWriteDesc(
        d: BluetoothGattDescriptor,
        value: ByteArray
    ): Int = runCatching {
        // 诊断: CCC 写落到哪个句柄, 是排查"订阅成功但固件报 NOT_PERMIT"的关键证据
        Log.i(TAG, "GATT 写描述符 ${gattTarget(d)} len=${value.size}")
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            writeDescriptor(d, value)   // API 33+: 返回状态码
        } else {
            @Suppress("DEPRECATION")
            d.value = value
            @Suppress("DEPRECATION")
            if (writeDescriptor(d)) BluetoothGatt.GATT_SUCCESS else -1
        }
    }.getOrDefault(-1)

    /**
     * 串行订阅一路 notify: 打开本地开关 → 写 CCC → **等待 onDescriptorWrite 回调**。
     *
     * 与旧的 [enableNotify] 的关键区别: 旧版 writeDescriptor 后立即返回 true, 既不检查
     * 状态码也不等回调, 于是并发的多个订阅里只有第一个真正生效, 其余被 Android 静默
     * 丢弃 —— 图传结果通道(0x0B02)正是这样丢的, 固件因此从不回传校验结果。
     */
    private suspend fun BluetoothGatt.subscribeNotify(
        ch: BluetoothGattCharacteristic
    ): Boolean {
        runCatching { setCharacteristicNotification(ch, true) }
            .onFailure { Log.w(TAG, "setCharacteristicNotification 失败: ${it.message}") }
        val ccc = ch.getDescriptor(BleProtocol.DESC_CCC)
        if (ccc == null) {
            Log.w(TAG, "订阅跳过: ${ch.uuid} 无 CCC 描述符(旧固件)")
            return false
        }
        val d = CompletableDeferred<Int>()
        cccWriteCb = d
        return try {
            val st = safeWriteDesc(ccc, BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE)
            if (st != BluetoothGatt.GATT_SUCCESS) {
                Log.e(TAG, "CCC 订阅发起失败: ${ch.uuid} status=$st")
                return false
            }
            when (val r = withTimeoutOrNull(CCC_WRITE_TIMEOUT_MS) { d.await() }) {
                BluetoothGatt.GATT_SUCCESS -> {
                    Log.i(TAG, "CCC 订阅成功: ${ch.uuid}")
                    true
                }
                null -> {   // 回调丢失: 不视为失败, 否则会误关整条通道
                    Log.w(TAG, "CCC 订阅回调超时, 按成功处理: ${ch.uuid}")
                    true
                }
                else -> {
                    Log.e(TAG, "CCC 订阅被拒: ${ch.uuid} status=$r")
                    false
                }
            }
        } finally {
            cccWriteCb = null
        }
    }

    /** 串行 MTU 协商: 发起 → 等 onMtuChanged → 失败重试一次 */
    private suspend fun BluetoothGatt.negotiateMtu(): Int {
        /* 进入协商即回到默认 23, 只有 onMtuChanged 确认成功才由回调写入新值。
         * 否则回调丢失/被 ROM 吞掉时会沿用上一次连接的值, 上层按 512 生成
         * mtu-2 的有效载荷, 实际链路只有 23 → 全包写失败。 */
        negotiatedMtu = 23
        for (attempt in 0..1) {
            val d = CompletableDeferred<Int>()
            mtuCb = d
            try {
                runCatching { requestMtu(MTU_REQUESTED) }
                val st = withTimeoutOrNull(MTU_TIMEOUT_MS) { d.await() }
                if (st == BluetoothGatt.GATT_SUCCESS && negotiatedMtu > 23) {
                    return negotiatedMtu
                }
                if (attempt == 0) {
                    Log.w(TAG, "MTU 协商未成功(status=$st), 重试一次")
                    delay(MTU_RETRY_DELAY_MS)
                    continue
                }
                Log.w(TAG, "MTU 协商重试仍失败, 沿用 $negotiatedMtu")
            } finally {
                mtuCb = null
            }
        }
        return negotiatedMtu
    }

    private fun enableVoiceNotify(enable: Boolean) {
        val g = gatt; val ch = charVoiceTx
        if (g == null || ch == null) return
        runCatching { g.setCharacteristicNotification(ch, enable) }
        val ccc = ch.getDescriptor(BleProtocol.DESC_CCC) ?: return
        val value = if (enable) BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE
                    else BluetoothGattDescriptor.DISABLE_NOTIFICATION_VALUE
        runCatching {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                g.writeDescriptor(ccc, value)
            } else {
                @Suppress("DEPRECATION")
                ccc.value = value
                g.writeDescriptor(ccc)
            }
        }
    }

    /* TTS 流式分块串行下发器。
     * 原实现每个 TTS chunk 各自 scope.launch 并发投递, 三个后果(实测):
     *  1) 包序错乱 → 固件大量报 "下行非 VA 帧头";
     *  2) 并发互抢 GATT 队列 → 撞 201 剧增(有整段重试 8 次仍失败被放弃);
     *  3) 固件把每个 20ms chunk 当独立会话, 逐段开关功放 → 播放断续 + 爆音。
     * 改为: 单协程串行发送, 并累积合并到约 100ms 再下发一段。 */
    private val voiceTxCh = Channel<ByteArray>(capacity = 128)
    private val voiceTxPumpOn = java.util.concurrent.atomic.AtomicBoolean(false)

    fun sendVoicePcm(pcm: ByteArray) {
        if (pcm.isEmpty()) return
        // v1.6: 设备 AI 会话独占 0x0C02, 旧链路(语音页 PTT/文本朗读)让路避免两路音频交错
        if (_aiSessionActive.value) {
            Log.d(TAG, "AI 会话进行中, 旧语音下行丢弃 ${pcm.size}B")
            return
        }
        if (voiceTxCh.trySend(pcm).isFailure) {
            Log.w(TAG, "语音下行队列已满, 丢弃 ${pcm.size}B")
            return
        }
        /* CAS 防双 pump: PTT 回调线程与 TTS 收集协程并发进入时,
         * check-then-act 会启动两个 pump, 下行帧交错导致固件重组失败 */
        if (!voiceTxPumpOn.compareAndSet(false, true)) return
        scope.launch(gattDispatcher) { voiceTxPump() }
    }

    private suspend fun voiceTxPump() {
        val acc = ArrayList<ByteArray>()
        var accLen = 0
        var pending: ByteArray? = null
        try {
            while (true) {
                /* 等到有数据; 随后累积到 VOICE_MERGE_BYTES(约 100ms @44.1k 立体声),
                 * 或空闲 150ms 就下发, 兼顾"少分段(少开关功放)"与"不过度增加播报延迟"。 */
                val first = pending ?: voiceTxCh.receive()
                pending = null
                acc.clear()
                acc.add(first); accLen = first.size
                var idle = false
                while (accLen < VOICE_MERGE_BYTES) {
                    val next = withTimeoutOrNull(150L) { voiceTxCh.receiveCatching().getOrNull() }
                    if (next == null) { idle = true; break }
                    acc.add(next); accLen += next.size
                }
                val merged = ByteArray(accLen)
                var p = 0
                for (b in acc) { System.arraycopy(b, 0, merged, p, b.size); p += b.size }
                acc.clear(); accLen = 0

                val g = gatt; val ch = charVoiceRx
                if (g == null || ch == null) continue
                ensureVoiceLinkTuned(g)
                if (VOICE_DOWNLINK_16K) {
                    /* 44.1k 立体声 → 16k 单声道(状态跨块保留): 32KB/s, 单帧 ≤492B */
                    sendVoiceStream16k(g, ch, voiceStereoResampler.resample(merged))
                } else {
                    sendVoiceSegment(merged)
                }

                if (idle) {
                    /* 句末: 再等 2s 看是否还有后续块(连续朗读通常 <150ms 就续上),
                     * 确无则恢复链路参数并汇总本段行情。 */
                    pending = withTimeoutOrNull(2000L) { voiceTxCh.receiveCatching().getOrNull() }
                    if (pending == null) finishVoiceUtterance(g)
                }
            }
        } finally {
            voiceTxPumpOn.set(false)
        }
    }

    /**
     * 语音页下行期间提升链路参数(与 AI 会话一致): 短连接间隔 + 2M PHY。
     * 16k 单声道 32KB/s 需约 65 帧/s; 默认 BALANCED(30~50ms) 每事件 1 包只有 20~33 帧/s。
     */
    private fun ensureVoiceLinkTuned(g: BluetoothGatt) {
        if (voiceLinkTuned) return
        voiceLinkTuned = true
        val ok = runCatching {
            g.requestConnectionPriority(BluetoothGatt.CONNECTION_PRIORITY_HIGH)
        }.getOrDefault(false)
        DiagLog.i(TAG, "语音页开始: 请求连接优先级 HIGH 结果=$ok (MTU=$negotiatedMtu)")
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            val phy = runCatching {
                g.setPreferredPhy(
                    BluetoothDevice.PHY_LE_2M,
                    BluetoothDevice.PHY_LE_2M,
                    BluetoothDevice.PHY_OPTION_NO_PREFERRED
                )
                true
            }.getOrDefault(false)
            DiagLog.i(TAG, "语音页开始: 请求 2M PHY 结果=$phy")
        }
    }

    private fun finishVoiceUtterance(g: BluetoothGatt) {
        voiceStereoResampler.reset()
        voiceLinkTuned = false
        val ok = runCatching {
            g.requestConnectionPriority(BluetoothGatt.CONNECTION_PRIORITY_BALANCED)
        }.getOrDefault(false)
        DiagLog.i(TAG, "语音页结束: 恢复连接优先级 BALANCED 结果=$ok")
        if (voiceSentFrames == 0) return
        /* 只算"首帧→末帧"的实际发送窗口: 句末还要等 2s 静默判定结束, 计入会把均值拉低 */
        val elapsed = if (voiceUtterStartMs > 0L && voiceLimit.lastSendMs > 0L)
            voiceLimit.lastSendMs - voiceUtterStartMs else 0L
        val avg = voicePacer.costMs / voiceSentFrames
        val bps = if (elapsed > 0L) voiceSentBytes * 1000L / elapsed else 0L
        val realtime = BleProtocol.VS_SAMPLE_RATE * 2
        val ratio = if (realtime > 0) bps.toDouble() / realtime else 0.0
        val peakBps = voiceLimit.peak100Bytes * 10
        val peakRatio = if (realtime > 0) peakBps.toDouble() / realtime else 0.0
        DiagLog.i(
            TAG,
            "语音页 16k 下行完成: ${voiceSentBytes}B / $voiceSentFrames 帧, " +
                "用时 ${elapsed}ms, 有效 ${bps}B/s (≈${"%.2f".format(ratio)}×实时), " +
                "峰值100ms ${peakBps}B/s (≈${"%.2f".format(peakRatio)}×, 加速段后), " +
                "起步加速 ${DL_BOOST_BYTES / 1024}KB@2.5×, " +
                "帧间隔 中位 ${voiceLimit.medianIntervalMs()}ms 最大 ${voiceLimit.maxIntervalMs}ms, " +
                "块间隔 中位 ${voiceBlockGaps.medianMs()}ms 最大 ${voiceBlockGaps.maxMs()}ms, " +
                "单帧写均 ${avg}ms 峰值 ${voicePacer.maxCostMs}ms, " +
                "201=${voicePacer.busy201} 143=${voicePacer.busy143} 回调超时=${voicePacer.ackTimeouts} " +
                "(MTU=$negotiatedMtu, 单帧≤${aiPcmMaxPayload()}B)"
        )
        voiceSentBytes = 0; voiceSentFrames = 0
        voiceUtterStartMs = 0L; voiceRateWindowMs = 0L
        voiceBlockGaps.reset()
        voiceRateFrames = 0; voiceRateBytes = 0
        voicePacer.reset()
        voiceLimit.reset()
    }

    /** 每秒一行的实测下行速率(语音页) */
    private fun noteVoiceTxRate(bytes: Int) {
        val now = SystemClock.elapsedRealtime()
        if (voiceUtterStartMs == 0L) {
            voiceUtterStartMs = now
            voiceRateWindowMs = now
            voiceRateBytes = bytes
            voiceRateFrames = 1
            return
        }
        voiceRateBytes += bytes
        voiceRateFrames++
        val dt = now - voiceRateWindowMs
        if (dt >= 1000L) {
            DiagLog.i(TAG, "语音页下行速率: ${voiceRateFrames * 1000L / dt}帧/s " +
                "${voiceRateBytes * 1000L / dt}B/s")
            voiceRateWindowMs = now
            voiceRateFrames = 0
            voiceRateBytes = 0
        }
    }

    /** 16k 单声道 VS 帧下发(0x0C02, 与 AI 链路同一契约): 每 100ms 块 seq 从 0, 首末帧标 FIRST/LAST */
    private suspend fun sendVoiceStream16k(
        g: BluetoothGatt,
        ch: BluetoothGattCharacteristic,
        pcm: ByteArray
    ) {
        if (pcm.isEmpty()) return
        voiceBlockGaps.note()
        val maxPcm = aiPcmMaxPayload()
        if (maxPcm < 2) {
            Log.w(TAG, "MTU 过小($negotiatedMtu), 16k 语音下行不可用")
            return
        }
        var off = 0
        var seq = 0
        while (off < pcm.size) {
            val n = min(pcm.size - off, maxPcm)
            val chunk = pcm.copyOfRange(off, off + n)
            val frame = BleProtocol.buildVoiceStreamFrame(
                sessionId = VOICE_VS_SESSION_ID,
                seq = seq,
                pcm = chunk,
                first = seq == 0,
                last = off + n >= pcm.size
            )
            voiceLimit.pace(n)   // 按音频时长匀速(1.25×实时), 不允许整段突发
            val st = voicePacer.write(g, ch, frame)
            if (st != BluetoothGatt.GATT_SUCCESS) {
                Log.w(TAG, "语音页 16k 帧写入失败 off=$off/${pcm.size} status=$st")
                return
            }
            off += n
            seq++
            voiceSentBytes += n
            voiceSentFrames++
            noteVoiceTxRate(n)
        }
    }

    private suspend fun sendVoiceSegment(pcm: ByteArray) {
        val g = gatt; val ch = charVoiceRx
        if (g == null || ch == null) return
        if (pcm.isEmpty()) return
        val maxPcm = (negotiatedMtu - 3 - BleProtocol.VOICE_HDR_SIZE)   // 不设下限: MTU 过小时由调用方拒绝
            .coerceAtMost(BleProtocol.VOICE_MAX_PCM_DEFAULT + 200)
        if (maxPcm <= 0) {
            Log.w(TAG, "MTU 过小(${negotiatedMtu})，语音下行不可用")
            return
        }
        // P0 修复：固件要求整段长度为 4 字节倍数(44.1k/16bit/立体声帧)，不足补静音对齐，
        // 否则固件以"下行长度非 4 倍数"整段丢弃
        val pad = (4 - (pcm.size and 3)) and 3
        val data = if (pad == 0) pcm else pcm + ByteArray(pad)
        var offset = 0
        var firstChunk = true
        var frames = 0
        while (offset < data.size) {
            val chunkLen = min(data.size - offset, maxPcm)
            val chunk = data.copyOfRange(offset, offset + chunkLen)
            val frame = if (firstChunk) {
                firstChunk = false
                // P0 修复：首帧必须声明整段 PCM 总字节数(不含 10B 头)——
                // 固件 voice_downlink_rx 按 total_len 判定重组完成，
                // 原实现误用默认参数(仅首块大小)，导致下行语音被截断为首块
                BleProtocol.buildVoiceFrame(
                    chunk, BleProtocol.VOICE_DOWNLINK_SR, BleProtocol.VOICE_DOWNLINK_CH,
                    totalPcmLen = data.size)
            } else chunk
            /* P0 修复: 必须带 201/143 退避重试。一段 TTS 有数百上千帧 NO_RESPONSE 写,
             * 连续入队极易撞 ERROR_GATT_WRITE_REQUEST_BUSY(201); 原实现撞上即
             * 放弃整段, 固件 10s 重组超时后丢弃 → "TTS 时响时不响"。
             * 与图传数据包共用 writeWithBackoff。 */
            val st = g.writeWithBackoff(ch, frame)
            if (st != BluetoothGatt.GATT_SUCCESS) {
                Log.w(TAG, "语音帧写入失败 offset=$offset/${data.size} status=$st")
                return
            }
            offset += chunkLen
            frames++
            delay(2)
        }
        DiagLog.i(TAG, "语音下行完成: ${data.size}B / $frames 帧 (MTU=$negotiatedMtu)")
    }

    /* -------------------- AI 会话下行 (v1.6) --------------------
     * 与旧 voiceTxCh 分离: AI 的 ai_ctrl(0x0C03) 与 VS PCM(0x0C02) 走同一个串行队列,
     * 保证 TTS_BEGIN → PCM → TTS_END 的发送顺序; 旧链路(VA@44.1k)完全不动。
     * flushAiTx() 用于打断: 清空排队 + 递增代次, 在途累积块按代次丢弃。 */
    private sealed class AiTxMsg(val epoch: Int) {
        class Ctrl(val frame: ByteArray, epoch: Int) : AiTxMsg(epoch)
        /** pcm 为空且 last=true 时表示"本句结束，把已累积的尾部打上 LAST" */
        class Pcm(val sessionId: Int, val pcm: ByteArray, val last: Boolean, epoch: Int) : AiTxMsg(epoch)
    }

    private val aiTxCh = Channel<AiTxMsg>(Channel.UNLIMITED)
    private val aiTxPumpOn = java.util.concurrent.atomic.AtomicBoolean(false)
    @Volatile private var aiTxEpoch = 0
    /** 下行合并目标: 约 100ms @16k/16bit/单声道 = 3200B */
    private val AI_PCM_MERGE_BYTES = 3200
    /* 单句(一次 TTS_BEGIN→TTS_END)的写出行情, 仅由 aiTxPump 单协程读写。
     * 用于对账: 16k 重采样后字节 → 0x0C02 实际写出字节/帧数。 */
    private var aiSentPcmBytes = 0
    private var aiSentFrames = 0
    /**
     * 0x0C02 写节拍器: 写完成回调(onCharacteristicWrite)回填令牌, 让发送节拍跟随
     * 真实写完成(连续流水), 而不是每帧硬等。AI 会话与语音页各用一份统计。
     */
    private inner class WritePacer {
        val token = Channel<Int>(capacity = 8)
        var costMs = 0L
        var maxCostMs = 0L
        var busy201 = 0
        var busy143 = 0
        var ackTimeouts = 0
        private var ackMissing = false
        private var ackStreak = 0

        fun reset() {
            costMs = 0L; maxCostMs = 0L
            busy201 = 0; busy143 = 0; ackTimeouts = 0
            ackMissing = false; ackStreak = 0
            while (token.tryReceive().isSuccess) { /* 丢弃上一句迟到令牌 */ }
        }

        fun onWriteComplete(status: Int) {
            token.trySend(status)
        }

        /**
         * 单帧写入。返回 GATT_SUCCESS 表示已发出; 201/143 按 5ms 递增退避重试。
         * 个别 ROM 对 NO_RESPONSE 不回调时最多等 AI_WRITE_ACK_MS, 之后按已发出
         * 继续; 连续 5 帧不回调则本句降级为定时推进, 由下一帧的 201 自然限流。
         */
        suspend fun write(g: BluetoothGatt, ch: BluetoothGattCharacteristic, frame: ByteArray): Int {
            var retry = 0
            while (true) {
                while (token.tryReceive().isSuccess) { /* 丢弃陈旧确认 */ }
                val t0 = SystemClock.elapsedRealtime()
                var st = g.safeWrite(ch, frame, BluetoothGattCharacteristic.WRITE_TYPE_NO_RESPONSE)
                if (st == BluetoothGatt.GATT_SUCCESS) {
                    if (ackMissing) {
                        delay(AI_BUSY_BACKOFF_MS)
                    } else {
                        val ack = withTimeoutOrNull(AI_WRITE_ACK_MS) { token.receive() }
                        if (ack == null) {
                            ackTimeouts++
                            if (++ackStreak >= 5) {
                                ackMissing = true
                                DiagLog.w(TAG, "0x0C02: 连续 5 帧无写完成回调, 降级为定时推进")
                            }
                        } else {
                            ackStreak = 0
                            st = ack
                        }
                    }
                }
                val cost = SystemClock.elapsedRealtime() - t0
                costMs += cost
                if (cost > maxCostMs) maxCostMs = cost
                when (st) {
                    BluetoothGatt.GATT_SUCCESS -> return st
                    GATT_STATUS_WRITE_BUSY -> busy201++
                    GATT_STATUS_CONGESTED -> busy143++
                }
                if ((st != GATT_STATUS_WRITE_BUSY && st != GATT_STATUS_CONGESTED)
                    || retry >= WRITE_BUSY_RETRY_MAX
                ) {
                    return st
                }
                retry++
                /* 退避基数 5ms(旧路径 25ms): 一帧音频只值 30ms, 退避过久等于主动降低帧率 */
                delay(AI_BUSY_BACKOFF_MS * retry)
            }
        }
    }

    private val aiPacer = WritePacer()
    private val voicePacer = WritePacer()

    /**
     * 下行匀速切片器(两段式): 每帧间隔 = 该帧音频时长 / 当前目标倍率, 空闲时间
     * **不累积额度**, 因此不会出现"攒一波再整块冲出去"的瞬时突发。
     *
     * 两段式: 开头以 [boostBytesPerSec](2.5×实时) 发满 [boostBytes](约 2s 音频),
     * 尽快垫起设备播放缓冲; 之后回落到 [bytesPerSec](1.02×实时) 匀速。
     * 开头 [prefillMs] 的预灌额度一次性可用; 峰值统计从加速段结束之后开始。
     */
    private class TxRateLimiter(
        private val bytesPerSec: Int,
        private val boostBytesPerSec: Int,
        private val boostBytes: Int,
        private val prefillMs: Int,
        private val busyUntilMs: () -> Long
    ) {
        private var nextSendMs = 0.0
        private var lastMs = 0L
        private var sentBytes = 0L
        private var steadyStarted = false
        private var winStartMs = 0L
        private var winBytes = 0L
        private var frames = 0
        /** 最长 200ms 的帧间隔直方图(用于算中位) */
        private val hist = IntArray(201)

        var peak100Bytes = 0L
            private set
        var maxIntervalMs = 0
            private set

        /** 最后一帧写出的时刻(用于算"实际发送窗口", 排除句末等待的静默) */
        val lastSendMs: Long
            get() = lastMs

        fun reset() {
            nextSendMs = 0.0
            lastMs = 0L
            sentBytes = 0L
            steadyStarted = false
            winStartMs = 0L
            winBytes = 0L
            frames = 0
            peak100Bytes = 0L
            maxIntervalMs = 0
            hist.fill(0)
        }

        /** 中位帧间隔(ms); 无样本返回 0 */
        fun medianIntervalMs(): Int {
            val total = frames
            if (total <= 0) return 0
            var acc = 0
            for (ms in hist.indices) {
                acc += hist[ms]
                if (acc * 2 >= total) return ms
            }
            return hist.size - 1
        }

        suspend fun pace(bytes: Int) {
            /* 设备报忙: 暂停下发 200~400ms, 帧留在队列里不丢 */
            val busyUntil = busyUntilMs()
            val t0 = SystemClock.elapsedRealtime()
            if (busyUntil > 0 && t0 < busyUntil) {
                delay(busyUntil - t0)
            }
            val now = SystemClock.elapsedRealtime()
            /* 轮间静默后重新垫余量: 之前 sentBytes 只增不减, "起步加速"在一次连接里
             * 只会发生一次, 后续每轮回复都以 ~1.0× 供数, 设备环攒不出余量, 空口一旦
             * 出现 0.5s 级空档就会欠载。这里仅在"真的静默过"时才重置, 轮内不受影响。 */
            if (lastMs != 0L && now - lastMs > DL_BOOST_REARM_IDLE_MS) {
                nextSendMs = 0.0
                sentBytes = 0L
                steadyStarted = false
                winStartMs = 0L
                winBytes = 0L
            }
            if (nextSendMs == 0.0) {
                /* 预灌计入预算: 虚拟时钟回拨 prefillMs, 开头这段额度可用, 之后按
                 * 每帧音频时长匀速推进, 平均速率不被预灌抬高。 */
                nextSendMs = now.toDouble() - prefillMs
                lastMs = now
            }
            /* 空闲不攒额度: 落后于虚拟时钟时直接对齐到 now, 避免追赶式整块突发 */
            if (nextSendMs < now) nextSendMs = now.toDouble()
            val wait = nextSendMs - now
            if (wait > 0) delay(wait.toLong())
            val rate = if (sentBytes < boostBytes) boostBytesPerSec else bytesPerSec
            nextSendMs += bytes * 1000.0 / rate

            val t = SystemClock.elapsedRealtime()
            if (frames > 0) {
                val iv = (t - lastMs).toInt().coerceAtLeast(0)
                if (iv > maxIntervalMs) maxIntervalMs = iv
                hist[iv.coerceAtMost(hist.size - 1)]++
            }
            lastMs = t
            frames++
            sentBytes += bytes

            if (!steadyStarted) {
                if (sentBytes >= boostBytes) {
                    steadyStarted = true
                    winStartMs = t
                    winBytes = 0
                }
            } else {
                if (t - winStartMs >= 100) {
                    winStartMs = t
                    winBytes = 0
                }
                winBytes += bytes
                if (winBytes > peak100Bytes) peak100Bytes = winBytes
            }
        }
    }

    /** 相邻合并块首帧的时间差统计: 回答"块是否成簇 + 长空档" */
    private class BlockGapMeter {
        private var lastMs = 0L
        private var count = 0
        private var maxGap = 0
        private val hist = IntArray(1001)

        fun reset() {
            lastMs = 0L
            count = 0
            maxGap = 0
            hist.fill(0)
        }

        fun note() {
            val now = SystemClock.elapsedRealtime()
            val prev = lastMs
            if (prev != 0L) {
                val gap = (now - prev).toInt().coerceAtLeast(0)
                count++
                if (gap > maxGap) maxGap = gap
                hist[gap.coerceAtMost(hist.size - 1)]++
            }
            lastMs = now
        }

        fun medianMs(): Int {
            if (count <= 0) return 0
            var acc = 0
            for (ms in hist.indices) {
                acc += hist[ms]
                if (acc * 2 >= count) return ms
            }
            return hist.size - 1
        }

        fun maxMs(): Int = maxGap
    }

    /** 设备报 AI_ERR_BUSY 后的免打扰截止时间(两个下行泵共享) */
    @Volatile
    private var downlinkBusyUntilMs = 0L

    private val aiLimit = TxRateLimiter(
        DL_RATE_BYTES_PER_SEC, DL_BOOST_BYTES_PER_SEC, DL_BOOST_BYTES, DL_PREFILL_MS
    ) { downlinkBusyUntilMs }
    private val voiceLimit = TxRateLimiter(
        DL_RATE_BYTES_PER_SEC, DL_BOOST_BYTES_PER_SEC, DL_BOOST_BYTES, DL_PREFILL_MS
    ) { downlinkBusyUntilMs }

    /** 块级到达节奏统计(每句/每轮重置) */
    private val voiceBlockGaps = BlockGapMeter()
    private val aiBlockGaps = BlockGapMeter()
    /** 行情统计: 每句从 TTS_BEGIN 起算, TTS_END 汇总(仅 aiTxPump 单协程读写) */
    private var aiUtterStartMs = 0L
    private var aiRateWindowMs = 0L
    private var aiRateFrames = 0
    private var aiRateBytes = 0

    /* ---- 语音页 16k 下行统计(仅 voiceTxPump 单协程读写) ---- */
    private var voiceSentBytes = 0
    private var voiceSentFrames = 0
    private var voiceUtterStartMs = 0L
    private var voiceRateWindowMs = 0L
    private var voiceRateFrames = 0
    private var voiceRateBytes = 0
    private var voiceLinkTuned = false
    /** 44.1k 立体声(语音页既有输入) → 16k 单声道, 跨 100ms 块保留插值状态避免块边界爆音 */
    private val voiceStereoResampler =
        PcmStereoResampler(BleProtocol.VOICE_DOWNLINK_SR, BleProtocol.VS_SAMPLE_RATE)

    /** 控制帧（0x0C03）：小包、低频，用 Write 有响应保证可靠 */
    fun sendAiCtrl(frame: ByteArray) {
        aiTxCh.trySend(AiTxMsg.Ctrl(frame, aiTxEpoch))
        startAiTxPump()
    }

    /**
     * 下行 TTS PCM（0x0C02, VS@16k mono）。
     * @param last 本句最后一个数据块；控制器在 TTS 结束时发一个空块 + last=true 作为收尾标记
     */
    fun sendAiPcm(sessionId: Int, pcm: ByteArray, last: Boolean) {
        if (pcm.isEmpty() && !last) return
        aiTxCh.trySend(AiTxMsg.Pcm(sessionId, pcm, last, aiTxEpoch))
        startAiTxPump()
    }

    /** 打断/会话结束: 丢弃排队音频与在途累积块（不影响之后新代次的控制帧） */
    fun flushAiTx() {
        aiTxEpoch++
        while (aiTxCh.tryReceive().isSuccess) { /* drain */ }
        Log.i(TAG, "AI 下行已 flush, 新代次=$aiTxEpoch")
    }

    private fun startAiTxPump() {
        if (!aiTxPumpOn.compareAndSet(false, true)) return
        scope.launch(gattDispatcher) { aiTxPump() }
    }

    private suspend fun aiTxPump() {
        val acc = ByteArrayOutputStream(4096)
        var epochSeen = aiTxEpoch
        var sessionId = 0
        var seq = 0
        try {
            while (true) {
                val msg = aiTxCh.receive()
                if (msg.epoch != epochSeen) {
                    // 发生过打断: 丢弃旧代次的累积音频, 序号归零等待新句
                    acc.reset(); seq = 0; epochSeen = msg.epoch
                    aiSentPcmBytes = 0; aiSentFrames = 0
                    resetAiTxStats()
                }
                when (msg) {
                    is AiTxMsg.Ctrl -> {
                        val type = msg.frame.getOrNull(0)?.toInt()?.and(0xFF)
                        val begin = type == BleProtocol.AiCtrlType.TTS_BEGIN
                        /* 控制帧前必须先落地已累积音频, 保持顺序。
                         * TTS_BEGIN 时若有上句残尾, 以 LAST 收掉再归零——否则该残尾会被
                         * 当成新句首帧(seq=0/FIRST), 设备按 seq=0 开句时会话错位。 */
                        if (acc.size() > 0) seq = emitAiPcm(acc, sessionId, seq, final = begin)
                        when (type) {
                            BleProtocol.AiCtrlType.TTS_BEGIN -> {
                                /* 契约: 每句 seq 从 0 递增。正常结束时上句 last=true 已归零,
                                 * 这里显式归零, 不依赖上句是否正常收尾。 */
                                seq = 0
                                aiSentPcmBytes = 0
                                aiSentFrames = 0
                                resetAiTxStats()
                            }
                            BleProtocol.AiCtrlType.TTS_END -> {
                                /* 同上: 只算首帧→末帧, 不含 TTS_END 之前的调度空档 */
                                val elapsed = if (aiUtterStartMs > 0L && aiLimit.lastSendMs > 0L)
                                    aiLimit.lastSendMs - aiUtterStartMs else 0L
                                val avg = if (aiSentFrames > 0) aiPacer.costMs / aiSentFrames else 0L
                                val bps = if (elapsed > 0L) aiSentPcmBytes * 1000L / elapsed else 0L
                                val realtime = BleProtocol.VS_SAMPLE_RATE * 2
                                val ratio = if (realtime > 0) bps.toDouble() / realtime else 0.0
                                val peakBps = aiLimit.peak100Bytes * 10
                                val peakRatio = if (realtime > 0) peakBps.toDouble() / realtime else 0.0
                                DiagLog.i(
                                    TAG,
                                    "AI 语音下行完成: ${aiSentPcmBytes}B / $aiSentFrames 帧, " +
                                        "用时 ${elapsed}ms, 有效 ${bps}B/s (≈${"%.2f".format(ratio)}×实时), " +
                                        "峰值100ms ${peakBps}B/s (≈${"%.2f".format(peakRatio)}×, 加速段后), " +
                                        "起步加速 ${DL_BOOST_BYTES / 1024}KB@2.5×, " +
                                        "帧间隔 中位 ${aiLimit.medianIntervalMs()}ms 最大 ${aiLimit.maxIntervalMs}ms, " +
                                        "块间隔 中位 ${aiBlockGaps.medianMs()}ms 最大 ${aiBlockGaps.maxMs()}ms, " +
                                        "单帧写均 ${avg}ms 峰值 ${aiPacer.maxCostMs}ms, " +
                                        "201=${aiPacer.busy201} 143=${aiPacer.busy143} 回调超时=${aiPacer.ackTimeouts} " +
                                        "(MTU=$negotiatedMtu, 单帧≤${aiPcmMaxPayload()}B)"
                                )
                            }
                        }
                        writeAiCtrl(msg.frame)
                    }
                    is AiTxMsg.Pcm -> {
                        if (sessionId != msg.sessionId) {
                            if (acc.size() > 0) seq = emitAiPcm(acc, sessionId, seq, final = false)
                            acc.reset(); seq = 0
                        }
                        sessionId = msg.sessionId
                        if (msg.pcm.isNotEmpty()) acc.write(msg.pcm)
                        if (msg.last) {
                            seq = emitAiPcm(acc, sessionId, seq, final = true)
                            acc.reset(); seq = 0
                        } else if (acc.size() >= AI_PCM_MERGE_BYTES) {
                            // 保留尾部一帧, 以便 TTS 结束时仍有帧可以打 LAST
                            seq = emitAiPcm(acc, sessionId, seq, final = false)
                        }
                    }
                }
            }
        } finally {
            aiTxPumpOn.set(false)
        }
    }

    /** 把累积音频切成 ≤MTU 的 VS 帧发送; final=true 时末帧带 LAST。返回新的 seq */
    private suspend fun emitAiPcm(
        acc: ByteArrayOutputStream,
        sessionId: Int,
        seqIn: Int,
        final: Boolean
    ): Int {
        val g = gatt; val ch = charVoiceRx
        if (g == null || ch == null) { acc.reset(); return seqIn }
        var data = acc.toByteArray()
        acc.reset()
        if (data.isEmpty()) return seqIn
        aiBlockGaps.note()
        val maxPcm = aiPcmMaxPayload()
        if (maxPcm < 2) {
            Log.w(TAG, "MTU 过小(${negotiatedMtu})，AI 语音下行不可用")
            return seqIn
        }
        /* 非末块保留最后一帧(≤maxPcm, 偶数)在 acc 里: 等 TTS_END 时再打 LAST。
         * 否则最后一段音频已经以 last=false 发完, 收尾标记就无处可挂。 */
        if (!final && data.size > maxPcm) {
            val keep = minOf(maxPcm, data.size - 2).let { if (it % 2 == 1) it - 1 else it }
            if (keep >= 2) {
                acc.write(data, data.size - keep, keep)
                data = data.copyOfRange(0, data.size - keep)
            }
        } else if (!final) {
            // 不足一帧就先攒着
            acc.write(data)
            return seqIn
        }
        var seq = seqIn
        var off = 0
        while (off < data.size) {
            val n = minOf(data.size - off, maxPcm)
            val chunk = data.copyOfRange(off, off + n)
            val frame = BleProtocol.buildVoiceStreamFrame(
                sessionId = sessionId,
                seq = seq and 0xFFFF,
                pcm = chunk,
                first = seq == 0,
                last = final && off + n >= data.size
            )
            aiLimit.pace(n)   // 按音频时长匀速(1.25×实时), 不允许整段突发
            val st = writeAiFrame(g, ch, frame)
            if (st != BluetoothGatt.GATT_SUCCESS) {
                Log.w(TAG, "AI 语音帧写入失败 off=$off/${data.size} status=$st")
                acc.reset()
                return seq + 1
            }
            off += n; seq = (seq + 1) and 0xFFFF
            aiSentPcmBytes += n
            aiSentFrames++
            noteAiTxRate(n)
        }
        return seq
    }

    /** 每句开始: 清空统计与陈旧令牌, 首帧时刻用于计算有效带宽 */
    private fun resetAiTxStats() {
        aiUtterStartMs = 0L
        aiBlockGaps.reset()
        aiRateWindowMs = 0L
        aiRateFrames = 0
        aiRateBytes = 0
        aiPacer.reset()
        aiLimit.reset()
    }

    /** 每秒一行的实测速率, 用于"改前/改后"对比 */
    private fun noteAiTxRate(bytes: Int) {
        val now = SystemClock.elapsedRealtime()
        val start = aiUtterStartMs
        if (start == 0L) {
            aiUtterStartMs = now
            aiRateWindowMs = now
            aiRateBytes = bytes
            aiRateFrames = 1
            return
        }
        aiRateBytes += bytes
        aiRateFrames++
        val dt = now - aiRateWindowMs
        if (dt >= 1000L) {
            DiagLog.i(TAG, "AI 语音速率: ${aiRateFrames * 1000L / dt}帧/s " +
                "${aiRateBytes * 1000L / dt}B/s (第${(now - start) / 1000}秒)")
            aiRateWindowMs = now
            aiRateFrames = 0
            aiRateBytes = 0
        }
    }

    /**
     * 单帧 0x0C02 写入: 写完成回调即发下一帧(连续流水), 不再固定 delay(2ms) 盲等。
     * 节拍与退避逻辑见 [WritePacer.write]。
     */
    private suspend fun writeAiFrame(
        g: BluetoothGatt,
        ch: BluetoothGattCharacteristic,
        frame: ByteArray
    ): Int = aiPacer.write(g, ch, frame)

    private suspend fun writeAiCtrl(frame: ByteArray) {
        val g = gatt; val ch = charAiCtrl
        if (g == null || ch == null) {
            Log.w(TAG, "AI 控制帧丢弃: 0x0C03 未发现")
            return
        }
        val st = g.writeWithBackoff(
            ch, frame, BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT
        )
        if (st != BluetoothGatt.GATT_SUCCESS) {
            Log.w(TAG, "AI 控制帧写入失败 type=${frame[0]} status=$st")
        }
    }

    /** 单帧 PCM 上限: MTU 512 → 493; 且必须为偶数(PCM16 单声道) */
    private fun aiPcmMaxPayload(): Int =
        (negotiatedMtu - 3 - BleProtocol.VS_HDR_SIZE)
            .coerceAtMost(BleProtocol.VS_MAX_PAYLOAD)
            .let { if (it % 2 == 1) it - 1 else it }

    @Volatile private var pttTimeoutJob: Job? = null

    /** P3.4: PTT 达到 60s 上限自动结束时通知 UI(页面据此结束录音态并提示) */
    private val _pttAutoStop = MutableSharedFlow<Unit>(extraBufferCapacity = 1)
    val pttAutoStop: SharedFlow<Unit> = _pttAutoStop.asSharedFlow()

    /** @return false 表示 AI 会话占用中, 未开始录音（调用方应提示并回弹 UI） */
    fun startPtt(): Boolean {
        if (_aiSessionActive.value) {
            Log.d(TAG, "AI 会话进行中, 拒绝旧 PTT 录音")
            return false
        }
        voiceManager.onPcmRecorded = { pcm -> sendVoicePcm(pcm) }
        voiceManager.startRecording()
        // P3.4: PTT 单次最长 PTT_MAX_DURATION_MS(60s). 到点自动松手, 防止按住忘记释放
        // 导致一直占麦克风 + 固件侧 10s 重组缓冲被持续耗尽 + 耗电异常.
        pttTimeoutJob?.cancel()
        pttTimeoutJob = scope.launch {
            delay(PTT_MAX_DURATION_MS)
            Log.w(TAG, "PTT 达到最大时长 ${PTT_MAX_DURATION_MS}ms, 自动结束录音")
            stopPtt()
            _pttAutoStop.tryEmit(Unit)
        }
        return true
    }
    fun stopPtt() {
        pttTimeoutJob?.cancel(); pttTimeoutJob = null
        voiceManager.stopRecording()
    }
    fun stopVoicePlayback() = voiceManager.stopPlayback()

    // -------------------- 前台通知 --------------------

    private fun createNotificationChannel() {
        val channel = NotificationChannel(
            CHANNEL_ID, "吧唧 BLE 服务",
            NotificationManager.IMPORTANCE_LOW
        ).apply { description = "保持与电子吧唧的蓝牙连接" }
        (getSystemService(NOTIFICATION_SERVICE) as NotificationManager)
            .createNotificationChannel(channel)
    }

    private fun buildNotification(title: String, text: String): Notification {
        val intent = packageManager.getLaunchIntentForPackage(packageName)?.apply {
            addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP)
        }
        val pi = PendingIntent.getActivity(
            this, 0, intent,
            PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE)
        return NotificationCompat.Builder(this, CHANNEL_ID)
            .setSmallIcon(android.R.drawable.stat_sys_data_bluetooth)
            .setContentTitle(title)
            .setContentText(text)
            .setOngoing(true)
            .setContentIntent(pi)
            .build()
    }
}
