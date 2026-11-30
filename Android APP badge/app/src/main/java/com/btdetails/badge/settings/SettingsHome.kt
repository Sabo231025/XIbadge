package com.btdetails.badge.settings

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.RowScope
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.KeyboardArrowRight
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.btdetails.badge.BleState
import com.btdetails.badge.ui.components.SectionTitle
import com.btdetails.badge.ui.theme.BadgeRadius
import com.btdetails.badge.ui.theme.BadgeSpacing
import com.btdetails.badge.ui.theme.pageContentPadding

/**
 * 设置首页：设备状态条 + 分类入口网格。
 *
 * 设计目标：一屏内看全所有设置入口，不再需要长距离滚动。
 * 这里只做导航分发，不承载任何设置项本身，所有具体设置在二级子页。
 */
@Composable
internal fun SettingsHomeScreen(
    bleState: BleState,
    enableCloud: Boolean,
    onOpen: (SettingsSection) -> Unit,
    modifier: Modifier = Modifier,
) {
    Column(
        modifier
            .fillMaxSize()
            .verticalScroll(rememberScrollState())
            .padding(pageContentPadding()),
        verticalArrangement = Arrangement.spacedBy(BadgeSpacing.sm),
    ) {
        DeviceStatusBar(bleState) { onOpen(SettingsSection.Device) }

        SectionTitle("全部设置")

        SettingsSection.gridItems.chunked(2).forEach { rowItems ->
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(BadgeSpacing.sm),
            ) {
                rowItems.forEach { section ->
                    SectionTile(
                        section = section,
                        summary = summaryOf(section, enableCloud),
                        onClick = { onOpen(section) },
                        modifier = Modifier.weight(1f),
                    )
                }
                // 奇数个时补一个等宽占位，避免最后一个 tile 被拉成整行
                if (rowItems.size == 1) GridFiller()
            }
        }

        SettingsSection.wideItems.forEach { section ->
            SectionTile(
                section = section,
                summary = summaryOf(section, enableCloud),
                onClick = { onOpen(section) },
                modifier = Modifier.fillMaxWidth(),
            )
        }
    }
}

/** 首页入口的一句说明；云端 AI 额外带上开关状态，进门前就知道开没开。 */
private fun summaryOf(section: SettingsSection, enableCloud: Boolean): String =
    when (section) {
        SettingsSection.CloudAi -> if (enableCloud) {
            "已开启 · Key · 音色"
        } else {
            "未开启 · Key · 音色"
        }
        else -> section.subtitle
    }

/** 顶栏设备状态：一眼看清连没连上，点一下进「设备与维护」。 */
@Composable
private fun DeviceStatusBar(bleState: BleState, onClick: () -> Unit) {
    val isConnected = bleState is BleState.Connected
    val dotColor = when {
        isConnected -> MaterialTheme.colorScheme.primary
        bleState is BleState.Connecting || bleState is BleState.Scanning ->
            MaterialTheme.colorScheme.tertiary
        else -> MaterialTheme.colorScheme.outline
    }
    val title = when (val s = bleState) {
        is BleState.Connected -> "已连接 ${s.deviceName}"
        is BleState.Scanning -> "扫描中…"
        is BleState.Connecting -> "连接中…"
        is BleState.Disconnected -> "已断开"
        else -> "未连接"
    }
    Surface(
        modifier = Modifier.fillMaxWidth().testTag("settings_device_bar"),
        shape = BadgeRadius.cardShape,
        color = MaterialTheme.colorScheme.surfaceContainerLow,
        border = BorderStroke(1.dp, MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.55f)),
        onClick = onClick,
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = BadgeSpacing.md, vertical = BadgeSpacing.sm),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(BadgeSpacing.sm),
        ) {
            Box(Modifier.size(14.dp), contentAlignment = Alignment.Center) {
                Box(
                    Modifier
                        .size(14.dp)
                        .background(dotColor.copy(alpha = 0.16f), CircleShape)
                )
                Box(Modifier.size(7.dp).background(dotColor, CircleShape))
            }
            Column(Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(2.dp)) {
                Text(
                    text = title,
                    style = MaterialTheme.typography.titleMedium,
                    color = MaterialTheme.colorScheme.onSurface,
                )
                Text(
                    text = "设备信息 · 重启 · 关机",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
            Icon(
                imageVector = Icons.AutoMirrored.Filled.KeyboardArrowRight,
                contentDescription = null,
                tint = MaterialTheme.colorScheme.onSurfaceVariant,
                modifier = Modifier.size(20.dp),
            )
        }
    }
}

/** 分类入口：图标底板 + 标题 + 一句说明，整块可点，触控高度 ≥ 68dp。 */
@Composable
private fun SectionTile(
    section: SettingsSection,
    summary: String,
    onClick: () -> Unit,
    modifier: Modifier = Modifier,
) {
    Surface(
        modifier = modifier.heightIn(min = 68.dp).testTag("settings_tile_${section.name}"),
        shape = BadgeRadius.cardShape,
        color = MaterialTheme.colorScheme.surfaceContainerLow,
        border = BorderStroke(1.dp, MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.55f)),
        onClick = onClick,
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = BadgeSpacing.sm, vertical = BadgeSpacing.sm),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(BadgeSpacing.sm),
        ) {
            Surface(
                modifier = Modifier.size(32.dp),
                shape = RoundedCornerShape(10.dp),
                color = MaterialTheme.colorScheme.primaryContainer,
            ) {
                Box(Modifier.fillMaxSize(), contentAlignment = Alignment.Center) {
                    Icon(
                        imageVector = section.icon,
                        contentDescription = null,
                        tint = MaterialTheme.colorScheme.onPrimaryContainer,
                        modifier = Modifier.size(18.dp),
                    )
                }
            }
            Column(Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(2.dp)) {
                Text(
                    text = section.title,
                    style = MaterialTheme.typography.bodyLarge,
                    fontWeight = FontWeight.W600,
                    color = MaterialTheme.colorScheme.onSurface,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                Text(
                    text = summary,
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
            }
        }
    }
}

/** 网格奇数行补位：与另一个 tile 等宽的空占位。 */
@Composable
private fun RowScope.GridFiller() {
    Spacer(Modifier.weight(1f))
}
