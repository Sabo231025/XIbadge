package com.btdetails.badge.cloud

import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.SharedFlow

// -------------------- 云端 AI 事件流（供 UI 观察） --------------------

sealed class CloudAiEvent {
    /** 阶段：ASR 开始 */
    data object AsrStarted : CloudAiEvent()
    /** ASR 中间/最终识别结果 */
    data class AsrResult(val text: String, val final: Boolean) : CloudAiEvent()
    /** ASR 失败 */
    data class AsrFailed(val reason: String) : CloudAiEvent()

    /** 阶段：LLM 思考中 */
    data object LlmThinking : CloudAiEvent()
    /** LLM 回复增量 */
    data class LlmDelta(val deltaText: String) : CloudAiEvent()
    /** LLM 回复结束，finalText 是完整回复 */
    data class LlmFinished(val finalText: String) : CloudAiEvent()
    data class LlmFailed(val reason: String) : CloudAiEvent()

    /** 阶段：TTS 开始流式 */
    data object TtsStarted : CloudAiEvent()
    /** TTS 流式 PCM 块（16k 或 24k 单声道 16-bit 小端，按 sampleRate） */
    data class TtsPcmChunk(val pcm: ByteArray, val sampleRate: Int, val channels: Int) : CloudAiEvent()
    data object TtsFinished : CloudAiEvent()
    data class TtsFailed(val reason: String) : CloudAiEvent()
    /** 复刻音色失效（被删除/不可用），已自动改用 fallbackVoice 重试 */
    data class TtsVoiceFallback(
        val invalidVoice: String,
        val fallbackVoice: String,
        val reason: String,
    ) : CloudAiEvent()

    /** 整段对话结束，携带最终文本用于展示 */
    data class AllDone(val userText: String, val replyText: String, val totalMs: Long) : CloudAiEvent()
    data class AllFailed(val stage: String, val reason: String) : CloudAiEvent()
}

/**
 * 云端 AI 管线统一接口：用户音频或文本 → ASR → LLM → TTS(流式) → 吧唧播放
 *
 * 实现：DashScopeCloudPipeline.kt  （通义百炼：Paraformer + 千问 + CosyVoice）
 * 未来可替换为讯飞星火、百度千帆等，只需实现本接口。
 */
interface CloudAiPipeline {

    /** UI 观察的事件流 */
    val events: SharedFlow<CloudAiEvent>

    /**
     * 执行一次完整 AI 对话（支持 PTT 音频 or 文本输入两种触发）
     *  - audioPcm 非空时：走 ASR（16k 单声道 16-bit PCM）
     *  - text 非空时：跳过 ASR，直接 LLM → TTS
     *  @return 完整事件流（可 collect 渲染 UI）
     */
    fun runOnce(
        apiKey: String,
        userText: String? = null,
        audioPcm: ByteArray? = null,
        audioSampleRate: Int = 16000,
        audioChannels: Int = 1,
        systemPrompt: String = CloudDefaults.SYSTEM_PROMPT,
        llmModel: String = CloudDefaults.LLM_MODEL,
        asrModel: String = CloudDefaults.ASR_MODEL,
        ttsModel: String = CloudDefaults.TTS_MODEL,
        ttsVoice: String = CloudDefaults.TTS_VOICE
    ): Flow<CloudAiEvent>

    /** 取消当前正在运行的请求 */
    fun cancelCurrent()
}

object CloudDefaults {
    const val SYSTEM_PROMPT = "你是陪伴在用户身边的电子吧唧小助手，回答简洁有趣，每句话≤30字，口语化，像动漫角色一样可爱。"
    const val LLM_MODEL = "qwen-plus"
    const val ASR_MODEL = "qwen3-asr-flash"
    const val TTS_MODEL = "cosyvoice-v3-flash"
    const val TTS_VOICE = "longanhuan_v3"
    const val DASHSCOPE_BASE = "https://dashscope.aliyuncs.com"
}
