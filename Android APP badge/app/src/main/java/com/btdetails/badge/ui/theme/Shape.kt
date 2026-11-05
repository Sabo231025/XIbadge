package com.btdetails.badge.ui.theme

import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.Shapes
import androidx.compose.ui.unit.dp

/**
 * 应用形状令牌（B0 收敛版）
 *
 * 与 [BadgeRadius] 对齐：内嵌块 12dp、卡片 20dp、弹层 28dp。
 * 页面禁止再硬编码 14/16dp 圆角。
 */
internal val BadgeShapes = Shapes(
    extraSmall = RoundedCornerShape(12.dp),
    small = RoundedCornerShape(12.dp),
    medium = RoundedCornerShape(20.dp),
    large = RoundedCornerShape(20.dp),
    extraLarge = RoundedCornerShape(28.dp),
)
