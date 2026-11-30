package com.btdetails.badge.ui.components

import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.animateColorAsState
import androidx.compose.animation.core.RepeatMode
import androidx.compose.animation.core.animateFloat
import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.animation.core.infiniteRepeatable
import androidx.compose.animation.core.rememberInfiniteTransition
import androidx.compose.animation.core.tween
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.scaleIn
import androidx.compose.animation.scaleOut
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Close
import androidx.compose.material.icons.outlined.ExpandLess
import androidx.compose.material.icons.outlined.ExpandMore
import androidx.compose.material.icons.outlined.Mic
import androidx.compose.material.icons.outlined.Search
import androidx.compose.material.icons.outlined.Stop
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.draw.scale
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.dp
import com.btdetails.badge.ui.theme.BadgeRadius
import com.btdetails.badge.ui.theme.BadgeSizes
import com.btdetails.badge.ui.theme.BadgeSpacing

/**
 * 空态占位组件(图片页未选图 / 通用空列表)。
 *
 * - 居中布局, icon 72dp, 走 onSurfaceVariant 色;
 * - title 用 titleMedium, subtitle 用 bodyMedium + onSurfaceVariant;
 * - 整体用 surfaceVariant 圆角容器色, 适合嵌入到卡片内部。
 */
@Composable
fun EmptyState(
    icon: ImageVector,
    title: String,
    modifier: Modifier = Modifier,
    subtitle: String? = null,
) {
    Column(
        modifier = modifier
            .fillMaxWidth()
            .padding(vertical = BadgeSpacing.xxxl),
        horizontalAlignment = Alignment.CenterHorizontally,
        verticalArrangement = Arrangement.spacedBy(BadgeSpacing.md),
    ) {
        Surface(
            modifier = Modifier.size(88.dp),
            shape = CircleShape,
            color = MaterialTheme.colorScheme.primaryContainer,
        ) {
            Box(
                modifier = Modifier.fillMaxSize(),
                contentAlignment = Alignment.Center,
            ) {
                Icon(
                    imageVector = icon,
                    contentDescription = null,
                    tint = MaterialTheme.colorScheme.primary,
                    modifier = Modifier.size(40.dp),
                )
            }
        }
        Text(
            text = title,
            style = MaterialTheme.typography.titleLarge,
            color = MaterialTheme.colorScheme.onSurface,
            textAlign = TextAlign.Center,
        )
        if (subtitle != null) {
            Text(
                text = subtitle,
                style = MaterialTheme.typography.bodyMedium,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
                textAlign = TextAlign.Center,
            )
        }
    }
}

/**
 * PTT(Push-To-Talk) 大按钮: 按下录音 / 松开结束。
 *
 * 视觉:
 *  - 静态: primary 色背景 + 白色 Mic 图标 + "按住说话";
 *  - 按下: error 色背景 + 白色 Stop 图标 + "松开结束", 同时外圈脉冲 1.0→1.3 + alpha 0.4→0.0 循环 1.2s;
 *  - 颜色与缩放过渡走 animateColorAsState / animateFloatAsState(200ms)。
 *
 * 交互: 不在本组件内处理点击逻辑, 通过 [interactionSource] 暴露给父级用 collect 监听 Press/Release。
 * 父级负责 startPtt/stopPtt/cloudPipeline 调用。
 *
 * @param isPtt 当前是否处于录音中(由父级状态机驱动)
 * @param interactionSource 父级提供的 MutableInteractionSource, 用于采集 Press/Release/Cancel
 * @param onClick 永远是空实现, 仅为了支撑 Surface 的点击 + 涟漪效果
 */
@Composable
fun PttButton(
    isPtt: Boolean,
    interactionSource: androidx.compose.foundation.interaction.MutableInteractionSource,
    modifier: Modifier = Modifier,
    onClick: () -> Unit = {},
) {
    val containerColor by animateColorAsState(
        targetValue = if (isPtt) MaterialTheme.colorScheme.error else MaterialTheme.colorScheme.primary,
        animationSpec = tween(durationMillis = 200),
        label = "PttContainer",
    )
    val contentColor = if (isPtt) MaterialTheme.colorScheme.onError else MaterialTheme.colorScheme.onPrimary
    val scale by animateFloatAsState(
        targetValue = if (isPtt) 0.95f else 1f,
        animationSpec = tween(durationMillis = 150),
        label = "PttScale",
    )

    Box(
        modifier = modifier,
        contentAlignment = Alignment.Center,
    ) {
        // 外圈脉冲: 仅在 isPtt 期间组合。AnimatedVisibility 在离场动画结束后会把内容移出
        // 组合树, 里面的 rememberInfiniteTransition 随之停止, 不再常驻请求帧时钟。
        AnimatedVisibility(
            visible = isPtt,
            enter = scaleIn(initialScale = 0.8f) + fadeIn(),
            exit = scaleOut(targetScale = 0.8f) + fadeOut(),
        ) {
            val infinite = rememberInfiniteTransition(label = "PttPulse")
            val pulseScale by infinite.animateFloat(
                initialValue = 1f,
                targetValue = 1.3f,
                animationSpec = infiniteRepeatable(
                    animation = tween(durationMillis = 1200),
                    repeatMode = RepeatMode.Restart,
                ),
                label = "PttPulseScale",
            )
            val pulseAlpha by infinite.animateFloat(
                initialValue = 0.4f,
                targetValue = 0f,
                animationSpec = infiniteRepeatable(
                    animation = tween(durationMillis = 1200),
                    repeatMode = RepeatMode.Restart,
                ),
                label = "PttPulseAlpha",
            )
            Box(
                Modifier
                    .size(188.dp)
                    .scale(pulseScale)
                    .clip(CircleShape)
                    .background(containerColor.copy(alpha = pulseAlpha))
            )
        }
        Surface(
            color = containerColor,
            shape = CircleShape,
            onClick = onClick,
            interactionSource = interactionSource,
            modifier = Modifier
                .size(144.dp)
                .scale(scale)
                .clip(CircleShape),
        ) {
            Column(
                horizontalAlignment = Alignment.CenterHorizontally,
                modifier = Modifier.fillMaxWidth().padding(vertical = 28.dp),
                verticalArrangement = Arrangement.Center,
            ) {
                Icon(
                    imageVector = if (isPtt) Icons.Outlined.Stop
                                  else Icons.Outlined.Mic,
                    contentDescription = null,
                    tint = contentColor,
                    modifier = Modifier.size(46.dp),
                )
                androidx.compose.foundation.layout.Spacer(Modifier.size(6.dp))
                Text(
                    text = if (isPtt) "松开结束" else "按住说话",
                    color = contentColor,
                    fontWeight = FontWeight.W600,
                    style = MaterialTheme.typography.titleSmall,
                )
            }
        }
    }
}

/**
 * 列表内的搜索输入框: 统一的圆角、前置搜索图标与一键清空按钮。
 * 两个长列表(设备文件 / NFC 规则)共用, 避免各自手搓输入框样式漂移。
 */
@Composable
fun FilterSearchField(
    value: String,
    onValueChange: (String) -> Unit,
    placeholder: String,
    modifier: Modifier = Modifier,
) {
    OutlinedTextField(
        value = value,
        onValueChange = onValueChange,
        modifier = modifier.fillMaxWidth(),
        placeholder = {
            Text(placeholder, style = MaterialTheme.typography.bodySmall)
        },
        leadingIcon = {
            Icon(
                Icons.Outlined.Search,
                contentDescription = null,
                modifier = Modifier.size(BadgeSizes.iconInline),
                tint = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        },
        trailingIcon = {
            if (value.isNotEmpty()) {
                IconButton(onClick = { onValueChange("") }) {
                    Icon(
                        Icons.Outlined.Close,
                        contentDescription = "清空搜索",
                        modifier = Modifier.size(BadgeSizes.iconInline),
                    )
                }
            }
        },
        singleLine = true,
        shape = BadgeRadius.inputShape,
        textStyle = MaterialTheme.typography.bodyMedium,
    )
}

/**
 * 可折叠分组标题: 左侧可选图标, 中间标题, 右侧数量与展开箭头。
 * 点击整行切换折叠状态, 由调用方持有展开态(便于按内容量给默认值)。
 */
@Composable
fun CollapsibleGroupHeader(
    title: String,
    count: Int,
    expanded: Boolean,
    onToggle: () -> Unit,
    modifier: Modifier = Modifier,
    leading: ImageVector? = null,
    tint: Color = MaterialTheme.colorScheme.primary,
) {
    Surface(
        onClick = onToggle,
        shape = BadgeRadius.innerShape,
        color = MaterialTheme.colorScheme.surfaceVariant.copy(alpha = 0.5f),
        modifier = modifier.fillMaxWidth(),
    ) {
        Row(
            modifier = Modifier.padding(horizontal = BadgeSpacing.sm, vertical = BadgeSpacing.xs),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(BadgeSpacing.xs),
        ) {
            if (leading != null) {
                Icon(
                    leading,
                    contentDescription = null,
                    modifier = Modifier.size(BadgeSizes.iconInline),
                    tint = tint,
                )
            }
            Text(
                title,
                style = MaterialTheme.typography.titleSmall,
                modifier = Modifier.weight(1f),
            )
            Text(
                "$count",
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
            Icon(
                if (expanded) Icons.Outlined.ExpandLess else Icons.Outlined.ExpandMore,
                contentDescription = if (expanded) "收起" else "展开",
                modifier = Modifier.size(BadgeSizes.iconInline),
                tint = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
    }
}
