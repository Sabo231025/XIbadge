package com.btdetails.badge.ui

import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.padding
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.AutoAwesome
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.testTag
import com.btdetails.badge.ui.components.EmptyState
import com.btdetails.badge.ui.theme.pageContentPadding

/**
 * AI 对话独立页（B6 骨架占位）。
 *
 * 目前只做导航入口与空状态，不接任何数据：固件侧 AI 形象/音频契约完成后，
 * 在此接入会话列表、输入框与流式回复即可，导航与返回路径无需再改。
 */
@Composable
fun AiChatPageScreen(modifier: Modifier = Modifier) {
    Box(
        modifier = modifier
            .fillMaxSize()
            .padding(pageContentPadding())
            .testTag("page_ai"),
        contentAlignment = Alignment.TopCenter,
    ) {
        EmptyState(
            icon = Icons.Outlined.AutoAwesome,
            title = "AI 对话",
            subtitle = "入口已预留，等待固件 AI 契约接入后开放",
        )
    }
}
