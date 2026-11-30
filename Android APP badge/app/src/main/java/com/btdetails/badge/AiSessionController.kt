package com.btdetails.badge

import android.os.SystemClock
import android.util.Log
import com.btdetails.badge.cloud.CloudAiEvent
import com.btdetails.badge.cloud.CloudAiPipeline
import com.btdetails.badge.cloud.DashScopeCloudPipeline
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.launch
import java.io.ByteArrayOutputStream
import java.util.concurrent.atomic.AtomicBoolean

/**
 * AI 会话纯状态迁移表（供控制器调用 + 单测）。
 *
 * 阶段值: [PHASE_IDLE] 无会话；其余与协议 [BleProtocol.AiPhase] 一致
 * （LISTEN/THINK/SPEAK/ERROR）。错误态只做短暂展示，随后必须回到可恢复的 LISTEN。
 */
object AiPhaseMachine {
    const val PHASE_IDLE = -1

    enum class Event {
        SESSION_BEGIN,
        SESSION_END,
        SPEECH_START,
        /** 收到 VS LAST，可提交识别 */
        SPEECH_LAST,
        /** 收到 SPEECH_END 但没有 LAST */
        SPEECH_END_WITHOUT_LAST,
        TTS_STARTED,
        TTS_FINISHED,
        /** 本轮失败（ASR/LLM/TTS/超时/丢帧） */
        FAIL,
        /** 错误展示结束，恢复监听 */
        RECOVER,
        BARGE_IN,
        BLE_LOST
    }

    fun reduce(current: Int, event: Event): Int = when (event) {
        Event.SESSION_BEGIN -> BleProtocol.AiPhase.LISTEN
        Event.SESSION_END, Event.BLE_LOST -> PHASE_IDLE
        Event.SPEECH_START ->
            if (current == PHASE_IDLE) PHASE_IDLE else BleProtocol.AiPhase.LISTEN
        Event.SPEECH_LAST, Event.SPEECH_END_WITHOUT_LAST ->
            if (current == PHASE_IDLE) PHASE_IDLE else BleProtocol.AiPhase.THINK
        Event.TTS_STARTED ->
            if (current == PHASE_IDLE) PHASE_IDLE else BleProtocol.AiPhase.THINK
        Event.TTS_FINISHED ->
            if (current == PHASE_IDLE) PHASE_IDLE else BleProtocol.AiPhase.LISTEN
        Event.FAIL ->
            if (current == PHASE_IDLE) PHASE_IDLE else BleProtocol.AiPhase.ERROR
        Event.RECOVER ->
            if (current == PHASE_IDLE) PHASE_IDLE else BleProtocol.AiPhase.LISTEN
        Event.BARGE_IN ->
            if (current == PHASE_IDLE) PHASE_IDLE else BleProtocol.AiPhase.LISTEN
    }
}

/**
 * 每轮失败闩：云端管线对同一次失败会先后发 `XxxFailed` 与 `AllFailed`，
 * 控制器据此保证**同一轮只上报一次** `STATE(ERROR)`，避免设备端重复弹错。
 */
internal class TurnFailureLatch {
    var failed = false
        private set

    /** 首次失败返回 true；同轮重复失败返回 false */
    fun mark(): Boolean {
        if (failed) return false
        failed = true
        return true
    }

    fun reset() {
        failed = false
    }
}

/** AllFailed.stage → 设备错误码（阶段名由云端管线给出：ASR / LLM / TTS / Input） */
internal fun aiCodeForCloudFailure(stage: String): Int = when {
    stage.contains("ASR", true) -> BleProtocol.AiErr.ASR_FAIL
    stage.contains("LLM", true) -> BleProtocol.AiErr.LLM_FAIL
    stage.contains("TTS", true) -> BleProtocol.AiErr.TTS_FAIL
    else -> BleProtocol.AiErr.LLM_FAIL
}

/**
 * AI 对话会话控制器（v1.6，设备发起）。
 *
 * 线程模型（与 0x1204 两段式一致）:
 *  - BLE 回调只做结构校验 + `trySend` 入单通道，不拼包/不识别/不重采样；
 *  - 所有状态迁移与重活（拼包、seq 校验、重采样、云端编排）在同一个消费协程里串行执行；
 *  - 下行控制/音频统一交给 [Transport]，由 BleService 的 aiTx 串行泵按序写 GATT。
 *
 * 会话生命周期: 设备 `SESSION_BEGIN` → ACK → 多轮 `SPEECH_START/END` → `SESSION_END`；
 * 任意失败只清本轮并回到 LISTEN，不销毁会话。
 * `ERROR(0x07)` 不启用：与 `STATE(ERROR, code)` 语义重复且缺 turn 字段，保留给无会话的致命错误。
 */
class AiSessionController(
    private val scope: CoroutineScope,
    private val transport: Transport,
    private val loadConfig: suspend () -> AiConfig,
    private val pipeline: CloudAiPipeline = DashScopeCloudPipeline()
) {

    companion object {
        private const val TAG = "AiSession"
        private const val RX_CAPACITY = 512
        /** 错误态最短展示时间，之后自动回 LISTEN */
        private const val ERROR_HOLD_MS = 400L
    }

    /** 与 BleService 的能力/下行接口；避免控制器直接依赖 Service 内部实现 */
    interface Transport {
        fun sendCtrl(frame: ByteArray)
        fun sendPcm(sessionId: Int, pcm: ByteArray, last: Boolean)

        /** 打断/结束时丢弃已排队的下行音频 */
        fun flush()
        fun setSessionActive(active: Boolean)

        /** 设备报 AI_ERR_BUSY: 下行退避 200~400ms 再续发, 帧留在队列不丢 */
        fun notifyDownlinkBusy()
        val supportsAi: Boolean
        val mtu: Int
    }

    data class AiConfig(
        val enabled: Boolean,
        val apiKey: String,
        val systemPrompt: String,
        val ttsVoice: String,
        /** 复刻音色失效回退默认音色时回调（用于清除持久化选择 + 提示用户） */
        val onVoiceFallback: ((invalidVoice: String) -> Unit)? = null,
    )

    /** 对外 UI 状态（APP AI 页/语音页可观察；设备页由 STATE 消息驱动） */
    data class UiState(
        val phase: Int = AiPhaseMachine.PHASE_IDLE,
        val sessionId: Int = 0,
        val turnId: Int = 0,
        val errorCode: Int = 0,
        val userText: String = "",
        val replyText: String = "",
        val active: Boolean = false
    ) {
        val phaseText: String
            get() = when (phase) {
                BleProtocol.AiPhase.LISTEN -> "监听中"
                BleProtocol.AiPhase.THINK -> "思考中"
                BleProtocol.AiPhase.SPEAK -> "说话中"
                BleProtocol.AiPhase.ERROR -> "出错"
                else -> "未连接"
            }
    }

    private sealed class Rx {
        class StateMsg(val data: ByteArray) : Rx()
        class Audio(val data: ByteArray) : Rx()
        class Cloud(val gen: Int, val ev: CloudAiEvent) : Rx()
        class Timeout(val gen: Int) : Rx()
        class Recover(val gen: Int) : Rx()
        data object BleLost : Rx()
    }

    private val rx = Channel<Rx>(RX_CAPACITY)
    private val overflowed = AtomicBoolean(false)

    private val _ui = MutableStateFlow(UiState())
    val uiState: StateFlow<UiState> = _ui.asStateFlow()

    // ---- 以下字段只在消费协程内读写 ----
    private var phase = AiPhaseMachine.PHASE_IDLE
    private var inSession = false
    private var sessionId = 0
    private var mode = 0
    private var cfg: AiConfig? = null
    private var turnId = 0
    private var turnGen = 0

    private var seqExpected = 0
    private var turnFrames = 0
    private var turnBytes = 0
    private var turnCorrupt = false
    private var turnPcm = ByteArrayOutputStream(64 * 1024)

    private var cloudJob: Job? = null
    private var timeoutJob: Job? = null
    private var recoverJob: Job? = null
    private var ttsBegun = false
    /** 本句提交云端的时间点(≈SPEECH_END), 仅用于记录 SPEECH_END→TTS_BEGIN 时延 */
    private var speechEndAtMs = 0L
    private var replyText = StringBuilder()
    private var userText = ""
    /** 本轮是否已上报过失败（管线会对同一失败发两次事件） */
    private val failureLatch = TurnFailureLatch()

    private val ttsResamplers = mutableMapOf<Int, PcmMonoResampler>()
    /** 本轮 TTS 对账: WS 原始字节(24k mono) / 重采样后字节(16k mono)，仅消费协程读写 */
    private var ttsInBytes = 0
    private var ttsInRate = 0
    private var ttsOutBytes = 0

    init {
        scope.launch(Dispatchers.Default) { consume() }
    }

    // ==================== BLE 回调入口（只校验 + 入队） ====================

    fun onStateNotify(value: ByteArray) {
        if (value.size < BleProtocol.AI_MSG_HDR_SIZE) return
        if (BleProtocol.parseAiStateMessage(value) == null) {
            Log.w(TAG, "0x0C04 非法帧 len=${value.size}, 丢弃")
            return
        }
        if (rx.trySend(Rx.StateMsg(value)).isFailure) overflowed.set(true)
    }

    fun onAudioNotify(value: ByteArray) {
        if (!BleProtocol.isVoiceStreamFrame(value)) return
        if (rx.trySend(Rx.Audio(value)).isFailure) overflowed.set(true)
    }

    /** GATT 断开: 会话已不可达，直接回 Idle（重连后由设备重新 SESSION_BEGIN） */
    fun onBleDisconnected() {
        overflowed.set(false)
        rx.trySend(Rx.BleLost)
    }

    private suspend fun consume() {
        for (msg in rx) {
            if (overflowed.getAndSet(false) && inSession) {
                Log.w(TAG, "AI 上行队列溢出, 作废当前轮")
                abortTurn(BleProtocol.AiErr.STREAM_LOSS)
            }
            when (msg) {
                is Rx.StateMsg -> handleStateMessage(msg.data)
                is Rx.Audio -> handleAudio(msg.data)
                is Rx.Cloud -> if (msg.gen == turnGen) handleCloudEvent(msg.ev)
                is Rx.Timeout -> if (msg.gen == turnGen) handleTimeout()
                is Rx.Recover -> if (msg.gen == turnGen) recoverToListening()
                Rx.BleLost -> onBleLost()
            }
        }
    }

    // ==================== 0x0C04 状态消息 ====================

    private suspend fun handleStateMessage(data: ByteArray) {
        val msg = BleProtocol.parseAiStateMessage(data) ?: return
        when (msg.type) {
            BleProtocol.AiStateType.SESSION_BEGIN -> onSessionBegin(msg)
            BleProtocol.AiStateType.SESSION_END -> onSessionEnd()
            BleProtocol.AiStateType.SPEECH_START -> onSpeechStart(msg)
            BleProtocol.AiStateType.SPEECH_END -> onSpeechEnd(msg)
            BleProtocol.AiStateType.MODE_CHANGED -> {
                mode = BleProtocol.aiMsgMode(msg)
                Log.i(TAG, "设备切换模式 mode=$mode")
            }
            BleProtocol.AiStateType.BARGE_IN -> onBargeIn()
            BleProtocol.AiStateType.ERROR -> {
                val code = msg.payload.getOrNull(4)?.toInt()?.and(0xFF) ?: BleProtocol.AiErr.NONE
                if (code == BleProtocol.AiErr.BUSY) {
                    /* 设备忙属于流控提示, 不是本轮失败: 让下行泵退避后继续, 不丢句 */
                    Log.w(TAG, "设备忙(BUSY), 下行退避后续发")
                    transport.notifyDownlinkBusy()
                } else {
                    Log.w(TAG, "设备报错 code=$code")
                    failTurn(code)
                }
            }
            BleProtocol.AiStateType.TTS_DONE -> {
                // 设备播完本轮；APP 在 TTS_END 后已经回到 LISTEN，这里只记录
                Log.i(TAG, "设备 TTS 播完 turn=${BleProtocol.aiMsgTurnId(msg)}")
            }
            else -> Log.w(TAG, "未知 0x0C04 消息 type=0x${msg.type.toString(16)}")
        }
    }

    private suspend fun onSessionBegin(msg: BleProtocol.AiStateMessage) {
        val sid = BleProtocol.aiMsgSessionId(msg)
        if (inSession && sid == sessionId) {
            Log.w(TAG, "重复 SESSION_BEGIN sid=$sid, 重发 ACK")
            ack(sid, true, BleProtocolGen.AI_ACK_OK)
            return
        }
        if (inSession) endSessionLocal(notifyDevice = false)

        if (!transport.supportsAi) {
            Log.w(TAG, "0x0C03/0x0C04 未发现, 拒绝会话")
            ack(sid, false, BleProtocolGen.AI_ACK_UNSUPPORTED)
            return
        }
        if (transport.mtu < 100) {
            Log.w(TAG, "MTU 过小(${transport.mtu}), 拒绝 AI 会话")
            ack(sid, false, BleProtocolGen.AI_ACK_MTU_TOO_SMALL)
            return
        }
        val loaded = runCatching { loadConfig() }.getOrNull()
        if (loaded == null || !loaded.enabled || loaded.apiKey.isBlank()) {
            Log.w(TAG, "云端 AI 未启用/未配置, 拒绝会话")
            ack(sid, false, BleProtocolGen.AI_ACK_BUSY)
            return
        }

        cfg = loaded
        sessionId = sid
        mode = BleProtocol.aiMsgMode(msg)
        inSession = true
        failureLatch.reset()
        phase = AiPhaseMachine.reduce(AiPhaseMachine.PHASE_IDLE, AiPhaseMachine.Event.SESSION_BEGIN)
        transport.setSessionActive(true)
        ack(sid, true, BleProtocolGen.AI_ACK_OK)
        pushState(BleProtocol.AiPhase.LISTEN, 0)
        publish()
        Log.i(TAG, "AI 会话开始 sid=$sid mode=$mode ver=${BleProtocol.aiMsgVer(msg)}")
    }

    private suspend fun onSessionEnd() {
        if (!inSession) return
        Log.i(TAG, "AI 会话结束 sid=$sessionId")
        cancelTurn(flush = true)
        phase = AiPhaseMachine.reduce(phase, AiPhaseMachine.Event.SESSION_END)
        endSessionLocal(notifyDevice = false)
    }

    private fun endSessionLocal(notifyDevice: Boolean) {
        cancelTurn(flush = true)
        if (notifyDevice) transport.sendCtrl(BleProtocol.buildAiCtrlSessionEnd(sessionId, 0))
        inSession = false
        sessionId = 0
        turnId = 0
        ttsBegun = false
        failureLatch.reset()
        transport.setSessionActive(false)
        phase = AiPhaseMachine.PHASE_IDLE
        publish()
    }

    private fun onSpeechStart(msg: BleProtocol.AiStateMessage) {
        if (!inSession) return
        // 播放/思考中新一句 = 隐式打断，先收掉旧回合
        if (phase == BleProtocol.AiPhase.SPEAK) {
            transport.sendCtrl(
                BleProtocol.buildAiCtrlTtsEnd(sessionId, turnId, BleProtocolGen.AI_TTS_END_INTERRUPTED)
            )
        }
        if (phase == BleProtocol.AiPhase.THINK || phase == BleProtocol.AiPhase.SPEAK) {
            cancelTurn(flush = true)
        }
        turnId = BleProtocol.aiMsgTurnId(msg)
        turnGen++
        turnPcm.reset()
        seqExpected = 0
        turnFrames = 0
        turnBytes = 0
        turnCorrupt = false
        ttsBegun = false
        failureLatch.reset()
        speechEndAtMs = 0L
        replyText = StringBuilder()
        userText = ""
        phase = AiPhaseMachine.reduce(phase, AiPhaseMachine.Event.SPEECH_START)
        // 采集上限（含 VAD 断句失败/PTT 忘松手）
        scheduleTimeout(turnGen, BleProtocol.AI_TURN_MAX_MS)
    }

    private suspend fun onSpeechEnd(msg: BleProtocol.AiStateMessage) {
        if (!inSession) return
        val endTurn = BleProtocol.aiMsgTurnId(msg)
        if (endTurn != turnId) {
            Log.w(TAG, "SPEECH_END turn=$endTurn 与当前 $turnId 不符, 忽略")
            return
        }
        val frames = BleProtocol.aiMsgFrames(msg)
        if (phase == BleProtocol.AiPhase.LISTEN && turnFrames > 0) {
            // 没收到 LAST 但帧数到齐: 按完整句提交；否则作废
            if (frames > 0 && frames == turnFrames) {
                finalizeTurn()
            } else {
                abortTurn(BleProtocol.AiErr.STREAM_LOSS)
            }
        } else if (phase == BleProtocol.AiPhase.LISTEN && turnFrames == 0) {
            abortTurn(BleProtocol.AiErr.NO_SPEECH)
        }
    }

    private fun onBargeIn() {
        if (!inSession) return
        Log.i(TAG, "设备打断 BARGE_IN, 停止本轮")
        if (phase == BleProtocol.AiPhase.SPEAK) {
            transport.sendCtrl(
                BleProtocol.buildAiCtrlTtsEnd(sessionId, turnId, BleProtocolGen.AI_TTS_END_INTERRUPTED)
            )
        }
        cancelTurn(flush = true)
        phase = AiPhaseMachine.reduce(phase, AiPhaseMachine.Event.BARGE_IN)
        pushState(BleProtocol.AiPhase.LISTEN, 0)
        publish()
    }

    // ==================== 上行 VS 流 ====================

    private suspend fun handleAudio(data: ByteArray) {
        val h = BleProtocol.parseVoiceStreamHeader(data)
        if (h == null) {
            Log.w(TAG, "VS 头非法, 丢弃")
            if (inSession) failTurn(BleProtocol.AiErr.BAD_FRAME)
            return
        }
        if (!inSession || h.sessionId != sessionId) return

        if (phase != BleProtocol.AiPhase.LISTEN || ttsBegun) {
            if (!h.isFirst) return
            // 缺 SPEECH_START 但收到首帧: 防御性开新句
            if (phase == BleProtocol.AiPhase.THINK || phase == BleProtocol.AiPhase.SPEAK) cancelTurn(flush = true)
            turnId = maxOf(turnId, 0) + 1
            turnGen++
            turnPcm.reset(); seqExpected = 0; turnFrames = 0; turnBytes = 0
            turnCorrupt = false; replyText = StringBuilder(); userText = ""
            scheduleTimeout(turnGen, BleProtocol.AI_TURN_MAX_MS)
        }
        if (turnCorrupt) return
        if (h.seq != seqExpected) {
            Log.w(TAG, "上行 seq 缺口 expect=$seqExpected got=${h.seq}, 作废本句")
            turnCorrupt = true
            abortTurn(BleProtocol.AiErr.STREAM_LOSS)
            return
        }
        seqExpected = (h.seq + 1) and 0xFFFF
        val pcm = data.copyOfRange(BleProtocol.VS_HDR_SIZE, data.size)
        turnPcm.write(pcm)
        turnBytes += pcm.size
        turnFrames++
        if (turnBytes > BleProtocol.AI_TURN_MAX_BYTES) {
            Log.w(TAG, "单句超过 ${BleProtocol.AI_TURN_MAX_BYTES}B, 作废")
            abortTurn(BleProtocol.AiErr.TIMEOUT)
            return
        }
        if (h.isLast) {
            finalizeTurn()
        }
    }

    /** 句尾到达：提交云端。phase LISTEN → THINK */
    private suspend fun finalizeTurn() {
        if (phase == BleProtocol.AiPhase.THINK || phase == BleProtocol.AiPhase.SPEAK) return
        timeoutJob?.cancel()
        val pcm = turnPcm.toByteArray()
        if (pcm.isEmpty()) {
            abortTurn(BleProtocol.AiErr.NO_SPEECH)
            return
        }
        phase = AiPhaseMachine.reduce(phase, AiPhaseMachine.Event.SPEECH_LAST)
        pushState(BleProtocol.AiPhase.THINK, 0)
        publish()
        // 本句提交云端 ≈ SPEECH_END 时刻; 仅记录时延, 不影响流程
        speechEndAtMs = SystemClock.elapsedRealtime()
        startCloud(turnGen, pcm)
        scheduleTimeout(turnGen, BleProtocolGen.AI_THINK_TIMEOUT_MS)
    }

    private fun startCloud(gen: Int, pcm: ByteArray) {
        val c = cfg ?: return
        cloudJob?.cancel()
        cloudJob = scope.launch(Dispatchers.IO) {
            Log.i(TAG, "提交云端 gen=$gen turn=$turnId bytes=${pcm.size}")
            val flow = pipeline.runOnce(
                apiKey = c.apiKey,
                audioPcm = pcm,
                audioSampleRate = BleProtocol.VS_SAMPLE_RATE,
                audioChannels = BleProtocol.VS_CHANNELS,
                systemPrompt = c.systemPrompt,
                ttsVoice = c.ttsVoice
            )
            flow.collect { ev -> rx.send(Rx.Cloud(gen, ev)) }
        }
    }

    // ==================== 云端事件 ====================

    private suspend fun handleCloudEvent(ev: CloudAiEvent) {
        when (ev) {
            CloudAiEvent.AsrStarted -> Unit
            is CloudAiEvent.AsrResult -> {
                if (ev.final) {
                    userText = ev.text
                    if (ev.text.isBlank()) {
                        Log.w(TAG, "ASR 空结果")
                        failTurn(BleProtocol.AiErr.NO_SPEECH)
                    }
                }
            }
            is CloudAiEvent.AsrFailed -> failTurn(BleProtocol.AiErr.ASR_FAIL)
            CloudAiEvent.LlmThinking -> {
                if (phase == BleProtocol.AiPhase.THINK) publish()
            }
            is CloudAiEvent.LlmDelta -> {
                replyText.append(ev.deltaText)
                publish()
            }
            is CloudAiEvent.LlmFinished -> {
                Log.i(TAG, "LLM 完成 len=${ev.finalText.length}")
                publish()
            }
            is CloudAiEvent.LlmFailed -> failTurn(BleProtocol.AiErr.LLM_FAIL)

            CloudAiEvent.TtsStarted -> {
                if (phase != BleProtocol.AiPhase.THINK && phase != BleProtocol.AiPhase.SPEAK) return
                timeoutJob?.cancel()
                if (!ttsBegun) {
                    ttsBegun = true
                    ttsResamplers.clear()
                    resetTtsReconciliation()
                    transport.sendCtrl(BleProtocol.buildAiCtrlTtsBegin(sessionId, turnId))
                    if (speechEndAtMs > 0) {
                        DiagLog.i(TAG, "时延: SPEECH_END→TTS_BEGIN ${SystemClock.elapsedRealtime() - speechEndAtMs}ms")
                    }
                    phase = AiPhaseMachine.reduce(phase, AiPhaseMachine.Event.TTS_STARTED)
                    phase = BleProtocol.AiPhase.THINK
                }
            }
            is CloudAiEvent.TtsPcmChunk -> {
                if (!ttsBegun) {
                    // 防御: 没收到 TtsStarted 也先开流
                    ttsBegun = true
                    ttsResamplers.clear()
                    resetTtsReconciliation()
                    transport.sendCtrl(BleProtocol.buildAiCtrlTtsBegin(sessionId, turnId))
                    if (speechEndAtMs > 0) {
                        DiagLog.i(TAG, "时延: SPEECH_END→首帧音频 ${SystemClock.elapsedRealtime() - speechEndAtMs}ms")
                    }
                }
                if (phase != BleProtocol.AiPhase.SPEAK) {
                    phase = BleProtocol.AiPhase.SPEAK
                    pushState(BleProtocol.AiPhase.SPEAK, 0)
                    publish()
                }
                scheduleTimeout(turnGen, BleProtocolGen.AI_SPEAK_STALL_MS)
                if (ttsInRate == 0) ttsInRate = ev.sampleRate
                ttsInBytes += ev.pcm.size
                val pcm16k = to16kMono(ev)
                ttsOutBytes += pcm16k.size
                if (pcm16k.isNotEmpty()) transport.sendPcm(sessionId, pcm16k, last = false)
            }
            CloudAiEvent.TtsFinished -> finishTts()
            is CloudAiEvent.TtsVoiceFallback -> {
                Log.w(TAG, "复刻音色 ${ev.invalidVoice} 失效, 已回退 ${ev.fallbackVoice}: ${ev.reason}")
                // 本会话后续轮次直接使用默认音色；持久化由上层回调清除
                cfg = cfg?.copy(ttsVoice = ev.fallbackVoice)
                cfg?.onVoiceFallback?.invoke(ev.invalidVoice)
            }
            is CloudAiEvent.TtsFailed -> {
                transport.flush()
                transport.sendCtrl(
                    BleProtocol.buildAiCtrlTtsEnd(sessionId, turnId, BleProtocolGen.AI_TTS_END_FAILED)
                )
                ttsBegun = false
                failTurn(BleProtocol.AiErr.TTS_FAIL)
            }
            is CloudAiEvent.AllDone -> {
                Log.i(TAG, "整轮完成 ${ev.totalMs}ms")
                if (phase == BleProtocol.AiPhase.SPEAK) finishTts()
                publish()
            }
            is CloudAiEvent.AllFailed -> {
                failTurn(aiCodeForCloudFailure(ev.stage))
            }
        }
    }

    private fun finishTts() {
        if (!ttsBegun) return
        timeoutJob?.cancel()
        /* 对账第一段: WS 原始字节 → 16k 单声道重采样字节。
         * 24k→16k 理论比为 2/3（线性插值尾部允许少 1 个采样点 = 2B）。 */
        if (ttsInBytes > 0) {
            val expect = if (ttsInRate == 24_000) ttsInBytes * 2 / 3 else ttsInBytes
            DiagLog.i(
                TAG,
                "TTS 下行重采样: WS=${ttsInBytes}B@${ttsInRate}Hz → 16k=${ttsOutBytes}B " +
                    "(理论 ${expect}B, 差 ${ttsOutBytes - expect}B)"
            )
        }
        // 空块 + last=true: 通知下行泵把已累积尾部打上 LAST
        transport.sendPcm(sessionId, ByteArray(0), last = true)
        transport.sendCtrl(
            BleProtocol.buildAiCtrlTtsEnd(sessionId, turnId, BleProtocolGen.AI_TTS_END_OK)
        )
        ttsBegun = false
        failureLatch.reset()
        phase = AiPhaseMachine.reduce(phase, AiPhaseMachine.Event.TTS_FINISHED)
        pushState(BleProtocol.AiPhase.LISTEN, 0)
        publish()
    }

    /** 每轮 TtsStarted 复位对账计数与重采样器状态 */
    private fun resetTtsReconciliation() {
        ttsInBytes = 0
        ttsInRate = 0
        ttsOutBytes = 0
    }

    /** 24k/16k 单声道 → 16k 单声道；每轮 TtsStarted 已清空重采样器状态 */
    private fun to16kMono(ev: CloudAiEvent.TtsPcmChunk): ByteArray {
        if (ev.channels != 1) {
            Log.w(TAG, "TTS 声道数=${ev.channels} 非单声道, 丢弃该块")
            return ByteArray(0)
        }
        if (ev.sampleRate == BleProtocol.VS_SAMPLE_RATE) return ev.pcm
        val r = ttsResamplers.getOrPut(ev.sampleRate) {
            PcmMonoResampler(ev.sampleRate, BleProtocol.VS_SAMPLE_RATE)
        }
        return r.resample(ev.pcm)
    }

    // ==================== 失败 / 超时 / 恢复 ====================

    private fun handleTimeout() {
        when (phase) {
            BleProtocol.AiPhase.THINK -> failTurn(BleProtocol.AiErr.TIMEOUT)
            BleProtocol.AiPhase.SPEAK -> {
                transport.sendCtrl(
                    BleProtocol.buildAiCtrlTtsEnd(sessionId, turnId, BleProtocolGen.AI_TTS_END_TIMEOUT)
                )
                failTurn(BleProtocol.AiErr.TIMEOUT)
            }
            else -> abortTurn(BleProtocol.AiErr.TIMEOUT)
        }
        // 恢复由 failTurn/abortTurn 内部的 ERROR_HOLD 定时完成
    }

    /** 中断本轮（含打断/丢帧/超长）: 清缓冲、取消云端、回 LISTEN */
    private fun abortTurn(code: Int) {
        if (!inSession) return
        if (!failureLatch.mark()) {
            Log.d(TAG, "本轮已上报失败, 忽略重复 code=$code")
            return
        }
        val before = phase
        cancelTurn(flush = true)
        phase = AiPhaseMachine.reduce(phase, AiPhaseMachine.Event.FAIL)
        pushState(BleProtocol.AiPhase.ERROR, code)
        pushUiError(code)
        Log.w(TAG, "本轮作废 code=$code (${BleProtocol.aiErrorText(code)}), phase=$before → ERROR")
        // 采集阶段的失败不打断会话，短暂展示错误后回监听
        scheduleRecover()
    }

    private fun failTurn(code: Int) {
        if (!inSession) return
        if (!failureLatch.mark()) {
            Log.d(TAG, "本轮已上报失败, 忽略重复 code=$code")
            return
        }
        val before = phase
        cancelTurn(flush = true)
        phase = AiPhaseMachine.reduce(phase, AiPhaseMachine.Event.FAIL)
        pushState(BleProtocol.AiPhase.ERROR, code)
        pushUiError(code)
        Log.w(TAG, "本轮失败 code=$code (${BleProtocol.aiErrorText(code)}), phase=$before → ERROR")
        scheduleRecover()
    }

    private fun scheduleRecover() {
        recoverJob?.cancel()
        val gen = turnGen
        recoverJob = scope.launch {
            delay(ERROR_HOLD_MS)
            rx.send(Rx.Recover(gen))
        }
    }

    private fun recoverToListening() {
        if (!inSession) return
        phase = AiPhaseMachine.reduce(phase, AiPhaseMachine.Event.RECOVER)
        pushState(BleProtocol.AiPhase.LISTEN, 0)
        publish()
    }

    /** 取消云端 + 清下行；不改变 inSession（会话失败可恢复） */
    private fun cancelTurn(flush: Boolean) {
        cloudJob?.cancel()
        cloudJob = null
        runCatching { pipeline.cancelCurrent() }
        timeoutJob?.cancel()
        timeoutJob = null
        ttsBegun = false
        if (flush) transport.flush()
    }

    private fun onBleLost() {
        if (!inSession) return
        Log.w(TAG, "BLE 断开, 清理 AI 会话")
        cancelTurn(flush = true)
        phase = AiPhaseMachine.reduce(phase, AiPhaseMachine.Event.BLE_LOST)
        endSessionLocal(notifyDevice = false)
        recoverJob?.cancel()
    }

    // ==================== 下行/状态 ====================

    private fun ack(sid: Int, ok: Boolean, reason: Int) {
        transport.sendCtrl(
            BleProtocol.buildAiCtrlSessionAck(sid, ok, reason)
        )
    }

    private fun pushState(phaseNow: Int, code: Int) {
        if (sessionId == 0) return
        transport.sendCtrl(
            BleProtocol.buildAiCtrlState(sessionId, turnId, phaseNow, code)
        )
    }

    private fun pushUiError(code: Int) {
        _ui.value = _ui.value.copy(
            phase = BleProtocol.AiPhase.ERROR,
            errorCode = code,
            active = inSession,
            sessionId = sessionId,
            turnId = turnId,
            userText = userText,
            replyText = replyText.toString()
        )
        Log.w(TAG, "AI 本轮失败: ${BleProtocol.aiErrorText(code)} (code=$code)")
    }

    private fun publish() {
        _ui.value = _ui.value.copy(
            phase = phase,
            sessionId = sessionId,
            turnId = turnId,
            active = inSession,
            userText = userText,
            replyText = replyText.toString()
        )
    }

    // ==================== 定时器 ====================

    private fun scheduleTimeout(gen: Int, ms: Long) {
        timeoutJob?.cancel()
        timeoutJob = scope.launch {
            delay(ms)
            rx.send(Rx.Timeout(gen))
        }
    }
}
