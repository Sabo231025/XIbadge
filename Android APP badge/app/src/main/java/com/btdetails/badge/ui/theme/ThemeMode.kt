package com.btdetails.badge.ui.theme

/**
 * 用户可选择的 APP 主题模式。
 *
 * - [FollowSystem]: 跟随系统深色模式设置 (默认)
 * - [Light]: 强制浅色
 * - [Dark]: 强制深色
 *
 * 持久化于 DataStore (key: "theme_mode", 值 0/1/2), 由 [BadgeViewModel] 读写。
 * 独立成文件以满足 detekt MatchingDeclarationName (单 class-like 顶层声明需与文件名一致)。
 */
enum class ThemeMode { FollowSystem, Light, Dark }
