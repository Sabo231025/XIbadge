package com.btdetails.badge.settings

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.unit.dp
import com.btdetails.badge.BadgeViewModel
import com.btdetails.badge.BleState
import com.btdetails.badge.permissions.PermissionManager
import com.btdetails.badge.ui.components.SectionTitle
import com.btdetails.badge.ui.theme.BadgeSizes
import com.btdetails.badge.ui.theme.pageContentPadding
import kotlinx.coroutines.flow.MutableStateFlow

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
            .padding(pageContentPadding()),
        verticalArrangement = Arrangement.spacedBy(BadgeSizes.cardGap)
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

        NotificationSyncCard(ctx, ble)
        NotifySyncLevelCard(ctx, vm)

        // ============= C. 云端 AI =============
        SectionTitle("C. 通义 DashScope 云端 AI（可选）")

        EnableCloudCard(ctx, vm, enableCloud)

        ApiKeyCard(ctx, vm, apiKey)

        SystemPromptCard(ctx, vm, systemPrompt)

        TtsVoiceCard(ctx, vm, ttsVoice)
        Spacer(Modifier.height(40.dp))
    }
}
