package com.btdetails.badge.ui.theme

import androidx.compose.material3.darkColorScheme
import androidx.compose.material3.lightColorScheme
import androidx.compose.runtime.Immutable
import androidx.compose.runtime.staticCompositionLocalOf
import androidx.compose.ui.graphics.Color

/* ===================== Brand Palette (Material Blue #2563EB) ===================== */

internal val Blue10 = Color(0xFF001B3D)
internal val Blue20 = Color(0xFF002D72)
internal val Blue30 = Color(0xFF0F4FCC)
internal val Blue40 = Color(0xFF2563EB)   // Primary (Light)
internal val Blue80 = Color(0xFFA8C5FF)
internal val Blue90 = Color(0xFFD6E2FF)

internal val Cyan30 = Color(0xFF003947)
internal val Cyan40 = Color(0xFF006978)   // 老版次要色基线
internal val Cyan80 = Color(0xFF5AD4F0)
internal val Cyan90 = Color(0xFFB6F0FF)

internal val Orange30 = Color(0xFF4D2800)
internal val Orange40 = Color(0xFF8A4F00)
internal val Orange80 = Color(0xFFFFB777)
internal val Orange90 = Color(0xFFFFDCC1)

internal val Red30 = Color(0xFF7E0000)
internal val Red40 = Color(0xFFB3261E)
internal val Red80 = Color(0xFFFFB4AB)
internal val Red90 = Color(0xFFFFDAD6)

internal val Green30 = Color(0xFF0E3D2E)
internal val Green40 = Color(0xFF256648)
internal val Green80 = Color(0xFF7DD6A9)
internal val Green90 = Color(0xFFB8F0CB)

internal val Neutral10 = Color(0xFF0B1220)   // Dark background
internal val Neutral20 = Color(0xFF111827)   // Dark surface
internal val Neutral30 = Color(0xFF1F2937)   // Dark surfaceVariant
internal val Neutral80 = Color(0xFFC9D2DD)   // Light outline icon
internal val Neutral90 = Color(0xFFE5E9EE)   // Light surfaceVariant
internal val Neutral95 = Color(0xFFF3F4F6)
internal val Neutral99 = Color(0xFFF9FAFB)   // Light background
internal val Neutral100 = Color(0xFFFFFFFF)  // Light surface

/* ===================== Light / Dark ColorScheme ===================== */

internal val LightColorScheme = lightColorScheme(
    primary = Blue40,
    onPrimary = Color.White,
    primaryContainer = Blue90,
    onPrimaryContainer = Blue10,
    secondary = Cyan40,
    onSecondary = Color.White,
    secondaryContainer = Cyan90,
    onSecondaryContainer = Cyan30,
    tertiary = Orange40,
    onTertiary = Color.White,
    tertiaryContainer = Orange90,
    onTertiaryContainer = Orange30,
    error = Red40,
    onError = Color.White,
    errorContainer = Red90,
    onErrorContainer = Red30,
    background = Neutral99,
    onBackground = Neutral10,
    surface = Neutral100,
    onSurface = Neutral20,
    surfaceVariant = Neutral95,
    onSurfaceVariant = Color(0xFF4B5563),
    outline = Color(0xFFD1D5DB),
    outlineVariant = Color(0xFFE5E7EB),
    scrim = Color(0xFF000000),
    inverseSurface = Neutral30,
    inverseOnSurface = Neutral95,
    inversePrimary = Blue80,
)

internal val DarkColorScheme = darkColorScheme(
    primary = Blue80,
    onPrimary = Blue20,
    primaryContainer = Blue30,
    onPrimaryContainer = Blue90,
    secondary = Cyan80,
    onSecondary = Cyan30,
    secondaryContainer = Cyan30,
    onSecondaryContainer = Cyan90,
    tertiary = Orange80,
    onTertiary = Orange30,
    tertiaryContainer = Orange30,
    onTertiaryContainer = Orange90,
    error = Red80,
    onError = Red30,
    errorContainer = Red30,
    onErrorContainer = Red90,
    background = Neutral10,
    onBackground = Color(0xFFE5E9EE),
    surface = Neutral20,
    onSurface = Color(0xFFE5E9EE),
    surfaceVariant = Neutral30,
    onSurfaceVariant = Color(0xFFB4BCC6),
    outline = Color(0xFF4B5563),
    outlineVariant = Color(0xFF1F2937),
    scrim = Color(0xFF000000),
    inverseSurface = Neutral95,
    inverseOnSurface = Neutral30,
    inversePrimary = Blue40,
)

/* ===================== Extended Colors (语义色, M3 ColorScheme 之外) ===================== */

@Immutable
data class ExtendedColors(
    val success: Color,
    val onSuccess: Color,
    val successContainer: Color,
    val onSuccessContainer: Color,
    val warning: Color,
    val onWarning: Color,
    val warningContainer: Color,
    val onWarningContainer: Color,
    val info: Color,
    val onInfo: Color,
    val infoContainer: Color,
    val onInfoContainer: Color,
)

internal val LightExtendedColors = ExtendedColors(
    success = Color(0xFF047857),
    onSuccess = Color.White,
    successContainer = Green90,
    onSuccessContainer = Green30,
    warning = Color(0xFFB45309),
    onWarning = Color.White,
    warningContainer = Orange90,
    onWarningContainer = Orange30,
    info = Blue40,
    onInfo = Color.White,
    infoContainer = Blue90,
    onInfoContainer = Blue10,
)

internal val DarkExtendedColors = ExtendedColors(
    success = Green80,
    onSuccess = Green30,
    successContainer = Green30,
    onSuccessContainer = Green90,
    warning = Orange80,
    onWarning = Orange30,
    warningContainer = Orange30,
    onWarningContainer = Orange90,
    info = Blue80,
    onInfo = Blue20,
    infoContainer = Blue30,
    onInfoContainer = Blue90,
)

val LocalExtendedColors = staticCompositionLocalOf {
    LightExtendedColors
}

/** 取当前主题下的扩展语义色(成功/警告/信息), 仅可在 @Composable 中调用 */
@androidx.compose.runtime.Composable
fun extendedColors(): ExtendedColors = LocalExtendedColors.current
