package com.btdetails.badge.notify

import android.app.Notification
import android.content.ComponentName
import android.os.Build
import android.service.notification.NotificationListenerService
import android.service.notification.StatusBarNotification
import android.util.Log
import com.btdetails.badge.BleProtocol
import com.btdetails.badge.settingsDataStore
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.flow.collect
import kotlinx.coroutines.launch
import kotlinx.coroutines.channels.BufferOverflow
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.SharedFlow
import kotlinx.coroutines.flow.asSharedFlow

/** 单条通知事件：seq 用于区分内容相同的两条通知（SharedFlow 不按值去重，仍保留便于日志排序） */
data class NotifyEvent(
    val category: BleProtocol.NotifyCategory,
    val text: String,
    val seq: Long = System.nanoTime()
)

/**
 * 吧唧通知同步服务（Phase 2 预留桩）
 *
 * 功能：监听手机通知（微信/短信/来电/系统）→ 截取≤200字摘要 → 通过 BLE 推送到吧唧屏幕显示
 * 前置条件：
 *   1. 本服务已在 AndroidManifest.xml 声明 `BIND_NOTIFICATION_LISTENER_SERVICE` ✓
 *   2. 用户前往 Settings → 通知使用权 允许本服务（PermissionManager.openNotificationListenerSettings()）
 *   3. BleService 已连接 & 固件暴露 0x1100 (SERVICE_NOTIFY)，否则直接丢弃
 *
 * v1.2 改进：StateFlow 载荷改为 [NotifyEvent]（带 seq），BleService 在 onCreate 中收集，
 * 不再依赖 Activity 生命周期转发；过滤 ongoing/群组摘要通知防刷屏。
 */
class BadgeNotificationListenerService : NotificationListenerService() {

    companion object {
        private const val TAG = "BadgeNotifListener"

        /**
         * 通知事件流：BleService 订阅此 Flow 获取通知事件。
         * 必须用 SharedFlow(replay=0)：StateFlow 会为新订阅者重放最后一个值，BleService 冷启动
         * 订阅时会先收到 null 再收到首条真实通知，旧实现靠 firstNotify 跳过首值，结果把首条
         * 通知当作"重放旧值"丢弃（每次冷启动必丢一条）。
         */
        private val _notifyFlow = MutableSharedFlow<NotifyEvent>(
            replay = 0,
            extraBufferCapacity = 16,
            onBufferOverflow = BufferOverflow.DROP_OLDEST
        )
        val notifyFlow: SharedFlow<NotifyEvent> = _notifyFlow.asSharedFlow()

        const val MAX_SUMMARY_LEN = 200
    }

    /** P2-14: 级别直接读同一份 DataStore(不在 UI 侧缓存), 切换后无需重连即可生效 */
    private val serviceScope = CoroutineScope(SupervisorJob() + Dispatchers.Main.immediate)
    @Volatile private var syncLevel = NotifySyncLevel.DEFAULT

    override fun onCreate() {
        super.onCreate()
        serviceScope.launch {
            settingsDataStore.data.collect { prefs ->
                syncLevel = NotifySyncLevel.parse(prefs[KEY_NOTIFY_SYNC_LEVEL])
            }
        }
    }

    override fun onDestroy() {
        serviceScope.cancel()
        super.onDestroy()
    }

    override fun onListenerConnected() {
        super.onListenerConnected()
        Log.i(TAG, "吧唧通知同步服务已启用")
    }

    override fun onListenerDisconnected() {
        Log.i(TAG, "吧唧通知同步服务已断开")
    }

    override fun onNotificationPosted(sbn: StatusBarNotification?) {
        sbn ?: return
        val pkg = sbn.packageName
        if (pkg == packageName) return // 过滤自身
        // 过滤常驻通知(音乐播放器/下载进度条)与群组摘要, 防止推送刷屏
        if (sbn.isOngoing) return
        if (sbn.notification.flags and Notification.FLAG_GROUP_SUMMARY != 0) return
        // 白名单过滤: 未收录的包一律不同步到吧唧(不影响手机本地通知)
        val category = categorize(pkg) ?: return
        // P2-14 A: 关闭档直接不转发
        if (syncLevel == NotifySyncLevel.OFF) return
        val extras = sbn.notification.extras
        val title = extras.getCharSequence("android.title")?.toString().orEmpty()
        val text = extras.getCharSequence("android.text")?.toString().orEmpty()
        /* P2-14 B: "完整"档也做敏感内容降级 —— 验证码/校验码等命中后正文换成固定文案,
         * 标题保留; "仅标题"档压根不拼正文。降级只发生在 FULL, 避免仅标题档多打日志。 */
        val body = when {
            text.isBlank() -> ""
            syncLevel == NotifySyncLevel.TITLE_ONLY -> ""
            else -> {
                val redaction = NotifyContentPolicy.redactIfNeeded(text)
                if (redaction != null) {
                    // 只记录规则名与分类, 不打印原文
                    Log.i(TAG, "通知已降级[${redaction.rule}] 分类=$category 字数=${text.length}")
                    NotifyContentPolicy.REDACTED_TEXT
                } else {
                    text
                }
            }
        }
        val summary = if (body.isBlank()) title.take(MAX_SUMMARY_LEN) else "$title: $body".take(MAX_SUMMARY_LEN)
        if (summary.isBlank()) return
        _notifyFlow.tryEmit(NotifyEvent(category, summary))
        /* 安全: 通知正文(微信消息、短信验证码等)不得写入日志。
         * logcat 可被任何持有 READ_LOGS 权限或能连 ADB 的进程读取, 属于隐私泄露。
         * 这里只记录元数据(分类/包名/字数), 足以排障。 */
        Log.d(TAG, "通知入队[$category] $pkg 摘要${summary.length}字")
    }

    /**
     * 推送白名单(精确包名匹配): 仅这些包的通知同步到吧唧, 键 = 包名, 值 = 协议分类。
     * 旧实现用 contains 模糊匹配且无白名单, "com.google.android.gm/youtube" 等含
     * "android" 的第三方包会被误判为系统通知推到设备, 造成刷屏与隐私泄露。
     */
    private val pkgWhitelist: Map<String, BleProtocol.NotifyCategory> = mapOf(
        "com.tencent.mm" to BleProtocol.NotifyCategory.WeChat,          // 微信
        "com.tencent.mobileqq" to BleProtocol.NotifyCategory.QQ,        // QQ
        // 短信
        "com.android.mms" to BleProtocol.NotifyCategory.Sms,
        "com.google.android.apps.messaging" to BleProtocol.NotifyCategory.Sms,
        "com.samsung.android.messaging" to BleProtocol.NotifyCategory.Sms,
        // 来电
        "com.android.server.telecom" to BleProtocol.NotifyCategory.Call,
        "com.android.dialer" to BleProtocol.NotifyCategory.Call,
        "com.android.incallui" to BleProtocol.NotifyCategory.Call,
        // 系统
        "android" to BleProtocol.NotifyCategory.System,
        "com.android.systemui" to BleProtocol.NotifyCategory.System,
        // 日历
        "com.android.calendar" to BleProtocol.NotifyCategory.Calendar,
        "com.google.android.calendar" to BleProtocol.NotifyCategory.Calendar,
        // 钉钉
        "com.alibaba.android.rimet" to BleProtocol.NotifyCategory.DingTalk,
    )

    /** 白名单命中返回对应分类, 未收录返回 null(调用方丢弃) */
    private fun categorize(pkg: String): BleProtocol.NotifyCategory? = pkgWhitelist[pkg]
}
