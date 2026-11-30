package com.btdetails.badge.settings

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.ArrowBack
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.semantics.heading
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.unit.dp
import com.btdetails.badge.BadgeViewModel
import com.btdetails.badge.BleService
import com.btdetails.badge.BleState
import com.btdetails.badge.permissions.PermissionManager
import com.btdetails.badge.ui.theme.BadgeSizes
import com.btdetails.badge.ui.theme.BadgeSpacing
import com.btdetails.badge.ui.theme.pageContentPadding

/**
 * 设置二级子页：一个分类只承载 2~4 张同类设置卡。
 *
 * 所有设置卡片（BrightnessCard / VolumeCard / BacklightCard … 共 22 张）都原样复用，
 * 这里只负责「按分类把卡片摆进来」，卡片内部的读写状态与 BLE 调用一律未改。
 */
@Composable
internal fun SettingsDetailScreen(
    section: SettingsSection,
    onBack: () -> Unit,
    vm: BadgeViewModel,
    permissions: PermissionManager,
    ble: BleService?,
    bleState: BleState,
    devInfo: String?,
    connected: Boolean,
    unsupported: (Int) -> Boolean,
    phoneNfc: PhoneNfcState,
    modifier: Modifier = Modifier,
) {
    val ctx = LocalContext.current
    val themeMode by vm.themeMode.collectAsState()

    Column(
        modifier
            .fillMaxSize()
            .testTag("settings_detail_${section.name}")
    ) {
        DetailTopBar(title = section.title, onBack = onBack)

        Column(
            modifier = Modifier
                .weight(1f)
                .verticalScroll(rememberScrollState())
                .padding(pageContentPadding()),
            verticalArrangement = Arrangement.spacedBy(BadgeSizes.cardGap),
        ) {
            when (section) {
                SettingsSection.Screen -> {
                    BrightnessCard(vm, ble)
                    VolumeCard(vm, ble)
                    BacklightCard(vm, ble)
                    RotationCard()
                }

                SettingsSection.Theme -> {
                    AppThemeCard(vm, ctx, themeMode)
                    ThemeColorCard(vm, ble)
                }

                SettingsSection.TimeSleep -> {
                    TimeFormatCard(vm, ble)
                    SleepCard(vm, ble)
                }

                SettingsSection.QuickMedia -> {
                    QuickActionsCard(ble, vm)
                    MediaControlCard(ble, vm)
                }

                SettingsSection.Network -> {
                    WifiConfigCard(ble, vm)
                    TimeSyncCard(ble, vm)
                }

                SettingsSection.Nfc -> {
                    // 手机读卡开关与 reader mode 已提升到 App 级（首页入口，切页面不中断）；
                    // 这里只复用同一个状态做「写入这张卡」，不再重复注册 reader mode。
                    Text(
                        "手机读卡开关已移到首页「手机读卡（本地执行）」卡片，开启后切到本页仍会继续读卡。",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    NfcEditorCard(
                        ble = ble,
                        connected = connected,
                        unsupported = { unsupported(it) },
                        phoneNfc = phoneNfc,
                    )
                }

                SettingsSection.Permission -> {
                    PermissionCard(ctx, permissions, vm)
                    NotificationSyncCard(ctx, ble)
                    NotifySyncLevelCard(ctx, vm)
                }

                SettingsSection.CloudAi -> {
                    val enableCloud by vm.enableCloud.collectAsState()
                    val apiKey by vm.apiKey.collectAsState()
                    val systemPrompt by vm.systemPrompt.collectAsState()
                    val ttsVoice by vm.ttsVoice.collectAsState()
                    EnableCloudCard(ctx, vm, enableCloud)
                    ApiKeyCard(ctx, vm, apiKey)
                    SystemPromptCard(ctx, vm, systemPrompt)
                    TtsVoiceCard(ctx, vm, ttsVoice)
                }

                SettingsSection.Device -> {
                    DeviceConnectionCard(ble, bleState)
                    DeviceInfoCard(devInfo)
                    // 危险操作固定排在设备分类末尾，仍保留 error 描边与二次确认
                    DangerZoneCard(ble, vm)
                }
            }

            Spacer(Modifier.height(BadgeSpacing.xxxl))
        }
    }
}

/** 二级页顶栏：返回 + 分类标题，替代实验性 TopAppBar。 */
@Composable
private fun DetailTopBar(title: String, onBack: () -> Unit) {
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .heightIn(min = 52.dp)
            .padding(horizontal = BadgeSpacing.xs),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        IconButton(onClick = onBack, modifier = Modifier.size(44.dp)) {
            Icon(
                imageVector = Icons.AutoMirrored.Filled.ArrowBack,
                contentDescription = "返回设置",
                tint = MaterialTheme.colorScheme.onBackground,
                modifier = Modifier.size(22.dp),
            )
        }
        Text(
            text = title,
            style = MaterialTheme.typography.titleLarge,
            color = MaterialTheme.colorScheme.onBackground,
            modifier = Modifier
                .weight(1f)
                .semantics { heading() },
        )
        Spacer(Modifier.size(12.dp))
    }
}
