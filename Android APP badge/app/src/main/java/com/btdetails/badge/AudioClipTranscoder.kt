package com.btdetails.badge

import android.content.Context
import android.media.AudioFormat
import android.media.MediaCodec
import android.media.MediaExtractor
import android.media.MediaFormat
import android.net.Uri
import android.os.SystemClock
import android.provider.OpenableColumns
import android.util.Log
import java.io.ByteArrayOutputStream
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.Locale
import kotlin.math.roundToInt

/**
 * SAF 选中的音频（wav/mp3/m4a/aac/flac/ogg…）→ 16 kHz / 单声道 / 16-bit PCM WAV。
 *
 * 只依赖系统 MediaExtractor + MediaCodec，不引入第三方解码库。任何不合格项都返回
 * 带实际值的可读原因（采样率、时长、大小），而不是笼统的"格式不对"。
 */
object AudioClipTranscoder {
    private const val TAG = "AudioClipTranscoder"

    const val TARGET_RATE = 16_000
    const val MAX_DURATION_MS = 60_000L
    const val MIN_DURATION_MS = 3_000L
    const val RECOMMENDED_MIN_MS = 10_000L
    const val RECOMMENDED_MAX_MS = 20_000L
    const val MAX_FILE_BYTES = 10L * 1024 * 1024

    /** 解码缓冲硬上限，防止超长文件把内存吃满（超过即判失败） */
    private const val MAX_PCM_BYTES = 64 * 1024 * 1024
    private const val DECODE_TIMEOUT_MS = 60_000L

    fun decodeTo16kWav(ctx: Context, uri: Uri): AudioClipResult {
        val (displayName, declaredSize) = queryMeta(ctx, uri)
        if (declaredSize > MAX_FILE_BYTES) {
            return AudioClipResult.Fail(
                "文件大小 ${formatBytes(declaredSize)} 超过 10 MB 上限，请换一段更短的音频"
            )
        }

        val extractor = MediaExtractor()
        var codec: MediaCodec? = null
        try {
            runCatching { extractor.setDataSource(ctx, uri, null) }
                .onFailure { return AudioClipResult.Fail("无法打开该文件：${it.message ?: "未知错误"}") }

            var trackIndex = -1
            var format: MediaFormat? = null
            for (i in 0 until extractor.trackCount) {
                val f = extractor.getTrackFormat(i)
                val mime = f.getString(MediaFormat.KEY_MIME).orEmpty()
                if (mime.startsWith("audio/")) {
                    trackIndex = i
                    format = f
                    break
                }
            }
            if (trackIndex < 0 || format == null) {
                return AudioClipResult.Fail("文件里没有音轨，可能不是音频文件")
            }
            extractor.selectTrack(trackIndex)

            val mime = format.getString(MediaFormat.KEY_MIME).orEmpty()
            var outRate = format.intOr(MediaFormat.KEY_SAMPLE_RATE, 0)
            var outChannels = format.intOr(MediaFormat.KEY_CHANNEL_COUNT, 0)
            var pcmEncoding = format.intOr(
                MediaFormat.KEY_PCM_ENCODING, AudioFormat.ENCODING_PCM_16BIT
            )
            val declaredMs = format.longOr(MediaFormat.KEY_DURATION, 0L) / 1000
            if (declaredMs > MAX_DURATION_MS) {
                return AudioClipResult.Fail(
                    "时长 ${formatDuration(declaredMs)} 超过 60 秒上限，请截取 10~20 秒的一段再试"
                )
            }

            val pcm = ByteArrayOutputStream()
            if (mime == "audio/raw") {
                // WAV/PCM：MediaExtractor 直接给出裸 PCM，不需要 MediaCodec
                val buf = ByteBuffer.allocate(256 * 1024).order(ByteOrder.nativeOrder())
                val deadline = SystemClock.elapsedRealtime() + DECODE_TIMEOUT_MS
                while (true) {
                    if (SystemClock.elapsedRealtime() > deadline) {
                        return AudioClipResult.Fail("解码超时，请换一段更短的音频")
                    }
                    val n = extractor.readSampleData(buf, 0)
                    if (n < 0) break
                    val chunk = ByteArray(n)
                    buf.position(0)
                    buf.get(chunk)
                    appendPcm(pcm, chunk, pcmEncoding)
                    if (pcm.size() > MAX_PCM_BYTES) {
                        return AudioClipResult.Fail("音频过长，请截取 60 秒以内")
                    }
                    extractor.advance()
                }
            } else {
                val dec = try {
                    MediaCodec.createDecoderByType(mime)
                } catch (e: Exception) {
                    return AudioClipResult.Fail(
                        "系统没有可用的解码器（$mime），请换成 wav/mp3/m4a 再试"
                    )
                }
                codec = dec
                dec.configure(format, null, null, 0)
                dec.start()
                val info = MediaCodec.BufferInfo()
                var inputDone = false
                var outputDone = false
                val deadline = SystemClock.elapsedRealtime() + DECODE_TIMEOUT_MS
                while (!outputDone) {
                    if (SystemClock.elapsedRealtime() > deadline) {
                        return AudioClipResult.Fail("解码超时，请换一段更短的音频")
                    }
                    if (!inputDone) {
                        val inIdx = dec.dequeueInputBuffer(10_000)
                        if (inIdx >= 0) {
                            val ib = dec.getInputBuffer(inIdx)
                            val size = if (ib == null) -1 else extractor.readSampleData(ib, 0)
                            if (size < 0) {
                                dec.queueInputBuffer(
                                    inIdx, 0, 0, 0, MediaCodec.BUFFER_FLAG_END_OF_STREAM
                                )
                                inputDone = true
                            } else {
                                dec.queueInputBuffer(inIdx, 0, size, extractor.sampleTime, 0)
                                extractor.advance()
                            }
                        }
                    }
                    val outIdx = dec.dequeueOutputBuffer(info, 10_000)
                    when {
                        outIdx == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED -> {
                            val of = dec.outputFormat
                            outRate = of.intOr(MediaFormat.KEY_SAMPLE_RATE, outRate)
                            outChannels = of.intOr(MediaFormat.KEY_CHANNEL_COUNT, outChannels)
                            pcmEncoding = of.intOr(MediaFormat.KEY_PCM_ENCODING, pcmEncoding)
                        }
                        outIdx == MediaCodec.INFO_TRY_AGAIN_LATER -> Unit
                        outIdx >= 0 -> {
                            val ob = dec.getOutputBuffer(outIdx)
                            if (ob != null && info.size > 0) {
                                ob.position(info.offset)
                                ob.limit(info.offset + info.size)
                                val chunk = ByteArray(info.size)
                                ob.get(chunk)
                                appendPcm(pcm, chunk, pcmEncoding)
                                if (pcm.size() > MAX_PCM_BYTES) {
                                    return AudioClipResult.Fail("音频过长，请截取 60 秒以内")
                                }
                            }
                            dec.releaseOutputBuffer(outIdx, false)
                            if (info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM != 0) {
                                outputDone = true
                            }
                        }
                    }
                }
            }

            val raw = pcm.toByteArray()
            if (raw.isEmpty()) {
                return AudioClipResult.Fail("没有解出音频数据，文件可能损坏或编码不受支持")
            }
            if (outRate <= 0 || outChannels <= 0) {
                return AudioClipResult.Fail(
                    "无法识别音频参数（采样率 $outRate Hz / 声道 $outChannels）"
                )
            }
            val frames = raw.size / (2 * outChannels)
            if (frames <= 0) {
                return AudioClipResult.Fail("没有解出完整音频帧，文件可能损坏")
            }
            val durationMs = frames * 1000L / outRate

            if (durationMs > MAX_DURATION_MS) {
                return AudioClipResult.Fail(
                    "时长 ${formatDuration(durationMs)} 超过 60 秒上限，请截取 10~20 秒的一段再试"
                )
            }
            if (durationMs < MIN_DURATION_MS) {
                return AudioClipResult.Fail(
                    "时长 ${formatDuration(durationMs)} 太短，至少需要 3 秒（推荐 10~20 秒）"
                )
            }
            if (outRate < TARGET_RATE) {
                return AudioClipResult.Fail(
                    "采样率 $outRate Hz 低于 16,000 Hz 要求，请换一段更高采样率的音频"
                )
            }

            val warnings = mutableListOf<String>()
            if (durationMs < RECOMMENDED_MIN_MS) {
                warnings += "时长 ${formatDuration(durationMs)} 偏短（推荐 10~20 秒），复刻效果可能不稳定"
            }
            if (durationMs > RECOMMENDED_MAX_MS) {
                warnings += "时长 ${formatDuration(durationMs)} 偏长（推荐 10~20 秒），建议截取更干净的一段"
            }

            val mono = to16kMono(raw, outRate, outChannels)
            if (mono.isEmpty()) {
                return AudioClipResult.Fail("重采样失败，请换一段音频")
            }
            val wav = pcm16ToWav(mono, TARGET_RATE, 1)
            if (wav.size > MAX_FILE_BYTES) {
                return AudioClipResult.Fail(
                    "转换后文件 ${formatBytes(wav.size.toLong())} 超过 10 MB 上限，请缩短音频"
                )
            }
            Log.i(
                TAG,
                "转码完成: $displayName ${outRate}Hz ${outChannels}ch → 16k mono, " +
                    "${formatDuration(durationMs)}, wav=${wav.size}B"
            )
            return AudioClipResult.Ok(
                AudioClipInfo(
                    fileName = displayName,
                    wav = wav,
                    sampleRate = outRate,
                    channels = outChannels,
                    durationMs = durationMs,
                    sourceBytes = declaredSize,
                    warnings = warnings,
                )
            )
        } catch (t: Throwable) {
            Log.w(TAG, "解码失败: ${t.message}", t)
            return AudioClipResult.Fail("解码失败：${t.message ?: t::class.simpleName}")
        } finally {
            runCatching { codec?.stop() }
            runCatching { codec?.release() }
            runCatching { extractor.release() }
        }
    }

    /** 16-bit 交错 PCM（任意声道/采样率）→ 16 kHz 单声道 16-bit LE */
    private fun to16kMono(pcm: ByteArray, srcRate: Int, channels: Int): ByteArray {
        if (srcRate == TARGET_RATE && channels == 1) return pcm
        val frames = pcm.size / (2 * channels)
        if (frames < 2) return ByteArray(0)
        val outFrames = (frames.toLong() * TARGET_RATE / srcRate).toInt()
        if (outFrames <= 0) return ByteArray(0)
        val buf = ShortArray(frames * channels)
        ByteBuffer.wrap(pcm).order(ByteOrder.LITTLE_ENDIAN).asShortBuffer().get(buf)
        val step = srcRate.toDouble() / TARGET_RATE
        val out = ByteArray(outFrames * 2)
        for (i in 0 until outFrames) {
            val pos = i * step
            var value = 0.0
            if (step > 1.0) {
                // 降采样：区间平均充当简易低通，减少高频折返
                val start = (pos - step / 2).toInt().coerceIn(0, frames - 1)
                val end = (pos + step / 2).toInt().coerceIn(start, frames - 1)
                var sum = 0.0
                var count = 0
                for (f in start..end) {
                    for (c in 0 until channels) sum += buf[f * channels + c]
                    count++
                }
                value = if (count > 0) sum / (count * channels) else 0.0
            } else {
                val i0 = pos.toInt().coerceIn(0, frames - 1)
                val i1 = (i0 + 1).coerceAtMost(frames - 1)
                val frac = pos - i0
                for (c in 0 until channels) {
                    val s0 = buf[i0 * channels + c].toDouble()
                    val s1 = buf[i1 * channels + c].toDouble()
                    value += s0 + (s1 - s0) * frac
                }
                value /= channels
            }
            val v = value.roundToInt().coerceIn(-32768, 32767)
            out[i * 2] = v.toByte()
            out[i * 2 + 1] = (v shr 8).toByte()
        }
        return out
    }

    /** 解码器输出可能是 16-bit / float / 8-bit / 24-bit / 32-bit，统一转成 16-bit LE */
    private fun appendPcm(out: ByteArrayOutputStream, chunk: ByteArray, encoding: Int) {
        when (encoding) {
            AudioFormat.ENCODING_PCM_FLOAT -> {
                val fb = ByteBuffer.wrap(chunk).order(ByteOrder.nativeOrder()).asFloatBuffer()
                val sb = ByteBuffer.allocate(fb.remaining() * 2).order(ByteOrder.nativeOrder())
                while (fb.hasRemaining()) {
                    val v = (fb.get().coerceIn(-1f, 1f) * 32767f).roundToInt()
                        .coerceIn(-32768, 32767)
                    sb.putShort(v.toShort())
                }
                out.write(sb.array())
            }
            AudioFormat.ENCODING_PCM_8BIT -> {
                for (b in chunk) {
                    val s = (((b.toInt() and 0xFF) - 128) shl 8).coerceIn(-32768, 32767)
                    out.write(s and 0xFF)
                    out.write((s shr 8) and 0xFF)
                }
            }
            AudioFormat.ENCODING_PCM_24BIT_PACKED -> {
                var i = 0
                while (i + 2 < chunk.size) {
                    val v = (chunk[i].toInt() and 0xFF) or
                        ((chunk[i + 1].toInt() and 0xFF) shl 8) or
                        (chunk[i + 2].toInt() shl 16)
                    val s = (v shr 8).coerceIn(-32768, 32767)
                    out.write(s and 0xFF)
                    out.write((s shr 8) and 0xFF)
                    i += 3
                }
            }
            AudioFormat.ENCODING_PCM_32BIT -> {
                val ib = ByteBuffer.wrap(chunk).order(ByteOrder.nativeOrder()).asIntBuffer()
                while (ib.hasRemaining()) {
                    val s = (ib.get() shr 16).coerceIn(-32768, 32767)
                    out.write(s and 0xFF)
                    out.write((s shr 8) and 0xFF)
                }
            }
            else -> out.write(chunk)
        }
    }

    private fun pcm16ToWav(pcm: ByteArray, sampleRate: Int, channels: Int): ByteArray {
        val blockAlign = channels * 2
        val byteRate = sampleRate * blockAlign
        val out = ByteArray(44 + pcm.size)
        fun putIntLE(off: Int, v: Int) {
            out[off] = (v and 0xFF).toByte()
            out[off + 1] = ((v shr 8) and 0xFF).toByte()
            out[off + 2] = ((v shr 16) and 0xFF).toByte()
            out[off + 3] = ((v shr 24) and 0xFF).toByte()
        }
        "RIFF".toByteArray(Charsets.US_ASCII).copyInto(out, 0)
        putIntLE(4, 36 + pcm.size)
        "WAVE".toByteArray(Charsets.US_ASCII).copyInto(out, 8)
        "fmt ".toByteArray(Charsets.US_ASCII).copyInto(out, 12)
        putIntLE(16, 16)
        putIntLE(20, 1)
        out[22] = channels.toByte()
        putIntLE(24, sampleRate)
        putIntLE(28, byteRate)
        out[32] = blockAlign.toByte()
        out[34] = 16
        "data".toByteArray(Charsets.US_ASCII).copyInto(out, 36)
        putIntLE(40, pcm.size)
        pcm.copyInto(out, 44)
        return out
    }

    private fun queryMeta(ctx: Context, uri: Uri): Pair<String, Long> {
        var name = uri.lastPathSegment ?: "audio"
        var size = -1L
        runCatching {
            ctx.contentResolver.query(
                uri,
                arrayOf(OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE),
                null, null, null
            )?.use { c ->
                if (c.moveToFirst()) {
                    val ni = c.getColumnIndex(OpenableColumns.DISPLAY_NAME)
                    if (ni >= 0) c.getString(ni)?.let { name = it }
                    val si = c.getColumnIndex(OpenableColumns.SIZE)
                    if (si >= 0 && !c.isNull(si)) size = c.getLong(si)
                }
            }
        }
        return name to size
    }

    private fun MediaFormat.intOr(key: String, fallback: Int): Int {
        if (!containsKey(key)) return fallback
        return try {
            this.getInteger(key)
        } catch (_: Exception) {
            fallback
        }
    }

    private fun MediaFormat.longOr(key: String, fallback: Long): Long {
        if (!containsKey(key)) return fallback
        return try {
            this.getLong(key)
        } catch (_: Exception) {
            fallback
        }
    }

    private fun formatDuration(ms: Long): String =
        String.format(Locale.US, "%.1f 秒", ms / 1000.0)

    private fun formatBytes(bytes: Long): String = when {
        bytes >= 1024 * 1024 -> String.format(Locale.US, "%.1f MB", bytes / 1048576.0)
        else -> String.format(Locale.US, "%.0f KB", bytes / 1024.0)
    }
}

data class AudioClipInfo(
    val fileName: String,
    val wav: ByteArray,
    /** 源音频解码后的采样率（不是转码后的 16k） */
    val sampleRate: Int,
    val channels: Int,
    val durationMs: Long,
    val sourceBytes: Long,
    val warnings: List<String>,
)

sealed interface AudioClipResult {
    data class Ok(val info: AudioClipInfo) : AudioClipResult
    data class Fail(val reason: String) : AudioClipResult
}
