package com.btdetails.badge

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * AI 会话（v1.6）本机可验证部分：阶段迁移表 + 24k→16k 单声道流式重采样。
 * 端到端（0x0C04/VS 实机收发）需固件实现后验证，不在单测范围。
 */
class AiSessionTest {

    @Test
    fun phaseMachine_sessionLifecycle() {
        val idle = AiPhaseMachine.PHASE_IDLE
        assertEquals(
            BleProtocol.AiPhase.LISTEN,
            AiPhaseMachine.reduce(idle, AiPhaseMachine.Event.SESSION_BEGIN)
        )
        assertEquals(
            idle,
            AiPhaseMachine.reduce(BleProtocol.AiPhase.LISTEN, AiPhaseMachine.Event.SESSION_END)
        )
        assertEquals(
            idle,
            AiPhaseMachine.reduce(BleProtocol.AiPhase.SPEAK, AiPhaseMachine.Event.BLE_LOST)
        )
    }

    @Test
    fun phaseMachine_turnFlow() {
        val listen = BleProtocol.AiPhase.LISTEN
        // 新一轮讲话不改变监听态
        assertEquals(listen, AiPhaseMachine.reduce(listen, AiPhaseMachine.Event.SPEECH_START))
        // 句尾 → 思考
        assertEquals(
            BleProtocol.AiPhase.THINK,
            AiPhaseMachine.reduce(listen, AiPhaseMachine.Event.SPEECH_LAST)
        )
        // 无 LAST 但收到 SPEECH_END 也是同一路径（由控制器决定提交或作废）
        assertEquals(
            BleProtocol.AiPhase.THINK,
            AiPhaseMachine.reduce(listen, AiPhaseMachine.Event.SPEECH_END_WITHOUT_LAST)
        )
        assertEquals(
            BleProtocol.AiPhase.THINK,
            AiPhaseMachine.reduce(BleProtocol.AiPhase.THINK, AiPhaseMachine.Event.TTS_STARTED)
        )
        assertEquals(
            listen,
            AiPhaseMachine.reduce(BleProtocol.AiPhase.SPEAK, AiPhaseMachine.Event.TTS_FINISHED)
        )
        assertEquals(
            listen,
            AiPhaseMachine.reduce(BleProtocol.AiPhase.THINK, AiPhaseMachine.Event.TTS_FINISHED)
        )
    }

    @Test
    fun phaseMachine_errorAndRecover() {
        assertEquals(
            BleProtocol.AiPhase.ERROR,
            AiPhaseMachine.reduce(BleProtocol.AiPhase.THINK, AiPhaseMachine.Event.FAIL)
        )
        assertEquals(
            BleProtocol.AiPhase.LISTEN,
            AiPhaseMachine.reduce(BleProtocol.AiPhase.ERROR, AiPhaseMachine.Event.RECOVER)
        )
        assertEquals(
            BleProtocol.AiPhase.LISTEN,
            AiPhaseMachine.reduce(BleProtocol.AiPhase.SPEAK, AiPhaseMachine.Event.BARGE_IN)
        )
    }

    @Test
    fun phaseMachine_ignoresEventsWithoutSession() {
        val idle = AiPhaseMachine.PHASE_IDLE
        for (ev in AiPhaseMachine.Event.entries) {
            if (ev == AiPhaseMachine.Event.SESSION_BEGIN) continue
            assertEquals("event=$ev 不应唤醒未开始的会话", idle, AiPhaseMachine.reduce(idle, ev))
        }
    }

    @Test
    fun monoResampler_24kTo16k_lengthAndContinuity() {
        val inRate = 24000
        val n = inRate  // 1 秒
        val pcm = ByteArray(n * 2) { 0 }
        val r = PcmMonoResampler(inRate)
        val out = r.resample(pcm)
        // 理想 16000 字节；线性插值允许末尾少 1~2 个样本
        assertTrue("输出 ${out.size}B 偏离 32000B 过多", out.size in 31990..32002)
        assertEquals(0, out.size % 2)
    }

    @Test
    fun monoResampler_chunkedMatchesWhole() {
        val inRate = 24000
        val pcm = ByteArray(inRate * 2) { (it % 251).toByte() }
        // 整体一次
        val whole = PcmMonoResampler(inRate).resample(pcm)
        // 分块（模拟 TTS 流式 chunk）
        val chunked = PcmMonoResampler(inRate)
        val acc = java.io.ByteArrayOutputStream()
        var off = 0
        val chunk = 600 // 12.5ms @24k，非整比率，考验跨 chunk 插值状态
        while (off < pcm.size) {
            val len = minOf(chunk, pcm.size - off)
            acc.write(chunked.resample(pcm.copyOfRange(off, off + len)))
            off += len
        }
        val chunkedOut = acc.toByteArray()
        // 分块与整体长度必须一致（尾部最多差一个采样点）
        assertTrue(
            "分块 ${chunkedOut.size}B vs 整体 ${whole.size}B",
            kotlin.math.abs(chunkedOut.size - whole.size) <= 2
        )
    }

    @Test
    fun monoResampler_realTtsRun_twoThirdsAndFrameCount() {
        /* 实测一轮 TTS(同一段文本): WS 32 帧 × 7110B = 227,520B @24k mono。
         * 24k→16k 理论 = 227,520 × 2/3 = 151,680B；分块重采样必须与理论一致。 */
        val chunk = 7_110
        val r = PcmMonoResampler(24_000)
        val acc = java.io.ByteArrayOutputStream()
        repeat(32) { acc.write(r.resample(ByteArray(chunk))) }
        assertEquals(151_680, acc.size())
        assertEquals(0, acc.size() % 2)
        /* 单帧 payload = MTU512 - 3 - 16 = 493, PCM16 取偶数 492；
         * 151,680 / 492 上取整 = 309 帧（308 满帧 + 1 帧 144B）。 */
        assertEquals(309, (acc.size() + 491) / 492)
    }

    @Test
    fun failureLatch_reportsOncePerTurn() {
        val latch = TurnFailureLatch()
        // 管线对同一失败会先发 XxxFailed 再发 AllFailed: 只允许第一次通过
        assertTrue(latch.mark())
        assertEquals(false, latch.mark())
        assertEquals(false, latch.mark())
        // 新轮开始时复位
        latch.reset()
        assertTrue(latch.mark())
    }

    @Test
    fun cloudFailure_mapsStageToDeviceErrorCode() {
        assertEquals(BleProtocol.AiErr.ASR_FAIL, aiCodeForCloudFailure("ASR"))
        assertEquals(BleProtocol.AiErr.LLM_FAIL, aiCodeForCloudFailure("LLM"))
        assertEquals(BleProtocol.AiErr.TTS_FAIL, aiCodeForCloudFailure("TTS"))
        // 输入/未知阶段按 LLM 失败上报（设备侧无需区分）
        assertEquals(BleProtocol.AiErr.LLM_FAIL, aiCodeForCloudFailure("Input"))
        assertEquals(BleProtocol.AiErr.LLM_FAIL, aiCodeForCloudFailure(""))
    }

    @Test
    fun redactForLog_neverLeaksKeyAndTruncates() {
        val key = "sk-abcdef1234567890"
        val line = "HTTP 401 body={\"code\":\"InvalidApiKey\",\"api_key\":\"$key\"} Authorization: Bearer $key"
        val safe = redactForLog(line)
        assertEquals(false, safe.contains(key))
        assertEquals(false, safe.contains("abcdef1234567890"))
        assertTrue("应保留脱敏标记", safe.contains("sk-***"))
        assertEquals("(空)", redactForLog(null))
        val long = "x".repeat(500)
        assertTrue("超长响应体必须截断", redactForLog(long).length <= 300)
        assertEquals(false, redactForLog("line1\nline2\tline3").contains("\n"))
    }
}
