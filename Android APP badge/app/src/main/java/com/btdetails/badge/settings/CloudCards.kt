package com.btdetails.badge.settings

import android.content.Context
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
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
import androidx.compose.material.icons.outlined.Delete
import androidx.compose.material.icons.outlined.Edit
import androidx.compose.material.icons.outlined.SmartButton
import androidx.compose.material.icons.outlined.SpeakerPhone
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Button
import androidx.compose.material3.Checkbox
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.RadioButton
import androidx.compose.material3.Surface
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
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
import com.btdetails.badge.AudioClipInfo
import com.btdetails.badge.AudioClipResult
import com.btdetails.badge.AudioClipTranscoder
import com.btdetails.badge.BadgeViewModel
import com.btdetails.badge.PcmPreviewPlayer
import com.btdetails.badge.cloud.ClonedVoice
import com.btdetails.badge.cloud.CloudDefaults
import com.btdetails.badge.cloud.VoiceCloneApi
import com.btdetails.badge.ui.components.CardItem
import java.util.Locale
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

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

/** 官方音色（与复刻音色分组展示） */
private val OFFICIAL_VOICES = listOf(
    "longanhuan_v3" to "龙安欢（欢脱元气女，推荐）",
    "longhuhu_v3" to "龙呼呼（天真女童）",
    "longling_v3" to "龙铃（稚气少女）",
    "longanyang" to "龙安洋（阳光男声）",
    "longpaopao_v3" to "龙泡泡（飞天泡泡音）",
)

private const val PREVIEW_TEXT = "你好，我是你的专属声音，很高兴认识你。"

@Composable
internal fun TtsVoiceCard(ctx: Context, vm: BadgeViewModel, ttsVoice: String) {
    CardItem(
        Icons.Outlined.SpeakerPhone,
        "TTS 音色 CosyVoice Voice",
        desc = "可复刻自己的声音，也可继续使用官方音色"
    ) {
        val apiKey by vm.apiKey.collectAsState()
        val cloned by vm.clonedVoices.collectAsState()
        val scope = rememberCoroutineScope()

        var authorized by remember { mutableStateOf(false) }
        var clip by remember { mutableStateOf<AudioClipInfo?>(null) }
        var clipError by remember { mutableStateOf<String?>(null) }
        var busy by remember { mutableStateOf(false) }
        var busyText by remember { mutableStateOf("") }
        var pending by remember { mutableStateOf<ClonedVoice?>(null) }
        var renameTarget by remember { mutableStateOf<ClonedVoice?>(null) }
        var deleteTarget by remember { mutableStateOf<ClonedVoice?>(null) }

        val picker = rememberLauncherForActivityResult(ActivityResultContracts.OpenDocument()) { uri ->
            if (uri == null) return@rememberLauncherForActivityResult
            clip = null
            clipError = null
            busy = true
            busyText = "正在解码音频…"
            scope.launch {
                val r = withContext(Dispatchers.IO) {
                    AudioClipTranscoder.decodeTo16kWav(ctx, uri)
                }
                busy = false
                when (r) {
                    is AudioClipResult.Ok -> clip = r.info
                    is AudioClipResult.Fail -> clipError = r.reason
                }
            }
        }

        fun playVoice(v: ClonedVoice) {
            if (apiKey.isBlank()) {
                vm.toast("未设置 DashScope API Key，请先配置")
                return
            }
            busy = true
            busyText = "正在生成试听…"
            scope.launch {
                val r = vm.cloudPipeline.synthesizePreview(apiKey, v.id, PREVIEW_TEXT)
                busy = false
                r.onSuccess { pcm ->
                    if (!PcmPreviewPlayer.play(pcm)) vm.toast("试听播放失败")
                }.onFailure { vm.toast("试听合成失败：${it.message}") }
            }
        }

        fun startClone() {
            val info = clip ?: return
            if (apiKey.isBlank()) {
                vm.toast("未设置 DashScope API Key，请先配置")
                return
            }
            busy = true
            busyText = "正在创建音色（约 2~3 秒）…"
            scope.launch {
                VoiceCloneApi.createVoice(apiKey, info.wav)
                    .onSuccess { id ->
                        val v = ClonedVoice(id, "我的音色 ${cloned.size + 1}", System.currentTimeMillis())
                        pending = v
                        playVoice(v)
                    }
                    .onFailure {
                        busy = false
                        vm.toast("复刻失败：${it.message}")
                    }
            }
        }

        fun confirmPending() {
            val v = pending ?: return
            vm.saveClonedVoices(ctx, cloned + v)
            vm.saveTtsVoice(ctx, v.id)
            pending = null
            clip = null
            vm.toast("已启用「${v.name}」")
        }

        fun discardPending() {
            val v = pending ?: return
            pending = null
            clip = null
            PcmPreviewPlayer.stop()
            if (apiKey.isNotBlank()) scope.launch { VoiceCloneApi.deleteVoice(apiKey, v.id) }
            vm.toast("已丢弃该音色")
        }

        fun deleteVoice(v: ClonedVoice) {
            vm.saveClonedVoices(ctx, cloned.filterNot { it.id == v.id })
            if (ttsVoice == v.id) {
                vm.saveTtsVoice(ctx, CloudDefaults.TTS_VOICE)
                vm.toast("已删除「${v.name}」，并切回默认音色")
            } else {
                vm.toast("已删除「${v.name}」")
            }
            if (apiKey.isNotBlank()) scope.launch { VoiceCloneApi.deleteVoice(apiKey, v.id) }
        }

        Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
            Text(
                "官方音色",
                fontSize = 13.sp,
                fontWeight = FontWeight.W600,
                color = MaterialTheme.colorScheme.onSurfaceVariant
            )
            OFFICIAL_VOICES.forEach { (code, label) ->
                VoiceRow(label, code == ttsVoice) { vm.saveTtsVoice(ctx, code) }
            }

            Spacer(Modifier.height(6.dp))
            Text(
                "我的复刻音色",
                fontSize = 13.sp,
                fontWeight = FontWeight.W600,
                color = MaterialTheme.colorScheme.onSurfaceVariant
            )
            if (cloned.isEmpty()) {
                Text(
                    "还没有复刻音色",
                    fontSize = 13.sp,
                    color = MaterialTheme.colorScheme.onSurfaceVariant
                )
            } else {
                cloned.forEach { v ->
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        modifier = Modifier.fillMaxWidth()
                    ) {
                        RadioButton(
                            selected = ttsVoice == v.id,
                            onClick = { vm.saveTtsVoice(ctx, v.id) }
                        )
                        Spacer(Modifier.width(4.dp))
                        Text(v.name, fontSize = 14.sp, modifier = Modifier.weight(1f))
                        IconButton(onClick = { renameTarget = v }) {
                            Icon(
                                Icons.Outlined.Edit,
                                contentDescription = "重命名",
                                modifier = Modifier.width(20.dp)
                            )
                        }
                        IconButton(onClick = { deleteTarget = v }) {
                            Icon(
                                Icons.Outlined.Delete,
                                contentDescription = "删除",
                                modifier = Modifier.width(20.dp)
                            )
                        }
                    }
                }
            }

            Spacer(Modifier.height(6.dp))

            if (pending == null) {
                Text(
                    "复刻我的声音",
                    fontSize = 13.sp,
                    fontWeight = FontWeight.W600,
                    color = MaterialTheme.colorScheme.onSurfaceVariant
                )
                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    modifier = Modifier.fillMaxWidth()
                ) {
                    Checkbox(checked = authorized, onCheckedChange = { authorized = it })
                    Text(
                        "我确认这是我本人声音或已获得授权",
                        fontSize = 13.sp,
                        modifier = Modifier.weight(1f)
                    )
                }
                OutlinedButton(
                    onClick = { picker.launch(arrayOf("audio/*")) },
                    enabled = authorized && !busy,
                    modifier = Modifier.fillMaxWidth().height(48.dp)
                ) { Text("选择音频文件（wav / mp3 / m4a…）", fontSize = 14.sp) }

                clipError?.let {
                    Text(it, fontSize = 13.sp, color = MaterialTheme.colorScheme.error)
                }
                clip?.let { info ->
                    Surface(
                        shape = RoundedCornerShape(10.dp),
                        color = MaterialTheme.colorScheme.surfaceContainerLowest,
                        modifier = Modifier.fillMaxWidth()
                    ) {
                        Column(
                            Modifier.padding(10.dp),
                            verticalArrangement = Arrangement.spacedBy(6.dp)
                        ) {
                            Text(
                                "已选择：${info.fileName}\n" +
                                    "${fmtRate(info.sampleRate)} · " +
                                    "${info.channels} 声道 · ${fmtDuration(info.durationMs)}",
                                fontSize = 13.sp
                            )
                            info.warnings.forEach { w ->
                                Text("⚠️ $w", fontSize = 13.sp, color = MaterialTheme.colorScheme.tertiary)
                            }
                            Button(
                                onClick = { startClone() },
                                enabled = !busy,
                                modifier = Modifier.fillMaxWidth().height(48.dp)
                            ) { Text("开始复刻", fontSize = 14.sp) }
                        }
                    }
                }
                if (busy) BusyRow(busyText)
            } else {
                val v = pending!!
                Surface(
                    shape = RoundedCornerShape(10.dp),
                    color = MaterialTheme.colorScheme.secondaryContainer,
                    modifier = Modifier.fillMaxWidth()
                ) {
                    Column(
                        Modifier.padding(12.dp),
                        verticalArrangement = Arrangement.spacedBy(8.dp)
                    ) {
                        Text("音色已创建：${v.name}", fontSize = 14.sp, fontWeight = FontWeight.W600)
                        Text(
                            "请先试听，确认满意后再启用；不满意可丢弃（会同时删除云端音色）。",
                            fontSize = 13.sp
                        )
                        if (busy) BusyRow(busyText)
                        Row(
                            horizontalArrangement = Arrangement.spacedBy(8.dp),
                            modifier = Modifier.fillMaxWidth()
                        ) {
                            OutlinedButton(
                                onClick = { playVoice(v) },
                                enabled = !busy,
                                modifier = Modifier.weight(1f)
                            ) { Text("🔊 重新试听", fontSize = 13.sp) }
                            Button(
                                onClick = { confirmPending() },
                                enabled = !busy,
                                modifier = Modifier.weight(1f)
                            ) { Text("使用这个音色", fontSize = 13.sp) }
                        }
                        TextButton(
                            onClick = { discardPending() },
                            enabled = !busy,
                            modifier = Modifier.fillMaxWidth()
                        ) { Text("丢弃", fontSize = 13.sp) }
                    }
                }
            }
        }

        renameTarget?.let { target ->
            var name by remember(target.id) { mutableStateOf(target.name) }
            AlertDialog(
                onDismissRequest = { renameTarget = null },
                title = { Text("重命名音色") },
                text = {
                    OutlinedTextField(
                        value = name,
                        onValueChange = { name = it.take(20) },
                        singleLine = true,
                        label = { Text("名称（≤20 字）", fontSize = 13.sp) }
                    )
                },
                confirmButton = {
                    TextButton(onClick = {
                        val n = name.trim()
                        if (n.isNotEmpty()) {
                            vm.saveClonedVoices(
                                ctx,
                                cloned.map { if (it.id == target.id) it.copy(name = n) else it }
                            )
                            vm.toast("已重命名")
                        }
                        renameTarget = null
                    }) { Text("保存") }
                },
                dismissButton = {
                    TextButton(onClick = { renameTarget = null }) { Text("取消") }
                }
            )
        }

        deleteTarget?.let { target ->
            AlertDialog(
                onDismissRequest = { deleteTarget = null },
                title = { Text("删除音色") },
                text = {
                    Text(
                        "确定删除「${target.name}」？云端音色也会一并删除，删除后不可恢复。",
                        fontSize = 14.sp
                    )
                },
                confirmButton = {
                    TextButton(onClick = {
                        deleteVoice(target)
                        deleteTarget = null
                    }) { Text("删除") }
                },
                dismissButton = {
                    TextButton(onClick = { deleteTarget = null }) { Text("取消") }
                }
            )
        }
    }
}

@Composable
private fun VoiceRow(label: String, selected: Boolean, onSelect: () -> Unit) {
    Row(
        verticalAlignment = Alignment.CenterVertically,
        modifier = Modifier
            .fillMaxWidth()
            .clickable(onClick = onSelect)
    ) {
        RadioButton(selected = selected, onClick = onSelect)
        Spacer(Modifier.width(8.dp))
        Text(label, fontSize = 14.sp)
    }
}

@Composable
private fun BusyRow(text: String) {
    Row(
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(8.dp)
    ) {
        CircularProgressIndicator(
            modifier = Modifier.width(18.dp).height(18.dp),
            strokeWidth = 2.dp
        )
        Text(text, fontSize = 13.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
    }
}

private fun fmtRate(rate: Int): String = String.format(Locale.US, "%,d Hz", rate)

private fun fmtDuration(ms: Long): String = String.format(Locale.US, "%.1f 秒", ms / 1000.0)

private fun maskKey(k: String): String = when {
    k.length <= 10 -> "••••••••"
    else -> "${k.take(4)}…${k.takeLast(4)}"
}
