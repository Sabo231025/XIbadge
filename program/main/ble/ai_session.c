/*
 * P1-B: AI 对话会话设备侧协议实现（协议真源 v1.6）
 *
 * 通道:
 *   0x0C03 ai_ctrl  APP->设备, Write 有响应 (信封 [type 1B][len 1B][payload])
 *   0x0C04 ai_state 设备->APP, Notify      (信封同上, 会话外一律不发)
 *   0x0C02           下行: 'VS' 新链路 / 'VA' 旧链路(voice_capture 分流)
 *   0x0C01           上行: 'VS' 流式语音
 *
 * 线程模型(硬约束: BTC_TASK 栈约 4KB):
 *   on_ctrl / on_rx_audio 只做结构校验 + 深拷贝入队, 绝不做组句/播放/重采样;
 *   解析、VS 组句、下行播放、上行分包全部在本模块 worker(4KB 栈)内完成。
 *   上行分包在 voice_loop 采集任务里执行(由句子回调进入), 按 10ms/320B 限速。
 */
#include "ai_session.h"

#include "ble.h"
#include "ble_protocol.h"
#include "voice_loop.h"

#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include <string.h>

static const char *TAG = "AISESS";

#define AI_CTRL_Q_LEN   8
/* VS 帧队列: 实测 App 偶发 1.7× 实时突发(111 帧/s)时 48 帧(≈0.27s)会被打满,
 * 128 帧 ≈ 65KB PSRAM 可吸收约 1.7s 突发; PSRAM 不足时按 96/64/48 逐级降级,
 * 不会盲目扩张。 */
#define AI_VS_Q_LEN     128
#define AI_VS_Q_LEN_MIN 48

#define VS_UPLINK_PAYLOAD   320u   /* 10ms @16k mono = 320B, 严格小于 493B 上限 */

typedef struct {
    uint16_t len;
    uint8_t  data[AI_MSG_HDR_SIZE + AI_PAYLOAD_MAX];
} ai_ctrl_item_t;

typedef struct {
    uint16_t len;
    uint8_t  data[VS_HDR_SIZE + VS_MAX_PAYLOAD];
} ai_vs_item_t;

/* ---- 状态(跨线程访问用 s_mux 保护) ---- */
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool     s_active;        /* 本地会话已开启 */
static volatile bool     s_acked;         /* 收到 SESSION_ACK(ok=0) */
static uint32_t          s_sid;
static uint8_t           s_mode;
static uint8_t           s_ver;
static uint16_t          s_turn;          /* 当前 speech turn_id */
static volatile bool     s_speech_open;   /* 本句已发 SPEECH_START */
static volatile bool     s_speaking;      /* 下行 TTS 正在播 */
static volatile bool     s_tts_done_sent;
static volatile bool     s_tts_end_seen;
/* 下行连续流: 已提交给 voice_loop 但尚未灌入完成的块数(PCM 所有权已转给 voice_loop,
 * 灌入完成后 voice_loop 释放并回调 ai_on_dl_fed)。一轮 TTS 的块连续排队,
 * 全部灌完后由 ai_maybe_end_stream() 通知 voice_loop 收尾, 播完触发 ai_on_play_end。 */
static volatile uint32_t s_inflight;
static volatile bool     s_dl_end_sent;   /* 本轮已通知 voice_loop 收尾(避免重复) */

/* ---- 播放忙时的待播句队列 ----
 * APP 按约 166ms 一句连续下发, 每句播放时长与下发节拍相同, 上一句未播完时
 * voice_loop_play_* 返回 INVALID_STATE。以前直接 free + 报 BUSY → 听感丢句/空档。
 * 现在暂存到 pending, 由播放结束回调(voice_loop 播放任务)立即接续提交。
 * 写方: ai_sess worker; 读方: 播放结束回调; 统一用 s_mux 保护。 */
/* 待播句缓冲深度: APP 开头以 2.5× 实时预灌、之后回落 ~1.0×, 每句约 166ms/5.3KB,
 * 播放按 1 倍实时。取 24 句 ≈ 4s ≈ 127KB PSRAM, 用于吸收云 TTS 合成停顿
 * 与 App 预灌阶段的积压(待播满会回 AI_ERR_BUSY, 即设备侧背压信号)。 */
#define AI_PEND_MAX 24
typedef struct {
    int16_t *buf;
    size_t   frames;       /* mono: 16k 样本数; stereo: 44.1k 帧数 */
    size_t   play_frames;
    bool     stereo;
    uint32_t expect_ms;
} ai_pend_item_t;
static ai_pend_item_t s_pend[AI_PEND_MAX];
static uint8_t        s_pend_head;
static uint8_t        s_pend_cnt;

/* ---- 队列/任务 ---- */
static QueueHandle_t     s_ctrl_q;
static QueueHandle_t     s_vs_q;
static SemaphoreHandle_t s_wake;
static bool              s_inited;
/* 队列存储放 PSRAM(不占内部 RAM: BT/LVGL 更缺内部堆) */
static uint8_t          *s_ctrl_q_store;
static uint8_t          *s_vs_q_store;
static StaticQueue_t     s_ctrl_q_ctrl;
static StaticQueue_t     s_vs_q_ctrl;
static uint32_t          s_vs_q_len;       /* 实际分配的 VS 帧数(可能降级) */

/* ---- 逐句日志降频 ----
 * 每句都打 组句完成/播放忙/对账/衔接, 约 40 行/s; 115200 波特率下 UART 阻塞会
 * 反过来拖慢 worker(实测 "回放结束"→"回放水位" 相隔 420ms), 进而把 VS 队列打满。
 * 正常路径每 AI_LOG_EVERY_N 句汇总一条; 异常(队列满/seq 断裂/接续失败/对账偏差大)
 * 仍逐条打印, 不受降频影响。 */
#define AI_LOG_EVERY_N   16
static uint32_t          s_log_n;          /* 正常组句计数 */
static uint32_t          s_log_bytes;      /* 累计 payload 字节 */
static uint32_t          s_log_air_ms;     /* 累计组句空口用时 */
static uint32_t          s_log_air_ms_max;
static uint32_t          s_log_queued;     /* 进待播次数 */
static uint8_t           s_log_pend_peak;  /* 待播峰值 */
static uint32_t          s_log_play_n;     /* 正常回放计数 */
static uint32_t          s_log_diff_big;   /* 对账偏差 >=5ms 次数 */
static uint32_t          s_log_last_fmt = 0xFFu;  /* 句首格式去重(0=16k 1=44.1k) */
static uint32_t          s_log_last_sid = 0xFFFFFFFFu;

/* ---- VS 下行组句(仅 worker 访问) ---- */
static int16_t          *s_vs_buf;
static size_t            s_vs_cap_bytes;
static size_t            s_vs_frames;      /* 已收采样数(mono=样本, stereo=左右交错样本) */
static uint16_t          s_vs_expect_seq;
static bool              s_vs_assembling;
static bool              s_vs_stereo;      /* 本句格式: false=16k mono(新), true=44.1k stereo(旧) */
static uint32_t          s_vs_rx_pkts;     /* 本句已收 VS 帧数(对账) */
static uint32_t          s_vs_rx_bytes;    /* 本句已收 payload 字节数(对账) */
static volatile uint32_t s_tts_expect_ms;  /* 最近一次提交播放的期望时长(对账) */
static int64_t           s_vs_t_first_us;  /* 本句首帧到达时刻(空口速率对账) */

/* ---- 空口下行吞吐实测(诊断): 每秒一窗, 统计 0x0C02 帧到达速率 ---- */
static int64_t  s_rx_win_t0;
static int64_t  s_rx_prev_us;
static uint32_t s_rx_win_frames;
static uint32_t s_rx_win_bytes;
static uint32_t s_rx_gap_max_us;
static uint32_t s_rx_qfull;
/* 窗口结果的快照 + 待打印标志: 打印由 worker 执行, 不能在 BTC_TASK(3KB 栈)里 printf */
static volatile bool     s_rx_log_pending;
static volatile uint32_t s_rx_snap_ms;
static volatile uint32_t s_rx_snap_fps;
static volatile uint32_t s_rx_snap_bps;
static volatile uint32_t s_rx_snap_gap_avg;
static volatile uint32_t s_rx_snap_gap_max;
static volatile uint32_t s_rx_snap_qfull;

static volatile bool     s_vs_reset_req;   /* 断链/会话结束: worker 释放组句缓冲 */
static volatile bool     s_disconnect_req;
static volatile uint32_t s_drop;
static void (*s_state_cb)(uint16_t turn, uint8_t phase, uint8_t code) = NULL;

/* ---- 非会话 VS 下行(APP 文本朗读)的空口提速恢复 ----
 * 文本朗读与 AI 对话同为 16k 单声道 32KB/s, 逐帧写 → 1 帧/连接间隔,
 * 22.5ms 只有 21.9KB/s。首帧时请求 7.5~11.25ms, 末帧后 2s 无新句则恢复
 * 15~30ms, 避免空闲常驻短间隔抬功耗。 */
#define AI_OFFLINE_LINK_HOLD_MS  2000
static esp_timer_handle_t s_offline_link_timer;
/* 非会话提速请求去抖: APP 每约 166ms 一句, 若每句首帧都请求一次 GAP 参数,
 * 每秒数次刷日志且反复占用 BTC 线程。首次立即请求, 之后 ≥1s 才允许再请求。 */
#define AI_FAST_LINK_MIN_INTERVAL_US  (1000LL * 1000)
static int64_t s_fast_req_us;

static void ai_offline_link_restore(void *arg)
{
    (void)arg;
    bool active;
    portENTER_CRITICAL(&s_mux);
    active = s_active;
    portEXIT_CRITICAL(&s_mux);
    if (!active) {
        /* 已恢复普通间隔: 允许下一次朗读首帧重新立即提速 */
        portENTER_CRITICAL(&s_mux);
        s_fast_req_us = 0;
        portEXIT_CRITICAL(&s_mux);
        ble_request_ai_link_params(false);
    }
}

/* ---- 断连重连后自动重建会话(仅 AI 页停留期间) ----
 * 触发: ble 在 APP 重新订阅 0x0C04 CCC 时回调 ai_on_ble_ready(服务发现+MTU 已就绪)。
 * 执行: worker 里带退避/上限地重发 SESSION_BEGIN; 不新增任务, 不占 BTC_TASK 栈。 */
#define AI_REBEGIN_MAX_ATTEMPTS   3
#define AI_REBEGIN_BACKOFF_MS     500
#define AI_BEGIN_ACK_TIMEOUT_MS   1500

static volatile bool     s_page_wanted;      /* AI 页希望保持会话(退页即 false) */
static volatile bool     s_rebegin_req;      /* 有待处理的重建请求 */
static volatile bool     s_rebegin_waiting;  /* 已发 BEGIN, 等 ACK */
static volatile bool     s_rebegin_rejected; /* ACK 明确拒绝: 本次连接不再重试 */
static volatile uint32_t s_rebegin_reason;
static volatile uint8_t  s_last_mode;
static volatile uint8_t  s_last_ver = 1;
static int64_t           s_rebegin_try_us;   /* 下次允许重发时刻(worker 独占写) */
static uint32_t          s_rebegin_attempts; /* 本次连接已重发次数(worker 独占写) */

/* ---------------- 基础工具 ---------------- */

static void ai_log_drop(const char *what)
{
    s_drop++;
    if (s_drop == 1 || (s_drop % 50) == 0) {
        ESP_LOGW(TAG, "%s 丢弃 (累计 %u)", what, (unsigned)s_drop);
    }
}

static uint16_t ai_rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t ai_rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void ai_wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)(v >> 8);
}

static void ai_wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

/* 会话内发送 0x0C04; 会话外直接拒绝(协议判据: 会话外一律不发) */
static esp_err_t ai_send_state(uint8_t type, const uint8_t *payload, uint8_t plen)
{
    bool active;
    portENTER_CRITICAL(&s_mux);
    active = s_active;
    portEXIT_CRITICAL(&s_mux);
    if (!active) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t msg[AI_MSG_HDR_SIZE + AI_PAYLOAD_MAX];
    msg[0] = type;
    msg[1] = plen;
    if (plen && payload) {
        memcpy(msg + AI_MSG_HDR_SIZE, payload, plen);
    }
    esp_err_t r = ble_ai_state_notify(msg, (size_t)AI_MSG_HDR_SIZE + plen);
    if (r != ESP_OK && r != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "ai_state 0x%02X 发送失败: %s", type, esp_err_to_name(r));
    }
    return r;
}

static void ai_send_error(uint8_t code)
{
    uint8_t p[5];
    portENTER_CRITICAL(&s_mux);
    ai_wr32(p, s_sid);
    portEXIT_CRITICAL(&s_mux);
    p[4] = code;
    ai_send_state(AI_STATE_ERROR, p, 5);
}

/* 当前 turn 已开启则复用, 未开启则分配新 turn 并发 SPEECH_START */
static uint16_t ai_begin_speech_turn(void)
{
    uint16_t turn = 0;
    bool active, acked, open;
    uint32_t sid;

    portENTER_CRITICAL(&s_mux);
    active = s_active;
    acked = s_acked;
    open = s_speech_open;
    sid = s_sid;
    if (active && acked && !open) {
        s_turn = (uint16_t)((s_turn + 1) & 0xFFFF);
        if (s_turn == 0) s_turn = 1;
        s_speech_open = true;
        s_tts_done_sent = false;
        s_tts_end_seen = false;
        turn = s_turn;
    } else if (active && acked && open) {
        turn = s_turn;
    }
    portEXIT_CRITICAL(&s_mux);

    if (turn == 0) return 0;

    if (!open) {
        uint8_t p[6];
        ai_wr32(p, sid);
        ai_wr16(p + 4, turn);
        if (ai_send_state(AI_STATE_SPEECH_START, p, 6) != ESP_OK) {
            portENTER_CRITICAL(&s_mux);
            s_speech_open = false;
            portEXIT_CRITICAL(&s_mux);
            return 0;
        }
        ESP_LOGI(TAG, "SPEECH_START turn=%u", (unsigned)turn);
    }
    return turn;
}

/* ---------------- 会话生命周期(UI 调用) ---------------- */

/* 用一个给定 sid 开启会话并发送 SESSION_BEGIN。
 * 调用上下文: UI 线程(ai_session_begin) 或 ai_sess worker(重连重建), 都是任务上下文, 非 BTC。 */
static esp_err_t ai_begin_with_sid(uint32_t session_id)
{
    portENTER_CRITICAL(&s_mux);
    s_sid = session_id;
    s_mode = s_last_mode;
    s_ver = s_last_ver;
    s_active = true;
    s_acked = false;
    s_speech_open = false;
    s_speaking = false;
    s_turn = 0;
    s_tts_done_sent = false;
    s_tts_end_seen = false;
    portEXIT_CRITICAL(&s_mux);

    s_vs_reset_req = true;      /* 清掉上一会话残留组句 */
    if (s_wake) xSemaphoreGive(s_wake);

    uint8_t p[6];
    ai_wr32(p, session_id);
    p[4] = s_last_mode;
    p[5] = s_last_ver;
    esp_err_t r = ai_send_state(AI_STATE_SESSION_BEGIN, p, 6);
    if (r != ESP_OK) {
        /* 没发出去就不该认为会话已开启, 否则后续消息会被误发 */
        portENTER_CRITICAL(&s_mux);
        s_active = false;
        s_acked = false;
        portEXIT_CRITICAL(&s_mux);
    }
    return r;
}

esp_err_t ai_session_begin(uint32_t session_id, uint8_t mode, uint8_t ver)
{
    if (!s_inited) return ESP_ERR_INVALID_STATE;

    s_last_mode = mode;
    s_last_ver = ver;
    s_page_wanted = true;
    s_rebegin_req = false;
    s_rebegin_waiting = false;
    s_rebegin_rejected = false;
    s_rebegin_attempts = 0;
    s_rebegin_try_us = 0;

    esp_err_t r = ai_begin_with_sid(session_id);
    ESP_LOGI(TAG, "SESSION_BEGIN sid=%lu mode=%u ver=%u -> %s",
             (unsigned long)session_id, mode, ver, esp_err_to_name(r));
    /* 会话期把连接间隔压到 7.5~11.25ms: 手机侧 1 帧/连接事件, 22.5ms 只有 21.9KB/s */
    if (s_offline_link_timer) esp_timer_stop(s_offline_link_timer);
    if (r == ESP_OK) ble_request_ai_link_params(true);
    return r;
}

esp_err_t ai_session_end(uint8_t reason)
{
    bool active;
    uint32_t sid;
    portENTER_CRITICAL(&s_mux);
    active = s_active;
    sid = s_sid;
    portEXIT_CRITICAL(&s_mux);
    if (!active) {
        s_page_wanted = false;      /* 即使会话没起来, 退页也要停止重建 */
        s_rebegin_req = false;
        s_rebegin_waiting = false;
        return ESP_OK;              /* 会话外不发 */
    }

    uint8_t p[5];
    ai_wr32(p, sid);
    p[4] = reason;
    ai_send_state(AI_STATE_SESSION_END, p, 5);
    ESP_LOGI(TAG, "SESSION_END sid=%lu reason=%u", (unsigned long)sid, reason);
    ble_request_ai_link_params(false);   /* 退出会话: 连接间隔恢复 15~30ms */

    portENTER_CRITICAL(&s_mux);
    s_active = false;
    s_acked = false;
    s_speech_open = false;
    s_speaking = false;
    portEXIT_CRITICAL(&s_mux);

    s_page_wanted = false;
    s_rebegin_req = false;
    s_rebegin_waiting = false;

    voice_loop_cancel();
    s_vs_reset_req = true;
    xSemaphoreGive(s_wake);
    return ESP_OK;
}

esp_err_t ai_session_mode_changed(uint8_t mode)
{
    bool active;
    uint32_t sid;
    portENTER_CRITICAL(&s_mux);
    active = s_active;
    s_mode = mode;
    sid = s_sid;
    portEXIT_CRITICAL(&s_mux);
    s_last_mode = mode;     /* 重连重建时沿用最新模式 */
    if (!active) return ESP_ERR_INVALID_STATE;

    uint8_t p[5];
    ai_wr32(p, sid);
    p[4] = mode;
    esp_err_t r = ai_send_state(AI_STATE_MODE_CHANGED, p, 5);
    ESP_LOGI(TAG, "MODE_CHANGED mode=%u -> %s", mode, esp_err_to_name(r));
    return r;
}

esp_err_t ai_session_speak_start(void)
{
    uint16_t turn = ai_begin_speech_turn();
    return turn ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t ai_session_barge_in(void)
{
    bool active, acked, speaking;
    uint32_t sid;
    uint16_t turn;

    portENTER_CRITICAL(&s_mux);
    active = s_active;
    acked = s_acked;
    speaking = s_speaking;
    sid = s_sid;
    turn = s_turn;
    portEXIT_CRITICAL(&s_mux);

    if (!active || !acked) return ESP_ERR_INVALID_STATE;
    if (!speaking) return ESP_ERR_INVALID_STATE;

    uint8_t p[7];
    ai_wr32(p, sid);
    ai_wr16(p + 4, turn);
    p[6] = AI_BARGE_KEY;
    esp_err_t r = ai_send_state(AI_STATE_BARGE_IN, p, 7);
    ESP_LOGI(TAG, "BARGE_IN turn=%u trigger=key -> %s", (unsigned)turn, esp_err_to_name(r));

    voice_loop_cancel();   /* 打断本地 TTS 播放, 播放结束回调会释放缓冲 */
    /* 让 worker 丢弃本轮残留 VS 帧/待播句并复位连续流计数, 避免打断后旧数据续播 */
    s_vs_reset_req = true;
    return r;
}

bool ai_session_active(void)
{
    return s_active;
}

bool ai_session_ready(void)
{
    return s_active && s_acked;
}

/* ---------------- VS 上行(voice_loop 采集任务上下文) ---------------- */

bool ai_session_take_sentence(const int16_t *pcm, size_t frames)
{
    if (pcm == NULL || frames < 2) return false;

    bool active, acked;
    portENTER_CRITICAL(&s_mux);
    active = s_active;
    acked = s_acked;
    portEXIT_CRITICAL(&s_mux);
    if (!active || !acked) return false;   /* 未就绪: 走 P1-A 本地回环 */

    uint16_t mtu = ble_get_conn_mtu();
    size_t payload = VS_UPLINK_PAYLOAD;
    if (mtu < 100) {
        ESP_LOGW(TAG, "上行放弃: ATT MTU=%u 过小(需 >=100)", mtu);
        ai_send_error(AI_ERR_UNSUPPORTED);
        return false;
    }
    size_t room = (size_t)mtu - 3u - (size_t)VS_HDR_SIZE;
    if (payload > room) payload = room;
    payload &= ~(size_t)1;                 /* 16-bit 采样, 保证偶数字节 */
    if (payload < 2) payload = 2;

    uint16_t turn = ai_begin_speech_turn();
    if (turn == 0) return false;

    uint32_t sid;
    portENTER_CRITICAL(&s_mux);
    sid = s_sid;
    portEXIT_CRITICAL(&s_mux);

    uint8_t frame[VS_HDR_SIZE + VS_UPLINK_PAYLOAD];
    size_t per = payload / 2;              /* 每帧采样数 */
    size_t off = 0;
    uint16_t seq = 0;
    size_t sent_samples = 0;
    bool ok = true;

    ESP_LOGI(TAG, "VS 上行开始: %u 样本(%.0fms) mtu=%u 每帧=%u 字节",
             (unsigned)frames, 1000.0 * (double)frames / (double)VS_SAMPLE_RATE,
             mtu, (unsigned)payload);

    while (off < frames) {
        /* 退页/断连/APP 结束会话时尽快停止分包(不再继续占 BLE 带宽) */
        if (!s_active) {
            ESP_LOGW(TAG, "上行中途会话结束, 停止于第 %u 帧", (unsigned)seq);
            ok = false;
            break;
        }
        size_t n = frames - off;
        if (n > per) n = per;
        bool first = (seq == 0);
        bool last = (off + n >= frames);

        frame[0] = VS_MAGIC0;
        frame[1] = VS_MAGIC1;
        ai_wr32(frame + 2, sid);
        ai_wr16(frame + 6, seq);
        frame[8] = (uint8_t)((first ? VS_FLAG_FIRST : 0) | (last ? VS_FLAG_LAST : 0));
        ai_wr16(frame + 9, (uint16_t)(n * 2));
        ai_wr16(frame + 11, (uint16_t)VS_SAMPLE_RATE);
        frame[13] = (uint8_t)VS_CHANNELS;
        frame[14] = (uint8_t)VS_CODEC_PCM16;
        frame[15] = 0;
        memcpy(frame + VS_HDR_SIZE, pcm + off, n * 2);

        esp_err_t r = ble_voice_vs_notify(frame, VS_HDR_SIZE + n * 2);
        if (r != ESP_OK) {
            ESP_LOGW(TAG, "VS 上行第 %u 帧失败: %s (已发 %u 样本)",
                     (unsigned)seq, esp_err_to_name(r), (unsigned)sent_samples);
            ok = false;
            break;
        }
        off += n;
        sent_samples += n;
        seq++;
        vTaskDelay(pdMS_TO_TICKS(10));     /* 10ms 一帧, 与实时速率一致 */
    }

    if (ok) {
        ESP_LOGI(TAG, "VS 上行完成: %u 帧 / %u 样本", (unsigned)seq, (unsigned)sent_samples);
    }

    /* SPEECH_END.frames 为"本句上行 VS 帧数"(APP 侧用已收帧数做核对), 非采样数 */
    uint16_t dur_ms = (uint16_t)((uint64_t)sent_samples * 1000u / VS_SAMPLE_RATE);
    uint8_t p[11];
    ai_wr32(p, sid);
    ai_wr16(p + 4, turn);
    ai_wr16(p + 6, seq);
    ai_wr16(p + 8, dur_ms);
    p[10] = ok ? AI_SPEECH_END_PTT_RELEASE : AI_SPEECH_END_ABORTED;
    ai_send_state(AI_STATE_SPEECH_END, p, 11);

    portENTER_CRITICAL(&s_mux);
    s_speech_open = false;
    portEXIT_CRITICAL(&s_mux);

    if (!ok) ai_send_error(AI_ERR_STREAM_LOSS);
    return true;   /* 已接管: 即使中途失败也不再本地回放, 避免与 APP 重复 */
}

/* ---------------- 下行播放结束(voice_loop 播放任务上下文) ---------------- */

/* 丢弃全部待播句(打断/会话结束/断链)。返回丢弃句数, 供日志。 */
static uint8_t ai_pend_drop_all(void)
{
    ai_pend_item_t it[AI_PEND_MAX];
    uint8_t n = 0;
    portENTER_CRITICAL(&s_mux);
    while (s_pend_cnt > 0) {
        it[n++] = s_pend[s_pend_head];
        s_pend[s_pend_head].buf = NULL;
        s_pend_head = (uint8_t)((s_pend_head + 1) % AI_PEND_MAX);
        s_pend_cnt--;
    }
    portEXIT_CRITICAL(&s_mux);
    for (uint8_t i = 0; i < n; i++) {
        if (it[i].buf) free(it[i].buf);
    }
    return n;
}

/* 逐句对账降频: 正常句(差 <5ms)只计数, 每 AI_LOG_EVERY_N 句汇总一条;
 * 偏差 >=5ms 逐条告警, 便于发现重采样/播放丢帧。 */
static void ai_log_play_reconcile(uint32_t played_ms, uint32_t expect, size_t played_frames)
{
    long diff = (long)played_ms - (long)expect;
    if (diff >= 5 || diff <= -5) {
        s_log_diff_big++;
        ESP_LOGW(TAG, "TTS 播放对账偏差: 实际=%ums 期望=%ums 差=%+ldms 播放帧=%u(44.1k)",
                 (unsigned)played_ms, (unsigned)expect, diff, (unsigned)played_frames);
        return;
    }
    s_log_play_n++;
    if ((s_log_play_n % AI_LOG_EVERY_N) == 0) {
        ESP_LOGI(TAG, "TTS 对账汇总: 近 %u 句正常(差<5ms), 累计偏差>=5ms=%u 句",
                 (unsigned)AI_LOG_EVERY_N, (unsigned)s_log_diff_big);
    }
}

/* 提交一块到 voice_loop 连续流: 计数先加, 保证灌入完成回调早于提交返回时不会漏减。
 * 返回 ESP_OK 时 PCM 所有权转给 voice_loop(灌入完成后释放并回调 ai_on_dl_fed);
 * 返回错误时调用方仍需自行释放。 */
static esp_err_t ai_submit_block(int16_t *buf, size_t frames, size_t play_frames,
                                 bool stereo, uint32_t expect_ms)
{
    portENTER_CRITICAL(&s_mux);
    s_inflight++;
    s_speaking = true;
    s_tts_expect_ms += expect_ms;
    portEXIT_CRITICAL(&s_mux);

    esp_err_t r = stereo
        ? voice_loop_play_pcm44_stereo(buf, play_frames)
        : voice_loop_play_pcm16(buf, frames);
    if (r == ESP_OK) return ESP_OK;

    /* 提交失败(队列满/未初始化): 回退计数与期望时长, 由调用方排队或丢弃 */
    portENTER_CRITICAL(&s_mux);
    if (s_inflight > 0) s_inflight--;
    s_tts_expect_ms = (s_tts_expect_ms >= expect_ms) ? (s_tts_expect_ms - expect_ms) : 0;
    if (s_inflight == 0 && s_pend_cnt == 0) s_speaking = false;
    portEXIT_CRITICAL(&s_mux);
    return r;
}

/* 在飞块全部灌完且已收到 TTS_END 时, 通知 voice_loop 收尾(补齐流尾并置 EOF) */
static void ai_maybe_end_stream(void)
{
    bool send = false;
    portENTER_CRITICAL(&s_mux);
    if (s_tts_end_seen && !s_dl_end_sent && s_speaking &&
        s_inflight == 0 && s_pend_cnt == 0) {
        s_dl_end_sent = true;
        send = true;
    }
    portEXIT_CRITICAL(&s_mux);
    if (send) voice_loop_dl_stream_end();
}

static void ai_on_play_end(size_t played_frames, uint32_t played_ms, bool completed)
{
    ai_pend_item_t next;
    bool have_next = false;
    uint32_t expect;

    portENTER_CRITICAL(&s_mux);
    s_speaking = false;
    expect = s_tts_expect_ms;
    s_tts_expect_ms = 0;
    s_inflight = 0;              /* 本轮已收尾: 在飞计数归零 */
    s_dl_end_sent = false;
    if (completed && s_pend_cnt > 0) {
        next = s_pend[s_pend_head];
        s_pend[s_pend_head].buf = NULL;
        s_pend_head = (uint8_t)((s_pend_head + 1) % AI_PEND_MAX);
        s_pend_cnt--;
        have_next = true;
    }
    portEXIT_CRITICAL(&s_mux);

    if (!completed) {
        uint8_t dropped = ai_pend_drop_all();
        ESP_LOGW(TAG, "下行 TTS 被打断, 丢弃待播 %u 句, 不回 TTS_DONE", (unsigned)dropped);
        return;
    }

    /* 兜底接续: 正常收尾时待播队列已空; 残留说明本轮提前结束, 续开新一轮 */
    if (have_next) {
        esp_err_t r = ai_submit_block(next.buf, next.frames, next.play_frames,
                                      next.stereo, next.expect_ms);
        if (r == ESP_OK) {
            ai_log_play_reconcile(played_ms, expect, played_frames);
            return;
        }
        ESP_LOGW(TAG, "下行接续提交失败: %s, 丢弃该句", esp_err_to_name(r));
        free(next.buf);
    }

    /* 本轮播完即对账: 实际播放时长 vs 全轮组句期望时长 */
    ai_log_play_reconcile(played_ms, expect, played_frames);

    bool send = false;
    uint32_t sid = 0;
    uint16_t turn = 0;
    portENTER_CRITICAL(&s_mux);
    /* 只有收到本段 END 且本轮音频全部播放完时才回 TTS_DONE, 避免多块时提前上报 */
    if (s_active && s_tts_end_seen && s_pend_cnt == 0 &&
        s_inflight == 0 && !s_tts_done_sent) {
        s_tts_done_sent = true;
        send = true;
        sid = s_sid;
        turn = s_turn;
    }
    portEXIT_CRITICAL(&s_mux);
    if (!send) return;

    if (played_ms > 0xFFFF) played_ms = 0xFFFF;
    uint8_t p[8];
    ai_wr32(p, sid);
    ai_wr16(p + 4, turn);
    ai_wr16(p + 6, (uint16_t)played_ms);
    ai_send_state(AI_STATE_TTS_DONE, p, 8);
    ESP_LOGI(TAG, "TTS_DONE turn=%u played=%ums frames=%u",
             (unsigned)turn, (unsigned)played_ms, (unsigned)played_frames);
}

/* 下行块灌入完成(voice_loop 下行任务上下文): 释放流水线额度并接续待播块 */
static void ai_on_dl_fed(size_t out_frames, bool ok)
{
    (void)out_frames;
    ai_pend_item_t next;
    bool have_next = false;

    portENTER_CRITICAL(&s_mux);
    if (ok) {
        if (s_inflight > 0) s_inflight--;
    } else {
        /* 打断/丢弃: 整轮作废, 计数归零; 播放器侧 play_end(false) 负责丢弃待播 */
        s_inflight = 0;
    }
    if (ok && s_pend_cnt > 0) {
        next = s_pend[s_pend_head];
        s_pend[s_pend_head].buf = NULL;
        s_pend_head = (uint8_t)((s_pend_head + 1) % AI_PEND_MAX);
        s_pend_cnt--;
        have_next = true;
    }
    portEXIT_CRITICAL(&s_mux);

    if (have_next) {
        esp_err_t r = ai_submit_block(next.buf, next.frames, next.play_frames,
                                      next.stereo, next.expect_ms);
        if (r != ESP_OK) {
            ESP_LOGW(TAG, "下行接续提交失败: %s, 丢弃该句", esp_err_to_name(r));
            free(next.buf);
        }
    }
    ai_maybe_end_stream();
}

/* ---------------- VS 下行组句(worker) ---------------- */

static void ai_vs_release(void)
{
    if (s_vs_buf) {
        free(s_vs_buf);
        s_vs_buf = NULL;
    }
    s_vs_cap_bytes = 0;
    s_vs_frames = 0;
    s_vs_assembling = false;
    s_vs_expect_seq = 0;
    s_vs_stereo = false;
    s_vs_rx_pkts = 0;
    s_vs_rx_bytes = 0;
}

/* 打断/会话结束: 丢弃队列中本句残留帧 + 待播句 + 释放组句缓冲(仅 worker 调用) */
static void ai_vs_flush(void)
{
    if (s_vs_q) xQueueReset(s_vs_q);
    ai_pend_drop_all();
    ai_vs_release();
    /* 连续流状态一起作废: 在飞块/期望时长/收尾标记不能续到下一轮 */
    portENTER_CRITICAL(&s_mux);
    s_inflight = 0;
    s_tts_expect_ms = 0;
    s_dl_end_sent = false;
    s_speaking = false;
    portEXIT_CRITICAL(&s_mux);
}

/* 按需扩容(PSRAM), 上限 AI_TURN_MAX_BYTES(30s@16k) */
static bool ai_vs_reserve(size_t need_frames)
{
    size_t need_bytes = need_frames * 2;
    if (need_bytes <= s_vs_cap_bytes) return true;
    if (need_bytes > (size_t)AI_TURN_MAX_BYTES) {
        ESP_LOGW(TAG, "单句超过 %dKB 上限, 丢弃", AI_TURN_MAX_BYTES / 1024);
        return false;
    }
    size_t cap = s_vs_cap_bytes ? s_vs_cap_bytes : (64u * 1024u);
    while (cap < need_bytes) cap *= 2;
    if (cap > (size_t)AI_TURN_MAX_BYTES) cap = AI_TURN_MAX_BYTES;

    int16_t *nb = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (nb == NULL) nb = malloc(cap);
    if (nb == NULL) {
        ESP_LOGE(TAG, "下行组句扩容失败: 需 %uKB (PSRAM 空闲=%uKB)",
                 (unsigned)(cap / 1024),
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
        return false;
    }
    if (s_vs_buf) {
        memcpy(nb, s_vs_buf, s_vs_frames * 2);
        free(s_vs_buf);
    }
    s_vs_buf = nb;
    s_vs_cap_bytes = cap;
    return true;
}

/* 收齐一句后交 voice_loop 播放(零拷贝, 缓冲由播放结束回调释放) */
static void ai_vs_finish_sentence(void)
{
    size_t samples = s_vs_frames;
    bool stereo = s_vs_stereo;
    uint32_t pkts = s_vs_rx_pkts;
    uint32_t bytes = s_vs_rx_bytes;
    int16_t *buf = s_vs_buf;
    s_vs_buf = NULL;
    s_vs_cap_bytes = 0;
    s_vs_frames = 0;
    s_vs_assembling = false;
    s_vs_stereo = false;
    s_vs_rx_pkts = 0;
    s_vs_rx_bytes = 0;

    size_t play_frames = stereo ? samples / 2 : samples;
    uint32_t expect_ms = stereo
        ? (uint32_t)((uint64_t)samples * 1000u / (VOICE_DOWNLINK_SR * 2u))
        : (uint32_t)((uint64_t)samples * 1000u / VS_SAMPLE_RATE);

    if (play_frames < 2 || buf == NULL) {
        if (buf) free(buf);
        ESP_LOGW(TAG, "下行 TTS 组句为空: 帧=%lu 字节=%lu, 丢弃",
                 (unsigned long)pkts, (unsigned long)bytes);
        if (s_tts_end_seen && !s_tts_done_sent) {
            /* 空 TTS: 也回 TTS_DONE(0), 让 APP 不空等 */
            ai_on_play_end(0, 0, true);
        }
        return;
    }

    int64_t air_us = s_vs_t_first_us ? (esp_timer_get_time() - s_vs_t_first_us) : 0;
    uint32_t air_ms = (uint32_t)(air_us / 1000);
    uint32_t air_bps = air_ms ? (uint32_t)((uint64_t)bytes * 1000u / air_ms) : 0;
    /* 逐句日志降频: 正常句只累计, 每 AI_LOG_EVERY_N 句汇总一条; 空口明显偏慢
     * (组句用时 >=250ms)时逐条告警, 不因降频漏掉异常。 */
    s_log_n++;
    s_log_bytes += bytes;
    s_log_air_ms += air_ms;
    if (air_ms > s_log_air_ms_max) s_log_air_ms_max = air_ms;
    if (air_ms >= 250) {
        ESP_LOGW(TAG, "下行组句偏慢: 帧=%lu 字节=%lu 期望=%ums 空口用时=%lums 实测=%luB/s",
                 (unsigned long)pkts, (unsigned long)bytes, (unsigned)expect_ms,
                 (unsigned long)air_ms, (unsigned long)air_bps);
    } else if ((s_log_n % AI_LOG_EVERY_N) == 0) {
        uint32_t avg_bps = s_log_air_ms
            ? (uint32_t)((uint64_t)s_log_bytes * 1000u / s_log_air_ms) : 0;
        ESP_LOGI(TAG, "下行句汇总: %u 句 平均空口=%luB/s 平均组句=%lums 最大=%lums 进待播=%u 待播峰值=%u",
                 (unsigned)AI_LOG_EVERY_N, (unsigned long)avg_bps,
                 (unsigned long)(s_log_air_ms / AI_LOG_EVERY_N),
                 (unsigned long)s_log_air_ms_max,
                 (unsigned)s_log_queued, (unsigned)s_log_pend_peak);
        s_log_bytes = 0; s_log_air_ms = 0; s_log_air_ms_max = 0;
        s_log_queued = 0; s_log_pend_peak = 0;
    }

    /* 流水线提交: 块间不再等上一块播完, 连续追加进同一轮; 所有权交给 voice_loop */
    esp_err_t r = ai_submit_block(buf, samples, play_frames, stereo, expect_ms);
    if (r == ESP_OK) {
        /* 非会话(APP 文本朗读)没有 TTS_END: 每句末标记本轮结束,
         * 队列排空后播完本段并收尾, 避免尾部不足 300ms 启动预灌而一直等不到数据 */
        bool active;
        portENTER_CRITICAL(&s_mux);
        active = s_active;
        portEXIT_CRITICAL(&s_mux);
        if (!active) voice_loop_dl_stream_end();
        return;
    }

    /* 播放器忙: 暂存待播队列, 由播放结束回调接续, 不再丢句 */
    uint8_t depth = 0;
    bool queued = false;
    portENTER_CRITICAL(&s_mux);
    if (s_pend_cnt < AI_PEND_MAX) {
        uint8_t idx = (uint8_t)((s_pend_head + s_pend_cnt) % AI_PEND_MAX);
        s_pend[idx].buf = buf;
        s_pend[idx].frames = samples;
        s_pend[idx].play_frames = play_frames;
        s_pend[idx].stereo = stereo;
        s_pend[idx].expect_ms = expect_ms;
        s_pend_cnt++;
        depth = s_pend_cnt;
        queued = true;
    }
    portEXIT_CRITICAL(&s_mux);
    if (queued) {
        /* 正常排队不逐条打日志, 只累计; 峰值随"下行句汇总"一起输出 */
        s_log_queued++;
        if (depth > s_log_pend_peak) s_log_pend_peak = depth;
        return;
    }
    ESP_LOGW(TAG, "下行待播队列已满(%d), 丢弃本句", AI_PEND_MAX);
    free(buf);
    ai_send_error(AI_ERR_BUSY);
}

static void ai_handle_vs(const uint8_t *d, size_t len)
{
    if (len < VS_HDR_SIZE) return;
    if (d[0] != VS_MAGIC0 || d[1] != VS_MAGIC1) return;

    uint32_t sid = ai_rd32(d + 2);
    uint16_t seq = ai_rd16(d + 6);
    uint8_t flags = d[8];
    uint16_t plen = ai_rd16(d + 9);
    uint16_t sr = ai_rd16(d + 11);
    uint8_t ch = d[13];
    uint8_t codec = d[14];

    /* 按头里的 sr/ch 分流: 16k 单声道走新路径; 44.1k 立体声保留旧链路格式。
     * 两种格式 header 结构相同, 只是后续播放的升采样策略不同。 */
    bool hdr_16k = (sr == VS_SAMPLE_RATE && ch == VS_CHANNELS);
    bool hdr_44k = (sr == VOICE_DOWNLINK_SR && ch == VOICE_DOWNLINK_CH);
    if (codec != VS_CODEC_PCM16 || plen != len - VS_HDR_SIZE ||
        plen > VS_MAX_PAYLOAD || (plen & 1u) || (!hdr_16k && !hdr_44k)) {
        ESP_LOGW(TAG, "VS 头非法: sr=%u ch=%u codec=%u plen=%u",
                 (unsigned)sr, (unsigned)ch, (unsigned)codec, (unsigned)plen);
        ai_send_error(AI_ERR_BAD_FRAME);
        ai_log_drop("VS 头非法");
        return;
    }
    if (hdr_44k && (plen & 3u)) {
        /* 立体声帧必须 4 字节对齐(2ch × 16bit) */
        ai_send_error(AI_ERR_BAD_FRAME);
        ai_log_drop("VS 立体声帧非 4 字节对齐");
        return;
    }

    bool active;
    portENTER_CRITICAL(&s_mux);
    active = s_active;
    portEXIT_CRITICAL(&s_mux);
    if (active) {
        if (sid != s_sid) {
            ai_log_drop("VS session_id 不匹配");
            return;
        }
    } else {
        /* 非 AI 会话下行(APP 文本朗读): 契约同为 16k 单声道, 不校验 session_id。
         * 旧 44.1k 'VA' 链路仍在 voice_capture 内按 magic 分流, 互不影响。
         * 文本朗读同样需要 32KB/s, 首帧提速空口, 末帧后延时恢复。 */
        if (flags & VS_FLAG_FIRST) {
            if (s_offline_link_timer) esp_timer_stop(s_offline_link_timer);
            /* 去抖: 首次立即提速, 之后 ≥1s 才重复请求, 避免每句都刷 GAP 更新 */
            int64_t now = esp_timer_get_time();
            bool req = false;
            portENTER_CRITICAL(&s_mux);
            if (s_fast_req_us == 0 || (now - s_fast_req_us) >= AI_FAST_LINK_MIN_INTERVAL_US) {
                s_fast_req_us = now;
                req = true;
            }
            portEXIT_CRITICAL(&s_mux);
            if (req) ble_request_ai_link_params(true);
        }
    }

    if (flags & VS_FLAG_FIRST) {
        s_vs_frames = 0;
        s_vs_expect_seq = 0;
        s_vs_assembling = true;
        s_vs_stereo = hdr_44k;
        s_vs_rx_pkts = 0;
        s_vs_rx_bytes = 0;
        s_vs_t_first_us = esp_timer_get_time();
        /* 每句都打太吵: 只在首句或格式/session 变化时打印 */
        uint32_t fmt = hdr_44k ? 1u : 0u;
        if (fmt != s_log_last_fmt || sid != s_log_last_sid) {
            s_log_last_fmt = fmt;
            s_log_last_sid = sid;
            ESP_LOGI(TAG, "下行句开始: 格式=%s sid=%lu",
                     hdr_44k ? "44.1k/2ch(旧)" : "16k/1ch(新)", (unsigned long)sid);
        }
    }
    if (!s_vs_assembling) {
        ai_log_drop("VS 非首帧且无组句上下文");
        return;
    }
    if (hdr_44k != s_vs_stereo) {
        ESP_LOGW(TAG, "VS 句内 sr/ch 变化(%u/%u), 丢弃本句已收 %u 样本",
                 (unsigned)sr, (unsigned)ch, (unsigned)s_vs_frames);
        ai_send_error(AI_ERR_STREAM_LOSS);
        ai_vs_release();
        return;
    }
    if (seq != s_vs_expect_seq) {
        ESP_LOGW(TAG, "VS seq 断裂: 期望 %u 收到 %u, 丢弃本句已收 %u 样本",
                 (unsigned)s_vs_expect_seq, (unsigned)seq, (unsigned)s_vs_frames);
        ai_send_error(AI_ERR_STREAM_LOSS);
        ai_vs_release();
        return;
    }

    size_t add = plen / 2;
    if (!ai_vs_reserve(s_vs_frames + add)) {
        ai_send_error(AI_ERR_STREAM_LOSS);
        ai_vs_release();
        return;
    }
    memcpy(s_vs_buf + s_vs_frames, d + VS_HDR_SIZE, plen);
    s_vs_frames += add;
    s_vs_rx_pkts++;
    s_vs_rx_bytes += plen;
    s_vs_expect_seq = (uint16_t)(seq + 1);

    if (flags & VS_FLAG_LAST) {
        ai_vs_finish_sentence();
        if (!active && s_offline_link_timer) {
            /* 非会话: 本段结束后 2s 无新句则恢复连接间隔(纯朗读场景) */
            esp_timer_stop(s_offline_link_timer);
            esp_timer_start_once(s_offline_link_timer,
                                 (uint64_t)AI_OFFLINE_LINK_HOLD_MS * 1000);
        }
    }
}

/* ---------------- 0x0C03 控制包处理(worker) ---------------- */

static void ai_handle_ctrl(const uint8_t *d, size_t len)
{
    if (len < AI_MSG_HDR_SIZE) return;
    uint8_t type = d[0];
    uint8_t plen = d[1];
    if ((size_t)plen + AI_MSG_HDR_SIZE != len || plen > AI_PAYLOAD_MAX) return;
    const uint8_t *p = d + AI_MSG_HDR_SIZE;

    switch (type) {
    case AI_CTRL_SESSION_ACK: {
        if (plen < 6) return;
        uint32_t sid = ai_rd32(p);
        uint8_t ok = p[4], reason = p[5];
        bool match;
        portENTER_CRITICAL(&s_mux);
        match = s_active && sid == s_sid;
        if (match) s_acked = (ok == AI_ACK_OK);
        portEXIT_CRITICAL(&s_mux);
        if (!match) {
            ai_log_drop("SESSION_ACK sid 不匹配");
            break;
        }
        s_rebegin_waiting = false;
        if (ok == AI_ACK_OK) {
            s_rebegin_attempts = 0;
            ESP_LOGI(TAG, "收到 SESSION_ACK: 会话可用 sid=%lu (会话状态=已确认)", (unsigned long)sid);
        } else {
            s_rebegin_rejected = true;      /* 明确拒绝: 本次连接不再重建, 等重连/重新进页 */
            s_rebegin_reason = reason;
            ESP_LOGW(TAG, "收到 SESSION_ACK: 被拒绝 reason=%u (本次连接不再重建)", reason);
        }
        break;
    }
    case AI_CTRL_STATE: {
        if (plen < 8) return;
        ESP_LOGI(TAG, "APP STATE turn=%u phase=%u code=%u",
                 (unsigned)ai_rd16(p + 4), p[6], p[7]);
        void (*scb)(uint16_t, uint8_t, uint8_t) = s_state_cb;
        if (scb) scb(ai_rd16(p + 4), p[6], p[7]);
        break;
    }
    case AI_CTRL_TTS_BEGIN: {
        if (plen < 6) return;
        uint32_t sid = ai_rd32(p);
        uint16_t turn = ai_rd16(p + 4);
        bool match;
        portENTER_CRITICAL(&s_mux);
        match = s_active && sid == s_sid;
        if (match) {
            s_turn = turn;
            s_tts_done_sent = false;
            s_tts_end_seen = false;
            s_dl_end_sent = false;
            /* 上一轮已播完(无在飞/待播块)时清空对账基准, 新一轮从 0 累计 */
            if (s_inflight == 0 && s_pend_cnt == 0) s_tts_expect_ms = 0;
        }
        portEXIT_CRITICAL(&s_mux);
        if (match) ESP_LOGI(TAG, "TTS_BEGIN turn=%u", (unsigned)turn);
        break;
    }
    case AI_CTRL_TTS_END: {
        if (plen < 7) return;
        uint16_t turn = ai_rd16(p + 4);
        uint8_t reason = p[6];
        bool speaking, done, end_now = false;
        uint32_t inflight;
        uint8_t pend;
        portENTER_CRITICAL(&s_mux);
        s_tts_end_seen = true;
        speaking = s_speaking;
        done = s_tts_done_sent;
        inflight = s_inflight;
        pend = s_pend_cnt;
        /* 音频已全部灌完(无在飞/待播块)但还在播: 立即通知 voice_loop 收尾 */
        if (!done && speaking && inflight == 0 && pend == 0 && !s_dl_end_sent) {
            s_dl_end_sent = true;
            end_now = true;
        }
        portEXIT_CRITICAL(&s_mux);
        ESP_LOGI(TAG, "TTS_END turn=%u reason=%u speaking=%d 在飞=%u 待播=%u",
                 (unsigned)turn, reason, (int)speaking, (unsigned)inflight, (unsigned)pend);
        if (!speaking && !done && inflight == 0 && pend == 0) {
            /* 没有可播音频(空 TTS): 立即回 TTS_DONE(0), 避免 APP 空等 */
            ai_on_play_end(0, 0, true);
        } else if (end_now) {
            /* 还有块在灌入: 等最后一次 feed_done 由 ai_maybe_end_stream() 触发收尾 */
            voice_loop_dl_stream_end();
        }
        break;
    }
    case AI_CTRL_INTERRUPT: {
        if (plen < 7) return;
        uint16_t turn = ai_rd16(p + 4);
        uint8_t reason = p[6];
        ESP_LOGI(TAG, "INTERRUPT turn=%u reason=%u -> 停止下行播放",
                 (unsigned)turn, reason);
        voice_loop_cancel();
        ai_vs_flush();      /* 清掉队列里本句未播/未组完的帧, 避免打断后残留 */
        break;
    }
    case AI_CTRL_SESSION_END: {
        uint8_t reason = plen >= 5 ? p[4] : 0xFF;
        ESP_LOGI(TAG, "APP 结束会话 reason=%u", reason);
        portENTER_CRITICAL(&s_mux);
        s_active = false;
        s_acked = false;
        s_speech_open = false;
        s_speaking = false;
        portEXIT_CRITICAL(&s_mux);
        /* APP 主动结束会话: 本次连接不再自动重建(重建只由重连事件触发) */
        s_page_wanted = false;
        s_rebegin_req = false;
        s_rebegin_waiting = false;
        voice_loop_cancel();
        ai_vs_flush();
        ble_request_ai_link_params(false);   /* APP 结束会话: 连接间隔恢复 15~30ms */
        break;
    }
    case AI_CTRL_ERROR: {
        if (plen < 5) return;
        ESP_LOGW(TAG, "APP 报告 ERROR code=%u", p[4]);
        break;
    }
    default:
        ESP_LOGW(TAG, "未知 ai_ctrl type=0x%02X len=%u", type, plen);
        break;
    }
}

/* ---------------- 重连重建会话 ---------------- */

/* 断连重连后的重建请求: 由 ai_on_ble_ready 置位, worker 按退避/上限执行。
 * 只在 AI 页停留期间生效; 已有可用会话时不重复发起。 */
static void ai_rebegin_step(void)
{
    if (!s_rebegin_req) return;
    if (!s_page_wanted) {
        s_rebegin_req = false;
        return;
    }

    bool active;
    portENTER_CRITICAL(&s_mux);
    active = s_active;
    portEXIT_CRITICAL(&s_mux);
    if (active) {
        s_rebegin_req = false;      /* 已有会话(如 APP 重订阅 CCC 时会话尚在), 不重复发起 */
        s_rebegin_waiting = false;
        return;
    }
    if (s_rebegin_rejected) {
        s_rebegin_req = false;
        ESP_LOGW(TAG, "重建会话被 APP 拒绝(reason=%u), 本次连接不再重试",
                 (unsigned)s_rebegin_reason);
        return;
    }
    if (!ble_is_connected()) {
        return;                     /* 还没连上: 保留请求, 50ms 后再看 */
    }

    int64_t now = esp_timer_get_time();
    if (now < s_rebegin_try_us) return;   /* 退避中 */

    if (s_rebegin_waiting) {
        s_rebegin_waiting = false;
        portENTER_CRITICAL(&s_mux);
        s_active = false;           /* 未确认的会话作废, 重发新的 sid */
        s_acked = false;
        portEXIT_CRITICAL(&s_mux);
        ESP_LOGW(TAG, "重建 SESSION_BEGIN 等待 ACK 超时(%dms), 准备重试", AI_BEGIN_ACK_TIMEOUT_MS);
    }
    if (s_rebegin_attempts >= AI_REBEGIN_MAX_ATTEMPTS) {
        s_rebegin_req = false;
        portENTER_CRITICAL(&s_mux);
        if (!s_acked) s_active = false;
        portEXIT_CRITICAL(&s_mux);
        ESP_LOGW(TAG, "重建会话重试达上限(%u 次), 本次连接放弃; 下次重连再试",
                 (unsigned)AI_REBEGIN_MAX_ATTEMPTS);
        return;
    }

    s_rebegin_attempts++;
    uint32_t sid = (uint32_t)esp_random();
    esp_err_t r = ai_begin_with_sid(sid);
    if (r == ESP_OK) {
        s_rebegin_waiting = true;
        s_rebegin_try_us = now + (int64_t)AI_BEGIN_ACK_TIMEOUT_MS * 1000;
        ble_request_ai_link_params(true);   /* 重连后重新压短连接间隔 */
    } else {
        s_rebegin_try_us = now + (int64_t)AI_REBEGIN_BACKOFF_MS * (int64_t)s_rebegin_attempts * 1000;
    }
    ESP_LOGI(TAG, "检测到重连 -> 重发 SESSION_BEGIN 第 %u/%u 次 sid=%lu -> %s (等待 ACK)",
             (unsigned)s_rebegin_attempts, (unsigned)AI_REBEGIN_MAX_ATTEMPTS,
             (unsigned long)sid, esp_err_to_name(r));
}

/* APP 重新订阅 0x0C04 CCC(BTC_TASK): 只置标志 + 唤醒 worker */
static void ai_on_ble_ready(void)
{
    if (!s_inited || !s_page_wanted) return;
    s_rebegin_waiting = false;
    s_rebegin_rejected = false;
    s_rebegin_attempts = 0;
    s_rebegin_try_us = 0;
    s_rebegin_req = true;
    if (s_wake) xSemaphoreGive(s_wake);
    ESP_LOGI(TAG, "检测到 0x0C04 CCC 就绪(重连), 请求重建会话");
}

/* ---------------- worker / 入队接口 ---------------- */

static void ai_rx_stats_log(void);   /* 定义在文件后半, worker 循环首行调用 */

static void ai_worker_task(void *arg)
{
    (void)arg;
    ai_ctrl_item_t c;
    ai_vs_item_t v;

    while (1) {
        ai_rx_stats_log();   /* 空口实测快照打印(BTC 里只记账, 见 ai_rx_stats) */
        if (s_disconnect_req) {
            s_disconnect_req = false;
            voice_loop_cancel();    /* 断链: 丢弃在途块并收掉本轮, 不让脏数据续播 */
            ai_vs_flush();
        }
        if (s_vs_reset_req) {
            s_vs_reset_req = false;
            voice_loop_cancel();
            ai_vs_flush();
        }
        /* 断连重连后自动重建会话(仅 AI 页停留期间, 带退避/上限) */
        ai_rebegin_step();

        /* 先排空 VS, 再处理 ctrl: TTS_END/TTS_DONE 依赖此前收齐的音频帧顺序 */
        while (xQueueReceive(s_vs_q, &v, 0) == pdTRUE) {
            ai_handle_vs(v.data, v.len);
        }
        while (xQueueReceive(s_ctrl_q, &c, 0) == pdTRUE) {
            ai_handle_ctrl(c.data, c.len);
        }
        xSemaphoreTake(s_wake, pdMS_TO_TICKS(50));
    }
}

void ai_session_on_ctrl(const uint8_t *data, size_t len)
{
    if (!s_inited || data == NULL) return;
    /* BTC_TASK: 只做长度信封校验 + 深拷贝入队 */
    if (len < AI_MSG_HDR_SIZE || len > (size_t)(AI_MSG_HDR_SIZE + AI_PAYLOAD_MAX) ||
        (size_t)data[1] + AI_MSG_HDR_SIZE != len) {
        ai_log_drop("ai_ctrl 信封非法");
        return;
    }
    ai_ctrl_item_t it;
    it.len = (uint16_t)len;
    memcpy(it.data, data, len);
    if (xQueueSend(s_ctrl_q, &it, 0) != pdTRUE) {
        ai_log_drop("ai_ctrl 队列满");
        return;
    }
    xSemaphoreGive(s_wake);
}

/* 每秒汇总一次空口下行实测值: 帧/s、B/s、平均/最大帧间隔、队列满丢弃数。
 * 16k/1ch PCM16 的稳态需求是 32000 B/s(约 65 帧/s @493B)。
 * 本函数运行在 BTC_TASK(3072B 栈)内: 只做整数记账并把结果存快照,
 * 格式化打印交给 worker —— 在 BTC 里 printf 会栈溢出(实测已触发 panic)。 */
static void ai_rx_stats(size_t len)
{
    int64_t now = esp_timer_get_time();
    if (s_rx_prev_us && (now - s_rx_prev_us) > 1000000) {
        /* 静默超过 1s: 丢弃不完整窗口, 重新开窗, 避免把段间停顿算进平均;
         * 同时清掉上一帧时刻, 否则本轮首帧会把整段空闲(实测 357725ms/1280489ms)
         * 当成最大帧间隔上报。 */
        s_rx_win_t0 = now;
        s_rx_win_frames = 0;
        s_rx_win_bytes = 0;
        s_rx_gap_max_us = 0;
        s_rx_qfull = 0;
        s_rx_prev_us = 0;
    }
    if (s_rx_win_t0 == 0) s_rx_win_t0 = now;
    if (s_rx_prev_us) {
        int64_t gap = now - s_rx_prev_us;
        if (gap > (int64_t)s_rx_gap_max_us) s_rx_gap_max_us = (uint32_t)gap;
    }
    s_rx_prev_us = now;
    s_rx_win_frames++;
    s_rx_win_bytes += (uint32_t)len;

    int64_t win_us = now - s_rx_win_t0;
    if (win_us < 1000000) return;

    uint32_t win_ms = (uint32_t)(win_us / 1000);
    portENTER_CRITICAL(&s_mux);
    s_rx_snap_ms = win_ms;
    s_rx_snap_fps = (uint32_t)((uint64_t)s_rx_win_frames * 1000u / win_ms);
    s_rx_snap_bps = (uint32_t)((uint64_t)s_rx_win_bytes * 1000u / win_ms);
    s_rx_snap_gap_avg = s_rx_win_frames ? (win_ms / s_rx_win_frames) : 0;
    s_rx_snap_gap_max = s_rx_gap_max_us / 1000;
    s_rx_snap_qfull = s_rx_qfull;
    s_rx_log_pending = true;
    portEXIT_CRITICAL(&s_mux);
    s_rx_win_t0 = now;
    s_rx_win_frames = 0;
    s_rx_win_bytes = 0;
    s_rx_gap_max_us = 0;
    s_rx_qfull = 0;
}

/* worker 内打印空口实测快照(BTC 里只记账) */
static void ai_rx_stats_log(void)
{
    uint32_t ms, fps, bps, gap_avg, gap_max, qfull;
    if (!s_rx_log_pending) return;
    portENTER_CRITICAL(&s_mux);
    if (!s_rx_log_pending) {
        portEXIT_CRITICAL(&s_mux);
        return;
    }
    s_rx_log_pending = false;
    ms = s_rx_snap_ms;
    fps = s_rx_snap_fps;
    bps = s_rx_snap_bps;
    gap_avg = s_rx_snap_gap_avg;
    gap_max = s_rx_snap_gap_max;
    qfull = s_rx_snap_qfull;
    portEXIT_CRITICAL(&s_mux);
    /* 队列满属异常: 用 WARN 逐窗口打印(每秒一条), 正常窗口保持 INFO */
    if (qfull) {
        ESP_LOGW(TAG, "VS 空口实测: %lu 帧/s %lu B/s(需求 32000B/s) 窗口=%lums 平均间隔=%lums 最大间隔=%lums 队列满=%lu(该窗口丢帧)",
                 (unsigned long)fps, (unsigned long)bps, (unsigned long)ms,
                 (unsigned long)gap_avg, (unsigned long)gap_max, (unsigned long)qfull);
    } else {
        ESP_LOGI(TAG, "VS 空口实测: %lu 帧/s %lu B/s(需求 32000B/s) 窗口=%lums 平均间隔=%lums 最大间隔=%lums 队列满=%lu",
                 (unsigned long)fps, (unsigned long)bps, (unsigned long)ms,
                 (unsigned long)gap_avg, (unsigned long)gap_max, (unsigned long)qfull);
    }
}

void ai_session_on_rx_audio(const uint8_t *data, size_t len)
{
    if (!s_inited || data == NULL) return;
    if (len < VS_HDR_SIZE || len > (size_t)(VS_HDR_SIZE + VS_MAX_PAYLOAD) ||
        data[0] != VS_MAGIC0 || data[1] != VS_MAGIC1 ||
        ai_rd16(data + 9) + VS_HDR_SIZE != len) {
        ai_log_drop("VS 帧非法");
        return;
    }
    ai_rx_stats(len);
    ai_vs_item_t it;
    it.len = (uint16_t)len;
    memcpy(it.data, data, len);
    if (xQueueSend(s_vs_q, &it, 0) != pdTRUE) {
        s_rx_qfull++;
        ai_log_drop("VS 队列满");
        return;
    }
    xSemaphoreGive(s_wake);
}

void ai_session_on_disconnect(void)
{
    portENTER_CRITICAL(&s_mux);
    s_active = false;
    s_acked = false;
    s_speech_open = false;
    s_speaking = false;
    portEXIT_CRITICAL(&s_mux);

    /* 本次连接的自动重建尝试作废; 是否重发由下一次 0x0C04 CCC 就绪事件重新发起 */
    bool wanted = s_page_wanted;
    s_rebegin_waiting = false;
    s_rebegin_rejected = false;
    s_rebegin_attempts = 0;
    s_rebegin_try_us = 0;
    s_rebegin_req = false;

    /* 组句缓冲只能在 worker 释放, 这里只置标志(不阻塞 BTC_TASK) */
    s_disconnect_req = true;
    if (s_offline_link_timer) esp_timer_stop(s_offline_link_timer);
    if (s_wake) xSemaphoreGive(s_wake);
    if (wanted) {
        ESP_LOGW(TAG, "断连: 会话失效, 等 APP 重新订阅 0x0C04 后自动重建");
    }
}

void ai_session_set_state_callback(void (*cb)(uint16_t turn, uint8_t phase, uint8_t code))
{
    s_state_cb = cb;
}

esp_err_t ai_session_init(void)
{
    if (s_inited) return ESP_OK;

    s_wake = xSemaphoreCreateBinary();

    s_ctrl_q_store = heap_caps_malloc(AI_CTRL_Q_LEN * sizeof(ai_ctrl_item_t),
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    /* PSRAM 逐级降级分配 VS 队列: 128 → 96 → 64 → 48, 避免一次失败就整链不可用 */
    static const uint32_t vs_lens[] = { AI_VS_Q_LEN, 96u, 64u, AI_VS_Q_LEN_MIN };
    for (size_t i = 0; i < sizeof(vs_lens) / sizeof(vs_lens[0]); i++) {
        s_vs_q_store = heap_caps_malloc(vs_lens[i] * sizeof(ai_vs_item_t),
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_vs_q_store) {
            s_vs_q_len = vs_lens[i];
            break;
        }
    }
    if (s_vs_q_store && s_vs_q_len != AI_VS_Q_LEN) {
        ESP_LOGW(TAG, "PSRAM 不足, VS 队列降级为 %u 帧(目标 %u)",
                 (unsigned)s_vs_q_len, (unsigned)AI_VS_Q_LEN);
    }
    if (s_ctrl_q_store && s_vs_q_store) {
        s_ctrl_q = xQueueCreateStatic(AI_CTRL_Q_LEN, sizeof(ai_ctrl_item_t),
                                      s_ctrl_q_store, &s_ctrl_q_ctrl);
        s_vs_q = xQueueCreateStatic(s_vs_q_len, sizeof(ai_vs_item_t),
                                    s_vs_q_store, &s_vs_q_ctrl);
    } else {
        /* 内部 RAM 放不下 128 帧, 退回最小帧数(仅兜底, 正常应走 PSRAM) */
        ESP_LOGW(TAG, "PSRAM 队列分配失败, 退回内部 RAM(%u 帧)", (unsigned)AI_VS_Q_LEN_MIN);
        free(s_ctrl_q_store); free(s_vs_q_store);
        s_ctrl_q_store = NULL; s_vs_q_store = NULL;
        s_vs_q_len = AI_VS_Q_LEN_MIN;
        s_ctrl_q = xQueueCreate(AI_CTRL_Q_LEN, sizeof(ai_ctrl_item_t));
        s_vs_q = xQueueCreate(s_vs_q_len, sizeof(ai_vs_item_t));
    }
    if (s_wake == NULL || s_ctrl_q == NULL || s_vs_q == NULL) {
        ESP_LOGE(TAG, "队列/信号量创建失败");
        return ESP_ERR_NO_MEM;
    }

    /* 非会话朗读的空口提速恢复定时器(失败只影响恢复时机, 不影响放行) */
    static const esp_timer_create_args_t link_targs = {
        .callback = &ai_offline_link_restore,
        .name = "ai_vs_link",
    };
    esp_err_t tr = esp_timer_create(&link_targs, &s_offline_link_timer);
    if (tr != ESP_OK) {
        s_offline_link_timer = NULL;
        ESP_LOGW(TAG, "空口提速恢复定时器创建失败: %s", esp_err_to_name(tr));
    }

    BaseType_t r = xTaskCreate(ai_worker_task, "ai_sess", 4096, NULL, 5, NULL);
    if (r != pdPASS) {
        ESP_LOGE(TAG, "ai_session worker 创建失败");
        return ESP_FAIL;
    }

    ble_ai_set_ctrl_callback(ai_session_on_ctrl);
    ble_set_disconnect_callback(ai_session_on_disconnect);
    /* 重连就绪(APP 重新订阅 0x0C04 CCC) -> 自动重建会话 */
    ble_set_ai_ready_callback(ai_on_ble_ready);
    voice_loop_set_sentence_cb(ai_session_take_sentence);
    voice_loop_set_play_end_cb(ai_on_play_end);
    voice_loop_set_feed_done_cb(ai_on_dl_fed);   /* 连续流: 每块灌入完成后续排 */

    s_inited = true;
    ESP_LOGI(TAG, "AI 会话就绪: 0x0C03/0x0C04 + VS 组句(PSRAM 队列 %uKB, %u 帧)",
             (unsigned)((AI_CTRL_Q_LEN * sizeof(ai_ctrl_item_t) +
                         s_vs_q_len * sizeof(ai_vs_item_t)) / 1024),
             (unsigned)s_vs_q_len);
    return ESP_OK;
}
