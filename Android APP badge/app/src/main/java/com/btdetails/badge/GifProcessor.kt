package com.btdetails.badge

import android.content.Context
import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Movie
import android.graphics.Path
import android.net.Uri
import com.bumptech.glide.gifencoder.AnimatedGifEncoder
import java.io.ByteArrayOutputStream
import kotlin.math.ceil
import kotlin.math.max
import kotlin.math.min

/**
 * GIF 预处理（上传前在 APP 端执行）
 *
 * 背景：设备端 GIF 走"直刷"路径时关掉了圆角遮罩，GIF 自带的透明像素在屏幕上
 * 会变成不透明、圆屏边缘发脏。这里在上传前把 GIF 重新编码一遍：
 *   1. 每帧都铺满 360×360 的**不透明底色**，透明区域被压平，不再依赖设备端 alpha；
 *   2. 可选按圆屏裁成圆形（圆外全部是底色，屏内边缘干净）；
 *   3. 输出体积受控在固件上限 3MB 以内，超限时均匀抽帧（被抽掉的帧时长合并到前一帧）。
 *
 * 解码用 android.graphics.Movie（API 28 起标记废弃但系统仍支持，用的是系统 GIF 解码器），
 * 每帧时长与循环次数由自带的 GIF 块解析器读取；编码用 Glide 的 AnimatedGifEncoder。
 * 产物仍是标准 GIF，文件名不变，设备端按扩展名识别/播放的路径完全不变。
 */
object GifProcessor {

    /** 输出画布边长，与固件圆屏、APP 的 JPEG 预处理保持一致 */
    const val CANVAS_SIZE = 360

    /** 固件 gif_wallpaper.c 的 GIF_MAX_FILE_BYTES，超过会被设备拒收 */
    const val MAX_FILE_BYTES = 3 * 1024 * 1024

    /** 单次处理最多渲染的帧数，防止超长 GIF 处理时间爆炸（超出时均匀抽帧） */
    private const val MAX_FRAMES = 300

    /** GIF 帧时长下限（浏览器/Skia 对 <20ms 帧统一按 100ms 处理） */
    private const val MIN_FRAME_MS = 20
    private const val DEFAULT_FRAME_MS = 100

    /** GIF 帧延迟字段是 16 位（1/100s），单帧上限取 65s 留余量 */
    private const val MAX_FRAME_MS = 65_000

    /** 体积超限时的重编码次数上限（每次隔帧翻倍） */
    private const val MAX_ATTEMPTS = 8

    data class Options(
        /** 透明区域压平后的底色（ARGB） */
        val background: Int = 0xFF000000.toInt(),
        /** 是否裁成直径 360 的圆（圆外保持底色）；保持原尺寸时自动忽略 */
        val circularCrop: Boolean = true,
        /** 保持源 GIF 的实际分辨率：不缩放成 360×360、不裁圆，只压平透明底色 */
        val preserveSize: Boolean = false,
    )

    data class Result(
        val gifBytes: ByteArray,
        /** 实际写入的帧数 */
        val frames: Int,
        /** 为控制体积被抽掉的帧数 */
        val droppedFrames: Int,
        val width: Int,
        val height: Int,
        /** 产物总时长（毫秒） */
        val durationMs: Int,
        /** 原始帧数 */
        val sourceFrames: Int,
        val sourceWidth: Int,
        val sourceHeight: Int,
    ) {
        val sizeKb: Int get() = gifBytes.size / 1024
    }

    @Throws(Exception::class)
    fun process(context: Context, uri: Uri, options: Options): Result {
        val raw = context.contentResolver.openInputStream(uri)?.use { it.readBytes() }
            ?: error("无法读取 GIF 文件")
        return processBytes(raw, options)
    }

    @Throws(Exception::class)
    @Suppress("DEPRECATION")
    fun processBytes(raw: ByteArray, options: Options): Result {
        if (raw.isEmpty()) error("GIF 文件为空")

        val movie = Movie.decodeByteArray(raw, 0, raw.size)
            ?: error("GIF 解码失败（文件可能已损坏或不是 GIF）")
        val info = parseGif(raw)

        val srcW = info?.width?.takeIf { it > 0 } ?: movie.width()
        val srcH = info?.height?.takeIf { it > 0 } ?: movie.height()
        if (srcW <= 0 || srcH <= 0) error("GIF 尺寸无效：${srcW}×${srcH}")

        // 帧时长表：优先用解析结果；解析失败时按 100ms/帧从 Movie 总时长推算
        val durations = if (info != null && info.delaysMs.isNotEmpty()) {
            info.delaysMs
        } else {
            IntArray(max(1, movie.duration() / DEFAULT_FRAME_MS)) { DEFAULT_FRAME_MS }
        }
        val frameStarts = IntArray(durations.size + 1)
        for (i in durations.indices) frameStarts[i + 1] = frameStarts[i] + durations[i]

        // 保持原尺寸：输出画布 = 源分辨率，scale=1、不裁圆；否则等比缩放居中到 360×360
        val outW: Int
        val outH: Int
        val scale: Float
        val dx: Float
        val dy: Float
        val circular = options.circularCrop && !options.preserveSize
        if (options.preserveSize) {
            outW = srcW
            outH = srcH
            scale = 1f
            dx = 0f
            dy = 0f
        } else {
            outW = CANVAS_SIZE
            outH = CANVAS_SIZE
            scale = min(CANVAS_SIZE / srcW.toFloat(), CANVAS_SIZE / srcH.toFloat())
            dx = (CANVAS_SIZE - srcW * scale) / 2f
            dy = (CANVAS_SIZE - srcH * scale) / 2f
        }
        val bg = options.background

        val bitmap = Bitmap.createBitmap(outW, outH, Bitmap.Config.ARGB_8888)
        val canvas = Canvas(bitmap)
        val circle = Path().apply {
            addCircle(outW / 2f, outH / 2f, min(outW, outH) / 2f, Path.Direction.CW)
        }

        // 先保证总帧数 ≤ MAX_FRAMES，体积超限时再逐次翻倍抽帧
        var step = max(1, ceil(durations.size.toDouble() / MAX_FRAMES).toInt())
        var attempt = 0
        try {
            while (attempt < MAX_ATTEMPTS) {
                attempt++
                val out = ByteArrayOutputStream(min(raw.size, 1 shl 20))
                val encoder = AnimatedGifEncoder()
                if (!encoder.start(out)) error("GIF 编码器初始化失败")
                encoder.setSize(outW, outH)
                // 源文件没写 NETSCAPE 循环块时按无限循环处理（吧唧是常驻播放场景）
                encoder.setRepeat(info?.loopCount?.takeIf { it >= 0 } ?: 0)
                encoder.setQuality(5)

                var produced = 0
                var totalMs = 0
                var overflow = false
                var i = 0
                while (i < durations.size) {
                    val end = min(i + step, durations.size)
                    val delayMs = (frameStarts[end] - frameStarts[i])
                        .coerceIn(MIN_FRAME_MS, MAX_FRAME_MS)
                    // 取该段中点作为采样时刻，避开帧边界
                    val sampleAt = frameStarts[i] + (frameStarts[end] - frameStarts[i]) / 2

                    bitmap.eraseColor(bg)   // 先铺不透明底色，透明像素就在这一步被压平
                    canvas.save()
                    if (circular) canvas.clipPath(circle)
                    canvas.translate(dx, dy)
                    canvas.scale(scale, scale)
                    movie.setTime(sampleAt)
                    movie.draw(canvas, 0f, 0f)
                    canvas.restore()

                    encoder.setDelay(delayMs)
                    if (!encoder.addFrame(bitmap)) error("GIF 编码失败（第 ${produced + 1} 帧）")
                    produced++
                    totalMs += delayMs
                    i = end

                    // 编码中途就超体积，直接放弃这次尝试
                    if (out.size() > MAX_FILE_BYTES) {
                        overflow = true
                        break
                    }
                }

                if (!overflow) {
                    encoder.finish()
                    val bytes = out.toByteArray()
                    if (bytes.isNotEmpty() && bytes.size <= MAX_FILE_BYTES) {
                        return Result(
                            gifBytes = bytes,
                            frames = produced,
                            droppedFrames = durations.size - produced,
                            width = outW,
                            height = outH,
                            durationMs = totalMs,
                            sourceFrames = durations.size,
                            sourceWidth = srcW,
                            sourceHeight = srcH,
                        )
                    }
                }
                if (step >= durations.size) break
                step = min(step * 2, durations.size)
            }
        } finally {
            bitmap.recycle()
        }
        error("GIF 体积超过 ${MAX_FILE_BYTES / 1024 / 1024}MB，抽帧后仍无法压到固件上限")
    }

    /* ---------------- GIF 块解析：只取画布尺寸、每帧延迟、循环次数 ---------------- */

    private class GifInfo(
        val width: Int,
        val height: Int,
        val delaysMs: IntArray,
        /** -1 = 源文件未声明循环 */
        val loopCount: Int,
    )

    private fun parseGif(bytes: ByteArray): GifInfo? =
        runCatching { parseGifBlocks(bytes) }.getOrNull()

    private fun parseGifBlocks(b: ByteArray): GifInfo? {
        if (b.size < 13) return null
        if (b[0].toInt() != 'G'.code || b[1].toInt() != 'I'.code ||
            b[2].toInt() != 'F'.code) return null

        var p = 6
        fun u8(): Int = b[p++].toInt() and 0xFF
        fun u16(): Int {
            val v = (b[p].toInt() and 0xFF) or ((b[p + 1].toInt() and 0xFF) shl 8)
            p += 2
            return v
        }
        fun skipSubBlocks() {
            while (p < b.size) {
                val n = u8()
                if (n == 0) return
                p += n
            }
        }

        val width = u16()
        val height = u16()
        val packed = u8()
        p += 2
        if (packed and 0x80 != 0) p += 3 * (1 shl ((packed and 7) + 1))

        val delays = ArrayList<Int>()
        var pending = DEFAULT_FRAME_MS
        var loop = -1

        while (p < b.size) {
            when (u8()) {
                0x3B -> break                                   // trailer
                0x21 -> {                                       // extension
                    if (p >= b.size) break
                    when (u8()) {
                        0xF9 -> {                               // Graphic Control
                            if (p >= b.size) break
                            val size = u8()
                            if (size < 4 || p + size + 1 > b.size) break
                            p += 1                              // packed
                            val cs = u16()                      // 1/100s
                            p += 1                              // 透明色索引
                            p += 1                              // 块终止符
                            pending = if (cs * 10 < MIN_FRAME_MS) DEFAULT_FRAME_MS else cs * 10
                        }
                        0xFE -> skipSubBlocks()                 // comment
                        0xFF -> {                               // application
                            if (p >= b.size) break
                            val size = u8()
                            if (p + size > b.size) break
                            val id = String(b, p, size, Charsets.US_ASCII)
                            p += size
                            if (id.startsWith("NETSCAPE2.0") || id.startsWith("ANIMEXTS1.0")) {
                                if (p < b.size) {
                                    val n = u8()
                                    if (n >= 3 && p + n <= b.size) {
                                        if (b[p].toInt() == 0x01) {
                                            loop = (b[p + 1].toInt() and 0xFF) or
                                                    ((b[p + 2].toInt() and 0xFF) shl 8)
                                        }
                                        p += n
                                        skipSubBlocks()
                                    }
                                }
                            } else {
                                skipSubBlocks()
                            }
                        }
                        else -> {                               // plain text 等：固定头 + 子块
                            if (p >= b.size) break
                            val size = u8()
                            if (size > 0) p += size
                            skipSubBlocks()
                        }
                    }
                }
                0x2C -> {                                       // image descriptor
                    if (p + 9 > b.size) break
                    p += 4                                      // left/top
                    u16()                                       // frame width
                    u16()                                       // frame height
                    val fPacked = u8()
                    if (fPacked and 0x80 != 0) p += 3 * (1 shl ((fPacked and 7) + 1))
                    if (p >= b.size) break
                    p += 1                                      // LZW 最小码长
                    skipSubBlocks()
                    delays.add(pending)
                    pending = DEFAULT_FRAME_MS
                }
                else -> break
            }
        }
        if (delays.isEmpty()) return null
        return GifInfo(width, height, delays.toIntArray(), loop)
    }
}
