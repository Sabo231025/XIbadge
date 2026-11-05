package com.btdetails.badge

import com.btdetails.badge.settings.reduceNfcExecResult
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * 0x1204 执行按钮的 APP 侧闭环回归（2026-11-05 上机"点了没反应"）。
 *
 * 覆盖两点：
 *  1) 执行写入必须落在协议约定的 0x1204 特征对象上（不能是服务声明/其它句柄）；
 *  2) 任何失败结果都必须复位 busy 并产生可见错误文案，不能静默吞掉。
 */
class NfcExecUiTest {

    @Test
    fun execCharacteristic_isExactly0x1204() {
        // 0x1204 = 4/7/10 字节 UID 的执行特征；与生成器常量保持一致，避免手写魔数漂移
        assertEquals(BleProtocolGen.CHAR_NFCEDIT_EXEC_UID, BleProtocol.CHAR_EXEC_UID)
        assertEquals(0x1204, BleProtocol.shortOf(BleProtocol.CHAR_EXEC_UID))
        assertEquals(0x1200, BleProtocol.shortOf(BleProtocol.SERVICE_NFC_EDIT))
    }

    @Test
    fun writeRejected_resetsBusy_andShowsError() {
        // 固件在进回调前拒绝写（串口 GATT_WRITE_NOT_PERMIT）时，APP 侧 status=3
        val st = reduceNfcExecResult(
            Result.failure(IllegalStateException("执行命令被设备拒绝 (GATT status=3)"))
        )
        assertEquals(false, st?.busy)
        assertEquals(-1, st?.lineIdx)
        assertTrue("失败文案必须以 ❌ 开头: ${st?.status}", st?.status?.startsWith("❌") == true)
        assertTrue("失败文案必须包含原因: ${st?.status}", st?.status?.contains("GATT status=3") == true)
    }

    @Test
    fun localFailureWithoutMessage_stillShowsFallback() {
        val st = reduceNfcExecResult(Result.failure(IllegalStateException()))
        assertEquals(false, st?.busy)
        assertTrue("兜底文案: ${st?.status}", st?.status?.startsWith("❌ 执行失败") == true)
    }

    @Test
    fun success_resetsBusy_andSaysTriggered() {
        val st = reduceNfcExecResult(Result.success(Unit))
        assertEquals(false, st?.busy)
        assertEquals(-1, st?.lineIdx)
        assertTrue("成功文案应为「已触发」: ${st?.status}", st?.status?.contains("已触发") == true)
    }

    @Test
    fun noResultYet_keepsBusy() {
        // 尚未收到任何回包时不能复位 busy，否则按钮会在等待期被重复点击
        assertNull(reduceNfcExecResult(null))
    }
}
