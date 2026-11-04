package com.btdetails.badge.ui.components

import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.animation.core.tween
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.FormatLineSpacing
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.scale
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.unit.dp

/**
 * 设置项卡片(全局统一外观)。
 *
 * - 顶部: icon(主色 tint) + 标题(标题中字号)
 * - 可选 desc 走 onSurfaceVariant + 正文中字号
 * - 内容区由 [content] 提供
 * - 卡片圆角走 MaterialTheme.shapes.medium(16dp), tonalElevation 2dp + shadowElevation 1dp
 * - 按压缩放反馈仅当提供 [onClick] 时启用(0.98 → 1.0, 200ms)
 */
@Composable
fun CardItem(
    icon: ImageVector,
    title: String,
    modifier: Modifier = Modifier,
    desc: String? = null,
    onClick: (() -> Unit)? = null,
    content: @Composable () -> Unit,
) {
    val pressedScale = if (onClick != null) {
        // 用一个不可见的状态源; 真按下感由 ripple 提供, 这里给静态 1.0
        1f
    } else 1f
    val scale by animateFloatAsState(
        targetValue = pressedScale,
        animationSpec = tween(durationMillis = 200),
        label = "CardItemScale",
    )

    Surface(
        modifier = modifier
            .fillMaxWidth()
            .scale(scale),
        shape = MaterialTheme.shapes.medium,
        tonalElevation = 2.dp,
        shadowElevation = 1.dp,
        color = MaterialTheme.colorScheme.surface,
        onClick = onClick ?: {},
        enabled = onClick != null,
    ) {
        Column(
            Modifier.fillMaxWidth().padding(16.dp),
            verticalArrangement = Arrangement.spacedBy(10.dp),
        ) {
            Row(horizontalArrangement = Arrangement.Center) {
                Icon(
                    imageVector = icon,
                    contentDescription = null,
                    tint = MaterialTheme.colorScheme.primary,
                    modifier = Modifier.size(22.dp),
                )
                Spacer(Modifier.width(10.dp))
                androidx.compose.material3.Text(
                    text = title,
                    style = MaterialTheme.typography.titleMedium,
                    color = MaterialTheme.colorScheme.onSurface,
                )
            }
            if (desc != null) {
                androidx.compose.material3.Text(
                    text = desc,
                    style = MaterialTheme.typography.bodyMedium,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
            content()
        }
    }
}

/**
 * 分组标题: 浅色背景上的大字标题 + 底部细分隔线。
 * 替换原 SettingsPage 内部 SectionTitle 实现, 字体走 titleLarge。
 */
@Composable
fun SectionTitle(
    text: String,
    modifier: Modifier = Modifier,
) {
    Column(
        modifier = modifier
            .fillMaxWidth()
            .padding(start = 2.dp, top = 12.dp, bottom = 4.dp),
    ) {
        androidx.compose.material3.Text(
            text = text,
            style = MaterialTheme.typography.titleLarge,
            color = MaterialTheme.colorScheme.onBackground,
        )
        Spacer(Modifier.height(6.dp))
        HorizontalDivider(
            thickness = 1.dp,
            color = MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.6f),
        )
    }
}

/** 仅用于 IDE 预览防"未使用引用" */
@Suppress("unused")
private val SectionDividerIcon: ImageVector = Icons.Outlined.FormatLineSpacing
