package com.btdetails.badge

import android.app.Activity
import android.content.Context
import android.os.Build
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.selection.selectable
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Bedtime
import androidx.compose.material.icons.outlined.Bluetooth
import androidx.compose.material.icons.outlined.BrightnessMedium
import androidx.compose.material.icons.outlined.BluetoothDisabled
import androidx.compose.material.icons.outlined.Cloud
import androidx.compose.material.icons.outlined.DarkMode
import androidx.compose.material.icons.outlined.Info
import androidx.compose.material.icons.outlined.Notifications
import androidx.compose.material.icons.outlined.Palette
import androidx.compose.material.icons.outlined.Schedule
import androidx.compose.material.icons.outlined.VolumeUp
import androidx.compose.material.icons.outlined.PermDeviceInformation
import androidx.compose.material.icons.outlined.Refresh
import androidx.compose.material.icons.outlined.SmartButton
import androidx.compose.material.icons.outlined.SpeakerPhone
import androidx.compose.material.icons.outlined.Timer
import androidx.compose.material.icons.outlined.Wifi
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.FilterChip
import androidx.compose.material3.FilterChipDefaults
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Slider
import androidx.compose.material3.Surface
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.text.selection.SelectionContainer
import androidx.compose.material.icons.outlined.Delete
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalClipboardManager
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.input.PasswordVisualTransformation
import androidx.compose.ui.text.input.VisualTransformation
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.compose.material3.IconButton
import com.btdetails.badge.cloud.CloudDefaults
import com.btdetails.badge.permissions.PermissionManager
import com.btdetails.badge.ui.components.CardItem
import com.btdetails.badge.ui.components.SectionTitle
import com.btdetails.badge.ui.theme.ThemeMode
import com.btdetails.badge.ui.theme.extendedColors
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.launch
import org.json.JSONObject

/**
 * 设置页 Tab（v2.0 UI 美化版）
 *
 * 改进：
 *   - 卡片内边距 16dp，元素间距 10dp
 *   - 按钮高度 ≥48dp（符合 Material Design 无障碍标准）
 *   - 字号层级：标题17sp/卡片标题15sp/正文14sp/辅助12sp
 *   - 增大点击区域，FilterChip/颜色圈/按钮均可触
 *   - 移除电量读取功能（吧唧硬件未支持）
 */
@Composable
fun SettingsPageScreen(
    vm: BadgeViewModel,
    permissions: PermissionManager,
    modifier: Modifier = Modifier
) {
    val ctx = LocalContext.current
    val scope = rememberCoroutineScope()
    val extended = extendedColors()
    val ble by vm.bleService.collectAsState()
    /* 离开设置页（切 Tab/返回）时主动中止 NFC 分片会话：
     * 发送协程会在下一检查点退出并向固件补发 ABORT(flags bit1)，避免固件侧残留半帧会话。 */
    val bleRef = rememberUpdatedState(ble)
    DisposableEffect(Unit) {
        onDispose { bleRef.value?.cancelNfcFileWrite() }
    }
    val bleState by (ble?.state ?: remember {
        MutableStateFlow(BleState.Idle)
    }).collectAsState()
    val devInfo by (ble?.devInfoResult ?: remember {
        MutableStateFlow<String?>(null)
    }).collectAsState()
    /* 固件能力集: 固件实际暴露的 BLE 服务短 UUID 集合(由 GATT 服务发现结果生成)。
     * 固件未实现的服务(通知推送 0x1100 / NFC 编辑 0x1200 / 设备配置 0x1400)
     * 据此把入口置灰, 避免用户点到"必然失败且无明确反馈"的功能。
     * OTA 固件升级已于 2026-11-04 整体下线（仅保留 USB 烧录），不再出现在能力集。 */
    val capabilities by (ble?.capabilities ?: remember {
        MutableStateFlow<Set<Int>>(emptySet())
    }).collectAsState()
    // 固件尚未实现的功能, 对应的 16-bit 服务短 UUID
    val CAP_NFC_EDIT = BleProtocol.shortOf(BleProtocol.SERVICE_NFC_EDIT)
    /* 未连接时 capabilities 为空, 此时不应把入口全部置灰(会让人误以为功能缺失),
     * 故只在"已连接且能力集非空"时才判定为不支持。 */
    val connected = bleState is BleState.Connected
    fun unsupported(shortUuid: Int) =
        connected && capabilities.isNotEmpty() && !capabilities.contains(shortUuid)

    val apiKey by vm.apiKey.collectAsState()
    val systemPrompt by vm.systemPrompt.collectAsState()
    val ttsVoice by vm.ttsVoice.collectAsState()
    val enableCloud by vm.enableCloud.collectAsState()
    val themeMode by vm.themeMode.collectAsState()

    // OTA 固件升级已于 2026-11-04 整体下线（仅保留 USB 烧录），固件选包回调已删除。

    var showPowerOffDialog by remember { mutableStateOf(false) }

    Column(
        modifier
            .verticalScroll(rememberScrollState())
            .padding(horizontal = 16.dp, vertical = 12.dp),
        verticalArrangement = Arrangement.spacedBy(14.dp)
    ) {

        SectionTitle("A. 吧唧设备配置")

        // A0 设备连接状态
        CardItem(Icons.Outlined.Bluetooth, "设备连接状态") {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                modifier = Modifier.fillMaxWidth()
            ) {
                Column(Modifier.weight(1f)) {
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        Icon(
                            if (bleState is BleState.Connected) Icons.Outlined.Bluetooth
                            else Icons.Outlined.BluetoothDisabled,
                            null,
                            tint = if (bleState is BleState.Connected) MaterialTheme.colorScheme.primary
                                   else MaterialTheme.colorScheme.outline,
                            modifier = Modifier.size(26.dp)
                        )
                        Spacer(Modifier.width(8.dp))
                        Text(
                            when (val s = bleState) {
                                is BleState.Connected -> "已连接 ${s.deviceName}"
                                is BleState.Scanning -> "扫描中..."
                                is BleState.Connecting -> "连接中..."
                                is BleState.Disconnected -> "已断开"
                                else -> "未连接"
                            },
                            fontSize = 15.sp,
                            fontWeight = FontWeight.W600
                        )
                    }
                    if (bleState is BleState.Connected) {
                        Spacer(Modifier.height(6.dp))
                        Text(
                            "MAC: ${(bleState as BleState.Connected).mac}   RSSI: ${(bleState as BleState.Connected).rssi} dBm",
                            fontSize = 12.sp,
                            color = MaterialTheme.colorScheme.onSurfaceVariant
                        )
                    }
                }
                OutlinedButton(
                    onClick = { ble?.readDeviceInfo() },
                    modifier = Modifier.height(48.dp)
                ) {
                    Icon(Icons.Outlined.Refresh, null, Modifier.size(18.dp))
                    Spacer(Modifier.width(6.dp))
                    Text("读取设备信息", fontSize = 14.sp)
                }
            }
        }

        // A1 亮度
        var brightness by remember { mutableFloatStateOf(80f) }
        CardItem(Icons.Outlined.Palette, "屏幕亮度") {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                modifier = Modifier.fillMaxWidth()
            ) {
                Text(
                    "${brightness.toInt()}%",
                    fontSize = 16.sp,
                    fontWeight = FontWeight.W700,
                    modifier = Modifier.width(48.dp)
                )
                Slider(
                    value = brightness,
                    onValueChange = { brightness = it },
                    onValueChangeFinished = { ble?.setBrightness(brightness.toInt()) },
                    valueRange = 0f..100f,
                    modifier = Modifier.weight(1f)
                )
            }
        }

        // A1.5 提示音音量(设备输出满幅硬顶 80%, 喇叭供电上限)
        var volume by remember { mutableFloatStateOf(50f) }
        CardItem(Icons.Outlined.VolumeUp, "提示音音量",
            desc = "刷卡提示音 / TTS 播报共用; 输出满幅已限 80% 保护喇叭") {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                modifier = Modifier.fillMaxWidth()
            ) {
                Text(
                    "${volume.toInt()}%",
                    fontSize = 16.sp,
                    fontWeight = FontWeight.W700,
                    modifier = Modifier.width(48.dp)
                )
                Slider(
                    value = volume,
                    onValueChange = { volume = it },
                    onValueChangeFinished = { ble?.setVolume(volume.toInt()) },
                    valueRange = 0f..100f,
                    modifier = Modifier.weight(1f)
                )
            }
        }

        // A1.6 背光自动调光/熄灭
        var dimSec by remember { mutableIntStateOf(20) }
        var offSec by remember { mutableIntStateOf(120) }
        CardItem(Icons.Outlined.BrightnessMedium, "背光自动调光",
            desc = "无操作后先调光再熄灭; 即时生效并持久化到吧唧") {
            Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                    verticalAlignment = Alignment.CenterVertically
                ) {
                    Text("调光", fontSize = 13.sp, modifier = Modifier.width(64.dp))
                    listOf(10, 20, 30, 60).forEach { sec ->
                        FilterChip(
                            selected = dimSec == sec,
                            onClick = {
                                dimSec = sec
                                ble?.setBacklightTimeouts(sec, offSec, 15)
                            },
                            label = { Text("${sec}s", fontSize = 13.sp) },
                            modifier = Modifier.weight(1f).height(40.dp)
                        )
                    }
                }
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                    verticalAlignment = Alignment.CenterVertically
                ) {
                    Text("熄灭", fontSize = 13.sp, modifier = Modifier.width(64.dp))
                    listOf(60, 120, 300, 600).forEach { sec ->
                        FilterChip(
                            selected = offSec == sec,
                            onClick = {
                                offSec = sec
                                ble?.setBacklightTimeouts(dimSec, sec, 15)
                            },
                            label = { Text("${sec}s", fontSize = 13.sp) },
                            modifier = Modifier.weight(1f).height(40.dp)
                        )
                    }
                }
            }
        }

        // A2 旋转(圆屏 LCD 无此需求, 诚实标注不支持)
        CardItem(Icons.Outlined.SpeakerPhone, "屏幕旋转",
            desc = "圆屏显示无方向性, 此设备不支持旋转") {
            Text(
                "该设备不支持屏幕旋转",
                fontSize = 13.sp,
                color = MaterialTheme.colorScheme.onSurfaceVariant
            )
        }

        // A3 主题色
        var themeIndex by remember { mutableIntStateOf(0) }
        val themeColors = listOf(
            Triple(Color(0xFF111111), "深黑", 0),
            Triple(Color(0xFFF5F5F5), "纯白", 1),
            Triple(Color(0xFF3B82F6), "蓝", 2),
            Triple(Color(0xFFEF4444), "红", 3),
            Triple(Color(0xFF10B981), "绿", 4),
            Triple(Color(0xFFF59E0B), "黄", 5),
            Triple(Color(0xFF8B5CF6), "紫", 6),
        )
        CardItem(Icons.Outlined.Palette, "主题色") {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(12.dp)
            ) {
                themeColors.forEach { (color, name, idx) ->
                    Column(
                        horizontalAlignment = Alignment.CenterHorizontally,
                        modifier = Modifier
                            .weight(1f)
                            .clickable {
                                themeIndex = idx
                                ble?.setThemeColor(
                                    (color.red * 255).toInt().coerceIn(0, 255),
                                    (color.green * 255).toInt().coerceIn(0, 255),
                                    (color.blue * 255).toInt().coerceIn(0, 255)
                                )
                            }
                    ) {
                        Box(
                            modifier = Modifier
                                .size(42.dp)
                                .clip(CircleShape)
                                .background(color)
                                .border(
                                    width = if (themeIndex == idx) 3.dp else 1.dp,
                                    color = if (themeIndex == idx) MaterialTheme.colorScheme.primary
                                           else MaterialTheme.colorScheme.outline,
                                    shape = CircleShape
                                )
                        )
                        Spacer(Modifier.height(4.dp))
                        Text(name, fontSize = 12.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
                    }
                }
            }
        }

        // A3.5 APP 主题模式(浅色 / 深色 / 跟随系统)
        CardItem(Icons.Outlined.DarkMode, "APP 主题模式",
            desc = "选择吧唧 APP 的浅色 / 深色外观, 重启后保留") {
            val modes = listOf(
                Triple(ThemeMode.FollowSystem, "跟随系统", 0),
                Triple(ThemeMode.Light, "浅色", 1),
                Triple(ThemeMode.Dark, "深色", 2),
            )
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(10.dp)
            ) {
                modes.forEach { (mode, label, _) ->
                    FilterChip(
                        selected = themeMode == mode,
                        onClick = { vm.saveThemeMode(ctx, mode) },
                        label = { Text(label, fontSize = 14.sp) },
                        modifier = Modifier.weight(1f).height(48.dp),
                        colors = FilterChipDefaults.filterChipColors(
                            selectedContainerColor = MaterialTheme.colorScheme.primaryContainer,
                            selectedLabelColor = MaterialTheme.colorScheme.onPrimaryContainer,
                        )
                    )
                }
            }
        }

        // A4 时间制式(12/24h, 设备端立即刷新并持久化)
        var use24h by remember { mutableIntStateOf(1) }
        CardItem(Icons.Outlined.Schedule, "时间制式") {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(10.dp)
            ) {
                FilterChip(
                    selected = use24h == 1,
                    onClick = { use24h = 1; ble?.setTimeFormat(true) },
                    label = { Text("24 小时制", fontSize = 14.sp) },
                    modifier = Modifier.weight(1f).height(48.dp)
                )
                FilterChip(
                    selected = use24h == 0,
                    onClick = { use24h = 0; ble?.setTimeFormat(false) },
                    label = { Text("12 小时制", fontSize = 14.sp) },
                    modifier = Modifier.weight(1f).height(48.dp)
                )
            }
        }

        // A4.5 闲置自动深睡超时
        var sleepMin by remember { mutableIntStateOf(5) }
        CardItem(Icons.Outlined.Bedtime, "自动休眠",
            desc = "无操作达到该时长后进入深度睡眠(KEY/触摸可唤醒)") {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(8.dp)
            ) {
                listOf(5, 10, 15, 30, 60).forEach { m ->
                    FilterChip(
                        selected = sleepMin == m,
                        onClick = {
                            sleepMin = m
                            ble?.setSleepTimeout(m)
                        },
                        label = { Text("${m}min", fontSize = 13.sp) },
                        modifier = Modifier.weight(1f).height(40.dp)
                    )
                }
            }
        }

        // A5 快捷操作
        CardItem(Icons.Outlined.SmartButton, "快捷操作") {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(10.dp)
            ) {
                OutlinedButton(
                    onClick = { ble?.beep(300); vm.toast("吧唧蜂鸣中...") },
                    modifier = Modifier.weight(1f).height(48.dp)
                ) { Text("🔔 蜂鸣", fontSize = 14.sp) }
                OutlinedButton(
                    onClick = { ble?.reboot(); vm.toast("设备重启中...") },
                    modifier = Modifier.weight(1f).height(48.dp)
                ) { Text("🔄 重启", fontSize = 14.sp) }
                OutlinedButton(
                    onClick = { showPowerOffDialog = true },
                    modifier = Modifier.weight(1f).height(48.dp),
                    colors = ButtonDefaults.outlinedButtonColors(contentColor = MaterialTheme.colorScheme.error)
                ) { Text("⏻ 关机", fontSize = 14.sp) }
            }
        }

        // A6 媒体控制
        CardItem(Icons.Outlined.SpeakerPhone, "媒体控制（视频）") {
            /* 固件解码器只支持 MJPEG(ESP32-S3 无 H.264 解码), 支持后缀 .avi/.mjpeg/.mjpg。
             * 原默认 demo.mp4 + 提示 "(.mp4)" 会让人直接放普通手机视频上去 → 必然播不了。 */
            var vname by remember { mutableStateOf("demo.avi") }
            Row(
                verticalAlignment = Alignment.CenterVertically,
                modifier = Modifier.fillMaxWidth()
            ) {
                OutlinedTextField(
                    value = vname,
                    onValueChange = { s ->
                        // ASCII 白名单过滤，与固件 img_filename_valid 一致
                        vname = s.filter { c ->
                            c in 'a'..'z' || c in 'A'..'Z' || c in '0'..'9' ||
                            c == '-' || c == '_' || c == '.'
                        }.take(22)
                    },
                    modifier = Modifier.weight(1f),
                    label = { Text("视频文件名(.avi/.mjpeg)", fontSize = 13.sp) },
                    singleLine = true
                )
                Spacer(Modifier.width(10.dp))
                Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    Button(
                        onClick = {
                            /* 固件只有 MJPEG 解码器: 后缀不对时直接提示, 而不是发过去
                             * 后设备静默无反应(用户会以为"视频功能坏了")。 */
                            val supported = vname.endsWith(".avi", true) ||
                                    vname.endsWith(".mjpeg", true) ||
                                    vname.endsWith(".mjpg", true)
                            if (supported) {
                                ble?.playVideo(vname); vm.toast("已发送播放")
                            } else {
                                vm.toast("仅支持 MJPEG 视频(.avi/.mjpeg)，普通 mp4 需先用 ffmpeg 转码")
                            }
                        },
                        modifier = Modifier.height(48.dp),
                        contentPadding = androidx.compose.foundation.layout.PaddingValues(
                            horizontal = 16.dp, vertical = 0.dp
                        )
                    ) { Text("播放", fontSize = 14.sp) }
                    OutlinedButton(
                        onClick = { ble?.stopVideo(); vm.toast("已停止") },
                        modifier = Modifier.height(48.dp),
                        contentPadding = androidx.compose.foundation.layout.PaddingValues(
                            horizontal = 16.dp, vertical = 0.dp
                        )
                    ) { Text("停止", fontSize = 14.sp) }
                }
            }
        }

        // A7 WiFi + 时间
        CardItem(Icons.Outlined.Wifi, "WiFi 配置") {
            var ssid by remember { mutableStateOf("") }
            var pwd by remember { mutableStateOf("") }
            Column(verticalArrangement = Arrangement.spacedBy(10.dp)) {
                Row(verticalAlignment = Alignment.Bottom) {
                    Column(
                        modifier = Modifier.weight(1f),
                        verticalArrangement = Arrangement.spacedBy(10.dp)
                    ) {
                        OutlinedTextField(
                            value = ssid,
                            // P0 修复：SSID 上限是 32 字节(802.11 标准)，中文按 UTF-8 字节截断
                            onValueChange = { ssid = BleProtocol.truncateUtf8Bytes(it, 32) },
                            label = { Text("WiFi SSID", fontSize = 13.sp) },
                            singleLine = true,
                            modifier = Modifier.fillMaxWidth()
                        )
                        OutlinedTextField(
                            value = pwd,
                            // P0 修复：密码上限是 64 字节，中文按 UTF-8 字节截断（原 take(64) 按字符，
                            // 中文可达 192 字节 → 协议层校验异常未捕获 → APP 崩溃）
                            onValueChange = { pwd = BleProtocol.truncateUtf8Bytes(it, 64) },
                            label = { Text("WiFi 密码", fontSize = 13.sp) },
                            singleLine = true,
                            modifier = Modifier.fillMaxWidth()
                        )
                    }
                    Spacer(Modifier.width(10.dp))
                    Button(
                        onClick = {
                            if (ssid.isBlank()) { vm.toast("请输入 SSID"); return@Button }
                            ble?.sendWifiConfig(ssid, pwd)
                            vm.toast("已发送 WiFi 配置")
                        },
                        modifier = Modifier.height(48.dp),
                        contentPadding = androidx.compose.foundation.layout.PaddingValues(
                            horizontal = 16.dp, vertical = 0.dp
                        )
                    ) { Text("下发", fontSize = 14.sp) }
                }
            }
        }

        CardItem(Icons.Outlined.Timer, "时间同步") {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                modifier = Modifier.fillMaxWidth()
            ) {
                Text(
                    "将手机当前时间同步到吧唧 RTC",
                    fontSize = 14.sp,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.weight(1f)
                )
                Button(
                    onClick = { ble?.sendTimeSync(); vm.toast("已下发时间同步") },
                    modifier = Modifier.height(48.dp)
                ) {
                    Text("立即同步", fontSize = 14.sp)
                }
            }
        }

        // A8 设备信息
        CardItem(Icons.Outlined.PermDeviceInformation, "设备信息") {
            val info = devInfo
            val parsed = runCatching { info?.let { parseDeviceInfo(it) } }.getOrNull()
            Column(
                modifier = Modifier.fillMaxWidth(),
                verticalArrangement = Arrangement.spacedBy(6.dp)
            ) {
                if (parsed != null) {
                    parsed.forEach { (k, v) ->
                        Text("$k: $v", fontSize = 14.sp, color = MaterialTheme.colorScheme.onSurface)
                    }
                } else if (info != null) {
                    Text(info, fontSize = 14.sp, color = MaterialTheme.colorScheme.onSurface)
                } else {
                    Text(
                        "尚未读取（点击「读取设备信息」按钮获取固件版本/分辨率等信息）",
                        fontSize = 14.sp,
                        color = MaterialTheme.colorScheme.onSurfaceVariant
                    )
                }
            }
        }

        // A9 NFC 映射编辑器 (最小闭环 Phase 2: 抓卡→UID 回显 / 读 nfc_map.txt 预览 / 写回后校验)
        CardItem(
            Icons.Outlined.SmartButton,
            "NFC 映射编辑器",
            desc = if (unsupported(CAP_NFC_EDIT))
                "当前固件未暴露 NFC 编辑服务(0x1200)，需先升级固件（file_read/file_write/capture_uid 三特征缺一不可）"
            else if (connected)
                "远程编辑 SD 卡 nfc_map.txt：抓卡填 UID、读取预览、编辑后写回，固件自动热重载"
            else "连接吧唧设备后自动按固件能力启用/禁用"
        ) {
            val nfcAvailable = connected && !unsupported(CAP_NFC_EDIT)
            // 三路结构化结果订阅
            val capturedUid by (ble?.nfcCapturedUid
                ?: remember { MutableStateFlow<String?>(null) }).collectAsState()
            val nfcReadResult by (ble?.nfcReadResult
                ?: remember { MutableStateFlow<Result<ByteArray>?>(null) }).collectAsState()
            val nfcWriteResult by (ble?.nfcWriteResult
                ?: remember { MutableStateFlow<Result<Unit>?>(null) }).collectAsState()

            var nfcMapText by remember { mutableStateOf("") }
            var captureBusy by remember { mutableStateOf(false) }
            var readBusy by remember { mutableStateOf(false) }
            var writeBusy by remember { mutableStateOf(false) }
            var lastStatus by remember { mutableStateOf("等待操作") }
            val extendedColor = extended

            // ── 快速添加规则表单状态 ──
            var formOpen by remember { mutableStateOf(false) }
            var fKind by remember { mutableIntStateOf(0) }          // 0普通 1计数 2轮播 3时段
            var fUid by remember { mutableStateOf("") }
            var fCount by remember { mutableStateOf("3") }
            var fWindow by remember { mutableStateOf("9-18") }
            var fImg by remember { mutableStateOf("") }             // 普通/计数=图片; 轮播=多图|分隔; 时段=白天图
            var fNightImg by remember { mutableStateOf("") }        // 时段=夜间图
            var fAudio by remember { mutableStateOf("") }
            var fScreen by remember { mutableIntStateOf(0) }        // 0不跳 1HOME 2GALLERY
            var advOpen by remember { mutableStateOf(false) }       // 高级 CSV 编辑折叠

            // 请求抓卡 → 等结果
            LaunchedEffect(capturedUid, captureBusy) {
                if (!captureBusy) return@LaunchedEffect
                val uid = capturedUid
                if (uid != null) {
                    captureBusy = false
                    if (uid.isEmpty()) {
                        lastStatus = "❌ 抓卡命令下发失败"
                    } else {
                        fUid = uid  // 自动填入快速添加表单, 免去手动复制
                        formOpen = true
                        lastStatus = "🎴 抓到卡 UID=$uid，已自动填入下方表单，填好图片名后点「追加到规则」"
                    }
                }
            }
            // 读 nfc_map.txt
            LaunchedEffect(nfcReadResult, readBusy) {
                if (!readBusy) return@LaunchedEffect
                val r = nfcReadResult ?: return@LaunchedEffect
                readBusy = false
                r.onSuccess { bytes ->
                    nfcMapText = bytes.toString(Charsets.UTF_8)
                    lastStatus = "📄 读取成功 (${bytes.size} B)，共 ${nfcMapText.lineSequence().filterNot { it.isBlank() }.count()} 条非空规则"
                }.onFailure {
                    lastStatus = "❌ 读取失败: ${it.message}"
                }
            }
            // 写 nfc_map.txt
            LaunchedEffect(nfcWriteResult, writeBusy) {
                if (!writeBusy) return@LaunchedEffect
                val r = nfcWriteResult ?: return@LaunchedEffect
                writeBusy = false
                r.onSuccess {
                    lastStatus = "✅ 写入成功，固件已自动 nfc_action_reload() 热重载，无需重启吧唧"
                }.onFailure {
                    lastStatus = "❌ 写入失败: ${it.message}"
                }
            }
            /* 超时兜底（P2-04）：以下场景收不到任何回包，原先 busy 永不复位、按钮永久 disabled：
             *  - 抓卡 10s 内没有刷卡；
             *  - 读取空/不存在的 nfc_map.txt（固件只回空包 EOF，原解析在无缓冲时直接忽略）；
             *  - 写入过程断连或固件漏发 0xFD 状态。
             * 写入上限 15s = 分片整帧 10s 总超时 + 结果回传余量。 */
            LaunchedEffect(captureBusy) {
                if (!captureBusy) return@LaunchedEffect
                delay(10_000)
                if (captureBusy) {
                    captureBusy = false
                    lastStatus = "❌ 抓卡超时（10 秒内未读到卡片），请重试"
                }
            }
            LaunchedEffect(readBusy) {
                if (!readBusy) return@LaunchedEffect
                delay(10_000)
                if (readBusy) {
                    readBusy = false
                    lastStatus = "❌ 读取超时（10 秒未收到结果），请重试"
                }
            }
            LaunchedEffect(writeBusy) {
                if (!writeBusy) return@LaunchedEffect
                delay(15_000)
                if (writeBusy) {
                    writeBusy = false
                    lastStatus = "❌ 写入超时（15 秒未收到固件结果），请重试"
                }
            }
            // 断连时立即解锁三个操作：服务端只复位 NFC 缓冲，不感知 UI 的 busy 状态
            LaunchedEffect(connected) {
                if (!connected) {
                    captureBusy = false
                    readBusy = false
                    writeBusy = false
                    lastStatus = "⚠️ 蓝牙已断开，操作已取消"
                }
            }

            Row(
                horizontalArrangement = Arrangement.spacedBy(8.dp),
                modifier = Modifier.fillMaxWidth()
            ) {
                Button(
                    onClick = {
                        if (!nfcAvailable) return@Button
                        captureBusy = true
                        if (ble?.requestNfcCapture() == true) {
                            lastStatus = "🎙️ 已进入一次性抓卡模式，请在 10 秒内把卡片贴到吧唧背面"
                        } else {
                            lastStatus = "❌ 抓卡不可用（固件未暴露 0x1203）"
                            captureBusy = false
                        }
                    },
                    enabled = nfcAvailable && !captureBusy,
                    modifier = Modifier
                        .height(48.dp)
                        .weight(1f),
                    contentPadding = PaddingValues(horizontal = 4.dp, vertical = 0.dp)
                ) { Text("🎴 抓卡填充UID", fontSize = 12.sp, lineHeight = 14.sp) }

                OutlinedButton(
                    onClick = {
                        if (!nfcAvailable) return@OutlinedButton
                        readBusy = true
                        if (ble?.readNfcFile("nfc_map.txt") == true) {
                            lastStatus = "🔍 正在读取 nfc_map.txt ..."
                        } else {
                            lastStatus = "❌ 读取不可用 (固件缺 0x1201, 或文件名 >22B)"
                            readBusy = false
                        }
                    },
                    enabled = nfcAvailable && !readBusy,
                    modifier = Modifier
                        .height(48.dp)
                        .weight(1f),
                    contentPadding = PaddingValues(horizontal = 4.dp, vertical = 0.dp)
                ) { Text("📄 读取规则", fontSize = 12.sp, lineHeight = 14.sp) }

                Button(
                    onClick = {
                        if (!nfcAvailable) return@Button
                        // 写回前逐行校验, 挡住格式错误避免固件端整批规则失效
                        val errs = nfcMapText.lines().mapIndexedNotNull { i, l ->
                            validateNfcRuleLine(l)?.let { "第${i + 1}行 $it" }
                        }
                        if (errs.isNotEmpty()) {
                            lastStatus = "❌ 规则校验未通过:\n" + errs.take(3).joinToString("\n") +
                                    (if (errs.size > 3) "\n… 共 ${errs.size} 处" else "")
                            return@Button
                        }
                        writeBusy = true
                        val bytes = nfcMapText.toByteArray(Charsets.UTF_8)
                        if (ble?.writeNfcFile("nfc_map.txt", bytes) == true) {
                            lastStatus = "💾 正在写入 nfc_map.txt (${bytes.size} B) ..."
                        } else {
                            lastStatus = "❌ 写入不可用 (超过 64KB 或固件缺 0x1202)"
                            writeBusy = false
                        }
                    },
                    enabled = nfcAvailable && !writeBusy,
                    modifier = Modifier
                        .height(48.dp)
                        .weight(1f),
                    contentPadding = PaddingValues(horizontal = 4.dp, vertical = 0.dp)
                ) { Text("💾 写回固件", fontSize = 12.sp, lineHeight = 14.sp) }
            }

            Spacer(Modifier.height(8.dp))
            // 状态行
            Text(
                text = run {
                    if (captureBusy && capturedUid == null) return@run "🟡 等待刷到卡片（抓卡中，10 秒内未刷到请重试）"
                    if (readBusy) return@run "🟡 读取 nfc_map.txt 中 ..."
                    if (writeBusy) return@run "🟡 写入 nfc_map.txt 中 ..."
                    lastStatus
                },
                fontSize = 13.sp,
                color = when {
                    captureBusy || readBusy || writeBusy -> extendedColor.warning
                    lastStatus.startsWith("❌") -> MaterialTheme.colorScheme.error
                    lastStatus.startsWith("✅") || lastStatus.startsWith("📄") || lastStatus.startsWith("🎴") -> extendedColor.success
                    else -> MaterialTheme.colorScheme.onSurfaceVariant
                },
                modifier = Modifier.fillMaxWidth()
            )

            // 分片写入耗时会随映射文件增大而变长；提供主动取消入口，向固件补发 ABORT 释放会话
            if (writeBusy) {
                TextButton(
                    onClick = {
                        ble?.cancelNfcFileWrite()
                        writeBusy = false
                        lastStatus = "⏹ 已取消写入（固件会释放未完成的分片会话）"
                    },
                    modifier = Modifier.height(36.dp)
                ) { Text("取消写入", fontSize = 12.sp) }
            }

            // UID 显示（抓卡结果）
            val uidNow: String? = capturedUid  // 用 val 拷贝, 绕开 delegated property smart cast 限制
            if (!uidNow.isNullOrEmpty()) {
                Spacer(Modifier.height(8.dp))
                Surface(
                    modifier = Modifier.fillMaxWidth(),
                    shape = RoundedCornerShape(10.dp),
                    color = MaterialTheme.colorScheme.surfaceContainerLowest,
                    border = androidx.compose.foundation.BorderStroke(
                        1.dp, MaterialTheme.colorScheme.outlineVariant
                    )
                ) {
                    Column(Modifier.padding(10.dp)) {
                        Text("UID Hex",
                            fontSize = 11.sp,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                            fontWeight = FontWeight.W600)
                        Spacer(Modifier.height(2.dp))
                        SelectionContainer {
                            Text(uidNow,
                                fontFamily = androidx.compose.ui.text.font.FontFamily.Monospace,
                                fontSize = 13.sp,
                                color = MaterialTheme.colorScheme.onSurface)
                        }
                    }
                }
            }

            // ── 快速添加规则（表单式, 免记 CSV 字段顺序）──
            Spacer(Modifier.height(8.dp))
            TextButton(
                onClick = { formOpen = !formOpen },
                modifier = Modifier.fillMaxWidth().height(40.dp)
            ) {
                Text(
                    if (formOpen) "▾ 收起快速添加" else "▸ ➕ 快速添加规则（表单式）",
                    fontSize = 13.sp, fontWeight = FontWeight.W600
                )
            }
            if (formOpen) {
                Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    // 规则类型
                    Row(
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                        modifier = Modifier.fillMaxWidth()
                    ) {
                        listOf("普通切图", "计数触发", "图片轮播", "时段切换").forEachIndexed { i, label ->
                            FilterChip(
                                selected = fKind == i,
                                onClick = { fKind = i },
                                label = { Text(label, fontSize = 11.sp) },
                                modifier = Modifier.weight(1f)
                            )
                        }
                    }
                    // UID（抓卡已自动填充）
                    OutlinedTextField(
                        value = fUid,
                        onValueChange = { v -> fUid = v.filter { it in "0123456789ABCDEFabcdef" }.uppercase() },
                        label = { Text("卡片 UID (HEX, 抓卡可自动填充)", fontSize = 12.sp) },
                        singleLine = true,
                        trailingIcon = {
                            if (fUid.isNotEmpty()) {
                                IconButton(onClick = { fUid = "" }) {
                                    Icon(Icons.Outlined.Delete, contentDescription = "清空UID",
                                        tint = MaterialTheme.colorScheme.onSurfaceVariant,
                                        modifier = Modifier.size(18.dp))
                                }
                            }
                        },
                        shape = RoundedCornerShape(10.dp),
                        textStyle = androidx.compose.ui.text.TextStyle(
                            fontFamily = androidx.compose.ui.text.font.FontFamily.Monospace, fontSize = 12.sp
                        ),
                        modifier = Modifier.fillMaxWidth()
                    )
                    // 计数次数字段（仅计数类型）
                    if (fKind == 1) {
                        OutlinedTextField(
                            value = fCount,
                            onValueChange = { v -> fCount = v.filter { it.isDigit() }.take(3).ifEmpty { "1" } },
                            label = { Text("第几次刷卡触发 (≥1)", fontSize = 12.sp) },
                            singleLine = true,
                            shape = RoundedCornerShape(10.dp),
                            modifier = Modifier.fillMaxWidth()
                        )
                    }
                    // 时段窗口（仅时段类型）
                    if (fKind == 3) {
                        OutlinedTextField(
                            value = fWindow,
                            onValueChange = { v -> fWindow = v.filter { it.isDigit() || it == '-' }.take(5) },
                            label = { Text("时段 HH-HH (如 9-18 白天用白天图)", fontSize = 12.sp) },
                            singleLine = true,
                            shape = RoundedCornerShape(10.dp),
                            modifier = Modifier.fillMaxWidth()
                        )
                    }
                    // 图片文件名（label 随类型变化）
                    OutlinedTextField(
                        value = fImg,
                        onValueChange = { v -> fImg = v.filter { c -> c.isLetterOrDigit() || c in "._-" || (fKind == 2 && c == '|') } },
                        label = {
                            Text(
                                when (fKind) {
                                    2 -> "多张图片, 用 | 分隔 (轮播)"
                                    3 -> "白天图片文件名"
                                    else -> "图片文件名 (如 wallpaper1.jpg)"
                                }, fontSize = 12.sp
                            )
                        },
                        singleLine = true,
                        shape = RoundedCornerShape(10.dp),
                        textStyle = androidx.compose.ui.text.TextStyle(
                            fontFamily = androidx.compose.ui.text.font.FontFamily.Monospace, fontSize = 12.sp
                        ),
                        modifier = Modifier.fillMaxWidth()
                    )
                    // 夜间图（仅时段类型）
                    if (fKind == 3) {
                        OutlinedTextField(
                            value = fNightImg,
                            onValueChange = { v -> fNightImg = v.filter { c -> c.isLetterOrDigit() || c in "._-" } },
                            label = { Text("夜间图片文件名", fontSize = 12.sp) },
                            singleLine = true,
                            shape = RoundedCornerShape(10.dp),
                            modifier = Modifier.fillMaxWidth()
                        )
                    }
                    // 音频（可选）
                    OutlinedTextField(
                        value = fAudio,
                        onValueChange = { v -> fAudio = v.filter { c -> c.isLetterOrDigit() || c in "._-" } },
                        label = { Text("音频文件名 (可选, WAV)", fontSize = 12.sp) },
                        singleLine = true,
                        shape = RoundedCornerShape(10.dp),
                        textStyle = androidx.compose.ui.text.TextStyle(
                            fontFamily = androidx.compose.ui.text.font.FontFamily.Monospace, fontSize = 12.sp
                        ),
                        modifier = Modifier.fillMaxWidth()
                    )
                    // 跳转页面
                    Row(
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                        modifier = Modifier.fillMaxWidth()
                    ) {
                        listOf("不跳转" to 0, "跳首页" to 1, "跳相册" to 2).forEach { (label, v) ->
                            FilterChip(
                                selected = fScreen == v,
                                onClick = { fScreen = v },
                                label = { Text(label, fontSize = 11.sp) },
                                modifier = Modifier.weight(1f)
                            )
                        }
                    }
                    // 追加按钮
                    val fScreenStr = listOf("NONE", "HOME", "GALLERY")[fScreen]
                    val canAdd = when (fKind) {
                        2 -> fImg.split('|').all { BleProtocol.isFilenameSafe(it) } && fImg.isNotBlank() && fUid.length >= 4
                        3 -> BleProtocol.isFilenameSafe(fImg) && BleProtocol.isFilenameSafe(fNightImg) &&
                                Regex("\\d{1,2}-\\d{1,2}").matches(fWindow) && fUid.length >= 4
                        else -> BleProtocol.isFilenameSafe(fImg) && fUid.length >= 4
                    }
                    Button(
                        onClick = {
                            val line = when (fKind) {
                                1 -> "COUNT:$fUid:${fCount.toIntOrNull() ?: 1},$fImg,,$fScreenStr,0,0,$fAudio,,,"
                                2 -> "CAROUSEL:$fUid,$fImg,,$fScreenStr,0,0,$fAudio,,,"
                                3 -> "WHEN:$fUid,$fWindow,$fImg,$fNightImg,,$fScreenStr,0,0,$fAudio,,,";
                                else -> "$fUid,$fImg,,$fScreenStr,0,0,$fAudio,,,"
                            }
                            nfcMapText = if (nfcMapText.isBlank()) line
                            else nfcMapText.trimEnd('\r', '\n') + "\n" + line
                            lastStatus = "✅ 已添加「${listOf("普通", "计数", "轮播", "时段")[fKind]}」规则，点「写回固件」生效"
                        },
                        enabled = canAdd,
                        modifier = Modifier.fillMaxWidth().height(48.dp)
                    ) { Text("➕ 追加到规则列表", fontSize = 14.sp) }
                    if (!canAdd) {
                        Text("需先填 UID(≥4位) 与合法文件名" + if (fKind == 2) "，轮播多图用 | 分隔" else "",
                            fontSize = 11.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
                    }
                }
            }

            HorizontalDivider(Modifier.padding(vertical = 6.dp))

            // ── 规则列表（结构化预览 + 单条删除）──
            val allNfcLines = nfcMapText.lines()
            val ruleEntries = allNfcLines.withIndex().filter { it.value.isNotBlank() }
            Text(
                "当前规则 (${ruleEntries.size} 条)，点 🗑 删除单条",
                fontSize = 11.sp,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
                fontWeight = FontWeight.W600
            )
            Spacer(Modifier.height(4.dp))
            if (ruleEntries.isEmpty()) {
                Text(
                    "暂无规则：可点「📄 读取规则」拉取设备上的 nfc_map.txt，或用上方表单添加",
                    fontSize = 12.sp, lineHeight = 16.sp,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.fillMaxWidth().padding(vertical = 8.dp)
                )
            } else {
                Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
                    ruleEntries.forEach { (lineIdx, line) ->
                        val rule = classifyNfcRule(line)
                        val rowErr = remember(line) { validateNfcRuleLine(line) }
                        Surface(
                            modifier = Modifier.fillMaxWidth(),
                            shape = RoundedCornerShape(8.dp),
                            color = MaterialTheme.colorScheme.surfaceContainerLowest
                        ) {
                            Row(
                                verticalAlignment = Alignment.CenterVertically,
                                modifier = Modifier.padding(horizontal = 8.dp, vertical = 4.dp)
                            ) {
                                Surface(
                                    shape = RoundedCornerShape(6.dp),
                                    color = if (rowErr != null) MaterialTheme.colorScheme.errorContainer
                                    else MaterialTheme.colorScheme.secondaryContainer
                                ) {
                                    Text(
                                        if (rowErr != null) "错误" else rule.kind.label,
                                        fontSize = 10.sp,
                                        color = if (rowErr != null) MaterialTheme.colorScheme.onErrorContainer
                                        else MaterialTheme.colorScheme.onSecondaryContainer,
                                        modifier = Modifier.padding(horizontal = 6.dp, vertical = 2.dp)
                                    )
                                }
                                Spacer(Modifier.width(8.dp))
                                Column(Modifier.weight(1f)) {
                                    Text(
                                        if (rowErr != null) "第${lineIdx + 1}行 $rowErr" else rule.summary,
                                        fontSize = 11.sp, lineHeight = 14.sp, maxLines = 2,
                                        color = if (rowErr != null) MaterialTheme.colorScheme.error
                                        else MaterialTheme.colorScheme.onSurface
                                    )
                                    if (rowErr == null && rule.uid.isNotEmpty()) {
                                        Text(rule.uid,
                                            fontSize = 9.sp,
                                            fontFamily = androidx.compose.ui.text.font.FontFamily.Monospace,
                                            color = MaterialTheme.colorScheme.onSurfaceVariant)
                                    }
                                }
                                IconButton(
                                    onClick = {
                                        nfcMapText = allNfcLines.toMutableList()
                                            .also { it.removeAt(lineIdx) }.joinToString("\n")
                                    },
                                    modifier = Modifier.size(30.dp)
                                ) {
                                    Icon(Icons.Outlined.Delete, contentDescription = "删除该行",
                                        tint = MaterialTheme.colorScheme.onSurfaceVariant,
                                        modifier = Modifier.size(16.dp))
                                }
                            }
                        }
                    }
                }
            }

            HorizontalDivider(Modifier.padding(vertical = 6.dp))

            // ── 高级编辑（直接改 CSV；COMBO/RANDOM/CHAIN 语法请在此编辑）──
            TextButton(
                onClick = { advOpen = !advOpen },
                modifier = Modifier.fillMaxWidth().height(40.dp)
            ) {
                Text(
                    if (advOpen) "▾ 收高级编辑 (CSV)" else "▸ ⚙ 高级编辑 (COMBO/RANDOM/CHAIN 等语法)",
                    fontSize = 12.sp
                )
            }
            if (advOpen) {
                OutlinedTextField(
                    value = nfcMapText,
                    onValueChange = { nfcMapText = it },
                    modifier = Modifier
                        .fillMaxWidth()
                        .height(180.dp),
                    placeholder = {
                        Text(
                            text = "示例:\n0412ABCD567890,wallpaper1.jpg,1,HOME,0,,beep1.wav,80,1500,\nCOUNT:0412ABCD567890:3,promo3.jpg,1,HOME,0,,,\nCOMBO:04AA+04BB,combo.jpg,1,HOME,1,,\nRANDOM:04CC,r1.jpg|r2.jpg,0,NONE,0,,\nCHAIN:04DD,img=intro.jpg;delay=3000;video=demo.avi",
                            fontSize = 11.sp,
                            lineHeight = 14.sp
                        )
                    },
                    shape = RoundedCornerShape(10.dp),
                    textStyle = androidx.compose.ui.text.TextStyle(
                        fontFamily = androidx.compose.ui.text.font.FontFamily.Monospace,
                        fontSize = 12.sp,
                        lineHeight = 16.sp
                    )
                )
            } else if (nfcMapText.isNotBlank() && ruleEntries.isNotEmpty()) {
                Text("修改请展开高级编辑或用表单重新添加；点「写回固件」前会自动逐行校验",
                    fontSize = 10.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
            }
        }

        // A10 OTA 固件升级卡片已于 2026-11-04 整体下线（仅保留 USB 烧录），入口与进度/结果 UI 已删除。

        // ============= B. 权限与系统 =============
        SectionTitle("B. 权限与系统")
        PermissionCard(ctx, permissions, vm)

        CardItem(Icons.Outlined.Notifications, "通知同步 → 吧唧屏幕") {
            val enabled = remember(ble) {
                PermissionManager.hasNotificationListenerEnabled(ctx) &&
                        (ble != null)
            }
            Row(
                verticalAlignment = Alignment.CenterVertically,
                modifier = Modifier.fillMaxWidth()
            ) {
                Text(
                    if (enabled) "✓ 监听服务已启用，将把微信/QQ/短信/钉钉推送至吧唧"
                    else "未启用：前往系统通知使用权设置",
                    fontSize = 14.sp,
                    modifier = Modifier.weight(1f),
                    color = if (enabled) extended.success else extended.warning
                )
                Button(
                    onClick = { PermissionManager.openNotificationListenerSettings(ctx) },
                    modifier = Modifier.height(48.dp)
                ) {
                    Text("前往设置", fontSize = 14.sp)
                }
            }
        }

        // ============= C. 云端 AI =============
        SectionTitle("C. 通义 DashScope 云端 AI（可选）")

        CardItem(Icons.Outlined.Cloud, "启用云端 AI") {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                modifier = Modifier.fillMaxWidth()
            ) {
                Text(
                    "是否启用云端处理（关闭则 PTT 直通吧唧扬声器）",
                    fontSize = 14.sp,
                    modifier = Modifier.weight(1f)
                )
                Switch(
                    checked = enableCloud,
                    onCheckedChange = { vm.saveEnableCloud(ctx, it) }
                )
            }
        }

        CardItem(
            Icons.Outlined.Cloud,
            "DashScope API Key",
            desc = "免费申请：https://dashscope.console.aliyun.com/"
        ) {
            var edit by remember { mutableStateOf(false) }
            var showPlain by remember { mutableStateOf(false) }
            var cur by remember { mutableStateOf("") }
            val clipboard = LocalClipboardManager.current
            // 进入编辑态时载入当前值; 退出时重置显隐
            LaunchedEffect(edit) { if (edit) { cur = apiKey; showPlain = false } }

            if (edit) {
                // 编辑态: 密码框 + 显隐切换 + sk- 前缀即时校验 (修复旧版掩码可编辑导致真实 Key 被污染的 bug)
                OutlinedTextField(
                    value = cur,
                    onValueChange = { cur = it },
                    label = { Text("sk-… 开头的 API Key", fontSize = 13.sp) },
                    singleLine = true,
                    visualTransformation = if (showPlain) VisualTransformation.None
                    else PasswordVisualTransformation(),
                    keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Password),
                    trailingIcon = {
                        TextButton(
                            onClick = { showPlain = !showPlain },
                            enabled = cur.isNotEmpty()
                        ) { Text(if (showPlain) "隐藏" else "显示", fontSize = 12.sp) }
                    },
                    supportingText = {
                        val v = cur.trim()
                        when {
                            v.isEmpty() -> Text("留空保存 = 清除已保存的 Key",
                                fontSize = 11.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
                            !v.startsWith("sk-") -> Text("⚠️ DashScope Key 通常以 sk- 开头，请核对是否粘贴完整",
                                fontSize = 11.sp, color = MaterialTheme.colorScheme.error)
                            else -> Text("长度 ${v.length} 字符",
                                fontSize = 11.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
                        }
                    },
                    modifier = Modifier.fillMaxWidth()
                )
                Spacer(Modifier.height(10.dp))
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(10.dp)
                ) {
                    OutlinedButton(
                        onClick = {
                            val t = clipboard.getText()?.toString()?.trim()
                            if (t.isNullOrEmpty()) vm.toast("剪贴板为空") else cur = t
                        },
                        modifier = Modifier.weight(1f).height(48.dp)
                    ) { Text("📋 粘贴", fontSize = 14.sp) }
                    OutlinedButton(
                        onClick = { edit = false },
                        modifier = Modifier.weight(1f).height(48.dp)
                    ) { Text("取消", fontSize = 14.sp) }
                    Button(
                        onClick = {
                            vm.saveApiKey(ctx, cur.trim())
                            vm.toast("已保存 API Key")
                            edit = false
                        },
                        modifier = Modifier.weight(1f).height(48.dp)
                    ) { Text("保存", fontSize = 14.sp) }
                }
            } else {
                // 展示态: 只读掩码 + 配置状态 (不可编辑, 杜绝误触污染)
                val configured = apiKey.isNotBlank()
                Surface(
                    modifier = Modifier.fillMaxWidth(),
                    shape = RoundedCornerShape(10.dp),
                    color = MaterialTheme.colorScheme.surfaceContainerLowest,
                    border = androidx.compose.foundation.BorderStroke(
                        1.dp,
                        if (configured) MaterialTheme.colorScheme.outlineVariant
                        else MaterialTheme.colorScheme.error
                    )
                ) {
                    Column(Modifier.padding(10.dp)) {
                        Text(
                            if (configured) "已配置" else "未配置",
                            fontSize = 11.sp, fontWeight = FontWeight.W600,
                            color = if (configured) MaterialTheme.colorScheme.onSurfaceVariant
                            else MaterialTheme.colorScheme.error
                        )
                        Spacer(Modifier.height(2.dp))
                        Text(
                            if (configured) maskKey(apiKey) else "尚未填写，云端 AI 功能将不可用",
                            fontSize = 13.sp,
                            fontFamily = androidx.compose.ui.text.font.FontFamily.Monospace,
                            color = MaterialTheme.colorScheme.onSurface
                        )
                    }
                }
                Spacer(Modifier.height(10.dp))
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(10.dp)
                ) {
                    Button(
                        onClick = { edit = true },
                        modifier = Modifier.weight(1f).height(48.dp)
                    ) { Text(if (configured) "✏️ 修改" else "填写 Key", fontSize = 14.sp) }
                    OutlinedButton(
                        onClick = {
                            val t = clipboard.getText()?.toString()?.trim()
                            if (t.isNullOrEmpty()) {
                                vm.toast("剪贴板为空")
                            } else {
                                vm.saveApiKey(ctx, t)
                                vm.toast(if (t.startsWith("sk-")) "已从剪贴板保存" else "已保存（⚠️ Key 通常以 sk- 开头）")
                            }
                        },
                        modifier = Modifier.weight(1f).height(48.dp)
                    ) { Text("📋 粘贴保存", fontSize = 14.sp) }
                }
            }
        }

        CardItem(Icons.Outlined.SmartButton, "模型人设提示词 System Prompt") {
            var cur by remember { mutableStateOf(systemPrompt) }
            LaunchedEffect(systemPrompt) { cur = systemPrompt }
            OutlinedTextField(
                value = cur,
                onValueChange = { cur = it.take(1000) },
                label = { Text("System Prompt（AI人设，≤1000字）", fontSize = 13.sp) },
                modifier = Modifier.fillMaxWidth().height(120.dp)
            )
            Spacer(Modifier.height(10.dp))
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(10.dp)
            ) {
                OutlinedButton(
                    onClick = { cur = CloudDefaults.SYSTEM_PROMPT },
                    modifier = Modifier.weight(1f).height(48.dp)
                ) { Text("恢复默认", fontSize = 14.sp) }
                Button(
                    onClick = { vm.saveSystemPrompt(ctx, cur); vm.toast("已保存人设") },
                    modifier = Modifier.weight(1f).height(48.dp)
                ) { Text("保存", fontSize = 14.sp) }
            }
        }

        CardItem(Icons.Outlined.SpeakerPhone, "TTS 音色 CosyVoice Voice") {
            val voices = remember { listOf(
                "longxiaochun" to "龙小纯（温柔女声，推荐）",
                "longxiaofan" to "龙小凡（清亮女声）",
                "longxiaobei" to "龙小北（正太少年）",
                "zijie" to "子杰（男声）",
                "minmei" to "敏梅（磁性女声）"
            ) }
            Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                voices.forEach { (code, label) ->
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        modifier = Modifier
                            .fillMaxWidth()
                            .clickable { vm.saveTtsVoice(ctx, code) }
                            .padding(vertical = 4.dp)
                    ) {
                        androidx.compose.material3.RadioButton(
                            selected = (code == ttsVoice),
                            onClick = { vm.saveTtsVoice(ctx, code) }
                        )
                        Spacer(Modifier.width(8.dp))
                        Text(label, fontSize = 14.sp)
                    }
                }
            }
        }
        Spacer(Modifier.height(40.dp))
    }

    // 关机确认对话框
    if (showPowerOffDialog) {
        AlertDialog(
            onDismissRequest = { showPowerOffDialog = false },
            title = { Text("关机确认", fontSize = 17.sp) },
            text = { Text("确定要关闭吧唧设备吗？", fontSize = 14.sp) },
            confirmButton = {
                TextButton(onClick = {
                    ble?.powerOff()
                    vm.toast("设备已关机")
                    showPowerOffDialog = false
                }) { Text("关机", fontSize = 14.sp) }
            },
            dismissButton = {
                TextButton(onClick = { showPowerOffDialog = false }) {
                    Text("取消", fontSize = 14.sp)
                }
            }
        )
    }
}

@Composable
private fun PermissionCard(
    ctx: Context,
    permissions: PermissionManager,
    vm: BadgeViewModel
) {
    val extended = extendedColors()
    Surface(
        shape = RoundedCornerShape(16.dp),
        tonalElevation = 2.dp,
        shadowElevation = 1.dp
    ) {
        Column(
            Modifier.fillMaxWidth().padding(16.dp),
            verticalArrangement = Arrangement.spacedBy(10.dp)
        ) {
            Row(verticalAlignment = Alignment.CenterVertically) {
                Icon(
                    Icons.Outlined.Bluetooth, null,
                    tint = MaterialTheme.colorScheme.primary, modifier = Modifier.size(22.dp)
                )
                Spacer(Modifier.width(10.dp))
                Text(
                    "运行时权限",
                    fontWeight = FontWeight.W600,
                    fontSize = 15.sp,
                    modifier = Modifier.weight(1f)
                )
                OutlinedButton(
                    onClick = {
                        permissions.requestAll(
                            onAllGranted = { vm.toast("✓ 权限全部授予") },
                            onDenied = { denied ->
                                val msg = "未授予：${denied.joinToString { it.substringAfterLast('.') }}"
                                vm.toast(msg)
                            }
                        )
                    },
                    modifier = Modifier.height(48.dp)
                ) { Text("一键申请", fontSize = 14.sp) }
            }
            val rows = listOf(
                Triple(Icons.Outlined.Bluetooth, "蓝牙 (BLE 扫描/连接)",
                    PermissionManager.hasBlePermissions(ctx)),
                Triple(Icons.Outlined.Wifi, "存储/相册 (读取图片)",
                    PermissionManager.hasStoragePermission(ctx)),
                Triple(Icons.Outlined.SpeakerPhone, "麦克风 (PTT 录音)",
                    PermissionManager.hasMicPermission(ctx)),
            )
            rows.forEach { (ic, label, ok) ->
                Row(verticalAlignment = Alignment.CenterVertically) {
                    Icon(
                        ic, null, Modifier.size(20.dp),
                        tint = if (ok) extended.success else MaterialTheme.colorScheme.error
                    )
                    Spacer(Modifier.width(10.dp))
                    Text(label, fontSize = 14.sp, modifier = Modifier.weight(1f))
                    Text(
                        if (ok) "✓ 已授权" else "✗ 未授权",
                        color = if (ok) extended.success else MaterialTheme.colorScheme.error,
                        fontWeight = FontWeight.W500,
                        fontSize = 14.sp
                    )
                }
            }
            HorizontalDivider(Modifier.padding(vertical = 6.dp))
            Text(
                "Android 版本：${Build.VERSION.RELEASE} (API ${Build.VERSION.SDK_INT})\n" +
                "设备：${Build.BRAND} ${Build.MODEL}",
                fontSize = 12.sp, color = MaterialTheme.colorScheme.onSurfaceVariant
            )
        }
    }
}

private fun maskKey(k: String): String = when {
    k.length <= 10 -> "••••••••"
    else -> "${k.take(4)}…${k.takeLast(4)}"
}

// ==================== NFC 映射规则编辑器辅助 ====================

/** 规则类型（用于列表徽章显示） */
private enum class NfcRuleKind(val label: String) {
    PLAIN("普通"), COUNT("计数"), CAROUSEL("轮播"), WHEN("时段"), OTHER("高级")
}

/** 单条规则的 UI 展示信息（不参与协议） */
private data class NfcRuleUi(val kind: NfcRuleKind, val uid: String, val summary: String)

/** 解析单行规则用于列表概览展示 */
private fun classifyNfcRule(line: String): NfcRuleUi {
    val t = line.trim()
    val fields = t.split(',')
    return when {
        t.startsWith("COUNT:") -> {
            val head = fields.firstOrNull() ?: t
            val uid = head.removePrefix("COUNT:").substringBeforeLast(':')
            val n = head.substringAfterLast(':')
            NfcRuleUi(NfcRuleKind.COUNT, uid, "第 $n 次 → ${fields.getOrNull(1) ?: "?"}")
        }
        t.startsWith("CAROUSEL:") -> {
            val uid = (fields.firstOrNull() ?: t).removePrefix("CAROUSEL:")
            val imgs = fields.getOrNull(1) ?: ""
            NfcRuleUi(NfcRuleKind.CAROUSEL, uid, "轮播 ${imgs.split('|').size} 图 → $imgs")
        }
        t.startsWith("WHEN:") -> {
            val uid = (fields.firstOrNull() ?: t).removePrefix("WHEN:")
            NfcRuleUi(NfcRuleKind.WHEN, uid,
                "${fields.getOrNull(1) ?: "?"} 白天 ${fields.getOrNull(2) ?: "?"} / 夜间 ${fields.getOrNull(3) ?: "?"}")
        }
        t.startsWith("COMBO:") || t.startsWith("RANDOM:") || t.startsWith("CHAIN:") ->
            NfcRuleUi(NfcRuleKind.OTHER, t.substringBefore(',').substringAfter(':'),
                t.take(42) + if (t.length > 42) "…" else "")
        else -> NfcRuleUi(NfcRuleKind.PLAIN, fields.firstOrNull() ?: "",
            "→ ${fields.getOrNull(1)?.takeIf { it.isNotBlank() } ?: "?"}")
    }
}

/** UID 段的统一 HEX 正则（预编译，避免逐行校验时反复构造） */
private val NFC_UID_HEX_RE = Regex("[0-9A-Fa-f]+")

/**
 * CHAIN 动作串校验。格式与固件 `nfc_action.c` 的 chain 解析对齐：
 * `;` 分隔步骤，步骤为 `op=arg` 或无参 `op`，串内禁止逗号。
 * 只校验"参数是文件名"的 op（img/gif/video），其余数值/文本类参数交给固件按宽松规则解析，
 * 避免把固件本就接受的写法（如 beep=440、bright=）误判为非法。
 * 未知 op 不报错：固件对其静默忽略，新增 op 时不需要同步改 APP。
 */
private fun validateChainSteps(seq: String): String? {
    val steps = seq.split(';').map { it.trim() }.filter { it.isNotEmpty() }
    if (steps.isEmpty()) return "CHAIN 至少需要一个动作 (如 img=a.jpg;delay=3000)"
    for (step in steps) {
        val eq = step.indexOf('=')
        if (eq < 0) continue  // gifstop / cancel / stop 等无参动作
        val op = step.substring(0, eq).trim()
        val arg = step.substring(eq + 1).trim()
        val isFileOp = op.equals("img", true) || op.equals("gif", true) || op.equals("video", true)
        if (isFileOp && arg.isNotEmpty() && !BleProtocol.isFilenameSafe(arg)) {
            return "CHAIN $op 文件名非法: $arg"
        }
    }
    return null
}

/** 单行规则校验，返回 null 表示通过；写回前逐行调用，挡住格式错误避免固件端整批规则失效 */
internal fun validateNfcRuleLine(line: String): String? {
    val t = line.trim()
    if (t.isEmpty()) return null
    // 与固件 parse 保持一致：'#' 开头为注释行，整行忽略。
    // 设备自带 nfc_map.txt 模板前 20 余行均为注释，若不跳过，读取后原样写回会在第一行被拦截。
    if (t.startsWith("#")) return null
    val f = t.split(',')
    if (f.size < 2) return "至少需要 UID 与 IMG 两个逗号分隔字段"
    val head = f[0]
    val prefixes = listOf("COUNT:", "COMBO:", "CAROUSEL:", "WHEN:", "RANDOM:", "CHAIN:")
    // 提取真实 UID 段并校验 HEX。COMBO 为 "UID1+UID2" 组合地址，必须按 '+' 拆成两段分别校验，
    // 否则 "04AA+04BB" 会被整串判为非 HEX —— 这是合法 COMBO 规则永远无法写回的直接原因（P1-01）。
    val rawUid = when {
        head.startsWith("COUNT:") -> head.removePrefix("COUNT:").substringBeforeLast(':')
        head.startsWith("WHEN:") -> head.removePrefix("WHEN:")
        prefixes.any { head.startsWith(it) } -> head.substringAfter(':')
        else -> head
    }
    if (head.startsWith("COMBO:")) {
        val uids = rawUid.split('+')
        // 固件只支持两张卡的组合（首个 '+' 前为 UID1，其余整体为 UID2），故必须恰好两段且均为 HEX
        if (uids.size != 2 || uids.any { !NFC_UID_HEX_RE.matches(it) }) {
            return "COMBO UID 应为两个 HEX，用 + 连接 (如 04AA+04BB)"
        }
    } else if (rawUid.isNotEmpty() && !NFC_UID_HEX_RE.matches(rawUid)) {
        return "UID 应为 HEX 字符 (如 04A1B2C3)"
    }
    // COUNT 计数应为正整数
    if (head.startsWith("COUNT:")) {
        val n = head.removePrefix("COUNT:").substringAfterLast(':')
        if (n.toIntOrNull() == null || n.toInt() < 1) return "COUNT 计数应为正整数 (COUNT:UID:N)"
    }
    // WHEN 时段窗口格式
    if (head.startsWith("WHEN:")) {
        val w = f.getOrNull(1) ?: return "缺少时段字段 HH-HH"
        val m = Regex("(\\d{1,2})-(\\d{1,2})").matchEntire(w) ?: return "时段格式应为 HH-HH (如 9-18)"
        val (a, b) = m.destructured
        if (a.toInt() !in 0..23 || b.toInt() !in 0..23) return "时段小时应在 0-23"
    }
    // CHAIN 第二字段是 "k=v;k=v" 动作串（固件要求串内不含逗号），不能套用通用的
    // "文件名 / SCREEN" 列位校验，否则整串会被当作文件名而误杀（P1-01）。
    if (head.startsWith("CHAIN:")) {
        if (f.size != 2) return "CHAIN 动作串不能含逗号，步骤请用分号分隔"
        return validateChainSteps(f[1])
    }
    // 文件名字段合法性（轮播 IMG 含 | 分隔需拆开逐个校验）
    val nameFields: List<String?> = if (head.startsWith("WHEN:")) {
        listOf(f.getOrNull(2), f.getOrNull(3), f.getOrNull(8))
    } else {
        listOf(f.getOrNull(1), f.getOrNull(2), f.getOrNull(6), f.getOrNull(9))
    }
    for (n in nameFields) {
        if (n.isNullOrEmpty()) continue
        if (n.split('|').any { it.isNotEmpty() && !BleProtocol.isFilenameSafe(it) }) return "文件名非法: $n"
    }
    // SCREEN 字段取值
    val screen = f.getOrNull(if (head.startsWith("WHEN:")) 5 else 3) ?: ""
    if (screen.isNotEmpty() && screen !in listOf("HOME", "GALLERY", "NONE")) {
        return "SCREEN 仅支持 HOME/GALLERY/NONE"
    }
    return null
}

private fun parseDeviceInfo(json: String): List<Pair<String, String>> {
    val out = mutableListOf<Pair<String, String>>()
    runCatching {
        val o = JSONObject(json.trim().trim('"'))
        for (k in o.keys()) {
            val v = o.opt(k)?.toString() ?: continue
            out += when (k) {
                "fw" -> "固件版本" to v
                "chip" -> "芯片型号" to v
                "scr" -> "屏幕分辨率" to v
                "sd" -> "SD卡容量" to v
                "wifi_ip" -> "WiFi IP" to v
                "nfc_chip" -> "NFC芯片" to v
                else -> k to v
            }
        }
    }
    return out
}
