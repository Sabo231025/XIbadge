package com.btdetails.badge

import com.btdetails.badge.settings.buildNfcRuleRows
import com.btdetails.badge.settings.validateNfcRuleLine
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * P1-01: NFC 规则写回前校验器的回归测试。
 *
 * 校验器必须接受固件 `nfc_action.c` 实际支持的 COMBO / CHAIN 写法，
 * 否则"读设备 → 编辑 → 写回"会在合法规则上被拦截。
 */
class NfcRuleValidationTest {

    @Test
    fun comboRuleTwoHexUidsPasses() {
        assertNull(validateNfcRuleLine("COMBO:04AA+04BB,combo.jpg,1,HOME,1,,"))
        assertNull(validateNfcRuleLine("COMBO:04AABBCCDDEEFF+A1B2C3D4,couple.jpg,1,HOME,0,"))
    }

    @Test
    fun comboRuleRejectsWrongUidShape() {
        val expected = "COMBO UID 应为两个 HEX，用 + 连接 (如 04AA+04BB)"
        // 只有一个 UID（固件要求必须出现 '+'）
        assertEquals(expected, validateNfcRuleLine("COMBO:04AA,combo.jpg,1,HOME,1,,"))
        // 第二段非 HEX
        assertEquals(expected, validateNfcRuleLine("COMBO:04AA+ZZZZ,combo.jpg,1,HOME,1,,"))
        // 三个 UID（固件只支持两卡组合）
        assertEquals(expected, validateNfcRuleLine("COMBO:04AA+04BB+04CC,combo.jpg,1,HOME,1,,"))
    }

    @Test
    fun chainRuleWithStepsPasses() {
        assertNull(validateNfcRuleLine("CHAIN:04DD,img=intro.jpg;delay=3000;video=demo.avi"))
        // 无参动作与固件宽松数值写法（beep 只有频率、bright 留空）不应被误杀
        assertNull(validateNfcRuleLine("CHAIN:D1D2D3D4,img=cover.jpg;delay=2000;beep=660x150;bright=90;gifstop"))
    }

    @Test
    fun chainRuleRejectsUnsafeFilename() {
        assertEquals(
            "CHAIN img 文件名非法: intro 1.jpg",
            validateNfcRuleLine("CHAIN:04DD,img=intro 1.jpg;delay=3000")
        )
    }

    @Test
    fun chainRuleRejectsCommaInsideSeq() {
        assertEquals(
            "CHAIN 动作串不能含逗号，步骤请用分号分隔",
            validateNfcRuleLine("CHAIN:04DD,img=a.jpg,delay=3000")
        )
        assertEquals(
            "CHAIN 至少需要一个动作 (如 img=a.jpg;delay=3000)",
            validateNfcRuleLine("CHAIN:04DD,")
        )
    }

    @Test
    fun commentAndBlankLinesAreIgnored() {
        // 设备自带 nfc_map.txt 模板含大量 '#' 注释行，必须跳过而非报错
        assertNull(validateNfcRuleLine("# 3) 组合规则: COMBO:UID1+UID2,IMG,SOUND,SCREEN,VIDEO,VF"))
        assertNull(validateNfcRuleLine("   "))
        assertNull(validateNfcRuleLine(""))
    }

    @Test
    fun quickAddRowsExecutableFor16HexUid() {
        // 回归：手机写卡 "ID=" 生成 16 位伪 UID，快速添加的四种规则都必须可执行，
        // 不能因旧的 8/14/20 长度门槛被误报"UID 无法编码"。
        val uid = "0123456789ABCDEF"
        val rows = buildNfcRuleRows(
            listOf(
                "$uid,wallpaper1.jpg,,NONE,0,0,,,",
                "COUNT:$uid:3,promo3.jpg,,NONE,0,0,,,",
                "CAROUSEL:$uid,01.jpg|02.jpg,,NONE,0,0,,,",
                "WHEN:$uid,9-18,day.jpg,night.jpg,,NONE,0,0,,,",
            ).joinToString("\n")
        )
        assertEquals(4, rows.size)
        rows.forEach { assertTrue("${it.line} 应可执行: ${it.reason}", it.executable) }
    }

    @Test
    fun otherRuleKindsStillValidate() {
        assertNull(validateNfcRuleLine("0412ABCD567890,wallpaper1.jpg,1,HOME,0,,beep1.wav,80,1500,"))
        assertNull(validateNfcRuleLine("COUNT:0412ABCD567890:3,promo3.jpg,1,HOME,0,,,"))
        assertNull(validateNfcRuleLine("CAROUSEL:04CC,01.jpg|02.jpg|03.jpg,1,HOME,0,"))
        assertNull(validateNfcRuleLine("WHEN:C1C2C3D4,08-18,day.jpg,night.jpg,1,HOME,0,"))
        // 既有的 HEX / 文件名拦截仍然生效
        assertEquals("UID 应为 HEX 字符 (如 04A1B2C3)", validateNfcRuleLine("ZZZZ,wallpaper1.jpg,1,HOME,0,"))
        assertEquals("文件名非法: a b.jpg", validateNfcRuleLine("04A1B2C3,a b.jpg,1,HOME,0,"))
    }
}
