package com.btdetails.badge

import android.Manifest
import android.app.NotificationChannel
import android.app.NotificationManager
import android.bluetooth.BluetoothAdapter
import android.content.ComponentName
import android.content.Context
import android.content.Intent
import android.content.ServiceConnection
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.os.IBinder
import android.provider.Settings
import android.util.Log
import android.widget.Toast
import androidx.activity.ComponentActivity
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.compose.setContent
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.animation.Crossfade
import androidx.compose.animation.core.tween
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.widthIn
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Snackbar
import androidx.compose.material3.SnackbarHost
import androidx.compose.material3.SnackbarHostState
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalConfiguration
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.unit.dp
import androidx.core.splashscreen.SplashScreen.Companion.installSplashScreen
import androidx.datastore.preferences.core.Preferences
import androidx.datastore.preferences.core.edit
import androidx.datastore.preferences.core.stringPreferencesKey
import androidx.lifecycle.ViewModel
import androidx.lifecycle.lifecycleScope
import androidx.lifecycle.viewModelScope
import androidx.lifecycle.viewmodel.compose.viewModel
import com.btdetails.badge.cloud.CloudAiEvent
import com.btdetails.badge.cloud.CloudDefaults
import com.btdetails.badge.cloud.ClonedVoice
import com.btdetails.badge.cloud.DashScopeCloudPipeline
import com.btdetails.badge.notify.KEY_NOTIFY_SYNC_LEVEL
import com.btdetails.badge.notify.NotifySyncLevel
import com.btdetails.badge.permissions.PermissionManager
import com.btdetails.badge.settings.PhoneNfcExecEffect
import com.btdetails.badge.settings.PhoneNfcExecState
import com.btdetails.badge.settings.SettingsPageScreen
import com.btdetails.badge.settings.rememberPhoneNfcState
import com.btdetails.badge.ui.components.BleStatusBar
import com.btdetails.badge.ui.components.BottomNav
import com.btdetails.badge.ui.components.SideNav
import com.btdetails.badge.ui.AiChatPageScreen
import com.btdetails.badge.ui.theme.BadgeRadius
import com.btdetails.badge.ui.theme.BadgeTheme
import com.btdetails.badge.ui.theme.ThemeMode
import com.btdetails.badge.ui.theme.extendedColors
import java.util.Locale
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.SharedFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asSharedFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.launch
import kotlinx.serialization.decodeFromString
import kotlinx.serialization.encodeToString
import kotlinx.serialization.json.Json

// ====================== Shared ViewModel ======================

private val KEY_API_KEY = stringPreferencesKey("dashscope_api_key")
private val KEY_SYSTEM_PROMPT = stringPreferencesKey("dashscope_system_prompt")
private val KEY_TTS_VOICE = stringPreferencesKey("dashscope_tts_voice")
private val KEY_CLONED_VOICES = stringPreferencesKey("cloned_tts_voices") // JSON 数组
private val CLONED_VOICES_JSON = Json { ignoreUnknownKeys = true; isLenient = true }
private val KEY_ENABLE_CLOUD = stringPreferencesKey("enable_cloud_ai") // "1"/"0"
private val KEY_THEME_MODE = stringPreferencesKey("theme_mode")        // "0"=FollowSystem / "1"=Light / "2"=Dark
private val KEY_PHONE_NFC_READ = stringPreferencesKey("phone_nfc_read_mode") // "1"/"0"

class BadgeViewModel : ViewModel() {
    private val _apiKey = MutableStateFlow(BuildConfig.DASHSCOPE_API_KEY)
    val apiKey: StateFlow<String> = _apiKey.asStateFlow()

    private val _systemPrompt = MutableStateFlow(CloudDefaults.SYSTEM_PROMPT)
    val systemPrompt: StateFlow<String> = _systemPrompt.asStateFlow()

    private val _ttsVoice = MutableStateFlow(CloudDefaults.TTS_VOICE)
    val ttsVoice: StateFlow<String> = _ttsVoice.asStateFlow()

    /** 已保存的复刻音色（与官方音色分组展示，持久化在 DataStore） */
    private val _clonedVoices = MutableStateFlow<List<ClonedVoice>>(emptyList())
    val clonedVoices: StateFlow<List<ClonedVoice>> = _clonedVoices.asStateFlow()

    private val _enableCloud = MutableStateFlow(true) // 默认启用云端AI
    val enableCloud: StateFlow<Boolean> = _enableCloud.asStateFlow()

    /** APP 主题模式(跟随系统/浅色/深色), DataStore 持久化 */
    private val _themeMode = MutableStateFlow(ThemeMode.FollowSystem)
    val themeMode: StateFlow<ThemeMode> = _themeMode.asStateFlow()

    /** 手机 NFC 读卡开关：App 级常驻（切页面不中断）并持久化，重开 App 保持 */
    private val _phoneNfcReadMode = MutableStateFlow(false)
    val phoneNfcReadMode: StateFlow<Boolean> = _phoneNfcReadMode.asStateFlow()

    /** BleService Binder 绑定 */
    val bleService = MutableStateFlow<BleService?>(null)

    /* ---- 设置页展示值 (P2-07) ----
     * 放在 ViewModel 而不是 SettingsPage 的 remember: Crossfade 切 Tab 会销毁设置页整棵
     * 组合树, remember 值随即丢失并回到硬编码默认值(设备实际值仍是改过的), 用户会误判
     * "没生效"并反复重写。ViewModel 生命周期长于页面, 切换回来可保持上次填写值。
     * 注意: 协议当前没有"读配置"命令, 因此这里只能保证"本 APP 会话内一致", 首次进入
     * 仍以默认值为初始展示, 不代表设备真实状态——该限制待协议补读配置后消除。 */
    val settingsBrightness = mutableStateOf(80f)
    val settingsVolume = mutableStateOf(50f)
    val settingsDimSec = mutableStateOf(20)
    val settingsOffSec = mutableStateOf(120)
    val settingsThemeIndex = mutableStateOf(0)
    val settingsUse24h = mutableStateOf(1)
    val settingsSleepMin = mutableStateOf(5)
    /** P2-14: 通知同步级别（默认仅标题），与通知监听服务共用同一 DataStore key */
    val settingsNotifySyncLevel = mutableStateOf(NotifySyncLevel.DEFAULT)

    /** 当前底部 Tab：0 图片 / 1 语音 / 2 AI / 3 设置 */
    private val _tabIndex = MutableStateFlow(0)
    val tabIndex: StateFlow<Int> = _tabIndex.asStateFlow()
    fun switchTab(i: Int) { _tabIndex.value = i.coerceIn(0, 3) }

    val selectedImage = MutableStateFlow<Uri?>(null)
    val selectedImageName = MutableStateFlow("badge.jpg")
    val imageIndex = MutableStateFlow(0)

    val cloudPipeline: DashScopeCloudPipeline = DashScopeCloudPipeline()

    private val _toast = MutableSharedFlow<String>(extraBufferCapacity = 8)
    val toast: SharedFlow<String> = _toast.asSharedFlow()

    fun toast(msg: String) = viewModelScope.launch { _toast.emit(msg) }

    fun loadPrefs(ctx: Context) {
        viewModelScope.launch {
            /* DataStore 文件损坏(CorruptionException)/磁盘满(IOException)时,
             * data.first() 与 readApiKey 内的 edit{} 都会抛异常。此前无兜底, 异常直接
             * 打到未捕获处理器 → 冷启动崩溃且用户无法恢复。失败时保持构造函数里的默认值,
             * 让"配置损坏 = 打不开 APP"降级为"回到默认设置"。 */
            runCatching {
                val p = ctx.settingsDataStore.data.first()
                _apiKey.value = readApiKey(ctx, p) ?: BuildConfig.DASHSCOPE_API_KEY
                p[KEY_SYSTEM_PROMPT]?.let { if (it.isNotBlank()) _systemPrompt.value = it }
                p[KEY_TTS_VOICE]?.let { if (it.isNotBlank()) _ttsVoice.value = it }
                p[KEY_CLONED_VOICES]?.let { raw ->
                    _clonedVoices.value = runCatching {
                        CLONED_VOICES_JSON.decodeFromString<List<ClonedVoice>>(raw)
                    }.getOrDefault(emptyList())
                }
                _enableCloud.value = p[KEY_ENABLE_CLOUD] != "0"
                // 主题模式: 0/缺失 → 跟随系统, 1 → 浅色, 2 → 深色
                _themeMode.value = when (p[KEY_THEME_MODE]) {
                    "1" -> ThemeMode.Light
                    "2" -> ThemeMode.Dark
                    else -> ThemeMode.FollowSystem
                }
                settingsNotifySyncLevel.value = NotifySyncLevel.parse(p[KEY_NOTIFY_SYNC_LEVEL])
                _phoneNfcReadMode.value = p[KEY_PHONE_NFC_READ] == "1"
            }.onFailure { Log.w("BadgeViewModel", "读取设置失败, 使用默认值", it) }
        }
    }

    /**
     * 读取 API Key: 兼容两种形态 ——
     *  ① "enc1:" 前缀 = CryptoManager Keystore 密文, 解密使用;
     *  ② 无前缀 = 旧版明文, 就地迁移为密文存储后返回原值。
     * 解密失败(密钥丢失/换机恢复)返回 null, 由调用方回退编译期默认值。
     */
    private suspend fun readApiKey(ctx: Context, p: Preferences): String? {
        val stored = p[KEY_API_KEY]?.takeIf { it.isNotBlank() } ?: return null
        return if (stored.startsWith(CryptoManager.PREFIX)) {
            CryptoManager.decrypt(stored)
        } else {
            CryptoManager.encrypt(stored)?.let { enc ->
                ctx.settingsDataStore.edit { it[KEY_API_KEY] = enc }
            }
            stored
        }
    }

    fun saveApiKey(ctx: Context, value: String) {
        _apiKey.value = value
        viewModelScope.launch {
            // 加密失败不落盘(避免明文存储), 内存中的值仍可用, 用户重试即可
            val enc = CryptoManager.encrypt(value) ?: return@launch
            ctx.settingsDataStore.edit { it[KEY_API_KEY] = enc }
        }
    }
    fun saveSystemPrompt(ctx: Context, value: String) {
        _systemPrompt.value = value
        viewModelScope.launch { ctx.settingsDataStore.edit { it[KEY_SYSTEM_PROMPT] = value } }
    }
    fun saveTtsVoice(ctx: Context, value: String) {
        _ttsVoice.value = value
        viewModelScope.launch { ctx.settingsDataStore.edit { it[KEY_TTS_VOICE] = value } }
    }
    /** 保存复刻音色列表（新增/重命名/删除后调用；只落本地，不碰远端） */
    fun saveClonedVoices(ctx: Context, voices: List<ClonedVoice>) {
        _clonedVoices.value = voices
        viewModelScope.launch {
            runCatching {
                val enc = CLONED_VOICES_JSON.encodeToString(voices)
                ctx.settingsDataStore.edit { it[KEY_CLONED_VOICES] = enc }
            }.onFailure { Log.w("BadgeViewModel", "保存复刻音色失败", it) }
        }
    }
    fun saveEnableCloud(ctx: Context, enable: Boolean) {
        _enableCloud.value = enable
        viewModelScope.launch { ctx.settingsDataStore.edit { it[KEY_ENABLE_CLOUD] = if (enable) "1" else "0" } }
    }

    /** 保存 APP 主题模式, 立即生效 + 重启后保留 */
    fun saveThemeMode(ctx: Context, mode: ThemeMode) {
        _themeMode.value = mode
        val v = when (mode) {
            ThemeMode.FollowSystem -> "0"
            ThemeMode.Light -> "1"
            ThemeMode.Dark -> "2"
        }
        viewModelScope.launch { ctx.settingsDataStore.edit { it[KEY_THEME_MODE] = v } }
    }

    /** 保存手机读卡开关：立即生效 + 重启后按保存值自动恢复 reader mode */
    fun savePhoneNfcReadMode(ctx: Context, enable: Boolean) {
        _phoneNfcReadMode.value = enable
        viewModelScope.launch {
            ctx.settingsDataStore.edit { it[KEY_PHONE_NFC_READ] = if (enable) "1" else "0" }
        }
    }

    /** P2-14: 通知同步级别立即生效（监听服务直接读 DataStore，无需重连设备） */
    fun saveNotifySyncLevel(ctx: Context, level: NotifySyncLevel) {
        settingsNotifySyncLevel.value = level
        viewModelScope.launch { ctx.settingsDataStore.edit { it[KEY_NOTIFY_SYNC_LEVEL] = level.code } }
    }

    /**
     * Activity 结束/进程切换时释放云管线持有的 WebSocket / HTTP 连接。
     * 管线跑在自己的线程池上, 不随 viewModelScope 取消, 必须显式收尾。
     */
    override fun onCleared() {
        runCatching { cloudPipeline.cancelCurrent() }
            .onFailure { Log.w("BadgeViewModel", "取消云管线失败", it) }
        super.onCleared()
    }
}

// ====================== MainActivity ======================

class MainActivity : ComponentActivity() {

    private lateinit var permissions: PermissionManager
    private var vm: BadgeViewModel? = null
    /** 本 Activity 实例是否已绑定 BleService（bindService 只能对应一次 unbind） */
    private var isBound = false

    /**
     * 启动并绑定 BLE 前台服务（幂等）。
     *
     * Android 14 时序炸弹修复：不能在 onCreate 无条件 startForegroundService ——
     * 此时 BLUETOOTH_CONNECT 运行时权限大概率尚未授予，BleService.onCreate 里的
     * startForeground(FOREGROUND_SERVICE_TYPE_CONNECTED_DEVICE) 会抛 SecurityException
     * （被 catch 后服务并未真正进入前台），5 秒后系统以 ForegroundServiceDidNotStartInTime 崩溃。
     * 因此统一走本方法：
     *  - 权限已就绪 → 立即 startForegroundService + bindService；
     *  - 未就绪     → 直接返回，由 onCreate/onResume 中对 bleReady 的监听在授权回调后再启动。
     * 启动用 [Companion.hasStartedService] 做进程级幂等，绑定用 [isBound] 做实例级幂等。
     */
    private fun maybeStartBleService() {
        if (!hasStartedService) {
            if (!PermissionManager.hasBlePermissions(this)) return // 权限未就绪，等授权回调后再试
            // 启动成功才置位：startForegroundService 可能抛 SecurityException /
            // ForegroundServiceStartNotAllowedException（或返回 null），若先置位会导致本进程内再也不重试。
            val started = runCatching {
                startForegroundService(Intent(this, BleService::class.java))
            }.onFailure {
                Log.w("MainActivity", "startForegroundService 失败, 等待下次重试", it)
            }.getOrNull()
            hasStartedService = started != null
        }
        if (!isBound) {
            isBound = bindService(Intent(this, BleService::class.java),
                bleServiceConn, BIND_AUTO_CREATE or BIND_IMPORTANT)
        }
    }

    private val bleServiceConn = object : ServiceConnection {
        override fun onServiceConnected(name: ComponentName?, service: IBinder?) {
            val ble = (service as BleService.LocalBinder).getService()
            vm?.bleService?.value = ble
        }
        override fun onServiceDisconnected(name: ComponentName?) {
            vm?.bleService?.value = null
            // 服务进程异常终止时允许后续 onResume 重新 startForegroundService
            hasStartedService = false
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        // SplashScreen API: 必须在 super.onCreate 之前调用, 注入 windowSplashScreenBackground/Icon
        installSplashScreen()
        super.onCreate(savedInstanceState)
        permissions = PermissionManager(this@MainActivity)
        createChannels()
        // 前台服务：BLE 保持连接。
        // Android 14 时序修复：权限就绪后才能启动 —— 已授权则立即启动；
        // 未授权则挂起，等 PermissionManager 授权回调把 bleReady 置 true 后再启动。
        maybeStartBleService()
        lifecycleScope.launch {
            permissions.bleReady.collect { ready -> if (ready) maybeStartBleService() }
        }
        // P3.3: 启动时检查未处理崩溃记录, 若有则通过 toast 提示(不阻塞入口)
        lifecycleScope.launch(Dispatchers.IO) {
            val crashes = CrashLogger.getPendingCrashes()
            if (crashes.isNotEmpty()) {
                val recentSummary = crashes.first().let { f ->
                    runCatching { f.readLines().joinToString("\n") }.getOrDefault(f.name)
                }
                Log.w("MainActivity", "Pending crashes: ${crashes.size}. 最近文件: ${crashes.first().name}\n$recentSummary")
                // vm 稍后在 setContent 内赋值; 此处稍后推一次 toast, 用 runOnUiThread 避免协程跨上下文丢失
                runOnUiThread {
                    val v = vm
                    if (v != null) {
                        v.toast("检测到 ${crashes.size} 条崩溃记录（仅提示一次，日志保留在 filesDir/crash）")
                    }
                }
                // 已提示即标记为已处理（改名为 *.reported，文件保留供 adb pull），
                // 避免每次冷启动重复 toast，也让崩溃文件进入 P0-01 的数量/天数清理闭环。
                CrashLogger.markReported(crashes)
            }
        }

        setContent {
            val vm: BadgeViewModel = viewModel()
            this@MainActivity.vm = vm
            LaunchedEffect(Unit) {
                permissions.recomputeFlags()
                vm.loadPrefs(this@MainActivity)
            }
            val snack = remember { SnackbarHostState() }
            val scope = rememberCoroutineScope()
            LaunchedEffect(Unit) {
                vm.toast.collect { msg ->
                    scope.launch { snack.showSnackbar(msg) }
                }
            }
            val ble by vm.bleService.collectAsState()
            val bleState by (ble?.state ?: remember { MutableStateFlow<BleState>(BleState.Idle) }).collectAsState()
            val xfer by (ble?.transferState ?: remember { MutableStateFlow<TransferState>(TransferState.Idle) }).collectAsState()
            val tabIdx by vm.tabIndex.collectAsState()
            val themeMode by vm.themeMode.collectAsState()
            /* 手机读卡做成 App 级能力：状态与 reader mode 注册都放在 Activity 根部，
             * 不随 Tab 切换销毁；开关持久化在 ViewModel/DataStore。
             * 全 App 只此一处 enableReaderMode，避免多处注册互相抢卡。 */
            val phoneReadMode by vm.phoneNfcReadMode.collectAsState()
            val phoneNfc = rememberPhoneNfcState(readMode = phoneReadMode)
            val phoneNfcExec = remember { PhoneNfcExecState() }
            PhoneNfcExecEffect(
                ble = ble,
                connected = bleState is BleState.Connected,
                readMode = phoneReadMode,
                nfc = phoneNfc,
                exec = phoneNfcExec,
            )
            val onPhoneReadModeChange: (Boolean) -> Unit = { on ->
                vm.savePhoneNfcReadMode(this@MainActivity, on)
                phoneNfc.lastEvent = if (on) {
                    "✅ 已开启手机读卡（跨页面常驻），请把卡贴到手机 NFC 区域"
                } else {
                    "⏹ 已关闭手机读卡"
                }
            }
            // 大屏断点：≥600dp 用侧栏 + 居中内容（两栏），手机仍用底部导航
            val isWide = LocalConfiguration.current.screenWidthDp >= 600

            BadgeTheme(themeMode = themeMode) {
                Scaffold(
                    topBar = { BleStatusBar(state = bleState, xfer = xfer) },
                    bottomBar = { if (!isWide) BottomNav(vm = vm) },
                    snackbarHost = { SnackbarHost(snack) { data ->
                        /* B1: Snackbar 语义色 —— 按文案前缀/关键字选容器色，
                         * 失败（❌/✖/失败/不可用/超时）红、成功（✅/✔/▶️）绿，其余中性。 */
                        val cs = MaterialTheme.colorScheme
                        val msg = data.visuals.message
                        val isError = msg.startsWith("❌") || msg.startsWith("✖") ||
                            msg.contains("失败") || msg.contains("不可用") || msg.contains("超时")
                        val isSuccess = msg.startsWith("✅") || msg.startsWith("✔") || msg.startsWith("▶️")
                        val container = when {
                            isError -> cs.errorContainer
                            isSuccess -> extendedColors().successContainer
                            else -> cs.surfaceVariant
                        }
                        val content = when {
                            isError -> cs.onErrorContainer
                            isSuccess -> extendedColors().onSuccessContainer
                            else -> cs.onSurfaceVariant
                        }
                        Snackbar(
                            snackbarData = data,
                            shape = BadgeRadius.innerShape,
                            containerColor = container,
                            contentColor = content,
                        )
                    }}
                ) { pad ->
                    Row(Modifier.fillMaxSize().padding(pad)) {
                        if (isWide) SideNav(vm = vm)
                        Box(
                            modifier = Modifier.weight(1f).fillMaxHeight(),
                            contentAlignment = Alignment.TopCenter,
                        ) {
                            Crossfade(
                                targetState = tabIdx,
                                animationSpec = tween(durationMillis = 300),
                                modifier = Modifier.fillMaxHeight().widthIn(max = 600.dp),
                                label = "PageSwitch",
                            ) { idx ->
                                Box(
                                    Modifier.fillMaxSize().testTag(
                                        when (idx) {
                                            0 -> "page_image"
                                            1 -> "page_voice"
                                            2 -> "page_ai"
                                            else -> "page_settings"
                                        }
                                    )
                                ) {
                                    when (idx) {
                                        0 -> ImagePage(
                                            vm = vm,
                                            permissions = permissions,
                                            phoneNfc = phoneNfc,
                                            phoneNfcExec = phoneNfcExec,
                                            phoneNfcReadMode = phoneReadMode,
                                            onPhoneNfcReadModeChange = onPhoneReadModeChange,
                                            modifier = Modifier.fillMaxSize(),
                                        )
                                        1 -> VoicePageScreen(vm = vm, modifier = Modifier.fillMaxSize())
                                        2 -> AiChatPageScreen(vm = vm, modifier = Modifier.fillMaxSize())
                                        3 -> SettingsPageScreen(vm = vm,
                                            permissions = permissions,
                                            phoneNfc = phoneNfc,
                                            modifier = Modifier.fillMaxSize())
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    override fun onResume() {
        super.onResume()
        // 从系统权限对话框 / 应用设置页返回时重算权限状态并尝试启动服务：
        // ImagePage 用的是自己的 rememberLauncherForActivityResult，授权后不会触发
        // PermissionManager 的 recomputeFlags，这里兜底刷新，保证 bleReady 等标志真实、
        // 服务启动时机不被错过。
        permissions.recomputeFlags()
        maybeStartBleService()
    }

    override fun onDestroy() {
        if (isBound) runCatching { unbindService(bleServiceConn) }
        super.onDestroy()
    }

    private fun createChannels() {
        val ch = NotificationChannel(
            "badge_ble_channel", "吧唧 BLE 服务",
            NotificationManager.IMPORTANCE_LOW).apply {
            description = "保持与电子吧唧的蓝牙连接"
        }
        (getSystemService(NOTIFICATION_SERVICE) as NotificationManager).createNotificationChannel(ch)
    }

    companion object {
        /**
         * 进程级幂等标志：本进程内只允许发出一次 startForegroundService，
         * 避免权限回调 / 屏幕旋转重建 Activity 时对已在前台运行的服务重复启动。
         * 进程被杀后该标志随之复位，冷启动会重新走一次正常启动流程。
         */
        private var hasStartedService = false
    }
}
