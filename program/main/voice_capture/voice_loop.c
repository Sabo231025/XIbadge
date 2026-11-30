/*
 * P1-A: 设备端本地回环链路（不依赖手机）
 *
 * 链路: KEY 按住 -> 44.1k/16bit 立体声分片采集(4800 帧 ≈108.8ms/片) -> 每片算 RMS
 *       -> 整数线性插值 16k 单声道按句累积 -> 松手 -> 16k mono 线性插值 44.1k 立体声
 *       -> 1s 环形缓冲(300ms 启动预灌/50ms 低水位迟滞) -> audio_play_pcm(44.1k 立体声) 本地回放。
 *
 * 设计要点:
 *  - 采集与回放各一个常驻任务, LVGL 线程只轮询 voice_loop_get_level() 驱动 VU/嘴型;
 *  - 环形缓冲 + 预灌即 P1-B 下行复用的最小抖动缓冲: 生产者(重采样)按片写入,
 *    消费者按 1024 帧(≈23ms)取走播放, 环满时生产者退让(backpressure), 不会丢音;
 *  - 跨片重采样: 采集侧保留上一片最后样本 + 1/160 样本整数相位, 回放侧用 1/441
 *    样本整数相位, 跨片边界无跳变; 全程无浮点重采样(仅 RMS 分贝映射用 double);
 *  - 异常路径: 无音频输入(连续 3 片读失败)收句跳过回放; 句子超 12s 提前收句;
 *    环满/欠载/回放被打断均有日志, 且任意状态都能通过 cancel 回到 IDLE, 不卡页面。
 */
#include "voice_loop.h"

#include "audio.h"
#include "gpio.h"          /* I2C_MASTER_NUM: 与 audio.c 共用同一条 I2C 总线 */
#include "driver/i2c.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include <math.h>
#include <string.h>

static const char *TAG = "VLOOP";

/* 采集/回放采样率与重采样步进(整数相位, 44.1k/16k = 441/160) */
#define VL_MONO_RATE          16000
#define VL_STEREO_RATE        44100
#define VL_CAP_STEP           441   /* 每个 16k 输出样本前进 441/160 个 44.1k 源样本 */
#define VL_CAP_DEN            160
#define VL_PLAY_SRC           441   /* 每个 44.1k 输出帧前进 160/441 个 16k 源样本 */
#define VL_PLAY_DST           160

#define VL_SENTENCE_MAX_MS    12000
#define VL_SENT_MAX_SAMPLES   (VL_MONO_RATE * VL_SENTENCE_MAX_MS / 1000)   /* 192000 */
#define VL_CAP_FRAMES         4800  /* 108.8ms; 必须是 DMA 240 帧的整数倍 */
#define VL_CAP_BYTES          (VL_CAP_FRAMES * 4)

#define VL_RING_FRAMES        88200 /* 2s 44.1k 立体声: APP 按句爆发式供数, 1s 环会周期性见底 */
/* 预灌门(迟滞): 一轮/一句开始时要攒到 300ms 才出声; 出声后低到 50ms 仍继续播,
 * 只有真的抽干才停。避免旧版"每次掉到 200ms 下限就重新攒 200ms"把抖动放大成掉帧。 */
#define VL_PREFILL_START_FRAMES   13230 /* 300ms, 仅启动/重开时使用 */
#define VL_PREFILL_RESUME_FRAMES  2205  /* 50ms, 播放中的低水位门 */
#define VL_PLAY_CHUNK_FRAMES  1024  /* 消费粒度 ≈23ms */
#define VL_PROD_CHUNK_FRAMES  1024  /* 生产粒度 */

/* 采集/回放阶段 */
#define VL_PHASE_IDLE 0
#define VL_PHASE_REC  1
#define VL_PHASE_PLAY 2

static bool s_inited;
static volatile int  s_phase = VL_PHASE_IDLE;
static volatile bool s_local_play;     /* 本地回放独占环: 期间下行块一律丢弃 */
static volatile bool s_start_req;      /* 请求开始一句 */
static volatile bool s_stop_req;       /* 松手: 收句并回放 */
static volatile bool s_cancel;         /* 丢弃/打断 */
static volatile bool s_pending_start;  /* 回放中按键: 打断后立刻续录 */
static volatile uint8_t s_level;       /* 0..100, 供 VU/嘴型 */

static SemaphoreHandle_t s_start_sem;  /* 唤醒采集任务 */
static SemaphoreHandle_t s_play_done;  /* 回放消费完成 */
static SemaphoreHandle_t s_ring_mux;
static SemaphoreHandle_t s_buf_mux;    /* 懒分配缓冲的互斥(采集与下行可能同时首次使用) */

/* 句子缓冲(16k mono, PSRAM) */
static int16_t *s_sent;
static size_t   s_sent_n;
static size_t   s_sent_cap;
/* 采集侧重采样状态 */
static int32_t  s_cap_pos;             /* 单位=1/160 源样本 */
static int16_t  s_cap_prev;
static bool     s_cap_have_prev;
/* 采集原始分片(44.1k 立体声) */
static uint8_t *s_cap_chunk;
/* 回放生产暂存(44.1k 立体声) */
static int16_t *s_prod_stage;

/* 环形缓冲(44.1k 立体声) */
static int16_t *s_ring;
static size_t   s_ring_cap;
static size_t   s_ring_head;
static size_t   s_ring_tail;
static size_t   s_ring_cnt;
static volatile bool s_ring_eof;       /* 本句已全部灌入 */
static int16_t *s_play_stage;          /* 消费暂存 1024 帧 */

/* 回放音源(本地句子或手机下行 TTS), 生产端只认这两项 */
static const int16_t *s_play_src;
static size_t   s_play_src_n;
static bool     s_play_is_dl;          /* 本次回放来自手机下行(TTS) */

/* 下行源格式: 16k 单声道(需重采样) / 44.1k 立体声(直通写环, 旧链路格式) */
#define VL_DL_MONO16   0
#define VL_DL_STEREO44 1

/* 下行连续流: 一轮 TTS 的所有块追加进同一个环/同一条回放会话, 块边界不再是断点。
 * 预读上限 1.4s(配合 2s 环): 实测 APP 供数有 0.5–0.77s 的空口空档, 1s 环 + 700ms 上限
 * 时环内最低水位会掉到 226ms, 抬高上限让开头 2.5× 预灌沉淀成更深的缓冲。 */
#define VL_DL_LOOKAHEAD_FRAMES  61740
#define VL_DL_Q_LEN             16

/* 下行块请求队列: 零拷贝, 所有权在返回 ESP_OK 时转给本模块(灌入完成/丢弃后 free) */
typedef struct {
    const int16_t *pcm;
    size_t         frames;
    uint8_t        kind;
} vl_dl_req_t;
static SemaphoreHandle_t s_dl_mux;
static SemaphoreHandle_t s_dl_sem;
static vl_dl_req_t s_dl_q[VL_DL_Q_LEN];
static size_t   s_dl_q_head;   /* 队头(最老一块): 入队下标 = (head+cnt)%LEN, 出队从 head 取并推进 */
static size_t   s_dl_q_cnt;
/* 连续流状态: 只在一轮 TTS 首块启动、整轮结束收尾 */
static volatile bool s_dl_stream;
static uint8_t  s_dl_stream_kind = VL_DL_MONO16;
static volatile bool s_dl_end_req;
static voice_loop_feed_done_cb_t s_feed_done_cb;
/* 跨块重采样状态(16k→44.1k): 相位与上一块末样本都保留, 块尾不再丢样本 */
static int32_t  s_ps_acc;
static int16_t  s_ps_prev;
static bool     s_ps_prev_ok;

/* P1-B 回调: 句子交由 BLE 接管 / 下行播放结束(触发 TTS_DONE) */
static voice_loop_sentence_cb_t s_sentence_cb;
static voice_loop_play_end_cb_t s_play_end_cb;

/* 回放统计 */
static size_t s_play_frames;
static uint32_t s_play_underrun;
static int s_play_io_err;
/* 下行灌入统计(按轮汇总; 异常仍逐条) */
static uint32_t s_dl_feed_n;           /* 本轮灌入块数 */
static uint32_t s_dl_feed_ms_sum;      /* 单块灌入用时累计(不含背压) */
static uint32_t s_dl_feed_ms_max;
static uint32_t s_dl_wait_ms_sum;      /* 单块等待环空间的背压累计 */
static uint32_t s_dl_wait_ms_max;
/* 取消丢弃计数(诊断): 断链/打断/按键取消把已提交块丢弃的累计数。
 * 连续流重构曾出现"s_cancel 置位后没有任何复位点"→后续所有下行块被静默丢弃,
 * 表现为完全无声; 验收时看这条日志即可确认是否复发。 */
static uint32_t s_dl_cancel_drop;
static void vl_dl_note_cancel_drop(void)
{
    s_dl_cancel_drop++;
    if (s_dl_cancel_drop <= 2 || (s_dl_cancel_drop % 50) == 0) {
        ESP_LOGW(TAG, "PLAY 下行取消丢弃: 累计 %u 块", (unsigned)s_dl_cancel_drop);
    }
}
/* 回放诊断: 区分“环内欠载”与“播放任务被抢占/调度延迟” */
static uint32_t s_play_min_cnt = 0xFFFFFFFFu;  /* 回放期间环内最低水位(帧), 0xFFFFFFFF=未采到 */
static uint32_t s_play_stall;          /* 相邻块启动间隔超出预期 20ms 的次数(无欠载时) */
static uint32_t s_play_stall_max_ms;   /* 最大超时量(ms) */
static int64_t  s_play_prev_us;        /* 上一块启动时刻 */
static size_t   s_play_prev_n;         /* 上一块帧数 */
static uint32_t s_play_urg_seen;       /* 上一块播放时的欠载计数快照 */
/* 预灌门迟滞状态: false=本句/本轮尚未出声(需攒到 START 阈值); true=已出声(低到 RESUME 才停) */
static bool     s_prefill_started;
/* 补料等待(含 <300ms 的短抽干): 反映"环内真的空了", 与抢占分开计 */
static uint32_t s_play_starve_episodes;
static uint32_t s_play_starve_total_ms;
static uint32_t s_play_starve_max_ms;

static bool vl_produce_source(const int16_t *src, size_t n);   /* 前置声明: 下行任务先用 */

/* ---------------- 电平 ---------------- */

static uint8_t vl_level_from_rms(double rms)
{
    /* -60dBFS..-10dBFS 线性映射到 0..100; 低于 -60dB 视为静音 */
    if (rms < 1.0) return 0;
    double db = 20.0 * log10(rms / 32768.0);
    if (db <= -60.0) return 0;
    if (db >= -10.0) return 100;
    return (uint8_t)((db + 60.0) * 2.0);
}

static double vl_rms_stereo(const int16_t *pcm, size_t frames)
{
    int64_t sum = 0;
    for (size_t i = 0; i < frames; i++) {
        int32_t v = pcm[i * 2];   /* 取左声道 */
        sum += (int64_t)v * (int64_t)v;
    }
    return frames ? sqrt((double)sum / (double)frames) : 0.0;
}

/* ---------------- 环形缓冲 ---------------- */

static void vl_ring_reset(void)
{
    xSemaphoreTake(s_ring_mux, portMAX_DELAY);
    s_ring_head = s_ring_tail = 0;
    s_ring_cnt  = 0;
    s_ring_eof  = false;
    xSemaphoreGive(s_ring_mux);
}

static uint32_t s_ring_wait_ms;       /* 生产者等待环空间累计(背压, 属正常流控) */

static bool vl_ring_wait_space(size_t n, size_t limit)
{
    if (limit > s_ring_cap) limit = s_ring_cap;
    int waited_ms = 0;
    while (1) {
        if (s_cancel) return false;
        size_t cnt;
        xSemaphoreTake(s_ring_mux, portMAX_DELAY);
        cnt = s_ring_cnt;
        xSemaphoreGive(s_ring_mux);
        if (cnt + n <= limit) return true;
        if (waited_ms >= 300 && (waited_ms % 500) == 0) {
            ESP_LOGW(TAG, "VLOOP 环满，等待消费 (cnt=%u/%u, 已等 %dms)",
                     (unsigned)cnt, (unsigned)s_ring_cap, waited_ms);
        }
        waited_ms += 10;
        s_ring_wait_ms += 10;   /* 计入背压, 用于把"正常等待消费者"从灌入耗时里剔除 */
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

static bool vl_ring_write_limited(const int16_t *frames, size_t n, size_t limit)
{
    if (s_ring == NULL || n == 0 || n > s_ring_cap) return false;
    if (!vl_ring_wait_space(n, limit)) return false;
    xSemaphoreTake(s_ring_mux, portMAX_DELAY);
    size_t head = s_ring_head;
    size_t first = s_ring_cap - head;
    if (first > n) first = n;
    memcpy(&s_ring[head * 2], frames, first * 4);
    if (n > first) memcpy(&s_ring[0], frames + first * 2, (n - first) * 4);
    s_ring_head = (head + n) % s_ring_cap;
    s_ring_cnt += n;
    xSemaphoreGive(s_ring_mux);
    return true;
}

static bool vl_ring_write(const int16_t *frames, size_t n)
{
    return vl_ring_write_limited(frames, n, s_ring_cap);
}

static size_t vl_ring_read(int16_t *dst, size_t n)
{
    xSemaphoreTake(s_ring_mux, portMAX_DELAY);
    if (n > s_ring_cnt) n = s_ring_cnt;
    size_t tail = s_ring_tail;
    size_t first = s_ring_cap - tail;
    if (first > n) first = n;
    memcpy(dst, &s_ring[tail * 2], first * 4);
    if (n > first) memcpy(dst + first * 2, &s_ring[0], (n - first) * 4);
    s_ring_tail = (tail + n) % s_ring_cap;
    s_ring_cnt -= n;
    xSemaphoreGive(s_ring_mux);
    return n;
}

/* ---------------- 回放消费 ---------------- */

static void vl_player_finish(const char *reason, bool completed)
{
    bool was_dl = s_play_is_dl;
    size_t frames = s_play_frames;

    s_level = 0;
    vl_ring_reset();
    s_play_is_dl = false;
    s_phase = VL_PHASE_IDLE;
    if (was_dl) {
        /* 一轮 TTS 收尾: 流状态在这里清掉, 下一轮首块重新启动 */
        s_dl_stream = false;
        s_dl_end_req = false;
        s_ps_prev_ok = false;
        s_ps_acc = 0;
    }
    uint32_t play_ms = (uint32_t)((uint64_t)frames * 1000u / VL_STEREO_RATE);
    /* 只有异常(欠载/写失败/打断/补料等待/调度超时)才打印明细并附水位;
     * 正常下行按“轮”汇总一条(带块数与灌入用时)。 */
    bool abnormal = (s_play_underrun > 0) || (s_play_io_err != 0) || s_cancel ||
                    (s_play_starve_episodes > 0) || (s_play_stall > 0);
    /* 背压(生产者等环空间)只在正常轮汇总里出现过; 异常轮也打出来,
     * 否则"抖动轮"恰恰看不到供速证据。 */
    uint32_t bp_avg = s_dl_feed_n ? s_dl_wait_ms_sum / s_dl_feed_n : 0;
    if (!was_dl || abnormal) {
        ESP_LOG_LEVEL(abnormal ? ESP_LOG_WARN : ESP_LOG_INFO, TAG,
                      "LOOP 回放结束(%s): 播 %u 帧(%.0fms) 欠载=%u 写失败=%d 打断=%d",
                      reason, (unsigned)frames,
                      1000.0 * (double)frames / (double)VL_STEREO_RATE,
                      (unsigned)s_play_underrun, s_play_io_err, (int)s_cancel);
        if (s_play_min_cnt != 0xFFFFFFFFu) {
            uint32_t min_ms = (uint32_t)((uint64_t)s_play_min_cnt * 1000u / VL_STEREO_RATE);
            ESP_LOG_LEVEL(abnormal ? ESP_LOG_WARN : ESP_LOG_INFO, TAG,
                          "LOOP 回放水位: 环内最低=%ums(%u帧) 补料等待=%u次/合计%ums/最长%ums 块间隔超时=%u次/最大%ums 背压平均=%ums(最大%ums)",
                          (unsigned)min_ms, (unsigned)s_play_min_cnt,
                          (unsigned)s_play_starve_episodes, (unsigned)s_play_starve_total_ms,
                          (unsigned)s_play_starve_max_ms,
                          (unsigned)s_play_stall, (unsigned)s_play_stall_max_ms,
                          (unsigned)bp_avg, (unsigned)s_dl_wait_ms_max);
        }
    } else {
        ESP_LOGI(TAG, "VLOOP 下行轮汇总: 块=%u 播放=%ums 灌入平均=%ums(最大%ums) 背压平均=%ums(最大%ums) 欠载=0 写失败=0",
                 (unsigned)s_dl_feed_n, (unsigned)play_ms,
                 (unsigned)(s_dl_feed_n ? s_dl_feed_ms_sum / s_dl_feed_n : 0),
                 (unsigned)s_dl_feed_ms_max,
                 (unsigned)(s_dl_feed_n ? s_dl_wait_ms_sum / s_dl_feed_n : 0),
                 (unsigned)s_dl_wait_ms_max);
    }
    s_dl_feed_n = 0;
    s_dl_feed_ms_sum = 0;
    s_dl_feed_ms_max = 0;
    s_dl_wait_ms_sum = 0;
    s_dl_wait_ms_max = 0;
    s_play_min_cnt = 0xFFFFFFFFu;
    s_play_prev_us = 0;
    s_play_prev_n = 0;
    s_play_urg_seen = 0;
    s_prefill_started = false;
    s_play_starve_episodes = 0;
    s_play_starve_total_ms = 0;
    s_play_starve_max_ms = 0;
    s_play_stall = 0;
    s_play_stall_max_ms = 0;
    s_play_frames = 0;
    s_play_underrun = 0;
    s_play_io_err = 0;

    if (was_dl) {
        /* 下行回放收尾: 通知 ai_session(它负责回 TTS_DONE/续播下一句)。
         * 回调在下行播放任务里执行, 只做发通知, 不得再跑 LVGL/文件等重活。 */
        voice_loop_play_end_cb_t cb = s_play_end_cb;
        if (cb) {
            cb(frames, play_ms, completed);
        }
    }
    xSemaphoreGive(s_play_done);

    /* 回放中被按键打断: 播放器已退出 PLAY, 这里唤醒采集任务开始下一句
     * (下行连续流不经过 vl_do_sentence 的等待, 必须由这里续接) */
    if (s_pending_start) {
        s_pending_start = false;
        s_cancel = false;
        s_stop_req = false;
        s_start_req = true;
        xSemaphoreGive(s_start_sem);
    }
}

static void vl_player_task(void *arg)
{
    (void)arg;
    s_play_stage = heap_caps_malloc((size_t)VL_PLAY_CHUNK_FRAMES * 4, MALLOC_CAP_SPIRAM);
    if (s_play_stage == NULL) s_play_stage = malloc((size_t)VL_PLAY_CHUNK_FRAMES * 4);
    if (s_play_stage == NULL) {
        ESP_LOGE(TAG, "回放暂存分配失败");
        vTaskDelete(NULL);
        return;
    }

    int64_t wait_since = 0;
    int64_t idle_since = 0;   /* 下行: 连续无新数据起点(与欠载记账独立, 不受其清零影响) */
    while (1) {
        if (s_phase != VL_PHASE_PLAY) {
            wait_since = 0;
            idle_since = 0;
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        if (s_cancel) {
            vl_player_finish("中断", false);
            continue;
        }

        xSemaphoreTake(s_ring_mux, portMAX_DELAY);
        size_t cnt = s_ring_cnt;
        bool eof = s_ring_eof;
        xSemaphoreGive(s_ring_mux);

        if (s_play_frames > 0 && !eof && cnt < s_play_min_cnt) s_play_min_cnt = cnt;

        /* 预灌门(迟滞): 未出声前要攒到 START(300ms); 已出声后只要 ≥RESUME(50ms) 就继续播,
         * 避免每次抖动都被重新攒 200ms 放大成掉帧。 */
        size_t gate = s_prefill_started ? VL_PREFILL_RESUME_FRAMES : VL_PREFILL_START_FRAMES;
        /* 预灌不足且未灌完: 等生产端补料, 期间统计欠载 */
        if (!eof && cnt < gate) {
            int64_t now = esp_timer_get_time();
            if (wait_since == 0) {
                wait_since = now;
                if (s_play_frames > 0) s_play_starve_episodes++;
            } else if (s_play_frames > 0 && now - wait_since > 300000) {
                s_play_underrun++;
                ESP_LOGW(TAG, "LOOP 欠载: 环空 %lldms (cnt=%u, t=%llds)",
                         (long long)((now - wait_since) / 1000), (unsigned)cnt,
                         (long long)(now / 1000000));
                wait_since = 0;
            }
            /* 下行流兜底: 连续 1.2s 没有新数据(生产者/网络中断)时置 EOF,
             * 让消费者把环内剩余音频播完再正常收尾(直接 finish 会丢掉这段尾巴) */
            if (s_play_is_dl) {
                if (idle_since == 0) {
                    idle_since = now;
                } else if (now - idle_since > 1200000) {
                    ESP_LOGW(TAG, "下行静默超时: 环内 %u 帧(%.0fms) < 预灌, 置 EOF 播完剩余",
                             (unsigned)cnt, 1000.0 * (double)cnt / (double)VL_STEREO_RATE);
                    xSemaphoreTake(s_ring_mux, portMAX_DELAY);
                    s_ring_eof = true;
                    xSemaphoreGive(s_ring_mux);
                    idle_since = 0;
                }
            }
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        idle_since = 0;
        s_prefill_started = true;   /* 已跨过启动门, 之后按低水位门判断 */
        if (wait_since != 0) {
            /* 补料恢复: 记账本段真实等待时长(阈值以上已单列欠载, 这里只记剩余) */
            uint32_t ms = (uint32_t)((esp_timer_get_time() - wait_since) / 1000);
            if (ms > 0) {
                s_play_starve_total_ms += ms;
                if (ms > s_play_starve_max_ms) s_play_starve_max_ms = ms;
            }
            wait_since = 0;
        }

        if (cnt == 0) {
            if (eof) vl_player_finish("正常", true);
            else vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }

        size_t n = (cnt > VL_PLAY_CHUNK_FRAMES) ? VL_PLAY_CHUNK_FRAMES : cnt;
        n = vl_ring_read(s_play_stage, n);
        if (n == 0) continue;

        /* 回放期间同样用真实 RMS 喂电平, 让 VU/嘴型跟着自己的声音动 */
        uint8_t lv = vl_level_from_rms(vl_rms_stereo(s_play_stage, n));
        s_level = lv;

        if (s_cancel) {          /* audio_stop 后不再启动下一片 */
            vl_player_finish("中断", false);
            continue;
        }

        /* 块启动间隔超出“上一块音频时长 + 20ms”时才计为调度超时；
         * 若期间发生过欠载等待, 则归因于欠载, 不重复计入抢占。 */
        int64_t play_t0 = esp_timer_get_time();
        if (s_play_prev_us && s_play_prev_n) {
            uint32_t exp_ms = (uint32_t)((uint64_t)s_play_prev_n * 1000u / VL_STEREO_RATE);
            uint32_t gap_ms = (uint32_t)((play_t0 - s_play_prev_us) / 1000);
            if (gap_ms > exp_ms + 20 && s_play_underrun == s_play_urg_seen) {
                s_play_stall++;
                if (gap_ms - exp_ms > s_play_stall_max_ms) s_play_stall_max_ms = gap_ms - exp_ms;
            }
        }
        s_play_prev_us = play_t0;
        s_play_prev_n = n;
        s_play_urg_seen = s_play_underrun;

        esp_err_t r = audio_play_pcm(s_play_stage, n);
        if (r != ESP_OK) {
            if (s_play_io_err == 0) {
                ESP_LOGW(TAG, "LOOP audio_play_pcm 失败: %s", esp_err_to_name(r));
            }
            s_play_io_err++;
        }
        s_play_frames += n;
    }
}

/* 44.1k 立体声直通写环(旧链路格式, 不重采样); 返回 false 表示被打断 */
static bool vl_produce_stereo_direct(const int16_t *src, size_t frames)
{
    int64_t t0 = esp_timer_get_time();
    size_t off = 0;
    while (off < frames) {
        size_t k = frames - off;
        if (k > VL_PROD_CHUNK_FRAMES) k = VL_PROD_CHUNK_FRAMES;
        if (!vl_ring_write_limited(src + off * 2, k, VL_DL_LOOKAHEAD_FRAMES)) {
            ESP_LOGW(TAG, "PLAY 下行立体声灌入被打断 (已灌 %u/%u 帧)",
                     (unsigned)off, (unsigned)frames);
            return false;
        }
        off += k;
    }
    uint32_t took_ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
    s_dl_feed_n++;
    s_dl_feed_ms_sum += took_ms;
    if (took_ms > s_dl_feed_ms_max) s_dl_feed_ms_max = took_ms;
    if (took_ms >= 40) {
        ESP_LOGW(TAG, "PLAY 下行立体声灌入偏慢: %u 帧(%.0fms音频) 用时=%ums",
                 (unsigned)frames, 1000.0 * (double)frames / (double)VL_STEREO_RATE,
                 (unsigned)took_ms);
    }
    return true;
}

/* 下行 TTS 生产任务: 独立于调用者(ai_session worker)同步重采样/等环空间,
 * 这样播放期间 ctrl 消息(尤其 INTERRUPT)仍能被及时处理。
 * 一轮 TTS 的所有块追加进同一个环, 只在本轮首块启动、末块收尾。 */

static size_t vl_produce_stream(const int16_t *src, size_t n, bool *ok, uint32_t *feed_ms);
static size_t vl_produce_stream_flush(bool *ok);

static void vl_dl_start_stream(uint8_t kind)
{
    vl_ring_reset();
    while (xSemaphoreTake(s_play_done, 0) == pdTRUE) { }
    s_play_frames = 0;
    s_play_underrun = 0;
    s_play_io_err = 0;
    s_play_min_cnt = 0xFFFFFFFFu;
    s_play_prev_us = 0;
    s_play_prev_n = 0;
    s_play_urg_seen = 0;
    s_prefill_started = false;
    s_play_stall = 0;
    s_play_stall_max_ms = 0;
    s_play_starve_episodes = 0;
    s_play_starve_total_ms = 0;
    s_play_starve_max_ms = 0;
    s_dl_feed_n = 0;
    s_dl_feed_ms_sum = 0;
    s_dl_feed_ms_max = 0;
    s_ps_acc = 0;
    s_ps_prev = 0;
    s_ps_prev_ok = false;
    s_play_is_dl = true;
    s_play_src = NULL;
    s_play_src_n = 0;
    s_cancel = false;
    s_dl_stream_kind = kind;
    s_dl_stream = true;
    s_dl_end_req = false;
    s_phase = VL_PHASE_PLAY;
}

/* 丢弃队列中所有块: 所有权在提交时已转给本模块, 这里 free 并通知调用方 */
static void vl_dl_drop_queue(bool notify)
{
    for (;;) {
        vl_dl_req_t req;
        bool have = false;
        xSemaphoreTake(s_dl_mux, portMAX_DELAY);
        if (s_dl_q_cnt > 0) {
            req = s_dl_q[s_dl_q_head];
            s_dl_q_head = (s_dl_q_head + 1) % VL_DL_Q_LEN;
            s_dl_q_cnt--;
            have = true;
        }
        xSemaphoreGive(s_dl_mux);
        if (!have) break;
        free((void *)req.pcm);
        vl_dl_note_cancel_drop();
        if (notify && s_feed_done_cb) s_feed_done_cb(0, false);
    }
}

/* 打断/会话结束: 整条流作废, 不让脏数据续到下一轮 */
static void vl_dl_stream_abort(void)
{
    vl_dl_drop_queue(true);
    s_dl_stream = false;
    s_dl_end_req = false;
    s_ps_prev_ok = false;
    s_ps_acc = 0;
}

static void vl_dl_producer_task(void *arg)
{
    (void)arg;
    while (1) {
        if (xSemaphoreTake(s_dl_sem, portMAX_DELAY) != pdTRUE) continue;

        for (;;) {
            vl_dl_req_t req;
            bool have = false;
            bool end = false;
            xSemaphoreTake(s_dl_mux, portMAX_DELAY);
            if (s_dl_q_cnt > 0) {
                req = s_dl_q[s_dl_q_head];
                s_dl_q_head = (s_dl_q_head + 1) % VL_DL_Q_LEN;
                s_dl_q_cnt--;
                have = true;
            } else if (s_dl_end_req && s_dl_stream && s_phase == VL_PHASE_PLAY) {
                s_dl_end_req = false;
                end = true;
            }
            xSemaphoreGive(s_dl_mux);

            if (!have) {
                /* 只有队列真的空了才收掉取消: 不能在取块前无条件 abort, 否则断链/打断
                 * 留下的 s_cancel 会永久挡住后续新到的块(没有任何新块能触发复位) */
                if (s_cancel) {
                    vl_dl_stream_abort();
                    break;
                }
                if (end) {
                    bool ok = true;
                    vl_produce_stream_flush(&ok);
                    if (ok) {
                        s_ring_eof = true;   /* 本轮全部灌入: 让消费者播完收尾 */
                    } else {
                        ESP_LOGW(TAG, "PLAY 下行流尾补齐被打断, 交由静默兜底收尾");
                    }
                }
                break;
            }

            /* 采集/本地回放期间到达的下行块(通常是打断后的残留): 丢弃, 不抢用同一环 */
            if (s_phase == VL_PHASE_REC || s_local_play) {
                free((void *)req.pcm);
                if (s_feed_done_cb) s_feed_done_cb(0, false);
                continue;
            }

            /* 新一轮(或上一轮已收尾): 启动连续流, 一轮只做一次。
             * 注意: 不能用 s_ring_eof 判定新轮 —— APP 文本朗读路径每句末都会请求收尾,
             * EOF 置位时上一句尾部往往还在播, 此时新句到达若重置环, 会直接丢掉未播尾部
             * (实测对账 -226ms/-593ms/-1727ms), 且每次都要等旧轮结束再重新预灌。 */
            bool new_round = (!s_dl_stream || s_phase != VL_PHASE_PLAY);
            if (new_round && s_cancel) {
                if (s_start_req || s_pending_start) {
                    /* 按键打断仍是当前意图: 保留取消, 本块按残留丢弃 */
                    free((void *)req.pcm);
                    if (s_feed_done_cb) s_feed_done_cb(0, false);
                    continue;
                }
                /* 只清"上一轮遗留的取消": 断链/APP 打断后新块到达即视为新一轮。
                 * 旧版在取块前就 abort, 导致这里永远不可达 → 全程无声的回归。 */
                s_cancel = false;
                ESP_LOGW(TAG, "PLAY 下行新轮: 清除上一轮遗留取消 (累计取消丢弃=%u 块)",
                         (unsigned)s_dl_cancel_drop);
            }
            if (new_round) {
                /* 收尾请求可能早于首块灌入到达(离线朗读每句末即调用): 跨启动保留,
                 * 否则本块灌完后不会置 EOF, 尾部只能等 1.2s 静默兜底 */
                bool pending_end = s_dl_end_req;
                int waited = 0;
                while (s_phase == VL_PHASE_PLAY && waited < 1500) {
                    vTaskDelay(pdMS_TO_TICKS(5));
                    waited += 5;
                }
                vl_dl_start_stream(req.kind);
                s_dl_end_req = pending_end;
                if (req.kind == VL_DL_STEREO44) {
                    ESP_LOGI(TAG, "PLAY 下行 TTS 开始(连续流): %u 帧(%.0fms@44.1k 立体声, 直通)",
                             (unsigned)req.frames,
                             1000.0 * (double)req.frames / (double)VL_STEREO_RATE);
                } else {
                    ESP_LOGI(TAG, "PLAY 下行 TTS 开始(连续流): %u 样本(%.0fms@16k)",
                             (unsigned)req.frames,
                             1000.0 * (double)req.frames / (double)VL_MONO_RATE);
                }
            }

            if (req.kind != s_dl_stream_kind) {
                /* 格式变化: 整条流作废重建(环/重采样相位/统计全部重置), 本块即新流首块 */
                ESP_LOGW(TAG, "下行块格式变化(%u->%u), 重置整条流",
                         (unsigned)s_dl_stream_kind, (unsigned)req.kind);
                vl_dl_start_stream(req.kind);
            }

            if (!new_round && s_ring_eof) {
                /* 上一句已置 EOF 但尾部还没播完: 新块直接续在环尾, 必须清 EOF,
                 * 否则消费者播到环空就收尾, 后面的数据留在环里没人播。 */
                s_ring_eof = false;
            }

            size_t out_frames = 0;
            bool ok = true;
            if (req.kind == VL_DL_STEREO44) {
                ok = vl_produce_stereo_direct(req.pcm, req.frames);
                out_frames = ok ? req.frames : 0;
            } else {
                uint32_t feed_ms = 0;
                out_frames = vl_produce_stream(req.pcm, req.frames, &ok, &feed_ms);
            }
            free((void *)req.pcm);
            if (!ok && s_cancel) vl_dl_note_cancel_drop();   /* 灌入中被取消的块计入丢弃 */
            if (s_feed_done_cb) s_feed_done_cb(out_frames, ok);
            /* 失败只可能来自 s_cancel(环写入被取消), 由取消方负责复位, 这里不再置位:
             * 否则可能覆盖"按键打断后已重新开始采集"的 s_cancel=false */
        }
    }
}

/* ---------------- 采集 + 重采样 ---------------- */

static bool vl_ensure_buffers(void)
{
    static bool logged;
    if (s_buf_mux) xSemaphoreTake(s_buf_mux, portMAX_DELAY);
    if (s_sent == NULL) {
        s_sent = heap_caps_malloc((size_t)VL_SENT_MAX_SAMPLES * 2, MALLOC_CAP_SPIRAM);
        s_sent_cap = VL_SENT_MAX_SAMPLES;
    }
    if (s_ring == NULL) {
        s_ring = heap_caps_malloc((size_t)VL_RING_FRAMES * 4, MALLOC_CAP_SPIRAM);
        s_ring_cap = VL_RING_FRAMES;
    }
    if (s_cap_chunk == NULL) {
        s_cap_chunk = heap_caps_malloc(VL_CAP_BYTES, MALLOC_CAP_SPIRAM);
    }
    if (s_prod_stage == NULL) {
        s_prod_stage = heap_caps_malloc((size_t)VL_PROD_CHUNK_FRAMES * 4, MALLOC_CAP_SPIRAM);
    }
    if (s_sent == NULL || s_ring == NULL || s_cap_chunk == NULL || s_prod_stage == NULL) {
        ESP_LOGE(TAG, "回环缓冲分配失败 sent=%p ring=%p chunk=%p stage=%p "
                 "(PSRAM空闲=%uKB 最大块=%uKB)",
                 (void *)s_sent, (void *)s_ring, (void *)s_cap_chunk, (void *)s_prod_stage,
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024),
                 (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) / 1024));
        if (s_buf_mux) xSemaphoreGive(s_buf_mux);
        return false;
    }
    if (!logged) {
        logged = true;
        ESP_LOGI(TAG, "回环缓冲就绪: 句子=%uKB(%ds) 环=%uKB(1s) 片=%uKB",
                 (unsigned)(VL_SENT_MAX_SAMPLES * 2 / 1024), VL_SENTENCE_MAX_MS / 1000,
                 (unsigned)(VL_RING_FRAMES * 4 / 1024), (unsigned)(VL_CAP_BYTES / 1024));
    }
    if (s_buf_mux) xSemaphoreGive(s_buf_mux);
    return true;
}

/* 44.1k 立体声分片 -> 16k mono, 追加到句子缓冲; chunk_start 为本片首样本绝对下标 */
static void vl_capture_resample(const uint8_t *chunk, size_t frames, size_t chunk_start)
{
    const int16_t *pcm = (const int16_t *)chunk;
    size_t end = chunk_start + frames;

    while (1) {
        size_t i0 = (size_t)(s_cap_pos / VL_CAP_DEN);
        size_t frac = (size_t)(s_cap_pos % VL_CAP_DEN);
        if (i0 + 1 >= end) break;                  /* 需要一个后继样本, 留给下一片 */

        long rel = (long)i0 - (long)chunk_start;
        int16_t s0;
        int16_t s1;
        if (rel < 0) {                             /* 落在上一片最后样本处 */
            if (!s_cap_have_prev) break;
            s0 = s_cap_prev;
            s1 = pcm[0];
        } else {
            s0 = pcm[rel * 2];
            s1 = pcm[(rel + 1) * 2];
        }

        int32_t v = ((int32_t)(VL_CAP_DEN - frac) * s0 +
                     (int32_t)frac * s1) / (int32_t)VL_CAP_DEN;
        if (s_sent_n >= s_sent_cap) return;
        s_sent[s_sent_n++] = (int16_t)v;
        s_cap_pos += VL_CAP_STEP;                  /* 前进 441/160 个源样本 */
    }

    s_cap_prev = pcm[(frames - 1) * 2];
    s_cap_have_prev = true;
}

/* 收句时补齐最后 1 个插值点(用最后样本) */
static void vl_capture_flush(size_t total_src)
{
    size_t i0 = (size_t)(s_cap_pos / VL_CAP_DEN);
    if (s_cap_have_prev && i0 < total_src && s_sent_n < s_sent_cap) {
        s_sent[s_sent_n++] = s_cap_prev;
    }
}

/* 16k mono -> 44.1k stereo 灌入环形缓冲; 返回 false 表示被打断 */
static bool vl_produce_source(const int16_t *src, size_t n)
{
    size_t out_frames = 0;
    uint32_t acc = 0;      /* 单位=1/441 源样本 */
    size_t idx = 0;
    int64_t t0 = esp_timer_get_time();

    while (idx + 1 < n) {
        size_t k = 0;
        while (k < VL_PROD_CHUNK_FRAMES && idx + 1 < n) {
            int32_t v = ((int32_t)(VL_PLAY_SRC - acc) * src[idx] +
                         (int32_t)acc * src[idx + 1]) / (int32_t)VL_PLAY_SRC;
            if (v > 32767) v = 32767;
            if (v < -32768) v = -32768;
            s_prod_stage[k * 2]     = (int16_t)v;
            s_prod_stage[k * 2 + 1] = (int16_t)v;   /* 单声道复制到左右 */
            k++;
            acc += VL_PLAY_DST;                      /* 前进 160/441 个源样本 */
            idx += acc / VL_PLAY_SRC;
            acc %= VL_PLAY_SRC;
        }
        if (k == 0) break;
        if (!vl_ring_write(s_prod_stage, k)) {
            ESP_LOGW(TAG, "LOOP 灌入被打断 (已灌 %u 帧)", (unsigned)out_frames);
            return false;
        }
        out_frames += k;

        /* 每约 0.5s 打一条进度, 避免刷屏 */
        if ((out_frames / (VL_STEREO_RATE / 2)) !=
            ((out_frames - k) / (VL_STEREO_RATE / 2))) {
            ESP_LOGI(TAG, "LOOP 灌入 %u/%u 帧 (%.0fms)",
                     (unsigned)out_frames, (unsigned)((n - 1) * 441 / 160),
                     1000.0 * (double)out_frames / (double)VL_STEREO_RATE);
        }
    }
    uint32_t feed_ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
    ESP_LOGI(TAG, "LOOP 灌入完成: %u 帧(%.0fms) 用时=%ums",
             (unsigned)out_frames, 1000.0 * (double)out_frames / (double)VL_STEREO_RATE,
             (unsigned)feed_ms);
    return true;
}

/* 连续流重采样用的虚拟样本: v[0]=上一块末样本(若有), v[k]=src[k-1] */
static int16_t vl_stream_sample(const int16_t *src, size_t vi)
{
    if (s_ps_prev_ok) return (vi == 0) ? s_ps_prev : src[vi - 1];
    return src[vi];
}

/* 16k mono -> 44.1k stereo 连续流灌入:
 * 相位 s_ps_acc 与上一块末样本跨块保留, 块尾最后一个样本不再丢弃;
 * 块间只是追加写, 不再重置环/相位。返回灌入帧数, *ok=false 表示被打断。 */
static size_t vl_produce_stream(const int16_t *src, size_t n, bool *ok, uint32_t *feed_ms)
{
    size_t out_frames = 0;
    int64_t t0 = esp_timer_get_time();
    uint32_t wait0 = s_ring_wait_ms;
    *ok = true;
    *feed_ms = 0;
    if (n == 0) return 0;

    /* 虚拟序列长度: 有上一块末样本时多 1 个插值起点 */
    size_t vlen = n + (s_ps_prev_ok ? 1u : 0u);
    size_t vi = 0;
    int32_t acc = s_ps_acc;

    while (vi + 1 < vlen) {
        size_t k = 0;
        while (k < VL_PROD_CHUNK_FRAMES && vi + 1 < vlen) {
            int16_t s0 = vl_stream_sample(src, vi);
            int16_t s1 = vl_stream_sample(src, vi + 1);
            int32_t v = ((int32_t)(VL_PLAY_SRC - acc) * s0 +
                         (int32_t)acc * s1) / (int32_t)VL_PLAY_SRC;
            if (v > 32767) v = 32767;
            if (v < -32768) v = -32768;
            s_prod_stage[k * 2]     = (int16_t)v;
            s_prod_stage[k * 2 + 1] = (int16_t)v;   /* 单声道复制到左右 */
            k++;
            acc += VL_PLAY_DST;                      /* 前进 160/441 个源样本 */
            vi += acc / VL_PLAY_SRC;
            acc %= VL_PLAY_SRC;
        }
        if (k == 0) break;
        if (!vl_ring_write_limited(s_prod_stage, k, VL_DL_LOOKAHEAD_FRAMES)) {
            *ok = false;
            ESP_LOGW(TAG, "VLOOP 下行灌入被打断 (已灌 %u 帧)", (unsigned)out_frames);
            break;
        }
        out_frames += k;
    }

    /* 保存跨块状态: 未完成插值点用当前左端点样本续接下一块 */
    s_ps_acc = acc;
    if (vi < vlen) {
        s_ps_prev = vl_stream_sample(src, vi);
        s_ps_prev_ok = true;
    }

    *feed_ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
    /* 剔除等待环空间的背压时间: 背压=环已灌满, 属正常流控, 不算"灌入慢" */
    uint32_t waited = s_ring_wait_ms - wait0;
    s_dl_wait_ms_sum += waited;
    if (waited > s_dl_wait_ms_max) s_dl_wait_ms_max = waited;
    *feed_ms = (*feed_ms > waited) ? (*feed_ms - waited) : 0;
    s_dl_feed_n++;
    s_dl_feed_ms_sum += *feed_ms;
    if (*feed_ms > s_dl_feed_ms_max) s_dl_feed_ms_max = *feed_ms;
    if (*feed_ms >= 40) {
        ESP_LOGW(TAG, "VLOOP 下行灌入偏慢: %u 帧(%.0fms音频) 用时=%ums",
                 (unsigned)out_frames, 1000.0 * (double)out_frames / (double)VL_STEREO_RATE,
                 (unsigned)*feed_ms);
    }
    return out_frames;
}

/* 整轮结束: 补齐最后一个插值点(否则流尾会截断 1 个 16k 样本) */
static size_t vl_produce_stream_flush(bool *ok)
{
    *ok = true;
    if (!s_ps_prev_ok) return 0;
    int16_t v = s_ps_prev;
    s_prod_stage[0] = v;
    s_prod_stage[1] = v;
    if (!vl_ring_write_limited(s_prod_stage, 1, VL_DL_LOOKAHEAD_FRAMES)) {
        *ok = false;
        return 0;
    }
    s_ps_prev_ok = false;
    s_ps_acc = 0;
    s_dl_feed_n++;
    return 1;
}

static void vl_do_sentence(void)
{
    s_phase = VL_PHASE_REC;
    s_level = 0;
    s_sent_n = 0;
    s_cap_pos = 0;
    s_cap_have_prev = false;

    if (!vl_ensure_buffers() || s_sent == NULL) {
        s_phase = VL_PHASE_IDLE;
        return;
    }

    int64_t t0 = esp_timer_get_time();
    int64_t peak = 0;
    int fails = 0;
    uint32_t chunks = 0;
    size_t total_src = 0;

    ESP_LOGI(TAG, "CAP 开始（松手收句，上限 %dms）", VL_SENTENCE_MAX_MS);

    while (!s_stop_req && !s_cancel) {
        esp_err_t r = audio_record(s_cap_chunk, VL_CAP_BYTES, 500);
        if (r != ESP_OK) {
            fails++;
            ESP_LOGW(TAG, "CAP 采集失败 %d/3: %s", fails, esp_err_to_name(r));
            if (fails >= 3) break;
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        fails = 0;

        double rms = vl_rms_stereo((const int16_t *)s_cap_chunk, VL_CAP_FRAMES);
        uint8_t lv = vl_level_from_rms(rms);
        s_level = lv;
        if ((int64_t)rms > peak) peak = (int64_t)rms;

        vl_capture_resample(s_cap_chunk, VL_CAP_FRAMES, total_src);
        total_src += VL_CAP_FRAMES;
        chunks++;

        ESP_LOGI(TAG, "CAP 片=%u rms=%u 电平=%u 累计=%u样本 %ums",
                 (unsigned)chunks, (unsigned)rms, lv, (unsigned)s_sent_n,
                 (unsigned)((esp_timer_get_time() - t0) / 1000));

        if (s_sent_n >= s_sent_cap) {
            ESP_LOGW(TAG, "CAP 达到 %ds 上限，提前收句", VL_SENTENCE_MAX_MS / 1000);
            break;
        }
    }

    vl_capture_flush(total_src);
    s_level = 0;

    int64_t dur_ms = (esp_timer_get_time() - t0) / 1000;
    ESP_LOGI(TAG, "CAP 收句: 时长=%lldms 片=%u 16k样本=%u 峰值RMS=%lld 取消=%d",
             (long long)dur_ms, (unsigned)chunks, (unsigned)s_sent_n,
             (long long)peak, (int)s_cancel);

    if (s_cancel || s_sent_n < 2) {
        ESP_LOGW(TAG, "LOOP 跳过回放（取消或样本不足）");
        return;
    }

    /* P1-B: 会话可用时整句交给 BLE 上行, 设备不做本地回放(避免自己听到自己) */
    voice_loop_sentence_cb_t scb = s_sentence_cb;
    if (scb && scb(s_sent, s_sent_n)) {
        ESP_LOGI(TAG, "LOOP 本句已交由 BLE 上行，跳过本地回放 (%u 样本)",
                 (unsigned)s_sent_n);
        return;
    }

    vl_ring_reset();                 /* 先清环, 再切 PLAY, 消费者不会读到旧数据 */
    while (xSemaphoreTake(s_play_done, 0) == pdTRUE) { }   /* 清掉上一轮遗留信号 */
    s_play_frames = 0;
    s_play_underrun = 0;
    s_play_io_err = 0;
    s_play_src = s_sent;
    s_play_src_n = s_sent_n;
    s_play_is_dl = false;
    s_local_play = true;             /* 本地回放独占环, + 抢占录音 */
    s_phase = VL_PHASE_PLAY;

    bool produced = vl_produce_source(s_play_src, s_play_src_n);
    s_ring_eof = true;

    if (produced) {
        if (xSemaphoreTake(s_play_done, pdMS_TO_TICKS(20000)) != pdTRUE) {
            ESP_LOGW(TAG, "LOOP 等待回放结束超时(20s)，强制打断");
            s_cancel = true;
            audio_stop();
        }
    } else {
        xSemaphoreTake(s_play_done, pdMS_TO_TICKS(3000));
    }
    s_local_play = false;
}

/* ---------------- 任务 ---------------- */

static void vl_worker_task(void *arg)
{
    (void)arg;
    while (1) {
        if (xSemaphoreTake(s_start_sem, portMAX_DELAY) != pdTRUE) continue;
        if (!s_start_req) continue;
        s_start_req = false;

        vl_do_sentence();
        s_phase = VL_PHASE_IDLE;

        if (s_pending_start) {
            s_pending_start = false;
            s_cancel = false;
            s_stop_req = false;
            s_start_req = true;
            xSemaphoreGive(s_start_sem);
        }
    }
}

/* ---------------- ES8311 ADC 音量补丁（见下方 voice_loop_init 说明） ---------------- */

static esp_err_t vl_es8311_write(uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = {reg, val};
    i2c_cmd_handle_t cmd = i2c_cmd_link_create();
    if (cmd == NULL) return ESP_ERR_NO_MEM;
    i2c_master_start(cmd);
    i2c_master_write_byte(cmd, (ES8311_I2C_ADDR << 1) | I2C_MASTER_WRITE, true);
    i2c_master_write(cmd, buf, sizeof(buf), true);
    i2c_master_stop(cmd);
    esp_err_t ret = i2c_master_cmd_begin(I2C_MASTER_NUM, cmd, pdMS_TO_TICKS(100));
    i2c_cmd_link_delete(cmd);
    return ret;
}

static esp_err_t vl_es8311_read(uint8_t reg, uint8_t *val)
{
    if (val == NULL) return ESP_ERR_INVALID_ARG;
    *val = 0;
    i2c_cmd_handle_t cmd = i2c_cmd_link_create();
    if (cmd == NULL) return ESP_ERR_NO_MEM;
    i2c_master_start(cmd);
    i2c_master_write_byte(cmd, (ES8311_I2C_ADDR << 1) | I2C_MASTER_WRITE, true);
    i2c_master_write_byte(cmd, reg, true);
    i2c_master_start(cmd);
    i2c_master_write_byte(cmd, (ES8311_I2C_ADDR << 1) | I2C_MASTER_READ, true);
    i2c_master_read_byte(cmd, val, I2C_MASTER_NACK);
    i2c_master_stop(cmd);
    esp_err_t ret = i2c_master_cmd_begin(I2C_MASTER_NUM, cmd, pdMS_TO_TICKS(100));
    i2c_cmd_link_delete(cmd);
    return ret;
}

/* P1-A 实测发现的链路断点: audio.c 的 es8311_init_mic 把 0x14 写成 0x00(清掉 LINSEL,
 * Mic1p-Mic1n 未接入), 且从未写 0x17(ADC 数字音量, 默认 -95.5dB 数字静音), 0x16 保持
 * 默认 0x04(ADC_SCALE=+24dB)。结果是采集 PCM 恒为 0; 只补 0x17 又会因 +24dB 数字增益
 * 长时间削顶(RMS≈23000 恒定)。audio.c 有 TEMP-AUDIO 挂起改动、本轮不能改/不能提交,
 * 故在此用共享 I2C 总线按 datasheet 修正(等价于 audio.c 里 DAC 0x32=0xBF 的同类修复):
 *   0x14 = 0x10  LINSEL=1(Mic1p-Mic1n), PGAGAIN=0(0dB)
 *   0x16 = 0x00  ADC_SCALE=0dB(默认 +24dB 对本机麦克风过曝)
 *   0x17 = 0xBF  ADC_VOLUME=0dB
 * 待 audio.c 合并挂起改动后, 应把这三条挪回 es8311_init_mic, 并删除本段。 */
static void vl_es8311_mic_unmute(void)
{
    esp_err_t w1 = vl_es8311_write(0x14, 0x10);
    esp_err_t w2 = vl_es8311_write(0x16, 0x00);
    esp_err_t w3 = vl_es8311_write(0x17, 0xBF);
    uint8_t r14 = 0, r16 = 0, r17 = 0;
    vl_es8311_read(0x14, &r14);
    vl_es8311_read(0x16, &r16);
    vl_es8311_read(0x17, &r17);
    ESP_LOGI(TAG, "ES8311 麦克风修正: 0x14=0x%02X(%s) 0x16=0x%02X(%s) 0x17=0x%02X(%s) [回读]",
             r14, esp_err_to_name(w1), r16, esp_err_to_name(w2), r17, esp_err_to_name(w3));
}

esp_err_t voice_loop_init(void)
{
    if (s_inited) return ESP_OK;

    s_ring_mux = xSemaphoreCreateMutex();
    s_buf_mux = xSemaphoreCreateMutex();
    s_start_sem = xSemaphoreCreateBinary();
    s_play_done = xSemaphoreCreateBinary();
    s_dl_mux = xSemaphoreCreateMutex();
    s_dl_sem = xSemaphoreCreateBinary();
    if (s_ring_mux == NULL || s_buf_mux == NULL || s_start_sem == NULL ||
        s_play_done == NULL || s_dl_mux == NULL || s_dl_sem == NULL) {
        ESP_LOGE(TAG, "回环信号量创建失败");
        return ESP_ERR_NO_MEM;
    }

    BaseType_t r1 = xTaskCreate(vl_worker_task, "vloop_cap", 4096, NULL, 5, NULL);
    BaseType_t r2 = xTaskCreate(vl_player_task, "vloop_play", 4096, NULL, 6, NULL);
    BaseType_t r3 = xTaskCreate(vl_dl_producer_task, "vloop_dl", 4096, NULL, 5, NULL);
    if (r1 != pdPASS || r2 != pdPASS || r3 != pdPASS) {
        ESP_LOGE(TAG, "回环任务创建失败 worker=%d player=%d dl=%d",
                 (int)r1, (int)r2, (int)r3);
        return ESP_FAIL;
    }

    s_inited = true;

    /* 全双工时钟: 仅 enable RX 时 TX 时钟不跑, 首次 i2s_channel_read 会一直超时
     * (实测连续 3 片 ESP_ERR_TIMEOUT, 采集全零)。先把 TX 通道常开, 让 BCLK/WS 起振;
     * audio.c 之后的 ensure_started 会容忍 INVALID_STATE, 不影响正常播放。 */
    i2s_chan_handle_t tx = audio_get_i2s_tx_handle();
    if (tx != NULL) {
        esp_err_t txr = i2s_channel_enable(tx);
        if (txr != ESP_OK && txr != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(TAG, "TX 预使能失败: %s", esp_err_to_name(txr));
        }
    }
    /* audio.c 麦克风初始化漏写 ADC 音量(全零静音)的绕行修复, 详见函数注释 */
    vl_es8311_mic_unmute();

    ESP_LOGI(TAG, "本地回环链路就绪（采集 44.1k->16k mono / 回放 16k->44.1k stereo, 环 1s）");
    return ESP_OK;
}

esp_err_t voice_loop_start(void)
{
    if (!s_inited) return ESP_ERR_INVALID_STATE;
    if (s_phase == VL_PHASE_REC) {
        ESP_LOGW(TAG, "已在采集，忽略重复开始");
        return ESP_ERR_INVALID_STATE;
    }
    if (s_phase == VL_PHASE_PLAY) {
        ESP_LOGI(TAG, "回放中再次按键 -> 打断回放并准备下一句");
        s_cancel = true;
        audio_stop();
        s_pending_start = true;
        return ESP_OK;
    }

    s_cancel = false;
    s_stop_req = false;
    s_start_req = true;
    xSemaphoreGive(s_start_sem);
    return ESP_OK;
}

esp_err_t voice_loop_finish(void)
{
    if (!s_inited) return ESP_ERR_INVALID_STATE;
    s_stop_req = true;      /* 采集任务下一次循环即收句; 未起录则下一次 start 前被清掉 */
    return ESP_OK;
}

void voice_loop_cancel(void)
{
    s_pending_start = false;
    s_cancel = true;
    /* 唤醒下行灌入任务, 让它尽快丢弃队列/收尾(等待中的块也要能及时退出) */
    if (s_dl_sem) xSemaphoreGive(s_dl_sem);
    /* 同步丢弃待灌块: 打断/会话结束时旧块不能续到下一轮(所有权与回调一次到位) */
    if (s_inited && s_dl_mux) vl_dl_drop_queue(true);
    if (s_phase == VL_PHASE_PLAY) audio_stop();
}

/* ---------------- P1-B: 回调与下行播放 ---------------- */

void voice_loop_set_sentence_cb(voice_loop_sentence_cb_t cb)
{
    s_sentence_cb = cb;
}

void voice_loop_set_play_end_cb(voice_loop_play_end_cb_t cb)
{
    s_play_end_cb = cb;
}

void voice_loop_set_feed_done_cb(voice_loop_feed_done_cb_t cb)
{
    s_feed_done_cb = cb;
}

void voice_loop_dl_stream_end(void)
{
    if (!s_inited || s_dl_mux == NULL) return;
    xSemaphoreTake(s_dl_mux, portMAX_DELAY);
    s_dl_end_req = true;
    xSemaphoreGive(s_dl_mux);
    xSemaphoreGive(s_dl_sem);
}

static esp_err_t vl_dl_submit(const int16_t *pcm, size_t frames, uint8_t kind)
{
    if (!s_inited || pcm == NULL || frames < 2) {
        return ESP_ERR_INVALID_ARG;
    }
    /* 首次下行可能早于任何一次录音(此前缓冲是懒分配的, 会导致 s_prod_stage/s_ring 为 NULL
     * 而在 vloop_dl 里 StoreProhibited 复位), 这里补上分配 */
    if (!vl_ensure_buffers()) {
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreTake(s_dl_mux, portMAX_DELAY);
    if (s_dl_q_cnt >= VL_DL_Q_LEN) {
        xSemaphoreGive(s_dl_mux);
        return ESP_ERR_INVALID_STATE;   /* 队列满, 由调用方排队 */
    }
    size_t idx = (s_dl_q_head + s_dl_q_cnt) % VL_DL_Q_LEN;
    s_dl_q[idx].pcm = pcm;
    s_dl_q[idx].frames = frames;
    s_dl_q[idx].kind = kind;
    s_dl_q_cnt++;
    xSemaphoreGive(s_dl_mux);
    xSemaphoreGive(s_dl_sem);
    return ESP_OK;
}

esp_err_t voice_loop_play_pcm16(const int16_t *pcm16k, size_t frames)
{
    return vl_dl_submit(pcm16k, frames, VL_DL_MONO16);
}

esp_err_t voice_loop_play_pcm44_stereo(const int16_t *pcm44, size_t frames)
{
    return vl_dl_submit(pcm44, frames, VL_DL_STEREO44);
}

uint8_t voice_loop_get_level(void)
{
    return s_level;
}

bool voice_loop_busy(void)
{
    return s_phase != VL_PHASE_IDLE;
}

bool voice_loop_is_recording(void)
{
    return s_phase == VL_PHASE_REC;
}
