package com.btdetails.badge.cloud

import android.util.Log
import com.btdetails.badge.AudioUtils
import com.btdetails.badge.CloudError
import com.btdetails.badge.redactForLog
import com.btdetails.badge.runCatchingLog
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
import kotlinx.serialization.SerialName
import kotlinx.serialization.encodeToString
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.jsonArray
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.put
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
 * 流式结果通过 Flow<CloudAiEvent> 暴露。UI 端 collectLatest 后把 TtsPcmChunk
 * 转推 BleService.sendVoicePcm 播放。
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
     * stream="true" 字符串) 会被端点忽略 → SSE 解析不到任何 delta, 回复恒空 */
    @Serializable
    private data class OpenAiChatReq(
        val model: String,
        val messages: List<LlmMessage>,
        val stream: Boolean = true,
        @SerialName("incremental_output") val incrementalOutput: Boolean = true,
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
                            is TtsOut.Failed -> {
                                ttsFailed = tok.reason
                                val ev = CloudAiEvent.TtsFailed(tok.reason)
                                sendEvent(ev); emit(ev)
                            }
                        }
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

    private suspend fun runAsr(
        apiKey: String,
        model: String,
        pcm: ByteArray,
        sampleRate: Int,
        channels: Int
    ): AsrOut = withContext(Dispatchers.IO) {
        try {
            val b64 = android.util.Base64.encodeToString(pcm, android.util.Base64.NO_WRAP)
            /* 必须用 buildJsonObject 构造请求体：mapOf 混入 Int/String 时会被推断成
             * Map<String, Any>，kotlinx 没有 Any 的序列化器 → 抛 SerializationException
             * （音频路径 ASR 曾因此 100% 失败，设备侧只看到 AI_ERR_ASR_FAIL=2）。 */
            val bodyObj = buildJsonObject {
                put("model", model)
                putJsonObject("input") {
                    put("audio_sample_rate", sampleRate)
                    put("audio_format", "pcm")
                    put("audio_channels", channels)
                    put("audio_data", b64)
                }
                putJsonObject("parameters") {
                    put("start_time_sampling", "true")
                }
            }
            val body = bodyObj.toString().toRequestBody(MEDIA_JSON)
            val req = Request.Builder()
                .url("$DASHSCOPE/api/v1/services/audio/asr/paraformer-realtime-v2/recognition")
                .addHeader("Authorization", "Bearer $apiKey")
                .addHeader("Content-Type", "application/json")
                .post(body).build()
            when (val r = okHttpAwaitBody(req)) {
                is HttpBody.Err -> AsrOut.Failed(r.hint)
                is HttpBody.Ok -> {
                    val text = runCatching {
                        val el = JSON_STRICT.parseToJsonElement(r.body).jsonObject
                        val output = el["output"]?.jsonObject
                        val sentence = output?.get("sentence")?.jsonArray
                        if (sentence != null && sentence.isNotEmpty()) {
                            sentence.joinToString(" ") { it.jsonObject["text"]?.jsonPrimitive?.content ?: "" }
                        } else {
                            output?.get("text")?.jsonPrimitive?.content
                        }
                    }.getOrNull()
                    if (text.isNullOrBlank()) AsrOut.Failed("ASR 返回空结果（可能没有说话声或音频格式不符）")
                    else AsrOut.Ok(text)
                }
            }
        } catch (t: Throwable) {
            Log.e(TAG, "ASR 请求异常(${t::class.simpleName}): ${redactForLog(t.message)}", t)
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
            )
        ))
        val req = Request.Builder()
            .url("$DASHSCOPE/compatible-mode/v1/chat/completions")
            .addHeader("Authorization", "Bearer $apiKey")
            .addHeader("Content-Type", "application/json")
            // SSE 启用：incremental_output=true
            .post(body.toRequestBody(MEDIA_JSON)).build()
        val call = okClient.newCall(req)
        synchronized(this@DashScopeCloudPipeline) { activeCalls.add(call) }
        call.enqueue(object : Callback {
            override fun onFailure(call: Call, e: IOException) {
                synchronized(this@DashScopeCloudPipeline) { activeCalls.remove(call) }
                Log.e(TAG, "LLM 网络失败(${e::class.simpleName}): ${redactForLog(e.message)}")
                runCatching { channel.trySend(LlmOut.Failed(e.message ?: "LLM 网络失败")) }
                channel.close()
            }
            override fun onResponse(call: Call, response: Response) {
                synchronized(this@DashScopeCloudPipeline) { activeCalls.remove(call) }
                // P3.5: 先检查 HTTP 非 2xx, 401/429/5xx 直接给出分类错误, 不再假装"AI 不回复"
                val peekBody = runCatching { response.peekBody(2048).string() }.getOrNull()
                val err = classifyHttpOrBiz(response.code, peekBody)
                if (err != null) {
                    val detail = when (err) {
                        is CloudError.Business -> "biz=${err.dashCode} msg=${redactForLog(err.message)}"
                        else -> "body=${redactForLog(peekBody)}"
                    }
                    Log.e(TAG, "LLM HTTP 非 OK: HTTP=${response.code}; $detail; ${err.userHint()}")
                    channel.trySend(LlmOut.Failed(err.userHint()))
                    runCatching { response.close() }
                    channel.close(); return
                }
                val src = response.body?.source() ?: run {
                    channel.trySend(LlmOut.Failed("响应体为空"))
                    channel.close(); return
                }
                try {
                    val reader = src.inputStream().bufferedReader(Charsets.UTF_8)
                    var doneSent = false
                    while (!doneSent && !cancelled.get()) {
                        val line = reader.readLine() ?: break
                        val s = line.trim()
                        if (s.startsWith("data:")) {
                            val payload = s.removePrefix("data:").trim()
                            if (payload == "[DONE]") {
                                channel.trySend(LlmOut.Done)
                                doneSent = true
                            } else {
                                runCatchingLog(TAG, "LLM SSE 行解析") {
                                    val obj = JSON_STRICT.parseToJsonElement(payload).jsonObject
                                    // P3.5: SSE 错误帧: {"error":{...}} 提前失败
                                    val errObj = obj["error"]?.jsonObject
                                    if (errObj != null) {
                                        val m = (errObj["message"] ?: errObj["code"])?.jsonPrimitive?.content
                                        val code = errObj["code"]?.jsonPrimitive?.content?.take(8) ?: ""
                                        Log.e(TAG, "LLM SSE 错误帧: code=${redactForLog(code)} msg=${redactForLog(m)}")
                                        channel.trySend(LlmOut.Failed("云端返回错误: $code${m?.let{" ($it)"}?:""}"))
                                    }
                                    val c = obj["choices"]?.jsonArray?.firstOrNull()?.jsonObject
                                    val delta = c?.get("delta")?.jsonObject?.get("content")?.jsonPrimitive?.content
                                        ?: c?.get("message")?.jsonObject?.get("content")?.jsonPrimitive?.content
                                    if (!delta.isNullOrEmpty()) channel.trySend(LlmOut.Delta(delta))
                                    if (c?.get("finish_reason")?.jsonPrimitive?.content?.isNotBlank() == true) {
                                        channel.trySend(LlmOut.Done)
                                        doneSent = true
                                    }
                                }
                            }
                        }
                    }
                    // EOF 退出但既未 [DONE] 也未 finish_reason 时兜底补发（避免重复 Done）
                    if (!cancelled.get() && !doneSent) channel.trySend(LlmOut.Done)
                } catch (_: IOException) { /* SSE 结束 */ }
                finally {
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

    private fun runTtsFlow(
        apiKey: String,
        model: String,
        voice: String,
        text: String,
    ): Flow<TtsOut> = callbackFlow {
        val url = "wss://dashscope.aliyuncs.com/api-ws/v1/services/audio/tts/cosyvoice-v1?model=$model"
        val headers = mapOf("Authorization" to "Bearer $apiKey")
        val startMsg = JSON_STRICT.encodeToString(
            mapOf(
                "header" to mapOf("action" to "run-task", "task_id" to "task_${System.currentTimeMillis()}"),
                "payload" to mapOf(
                    "voice" to voice,
                    "text" to text,
                    "format" to "pcm",
                    "sample_rate" to 24000,
                    "rate" to 1.0
                )
            )
        )
        val listener = object : WebSocketListener() {
            var receivedAny = false
            override fun onOpen(ws: WebSocket, response: Response) {
                ws.send(startMsg)
            }
            override fun onClosing(ws: WebSocket, code: Int, reason: String) {
                ws.close(1000, null)
            }
            override fun onClosed(ws: WebSocket, code: Int, reason: String) {
                if (receivedAny) channel.trySend(TtsOut.Finished)
                else {
                    Log.e(TAG, "TTS WebSocket 关闭但无音频: code=$code reason=${redactForLog(reason)}")
                    channel.trySend(TtsOut.Failed("WebSocket 未返回音频"))
                }
                channel.close()
            }
            override fun onFailure(ws: WebSocket, t: Throwable, response: Response?) {
                Log.e(
                    TAG,
                    "TTS WebSocket 失败(${t::class.simpleName})" +
                        "${response?.let { " HTTP=${it.code}" } ?: ""}: ${redactForLog(t.message)}",
                    t
                )
                channel.trySend(TtsOut.Failed(t.message ?: "TTS WebSocket 失败"))
                channel.close()
            }
            override fun onMessage(ws: WebSocket, text: String) {
                runCatching {
                    val j = JSON_STRICT.parseToJsonElement(text).jsonObject
                    val h = j["header"]?.jsonObject
                    /* 必须显式处理终态并 close: DashScope 同一连接可承载多个任务,
                     * 发完 task-finished 后不保证立刻断开, 只靠 onClosed 会让
                     * runTtsFlow 的 collect 永不结束, 而外层 runOnceLocked 持有 runMutex,
                     * 一次 TTS 异常就会让后续所有 AI 请求永久排队(界面假死)。 */
                    when (h?.get("event")?.jsonPrimitive?.content) {
                        "task-finished" -> {
                            channel.trySend(TtsOut.Finished)
                            channel.close()
                        }
                        "task-failed" -> {
                            val msg = h["message"]?.jsonPrimitive?.content ?: "TTS 返回任务失败"
                            Log.e(TAG, "TTS task-failed: ${redactForLog(msg)}")
                            channel.trySend(TtsOut.Failed(msg))
                            channel.close()
                        }
                    }
                }
            }
            override fun onMessage(ws: WebSocket, bytes: ByteString) {
                val data = bytes.toByteArray()
                if (data.size < 8) return
                val magic = (data[0].toInt() and 0xFF)
                if (magic != 0xA1) return // 非音频帧，跳过控制帧
                val hdrLen = (data[1].toInt() and 0xFF) + (data[2].toInt() and 0xFF shl 8) +
                        (data[3].toInt() and 0xFF shl 16)
                val audioOff = 4 + hdrLen + 4
                require(audioOff < data.size) { "TTS 帧头异常" }
                val audioLen = ((data[4 + hdrLen].toInt() and 0xFF) shl 24) or
                        ((data[5 + hdrLen].toInt() and 0xFF) shl 16) or
                        ((data[6 + hdrLen].toInt() and 0xFF) shl 8) or
                        (data[7 + hdrLen].toInt() and 0xFF)
                val sampleRate = runCatching {
                    val hdr = String(data, 4, hdrLen, Charsets.UTF_8)
                    val j = JSON_STRICT.parseToJsonElement(hdr)
                    j.jsonObject["sample_rate"]?.jsonPrimitive?.content?.toIntOrNull() ?: 24000
                }.getOrDefault(24000)
                val pcm = data.copyOfRange(audioOff, (audioOff + audioLen).coerceAtMost(data.size))
                receivedAny = true
                channel.trySend(TtsOut.Pcm(pcm, sampleRate, 1)).isSuccess
            }
        }
        val req = Request.Builder().url(url)
            .apply { headers.onEach { (k, v) -> addHeader(k, v) } }
            .build()
        val ws = okClient.newWebSocket(req, listener)
        synchronized(this@DashScopeCloudPipeline) { activeWs = ws }
        awaitClose {
            runCatching { ws.cancel() }
            synchronized(this@DashScopeCloudPipeline) { activeWs = null }
        }
    }.flowOn(Dispatchers.IO)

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
                Log.e(TAG, "ASR 网络失败(${e::class.simpleName}): ${redactForLog(e.message)}", e)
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
                    Log.e(TAG, "HTTP 非 OK: HTTP=${response.code}; $detail; ${err.userHint()}")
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
