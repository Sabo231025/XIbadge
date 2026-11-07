package com.btdetails.badge.settings

import android.content.Context
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Cloud
import androidx.compose.material.icons.outlined.SmartButton
import androidx.compose.material.icons.outlined.SpeakerPhone
import androidx.compose.material3.Button
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Surface
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalClipboardManager
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.input.PasswordVisualTransformation
import androidx.compose.ui.text.input.VisualTransformation
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.btdetails.badge.BadgeViewModel
import com.btdetails.badge.cloud.CloudDefaults
import com.btdetails.badge.ui.components.CardItem

// ==================== C. 云端 AI ====================

@Composable
internal fun EnableCloudCard(ctx: Context, vm: BadgeViewModel, enableCloud: Boolean) {
    CardItem(Icons.Outlined.Cloud, "启用云端 AI") {
        Row(
            verticalAlignment = Alignment.CenterVertically,
            modifier = Modifier.fillMaxWidth()
        ) {
            Text(
                "是否启用云端处理（关闭则 PTT 直通吧唧扬声器）",
                fontSize = 14.sp,
                modifier = Modifier.weight(1f)
            )
            Switch(
                checked = enableCloud,
                onCheckedChange = { vm.saveEnableCloud(ctx, it) }
            )
        }
    }
}

@Composable
internal fun ApiKeyCard(ctx: Context, vm: BadgeViewModel, apiKey: String) {
    CardItem(
        Icons.Outlined.Cloud,
        "DashScope API Key",
        desc = "免费申请：https://dashscope.console.aliyun.com/"
    ) {
        var edit by remember { mutableStateOf(false) }
        var showPlain by remember { mutableStateOf(false) }
        var cur by remember { mutableStateOf("") }
        val clipboard = LocalClipboardManager.current
        // 进入编辑态时载入当前值; 退出时重置显隐
        LaunchedEffect(edit) { if (edit) { cur = apiKey; showPlain = false } }

        if (edit) {
            // 编辑态: 密码框 + 显隐切换 + sk- 前缀即时校验 (修复旧版掩码可编辑导致真实 Key 被污染的 bug)
            OutlinedTextField(
                value = cur,
                onValueChange = { cur = it },
                label = { Text("sk-… 开头的 API Key", fontSize = 13.sp) },
                singleLine = true,
                visualTransformation = if (showPlain) VisualTransformation.None
                else PasswordVisualTransformation(),
                keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Password),
                trailingIcon = {
                    TextButton(
                        onClick = { showPlain = !showPlain },
                        enabled = cur.isNotEmpty()
                    ) { Text(if (showPlain) "隐藏" else "显示", fontSize = 12.sp) }
                },
                supportingText = {
                    val v = cur.trim()
                    when {
                        v.isEmpty() -> Text("留空保存 = 清除已保存的 Key",
                            fontSize = 13.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
                        !v.startsWith("sk-") -> Text("⚠️ DashScope Key 通常以 sk- 开头，请核对是否粘贴完整",
                            fontSize = 13.sp, color = MaterialTheme.colorScheme.error)
                        else -> Text("长度 ${v.length} 字符",
                            fontSize = 13.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
                    }
                },
                modifier = Modifier.fillMaxWidth()
            )
            Spacer(Modifier.height(10.dp))
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(10.dp)
            ) {
                OutlinedButton(
                    onClick = {
                        val t = clipboard.getText()?.toString()?.trim()
                        if (t.isNullOrEmpty()) vm.toast("剪贴板为空") else cur = t
                    },
                    modifier = Modifier.weight(1f).height(48.dp)
                ) { Text("📋 粘贴", fontSize = 14.sp) }
                OutlinedButton(
                    onClick = { edit = false },
                    modifier = Modifier.weight(1f).height(48.dp)
                ) { Text("取消", fontSize = 14.sp) }
                Button(
                    onClick = {
                        vm.saveApiKey(ctx, cur.trim())
                        vm.toast("已保存 API Key")
                        edit = false
                    },
                    modifier = Modifier.weight(1f).height(48.dp)
                ) { Text("保存", fontSize = 14.sp) }
            }
        } else {
            // 展示态: 只读掩码 + 配置状态 (不可编辑, 杜绝误触污染)
            val configured = apiKey.isNotBlank()
            Surface(
                modifier = Modifier.fillMaxWidth(),
                shape = RoundedCornerShape(10.dp),
                color = MaterialTheme.colorScheme.surfaceContainerLowest,
                border = androidx.compose.foundation.BorderStroke(
                    1.dp,
                    if (configured) MaterialTheme.colorScheme.outlineVariant
                    else MaterialTheme.colorScheme.error
                )
            ) {
                Column(Modifier.padding(10.dp)) {
                    Text(
                        if (configured) "已配置" else "未配置",
                        fontSize = 13.sp, fontWeight = FontWeight.W600,
                        color = if (configured) MaterialTheme.colorScheme.onSurfaceVariant
                        else MaterialTheme.colorScheme.error
                    )
                    Spacer(Modifier.height(2.dp))
                    Text(
                        if (configured) maskKey(apiKey) else "尚未填写，云端 AI 功能将不可用",
                        fontSize = 13.sp,
                        fontFamily = androidx.compose.ui.text.font.FontFamily.Monospace,
                        color = MaterialTheme.colorScheme.onSurface
                    )
                }
            }
            Spacer(Modifier.height(10.dp))
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(10.dp)
            ) {
                Button(
                    onClick = { edit = true },
                    modifier = Modifier.weight(1f).height(48.dp)
                ) { Text(if (configured) "✏️ 修改" else "填写 Key", fontSize = 14.sp) }
                OutlinedButton(
                    onClick = {
                        val t = clipboard.getText()?.toString()?.trim()
                        if (t.isNullOrEmpty()) {
                            vm.toast("剪贴板为空")
                        } else {
                            vm.saveApiKey(ctx, t)
                            vm.toast(if (t.startsWith("sk-")) "已从剪贴板保存" else "已保存（⚠️ Key 通常以 sk- 开头）")
                        }
                    },
                    modifier = Modifier.weight(1f).height(48.dp)
                ) { Text("📋 粘贴保存", fontSize = 14.sp) }
            }
        }
    }
}

@Composable
internal fun SystemPromptCard(ctx: Context, vm: BadgeViewModel, systemPrompt: String) {
    CardItem(Icons.Outlined.SmartButton, "模型人设提示词 System Prompt") {
        var cur by remember { mutableStateOf(systemPrompt) }
        LaunchedEffect(systemPrompt) { cur = systemPrompt }
        OutlinedTextField(
            value = cur,
            onValueChange = { cur = it.take(1000) },
            label = { Text("System Prompt（AI人设，≤1000字）", fontSize = 13.sp) },
            modifier = Modifier.fillMaxWidth().height(120.dp)
        )
        Spacer(Modifier.height(10.dp))
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(10.dp)
        ) {
            OutlinedButton(
                onClick = { cur = CloudDefaults.SYSTEM_PROMPT },
                modifier = Modifier.weight(1f).height(48.dp)
            ) { Text("恢复默认", fontSize = 14.sp) }
            Button(
                onClick = { vm.saveSystemPrompt(ctx, cur); vm.toast("已保存人设") },
                modifier = Modifier.weight(1f).height(48.dp)
            ) { Text("保存", fontSize = 14.sp) }
        }
    }
}

@Composable
internal fun TtsVoiceCard(ctx: Context, vm: BadgeViewModel, ttsVoice: String) {
    CardItem(Icons.Outlined.SpeakerPhone, "TTS 音色 CosyVoice Voice") {
        val voices = remember { listOf(
            "longanhuan_v3" to "龙安欢（欢脱元气女，推荐）",
            "longhuhu_v3" to "龙呼呼（天真女童）",
            "longling_v3" to "龙铃（稚气少女）",
            "longanyang" to "龙安洋（阳光男声）",
            "longpaopao_v3" to "龙泡泡（飞天泡泡音）"
        ) }
        Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
            voices.forEach { (code, label) ->
                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    modifier = Modifier
                        .fillMaxWidth()
                        .clickable { vm.saveTtsVoice(ctx, code) }
                        .padding(vertical = 4.dp)
                ) {
                    androidx.compose.material3.RadioButton(
                        selected = (code == ttsVoice),
                        onClick = { vm.saveTtsVoice(ctx, code) }
                    )
                    Spacer(Modifier.width(8.dp))
                    Text(label, fontSize = 14.sp)
                }
            }
        }
    }
}

private fun maskKey(k: String): String = when {
    k.length <= 10 -> "••••••••"
    else -> "${k.take(4)}…${k.takeLast(4)}"
}
