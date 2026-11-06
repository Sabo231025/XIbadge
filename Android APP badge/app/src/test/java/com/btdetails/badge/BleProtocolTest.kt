package com.btdetails.badge

import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * BLE 协议帧构建单元测试。
 * 协议真源: tools/ble_protocol.json (固件 ble_protocol.h 同步, v1.3)。
 * CRC32 参考值: 标准 CRC-32/ISO-HDLC, "123456789" → 0xCBF43926。
 */
class BleProtocolTest {

    @Test
    fun crc32_knownVector() {
        assertEquals(0xCBF43926.toInt(), BleProtocol.Crc32.calc("123456789".toByteArray()))
        assertEquals(0, BleProtocol.Crc32.calc(ByteArray(0)))
    }

    @Test
    fun crc32_writeLe_littleEndian() {
        val buf = ByteArray(4)
        BleProtocol.Crc32.writeLe(0x12345678, buf, 0)
        assertArrayEquals(byteArrayOf(0x78, 0x56, 0x34, 0x12), buf)
    }

    @Test
    fun imageHeader_layout_matchesFirmware() {
        // 固件按 value[23]<<16|value[24]<<8|value[25] 大端读长度, 文件名 22B
        val h = BleProtocol.buildHeader("a.jpg", 12345)
        assertEquals(26, h.size)
        assertEquals(BleProtocol.TYPE_IMAGE_HEADER.toByte(), h[0])
        assertEquals(0x00, h[23].toInt() and 0xFF)   // 12345 = 0x3039
        assertEquals(0x30, h[24].toInt() and 0xFF)
        assertEquals(0x39, h[25].toInt() and 0xFF)
        assertEquals("a.jpg", h.copyOfRange(1, 6).toString(Charsets.US_ASCII))   /* 余下 17B 为 0 填充 */
    }

    @Test
    fun imageTransferPackets_headerDataCrcTrailer() {
        // v1.3 组合式: buildHeaderV13 + buildDataPacket×N + buildImageCrcTrailer
        val data = ByteArray(1500) { (it % 251).toByte() }
        val header = BleProtocol.buildHeaderV13("x.jpg", data.size)
        assertEquals(27, header.size)  // [type][flags][name 22][len 3]
        val payload = 500
        val packets = mutableListOf<ByteArray>(header)
        var off = 0; var seq = 0
        while (off < data.size) {
            val n = minOf(payload, data.size - off)
            packets.add(BleProtocol.buildDataPacket(seq, off + n >= data.size, data, off, n))
            off += n; seq++
        }
        packets.add(BleProtocol.buildImageCrcTrailer(data))
        // 头包 + 3 数据包(1500/500) + CRC 尾包 = 5
        assertEquals(5, packets.size)
        assertEquals(BleProtocol.TYPE_IMAGE_HEADER.toByte(), packets[0][0])
        assertEquals(0, packets[1][0].toInt()); assertEquals(0, packets[1][1].toInt())
        assertEquals(1, packets[2][0].toInt()); assertEquals(0, packets[2][1].toInt())
        assertEquals(2, packets[3][0].toInt()); assertEquals(1, packets[3][1].toInt())   /* 1500/500 = 3 包, 第 3 包即 end */
        val trailer = packets[4]
        assertEquals(6, trailer.size)
        assertEquals(BleProtocol.TYPE_IMAGE_CRC.toByte(), trailer[0])
        assertEquals(BleProtocol.TYPE_IMAGE_CRC.toByte(), trailer[1])
        val want = BleProtocol.Crc32.calc(data)
        assertEquals(want.toByte(), trailer[2])
        assertEquals((want shr 8).toByte(), trailer[3])
        assertEquals((want shr 16).toByte(), trailer[4])
        assertEquals((want shr 24).toByte(), trailer[5])
    }

    @Test
    fun voiceFrame_totalLen_isPcmOnly() {
        // 固件 ble.h: total_len = 纯 PCM 字节数(不含 10B 头)
        val pcm = ByteArray(100) { 7 }
        val f = BleProtocol.buildVoiceFrame(pcm, 44100, 2, totalPcmLen = 500)
        assertEquals(110, f.size)
        assertEquals(0x56.toByte(), f[0]); assertEquals(0x41.toByte(), f[1])
        val total = (f[2].toInt() and 0xFF) or ((f[3].toInt() and 0xFF) shl 8) or
                ((f[4].toInt() and 0xFF) shl 16) or ((f[5].toInt() and 0xFF) shl 24)
        assertEquals(500, total)   // 首包必须声明整段 PCM 长度, 与固件重组逻辑一致
    }

    @Test
    fun configPacket_crcCoversCmdLenPayload() {
        val p = BleProtocol.buildConfigPacket(BleProtocol.ConfigCmd.BEEP, byteArrayOf(0x2C, 0x01))
        // [cmd][len][payload][crc32 LE]
        assertEquals(2 + 2 + 4, p.size)
        assertEquals(BleProtocol.ConfigCmd.BEEP.toByte(), p[0])
        assertEquals(2, p[1].toInt())
        val want = BleProtocol.Crc32.calc(p, 0, 4)
        assertEquals(want, (p[4].toInt() and 0xFF) or ((p[5].toInt() and 0xFF) shl 8) or
                ((p[6].toInt() and 0xFF) shl 16) or ((p[7].toInt() and 0xFF) shl 24))
    }

    @Test
    fun wifiCfgPacket_ssidLenPrefixed() {
        val p = BleProtocol.buildWifiCfgPacket("MyWiFi", "pass123")
        assertEquals(1 + 6 + 7, p.size)
        assertEquals(6, p[0].toInt())
        assertEquals("MyWiFi", p.copyOfRange(1, 7).toString(Charsets.UTF_8))
        assertEquals("pass123", p.copyOfRange(7, 14).toString(Charsets.UTF_8))
    }

    @Test
    fun timeSyncPacket_8ByteLittleEndian() {
        val ts = 0x6729ABCD1234L
        val p = BleProtocol.buildTimeSyncPacket(ts)
        assertEquals(8, p.size)
        var back = 0L
        for (i in 0 until 8) back = back or ((p[i].toLong() and 0xFF) shl (8 * i))
        assertEquals(ts, back)
    }

    // OTA 固件升级相关的 START 包测试已于 2026-11-04 整体下线（仅保留 USB 烧录）。

    @Test
    fun dataPacket_seqWrapsAt256() {
        // 300 包 > 256, 验证 seq 按调用方回绕语义 (seq & 0xFF)
        val payload = ByteArray(300) { 5 }
        val p255 = BleProtocol.buildDataPacket(255, false, payload, 0, 100)
        val p0 = BleProtocol.buildDataPacket(256, false, payload, 0, 100)   // 256 & 0xFF = 0
        assertEquals(255, p255[0].toInt() and 0xFF)
        assertEquals(0, p0[0].toInt() and 0xFF)
    }

    // ==================== v1.4 NFC 0x1202 分片写入 ====================

    @Test
    fun nfcChunkFrame_littleEndianHeaderLayout() {
        // 帧头: 'B' '1' ver flags | session(u16 LE) | seq(u16 LE) | total(u32 LE) | chunk_len(u16 LE)
        val payload = byteArrayOf(0x11, 0x22, 0x33, 0x44)
        val pkt = BleProtocol.buildNfcChunkFrame(
            sessionId = 0x1234,
            seq = 0x0007,
            totalLen = 1000,          // 0x000003E8
            payload = payload,
            payloadOffset = 0,
            payloadLen = payload.size,
            last = true
        )
        assertEquals(14 + 4, pkt.size)
        assertEquals(0x42, pkt[0].toInt())                  // 'B'
        assertEquals(0x31, pkt[1].toInt())                  // '1'
        assertEquals(1, pkt[2].toInt())                     // ver
        assertEquals(1, pkt[3].toInt())                     // LAST
        assertEquals(0x34, pkt[4].toInt() and 0xFF)         // session 低字节在前
        assertEquals(0x12, pkt[5].toInt() and 0xFF)
        assertEquals(0x07, pkt[6].toInt() and 0xFF)         // seq 低字节在前
        assertEquals(0x00, pkt[7].toInt() and 0xFF)
        assertEquals(0xE8.toInt() and 0xFF, pkt[8].toInt() and 0xFF)   // total 低字节在前
        assertEquals(0x03, pkt[9].toInt() and 0xFF)
        assertEquals(0x00, pkt[10].toInt() and 0xFF)
        assertEquals(0x00, pkt[11].toInt() and 0xFF)
        assertEquals(0x04, pkt[12].toInt() and 0xFF)        // chunk_len = 4
        assertEquals(0x00, pkt[13].toInt() and 0xFF)
        assertArrayEquals(payload, pkt.copyOfRange(14, 18))
    }

    @Test
    fun nfcChunkMaxPayload_isMtuMinus17() {
        // MTU512 → 495B; MTU247 → 230B; 未协商(23) → 6B（BLE 默认 ATT MTU，保守值）
        assertEquals(495, BleProtocol.nfcChunkMaxPayload(512))
        assertEquals(230, BleProtocol.nfcChunkMaxPayload(247))
        assertEquals(6, BleProtocol.nfcChunkMaxPayload(23))
    }

    @Test
    fun nfcChunk_lastFlagOnlyOnFinalSlice() {
        val frame = BleProtocol.buildNfcFileFrame(
            "nfc_map.txt".toByteArray(Charsets.UTF_8),
            ByteArray(10) { it.toByte() }
        )
        val chunkMax = 3
        val packets = mutableListOf<ByteArray>()
        var offset = 0
        var seq = 0
        while (offset < frame.size) {
            val n = minOf(chunkMax, frame.size - offset)
            packets.add(
                BleProtocol.buildNfcChunkFrame(
                    sessionId = 1,
                    seq = seq,
                    totalLen = frame.size,
                    payload = frame,
                    payloadOffset = offset,
                    payloadLen = n,
                    last = offset + n >= frame.size
                )
            )
            offset += n
            seq++
        }
        assertTrue(packets.size > 1)
        packets.dropLast(1).forEach { assertEquals(0, it[3].toInt() and 0xFF) }
        assertEquals(1, packets.last()[3].toInt() and BleProtocolGen.NFC_CHUNK_FLAG_LAST)
        // 每片 chunk_len 必须等于实际 payload 长度
        val lastLen = packets.last().size - BleProtocolGen.NFC_CHUNK_HDR_SIZE
        assertEquals(lastLen, packets.last()[12].toInt() and 0xFF)
    }

    @Test
    fun nfcChunkAbortFrame_flagsAndSession() {
        val pkt = BleProtocol.buildNfcChunkAbort(0xABCD)
        assertEquals(14, pkt.size)
        assertEquals(0x42, pkt[0].toInt())
        assertEquals(0x31, pkt[1].toInt())
        assertEquals(1, pkt[2].toInt())
        assertEquals(BleProtocolGen.NFC_CHUNK_FLAG_ABORT, pkt[3].toInt() and 0xFF)
        assertEquals(0xCD, pkt[4].toInt() and 0xFF)
        assertEquals(0xAB, pkt[5].toInt() and 0xFF)
        assertEquals(0, pkt[12].toInt() and 0xFF)
        assertEquals(0, pkt[13].toInt() and 0xFF)
    }

    @Test
    fun nfcChunkRetryPolicy_seqBusyAndTerminal() {
        assertEquals(BleProtocol.NfcChunkRetry.IMMEDIATE,
            BleProtocol.nfcChunkRetryDecision(BleProtocolGen.NFCEDIT_ERR_SEQ, attemptsSoFar = 0))
        assertEquals(BleProtocol.NfcChunkRetry.AFTER_BUSY_BACKOFF,
            BleProtocol.nfcChunkRetryDecision(BleProtocolGen.NFCEDIT_ERR_BUSY, attemptsSoFar = 1))
        assertEquals(BleProtocol.NfcChunkRetry.IMMEDIATE,
            BleProtocol.nfcChunkRetryDecision(BleProtocolGen.NFCEDIT_ERR_TIMEOUT, attemptsSoFar = 0))
        // 版本不支持 / 路径非法：重发无意义
        assertEquals(BleProtocol.NfcChunkRetry.NONE,
            BleProtocol.nfcChunkRetryDecision(BleProtocolGen.NFCEDIT_ERR_VER, attemptsSoFar = 0))
        assertEquals(BleProtocol.NfcChunkRetry.NONE,
            BleProtocol.nfcChunkRetryDecision(BleProtocolGen.NFCEDIT_ERR_PATH, attemptsSoFar = 0))
        // 累计 2 次重发后必须终止
        assertEquals(BleProtocol.NfcChunkRetry.NONE,
            BleProtocol.nfcChunkRetryDecision(BleProtocolGen.NFCEDIT_ERR_SEQ, attemptsSoFar = 2))
    }

    @Test
    fun bleCaps_parseMissingAsUnknown() {
        val json = """{"fw":"1.4","ver":"v1.4.0","ble_caps":1,"nfc":true}"""
        assertEquals(1, BleProtocol.parseBleCaps(json))
        assertEquals(3, BleProtocol.parseBleCaps("""{"ble_caps": 3}"""))
        assertEquals(0, BleProtocol.parseBleCaps("""{"ble_caps":0}"""))
        // 缺失/非法必须返回 -1（未知），调用方不得据此启用分片
        assertEquals(-1, BleProtocol.parseBleCaps("""{"fw":"1.3"}"""))
        assertEquals(-1, BleProtocol.parseBleCaps(null))
        assertEquals(-1, BleProtocol.parseBleCaps(""))
    }

    @Test
    fun nfcFileFrame_lengthFields() {
        val content = ByteArray(5) { 0x5A }
        val name = "nfc_map.txt".toByteArray(Charsets.UTF_8)   // 11B
        val frame = BleProtocol.buildNfcFileFrame(name, content)
        assertEquals(4 + name.size + 4 + content.size, frame.size)
        assertEquals(name.size, frame[0].toInt() and 0xFF)
        assertEquals(content.size, frame[4 + name.size].toInt() and 0xFF)
    }

    // ==================== v1.6 AI 对话流式语音 / 会话协议 ====================

    @Test
    fun voiceStreamFrame_buildAndParseRoundTrip() {
        val pcm = ByteArray(320) { (it % 127).toByte() }
        val f = BleProtocol.buildVoiceStreamFrame(
            sessionId = 0x12345678, seq = 7, pcm = pcm, first = true, last = false
        )
        assertEquals(BleProtocol.VS_HDR_SIZE + 320, f.size)
        assertEquals(BleProtocolGen.VS_MAGIC0, f[0].toInt() and 0xFF)   // 'V'
        assertEquals(BleProtocolGen.VS_MAGIC1, f[1].toInt() and 0xFF)   // 'S'
        val h = BleProtocol.parseVoiceStreamHeader(f)!!
        assertEquals(0x12345678, h.sessionId)
        assertEquals(7, h.seq)
        assertTrue(h.isFirst)
        assertTrue(!h.isLast)
        assertEquals(320, h.payloadLen)
        assertEquals(BleProtocol.VS_SAMPLE_RATE, h.sampleRate)
        assertEquals(1, h.channels)
        assertEquals(0, h.codec)
        assertArrayEquals(pcm, f.copyOfRange(BleProtocol.VS_HDR_SIZE, f.size))
    }

    @Test
    fun voiceStreamHeader_rejectsMalformed() {
        val pcm = ByteArray(320)
        val good = BleProtocol.buildVoiceStreamFrame(1, 0, pcm, first = true, last = true)
        // 截断
        assertNull(BleProtocol.parseVoiceStreamHeader(good.copyOfRange(0, 10)))
        // payload_len 与尾部不符（丢片/拼接错位）
        val badLen = good.copyOf(); badLen[9] = (321 and 0xFF).toByte(); badLen[10] = 1
        assertNull(BleProtocol.parseVoiceStreamHeader(badLen))
        // 采样率/声道/编解码不符
        val badSr = good.copyOf(); badSr[11] = 44.toByte(); badSr[12] = 0xAC.toByte()   // 44100
        assertNull(BleProtocol.parseVoiceStreamHeader(badSr))
        val badCh = good.copyOf(); badCh[13] = 2.toByte()
        assertNull(BleProtocol.parseVoiceStreamHeader(badCh))
        val badCodec = good.copyOf(); badCodec[14] = 3.toByte()
        assertNull(BleProtocol.parseVoiceStreamHeader(badCodec))
        // 奇数字节 PCM16 非法
        val odd = good.copyOf(good.size - 1)
        assertNull(BleProtocol.parseVoiceStreamHeader(odd))
    }

    @Test
    fun voiceStream_detectsNewFrameAgainstLegacyVa() {
        val vs = BleProtocol.buildVoiceStreamFrame(1, 0, ByteArray(320), first = true, last = true)
        val va = BleProtocol.buildVoiceFrame(ByteArray(32), 44100, 2)
        assertTrue(BleProtocol.isVoiceStreamFrame(vs))
        assertTrue(!BleProtocol.isVoiceStreamFrame(va))   // 'V''A' 不能被误判为新流
        assertTrue(!BleProtocol.isVoiceStreamFrame(ByteArray(4)))
        // 旧 VA 帧仍可被旧逻辑解析（本测试只确认 magic 不变）
        assertEquals(BleProtocolGen.VOICE_MAGIC, (va[0].toInt() and 0xFF) or ((va[1].toInt() and 0xFF) shl 8))
    }

    @Test
    fun aiCtrlState_envelopeAndFields() {
        val f = BleProtocol.buildAiCtrlState(
            sessionId = 0x01020304, turnId = 9,
            phase = BleProtocol.AiPhase.SPEAK, code = BleProtocol.AiErr.TTS_FAIL
        )
        assertEquals(BleProtocol.AI_MSG_HDR_SIZE + 8, f.size)
        assertEquals(BleProtocolGen.AI_CTRL_STATE, f[0].toInt())
        assertEquals(8, f[1].toInt())
        assertEquals(0x04, f[2].toInt() and 0xFF)   // session 低字节在前
        assertEquals(0x03, f[3].toInt() and 0xFF)
        assertEquals(0x02, f[4].toInt() and 0xFF)
        assertEquals(0x01, f[5].toInt() and 0xFF)
        assertEquals(9, f[6].toInt() and 0xFF)      // turn_id u16 LE
        assertEquals(0, f[7].toInt() and 0xFF)
        assertEquals(BleProtocol.AiPhase.SPEAK, f[8].toInt())
        assertEquals(BleProtocol.AiErr.TTS_FAIL, f[9].toInt())
    }

    @Test
    fun aiStateMessage_parseAndValidate() {
        val payload = byteArrayOf(
            0x78, 0x56, 0x34, 0x12,   // session_id 0x12345678
            BleProtocolGen.AI_MODE_PTT.toByte(),
            1                          // ver
        )
        val msg = BleProtocol.parseAiStateMessage(
            byteArrayOf(BleProtocolGen.AI_STATE_SESSION_BEGIN.toByte(), 6) + payload
        )!!
        assertEquals(BleProtocol.AiStateType.SESSION_BEGIN, msg.type)
        assertEquals(0x12345678, BleProtocol.aiMsgSessionId(msg))
        assertEquals(BleProtocolGen.AI_MODE_PTT, BleProtocol.aiMsgMode(msg))
        assertEquals(1, BleProtocol.aiMsgVer(msg))
        // 长度字段与实际不符
        assertNull(BleProtocol.parseAiStateMessage(byteArrayOf(0x87.toByte(), 7) + payload))
        // 截断
        assertNull(BleProtocol.parseAiStateMessage(byteArrayOf(0x87.toByte())))
    }

    @Test
    fun aiCtrlBuilders_payloadSizes() {
        assertEquals(2 + 6, BleProtocol.buildAiCtrlSessionAck(1, ok = true, reason = 0).size)
        assertEquals(2 + 6, BleProtocol.buildAiCtrlTtsBegin(1, 2).size)
        assertEquals(2 + 7, BleProtocol.buildAiCtrlTtsEnd(1, 2, BleProtocolGen.AI_TTS_END_OK).size)
        assertEquals(2 + 7, BleProtocol.buildAiCtrlInterrupt(1, 2, 0).size)
        assertEquals(2 + 5, BleProtocol.buildAiCtrlSessionEnd(1, BleProtocolGen.AI_SESSION_END_USER_EXIT).size)
        assertEquals(2 + 5, BleProtocol.buildAiCtrlError(1, BleProtocol.AiErr.ASR_FAIL).size)
        // 拒绝超长负载（信封 len 仅 1B）
        var threw = false
        try { BleProtocol.buildAiCtrlFrame(1, ByteArray(BleProtocol.AI_PAYLOAD_MAX + 1)) }
        catch (_: IllegalArgumentException) { threw = true }
        assertTrue(threw)
    }
}
