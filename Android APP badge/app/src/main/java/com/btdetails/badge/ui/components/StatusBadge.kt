package com.btdetails.badge.ui.components

import androidx.compose.animation.animateColorAsState
import androidx.compose.animation.core.tween
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.navigationBarsPadding
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.statusBarsPadding
import androidx.compose.foundation.layout.width
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.outlined.Chat
import androidx.compose.material.icons.filled.SignalCellular4Bar
import androidx.compose.material.icons.filled.SignalCellularAlt
import androidx.compose.material.icons.filled.SignalCellularConnectedNoInternet0Bar
import androidx.compose.material.icons.filled.SignalCellularNodata
import androidx.compose.material.icons.outlined.Bluetooth
import androidx.compose.material.icons.outlined.BluetoothDisabled
import androidx.compose.material.icons.outlined.CheckCircle
import androidx.compose.material.icons.outlined.ErrorOutline
import androidx.compose.material.icons.outlined.AutoAwesome
import androidx.compose.material.icons.outlined.Image
import androidx.compose.material.icons.outlined.Settings
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.NavigationBar
import androidx.compose.material3.NavigationBarItem
import androidx.compose.material3.NavigationBarItemDefaults
import androidx.compose.material3.NavigationRail
import androidx.compose.material3.NavigationRailItem
import androidx.compose.material3.NavigationRailItemDefaults
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.btdetails.badge.BadgeViewModel
import com.btdetails.badge.BleState
import com.btdetails.badge.RssiLevel
import com.btdetails.badge.TransferState
import com.btdetails.badge.ui.theme.BadgeRadius
import com.btdetails.badge.ui.theme.BadgeSizes
import com.btdetails.badge.ui.theme.BadgeSpacing
import com.btdetails.badge.ui.theme.extendedColors
import java.util.Locale

/**
 * BLE 状态色（只用于 8dp 状态点，不再整条换底色）。
 * Connected 用语义绿而不是 tertiary（旧版橙色会让人误以为告警）。
 */
@Composable
private fun statusDotColor(state: BleState): Color {
    val ext = extendedColors()
    return when (state) {
        is BleState.Connected -> ext.success
        is BleState.Connecting, is BleState.Scanning -> MaterialTheme.colorScheme.primary
        is BleState.Disconnected ->
            if (state.autoReconnecting) ext.warning else MaterialTheme.colorScheme.error
        BleState.Idle -> MaterialTheme.colorScheme.onSurfaceVariant
    }
}

/** 状态栏主文案（16sp，一行，超出省略） */
private fun primaryStatusText(state: BleState): String = when (state) {
    is BleState.Connected -> state.deviceName
    is BleState.Connecting -> "连接中…"
    is BleState.Scanning -> "正在扫描 XI-BADGE…"
    is BleState.Disconnected ->
        if (state.autoReconnecting) "自动重连中…" else "未连接"
    BleState.Idle -> "未连接"
}

/** 状态栏副文案（13sp，一行，超出省略） */
private fun secondaryStatusText(state: BleState): String = when (state) {
    is BleState.Connected -> {
        val rssi = if (state.rssi < 0) "RSSI ${state.rssi} dBm · ${RssiLevel.from(state.rssi).label}" else "已连接"
        "${state.mac} · $rssi"
    }
    is BleState.Disconnected -> state.reason
    is BleState.Scanning -> "请确保吧唧已开机且靠近手机"
    is BleState.Connecting -> "正在建立 GATT 连接…"
    BleState.Idle -> "到「图片」页点「扫描连接」开始配对"
}

/**
 * 顶部 BLE 状态栏（全局唯一权威状态）。
 *
 * B1 改版：
 *  - 背景改为中性 surface + 底部 1dp outlineVariant 分隔线（不再整条彩色横条）；
 *  - 8dp 状态点承载语义色（绿=已连接 / 蓝=连接中 / 橙=自动重连 / 红=断开）；
 *  - 标题 16sp、副标题 13sp，单行省略；
 *  - 图传进度改为 2dp 主色进度条 + 13sp 单行统计；
 *  - 成功/失败用语义色一行提示，不再染色整条。
 */
@Composable
fun BleStatusBar(
    state: BleState,
    xfer: TransferState,
    modifier: Modifier = Modifier,
) {
    val dotColor by animateColorAsState(
        targetValue = statusDotColor(state),
        animationSpec = tween(durationMillis = 200),
        label = "BleStatusDot",
    )
    val ext = extendedColors()
    val signalIcon = if (state is BleState.Connected && state.rssi < 0) {
        when (RssiLevel.from(state.rssi).level) {
            4 -> Icons.Default.SignalCellular4Bar
            3 -> Icons.Default.SignalCellularAlt
            2 -> Icons.Default.SignalCellularConnectedNoInternet0Bar
            else -> Icons.Default.SignalCellularNodata
        }
    } else null

    Column(
        modifier.statusBarsPadding().fillMaxWidth()
            .background(MaterialTheme.colorScheme.surfaceContainerLow)
    ) {
        Row(
            Modifier.fillMaxWidth()
                .padding(horizontal = BadgeSpacing.lg, vertical = BadgeSpacing.sm),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Box(
                Modifier
                    .size(14.dp)
                    .background(dotColor.copy(alpha = 0.16f), BadgeRadius.pillShape),
                contentAlignment = Alignment.Center,
            ) {
                Box(
                    Modifier
                        .size(BadgeSpacing.xs)
                        .background(dotColor, BadgeRadius.pillShape)
                )
            }
            Spacer(Modifier.width(BadgeSpacing.sm))
            Column(Modifier.weight(1f)) {
                Text(
                    text = primaryStatusText(state),
                    style = MaterialTheme.typography.titleMedium,
                    color = MaterialTheme.colorScheme.onSurface,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                Text(
                    text = secondaryStatusText(state),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
            }
            Spacer(Modifier.width(BadgeSpacing.xs))
            if (signalIcon != null) {
                Icon(
                    signalIcon,
                    contentDescription = "信号 ${(state as? BleState.Connected)?.let { RssiLevel.from(it.rssi).label } ?: ""}",
                    tint = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.size(BadgeSizes.iconInline),
                )
            } else if (state is BleState.Connected) {
                Icon(
                    Icons.Outlined.Bluetooth,
                    contentDescription = "蓝牙已连接",
                    tint = ext.success,
                    modifier = Modifier.size(BadgeSizes.iconInline),
                )
            } else {
                Icon(
                    Icons.Outlined.BluetoothDisabled,
                    contentDescription = "蓝牙未连接",
                    tint = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.size(BadgeSizes.iconInline),
                )
            }
        }

        // 图传进度（2dp 主色条 + 单行统计）
        if (xfer is TransferState.Sending) {
            LinearProgressIndicator(
                progress = { xfer.progress },
                modifier = Modifier.fillMaxWidth().height(4.dp),
                color = MaterialTheme.colorScheme.primary,
                trackColor = MaterialTheme.colorScheme.surfaceVariant,
                strokeCap = StrokeCap.Round,
            )
            Text(
                text = "%s  %d%%  %d/%d KB  %.1f KB/s".format(
                    Locale.US,
                    xfer.filename,
                    (xfer.progress * 100).toInt(),
                    xfer.bytesSent / 1024,
                    xfer.totalBytes / 1024,
                    xfer.bps.toDouble() / 1024.0,
                ),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(horizontal = BadgeSpacing.lg, vertical = BadgeSpacing.xxs),
            )
        } else if (xfer is TransferState.Success) {
            Row(
                Modifier.fillMaxWidth()
                    .padding(horizontal = BadgeSpacing.lg, vertical = BadgeSpacing.xxs),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(BadgeSpacing.xs),
            ) {
                Icon(
                    Icons.Outlined.CheckCircle,
                    contentDescription = null,
                    tint = ext.success,
                    modifier = Modifier.size(16.dp),
                )
                Text(
                    "推送成功 ${xfer.filename}（${String.format(Locale.US, "%.1fs", xfer.elapsedMs / 1000.0)}）",
                    style = MaterialTheme.typography.bodySmall,
                    color = ext.success,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
            }
        } else if (xfer is TransferState.Failed) {
            Row(
                Modifier.fillMaxWidth()
                    .padding(horizontal = BadgeSpacing.lg, vertical = BadgeSpacing.xxs),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(BadgeSpacing.xs),
            ) {
                Icon(
                    Icons.Outlined.ErrorOutline,
                    contentDescription = null,
                    tint = MaterialTheme.colorScheme.error,
                    modifier = Modifier.size(16.dp),
                )
                Text(
                    "推送失败：${xfer.reason}",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.error,
                    maxLines = 2,
                )
            }
        }

        HorizontalDivider(
            thickness = 0.5.dp,
            color = MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.6f),
        )
    }
}

/**
 * 底部导航栏(全局唯一)。
 *
 * - 图标全部 Outlined(更现代线性风);
 * - 选中态颜色走 colorScheme.primary, 未选中走 onSurfaceVariant;
 * - 切换时颜色 300ms 过渡(NavigationBarItemDefaults 内部已带 ripple + indicator)。
 */
@Composable
fun BottomNav(
    vm: BadgeViewModel,
    modifier: Modifier = Modifier,
) {
    val idx by vm.tabIndex.collectAsState()
    NavigationBar(
        modifier.navigationBarsPadding(),
        containerColor = MaterialTheme.colorScheme.surfaceContainerLow,
    ) {
        listOf(
            Triple(Icons.Outlined.Image, "图片", 0),
            Triple(Icons.AutoMirrored.Outlined.Chat, "语音", 1),
            Triple(Icons.Outlined.AutoAwesome, "AI", 2),
            Triple(Icons.Outlined.Settings, "设置", 3),
        ).forEach { (icon, label, i) ->
            NavigationBarItem(
                selected = idx == i,
                onClick = { vm.switchTab(i) },
                icon = { Icon(icon, contentDescription = label) },
                label = { Text(label) },
                modifier = Modifier.testTag("tab_$i"),
                colors = NavigationBarItemDefaults.colors(
                    selectedIconColor = MaterialTheme.colorScheme.onPrimaryContainer,
                    selectedTextColor = MaterialTheme.colorScheme.primary,
                    unselectedIconColor = MaterialTheme.colorScheme.onSurfaceVariant,
                    unselectedTextColor = MaterialTheme.colorScheme.onSurfaceVariant,
                    indicatorColor = MaterialTheme.colorScheme.primaryContainer,
                ),
            )
        }
    }
}

/**
 * 大屏（≥600dp）导航：与 BottomNav 同源的 3 个入口改为左侧竖排，内容区形成两栏布局。
 */
@Composable
fun SideNav(
    vm: BadgeViewModel,
    modifier: Modifier = Modifier,
) {
    val idx by vm.tabIndex.collectAsState()
    NavigationRail(
        modifier,
        containerColor = MaterialTheme.colorScheme.surfaceContainerLow,
    ) {
        listOf(
            Triple(Icons.Outlined.Image, "图片", 0),
            Triple(Icons.AutoMirrored.Outlined.Chat, "语音", 1),
            Triple(Icons.Outlined.AutoAwesome, "AI", 2),
            Triple(Icons.Outlined.Settings, "设置", 3),
        ).forEach { (icon, label, i) ->
            NavigationRailItem(
                selected = idx == i,
                onClick = { vm.switchTab(i) },
                icon = { Icon(icon, contentDescription = label) },
                label = { Text(label) },
                modifier = Modifier.testTag("rail_$i"),
                colors = NavigationRailItemDefaults.colors(
                    selectedIconColor = MaterialTheme.colorScheme.onPrimaryContainer,
                    selectedTextColor = MaterialTheme.colorScheme.primary,
                    unselectedIconColor = MaterialTheme.colorScheme.onSurfaceVariant,
                    unselectedTextColor = MaterialTheme.colorScheme.onSurfaceVariant,
                    indicatorColor = MaterialTheme.colorScheme.primaryContainer,
                ),
            )
        }
    }
}
