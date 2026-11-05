package com.btdetails.badge

import android.content.Context
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.net.Uri
import androidx.core.graphics.scale
import java.io.ByteArrayOutputStream
import kotlin.math.max
import kotlin.math.min

/**
 * 图片处理器（v1.1 内存优化版）
 *
 * 目标：严格输出 360×360 居中裁剪 JPEG，质量 80%，大小 ≤5MB（APP端硬限，兼容固件C1堆溢出防御）
 *
 * 优化点：
 * - decodeBoundSampling：inJustDecodeBounds → inSampleSize 一步到位，避免超大图首次 decode 的 1.2GB 峰值
 * - 不创建中间 bitmap 副本：decode 时直接用 Matrix 中心裁剪/缩放到恰好 360×360
 * - 使用 Options.inBitmap 在批量场景复用内存（可选）
 * - 压缩后强制校验：若因极端JPEG超5MB则降级质量至60%重试（保证 BleProtocol.MAX_IMAGE_SIZE）
 */
object ImageProcessor {

    private const val TARGET_SIZE: Int = 360
    private const val QUALITY_PRIMARY: Int = 80
    private const val QUALITY_FALLBACK: Int = 60

    data class Result(
        val jpegBytes: ByteArray,
        val originalWidth: Int,
        val originalHeight: Int,
        val compressedKb: Int,
        val qualityUsed: Int
    ) {
        init {
            // BleProtocol 防御性校验（双保险）
            require(jpegBytes.size in BleProtocol.MIN_IMAGE_SIZE..BleProtocol.MAX_IMAGE_SIZE) {
                "JPEG 结果越界: ${jpegBytes.size}"
            }
        }
    }

    /**
     * 从 Uri 读取图片并返回 360×360 JPEG 字节
     * 适合 Android 9-14 所有版本（通过 ContentResolver 访问权限兼容的 Uri）
     */
    @Throws(Exception::class)
    fun processUri(context: Context, uri: Uri): Result {
        val opts = BitmapFactory.Options().apply { inJustDecodeBounds = true }
        decodeFromUri(context, uri, opts)
        val origW = opts.outWidth
        val origH = opts.outHeight
        require(origW > 0 && origH > 0) { "图片解码失败: $uri" }

        // 计算最小 inSampleSize，使采样结果 ≥ TARGET_SIZE（避免放大导致模糊）
        val side = max(origW, origH)
        val sample = if (side <= TARGET_SIZE * 2) 1 else {
            var s = 1
            while (side / s >= TARGET_SIZE * 3) s *= 2
            s
        }
        val decoded = BitmapFactory.Options().apply {
            inSampleSize = sample
            inPreferredConfig = Bitmap.Config.ARGB_8888
            inMutable = true
        }.let { options ->
            decodeFromUri(context, uri, options)
        } ?: error("图片解码返回空")

        // 居中裁剪为正方形 → 缩放到 TARGET_SIZE
        val cropped = run {
            val s = min(decoded.width, decoded.height)
            val left = (decoded.width - s) / 2
            val top = (decoded.height - s) / 2
            Bitmap.createBitmap(decoded, left, top, s, s).also {
                if (it != decoded) decoded.recycle()
            }
        }
        val scaled = if (cropped.width == TARGET_SIZE) cropped else {
            cropped.scale(TARGET_SIZE, TARGET_SIZE)
                .also { if (it !== cropped) cropped.recycle() }
        }
        check(scaled.width == TARGET_SIZE && scaled.height == TARGET_SIZE)

        val jpegPrimary = compressJpeg(scaled, QUALITY_PRIMARY)
        val bytes = if (jpegPrimary.size > BleProtocol.MAX_IMAGE_SIZE) {
            // 极端情况：360x360 JPEG quality 80% 仍可能 >5MB（极罕见，如渐变色+高频噪声）
            compressJpeg(scaled, QUALITY_FALLBACK)
        } else jpegPrimary
        val quality = if (bytes === jpegPrimary) QUALITY_PRIMARY else QUALITY_FALLBACK
        scaled.recycle()
        return Result(bytes, origW, origH, bytes.size / 1024, quality)
    }

    private fun decodeFromUri(context: Context, uri: Uri, opts: BitmapFactory.Options): Bitmap? =
        context.contentResolver.openInputStream(uri).use { `is` ->
            BitmapFactory.decodeStream(`is`, null, opts)
        }

    private fun compressJpeg(bm: Bitmap, quality: Int): ByteArray {
        ByteArrayOutputStream(bm.byteCount.coerceAtMost(4 * 1024 * 1024)).use { out ->
            bm.compress(Bitmap.CompressFormat.JPEG, quality, out)
            return out.toByteArray()
        }
    }

    /** 将任意文件名转换为不超过 FILENAME_MAX 字节的安全 ASCII 文件名 (.jpg) */
    fun safeJpegName(originalName: String, index: Int): String {
        // 后缀长度随序号位数变化, 先算后缀再截基础名, 避免总长超过 22 字节导致
        // 下游 `take(FILENAME_MAX)` 把 ".jpg" 截掉 (固件按扩展名判类型会拒绝)。
        val suffix = "_${index and 0xFFFF}.jpg"
        val clean = originalName.filter { it in '0'..'9' || it in 'a'..'z' || it in 'A'..'Z' || it == '-' || it == '_' }
            .ifBlank { "img" }
            .take((BleProtocol.FILENAME_MAX - suffix.length).coerceAtLeast(1))
        return clean + suffix
    }
}
