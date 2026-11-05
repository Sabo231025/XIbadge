package com.btdetails.badge.notify

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test

/** P2-14 B: 验证码降级正则的命中/放行样例 */
class NotifyContentPolicyTest {

    private fun assertHit(text: String) {
        assertEquals("CODE", NotifyContentPolicy.redactIfNeeded(text)?.rule)
    }

    @Test
    fun `验证码加空格数字命中`() {
        assertHit("验证码 1234")
    }

    @Test
    fun `验证码后带中文标点与后续文案命中`() {
        assertHit("验证码：123456，5分钟内有效")
    }

    @Test
    fun `英文 verification code 命中`() {
        assertHit("verification code 654321")
    }

    @Test
    fun `数字中间带空格命中`() {
        assertHit("验证码 123 456")
    }

    @Test
    fun `校验码与八位数字命中`() {
        assertHit("校验码 87654321")
    }

    @Test
    fun `动态码为四位数字命中`() {
        assertHit("动态码为 4321")
    }

    @Test
    fun `订单号不应命中`() {
        assertNull(NotifyContentPolicy.redactIfNeeded("订单号 20251105"))
    }

    @Test
    fun `code review 不含数字不应命中`() {
        assertNull(NotifyContentPolicy.redactIfNeeded("code review 已通过"))
    }

    @Test
    fun `金额不应命中`() {
        assertNull(NotifyContentPolicy.redactIfNeeded("金额 1234 元"))
    }

    @Test
    fun `九位数字超出范围不应命中`() {
        assertNull(NotifyContentPolicy.redactIfNeeded("验证码 123456789"))
    }

    @Test
    fun `默认级别为仅标题`() {
        assertEquals(NotifySyncLevel.TITLE_ONLY, NotifySyncLevel.parse(null))
        assertEquals(NotifySyncLevel.TITLE_ONLY, NotifySyncLevel.parse("unknown"))
        assertEquals(NotifySyncLevel.FULL, NotifySyncLevel.parse("full"))
    }
}
