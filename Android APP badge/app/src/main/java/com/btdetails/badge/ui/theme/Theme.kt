package com.btdetails.badge.ui.theme

import android.app.Activity
import androidx.compose.foundation.isSystemInDarkTheme
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.SideEffect
import androidx.compose.ui.graphics.toArgb
import androidx.compose.ui.platform.LocalView
import androidx.core.view.WindowCompat

/**
 * 应用根主题包装器。
 *
 * - 根据 [themeMode] 与系统暗色模式推断最终是否走深色调色板;
 * - 注入 [ExtendedColors](成功/警告/信息语义色, M3 ColorScheme 之外);
 * - 同步状态栏图标色(深色背景白色图标, 浅色背景深色图标)。
 */
@Composable
fun BadgeTheme(
    themeMode: ThemeMode = ThemeMode.FollowSystem,
    content: @Composable () -> Unit,
) {
    val isDark = when (themeMode) {
        ThemeMode.FollowSystem -> isSystemInDarkTheme()
        ThemeMode.Light -> false
        ThemeMode.Dark -> true
    }
    val colorScheme = if (isDark) DarkColorScheme else LightColorScheme
    val extended = if (isDark) DarkExtendedColors else LightExtendedColors

    val view = LocalView.current
    if (!view.isInEditMode) {
        SideEffect {
            val window = (view.context as Activity).window
            WindowCompat.setDecorFitsSystemWindows(window, false)
            val controller = WindowCompat.getInsetsController(window, view)
            controller.isAppearanceLightStatusBars = !isDark
            controller.isAppearanceLightNavigationBars = !isDark
            // 透明状态栏背景由 Compose Surface 接管, 这里不强制改色
            window.statusBarColor = android.graphics.Color.TRANSPARENT
            window.navigationBarColor = android.graphics.Color.TRANSPARENT
        }
    }

    CompositionLocalProvider(LocalExtendedColors provides extended) {
        MaterialTheme(
            colorScheme = colorScheme,
            typography = BadgeTypography,
            shapes = BadgeShapes,
        ) {
            Surface(color = MaterialTheme.colorScheme.background, content = content)
        }
    }
}

/** 仅用于浅色字面量回退场景; 主题模式下请用 MaterialTheme.colorScheme / extendedColors() */
@Suppress("unused")
internal val PrimaryArgb: Int get() = Blue40.toArgb()
