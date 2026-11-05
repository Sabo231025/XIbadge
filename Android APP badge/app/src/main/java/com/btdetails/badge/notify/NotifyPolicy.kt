package com.btdetails.badge.notify

import androidx.datastore.preferences.core.stringPreferencesKey

/**
 * 通知同步级别（P2-14 A 档策略）。
 *
 * 三档语义：
 * - [FULL]：发送 `title: text`（保持原有行为，正文仍会做敏感内容降级）
 * - [TITLE_ONLY]：只发送 `title`，不带正文（默认）
 * - [OFF]：白名单应用的通知不再转发到吧唧
 *
 * 持久化 key 与 UI 共用同一份 DataStore（[com.btdetails.badge.settingsDataStore]），
 * 监听服务直接读 DataStore，避免只在 UI 侧缓存导致"切了档但服务仍用旧值"。
 */
enum class NotifySyncLevel(val code: String) {
    FULL("full"),
    TITLE_ONLY("title"),
    OFF("off");

    companion object {
        /** 默认：仅标题。首次安装/字段缺失/取值非法时都回落到这一档 */
        val DEFAULT: NotifySyncLevel = TITLE_ONLY

        fun parse(raw: String?): NotifySyncLevel =
            entries.firstOrNull { it.code == raw } ?: DEFAULT
    }
}

/** 通知同步级别在 DataStore 中的 key（UI 与监听服务共用） */
internal val KEY_NOTIFY_SYNC_LEVEL = stringPreferencesKey("notify_sync_level")

/** 敏感内容降级结果；只记录命中的规则名，不持有原文 */
internal data class Redaction(val rule: String)

/**
 * 通知正文的敏感内容策略（P2-14 B）。
 *
 * 只在 [NotifySyncLevel.FULL] 下作用于正文；命中后正文替换为固定文案，标题保留。
 * 正则刻意收窄：关键词 + 紧邻的数字（4~8 位，允许数字间单空格）才命中，
 * 不匹配"订单号 20251105""金额 1234 元""code review 已通过"这类普通消息。
 */
internal object NotifyContentPolicy {

    /** 命中后展示的固定文案（不含原文） */
    const val REDACTED_TEXT = "收到一条验证码消息"

    /*
     * 关键词：常见中英文写法（大小写不敏感）。
     * 关键词与数字之间只允许空白/中英文冒号/"是"/"为"，最多 6 个字符；
     * 不放开为"任意非数字"，避免 "discount code: SAVE1234" 这类被误杀。
     * 数字段 4~8 位，允许每两个数字之间有一个半角空格或 NBSP（"123 456"）；
     * 前后用 lookaround 保证不会命中 9 位以上的长数字（如日期/订单号）。
     */
    private val CODE_RULE = Regex(
        "(?:验证码|校验码|动态码|verification\\s+code|verify\\s+code|code)" +
            "[\\s:：是为]{0,6}" +
            "(?<![0-9])(?:[0-9][ \\u00A0]?){3,7}[0-9](?![0-9])",
        RegexOption.IGNORE_CASE
    )

    /** 命中返回规则名；未命中返回 null（调用方按原样发送） */
    fun redactIfNeeded(text: String): Redaction? =
        if (CODE_RULE.containsMatchIn(text)) Redaction("CODE") else null
}
