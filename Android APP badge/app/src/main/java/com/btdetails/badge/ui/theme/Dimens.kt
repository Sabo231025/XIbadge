package com.btdetails.badge.ui.theme

import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.runtime.Composable
import androidx.compose.ui.platform.LocalConfiguration
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp

/**
 * 设计令牌（B0，2026-11-05）
 *
 * 规则：
 *  - 间距一律走 4dp 基数栅格（xxs..xxxl），不再在页面里裸写 dp；
 *  - 卡片圆角 20dp / 内嵌块 12dp / 胶囊 999dp / 底部弹层 28dp；
 *  - 所有可点击元素触控区 ≥ 48dp（视觉 40dp 的 chip 由
 *    `minimumInteractiveComponentSize` 补足，见 BadgeSizes.touchMin）；
 *  - 字号只允许 [BadgeTypography] 的 6 级阶梯，页面禁止 10/11sp。
 */
object BadgeSpacing {
    /** 4dp */
    val xxs: Dp = 4.dp
    /** 8dp */
    val xs: Dp = 8.dp
    /** 12dp */
    val sm: Dp = 12.dp
    /** 16dp */
    val md: Dp = 16.dp
    /** 20dp */
    val lg: Dp = 20.dp
    /** 24dp */
    val xl: Dp = 24.dp
    /** 32dp */
    val xxl: Dp = 32.dp
    /** 40dp */
    val xxxl: Dp = 40.dp
}

object BadgeRadius {
    /** 大卡片 */
    val card: Dp = 20.dp
    /** 卡片内嵌块（状态块/输入容器） */
    val inner: Dp = 12.dp
    /** 输入框 */
    val input: Dp = 12.dp
    /** 胶囊（chip / 圆点按钮） */
    val pill: Dp = 999.dp
    /** 底部弹层 */
    val sheet: Dp = 28.dp
    /** 图片预览 */
    val image: Dp = 16.dp

    val cardShape = RoundedCornerShape(card)
    val innerShape = RoundedCornerShape(inner)
    val inputShape = RoundedCornerShape(input)
    val pillShape = RoundedCornerShape(pill)
    val imageShape = RoundedCornerShape(image)
}

object BadgeSizes {
    /** 最小触控区（Material 无障碍下限） */
    val touchMin: Dp = 48.dp
    /** 行内图标 */
    val iconInline: Dp = 20.dp
    /** 独立图标 */
    val icon: Dp = 24.dp
    /** 页面垂直边距 */
    val pagePadV: Dp = 16.dp
    /** 卡片间距 */
    val cardGap: Dp = 16.dp
    /** 卡片内边距（大卡） */
    val cardPad: Dp = 20.dp
    /** 卡片内边距（紧凑卡） */
    val cardPadCompact: Dp = 16.dp
    /** 主按钮高度 */
    val buttonHeight: Dp = 48.dp
}

/** 页面水平边距：手机 20dp，宽屏（≥600dp）24dp */
@Composable
fun pageHorizontalPadding(): Dp =
    if (LocalConfiguration.current.screenWidthDp >= 600) BadgeSpacing.xl else BadgeSpacing.lg

/** 页面内容统一内边距（水平按屏宽自适应 + 垂直 16dp） */
@Composable
fun pageContentPadding(): PaddingValues = PaddingValues(
    horizontal = pageHorizontalPadding(),
    vertical = BadgeSizes.pagePadV,
)
