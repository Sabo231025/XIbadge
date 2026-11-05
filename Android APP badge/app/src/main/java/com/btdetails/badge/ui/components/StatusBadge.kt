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
import androidx.compose.material.icons.outlined.Image
import androidx.compose.material.icons.outlined.Settings
import androidx.compose.material3.Icon
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.NavigationBar
import androidx.compose.material3.NavigationBarItem
import androidx.compose.material3.NavigationBarItemDefaults
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.btdetails.badge.BadgeViewModel
import com.btdetails.badge.BleState
import com.btdetails.badge.RssiLevel
import com.btdetails.badge.TransferState
import java.util.Locale

/**
 * BLE 状态色: 由当前连接状态映射出背景 / 文字 / 强调色。
 * 颜色统一从 [MaterialTheme.colorScheme] 派生, 不再写死 Color(0xFF...), 深色模式对比度一致。
 */
private enum class BleStatusStyle {
    Connected,
    Connecting,
    Scanning,
    DisconnectedAutoReconnect,
    DisconnectedFinal,
    Idle;

    companion object {
        fun from(state: BleState): BleStatusStyle = when (state) {
            is BleState.Connected -> Connected
            is BleState.Connecting -> Connecting
            is BleState.Scanning -> Scanning
            is BleState.Disconnected ->
                if (state.autoReconnecting) DisconnectedAutoReconnect else DisconnectedFinal
            BleState.Idle -> Idle
        }
    }
}

/** 语义色对(容器色 / 其上文字色), 由状态枚举在 Composable 内解析 */
private data class BleStatusColors(val container: Color, val onContainer: Color)

@Composable
private fun BleStatusStyle.colors(): BleStatusColors = when (this) {
    BleStatusStyle.Connected ->
        BleStatusColors(MaterialTheme.colorScheme.tertiary, MaterialTheme.colorScheme.onTertiary)
    BleStatusStyle.Connecting ->
        BleStatusColors(MaterialTheme.colorScheme.secondary, MaterialTheme.colorScheme.onSecondary)
    BleStatusStyle.Scanning ->
        BleStatusColors(
            MaterialTheme.colorScheme.primaryContainer,
            MaterialTheme.colorScheme.onPrimaryContainer
        )
    BleStatusStyle.DisconnectedAutoReconnect ->
        BleStatusColors(
            MaterialTheme.colorScheme.secondaryContainer,
            MaterialTheme.colorScheme.onSecondaryContainer
        )
    BleStatusStyle.DisconnectedFinal ->
        BleStatusColors(MaterialTheme.colorScheme.error, MaterialTheme.colorScheme.onError)
    BleStatusStyle.Idle ->
        BleStatusColors(
            MaterialTheme.colorScheme.surfaceVariant,
            MaterialTheme.colorScheme.onSurfaceVariant
        )
}

/**
 * 顶部 BLE 状态栏(全局唯一)。
 *
 * 改进点:
 *  - 背景色用 [animateColorAsState] 在状态切换时做 400ms 颜色过渡;
 *  - 文字色统一 [BleStatusStyle.onContainer];
 *  - 信号图标库保留 Filled(信号格无 Outlined 版本);
 *  - 蓝牙图标统一走 Outlined 风格。
 */
@Composable
fun BleStatusBar(
    state: BleState,
    xfer: TransferState,
    modifier: Modifier = Modifier,
) {
    val style = BleStatusStyle.from(state).colors()
    val bg by animateColorAsState(
        targetValue = style.container,
        animationSpec = tween(durationMillis = 400),
        label = "BleStatusBarBg",
    )
    val signalIcon = if (state is BleState.Connected && state.rssi < 0) {
        when (RssiLevel.from(state.rssi).level) {
            4 -> Icons.Default.SignalCellular4Bar
            3 -> Icons.Default.SignalCellularAlt
            2 -> Icons.Default.SignalCellularConnectedNoInternet0Bar
            else -> Icons.Default.SignalCellularNodata
        }
    } else null

    Column(modifier.statusBarsPadding().fillMaxWidth().background(bg)) {
        Row(
            Modifier.fillMaxWidth().padding(horizontal = 12.dp, vertical = 8.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Icon(
                imageVector = if (state is BleState.Connected) Icons.Outlined.Bluetooth
                              else Icons.Outlined.BluetoothDisabled,
                contentDescription = null,
                tint = style.onContainer,
            )
            Spacer(Modifier.width(8.dp))
            Column(Modifier.weight(1f)) {
                Text(
                    text = when (state) {
                        is BleState.Connected -> "已连接 ${state.deviceName}"
                        is BleState.Connecting -> "连接中…"
                        is BleState.Scanning -> "扫描中…"
                        is BleState.Disconnected -> "断开连接" +
                            if (state.autoReconnecting) "（自动重连中）" else ""
                        BleState.Idle -> "点击下方「图片」Tab 扫描连接"
                    },
                    color = style.onContainer,
                    fontWeight = FontWeight.W500,
                    fontSize = 14.sp,
                )
                if (state is BleState.Connected) {
                    Text(
                        text = "${state.mac}   RSSI: ${state.rssi} dBm   信号: ${RssiLevel.from(state.rssi).label}",
                        color = style.onContainer.copy(alpha = 0.85f),
                        fontSize = 13.sp,
                    )
                } else if (state is BleState.Disconnected) {
                    Text(
                        text = state.reason,
                        color = style.onContainer.copy(alpha = 0.8f),
                        fontSize = 13.sp,
                        maxLines = 2,
                    )
                }
            }
            if (signalIcon != null) {
                Icon(signalIcon, null, tint = style.onContainer)
            }
        }

        // 图传进度
        if (xfer is TransferState.Sending) {
            LinearProgressIndicator(
                progress = { xfer.progress },
                modifier = Modifier.fillMaxWidth().height(3.dp),
                color = style.onContainer,
                trackColor = style.onContainer.copy(alpha = 0.2f),
                drawStopIndicator = {},
            )
            Text(
                text = "${xfer.filename}  ${(xfer.progress * 100).toInt()}%   " +
                    "${xfer.bytesSent / 1024}/${xfer.totalBytes / 1024} KB   " +
                    "${String.format(Locale.US, "%.1f", xfer.bps.toDouble() / 1024.0)} KB/s",
                color = style.onContainer,
                fontSize = 13.sp,
                modifier = Modifier.padding(horizontal = 12.dp),
            )
        } else if (xfer is TransferState.Success) {
            Row(
                Modifier.fillMaxWidth().padding(horizontal = 12.dp, vertical = 4.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Icon(Icons.Outlined.CheckCircle, null, tint = style.onContainer)
                Spacer(Modifier.width(6.dp))
                Text(
                    "✔ 推送成功 ${xfer.filename}（${String.format(Locale.US, "%.1fs", xfer.elapsedMs / 1000.0)}）",
                    color = style.onContainer,
                    fontSize = 13.sp,
                    fontWeight = FontWeight.W500,
                )
            }
        } else if (xfer is TransferState.Failed) {
            Text(
                "✖ 推送失败: ${xfer.reason}",
                color = style.onContainer.copy(alpha = 0.95f),
                fontSize = 13.sp,
                modifier = Modifier.padding(horizontal = 12.dp, vertical = 4.dp),
                maxLines = 2,
            )
        }
    }
}

/**
 * 底部导航栏(全局唯一)。
 *
 * 改进点:
 *  - 图标全部 Outlined(更现代线性风);
 *  - 选中态颜色走 colorScheme.primary, 未选中走 onSurfaceVariant;
 *  - 切换时颜色 300ms 过渡(NavigationBarItemDefaults 内部已带 ripple + indicator)。
 */
@Composable
fun BottomNav(
    vm: BadgeViewModel,
    modifier: Modifier = Modifier,
) {
    val idx by vm.tabIndex.collectAsState()
    NavigationBar(modifier.navigationBarsPadding()) {
        listOf(
            Triple(Icons.Outlined.Image, "图片", 0),
            Triple(Icons.AutoMirrored.Outlined.Chat, "语音", 1),
            Triple(Icons.Outlined.Settings, "设置", 2),
        ).forEach { (icon, label, i) ->
            NavigationBarItem(
                selected = idx == i,
                onClick = { vm.switchTab(i) },
                icon = { Icon(icon, contentDescription = null) },
                label = { Text(label) },
                colors = NavigationBarItemDefaults.colors(
                    selectedIconColor = MaterialTheme.colorScheme.primary,
                    selectedTextColor = MaterialTheme.colorScheme.primary,
                    unselectedIconColor = MaterialTheme.colorScheme.onSurfaceVariant,
                    unselectedTextColor = MaterialTheme.colorScheme.onSurfaceVariant,
                    indicatorColor = MaterialTheme.colorScheme.primaryContainer,
                ),
            )
        }
    }
}
