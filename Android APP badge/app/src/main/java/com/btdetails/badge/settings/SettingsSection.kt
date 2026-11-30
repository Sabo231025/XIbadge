package com.btdetails.badge.settings

import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.BrightnessMedium
import androidx.compose.material.icons.outlined.Cloud
import androidx.compose.material.icons.outlined.Nfc
import androidx.compose.material.icons.outlined.NotificationsActive
import androidx.compose.material.icons.outlined.Palette
import androidx.compose.material.icons.outlined.PermDeviceInformation
import androidx.compose.material.icons.outlined.Schedule
import androidx.compose.material.icons.outlined.SmartButton
import androidx.compose.material.icons.outlined.Wifi
import androidx.compose.ui.graphics.vector.ImageVector

/**
 * 设置二级分类（2026-11-11 信息架构重构）。
 *
 * 背景：原设置页把 22 张设置卡平铺在一个纵向滚动列表里，其中两个分组默认展开，
 * 首屏之后还要再滚 2000dp 以上才能触达云端 AI 与危险操作，"找某一项"体验极差。
 *
 * 现在改为「首页分类入口 → 二级子页」：
 *  - 首页只承载设备状态条 + 9 个分类入口，一屏内可尽览全部入口；
 *  - 每个子页只放 2~4 张同类设置卡，进去基本无需滚动；
 *  - 分类顺序按使用频次排列，屏幕与背光（亮度/音量）最靠前。
 *
 * 本枚举只描述分类的展示元数据，不持有任何业务状态；
 * 各分类实际承载的卡片在 [SettingsDetailScreen] 中按 `when` 分发，卡片实现完全复用。
 */
internal enum class SettingsSection(
    /** 子页标题与入口标题 */
    val title: String,
    /** 首页入口的一句话说明（单行显示，需控制在 9 个汉字以内） */
    val subtitle: String,
    val icon: ImageVector,
) {
    Screen("屏幕与背光", "亮度 · 音量 · 背光", Icons.Outlined.BrightnessMedium),
    Theme("主题与外观", "APP 主题 · 配色", Icons.Outlined.Palette),
    TimeSleep("时间与休眠", "时制 · 自动休眠", Icons.Outlined.Schedule),
    QuickMedia("快捷与媒体", "蜂鸣 · 媒体控制", Icons.Outlined.SmartButton),
    Network("网络与时间", "WiFi · 手动对时", Icons.Outlined.Wifi),
    Nfc("NFC 映射", "UID · 规则编辑", Icons.Outlined.Nfc),
    Permission("权限与通知", "授权 · 通知同步", Icons.Outlined.NotificationsActive),
    CloudAi("云端 AI", "Key · 提示词 · 音色", Icons.Outlined.Cloud),
    Device("设备与维护", "信息 · 重启 · 关机", Icons.Outlined.PermDeviceInformation),
    ;

    companion object {
        /** 首页 2 列网格承载的分类（前 8 个，正好铺满 4 行）。 */
        val gridItems: List<SettingsSection> get() = entries.take(8)

        /** 首页底部整行承载的分类（含危险操作，单独成行以示区分）。 */
        val wideItems: List<SettingsSection> get() = entries.drop(8)

        fun fromName(name: String?): SettingsSection? =
            name?.let { n -> entries.firstOrNull { it.name == n } }
    }
}
