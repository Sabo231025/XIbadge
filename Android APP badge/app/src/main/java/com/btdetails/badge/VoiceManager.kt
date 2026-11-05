package com.btdetails.badge

import android.media.AudioFormat
import android.media.AudioManager
import android.media.AudioRecord
import android.media.AudioTrack
import android.media.MediaRecorder
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import java.util.concurrent.LinkedBlockingQueue
import kotlin.math.max

/**
 * 语音管理器（v1.1 优化版）
 *
 * 性能改进：
 * - 上行播放（设备→手机扬声器）：LinkedBlockingQueue.take() 阻塞等待替代 Thread.sleep 轮询
 * - 下行录音（手机麦克风→设备→手机/云端AI）：每 20ms 产生一帧 (~3528 字节44.1k立体声)
 * - 缓冲上限保护：队列超过 VOICE_RX_BUFFER_MAX 时主动丢弃最旧包（与固件端匹配防OOM）
 */
class VoiceManager {

    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.Default)

    // ========== 录音：手机→设备 PTT (44.1k, 立体声) ==========
    @Volatile private var audioRecord: AudioRecord? = null
    @Volatile private var recordJob: Job? = null
    @Volatile private var isRecording = false
    var onPcmRecorded: ((ByteArray) -> Unit)? = null

    // ========== 播放：设备→手机 (16k, 单声道) ==========
    @Volatile private var audioTrack: AudioTrack? = null
    @Volatile private var playJob: Job? = null
    private val playBuffer = LinkedBlockingQueue<ByteArray>()
    @Volatile private var queuedBytes: Int = 0
    private val queuedLock = Any()
    @Volatile private var isPlaying = false
    /** 串行化 AudioTrack 的创建/销毁：BLE 回调线程与录音线程可能并发调用 feedUplinkPcm */
    private val playLock = Any()

    fun startRecording() {
        if (isRecording) return
        isRecording = true
        val sr = BleProtocol.VOICE_DOWNLINK_SR // 44100
        val chConfig = AudioFormat.CHANNEL_IN_STEREO
        val fmt = AudioFormat.ENCODING_PCM_16BIT
        val minBuf = AudioRecord.getMinBufferSize(sr, chConfig, fmt).coerceAtLeast(4096)
        val bufferSize = max(minBuf, sr * 4 * 2 / 25)   // ~40ms，每帧~20ms分两次
        try {
            @Suppress("DEPRECATION")
            val recorder = if (android.os.Build.VERSION.SDK_INT >= android.os.Build.VERSION_CODES.S) {
                AudioRecord.Builder()
                    .setAudioSource(MediaRecorder.AudioSource.VOICE_COMMUNICATION)
                    .setAudioFormat(AudioFormat.Builder()
                        .setEncoding(fmt).setSampleRate(sr).setChannelMask(chConfig).build())
                    .setBufferSizeInBytes(bufferSize)
                    .build()
            } else {
                AudioRecord(MediaRecorder.AudioSource.VOICE_COMMUNICATION,
                    sr, chConfig, fmt, bufferSize)
            }
            // 先挂到 audioRecord 再 startRecording: startRecording 失败时由 catch 统一 release,
            // 否则已构造的 recorder 没有任何引用入口, 会泄漏 native 录音资源。
            audioRecord = recorder
            recorder.startRecording()
            // 每 20ms 一帧：44100 × 2ch × 2B × 0.02s = 3528 B
            val chunkBytes = (sr * 2 * 2 * 20 / 1000).coerceAtLeast(1024)
            recordJob = scope.launch {
                val buf = ByteArray(chunkBytes)
                while (isRecording) {
                    /* read() 在麦克风被抢占 / recorder 已被 stop+release 时会返回负值或直接抛
                     * IllegalStateException。原实现只处理 n>0, 负值时 while 立即重试形成 100%
                     * CPU 空转; 抛异常则成为未捕获异常导致进程崩溃(SupervisorJob 不拦截)。
                     * 这里: 抛异常 → 退出循环; 负值 → 短暂退避, 避免忙等。 */
                    val n = runCatching { recorder.read(buf, 0, buf.size) }.getOrElse { break }
                    if (n <= 0) {   // 负值/零都退避, 防止 read 立即返回时的忙等空转
                        delay(20)
                        continue
                    }
                    if (n > 0) {
                        val data = if (n == buf.size) buf else buf.copyOf(n)
                        onPcmRecorded?.invoke(data)
                    }
                }
            }
        } catch (t: Throwable) {
            // 统一兜底(含 SecurityException): 复位录音标志并释放 recorder, 否则 isRecording
            // 会一直为 true, 后续 PTT 被 startRecording 开头的 if (isRecording) return 静默吞掉。
            isRecording = false
            runCatching { audioRecord?.release() }
            audioRecord = null
            throw t
        }
    }

    fun stopRecording() {
        if (!isRecording) return
        isRecording = false
        recordJob?.cancel()
        recordJob = null
        runCatching {
            audioRecord?.stop()
            audioRecord?.release()
        }
        audioRecord = null
    }

    /**
     * 接收来自吧唧设备的上行 16k 单声道 PCM，加入播放缓冲
     * 缓冲总量上限 VOICE_RX_BUFFER_MAX：超过则丢最旧包防 OOM（对齐固件端的防御）
     */
    fun feedUplinkPcm(pcm: ByteArray) {
        if (pcm.isEmpty()) return
        synchronized(queuedLock) {
            // 超过上限则丢最旧包
            val limit = BleProtocol.VOICE_RX_BUFFER_MAX
            while (queuedBytes + pcm.size > limit && playBuffer.isNotEmpty()) {
                val old = playBuffer.poll()
                if (old != null) queuedBytes = (queuedBytes - old.size).coerceAtLeast(0)
            }
            playBuffer.offer(pcm)
            queuedBytes += pcm.size
        }
        ensurePlaybackStarted()
    }

    private fun ensurePlaybackStarted() {
        // 状态判断与 AudioTrack 创建必须原子, 否则并发调用会创建两个 track 并互相覆盖引用,
        // 前一个失去引用后无法 release, 造成 native 资源泄漏。
        synchronized(playLock) {
            if (isPlaying && playJob?.isActive == true) return
            val sr = BleProtocol.VOICE_UPLINK_SR // 16000
            val chConfig = AudioFormat.CHANNEL_OUT_MONO
            val fmt = AudioFormat.ENCODING_PCM_16BIT
            val minBuf = AudioTrack.getMinBufferSize(sr, chConfig, fmt).coerceAtLeast(8192)
            val bufferSize = max(minBuf, sr * 2 * 2 / 10)  // 100ms 缓冲
            var created: AudioTrack? = null
            try {
                val track = AudioTrack.Builder()
                        .setAudioAttributes(
                            android.media.AudioAttributes.Builder()
                                .setUsage(android.media.AudioAttributes.USAGE_MEDIA)
                                .setContentType(android.media.AudioAttributes.CONTENT_TYPE_SPEECH)
                                .build())
                        .setAudioFormat(AudioFormat.Builder()
                            .setEncoding(fmt).setSampleRate(sr).setChannelMask(chConfig).build())
                        .setBufferSizeInBytes(bufferSize)
                        .setTransferMode(AudioTrack.MODE_STREAM)
                        .build()
                created = track
                track.play()
                audioTrack = track
                isPlaying = true
                playJob = scope.launch {
                    /* 带超时的 poll 替代阻塞 take(): take() 不响应 job.cancel(),
                     * stopPlayback 后协程会永久挂在 take() 上成为"僵尸消费者",
                     * 下次播放时与新 playJob 抢队列导致随机丢块。 */
                    while (isPlaying && audioTrack === track) {
                        val chunk = playBuffer.poll(500, java.util.concurrent.TimeUnit.MILLISECONDS)
                            ?: continue
                        synchronized(queuedLock) {
                            queuedBytes = (queuedBytes - chunk.size).coerceAtLeast(0)
                        }
                        if (audioTrack !== track) break   // 已被 stopPlayback 释放
                        /* 上面的引用检查与 write 之间, stopPlayback 可能在另一线程 release,
                         * write 会抛 IllegalStateException; 协程无异常处理器 → 进程崩溃。
                         * 这里兜底并退出循环。 */
                        val n = runCatching { track.write(chunk, 0, chunk.size) }.getOrDefault(-1)
                        if (n < 0) break
                    }
                }
            } catch (t: Throwable) {
                isPlaying = false
                audioTrack = null
                // 原实现只置 isPlaying=false, 已创建的 track 没有引用入口 → AudioTrack 泄漏
                runCatching { created?.release() }
            }
        }
    }

    fun stopPlayback() {
        val track: AudioTrack?
        synchronized(playLock) {
            isPlaying = false
            playJob?.cancel()
            playJob = null
            track = audioTrack
            audioTrack = null
        }
        synchronized(queuedLock) {
            playBuffer.clear()
            queuedBytes = 0
        }
        // 释放放在锁外: 已取消的写循环靠 runCatching 兜底, 不阻塞并发 feedUplinkPcm
        runCatching { track?.stop() }
        runCatching { track?.release() }
    }

    fun release() {
        stopRecording()
        stopPlayback()
        scope.cancel()
    }
}
