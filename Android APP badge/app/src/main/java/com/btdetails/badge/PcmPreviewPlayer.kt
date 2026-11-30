package com.btdetails.badge

import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioTrack
import android.os.Handler
import android.os.Looper
import kotlin.math.max

/**
 * 复刻音色试听：直接把 TTS 返回的 16 kHz 单声道 16-bit PCM 交给 AudioTrack 播放，
 * 不落临时文件。MODE_STATIC + 定时释放，适合 1~3 秒的短试听。
 */
object PcmPreviewPlayer {
    private const val SAMPLE_RATE = 16_000
    private val handler = Handler(Looper.getMainLooper())
    private var track: AudioTrack? = null
    private var stopRunnable: Runnable? = null

    @Synchronized
    fun play(pcm: ByteArray): Boolean {
        stop()
        if (pcm.size < 2) return false
        val samples = ShortArray(pcm.size / 2)
        for (i in samples.indices) {
            val lo = pcm[i * 2].toInt() and 0xFF
            val hi = pcm[i * 2 + 1].toInt()
            samples[i] = ((hi shl 8) or lo).toShort()
        }
        val minBuf = AudioTrack.getMinBufferSize(
            SAMPLE_RATE,
            AudioFormat.CHANNEL_OUT_MONO,
            AudioFormat.ENCODING_PCM_16BIT
        )
        val t = AudioTrack.Builder()
            .setAudioAttributes(
                AudioAttributes.Builder()
                    .setUsage(AudioAttributes.USAGE_MEDIA)
                    .setContentType(AudioAttributes.CONTENT_TYPE_SPEECH)
                    .build()
            )
            .setAudioFormat(
                AudioFormat.Builder()
                    .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                    .setSampleRate(SAMPLE_RATE)
                    .setChannelMask(AudioFormat.CHANNEL_OUT_MONO)
                    .build()
            )
            .setBufferSizeInBytes(max(samples.size * 2, minBuf))
            .setTransferMode(AudioTrack.MODE_STATIC)
            .build()
        val written = t.write(samples, 0, samples.size)
        if (written <= 0) {
            t.release()
            return false
        }
        t.play()
        track = t
        val durationMs = samples.size * 1000L / SAMPLE_RATE
        val r = Runnable { stop() }
        stopRunnable = r
        handler.postDelayed(r, durationMs + 300)
        return true
    }

    @Synchronized
    fun stop() {
        stopRunnable?.let { handler.removeCallbacks(it) }
        stopRunnable = null
        track?.let { t ->
            runCatching {
                if (t.playState == AudioTrack.PLAYSTATE_PLAYING) t.stop()
            }
            runCatching { t.release() }
        }
        track = null
    }
}
