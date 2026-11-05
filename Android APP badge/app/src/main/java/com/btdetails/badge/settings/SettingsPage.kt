package com.btdetails.badge.settings

import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.expandVertically
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.shrinkVertically
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ColumnScope
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.ExpandLess
import androidx.compose.material.icons.outlined.ExpandMore
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.unit.dp
import com.btdetails.badge.BadgeViewModel
import com.btdetails.badge.BleState
import com.btdetails.badge.permissions.PermissionManager
import com.btdetails.badge.ui.components.SectionTitle
import com.btdetails.badge.ui.theme.BadgeSizes
import com.btdetails.badge.ui.theme.BadgeSpacing
import com.btdetails.badge.ui.theme.pageContentPadding
import kotlinx.coroutines.flow.MutableStateFlow

/**
 * 设置页 Tab
 *
 * 布局：常用项置顶常驻 → 可折叠分组（设备显示 / 快捷与设备信息 / 权限与系统 / 云端 AI）
 * → 危险操作单独分级放置，避免误触。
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

    Column(
        modifier
            .verticalScroll(rememberScrollState())
            .padding(pageContentPadding()),
        verticalArrangement = Arrangement.spacedBy(BadgeSizes.cardGap)
    ) {
        SectionTitle("常用")

        // 常用置顶：连接状态 / 亮度 / APP 主题
        DeviceConnectionCard(ble, bleState)
        BrightnessCard(vm, ble)
        AppThemeCard(vm, ctx, themeMode)

        SettingsGroup(
            title = "设备显示与交互",
            summary = "音量、背光、旋转、主题色、时间制式、自动深睡",
        ) {
            VolumeCard(vm, ble)
            BacklightCard(vm, ble)
            RotationCard()
            ThemeColorCard(vm, ble)
            TimeFormatCard(vm, ble)
            SleepCard(vm, ble)
        }

        SettingsGroup(
            title = "快捷与设备信息",
            summary = "快捷操作、媒体控制、WiFi、对时、设备信息、NFC 映射",
        ) {
            QuickActionsCard(ble, vm)
            MediaControlCard(ble, vm)
            WifiConfigCard(ble, vm)
            TimeSyncCard(ble, vm)
            DeviceInfoCard(devInfo)
            // NFC 映射编辑器：抓卡→UID 回显 / 读 nfc_map.txt 预览 / 写回后校验
            NfcEditorCard(ble = ble, connected = connected, unsupported = { unsupported(it) })
        }

        SettingsGroup(
            title = "权限与系统",
            summary = "权限状态、通知同步",
            initiallyExpanded = false,
        ) {
            PermissionCard(ctx, permissions, vm)
            NotificationSyncCard(ctx, ble)
            NotifySyncLevelCard(ctx, vm)
        }

        SettingsGroup(
            title = "通义 DashScope 云端 AI（可选）",
            summary = "API Key、系统提示词、音色",
            initiallyExpanded = false,
        ) {
            EnableCloudCard(ctx, vm, enableCloud)
            ApiKeyCard(ctx, vm, apiKey)
            SystemPromptCard(ctx, vm, systemPrompt)
            TtsVoiceCard(ctx, vm, ttsVoice)
        }

        // 危险操作与参数设置分级：重启/关机放到页面末尾单独卡片
        SectionTitle("危险操作")
        DangerZoneCard(ble, vm)

        Spacer(Modifier.height(BadgeSpacing.xxxl))
    }
}

/**
 * 可折叠设置分组：标题行整行可点（≥48dp），展开后按卡片间距排布原有设置卡片。
 * 低频分组默认收起，减少设置页首屏长度。
 */
@Composable
private fun SettingsGroup(
    title: String,
    summary: String,
    initiallyExpanded: Boolean = true,
    content: @Composable ColumnScope.() -> Unit,
) {
    var expanded by remember { mutableStateOf(initiallyExpanded) }
    Column(verticalArrangement = Arrangement.spacedBy(BadgeSpacing.sm)) {
        Row(
            Modifier
                .fillMaxWidth()
                .clip(RoundedCornerShape(BadgeSizes.cardGap))
                .clickable { expanded = !expanded }
                .heightIn(min = BadgeSizes.touchMin)
                .padding(horizontal = BadgeSpacing.sm, vertical = BadgeSpacing.xs),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(BadgeSpacing.sm),
        ) {
            Column(Modifier.weight(1f)) {
                Text(title, style = MaterialTheme.typography.titleMedium)
                Text(
                    summary,
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
            Icon(
                imageVector = if (expanded) Icons.Outlined.ExpandLess else Icons.Outlined.ExpandMore,
                contentDescription = if (expanded) "收起$title" else "展开$title",
                tint = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
        AnimatedVisibility(
            visible = expanded,
            enter = expandVertically() + fadeIn(),
            exit = shrinkVertically() + fadeOut(),
        ) {
            Column(verticalArrangement = Arrangement.spacedBy(BadgeSizes.cardGap)) { content() }
        }
    }
}
