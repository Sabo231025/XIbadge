package com.btdetails.badge

/**
 * 音频工具类：跨模块复用的 PCM 处理函数
 *
 * 包含：
 * - [downsampleTo16kMono]：44.1kHz 立体声 16-bit → 16kHz 单声道 16-bit（线性插值，
 *   与固件 voice_capture.c 的 resample_44k1_to_16k 算法对齐）
 * - [PcmStreamResampler]：单声道 PCM 流式上采样到 44.1kHz 立体声（CosyVoice TTS
 *   分块推流到吧唧扬声器用；固件 I2S 固定 44.1k 立体声播放）
 */
object AudioUtils {

    /**
     * 44.1kHz 立体声 16-bit → 16kHz 单声道 16-bit 降采样
     *
     * 线性插值实现。旧实现按整数步长跳采（ratio.toInt() 恒为 2，每 2 个样本取 1），
     * 输出实际是 22.05kHz 内容却按 16kHz 送 ASR，导致时长拉长约 1.38 倍且高频混叠，已修复。
     *
     * @param pcm 原始 PCM 字节数组（44.1kHz / 立体声 / 16-bit LE）
     * @return 降采样后 PCM 字节数组（16kHz / 单声道 / 16-bit LE）
     */
    fun downsampleTo16kMono(pcm: ByteArray): ByteArray {
        val samplesIn = pcm.size / 4
        if (samplesIn < 2) return ByteArray(0)
        val ratio = 44100.0 / 16000.0
        val samplesOut = (samplesIn / ratio).toInt().coerceAtLeast(0)
        val out = ByteArray(samplesOut * 2)
        for (i in 0 until samplesOut) {
            val pos = i * ratio
            val i0 = pos.toInt().coerceIn(0, samplesIn - 2)
            val frac = pos - i0
            val off0 = i0 * 4
            val l0 = le16(pcm, off0)
            val r0 = le16(pcm, off0 + 2)
            val l1 = le16(pcm, off0 + 4)
            val r1 = le16(pcm, off0 + 6)
            val l = l0 + (l1 - l0) * frac
            val r = r0 + (r1 - r0) * frac
            val s = ((l + r) / 2.0).toInt().coerceIn(-32768, 32767)
            out[i * 2] = s.toByte()
            out[i * 2 + 1] = (s shr 8).toByte()
        }
        return out
    }

    /** 小端 16-bit 读取（带符号） */
    internal fun le16(b: ByteArray, off: Int): Int {
        val v = ((b[off + 1].toInt() shl 8) or (b[off].toInt() and 0xFF))
        return if (v >= 0x8000) v - 0x10000 else v
    }
}

/**
 * 流式重采样器：16-bit LE 单声道 PCM → 44.1kHz 立体声 16-bit LE。
 *
 * 线性插值，跨 chunk 保留插值状态（上一 chunk 尾样本 + 全局采样位置），
 * 适用于 TTS WebSocket 分块推流场景。输出恒为完整立体声帧（4 字节），
 * 满足固件下行重组 total_len % 4 == 0 的要求。
 *
 * @param inRate 输入采样率（如 CosyVoice 的 24000）
 * @param outRate 输出采样率（固件固定 44100）
 */
class PcmStreamResampler(private val inRate: Int, private val outRate: Int = BleProtocol.VOICE_DOWNLINK_SR) {

    private val step = inRate.toDouble() / outRate
    private var pos = 0.0   // 下一个输出采样点在虚拟输入流中的全局下标
    private var seen = 0    // 已消费的输入样本总数（虚拟流全局坐标）
    private var prev = 0.0  // 上一 chunk 的最后一个输入样本（边界插值用）

    fun reset() {
        pos = 0.0
        seen = 0
        prev = 0.0
    }

    /** 将一个单声道 16-bit LE chunk 重采样为 44.1kHz 立体声 16-bit LE */
    fun monoToStereo(chunk: ByteArray): ByteArray {
        val n = chunk.size / 2
        if (n == 0) return ByteArray(0)
        val out = ByteArray(estimateOutBytes(n))
        var w = 0
        val g0 = seen
        var p = pos
        while (true) {
            val i0 = p.toLong()
            val frac = p - i0
            val s0: Double
            val s1: Double
            if (i0 == g0 - 1L) {
                // 左样本在上一 chunk 末尾，右样本是本 chunk 首样本
                s0 = prev
                s1 = AudioUtils.le16(chunk, 0).toDouble()
            } else {
                val idx = (i0 - g0).toInt()
                if (idx < 0 || idx + 1 >= n) break // 右样本不在本 chunk，留到下一 chunk
                s0 = AudioUtils.le16(chunk, idx * 2).toDouble()
                s1 = AudioUtils.le16(chunk, (idx + 1) * 2).toDouble()
            }
            val v = (s0 * (1.0 - frac) + s1 * frac).toInt().coerceIn(-32768, 32767)
            if (w + 4 > out.size) break   // 硬边界: 容量异常时宁可推迟到下一块, 也不越界
            out[w] = v.toByte()
            out[w + 1] = (v shr 8).toByte()
            out[w + 2] = v.toByte()   // 单声道 → 立体声：L = R
            out[w + 3] = (v shr 8).toByte()
            w += 4
            p += step
        }
        prev = AudioUtils.le16(chunk, (n - 1) * 2).toDouble()
        seen += n
        pos = p
        return if (w == out.size) out else out.copyOf(w)
    }

    /**
     * 预估输出字节数上界（多退少补，避免逐次扩容）。
     *
     * 必须按**最坏情况**估: 块尾 `pos` 会回退到 `g0-2` 附近, 因此实际输出点数比
     * `(n-1)/step` 多出约 `2/step + 1` 个; 升采样(step<1)时缺口最大。
     * 历史 bug: 旧公式只给 +2 个样本余量, 16k→44.1k 时块尾多写 2 个样本,
     * 直接 ArrayIndexOutOfBoundsException(见 TTS 改 16k 后的崩溃)。
     */
    private fun estimateOutBytes(n: Int): Int {
        val samples = ((n + 2) / step + 3).toInt().coerceAtLeast(1)
        return samples * 4
    }
}

/**
 * 流式重采样器：16-bit LE 单声道 PCM → 目标采样率单声道 16-bit LE。
 *
 * 线性插值，跨 chunk 保留插值状态。用于 AI 对话下行：
 * CosyVoice 24k 单声道 → 设备扬声器 16k 单声道（v1.6 新链路，省 5.5 倍带宽）。
 *
 * 已知缺陷（未修）：线性插值**没有抗混叠低通**，24k→16k 会把 8~12kHz 折回
 * 4~8kHz，齿音略粗糙。正常情况下 TTS 已直接按 16k 请求（`to16kMono` 走透传，
 * 不会进入本类）；本类只作服务端忽略 sample_rate 时的兜底。若要彻底修掉，
 * 应换成窗函数 FIR + 多相抽取，或改为区间平均抽取。
 *
 * @param inRate 输入采样率（通常 24000）
 * @param outRate 输出采样率（固定 [BleProtocol.VS_SAMPLE_RATE] = 16000）
 */
class PcmMonoResampler(
    private val inRate: Int,
    private val outRate: Int = BleProtocol.VS_SAMPLE_RATE
) {
    private val step = inRate.toDouble() / outRate
    private var pos = 0.0
    private var seen = 0
    private var prev = 0.0

    fun reset() {
        pos = 0.0
        seen = 0
        prev = 0.0
    }

    /** 将一个单声道 16-bit LE chunk 重采样为目标采样率单声道 16-bit LE */
    fun resample(chunk: ByteArray): ByteArray {
        val n = chunk.size / 2
        if (n == 0) return ByteArray(0)
        val out = ByteArray(estimateOutBytes(n))
        var w = 0
        val g0 = seen
        var p = pos
        while (true) {
            val i0 = p.toLong()
            val frac = p - i0
            val s0: Double
            val s1: Double
            if (i0 == g0 - 1L) {
                s0 = prev
                s1 = AudioUtils.le16(chunk, 0).toDouble()
            } else {
                val idx = (i0 - g0).toInt()
                if (idx < 0 || idx + 1 >= n) break // 右样本在下一 chunk
                s0 = AudioUtils.le16(chunk, idx * 2).toDouble()
                s1 = AudioUtils.le16(chunk, (idx + 1) * 2).toDouble()
            }
            val v = (s0 * (1.0 - frac) + s1 * frac).toInt().coerceIn(-32768, 32767)
            if (w + 2 > out.size) break   // 硬边界: 容量异常时宁可推迟到下一块, 也不越界
            out[w] = v.toByte()
            out[w + 1] = (v shr 8).toByte()
            w += 2
            p += step
        }
        prev = AudioUtils.le16(chunk, (n - 1) * 2).toDouble()
        seen += n
        pos = p
        return if (w == out.size) out else out.copyOf(w)
    }

    /** 同 PcmStreamResampler: 按最坏情况估, 升采样时块尾会多出 2/step+1 个输出点 */
    private fun estimateOutBytes(n: Int): Int {
        val samples = ((n + 2) / step + 3).toInt().coerceAtLeast(1)
        return samples * 2
    }
}

/**
 * 流式重采样器：16-bit LE **立体声** → 目标采样率**单声道** 16-bit LE。
 *
 * 用于语音页下行（文本朗读/PTT 的输入都是 44.1k 立体声）：按约 100ms 合并块逐块
 * 重采样到 16k 单声道，同时**跨块保留插值相位**，避免块边界处的相位跳变
 * （听感是每 100ms 一次的轻微爆音）。L/R 取平均后单声道输出。
 */
class PcmStereoResampler(
    private val inRate: Int = BleProtocol.VOICE_DOWNLINK_SR,
    private val outRate: Int = BleProtocol.VS_SAMPLE_RATE
) {
    private val step = inRate.toDouble() / outRate
    private var pos = 0.0
    private var seen = 0
    private var prevL = 0.0
    private var prevR = 0.0

    fun reset() {
        pos = 0.0
        seen = 0
        prevL = 0.0
        prevR = 0.0
    }

    /** 将一个 44.1k 立体声 16-bit LE chunk 重采样为目标采样率单声道 16-bit LE */
    fun resample(chunk: ByteArray): ByteArray {
        val n = chunk.size / 4
        if (n == 0) return ByteArray(0)
        val out = ByteArray(estimateOutBytes(n))
        var w = 0
        val g0 = seen
        var p = pos
        while (true) {
            val i0 = p.toLong()
            val frac = p - i0
            val l0: Double
            val r0: Double
            val l1: Double
            val r1: Double
            if (i0 == g0 - 1L) {
                // 左帧在上一 chunk 末尾，右帧是本 chunk 首帧
                l0 = prevL; r0 = prevR
                l1 = AudioUtils.le16(chunk, 0).toDouble()
                r1 = AudioUtils.le16(chunk, 2).toDouble()
            } else {
                val idx = (i0 - g0).toInt()
                if (idx < 0 || idx + 1 >= n) break // 右帧不在本 chunk，留到下一 chunk
                l0 = AudioUtils.le16(chunk, idx * 4).toDouble()
                r0 = AudioUtils.le16(chunk, idx * 4 + 2).toDouble()
                l1 = AudioUtils.le16(chunk, (idx + 1) * 4).toDouble()
                r1 = AudioUtils.le16(chunk, (idx + 1) * 4 + 2).toDouble()
            }
            val l = l0 + (l1 - l0) * frac
            val r = r0 + (r1 - r0) * frac
            val v = ((l + r) / 2.0).toInt().coerceIn(-32768, 32767)
            if (w + 2 > out.size) break   // 硬边界: 容量异常时宁可推迟到下一块, 也不越界
            out[w] = v.toByte()
            out[w + 1] = (v shr 8).toByte()
            w += 2
            p += step
        }
        prevL = AudioUtils.le16(chunk, (n - 1) * 4).toDouble()
        prevR = AudioUtils.le16(chunk, (n - 1) * 4 + 2).toDouble()
        seen += n
        pos = p
        return if (w == out.size) out else out.copyOf(w)
    }

    /** 同 PcmStreamResampler: 按最坏情况估, 相同时基下 step 变化也不会越界 */
    private fun estimateOutBytes(n: Int): Int {
        val samples = ((n + 2) / step + 3).toInt().coerceAtLeast(1)
        return samples * 2
    }
}
