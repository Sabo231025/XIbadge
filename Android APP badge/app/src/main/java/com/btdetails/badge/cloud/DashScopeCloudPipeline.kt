package com.btdetails.badge.cloud

import com.btdetails.badge.AudioUtils
import com.btdetails.badge.CloudError
import com.btdetails.badge.DiagLog
import com.btdetails.badge.redactForLog
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.channels.awaitClose
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.SharedFlow
import kotlinx.coroutines.flow.asSharedFlow
import kotlinx.coroutines.flow.callbackFlow
import kotlinx.coroutines.flow.flow
import kotlinx.coroutines.flow.flowOn
import kotlinx.coroutines.launch
import kotlinx.coroutines.suspendCancellableCoroutine
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withContext
import kotlinx.serialization.ExperimentalSerializationApi
import kotlinx.serialization.Serializable
import kotlinx.serialization.encodeToString
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.addJsonObject
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.jsonArray
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.put
import kotlinx.serialization.json.putJsonArray
import kotlinx.serialization.json.putJsonObject
import okhttp3.Call
import okhttp3.Callback
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.OkHttpClient
import okhttp3.Request
import okhttp3.RequestBody.Companion.toRequestBody
import okhttp3.Response
import okhttp3.WebSocket
import okhttp3.WebSocketListener
import okio.ByteString
import java.io.IOException
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import kotlin.coroutines.resume
import kotlin.coroutines.resumeWithException

/**
 * 通义 DashScope 云端 AI 管线：ASR(Paraformer) → LLM(千问兼容 SSE) → TTS(CosyVoice WS 流式)
 *
 * 流式结果通过 Flow<CloudAiEvent> 暴露。UI 端 collect 后把 TtsPcmChunk
 * 转推 BleService.sendVoicePcm 播放。注意不能用 collectLatest：TTS 帧成簇到达，
 * 会被取消而静默丢块。
 *
 * V1.1 优化：
 *  - OkHttp timeout：读超时 30s（SSE 长连接通过 Tts/Asr 单次请求更短）
 *  - 支持取消：调用 cancelCurrent() 立即中断 HTTP / WS
 */
class DashScopeCloudPipeline : CloudAiPipeline {

    companion object {
        private const val TAG = "DashScopeAI"
        private const val DASHSCOPE = "https://dashscope.aliyuncs.com"
        private val JSON_STRICT = Json {
            ignoreUnknownKeys = true
            encodeDefaults = true
            explicitNulls = false
            isLenient = true
        }
        private val MEDIA_JSON = "application/json; charset=utf-8".toMediaType()
        /** 44.1k 立体声 16-bit → 16k 单声道 16-bit 降采样（委托给 AudioUtils） */
        @Suppress("unused")
        fun downsampleTo16kMono(pcm: ByteArray): ByteArray = AudioUtils.downsampleTo16kMono(pcm)

        /** P3.5: HTTP 码 → CloudError 分类 (null 表示 2xx 成功). */
        fun classifyHttpError(code: Int, body: String?): CloudError? = when {
            code in 200..299 -> null
            code == 429 -> CloudError.RateLimited(code, body)
            code in 400..499 -> CloudError.Client(code, body)
            code in 500..599 -> CloudError.Server(code, body)
            else -> CloudError.Client(code, body)
        }
    }

    /* P2.5: 兼容端点 /compatible-mode/v1/chat/completions 只认 OpenAI 格式
     * {model, messages, stream(bool)}; 原 DashScope 原生 body(input/parameters,
     * stream="true" 字符串) 会被端点忽略 → SSE 解析不到任何 delta, 回复恒空。
     * 2026-11 实测: 该 Key 下 stream=true 的 SSE 只回一帧 role(delta.content="") 即断流
     * (HTTP 200 / x-dashscope-finished:false / 无 [DONE] / 无异常), HTTP/1.1、HTTP/2、
     * Accept: text/event-stream、X-DashScope-SSE: enable 均无改善; 同一 model+messages
     * 改 stream=false 能正常返回 choices[0].message.content。故改为非流式整段请求,
     * 仍以单条 LlmDelta + Done 下发, 上层事件形状不变。 */
    @Serializable
    private data class OpenAiChatReq(
        val model: String,
        val messages: List<LlmMessage>,
        val stream: Boolean = false,
    )
    @Serializable
    private data class LlmMessage(val role: String, val content: String)

    private val okClient: OkHttpClient = OkHttpClient.Builder()
        .connectTimeout(10, TimeUnit.SECONDS)
        .writeTimeout(10, TimeUnit.SECONDS)
        .readTimeout(30, TimeUnit.SECONDS)
        .callTimeout(90, TimeUnit.SECONDS)
        .build()

    private var activeCalls = mutableSetOf<Call>()
    private var activeWs: WebSocket? = null
    private val cancelled = AtomicBoolean(false)
    private val _events = MutableSharedFlow<CloudAiEvent>(extraBufferCapacity = 64)
    override val events: SharedFlow<CloudAiEvent> = _events.asSharedFlow()

    /** P3.5: DashScope 错误两维判定 —— 先 HTTP 码分类, 再解析 JSON.code/message。
     * 返回 null 表示成功; 非 null 为 CloudError, 可 userHint() 给 UI。 */
    private fun classifyHttpOrBiz(code: Int, rawBody: String?): CloudError? {
        val http = classifyHttpError(code, rawBody)
        if (http != null) return http
        val body = rawBody ?: return null
        val (dashCode, msg) = runCatching {
            val o = JSON_STRICT.parseToJsonElement(body).jsonObject
            val c = (o["code"] ?: o["Code"] ?: o["status_code"])?.jsonPrimitive?.content
            val m = (o["message"] ?: o["Message"])?.jsonPrimitive?.content
            c to m
        }.getOrDefault(null to null)
        // dashCode 非空且不是成功码(200/ok/0) → 业务错误
        val bizOk = dashCode == "200" || dashCode.equals("ok", ignoreCase = true) || dashCode == "0"
        if (!dashCode.isNullOrBlank() && !bizOk) {
            return CloudError.Business(dashCode, msg)
        }
        return null
    }

    override fun cancelCurrent() {
        cancelled.set(true)
        synchronized(this) {
            activeCalls.forEach { runCatching { it.cancel() } }
            activeCalls.clear()
            runCatching { activeWs?.cancel() }
            activeWs = null
        }
    }

    private suspend fun sendEvent(e: CloudAiEvent) {
        _events.emit(e)
    }

    @OptIn(ExperimentalSerializationApi::class)
    override fun runOnce(
        apiKey: String,
        userText: String?,
        audioPcm: ByteArray?,
        audioSampleRate: Int,
        audioChannels: Int,
        systemPrompt: String,
        llmModel: String,
        asrModel: String,
        ttsModel: String,
        ttsVoice: String
    ): Flow<CloudAiEvent> = flow {
        /* 会话串行化: 上一轮 PTT 未结束时再次发起, 两个流并发 emit 会把
         * LLM 文本/TTS PCM 交错(且共享 ttsResamplers 状态互相污染) */
        runMutex.withLock {
            cancelled.set(false)
            runOnceLocked(apiKey, userText, audioPcm, audioSampleRate, audioChannels,
                          systemPrompt, llmModel, asrModel, ttsModel, ttsVoice).collect { emit(it) }
        }
    }.flowOn(Dispatchers.IO)

    private val runMutex = kotlinx.coroutines.sync.Mutex()

    private fun runOnceLocked(
        apiKey: String,
        userText: String?,
        audioPcm: ByteArray?,
        audioSampleRate: Int,
        audioChannels: Int,
        systemPrompt: String,
        llmModel: String,
        asrModel: String,
        ttsModel: String,
        ttsVoice: String
    ): Flow<CloudAiEvent> = flow {
        cancelled.set(false)
        val startMs = System.currentTimeMillis()
        val audioData = audioPcm
        var aborted = false
        val text: String = if (audioData != null && audioData.size >= 512) {
            val ev = CloudAiEvent.AsrStarted
            sendEvent(ev); emit(ev)
            when (val r = runAsr(apiKey, asrModel, audioData, audioSampleRate, audioChannels)) {
                is AsrOut.Failed -> {
                    val ev1 = CloudAiEvent.AsrFailed(r.reason)
                    sendEvent(ev1); emit(ev1)
                    val ev2 = CloudAiEvent.AllFailed("ASR", r.reason)
                    sendEvent(ev2); emit(ev2)
                    aborted = true
                    ""
                }
                is AsrOut.Ok -> {
                    val ev = CloudAiEvent.AsrResult(r.text, final = true)
                    sendEvent(ev); emit(ev)
                    r.text
                }
            }
        } else {
            userText ?: run {
                val ev = CloudAiEvent.AllFailed("Input", "没有提供文字或录音")
                sendEvent(ev); emit(ev)
                aborted = true
                ""
            }
        }
        if (!aborted) {
            // ---------- LLM ----------
            val thinking = CloudAiEvent.LlmThinking
            sendEvent(thinking); emit(thinking)
            val replyText = StringBuilder()
            var llmOk = false
            runLlmFlow(apiKey, llmModel, systemPrompt, text).collect {
                when (it) {
                    is LlmOut.Delta -> {
                        replyText.append(it.d)
                        val ev = CloudAiEvent.LlmDelta(it.d)
                        sendEvent(ev); emit(ev)
                    }
                    is LlmOut.Done -> { llmOk = true }
                    is LlmOut.Failed -> {
                        val ev1 = CloudAiEvent.LlmFailed(it.reason)
                        sendEvent(ev1); emit(ev1)
                        val ev2 = CloudAiEvent.AllFailed("LLM", it.reason)
                        sendEvent(ev2); emit(ev2)
                        aborted = true
                    }
                }
            }
            /* 观察点: "收到但没解析" vs "根本没收到" —— 与 runLlmFlow 里的原始帧样本对照看 */
            DiagLog.i(TAG, "LLM 解析文本 len=${replyText.length}: ${redactForLog(replyText.toString(), 200)}")
            if (!aborted && !llmOk) {
                val ev1 = CloudAiEvent.LlmFailed("LLM 未结束")
                sendEvent(ev1); emit(ev1)
                val ev2 = CloudAiEvent.AllFailed("LLM", "LLM 未结束")
                sendEvent(ev2); emit(ev2)
                aborted = true
            }
            if (!aborted) {
                val doneEv = CloudAiEvent.LlmFinished(replyText.toString())
                sendEvent(doneEv); emit(doneEv)
                // ---------- TTS 流式 → 吧唧 PCM 播放 ----------
                val finalText = replyText.toString().trim().ifBlank {
                    val ev = CloudAiEvent.AllFailed("LLM", "回复为空")
                    sendEvent(ev); emit(ev)
                    aborted = true
                    ""
                }
                if (!aborted) {
                    val ttsStart = CloudAiEvent.TtsStarted
                    sendEvent(ttsStart); emit(ttsStart)
                    var firstChunkArrived = false
                    var ttsFailed: String? = null
                    runTtsFlow(apiKey, ttsModel, ttsVoice, finalText).collect { tok ->
                        when (tok) {
                            is TtsOut.Pcm -> {
                                firstChunkArrived = true
                                val ev = CloudAiEvent.TtsPcmChunk(tok.pcm, tok.sr, tok.ch)
                                sendEvent(ev); emit(ev)
                            }
                            TtsOut.Finished -> {
                                val ev = CloudAiEvent.TtsFinished
                                sendEvent(ev); emit(ev)
                            }
                            // 失败先缓存: 复刻音色失效时不把 TtsFailed 发出去,
                            // 否则上层会立即 failTurn/关流, 回退后的音频就播不出来了
                            is TtsOut.Failed -> ttsFailed = tok.reason
                        }
                    }
                    /* 复刻音色被删除/失效：自动退回默认音色重试一次，并让上层清除
                     * 持久化的失效 voice_id，避免之后每一轮都先失败一次。 */
                    val invalidReason = ttsFailed
                    if (!firstChunkArrived && ttsVoice != CloudDefaults.TTS_VOICE &&
                        invalidReason != null && VoiceCloneApi.isVoiceInvalidError(invalidReason)
                    ) {
                        DiagLog.w(TAG, "复刻音色失效, 回退默认音色: ${redactForLog(invalidReason)}")
                        val fb = CloudAiEvent.TtsVoiceFallback(
                            invalidVoice = ttsVoice,
                            fallbackVoice = CloudDefaults.TTS_VOICE,
                            reason = invalidReason,
                        )
                        sendEvent(fb); emit(fb)
                        ttsFailed = null
                        runTtsFlow(apiKey, ttsModel, CloudDefaults.TTS_VOICE, finalText).collect { tok ->
                            when (tok) {
                                is TtsOut.Pcm -> {
                                    firstChunkArrived = true
                                    val ev = CloudAiEvent.TtsPcmChunk(tok.pcm, tok.sr, tok.ch)
                                    sendEvent(ev); emit(ev)
                                }
                                TtsOut.Finished -> {
                                    val ev = CloudAiEvent.TtsFinished
                                    sendEvent(ev); emit(ev)
                                }
                                is TtsOut.Failed -> {
                                    ttsFailed = tok.reason
                                    val ev = CloudAiEvent.TtsFailed(tok.reason)
                                    sendEvent(ev); emit(ev)
                                }
                            }
                        }
                    } else if (ttsFailed != null) {
                        val ev = CloudAiEvent.TtsFailed(ttsFailed!!)
                        sendEvent(ev); emit(ev)
                    }
                    if (!firstChunkArrived) {
                        val ev = CloudAiEvent.AllFailed("TTS", ttsFailed ?: "未收到TTS音频")
                        sendEvent(ev); emit(ev)
                        aborted = true
                    }
                    if (!aborted) {
                        val allDone = CloudAiEvent.AllDone(text, finalText, System.currentTimeMillis() - startMs)
                        sendEvent(allDone); emit(allDone)
                    }
                }
            }
        }
    }.flowOn(Dispatchers.IO)

    // ===================== ASR: Paraformer Realtime v2 (HTTP 二进制) =====================

    /** ASR 结果区分"成功 / 失败原因"：401、限流、断网、空识别都必须能给用户不同提示 */
    private sealed interface AsrOut {
        data class Ok(val text: String) : AsrOut
        data class Failed(val reason: String) : AsrOut
    }

    /**
     * 16-bit PCM → WAV(RIFF) 字节。ASR 用 Data URI 内联音频，必须带容器头，
     * 裸 PCM 无法被 qwen3-asr-flash 按格式识别。
     */
    private fun pcm16ToWav(pcm: ByteArray, sampleRate: Int, channels: Int): ByteArray {
        val blockAlign = channels * 2
        val byteRate = sampleRate * blockAlign
        val out = ByteArray(44 + pcm.size)
        fun putIntLE(off: Int, v: Int) {
            out[off] = (v and 0xFF).toByte()
            out[off + 1] = ((v shr 8) and 0xFF).toByte()
            out[off + 2] = ((v shr 16) and 0xFF).toByte()
            out[off + 3] = ((v shr 24) and 0xFF).toByte()
        }
        "RIFF".toByteArray(Charsets.US_ASCII).copyInto(out, 0)
        putIntLE(4, 36 + pcm.size)
        "WAVE".toByteArray(Charsets.US_ASCII).copyInto(out, 8)
        "fmt ".toByteArray(Charsets.US_ASCII).copyInto(out, 12)
        putIntLE(16, 16)              // fmt 块长度
        putIntLE(20, 1)               // PCM
        out[22] = channels.toByte()
        putIntLE(24, sampleRate)
        putIntLE(28, byteRate)
        out[32] = blockAlign.toByte()
        out[34] = 16                  // 位深
        "data".toByteArray(Charsets.US_ASCII).copyInto(out, 36)
        putIntLE(40, pcm.size)
        pcm.copyInto(out, 44)
        return out
    }

    /**
     * ASR：qwen3-asr-flash 的 OpenAI 兼容同步接口（整句上传，不做边说边转）。
     * 音频以 `data:audio/wav;base64,...` 内联，请求体全部用 buildJsonObject 构造，
     * 避免 mapOf 混类型被推断成 Map<String, Any> 而无序列化器。
     */
    private suspend fun runAsr(
        apiKey: String,
        model: String,
        pcm: ByteArray,
        sampleRate: Int,
        channels: Int
    ): AsrOut = withContext(Dispatchers.IO) {
        try {
            val wav = pcm16ToWav(pcm, sampleRate, channels)
            val dataUri = "data:audio/wav;base64," +
                android.util.Base64.encodeToString(wav, android.util.Base64.NO_WRAP)
            val bodyObj = buildJsonObject {
                put("model", model)
                putJsonArray("messages") {
                    addJsonObject {
                        put("role", "user")
                        putJsonArray("content") {
                            addJsonObject {
                                put("type", "input_audio")
                                putJsonObject("input_audio") { put("data", dataUri) }
                            }
                        }
                    }
                }
                put("stream", false)
                putJsonObject("asr_options") { put("enable_itn", true) }
            }
            val body = bodyObj.toString().toRequestBody(MEDIA_JSON)
            val req = Request.Builder()
                .url("$DASHSCOPE/compatible-mode/v1/chat/completions")
                .addHeader("Authorization", "Bearer $apiKey")
                .addHeader("Content-Type", "application/json")
                .post(body).build()
            when (val r = okHttpAwaitBody(req)) {
                is HttpBody.Err -> AsrOut.Failed(r.hint)
                is HttpBody.Ok -> {
                    /* 观察点 1: 服务端实际返回体(脱敏/截断) —— 判断是"没收到"还是"收到但没解析" */
                    DiagLog.i(TAG, "ASR 响应体 ${r.body.length}B: ${redactForLog(r.body, 400)}")
                    val text = runCatching {
                        val el = JSON_STRICT.parseToJsonElement(r.body).jsonObject
                        el["choices"]?.jsonArray?.firstOrNull()?.jsonObject
                            ?.get("message")?.jsonObject
                            ?.get("content")?.jsonPrimitive?.content
                    }.getOrNull()
                    // 观察点 2: 解析后文本
                    DiagLog.i(TAG, "ASR 解析文本 len=${text?.length ?: -1}: ${redactForLog(text, 120)}")
                    if (text.isNullOrBlank()) AsrOut.Failed("ASR 返回空结果（可能没有说话声或音频格式不符）")
                    else {
                        DiagLog.i(TAG, "ASR 成功 bytes=${pcm.size} wav=${wav.size} textLen=${text.length}")
                        AsrOut.Ok(text)
                    }
                }
            }
        } catch (t: Throwable) {
            DiagLog.e(TAG, "ASR 请求异常(${t::class.simpleName}): ${redactForLog(t.message)}", t)
            AsrOut.Failed("ASR 请求异常: ${t.message ?: t::class.simpleName}")
        }
    }

    // ===================== LLM: Qwen 兼容 Chat SSE =====================

    private sealed interface LlmOut {
        data class Delta(val d: String) : LlmOut
        object Done : LlmOut
        data class Failed(val reason: String) : LlmOut
    }

    private fun runLlmFlow(
        apiKey: String,
        model: String,
        systemPrompt: String,
        userText: String,
    ): Flow<LlmOut> = callbackFlow {
        val body = JSON_STRICT.encodeToString(OpenAiChatReq(
            model = model,
            messages = listOf(
                LlmMessage("system", systemPrompt),
                LlmMessage("user", userText)
            ),
            stream = false
        ))
        DiagLog.i(TAG, "LLM 请求体: $body")
        val req = Request.Builder()
            .url("$DASHSCOPE/compatible-mode/v1/chat/completions")
            .addHeader("Authorization", "Bearer $apiKey")
            .addHeader("Content-Type", "application/json")
            .post(body.toRequestBody(MEDIA_JSON)).build()
        val call = okClient.newCall(req)
        synchronized(this@DashScopeCloudPipeline) { activeCalls.add(call) }
        call.enqueue(object : Callback {
            override fun onFailure(call: Call, e: IOException) {
                synchronized(this@DashScopeCloudPipeline) { activeCalls.remove(call) }
                DiagLog.e(TAG, "LLM 网络失败(${e::class.simpleName}): ${redactForLog(e.message)}")
                runCatching { channel.trySend(LlmOut.Failed(e.message ?: "LLM 网络失败")) }
                channel.close()
            }
            override fun onResponse(call: Call, response: Response) {
                synchronized(this@DashScopeCloudPipeline) { activeCalls.remove(call) }
                try {
                    /* 整段非流式响应: 服务端返回完整 choices[0].message.content。
                     * 观察点 1: 原始响应体(脱敏/截断); 观察点 2: 解析后文本。 */
                    val raw = runCatching { response.body?.string() }.getOrNull().orEmpty()
                    DiagLog.i(
                        TAG,
                        "LLM 响应 HTTP=${response.code} proto=${response.protocol} ${raw.length}B: " +
                            redactForLog(raw, 400)
                    )
                    val err = classifyHttpOrBiz(response.code, raw)
                    if (err != null) {
                        val detail = when (err) {
                            is CloudError.Business -> "biz=${err.dashCode} msg=${redactForLog(err.message)}"
                            else -> "body=${redactForLog(raw)}"
                        }
                        DiagLog.e(TAG, "LLM 失败: HTTP=${response.code}; $detail; ${err.userHint()}")
                        channel.trySend(LlmOut.Failed(err.userHint()))
                    } else {
                        val text = runCatching {
                            JSON_STRICT.parseToJsonElement(raw).jsonObject["choices"]?.jsonArray
                                ?.firstOrNull()?.jsonObject?.get("message")?.jsonObject
                                ?.get("content")?.jsonPrimitive?.content
                        }.getOrNull()
                        DiagLog.i(TAG, "LLM 解析文本 len=${text?.length ?: -1}: ${redactForLog(text, 200)}")
                        if (text.isNullOrBlank()) {
                            channel.trySend(LlmOut.Failed("LLM 返回空内容"))
                        } else {
                            // 非流式整段返回, 仍按既有事件形状下发单条 Delta + Done
                            channel.trySend(LlmOut.Delta(text))
                            channel.trySend(LlmOut.Done)
                        }
                    }
                } catch (e: IOException) {
                    DiagLog.w(TAG, "LLM 读取中断(${e::class.simpleName}): ${redactForLog(e.message)}")
                    channel.trySend(LlmOut.Failed(e.message ?: "LLM 读取中断"))
                } finally {
                    runCatching { response.close() }
                    channel.close()
                }
            }
        })
        awaitClose { runCatching { call.cancel() } }
    }.flowOn(Dispatchers.IO)

    // ===================== TTS: CosyVoice v1 WebSocket 流式 =====================

    private sealed interface TtsOut {
        data class Pcm(val pcm: ByteArray, val sr: Int, val ch: Int) : TtsOut
        object Finished : TtsOut
        data class Failed(val reason: String) : TtsOut
    }

    /**
     * TTS：CosyVoice WebSocket（DashScope /api-ws/v1/inference）。
     *
     * 官方三段式：run-task(streaming:duplex, payload.task_group/task/function/model/parameters)
     * → 收到 task-started 后 continue-task 送文本 → finish-task。
     * 下行 binary 帧即音频裸数据（format=pcm, 16-bit 单声道），无需自定义帧头；
     * JSON 事件通过 header.event 区分 task-started / result-generated / task-finished / task-failed。
     */
    private fun runTtsFlow(
        apiKey: String,
        model: String,
        voice: String,
        text: String,
    ): Flow<TtsOut> = callbackFlow {
        val url = "wss://dashscope.aliyuncs.com/api-ws/v1/inference"
        val headers = mapOf("Authorization" to "Bearer $apiKey") // 全 String，无混类型风险
        val gracefulClose = AtomicBoolean(false)
        val taskId = "task_${System.currentTimeMillis()}"
        /* CosyVoice 直接按 16k 请求: App 侧不再做 24k→16k 线性插值(无抗混叠,
         * 8~12kHz 会折回 4~8kHz 造成齿音粗糙)。若服务端不接受 16k, 返回的 chunk
         * 会带它自己的真实 sr, 控制器仍按 PcmMonoResampler 兜底(不会出错/静音)。 */
        val sampleRate = 16000

        /* 全部报文用 buildJsonObject 构造：mapOf 混入 Int/Double 会被推断成 Map<String, Any>，
         * kotlinx 无 Any 序列化器 → SerializationException（ASR 曾因此 100% 失败）。 */
        val startMsg = buildJsonObject {
            putJsonObject("header") {
                put("action", "run-task")
                put("task_id", taskId)
                put("streaming", "duplex")
            }
            putJsonObject("payload") {
                put("task_group", "audio")
                put("task", "tts")
                put("function", "SpeechSynthesizer")
                put("model", model)
                putJsonObject("parameters") {
                    put("text_type", "PlainText")
                    put("voice", voice)
                    put("format", "pcm")
                    put("sample_rate", sampleRate)
                    put("volume", 50)
                    put("rate", 1.0)
                    put("pitch", 1.0)
                }
                putJsonObject("input") { }
            }
        }.toString()
        val continueMsg = buildJsonObject {
            putJsonObject("header") {
                put("action", "continue-task")
                put("task_id", taskId)
                put("streaming", "duplex")
            }
            putJsonObject("payload") {
                putJsonObject("input") { put("text", text) }
            }
        }.toString()
        val finishMsg = buildJsonObject {
            putJsonObject("header") {
                put("action", "finish-task")
                put("task_id", taskId)
                put("streaming", "duplex")
            }
            putJsonObject("payload") { putJsonObject("input") { } }
        }.toString()

        val listener = object : WebSocketListener() {
            var receivedAny = false
            var totalBytes = 0
            var eventCount = 0

            override fun onOpen(ws: WebSocket, response: Response) {
                DiagLog.i(TAG, "TTS 连接已建立, 发送 run-task task=$taskId model=$model voice=$voice")
                ws.send(startMsg)
            }

            override fun onClosing(ws: WebSocket, code: Int, reason: String) {
                ws.close(1000, null)
            }

            override fun onClosed(ws: WebSocket, code: Int, reason: String) {
                DiagLog.i(TAG, "TTS WebSocket 关闭 code=$code 音频帧累计=${totalBytes}B 事件=$eventCount")
                if (receivedAny) channel.trySend(TtsOut.Finished)
                else {
                    DiagLog.e(TAG, "TTS WebSocket 关闭但无音频: code=$code reason=${redactForLog(reason)}")
                    channel.trySend(TtsOut.Failed("WebSocket 未返回音频"))
                }
                channel.close()
            }

            override fun onFailure(ws: WebSocket, t: Throwable, response: Response?) {
                if (cancelled.get()) {
                    // 打断/取消是预期路径, 降级为信息日志, 不当作失败
                    DiagLog.i(TAG, "TTS WebSocket 已取消(${t::class.simpleName})")
                } else {
                    DiagLog.e(
                        TAG,
                        "TTS WebSocket 失败(${t::class.simpleName})" +
                            "${response?.let { " HTTP=${it.code}" } ?: ""}: ${redactForLog(t.message)}",
                        t
                    )
                }
                channel.trySend(TtsOut.Failed(t.message ?: "TTS WebSocket 失败"))
                channel.close()
            }

            override fun onMessage(ws: WebSocket, text: String) {
                val j = runCatching { JSON_STRICT.parseToJsonElement(text).jsonObject }.getOrNull()
                val h = j?.get("header")?.jsonObject
                val event = h?.get("event")?.jsonPrimitive?.content
                eventCount++
                when (event) {
                    "task-started" -> {
                        DiagLog.i(TAG, "TTS task-started, 发送 continue-task(textLen=${text.length}) + finish-task")
                        ws.send(continueMsg)
                        ws.send(finishMsg)
                    }
                    "result-generated" -> {
                        // 每个 sentence-synthesis 事件后紧跟一帧 binary 音频；这里只留少量样本便于取证
                        if (eventCount <= 4) {
                            val sub = j["payload"]?.jsonObject?.get("output")?.jsonObject
                                ?.get("type")?.jsonPrimitive?.content
                            DiagLog.i(TAG, "TTS result-generated type=$sub")
                        }
                    }
                    "task-finished" -> {
                        DiagLog.i(TAG, "TTS task-finished 音频累计=${totalBytes}B 约 ${totalBytes / (sampleRate * 2)}s, 关闭")
                        gracefulClose.set(true)
                        channel.trySend(TtsOut.Finished)
                        channel.close()
                        ws.close(1000, null)
                    }
                    "task-failed" -> {
                        val code = h?.get("error_code")?.jsonPrimitive?.content ?: "Unknown"
                        val msg = h?.get("error_message")?.jsonPrimitive?.content
                            ?: j?.get("message")?.jsonPrimitive?.content
                            ?: "TTS 任务失败"
                        DiagLog.e(TAG, "TTS task-failed code=${redactForLog(code)} msg=${redactForLog(msg)}")
                        gracefulClose.set(true)
                        channel.trySend(TtsOut.Failed("$code: $msg"))
                        channel.close()
                        ws.close(1000, null)
                    }
                    else -> if (eventCount <= 4) {
                        DiagLog.w(TAG, "TTS 未识别事件=${redactForLog(text, 200)}")
                    }
                }
            }

            /* 官方协议: binary 通道内容就是音频裸数据(本请求 format=pcm/16bit/mono/24k)。
             * 每个 sentence-synthesis 事件后对应一帧；不做任何自造帧头解析。 */
            override fun onMessage(ws: WebSocket, bytes: ByteString) {
                val pcm = bytes.toByteArray()
                if (pcm.isEmpty()) return
                totalBytes += pcm.size
                if (!receivedAny) {
                    receivedAny = true
                    DiagLog.i(TAG, "TTS 首帧音频 ${pcm.size}B (${sampleRate}Hz mono)")
                }
                channel.trySend(TtsOut.Pcm(pcm, sampleRate, 1))
            }
        }
        val req = Request.Builder().url(url)
            .apply { headers.onEach { (k, v) -> addHeader(k, v) } }
            .build()
        val ws = okClient.newWebSocket(req, listener)
        synchronized(this@DashScopeCloudPipeline) { activeWs = ws }
        awaitClose {
            // 已收到 task-finished 并主动 close 时不再 cancel, 避免 close 帧写入时抛 SocketException
            if (!gracefulClose.get()) runCatching { ws.cancel() }
            synchronized(this@DashScopeCloudPipeline) { activeWs = null }
        }
    }.flowOn(Dispatchers.IO)

    /**
     * 一次性合成（复刻试听用）：整段文本 → 16k 单声道 16-bit PCM。
     * 复用正式对话的 [runTtsFlow]，保证试听听到的就是实际下发链路的声音。
     */
    suspend fun synthesizePreview(
        apiKey: String,
        voice: String,
        text: String,
    ): Result<ByteArray> = withContext(Dispatchers.IO) {
        val out = java.io.ByteArrayOutputStream()
        var failure: String? = null
        runCatching {
            runTtsFlow(apiKey, CloudDefaults.TTS_MODEL, voice, text).collect { tok ->
                when (tok) {
                    is TtsOut.Pcm -> out.write(tok.pcm)
                    TtsOut.Finished -> Unit
                    is TtsOut.Failed -> failure = tok.reason
                }
            }
        }.onFailure {
            failure = it.message ?: it::class.simpleName
        }
        val bytes = out.toByteArray()
        if (bytes.isNotEmpty()) Result.success(bytes)
        else Result.failure(IOException(failure ?: "试听合成没有返回音频"))
    }

    // ===================== OkHttp 阻塞调用适配 =====================

    /** HTTP 响应体结果：失败时携带 CloudError 的可读提示，供上层区分 401/限流/网络等原因 */
    private sealed interface HttpBody {
        data class Ok(val body: String) : HttpBody
        data class Err(val hint: String) : HttpBody
    }

    private suspend fun okHttpAwaitBody(req: Request): HttpBody = suspendCancellableCoroutine { cont ->
        val call = okClient.newCall(req)
        synchronized(this) { activeCalls.add(call) }
        cont.invokeOnCancellation {
            runCatching { call.cancel() }
            synchronized(this) { activeCalls.remove(call) }
        }
        call.enqueue(object : Callback {
            override fun onFailure(call: Call, e: IOException) {
                synchronized(this@DashScopeCloudPipeline) { activeCalls.remove(call) }
                // P3.5: 网络层失败走 CloudError.Network
                val err = CloudError.Network(e)
                DiagLog.e(TAG, "ASR 网络失败(${e::class.simpleName}): ${redactForLog(e.message)}", e)
                if (cont.isActive) cont.resume(HttpBody.Err(err.userHint()))
            }
            override fun onResponse(call: Call, response: Response) {
                synchronized(this@DashScopeCloudPipeline) { activeCalls.remove(call) }
                val bodyText = runCatching { response.body?.string() }.getOrNull()
                // P3.5: 先按 HTTP 码 / DashScope 业务 code 分类；日志带状态码 + 脱敏响应体摘要
                val err = classifyHttpOrBiz(response.code, bodyText)
                if (err != null) {
                    val detail = when (err) {
                        is CloudError.Business -> "biz=${err.dashCode} msg=${redactForLog(err.message)}"
                        else -> "body=${redactForLog(bodyText)}"
                    }
                    DiagLog.e(TAG, "HTTP 非 OK: HTTP=${response.code}; $detail; ${err.userHint()}")
                }
                response.close()
                if (cont.isActive) {
                    cont.resume(if (err == null) HttpBody.Ok(bodyText.orEmpty()) else HttpBody.Err(err.userHint()))
                }
            }
        })
    }
}

// TtsPcmToken 已移除（死代码）
