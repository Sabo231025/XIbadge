package com.btdetails.badge

import androidx.compose.foundation.background
import androidx.compose.foundation.interaction.MutableInteractionSource
import androidx.compose.foundation.interaction.PressInteraction
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.lazy.rememberLazyListState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.outlined.Chat
import androidx.compose.material.icons.outlined.Mic
import androidx.compose.material.icons.outlined.SmartToy
import androidx.compose.material.icons.outlined.Stop
import androidx.compose.material.icons.outlined.TextFields
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Button
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.ElevatedButton
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateListOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.setValue
import androidx.lifecycle.viewModelScope
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.btdetails.badge.cloud.CloudAiEvent
import com.btdetails.badge.cloud.CloudDefaults
import com.btdetails.badge.permissions.PermissionManager
import com.btdetails.badge.ui.components.PttButton
import com.btdetails.badge.ui.theme.extendedColors
import com.btdetails.badge.ui.theme.pageContentPadding
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.collect
import kotlinx.coroutines.flow.collectLatest
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.io.ByteArrayOutputStream
import java.util.Locale
import java.util.concurrent.atomic.AtomicLong

@Composable
fun VoicePageScreen(
    vm: BadgeViewModel,
    modifier: Modifier = Modifier
) {
    val ctx = LocalContext.current
    val ble by vm.bleService.collectAsState()
    val bleState by (ble?.state ?: remember { MutableStateFlow(BleState.Idle) }).collectAsState()
    val enableCloud by vm.enableCloud.collectAsState()
    val apiKey by vm.apiKey.collectAsState()
    val systemPrompt by vm.systemPrompt.collectAsState()
    val ttsVoice by vm.ttsVoice.collectAsState()

    val logs = remember { mutableStateListOf<ChatLog>() }
    val scroll = rememberLazyListState()
    LaunchedEffect(Unit) {
        logs.add(ChatLog.Sys(nextChatLogId(), "提示：按住大麦克风按钮说话，松开结束；或点击文本按钮输入文字让吧唧朗读。"))
    }

    var isPtt by remember { mutableStateOf(false) }
    val rawPcm = remember { ByteArrayOutputStream() }
    /** TTS 重采样器按输入采样率缓存(跨 chunk 保留插值状态, 每次 AI 会话应 reset) */
    val ttsResamplers = remember { mutableMapOf<Int, PcmStreamResampler>() }
    /**
     * PTT 按下前的 `voiceManager.onPcmRecorded`（BleService.startPtt 安装的下行转发回调）。
     * 松手/取消时恢复它而不是直接置 null：回调属于 VoiceManager，页面只是临时包装，
     * 置 null 会让"录音 PCM 直传设备"这条默认链路在后续被其他模块使用时消失。
     */
    var savedPcmCb by remember { mutableStateOf<((ByteArray) -> Unit)?>(null) }
    var asrText by remember { mutableStateOf<String?>(null) }
    var llmText by remember { mutableStateOf("") }
    var stageHint by remember { mutableStateOf<String?>(null) }
    var textDialog by remember { mutableStateOf(false) }
    /** 本轮用户消息是否已上屏: 用于在 ASR 出结果时先插用户气泡, 避免 AllDone 时才插导致"先 Bot 后 User" */
    var userLoggedThisTurn by remember { mutableStateOf(false) }

    LaunchedEffect(vm, ble) {
        vm.cloudPipeline.events.collectLatest { ev ->
            when (ev) {
                CloudAiEvent.AsrStarted -> stageHint = "🎙️ 识别中…"
                is CloudAiEvent.AsrResult -> {
                    if (ev.final) {
                        asrText = ev.text
                        stageHint = "已识别：${ev.text}"
                        // 在 LLM 出结果之前先把用户消息入列, 保证聊天时间轴是 User → Bot
                        if (!userLoggedThisTurn) {
                            logs.add(ChatLog.User(nextChatLogId(), ev.text))
                            userLoggedThisTurn = true
                        }
                    }
                }
                is CloudAiEvent.AsrFailed -> {
                    stageHint = "识别失败：${ev.reason}"
                    logs.add(ChatLog.Sys(nextChatLogId(), "❌ ASR ${ev.reason}"))
                }
                CloudAiEvent.LlmThinking -> stageHint = "🤔 思考中…"
                is CloudAiEvent.LlmDelta -> llmText += ev.deltaText
                is CloudAiEvent.LlmFinished -> {
                    logs.add(ChatLog.Bot(nextChatLogId(), llmText))
                    stageHint = null
                }
                is CloudAiEvent.LlmFailed -> {
                    logs.add(ChatLog.Sys(nextChatLogId(), "❌ 模型失败：${ev.reason}"))
                    stageHint = null; llmText = ""
                }
                CloudAiEvent.TtsStarted -> stageHint = "🔊 播放中…"
                is CloudAiEvent.TtsPcmChunk -> {
                    // 设备扬声器固定 44.1k 立体声: TTS 输出(24k 单声道)必须先重采样,
                    // 否则按 44.1k 播放变调约 1.84 倍。PcmStreamResampler 输出恒为
                    // 4 字节倍数, 同时满足固件下行重组的对齐要求。
                    // 重采样逐 chunk 的线性插值 + copyOf 放到 Default 线程, 避免长回复时主线程抖动。
                    withContext(Dispatchers.Default) {
                        val pcm = if (ev.channels == 1) {
                            ttsResamplers.getOrPut(ev.sampleRate) { PcmStreamResampler(ev.sampleRate) }
                                .monoToStereo(ev.pcm)
                        } else ev.pcm
                        ble?.sendVoicePcm(pcm)
                    }
                }
                CloudAiEvent.TtsFinished -> stageHint = null
                is CloudAiEvent.TtsFailed -> {
                    logs.add(ChatLog.Sys(nextChatLogId(), "❌ TTS 失败：${ev.reason}"))
                    stageHint = null
                    // 本轮 LLM 文本已入列, 但 TTS 失败时不会有 AllDone 收尾;
                    // 不清空会让下一轮的 delta 追加到上一轮, 气泡出现重复文本。
                    llmText = ""
                }
                is CloudAiEvent.AllDone -> {
                    // 语音路径已在 AsrResult 入列、文本路径在点击时入列; 只在尚未入列时兜底补一条
                    if (!userLoggedThisTurn) logs.add(ChatLog.User(nextChatLogId(), ev.userText))
                    userLoggedThisTurn = false
                    asrText = null; llmText = ""
                    stageHint = "✅ 完成（${String.format(Locale.US, "%.1fs", ev.totalMs/1000.0)}s）"
                }
                is CloudAiEvent.AllFailed -> {
                    logs.add(ChatLog.Sys(nextChatLogId(), "❌ 失败(${ev.stage})：${ev.reason}"))
                    asrText = null; llmText = ""; stageHint = null
                }
            }
            if (logs.isNotEmpty()) {
                runCatching { scroll.animateScrollToItem(logs.size - 1) }
            }
        }
    }

    // P3-04: Service 60s 上限自动停录时, 同步结束页面录音态并提示
    LaunchedEffect(ble) {
        ble?.pttAutoStop?.collect {
            isPtt = false
            logs.add(ChatLog.Sys(nextChatLogId(), "⏱ 已达单次最长 60 秒，录音已自动结束"))
        }
    }

    if (textDialog) {
        var input by remember { mutableStateOf("") }
        AlertDialog(
            onDismissRequest = { textDialog = false },
            title = { Text("文本朗读 → 吧唧播放") },
            text = {
                OutlinedTextField(
                    value = input,
                    onValueChange = { input = it.take(500) },
                    label = { Text("输入要朗读的文字，支持中英混读") },
                    modifier = Modifier.fillMaxWidth().height(180.dp)
                )
            },
            confirmButton = {
                TextButton(onClick = {
                    if (input.isBlank()) return@TextButton
                    // P3-05: 文本朗读最终是把 TTS PCM 推给设备, 未连接时会静默丢包,
                    // 因此入口先拦一下, 给出明确提示而不是"AI 在思考但没声音"。
                    if (bleState !is BleState.Connected) {
                        vm.toast("请先连接吧唧设备")
                        return@TextButton
                    }
                    textDialog = false
                    logs.add(ChatLog.User(nextChatLogId(), "【文本】$input"))
                    userLoggedThisTurn = true   // 已入列, AllDone 不再重复添加
                    runOnceCloud(apiKey, vm, userText = input, systemPrompt = systemPrompt, ttsVoice = ttsVoice)
                }) { Text("朗读") }
            },
            dismissButton = {
                TextButton(onClick = { textDialog = false }) { Text("取消") }
            }
        )
    }

    val extended = extendedColors()
    Column(modifier.padding(pageContentPadding())) {
        Card(
            colors = CardDefaults.cardColors(
                containerColor = if (enableCloud) MaterialTheme.colorScheme.primaryContainer
                                 else MaterialTheme.colorScheme.tertiaryContainer),
            shape = RoundedCornerShape(12.dp),
            modifier = Modifier.fillMaxWidth()
        ) {
            Row(verticalAlignment = Alignment.CenterVertically,
                modifier = Modifier.padding(10.dp)) {
                Icon(
                    if (enableCloud) Icons.Outlined.SmartToy else Icons.Outlined.Mic,
                    contentDescription = null,
                    tint = if (enableCloud) MaterialTheme.colorScheme.onPrimaryContainer
                           else MaterialTheme.colorScheme.onTertiaryContainer,
                    modifier = Modifier.size(22.dp)
                )
                Spacer(Modifier.width(8.dp))
                Column(Modifier.weight(1f)) {
                    Text(
                        if (enableCloud) "AI模式：ASR→千问→CosyVoice（流式推吧唧扬声器）"
                        else "对讲模式：PTT 将 PCM 下传到吧唧扬声器（直通，无云端处理）",
                        fontWeight = FontWeight.W500, fontSize = 13.sp,
                        color = MaterialTheme.colorScheme.onSurface,
                    )
                    stageHint?.let {
                        Text(it, fontSize = 12.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
                    }
                }
            }
        }

        Spacer(Modifier.height(10.dp))
        Card(shape = RoundedCornerShape(12.dp), modifier = Modifier.fillMaxWidth().weight(1f)) {
            LazyColumn(
                state = scroll,
                modifier = Modifier.fillMaxSize().padding(10.dp),
                verticalArrangement = Arrangement.spacedBy(6.dp)
            ) {
                items(logs, key = { it.id }) { l ->
                    when (l) {
                        is ChatLog.Sys -> Row(Modifier.fillMaxWidth().animateItem(),
                            horizontalArrangement = Arrangement.Center) {
                            Text(l.text, fontSize = 13.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
                        }
                        is ChatLog.User -> Row(Modifier.fillMaxWidth().animateItem(),
                            horizontalArrangement = Arrangement.End) {
                            Card(
                                shape = RoundedCornerShape(14.dp),
                                colors = CardDefaults.cardColors(MaterialTheme.colorScheme.primary)) {
                                Text(l.text, Modifier.padding(10.dp),
                                    color = MaterialTheme.colorScheme.onPrimary, fontSize = 13.sp)
                            }
                        }
                        is ChatLog.Bot -> Row(Modifier.fillMaxWidth().animateItem()) {
                            Card(
                                shape = RoundedCornerShape(14.dp),
                                colors = CardDefaults.cardColors(MaterialTheme.colorScheme.surfaceVariant)) {
                                Row(verticalAlignment = Alignment.CenterVertically,
                                    modifier = Modifier.padding(10.dp)) {
                                    Icon(Icons.Outlined.SmartToy, contentDescription = null,
                                        tint = extended.success, modifier = Modifier.size(16.dp))
                                    Spacer(Modifier.width(4.dp))
                                    Text(l.text, color = MaterialTheme.colorScheme.onSurface, fontSize = 13.sp)
                                }
                            }
                        }
                    }
                }
            }
        }

        Spacer(Modifier.height(10.dp))

        Row(Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(10.dp)) {
            // 文本朗读
            FilledTonalButton(
                onClick = { textDialog = true },
                modifier = Modifier
                    .height(64.dp)
                    .width(80.dp),
                shape = RoundedCornerShape(16.dp)
            ) {
                Column(horizontalAlignment = Alignment.CenterHorizontally) {
                    Icon(Icons.Outlined.TextFields, contentDescription = null, modifier = Modifier.size(20.dp))
                    Spacer(Modifier.height(2.dp))
                    Text("文本", fontSize = 13.sp)
                }
            }

            // PTT 大按钮（按下录音，松开结束）—— 单一 collect 状态机。
            // P2.5 修复: ① 原实现 Press 分支内嵌套 collect Release 会永久阻塞外层,
            // 第二次按下无响应; ② LaunchedEffect key 含 bleState(RSSI 每 4s 变化)
            // 会在按住期间重启协程丢失 Release → 录音卡死。现改为:
            // key 只留 pttInteraction, 状态经 rememberUpdatedState 读取; 用
            // press 引用匹配 Press/Release/Cancel, 天然支持多点触控与取消语义。
            Box(Modifier.weight(1f), contentAlignment = Alignment.Center) {
                val pttInteraction = remember { MutableInteractionSource() }
                val curBleState by rememberUpdatedState(bleState)
                val curEnableCloud by rememberUpdatedState(enableCloud)
                val curApiKey by rememberUpdatedState(apiKey)
                val curBle by rememberUpdatedState(ble)
                // LaunchedEffect(pttInteraction) 只创建一次，直接用组合期捕获值会永远用第一次进入页面时的配置
                val curSystemPrompt by rememberUpdatedState(systemPrompt)
                val curTtsVoice by rememberUpdatedState(ttsVoice)
                LaunchedEffect(pttInteraction) {
                    var press: PressInteraction.Press? = null
                    pttInteraction.interactions.collect { inter ->
                        when (inter) {
                            is PressInteraction.Press -> {
                                if (press != null) return@collect   // 忽略重复按下
                                if (!PermissionManager.hasMicPermission(ctx)) {
                                    vm.toast("请先授予录音权限（前往设置页）")
                                    return@collect
                                }
                                if (curBleState !is BleState.Connected) {
                                    vm.toast("请先在图片页连接吧唧设备")
                                    return@collect
                                }
                                press = inter
                                isPtt = true
                                userLoggedThisTurn = false   // 新一轮语音, 用户气泡等 ASR 结果出来再插
                                if (curEnableCloud) {
                                    synchronized(rawPcm) { rawPcm.reset() }   // 与录音回调并发, 必须锁内
                                }
                                curBle?.startPtt()
                                if (curBle != null) {
                                    val b = curBle!!
                                    // startPtt 会先安装默认的下行转发回调, 这里把它存档,
                                    // 松手/取消时原样恢复(无论云端模式与否)
                                    val origCb = b.voiceManager.onPcmRecorded
                                    savedPcmCb = origCb
                                    if (curEnableCloud) {
                                        b.voiceManager.onPcmRecorded = { pcm ->
                                            origCb?.invoke(pcm)
                                            val mono = AudioUtils.downsampleTo16kMono(pcm)
                                            synchronized(rawPcm) {
                                                // 防 OOM：超过上限时丢弃后续数据并截断
                                                if (rawPcm.size() < MAX_RAW_PCM_BYTES) {
                                                    val remaining = MAX_RAW_PCM_BYTES - rawPcm.size()
                                                    val toWrite = mono.size.coerceAtMost(remaining)
                                                    rawPcm.write(mono, 0, toWrite)
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                            is PressInteraction.Release -> {
                                if (inter.press == press) {
                                    press = null
                                    isPtt = false
                                    curBle?.stopPtt()
                                    curBle?.voiceManager?.onPcmRecorded = savedPcmCb
                                    savedPcmCb = null
                                    if (curEnableCloud) {
                                        val audio = synchronized(rawPcm) { rawPcm.toByteArray() }
                                        if (audio.size >= MIN_PTT_AUDIO_BYTES && curApiKey.isNotBlank()) {
                                            launch {
                                                runOnceCloud(
                                                    apiKey = curApiKey, vm = vm,
                                                    audioPcm = audio,
                                                    systemPrompt = curSystemPrompt,
                                                    ttsVoice = curTtsVoice
                                                )
                                            }
                                        } else if (audio.size < MIN_PTT_AUDIO_BYTES) {
                                            logs.add(ChatLog.Sys(nextChatLogId(), "录音过短，请按住讲话超过 500ms"))
                                        } else {
                                            logs.add(ChatLog.Sys(nextChatLogId(), "未配置 API Key，前往设置页粘贴 DashScope Key"))
                                        }
                                    }
                                }
                            }
                            is PressInteraction.Cancel -> {
                                // 手势被系统打断(滚动接管/窗口失焦): 仅停止录音, 不触发识别
                                if (inter.press == press) {
                                    press = null
                                    isPtt = false
                                    curBle?.stopPtt()
                                    curBle?.voiceManager?.onPcmRecorded = savedPcmCb
                                    savedPcmCb = null
                                }
                            }
                            else -> {}
                        }
                    }
                }
                if (isPtt) {
                    // 旧版外圈背景已被 PttButton 内部脉冲取代, 保留 Box 占位避免视觉跳变
                }
                PttButton(
                    isPtt = isPtt,
                    interactionSource = pttInteraction,
                    onClick = {},
                )
            }
            Column(horizontalAlignment = Alignment.CenterHorizontally, modifier = Modifier.width(80.dp)) {
                Text(
                    if (bleState is BleState.Connected) "BLE:已连接" else "BLE:未连",
                    fontSize = 13.sp,
                    color = if (bleState is BleState.Connected) extended.success
                           else MaterialTheme.colorScheme.error
                )
                Spacer(Modifier.height(4.dp))
                Text(
                    if (enableCloud) "云端AI开" else "对讲模式",
                    fontSize = 13.sp, color = MaterialTheme.colorScheme.onSurfaceVariant
                )
            }
        }
    }
}

private fun runOnceCloud(
    apiKey: String,
    vm: BadgeViewModel,
    userText: String? = null,
    audioPcm: ByteArray? = null,
    systemPrompt: String = CloudDefaults.SYSTEM_PROMPT,
    ttsVoice: String = CloudDefaults.TTS_VOICE,
) {
    if (apiKey.isBlank()) {
        vm.toast("未设置通义 DashScope API Key，前往设置页配置")
        return
    }
    vm.toast("🧠 开始AI处理…")
    // 使用 viewModelScope 确保 Activity 销毁时自动取消，避免内存泄漏
    // 事件由 VoicePageScreen 内 LaunchedEffect(events) 统一收集分发
    vm.viewModelScope.launch(Dispatchers.IO) {
        vm.cloudPipeline.runOnce(
            apiKey = apiKey,
            userText = userText,
            audioPcm = audioPcm,
            audioSampleRate = 16000,
            audioChannels = 1,
            systemPrompt = systemPrompt,
            ttsVoice = ttsVoice
        ).collect { /* No-op: events already dispatched via SharedFlow */ }
    }
}

/** 44.1k 立体声 16-bit → 16k 单声道 16-bit 降采样已迁移至 AudioUtils */

sealed interface ChatLog {
    val id: Long
    data class Sys(override val id: Long, val text: String) : ChatLog
    data class User(override val id: Long, val text: String) : ChatLog
    data class Bot(override val id: Long, val text: String) : ChatLog
}

/** 单调递增的会话日志 id 生成器, 用于 LazyColumn item key 防抖动 */
private val chatLogIdSeq = AtomicLong(0L)
fun nextChatLogId(): Long = chatLogIdSeq.incrementAndGet()

/** 录音缓冲上限（10MB），防长按录音导致 OOM */
private const val MAX_RAW_PCM_BYTES = 10 * 1024 * 1024

/** 最短有效录音：500ms @16k 单声道 16bit = 16,000 字节，与"按住超过 500ms"文案一致 */
private const val MIN_PTT_AUDIO_BYTES = 16_000
