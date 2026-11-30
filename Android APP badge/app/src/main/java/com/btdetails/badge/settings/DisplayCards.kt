package com.btdetails.badge.settings

import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Bedtime
import androidx.compose.material.icons.outlined.BrightnessMedium
import androidx.compose.material.icons.outlined.DarkMode
import androidx.compose.material.icons.outlined.Palette
import androidx.compose.material.icons.outlined.Schedule
import androidx.compose.material.icons.outlined.SpeakerPhone
import androidx.compose.material.icons.outlined.VolumeUp
import androidx.compose.material3.FilterChip
import androidx.compose.material3.FilterChipDefaults
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Slider
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.btdetails.badge.BadgeViewModel
import com.btdetails.badge.BleService
import com.btdetails.badge.ui.components.CardItem
import com.btdetails.badge.ui.theme.ThemeMode

// ==================== A1 ~ A4.5 显示 / 主题 / 时间 / 休眠 ====================

@Composable
internal fun BrightnessCard(vm: BadgeViewModel, ble: BleService?) {
    var brightness by vm.settingsBrightness   // 提升到 VM: 切 Tab 重建后仍保留上次填写值
    CardItem(Icons.Outlined.Palette, "屏幕亮度") {
        Row(
            verticalAlignment = Alignment.CenterVertically,
            modifier = Modifier.fillMaxWidth()
        ) {
            Text(
                "${brightness.toInt()}%",
                fontSize = 16.sp,
                fontWeight = FontWeight.W700,
                modifier = Modifier.width(48.dp)
            )
            Slider(
                value = brightness,
                onValueChange = { brightness = it },
                onValueChangeFinished = { ble?.setBrightness(brightness.toInt()) },
                valueRange = 0f..100f,
                modifier = Modifier.weight(1f)
            )
        }
    }
}

@Composable
internal fun VolumeCard(vm: BadgeViewModel, ble: BleService?) {
    // A1.5 提示音音量(设备输出满幅硬顶 80%, 喇叭供电上限)
    var volume by vm.settingsVolume
    CardItem(Icons.Outlined.VolumeUp, "提示音音量",
        desc = "刷卡提示音 / TTS 播报共用; 输出满幅已限 80% 保护喇叭") {
        Row(
            verticalAlignment = Alignment.CenterVertically,
            modifier = Modifier.fillMaxWidth()
        ) {
            Text(
                "${volume.toInt()}%",
                fontSize = 16.sp,
                fontWeight = FontWeight.W700,
                modifier = Modifier.width(48.dp)
            )
            Slider(
                value = volume,
                onValueChange = { volume = it },
                onValueChangeFinished = { ble?.setVolume(volume.toInt()) },
                valueRange = 0f..100f,
                modifier = Modifier.weight(1f)
            )
        }
    }
}

@Composable
internal fun BacklightCard(vm: BadgeViewModel, ble: BleService?) {
    // A1.6 背光自动调光/熄灭
    var dimSec by vm.settingsDimSec
    var offSec by vm.settingsOffSec
    CardItem(Icons.Outlined.BrightnessMedium, "背光自动调光",
        desc = "无操作后先调光再熄灭; 即时生效并持久化到吧唧") {
        Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
                verticalAlignment = Alignment.CenterVertically
            ) {
                Text("调光", fontSize = 13.sp, modifier = Modifier.width(64.dp))
                listOf(10, 20, 30, 60).forEach { sec ->
                    FilterChip(
                        selected = dimSec == sec,
                        onClick = {
                            dimSec = sec
                            ble?.setBacklightTimeouts(sec, offSec, 15)
                        },
                        label = { Text("${sec}s", fontSize = 13.sp) },
                        modifier = Modifier.weight(1f).height(40.dp)
                    )
                }
            }
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
                verticalAlignment = Alignment.CenterVertically
            ) {
                Text("熄灭", fontSize = 13.sp, modifier = Modifier.width(64.dp))
                listOf(60, 120, 300, 600).forEach { sec ->
                    FilterChip(
                        selected = offSec == sec,
                        onClick = {
                            offSec = sec
                            ble?.setBacklightTimeouts(dimSec, sec, 15)
                        },
                        label = { Text("${sec}s", fontSize = 13.sp) },
                        modifier = Modifier.weight(1f).height(40.dp)
                    )
                }
            }
        }
    }
}

@Composable
internal fun RotationCard() {
    // A2 旋转(圆屏 LCD 无此需求, 诚实标注不支持)
    CardItem(Icons.Outlined.SpeakerPhone, "屏幕旋转",
        desc = "圆屏显示无方向性, 此设备不支持旋转") {
        Text(
            "该设备不支持屏幕旋转",
            fontSize = 13.sp,
            color = MaterialTheme.colorScheme.onSurfaceVariant
        )
    }
}

@Composable
internal fun ThemeColorCard(vm: BadgeViewModel, ble: BleService?) {
    // A3 主题色
    var themeIndex by vm.settingsThemeIndex
    val themeColors = listOf(
        Triple(Color(0xFF111111), "深黑", 0),
        Triple(Color(0xFFF5F5F5), "纯白", 1),
        Triple(Color(0xFF3B82F6), "蓝", 2),
        Triple(Color(0xFFEF4444), "红", 3),
        Triple(Color(0xFF10B981), "绿", 4),
        Triple(Color(0xFFF59E0B), "黄", 5),
        Triple(Color(0xFF8B5CF6), "紫", 6),
    )
    CardItem(Icons.Outlined.Palette, "主题色") {
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(12.dp)
        ) {
            themeColors.forEach { (color, name, idx) ->
                Column(
                    horizontalAlignment = Alignment.CenterHorizontally,
                    modifier = Modifier
                        .weight(1f)
                        .clickable {
                            themeIndex = idx
                            ble?.setThemeColor(
                                (color.red * 255).toInt().coerceIn(0, 255),
                                (color.green * 255).toInt().coerceIn(0, 255),
                                (color.blue * 255).toInt().coerceIn(0, 255)
                            )
                        }
                ) {
                    Box(
                        modifier = Modifier
                            .size(42.dp)
                            .clip(CircleShape)
                            .background(color)
                            .border(
                                width = if (themeIndex == idx) 3.dp else 1.dp,
                                color = if (themeIndex == idx) MaterialTheme.colorScheme.primary
                                       else MaterialTheme.colorScheme.outline,
                                shape = CircleShape
                            )
                    )
                    Spacer(Modifier.height(4.dp))
                    Text(name, fontSize = 13.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
                }
            }
        }
    }
}

@Composable
internal fun AppThemeCard(vm: BadgeViewModel, ctx: android.content.Context, themeMode: ThemeMode) {
    // A3.5 APP 主题模式(浅色 / 深色 / 跟随系统)
    CardItem(Icons.Outlined.DarkMode, "APP 主题模式",
        desc = "选择吧唧 APP 的浅色 / 深色外观, 重启后保留") {
        val modes = listOf(
            Triple(ThemeMode.FollowSystem, "跟随系统", 0),
            Triple(ThemeMode.Light, "浅色", 1),
            Triple(ThemeMode.Dark, "深色", 2),
        )
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(10.dp)
        ) {
            modes.forEach { (mode, label, _) ->
                FilterChip(
                    selected = themeMode == mode,
                    onClick = { vm.saveThemeMode(ctx, mode) },
                    label = { Text(label, fontSize = 14.sp) },
                    modifier = Modifier.weight(1f).height(48.dp),
                    colors = FilterChipDefaults.filterChipColors(
                        selectedContainerColor = MaterialTheme.colorScheme.primaryContainer,
                        selectedLabelColor = MaterialTheme.colorScheme.onPrimaryContainer,
                    )
                )
            }
        }
    }
}

@Composable
internal fun TimeFormatCard(vm: BadgeViewModel, ble: BleService?) {
    // A4 时间制式(12/24h, 设备端立即刷新并持久化)
    var use24h by vm.settingsUse24h
    CardItem(Icons.Outlined.Schedule, "时间制式") {
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(10.dp)
        ) {
            FilterChip(
                selected = use24h == 1,
                onClick = { use24h = 1; ble?.setTimeFormat(true) },
                label = { Text("24 小时制", fontSize = 14.sp) },
                modifier = Modifier.weight(1f).height(48.dp)
            )
            FilterChip(
                selected = use24h == 0,
                onClick = { use24h = 0; ble?.setTimeFormat(false) },
                label = { Text("12 小时制", fontSize = 14.sp) },
                modifier = Modifier.weight(1f).height(48.dp)
            )
        }
    }
}

@Composable
internal fun SleepCard(vm: BadgeViewModel, ble: BleService?) {
    // A4.5 闲置自动深睡超时
    var sleepMin by vm.settingsSleepMin
    CardItem(Icons.Outlined.Bedtime, "自动休眠",
        desc = "无操作达到该时长后进入深度睡眠(KEY/触摸可唤醒)") {
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(8.dp)
        ) {
            listOf(5, 10, 15, 30, 60).forEach { m ->
                FilterChip(
                    selected = sleepMin == m,
                    onClick = {
                        sleepMin = m
                        ble?.setSleepTimeout(m)
                    },
                    label = { Text("${m}min", fontSize = 13.sp) },
                    modifier = Modifier.weight(1f).height(40.dp)
                )
            }
        }
    }
}
