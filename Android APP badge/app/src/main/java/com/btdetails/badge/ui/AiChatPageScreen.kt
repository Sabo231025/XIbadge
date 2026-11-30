package com.btdetails.badge.ui

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.AutoAwesome
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.testTag
import com.btdetails.badge.AiPhaseMachine
import com.btdetails.badge.AiSessionController
import com.btdetails.badge.BadgeViewModel
import com.btdetails.badge.BleProtocol
import com.btdetails.badge.ui.components.EmptyState
import com.btdetails.badge.ui.theme.BadgeRadius
import com.btdetails.badge.ui.theme.BadgeSpacing
import com.btdetails.badge.ui.theme.pageContentPadding
import androidx.compose.runtime.collectAsState
import kotlinx.coroutines.flow.MutableStateFlow

/**
 * AI 对话独立页。
 *
 * 会话由**设备**发起（0x0C04 SESSION_BEGIN），本页只做状态镜像与说明：
 * 阶段 Chip / 本轮识别与回复文本 / 错误提示 / 会话号。
 * 输入与打断均在设备端完成，APP 不提供第二套操作入口（避免与 0x0C02 争用）。
 */
@Composable
fun AiChatPageScreen(vm: BadgeViewModel, modifier: Modifier = Modifier) {
    val ble by vm.bleService.collectAsState()
    val idle = remember { MutableStateFlow(AiSessionController.UiState()) }
    val ui by (ble?.aiSessionUi ?: idle).collectAsState()

    Box(
        modifier = modifier
            .fillMaxSize()
            .padding(pageContentPadding())
            .testTag("page_ai"),
        contentAlignment = Alignment.TopCenter,
    ) {
        if (!ui.active && ui.phase == AiPhaseMachine.PHASE_IDLE) {
            EmptyState(
                icon = Icons.Outlined.AutoAwesome,
                title = "AI 对话",
                subtitle = "在设备上短按 KEY 进入 AI 页即可开始；本页显示会话状态",
            )
        } else {
            Column(
                modifier = Modifier.fillMaxWidth(),
                verticalArrangement = Arrangement.spacedBy(BadgeSpacing.md),
            ) {
                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(BadgeSpacing.sm),
                ) {
                    Surface(
                        shape = BadgeRadius.pillShape,
                        color = when (ui.phase) {
                            BleProtocol.AiPhase.SPEAK -> MaterialTheme.colorScheme.primaryContainer
                            BleProtocol.AiPhase.ERROR -> MaterialTheme.colorScheme.errorContainer
                            else -> MaterialTheme.colorScheme.secondaryContainer
                        },
                    ) {
                        Text(
                            ui.phaseText,
                            modifier = Modifier.padding(horizontal = BadgeSpacing.md, vertical = BadgeSpacing.xs),
                            style = MaterialTheme.typography.labelLarge,
                        )
                    }
                    Text(
                        "会话 ${ui.sessionId} · 第 ${ui.turnId} 轮",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }

                if (ui.errorCode != 0) {
                    Text(
                        BleProtocol.aiErrorText(ui.errorCode),
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.error,
                    )
                }

                if (ui.userText.isNotBlank()) {
                    Text("我：${ui.userText}", style = MaterialTheme.typography.bodyMedium)
                }
                if (ui.replyText.isNotBlank()) {
                    Text("吧唧：${ui.replyText}", style = MaterialTheme.typography.bodyMedium)
                }

                Surface(
                    shape = BadgeRadius.innerShape,
                    color = MaterialTheme.colorScheme.surfaceContainerLow,
                ) {
                    Text(
                        "在设备上操作：短按进入 / 长按说话 / 触摸返回退出。语音页 PTT 与文本朗读在会话期间不可用。",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                        modifier = Modifier.padding(BadgeSpacing.md),
                    )
                }
            }
        }
    }
}
