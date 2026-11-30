package com.btdetails.badge.ui.theme

import androidx.compose.material3.darkColorScheme
import androidx.compose.material3.lightColorScheme
import androidx.compose.runtime.Immutable
import androidx.compose.runtime.staticCompositionLocalOf
import androidx.compose.ui.graphics.Color

/* ===================== Brand Palette (Material Blue #2563EB) ===================== */

internal val Blue10 = Color(0xFF0A2A6B)
internal val Blue20 = Color(0xFF0A2A70)
internal val Blue30 = Color(0xFF1F49B8)
internal val Blue40 = Color(0xFF2563EB)   // Primary (Light)
internal val Blue80 = Color(0xFFA9C5FF)
internal val Blue90 = Color(0xFFDCE8FF)

internal val Cyan30 = Color(0xFF003947)
internal val Cyan40 = Color(0xFF0E7490)   // 老版次要色基线
internal val Cyan80 = Color(0xFF6FD3E8)
internal val Cyan90 = Color(0xFFC7EDF7)

internal val Orange30 = Color(0xFF4D2800)
internal val Orange40 = Color(0xFFA35A0A)
internal val Orange80 = Color(0xFFFFB77C)
internal val Orange90 = Color(0xFFFFE2C6)

internal val Red30 = Color(0xFF7E0000)
internal val Red40 = Color(0xFFB3261E)
internal val Red80 = Color(0xFFFFB4AB)
internal val Red90 = Color(0xFFFFDAD6)

internal val Green30 = Color(0xFF0A3D2C)
internal val Green40 = Color(0xFF0F7A5A)
internal val Green80 = Color(0xFF7DD6A9)
internal val Green90 = Color(0xFFBCEFD6)

internal val Neutral10 = Color(0xFF0A0F1A)   // Dark background
internal val Neutral20 = Color(0xFF121826)   // Dark surface
internal val Neutral30 = Color(0xFF1B2332)   // Dark surfaceVariant
internal val Neutral80 = Color(0xFFB7C2D2)   // Light outline icon
internal val Neutral90 = Color(0xFFE8EDF7)   // Light surfaceVariant
internal val Neutral95 = Color(0xFFE9EDF6)
internal val Neutral99 = Color(0xFFF4F6FB)   // Light background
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
    onBackground = Color(0xFF131A28),
    surface = Neutral100,
    onSurface = Color(0xFF1A2231),
    surfaceVariant = Neutral95,
    onSurfaceVariant = Color(0xFF48546A),
    outline = Color(0xFFC9D1DF),
    outlineVariant = Color(0xFFE4E9F2),
    surfaceContainerLowest = Color(0xFFFFFFFF),
    surfaceContainerLow = Color(0xFFF8FAFE),
    surfaceContainer = Color(0xFFF1F4FA),
    surfaceContainerHigh = Color(0xFFEBEFF7),
    surfaceContainerHighest = Color(0xFFE4E9F2),
    surfaceDim = Color(0xFFDCE2ED),
    surfaceBright = Color(0xFFFFFFFF),
    scrim = Color(0xFF000000),
    inverseSurface = Color(0xFF131A28),
    inverseOnSurface = Neutral99,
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
    onBackground = Neutral90,
    surface = Neutral20,
    onSurface = Neutral90,
    surfaceVariant = Neutral30,
    onSurfaceVariant = Neutral80,
    outline = Color(0xFF46505F),
    outlineVariant = Color(0xFF252E3D),
    surfaceContainerLowest = Color(0xFF0C111B),
    surfaceContainerLow = Neutral20,
    surfaceContainer = Color(0xFF161E2C),
    surfaceContainerHigh = Color(0xFF1D2635),
    surfaceContainerHighest = Color(0xFF242E3E),
    surfaceDim = Neutral10,
    surfaceBright = Color(0xFF2A3444),
    scrim = Color(0xFF000000),
    inverseSurface = Neutral90,
    inverseOnSurface = Neutral10,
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
    success = Green40,
    onSuccess = Color.White,
    successContainer = Green90,
    onSuccessContainer = Green30,
    warning = Color(0xFFA9600C),
    onWarning = Color.White,
    warningContainer = Orange90,
    onWarningContainer = Color(0xFF4A2600),
    info = Blue40,
    onInfo = Color.White,
    infoContainer = Blue90,
    onInfoContainer = Blue10,
)

internal val DarkExtendedColors = ExtendedColors(
    success = Green80,
    onSuccess = Green30,
    successContainer = Color(0xFF0E5B43),
    onSuccessContainer = Green90,
    warning = Orange80,
    onWarning = Color(0xFF4A2600),
    warningContainer = Color(0xFF6B3600),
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
