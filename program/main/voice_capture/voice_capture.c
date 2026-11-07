#include "voice_capture.h"
#include "voice_loop.h"
#include "ai_session.h"

#include "audio.h"      /* audio_init_mic / audio_record / audio_play_pcm */
#include "gpio.h"       /* PIN_KEY */
#include "fatfs.h"      /* fatfs_write_file */
#include "ble.h"        /* voice_send_audio / voice_set_rx_callback / voice_hdr_t */
#include "ble_protocol.h"   /* P1-B: VS 帧 magic/头长(与 APP 同源) */
#include "esp_log.h"
#include "freertos/queue.h"
#include "esp_heap_caps.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "esp_task_wdt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>

static const char *TAG = "VOICE";

/* 下行音频(手机 TTS)重组状态与播放队列 —— 前置声明, 供 voice_capture_init 引用 */
typedef struct {
    bool     active;
    uint32_t total;
    uint32_t got;
    uint8_t *buf;
} vc_rx_asm_t;

typedef struct {
    uint8_t *buf;
    size_t   frames;   /* 44.1k 立体声 16-bit = 4 字节/帧 */
} vc_play_item_t;

static QueueHandle_t s_vc_play_q = NULL;
/* P1-11: 因播放队列满而丢弃的下行分段累计计数。队列溢出时不再"只丢不计数",
 * 首次及每 10 段打一条 WARN, 便于用串口判断丢段规模又不会刷屏。 */
static uint32_t s_play_drop_cnt = 0;
static vc_rx_asm_t   s_rx_asm = {false, 0, 0, NULL};
static voice_state_cb_t s_state_cb = NULL;   /* 语音状态回调(UI 经 voice_capture_set_state_cb 订阅) */
static vc_key_event_cb_t s_key_cb = NULL;    /* KEY 手势回调(未注册=保留旧短按 PTT 行为) */

/* P2-31: PTT 在途门闩。物理按键与 UI 悬浮按钮都会调用
 * voice_capture_trigger_ptt(); 无门闩时并发触发会创建多个任务, 每个都申请
 * ~441KB 采集缓冲 + 80KB 重采样缓冲并争抢 I2S RX, 内存峰值翻倍且录音串音。
 * 用 portMUX 做原子 test-and-set, 任务结束(含失败路径)统一释放。 */
static portMUX_TYPE s_ptt_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool s_ptt_busy = false;

static bool ptt_latch_claim(void)
{
    bool ok = false;
    taskENTER_CRITICAL(&s_ptt_mux);
    if (!s_ptt_busy) {
        s_ptt_busy = true;
        ok = true;
    }
    taskEXIT_CRITICAL(&s_ptt_mux);
    return ok;
}

static void ptt_latch_release(void)
{
    taskENTER_CRITICAL(&s_ptt_mux);
    s_ptt_busy = false;
    taskEXIT_CRITICAL(&s_ptt_mux);
}

/* P3.2: 下行重组超时 10s: TTS 中途断连或丢帧导致重组缓冲永久滞留, 最大 1MB.
 * 在首包到达时启动一次性定时器, 超时回调重置 s_rx_asm 并 free 缓冲. */
#define VC_RX_ASM_TIMEOUT_US   (10LL * 1000 * 1000)
static esp_timer_handle_t s_rx_asm_timer = NULL;
/* 重组状态互斥锁: 访问者有两个 —— BT 写回调(voice_downlink_rx) 与 esp_timer
 * 超时回调, 分属不同任务, 必须用锁串行化。
 * 曾经改成"超时只置标志、free 挪到写回调入口", 结果更糟: APP 停止发送后再无写回调,
 * 1MB 的重组缓冲永久滞留, 多轮对话累积把 PSRAM 吃光 → PTT 录音 441KB 分配失败
 * (实测 4 次 "录音失败: ESP_ERR_NO_MEM")。故回到"超时直接 free" + 加锁保护。 */
static SemaphoreHandle_t s_rx_asm_mux = NULL;
static void rx_asm_lock(void)
{
    if (s_rx_asm_mux) xSemaphoreTake(s_rx_asm_mux, portMAX_DELAY);
}
static void rx_asm_unlock(void)
{
    if (s_rx_asm_mux) xSemaphoreGive(s_rx_asm_mux);
}
static void rx_asm_timeout_cb(void *arg)
{
    (void)arg;
    rx_asm_lock();
    if (s_rx_asm.active) {
        ESP_LOGW(TAG, "下行重组超时 10s, 丢弃已收 %u/%u 字节",
                 (unsigned)s_rx_asm.got, (unsigned)s_rx_asm.total);
        if (s_rx_asm.buf) free(s_rx_asm.buf);
        memset(&s_rx_asm, 0, sizeof(s_rx_asm));
    }
    rx_asm_unlock();
}
static void rx_asm_timer_start(void)
{
    if (!s_rx_asm_timer) {
        const esp_timer_create_args_t targs = { .callback = &rx_asm_timeout_cb, .name = "vc_rx_to" };
        esp_timer_create(&targs, &s_rx_asm_timer);
    }
    if (s_rx_asm_timer) {
        esp_timer_stop(s_rx_asm_timer);
        esp_timer_start_once(s_rx_asm_timer, VC_RX_ASM_TIMEOUT_US);
    }
}
static void rx_asm_timer_stop(void)
{
    if (s_rx_asm_timer) esp_timer_stop(s_rx_asm_timer);
}

/* 前向声明 */
static void voice_downlink_rx(const uint8_t *data, size_t len);
static void voice_playback_task(void *arg);

/* 采集分块：240(dma_frame_num) 的整数倍帧 * 4 字节/帧，避免 audio_record 对齐失败 */
#define VC_CHUNK_FRAMES   2400
#define VC_CHUNK_BYTES    (VC_CHUNK_FRAMES * 4)

/* 短按上限：超过此值视为长按，交给 power.c 处理深睡 */
#define VC_KEY_SHORT_MAX_MS   1500
/* 短按后录制的固定时长（MVP：先录固定窗，验证采集链路；BLE 发送在 Phase 2） */
#define VC_REC_DURATION_MS    5000

static void *vc_malloc(size_t size)
{
    void *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
    if (!p) p = malloc(size);
    return p;
}

/* -------------------- WAV 写入 -------------------- */
typedef struct {
    uint8_t  riff[4];          /* "RIFF" */
    uint32_t riff_size;        /* 36 + data_size */
    uint8_t  wave[4];          /* "WAVE" */
    uint8_t  fmt[4];           /* "fmt " */
    uint32_t fmt_size;         /* 16 */
    uint16_t audio_format;     /* 1 = PCM */
    uint16_t num_channels;     /* 1 */
    uint32_t sample_rate;      /* 16000 */
    uint32_t byte_rate;        /* sr * ch * bytes_per_sample */
    uint16_t block_align;      /* ch * bytes_per_sample */
    uint16_t bits_per_sample;  /* 16 */
    uint8_t  data[4];          /* "data" */
    uint32_t data_size;        /* samples * 2 */
} __attribute__((packed)) wav_header_t;

esp_err_t voice_capture_init(void)
{
    /* 启用 ES8311 ADC + I2S RX（须在 audio_init() 之后） */
    esp_err_t ret = audio_init_mic();
    bool mic_ok = (ret == ESP_OK);
    if (!mic_ok) {
        /* 麦克风失败(偶发 ESP_ERR_TIMEOUT)不应拖垮下行: 手机 TTS/文本朗读与 AI 会话
         * 只依赖下行回调 + voice_loop + ai_session。以前直接 return 会让这三者全部
         * 不初始化, 表现为"APP 写了几百 KB, 设备端零日志"。继续初始化, 仅上行 PTT 降级。 */
        ESP_LOGE(TAG, "audio_init_mic 失败: %s (上行录音不可用, 继续初始化下行链路)",
                 esp_err_to_name(ret));
    }

    /* 重组状态互斥锁(超时回调与 BT 写回调串行化) */
    if (s_rx_asm_mux == NULL) {
        s_rx_asm_mux = xSemaphoreCreateMutex();
    }

    /* 下行播放队列 + 任务 (避免 BT 写回调内阻塞 I2S) */
    if (s_vc_play_q == NULL) {
        /* 深度 8: APP 把 TTS 切成 20ms 小段逐段下发, 队列用于吸收 BLE 突发投递
         * (~160ms 缓冲)。P1-11 前每段播放还有 30ms 固定延时 + 功放开关, 消费慢于
         * 生产(实测丢 73 段); 现在段间无延时, 消费≈实时 20ms/段, 队列不再持续溢出。 */
        s_vc_play_q = xQueueCreate(8, sizeof(vc_play_item_t));
        if (s_vc_play_q) {
            BaseType_t tr = xTaskCreate(voice_playback_task, "voice_pb", 4096, NULL, 6, NULL);
            if (tr != pdPASS) ESP_LOGE(TAG, "下行播放任务创建失败");
        } else {
            ESP_LOGE(TAG, "下行播放队列创建失败");
        }
    }
    /* 注册手机->设备的下行音频回调 */
    voice_set_rx_callback(voice_downlink_rx);

    /* P1-A: 设备端本地回环链路（分句采集 + 16k->44.1k 重采样 + 环形缓冲回放） */
    esp_err_t lret = voice_loop_init();
    if (lret != ESP_OK) {
        ESP_LOGE(TAG, "本地回环链路初始化失败: %s", esp_err_to_name(lret));
    }

    /* P1-B: AI 会话(0x0C03/0x0C04 + VS 组句/上行), 注册 0x0C03 写回调与断链回调 */
    esp_err_t aret = ai_session_init();
    if (aret != ESP_OK) {
        ESP_LOGE(TAG, "AI 会话初始化失败: %s", esp_err_to_name(aret));
    }

    ESP_LOGI(TAG, "语音采集初始化完成 (上行 %dHz 单声道 / 下行 44.1k 立体声, mic=%s)",
             VOICE_TARGET_RATE_HZ, mic_ok ? "ok" : "失败/仅上行降级");
    return mic_ok ? ESP_OK : ret;
}

/* 线性插值重采样：44.1k 单声道 -> 16k 单声道 */
static void resample_44k1_to_16k(const int16_t *src, size_t src_n,
                                 int16_t *dst, size_t dst_n)
{
    double ratio = (double)VOICE_TARGET_RATE_HZ / (double)VOICE_CAPTURE_RATE_HZ; /* ~0.3628 */
    for (size_t i = 0; i < dst_n; i++) {
        double pos = i / ratio;            /* = i * 44100 / 16000 */
        size_t i0 = (size_t)pos;
        size_t i1 = i0 + 1;
        if (i1 >= src_n) i1 = src_n - 1;
        double frac = pos - (double)i0;
        int32_t s0 = src[i0];
        int32_t s1 = src[i1];
        int32_t v = (int32_t)(s0 * (1.0 - frac) + s1 * frac);
        if (v >  32767) v =  32767;
        if (v < -32768) v = -32768;
        dst[i] = (int16_t)v;
    }
}

esp_err_t voice_capture_record(uint32_t duration_ms, int16_t **out_pcm, size_t *out_samples)
{
    if (out_pcm == NULL || out_samples == NULL) return ESP_ERR_INVALID_ARG;
    if (duration_ms == 0 || duration_ms > 30000) return ESP_ERR_INVALID_ARG;

    size_t frames_44k = (size_t)((uint64_t)duration_ms * VOICE_CAPTURE_RATE_HZ / 1000);
    size_t src_n = frames_44k;   /* 单声道样本数（取左声道） */

    int16_t *src = (int16_t *)vc_malloc(src_n * sizeof(int16_t));
    if (!src) { ESP_LOGE(TAG, "src 缓冲分配失败"); return ESP_ERR_NO_MEM; }

    uint8_t *chunk = (uint8_t *)malloc(VC_CHUNK_BYTES);
    if (!chunk) { free(src); ESP_LOGE(TAG, "chunk 缓冲分配失败"); return ESP_ERR_NO_MEM; }

    size_t got = 0;              /* 已采单声道样本数 */
    size_t remain_frames = frames_44k;
    while (remain_frames > 0) {
        size_t frames_this = (remain_frames > VC_CHUNK_FRAMES) ? VC_CHUNK_FRAMES : remain_frames;
        size_t nbytes = frames_this * 4;   /* 44.1k 立体声 16-bit = 4 字节/帧 */
        esp_err_t r = audio_record(chunk, nbytes, 1000);
        if (r != ESP_OK) {
            ESP_LOGE(TAG, "audio_record 失败: %s", esp_err_to_name(r));
            break;
        }
        for (size_t f = 0; f < frames_this && got < src_n; f++) {
            /* 立体声帧: [L_low, L_high, R_low, R_high]；取左声道 */
            int16_t l = (int16_t)((uint16_t)chunk[f * 4] | ((uint16_t)chunk[f * 4 + 1] << 8));
            src[got++] = l;
        }
        remain_frames -= frames_this;
    }
    free(chunk);

    /* P2-31: 一个样本都没采到(采集超时/ADC 未启动)视为失败, 不再返回 ESP_OK,
     * 避免上层拿 n=0 的音频继续走 BLE 上行/写 WAV 的无效路径。 */
    if (got == 0) {
        ESP_LOGE(TAG, "录音未采集到任何样本(采集超时或 ADC 未就绪)");
        free(src);
        return ESP_ERR_INVALID_STATE;
    }

    if (got < src_n) {
        ESP_LOGW(TAG, "实际采集 %u/%u 帧（不足或超时）", (unsigned)got, (unsigned)src_n);
    }

    /* 实际样本数可能少于预期（超时），按 got 推导输出长度，避免越界读取未填充样本 */
    size_t eff_dst_n = (size_t)((double)got * VOICE_TARGET_RATE_HZ / VOICE_CAPTURE_RATE_HZ);

    int16_t *dst = (int16_t *)vc_malloc(eff_dst_n * sizeof(int16_t));
    if (!dst) { free(src); ESP_LOGE(TAG, "dst 缓冲分配失败"); return ESP_ERR_NO_MEM; }
    resample_44k1_to_16k(src, got, dst, eff_dst_n);
    free(src);

    *out_pcm = dst;
    *out_samples = eff_dst_n;
    return ESP_OK;
}

esp_err_t voice_capture_write_wav(const char *path, const int16_t *pcm, size_t samples)
{
    if (!path || !pcm || samples == 0) return ESP_ERR_INVALID_ARG;

    wav_header_t h;
    memset(&h, 0, sizeof(h));
    memcpy(h.riff, "RIFF", 4);
    h.riff_size       = (uint32_t)(36 + samples * sizeof(int16_t));
    memcpy(h.wave, "WAVE", 4);
    memcpy(h.fmt,  "fmt ", 4);
    h.fmt_size        = 16;
    h.audio_format    = 1;                 /* PCM */
    h.num_channels    = 1;
    h.sample_rate     = VOICE_TARGET_RATE_HZ;
    h.byte_rate       = VOICE_TARGET_RATE_HZ * 1 * sizeof(int16_t);
    h.block_align     = 1 * sizeof(int16_t);
    h.bits_per_sample = 16;
    memcpy(h.data, "data", 4);
    h.data_size       = (uint32_t)(samples * sizeof(int16_t));

    size_t total = sizeof(wav_header_t) + h.data_size;
    uint8_t *blob = (uint8_t *)malloc(total);
    if (!blob) return ESP_ERR_NO_MEM;
    memcpy(blob, &h, sizeof(wav_header_t));
    memcpy(blob + sizeof(wav_header_t), pcm, h.data_size);

    esp_err_t r = fatfs_write_file(path, blob, total);
    free(blob);
    if (r == ESP_OK) ESP_LOGI(TAG, "WAV 已写入 %s (%u 样本, %u 字节)", path, (unsigned)samples, (unsigned)total);
    else             ESP_LOGE(TAG, "WAV 写入 %s 失败: %s", path, esp_err_to_name(r));
    return r;
}

esp_err_t voice_capture_record_to_wav(const char *path, uint32_t duration_ms)
{
    int16_t *pcm = NULL;
    size_t n = 0;
    esp_err_t r = voice_capture_record(duration_ms, &pcm, &n);
    if (r != ESP_OK) return r;
    r = voice_capture_write_wav(path, pcm, n);
    free(pcm);
    return r;
}

/* -------------------- 下行音频(手机 TTS)重组 + 播放 --------------------
 * 手机回传 44.1k 立体声 PCM, 经 BLE 写入 voice_rx 特征, 采用与上行一致的
 * VA 帧头 + 续传分片。GATT 写回调上下文不能直接做 I2S 播放(会阻塞 BT 栈),
 * 因此重组完成后把缓冲交给独立播放任务处理。 */
static void voice_playback_task(void *arg)
{
    (void)arg;
    vc_play_item_t item;
    /* 本任务刻意不注册任务看门狗: 它以 portMAX_DELAY 阻塞等队列, 且
     * audio_play_pcm 播放一段 TTS 可能长于 TWDT 超时(5s), 注册后会把正常的
     * 空闲等待与长音频播放误判为死机而复位。其行为由用户可感知的播放结果保证。 */
    while (1) {
        if (xQueueReceive(s_vc_play_q, &item, portMAX_DELAY) == pdTRUE) {
            ESP_LOGI(TAG, "播放下行 TTS 音频 %u 帧", (unsigned)item.frames);
            if (s_state_cb) s_state_cb(VC_STATE_SPEAKING, NULL);
            /* P1-11: 不在此处做音量缩放。系统音量(beep_vol 对数曲线 + 0.8 满幅上限)
             * 统一由唯一输出层 audio_play_pcm() 施加; 这里再乘一次 vol/100 会形成
             * 二次缩放(默认 50 档时合计约 0.0126 ≈ -38dB, TTS 几乎不可闻)。
             * 本层保持直通, 避免两条音量曲线(线性 vs 对数)叠加。 */
            audio_play_pcm((const int16_t *)item.buf, item.frames);
            if (s_state_cb) s_state_cb(VC_STATE_IDLE, NULL);
            free(item.buf);
        }
    }
}

/* ---------------- 下行首包解析 (调用方需持 s_rx_asm_mux) ---------------- */

/* 判断一段数据是否“像”新 VA 首包。
 * P2-32: 重组进行中要靠它区分“续传 PCM”与“新一轮 TTS 首包”; 三重校验
 * (帧头 + 总长范围 + 4 字节对齐)把 PCM 中恰好出现 0x56 0x41 的误判概率降到极低。 */
static bool va_header_plausible(const uint8_t *data, size_t len)
{
    if (len < VOICE_HDR_SIZE || data[0] != 'V' || data[1] != 'A') {
        return false;
    }
    const voice_hdr_t *h = (const voice_hdr_t *)data;
    return h->total_len > 0 && h->total_len <= VOICE_RX_BUF_CAP && (h->total_len % 4) == 0;
}

/* 开启(或重启)一轮下行重组: 校验头 -> 释放旧缓冲 -> 分配 -> 拷首包 PCM ->
 * 启动超时定时器。返回 false 表示本包不可用, 调用方直接放弃。 */
static bool voice_downlink_begin(const uint8_t *data, size_t len)
{
    if (len < VOICE_HDR_SIZE) {
        ESP_LOGE(TAG, "下行首包过短(%u)", (unsigned)len);
        return false;
    }
    if (data[0] != 'V' || data[1] != 'A') {
        ESP_LOGE(TAG, "下行非 VA 帧头");
        return false;
    }
    const voice_hdr_t *h = (const voice_hdr_t *)data;
    if (h->total_len == 0 || h->total_len > VOICE_RX_BUF_CAP) {
        ESP_LOGE(TAG, "下行长度异常 %u", (unsigned)h->total_len);
        return false;
    }

    if (s_rx_asm.buf) free(s_rx_asm.buf);
    s_rx_asm.buf = NULL;
    s_rx_asm.active = false;
    s_rx_asm.total = 0;
    s_rx_asm.got = 0;

    uint8_t *nb = (uint8_t *)vc_malloc(h->total_len);
    if (!nb) {
        ESP_LOGE(TAG, "下行缓冲分配失败");
        return false;
    }
    s_rx_asm.buf    = nb;
    s_rx_asm.total  = h->total_len;
    s_rx_asm.got    = 0;
    s_rx_asm.active = true;
    rx_asm_timer_start();   /* P3.2: 首包启动重组超时 */

    size_t pcm_in_first = len - VOICE_HDR_SIZE;
    if (pcm_in_first > s_rx_asm.total) pcm_in_first = s_rx_asm.total;
    memcpy(s_rx_asm.buf, data + VOICE_HDR_SIZE, pcm_in_first);
    s_rx_asm.got = (uint32_t)pcm_in_first;
    ESP_LOGI(TAG, "下行开始: 总 %u 字节, 首包 PCM %u", (unsigned)s_rx_asm.total, (unsigned)pcm_in_first);
    return true;
}

/* ---- 空口实测(诊断): 旧 44.1k 'VA' 下行每秒帧率/字节率 ----
 * 与 VS 的统计同形, 用于对比两条链路真实空口能力。需求 176400B/s。
 * 口径为 ATT 写长度(每段首包含 10B 头, 占比 <2%)。 */
static int64_t  s_va_t0;
static int64_t  s_va_prev_us;
static uint32_t s_va_frames;
static uint32_t s_va_bytes;
static uint32_t s_va_gap_max_us;

static void va_rx_stats(size_t len)
{
    int64_t now = esp_timer_get_time();
    /* 静默 >2s: 重新开窗, 避免段间停顿把平均速率/最大间隔拉偏 */
    if (s_va_t0 == 0 || now - s_va_prev_us > 2000000) {
        s_va_t0 = now;
        s_va_prev_us = now;
        s_va_frames = 0;
        s_va_bytes = 0;
        s_va_gap_max_us = 0;
    }
    int64_t gap = now - s_va_prev_us;
    if (gap > (int64_t)s_va_gap_max_us) s_va_gap_max_us = (uint32_t)gap;
    s_va_prev_us = now;
    s_va_frames++;
    s_va_bytes += (uint32_t)len;

    int64_t win_us = now - s_va_t0;
    if (win_us < 1000000) return;
    uint32_t win_ms = (uint32_t)(win_us / 1000);
    ESP_LOGI(TAG, "VA 空口实测: %lu 帧/s %lu B/s(需求 176400B/s) 平均间隔=%lums 最大间隔=%lums",
             (unsigned long)((uint64_t)s_va_frames * 1000u / win_ms),
             (unsigned long)((uint64_t)s_va_bytes * 1000u / win_ms),
             (unsigned long)(s_va_frames ? win_ms / s_va_frames : 0),
             (unsigned long)(s_va_gap_max_us / 1000));
    s_va_t0 = now;
    s_va_frames = 0;
    s_va_bytes = 0;
    s_va_gap_max_us = 0;
}

/* BLE 写回调: 重组 VA 帧, 满帧后投递播放队列。
 * 全程持有 s_rx_asm_mux, 与 10s 超时回调互斥(详见锁定义处注释)。 */
static void voice_downlink_rx(const uint8_t *data, size_t len)
{
    if (data == NULL || len == 0) return;

    /* P1-B: 0x0C02 按 magic 分流。'VS' 走 AI 新链路(16k 单声道/seq 组句),
     * 必须在取锁与 VA 路径之前分流并直接返回, 保证旧 'VA' 行为完全不变。 */
    if (len >= 2 && data[0] == VS_MAGIC0 && data[1] == VS_MAGIC1) {
        ai_session_on_rx_audio(data, len);
        return;
    }

    va_rx_stats(len);

    rx_asm_lock();

    if (!s_rx_asm.active) {
        if (!voice_downlink_begin(data, len)) {
            rx_asm_unlock();
            return;
        }
    } else if (va_header_plausible(data, len)) {
        /* P2-32: 重组进行中又收到合法 VA 首包 —— 多轮 TTS 时新一段的开始。
         * 旧实现把它当成上一轮续传: 10 字节头混进 PCM 播成杂音, 旧段未满时
         * 新音频被静默丢弃。这里丢弃旧残包并重开一轮。 */
        ESP_LOGW(TAG, "下行重组中收到新 VA 首包, 丢弃旧缓冲(已收 %u/%u)",
                 (unsigned)s_rx_asm.got, (unsigned)s_rx_asm.total);
        if (!voice_downlink_begin(data, len)) {
            rx_asm_unlock();
            return;
        }
    } else {
        size_t remain = s_rx_asm.total - s_rx_asm.got;
        if (len > remain) {
            /* 超出声明总长: 不静默截断, 打日志便于定位 APP 分片错误;
             * 已收前缀仍保留, 让本段照常完成, 避免整段音频因尾部越界被丢。 */
            ESP_LOGW(TAG, "下行续传超出总长 %u 字节, 已截断(已收 %u/%u)",
                     (unsigned)(len - remain), (unsigned)s_rx_asm.got, (unsigned)s_rx_asm.total);
        }
        size_t copy = (len > remain) ? remain : len;
        memcpy(s_rx_asm.buf + s_rx_asm.got, data, copy);
        s_rx_asm.got += (uint32_t)copy;
    }

    if (s_rx_asm.active && s_rx_asm.got >= s_rx_asm.total) {
        rx_asm_timer_stop();    /* P3.2: 完成满帧, 取消超时 */
        if (s_rx_asm.total % 4 != 0) {
            ESP_LOGE(TAG, "下行长度 %u 非 4 倍数, 丢弃", (unsigned)s_rx_asm.total);
            free(s_rx_asm.buf);
        } else {
            vc_play_item_t item = { .buf = s_rx_asm.buf, .frames = s_rx_asm.total / 4 };
            if (s_vc_play_q == NULL || xQueueSend(s_vc_play_q, &item, 0) != pdTRUE) {
                /* P1-11: 丢段计数 + 限频告警(首次与每 10 段), 便于现场定位丢段规模 */
                uint32_t drops = ++s_play_drop_cnt;
                if (drops == 1 || (drops % 10) == 0) {
                    ESP_LOGW(TAG, "播放队列满: 丢弃下行分段(累计 %u 段, 本段 %u 帧)",
                             (unsigned)drops, (unsigned)item.frames);
                }
                free(s_rx_asm.buf);
            } else {
                ESP_LOGI(TAG, "下行重组完成 %u 字节, 已投递播放", (unsigned)s_rx_asm.total);
            }
        }
        s_rx_asm.buf = NULL;
        s_rx_asm.active = false;
        s_rx_asm.total = 0;
        s_rx_asm.got = 0;
    }
    rx_asm_unlock();
}

/* -------------------- Push-to-talk 任务 -------------------- */
void voice_capture_set_state_cb(voice_state_cb_t cb)
{
    s_state_cb = cb;
}

/* 单次 PTT 流程: 录音固定时长 -> BLE 上行至手机(失败回退 WAV)
 * P2-31: 所有退出路径统一发 VC_STATE_IDLE, 避免 UI 浮层永久停在“思考中” */
static void ptt_run_once(void)
{
    int16_t *pcm = NULL;
    size_t n = 0;
    if (s_state_cb) s_state_cb(VC_STATE_LISTENING, NULL);
    esp_err_t r = voice_capture_record(VC_REC_DURATION_MS, &pcm, &n);
    if (r == ESP_OK && pcm && n > 0) {
        if (s_state_cb) s_state_cb(VC_STATE_THINKING, NULL);
        r = voice_send_audio((const uint8_t *)pcm, n * sizeof(int16_t));
        if (r != ESP_OK) {
            ESP_LOGE(TAG, "BLE 上行失败: %s (回退存 WAV)", esp_err_to_name(r));
            voice_capture_write_wav("/sdcard/voice_test.wav", pcm, n);
        } else {
            ESP_LOGI(TAG, "语音已 BLE 上行至手机 (%u 字节)", (unsigned)(n * sizeof(int16_t)));
        }
    } else {
        /* 带上内存水位: 5s@44.1k 的采集缓冲要 441KB, 分配失败时能直接看出
         * 是 PSRAM 被吃光(泄漏)还是碎片化(总空闲够但没有连续块)。 */
        ESP_LOGE(TAG, "录音失败: %s (PSRAM空闲=%u 最大连续块=%u 内部空闲=%u)",
                 esp_err_to_name(r),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    }
    free(pcm);   /* 成功/失败路径统一释放, 避免失败时泄漏 pcm */
    if (s_state_cb) s_state_cb(VC_STATE_IDLE, NULL);
}

/* 供 UI 按钮异步触发一次 PTT(不阻塞调用线程) */
static void ptt_trigger_task(void *arg)
{
    (void)arg;
    ptt_run_once();
    ptt_latch_release();   /* 无论成功失败都释放门闩, 防 PTT 永久不可用 */
    vTaskDelete(NULL);
}

esp_err_t voice_capture_trigger_ptt(void)
{
    if (!ptt_latch_claim()) {
        ESP_LOGW(TAG, "上一轮 PTT 仍在进行, 忽略本次触发");
        return ESP_ERR_INVALID_STATE;
    }
    BaseType_t r = xTaskCreate(ptt_trigger_task, "ptt_trig", 4096, NULL, 5, NULL);
    if (r != pdPASS) {
        ptt_latch_release();
        ESP_LOGE(TAG, "PTT 触发任务创建失败");
        return ESP_FAIL;
    }
    return ESP_OK;
}

void voice_capture_set_key_event_cb(vc_key_event_cb_t cb)
{
    s_key_cb = cb;
}

/* 手势阈值（与方案 9.2 一致；不改采样/极性，只在上层加计时判定） */
#define KEY_DEBOUNCE_MS     30    /* 小于此值视为抖动 */
#define KEY_SHORT_MAX_MS    800   /* 短按上限 */
#define KEY_LONG_MS         800   /* 长按判定 */
#define KEY_VERY_LONG_MS    3000  /* 超长按（仅日志，深睡仍由 power.c 处理） */
#define KEY_DOUBLE_GAP_MS   350   /* 两次短按的最大间隔 */

static const char *key_ev_name(int ev)
{
    switch (ev) {
    case VC_KEY_PRESS:     return "PRESS";
    case VC_KEY_SHORT:     return "SHORT";
    case VC_KEY_DOUBLE:    return "DOUBLE";
    case VC_KEY_LONG:      return "LONG";
    case VC_KEY_RELEASE:   return "RELEASE";
    case VC_KEY_VERY_LONG: return "VERY_LONG";
    default:               return "?";
    }
}

static void key_emit(int ev, uint32_t dur)
{
    ESP_LOGI(TAG, "KEY %s dur=%ums", key_ev_name(ev), (unsigned)dur);
    if (s_key_cb) {
        s_key_cb(ev, dur);
    }
}

static void ptt_task(void *arg)
{
    (void)arg;
    gpio_set_direction(PIN_KEY, GPIO_MODE_INPUT);
    gpio_set_pull_mode(PIN_KEY, GPIO_PULLUP_ONLY);

#ifdef CONFIG_ESP_TASK_WDT_EN
    /* 常驻按键检测任务注册看门狗: 本任务卡死则短按录音彻底失效且无提示 */
    esp_task_wdt_add(NULL);
#endif

    int64_t press_start = -1;
    bool long_fired = false;
    bool very_long_fired = false;
    bool short_pending = false;          /* 等双击窗口结束才发 SHORT */
    int64_t short_deadline = 0;
    int64_t last_short_rel = 0;
    bool second_tap = false;             /* 当前这次按压是双击的第二拍 */

    while (1) {
#ifdef CONFIG_ESP_TASK_WDT_EN
        esp_task_wdt_reset();
#endif
        int64_t now = esp_timer_get_time();
        int lvl = gpio_get_level(PIN_KEY);   /* 0 = 按下（现有实测有效，不改） */

        if (lvl == 0) {
            if (press_start < 0) {
                press_start = now;
                long_fired = very_long_fired = false;
                /* 双击窗口按「第一次松开 → 第二次按下」计。原来按「松 → 松」计，
                 * 第二拍只要按住超过窗口，待发 SHORT 就会中途先发出去，于是双击
                 * 退化成一前一后两次 SHORT（进页 + 退出/不切模式）。这里只要第二
                 * 次在窗口内按下，就取消待发 SHORT，等这次松开统一发 DOUBLE。
                 * 第二拍不再补发 PRESS（按键语义已由上一拍确定）。 */
                if (short_pending &&
                    (now - last_short_rel) <= (int64_t)KEY_DOUBLE_GAP_MS * 1000) {
                    short_pending = false;
                    second_tap = true;
                } else {
                    second_tap = false;
                }
                if (s_key_cb && !second_tap) key_emit(VC_KEY_PRESS, 0);
            } else {
                uint32_t dur = (uint32_t)((now - press_start) / 1000);
                if (s_key_cb && !long_fired && dur >= KEY_LONG_MS) {
                    long_fired = true;
                    key_emit(VC_KEY_LONG, dur);
                }
                if (s_key_cb && !very_long_fired && dur >= KEY_VERY_LONG_MS) {
                    very_long_fired = true;
                    key_emit(VC_KEY_VERY_LONG, dur);
                }
            }
        } else if (press_start >= 0) {
            uint32_t dur = (uint32_t)((now - press_start) / 1000);
            press_start = -1;
            bool was_long = long_fired;
            bool was_second = second_tap;
            second_tap = false;
            long_fired = very_long_fired = false;

            if (s_key_cb == NULL) {
                /* 旧行为：未注册手势回调时，短按仍触发一次 5 秒 PTT */
                if (dur >= 80 && dur < VC_KEY_SHORT_MAX_MS) {
                    voice_capture_trigger_ptt();
                }
                /* dur >= 3s 交给 power.c 处理深度睡眠，本任务不介入 */
            } else {
                if (dur >= KEY_DEBOUNCE_MS) {
                    key_emit(VC_KEY_RELEASE, dur);
                }
                if (was_second) {
                    /* 第二拍松开 = 双击；第二拍若被按住超过短按上限，按长按处理 */
                    if (dur < KEY_SHORT_MAX_MS) {
                        key_emit(VC_KEY_DOUBLE, dur);
                    } else if (!was_long) {
                        key_emit(VC_KEY_LONG, dur);
                    }
                } else if (dur >= KEY_DEBOUNCE_MS && dur < KEY_SHORT_MAX_MS) {
                    short_pending = true;
                    short_deadline = now + (int64_t)KEY_DOUBLE_GAP_MS * 1000;
                    last_short_rel = now;
                } else if (dur >= KEY_SHORT_MAX_MS) {
                    if (!was_long) {
                        key_emit(VC_KEY_LONG, dur);   /* 轮询错过 800ms 边沿时补发 */
                    }
                }
            }
        }

        /* 双击窗口到期：上一拍是单击，发 SHORT */
        if (short_pending && now >= short_deadline) {
            short_pending = false;
            key_emit(VC_KEY_SHORT, 0);
        }

        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

esp_err_t voice_capture_start_ptt_task(void)
{
    /* 栈 4096 B：本任务在按键事件里要直接打 ESP_LOGI 并调用 UI 回调
     * (ai_page_on_key → ui_async_call/lvgl_port_lock)。2048 B 实测在第一个
     * PRESS 事件就触发 "A stack overflow in task ptt" → PANIC 重启（rst:0xc）。 */
    BaseType_t r = xTaskCreate(ptt_task, "ptt", 4096, NULL, 5, NULL);
    if (r != pdPASS) {
        ESP_LOGE(TAG, "PTT 任务创建失败 (free heap=%lu, block=%lu, internal=%lu)",
                 (unsigned long)esp_get_free_heap_size(),
                 (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                 (unsigned long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "Push-to-talk 任务已启动（短按 KEY 录音）");
    return ESP_OK;
}
