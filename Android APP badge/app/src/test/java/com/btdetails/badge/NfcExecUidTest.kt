package com.btdetails.badge

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test

/**
 * 0x1204 exec_uid 载荷构造（协议 v1.5）单元测试。
 *
 * 契约：纯 ASCII，单卡 4~20 位十六进制（覆盖物理 UID 8/14/20 与卡内 `ID=` 伪 UID）；
 * COMBO = UID1+UID2；总长 ≤ 41 字节；
 * 空串/非十六进制/非法长度一律在 APP 侧拦截（固件对应错误码 13 BAD_UID）。
 */
class NfcExecUidTest {

    private val uid8 = "04A2B3C4"
    private val uid14 = "04A2B3C4D5E6F7"
    private val uid20 = "04A2B3C4D5E6F70819AB"

    private fun text(b: ByteArray?) = b?.toString(Charsets.US_ASCII)

    @Test
    fun singleUid8_isAccepted() {
        assertEquals(uid8, text(BleProtocol.buildExecUidPayload(uid8)))
        assertEquals(8, BleProtocol.buildExecUidPayload(uid8)!!.size)
    }

    @Test
    fun singleUid14_isAccepted() {
        assertEquals(uid14, text(BleProtocol.buildExecUidPayload(uid14)))
    }

    @Test
    fun singleUid20_isAccepted() {
        assertEquals(uid20, text(BleProtocol.buildExecUidPayload(uid20)))
    }

    @Test
    fun lowercaseUid_isAccepted() {
        assertEquals("04a2b3c4", text(BleProtocol.buildExecUidPayload("04a2b3c4")))
    }

    @Test
    fun combo_isJoinedWithPlus() {
        val combo = "$uid8+$uid20"
        val payload = BleProtocol.buildExecUidPayload(uid8, uid20)
        assertEquals(combo, text(payload))
        assertEquals(29, payload!!.size)
        // 规则头部的 UID 段走同一个构造入口
        assertEquals(combo, text(BleProtocol.buildExecUidPayloadFromRule(combo)))
    }

    @Test
    fun comboMaxLength41_isAccepted() {
        val a = uid20
        val b = "0123456789ABCDEF0123"   // 20 位
        val payload = BleProtocol.buildExecUidPayloadFromRule("$a+$b")
        assertEquals(41, payload!!.size)
    }

    @Test
    fun payloadOver41_isRejected() {
        // 20+1+20+1+8 = 50 字节，超出 41 上限（三段 COMBO 本身也非法）
        val tooLong = "$uid20+$uid20+$uid8"
        assertNull(BleProtocol.buildExecUidPayloadFromRule(tooLong))
    }

    @Test
    fun nonHex_isRejected() {
        assertNull(BleProtocol.buildExecUidPayload("04A2B3CX"))
        assertNull(BleProtocol.buildExecUidPayloadFromRule("04A2B3CX"))
        assertNull(BleProtocol.buildExecUidPayload(uid8, "GGGGGGGG"))
    }

    @Test
    fun anyLength4To20_isAccepted() {
        // 除物理 UID 的 8/14/20 外，其它长度也合法（卡内 ID= 伪 UID），与固件 exec_uid_seg_ok 一致
        assertEquals("04A2", text(BleProtocol.buildExecUidPayload("04A2")))
        assertEquals("04A2B3C", text(BleProtocol.buildExecUidPayload("04A2B3C")))        // 7 位
        assertEquals("04A2B3C4D5", text(BleProtocol.buildExecUidPayload("04A2B3C4D5")))  // 10 位
        assertEquals("0123456789ABCDEF", text(BleProtocol.buildExecUidPayload("0123456789ABCDEF")))
    }

    @Test
    fun lengthOutOfRange_isRejected() {
        assertNull(BleProtocol.buildExecUidPayload("04A"))                   // 3 位
        assertNull(BleProtocol.buildExecUidPayload("0123456789ABCDEF01234")) // 21 位
    }

    @Test
    fun empty_isRejected() {
        assertNull(BleProtocol.buildExecUidPayload(""))
        assertNull(BleProtocol.buildExecUidPayload("   "))
        assertNull(BleProtocol.buildExecUidPayload(uid8, ""))
        assertNull(BleProtocol.buildExecUidPayloadFromRule(""))
        // 只有分隔符，第二段为空
        assertNull(BleProtocol.buildExecUidPayloadFromRule("$uid8+"))
    }

    @Test
    fun surroundingWhitespace_isTrimmed() {
        assertEquals(uid8, text(BleProtocol.buildExecUidPayload(" $uid8 ")))
        assertEquals("$uid8+$uid20",
            text(BleProtocol.buildExecUidPayloadFromRule(" $uid8 + $uid20 ")))
    }
}
