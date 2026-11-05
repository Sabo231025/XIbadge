package com.btdetails.badge.settings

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
import com.btdetails.badge.BadgeViewModel
import com.btdetails.badge.BleProtocol
import com.btdetails.badge.BleService
import com.btdetails.badge.BleState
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


    Column(
        modifier
            .verticalScroll(rememberScrollState())
            .padding(horizontal = 16.dp, vertical = 12.dp),
        verticalArrangement = Arrangement.spacedBy(14.dp)
    ) {

        SectionTitle("A. 吧唧设备配置")

        // A0 设备连接状态
        DeviceConnectionCard(ble, bleState)

        // A1 亮度
        BrightnessCard(vm, ble)

        // A1.5 提示音音量(设备输出满幅硬顶 80%, 喇叭供电上限)
        VolumeCard(vm, ble)

        // A1.6 背光自动调光/熄灭
        BacklightCard(vm, ble)

        // A2 旋转(圆屏 LCD 无此需求, 诚实标注不支持)
        RotationCard()

        // A3 主题色
        ThemeColorCard(vm, ble)

        // A3.5 APP 主题模式(浅色 / 深色 / 跟随系统)
        AppThemeCard(vm, ctx, themeMode)

        // A4 时间制式(12/24h, 设备端立即刷新并持久化)
        TimeFormatCard(vm, ble)

        // A4.5 闲置自动深睡超时
        SleepCard(vm, ble)

        // A5 快捷操作
        QuickActionsCard(ble, vm)

        // A6 媒体控制
        MediaControlCard(ble, vm)

        // A7 WiFi + 时间
        WifiConfigCard(ble, vm)

        TimeSyncCard(ble, vm)

        // A8 设备信息
        DeviceInfoCard(devInfo)

        // A9 NFC 映射编辑器 (最小闭环 Phase 2: 抓卡→UID 回显 / 读 nfc_map.txt 预览 / 写回后校验)
        NfcEditorCard(ble = ble, connected = connected, unsupported = { unsupported(it) })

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
