#include "nfc_action.h"

#include "nfc.h"
#include "ble_protocol.h"   /* NFC_EXEC_* 常量(协议真源生成) */
#include "audio.h"
#include "pages.h"
#include "pages_internal.h"
#include "backlight.h"
#include "gui_guider.h"
#include "lvgl.h"
#include "gpio.h"
#include "fatfs.h"
#include "video_player.h"
#include "gif_wallpaper.h"
#include "time.h"
#include "sys/time.h"

#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "stdlib.h"
#include "stdio.h"
#include "string.h"
#include "errno.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/timers.h"
#include "freertos/task.h"
#include "freertos/queue.h"

static const char *TAG = "NFC_ACT";

/* 映射文件: SD 卡根目录下的 nfc_map.txt (IMG_BASE_PATH = /sdcard) */
#define NFC_MAP_PATH IMG_BASE_PATH "/nfc_map.txt"
/* 原子落盘用的同卷临时/备份路径(rename 只在同一 FAT 卷内可靠) */
#define NFC_MAP_TMP_PATH IMG_BASE_PATH "/.nfc_map.txt.tmp"
#define NFC_MAP_BAK_PATH IMG_BASE_PATH "/.nfc_map.txt.bak"
/* 卡内 NDEF "ID=<HEX>" 规则键的最大长度(与按 UID 执行支持的最长串一致) */
#define NFC_NDEF_ID_MAX 20
/* N1 扩展: 字段上限从 6 提到 10 (原有 6 + AUDIO/BRIGHT/STAY_MS/JUMP_IMG 四个) */
#define NFC_MAP_MAX_FIELDS 10
/* P1-13: 映射文件 FAT 访问的锁等待上限。
 * 换卡/卡拔出时 FatFS 可能在别的任务里长时间占用卷, 这里拒绝无限等待:
 * 超时即放弃本次读写并降级(保留当前规则表/不落盘), 同时打日志。 */
#define NFC_FATFS_LOCK_TIMEOUT_MS 3000

/* 追踪表上限 */
#define MAX_TRACKED_CARDS 16
/* 组合超时: 两张卡间隔超过此时间不视为组合(毫秒) */
#define COMBO_TIMEOUT_MS 5000
/* N1 停留时长: 长贴阈值默认 1.5 秒 */
#define STAY_LONG_PRESS_MS_DEFAULT 1500
/* 打卡日志路径 */
#define NFC_PUNCH_LOG_PATH IMG_BASE_PATH "/nfc_punch.log"

/* ---------------- 动作定义 ---------------- */

typedef enum {
    SCR_NONE = 0,
    SCR_HOME,
    SCR_GALLERY,
} nfc_screen_t;

typedef enum {
    RULE_NORMAL = 0,    /* 普通规则: 每次刷卡触发 */
    RULE_COUNT,         /* 计数规则: 第 N 次刷同一卡才触发 */
    RULE_COMBO,         /* 组合规则: 依次刷两张卡触发 */
    RULE_CAROUSEL,      /* 轮播规则: 每次刷切换下一张图 */
    /* N2 新增 */
    RULE_RANDOM,        /* 随机规则: 每次等概率选一张图 / 动作 */
    RULE_WHEN,          /* 时段规则: 白天 / 晚上不同动作 */
    RULE_CHAIN,         /* 动作链: 一次刷卡执行步骤序列 */
} rule_type_t;

/* ---------- 快照缓冲区尺寸 ---------- */
#define SNAPSHOT_IMG_LEN     48
#define SNAPSHOT_CAROUSEL_LEN 512   /* P2-34: 与解析侧 pipebuf/保存行统一为 512, 长轮播不再被 255/320 截断 */
#define SNAPSHOT_VIDEO_LEN   96
#define SNAPSHOT_CHAIN_LEN   512   /* 与解析侧 line[512] 对齐, 长 CHAIN 不再截断 */
#define SNAPSHOT_AUDIO_LEN   48
#define SNAPSHOT_JUMP_LEN    48
#define SNAPSHOT_NIGHT_LEN   48

typedef struct {
    bool    has_ndef;
    ndef_record_t record;
    bool    took_image_action;   /* NDEF IMG=xxx 换过图 */
    bool    showed_toast;        /* NDEF URI/文本吐司过 */
    char    summary[80];         /* 写入打卡日志的 NDEF 摘要 */
} ndef_result_t;

struct nfc_action_t {
    rule_type_t  type;
    const char  *uid_hex;        /* 卡片 UID(大写十六进制), NULL=默认规则 */
    const char  *uid_hex2;       /* 组合规则的第二张卡 UID */
    int          count_target;   /* 计数规则的目标次数 */
    const char  *image;          /* 图片文件名, NULL=不换图 */
    bool         sound;
    nfc_screen_t screen;
    bool         video;
    const char  *video_file;
    char        *carousel_images;/* 轮播: "img1.jpg|img2.jpg|img3.jpg" */
    /* N2 扩展字段 (可选, 字符串 NULL 或数值 -1 = 未设置) */
    const char  *audio_file;     /* 播放自定义音频(替代 beep) */
    int          brightness;     /* 亮度 0-100 (-1 不设置) */
    int          stay_ms;        /* 长贴阈值毫秒 (-1 使用默认 1500) */
    const char  *jump_img;       /* 停留期内切换到的图片(短贴离开再还原) */
    /* RULE_WHEN */
    int          when_hh1;       /* 时段开始时 0-23 (-1) */
    int          when_hh2;       /* 时段结束时 0-23 (-1) */
    const char  *img_night;      /* 时段外的图片 */
    /* RULE_CHAIN: 整体步骤字符串 "img=foo.jpg;delay=3000;video=bar.avi" */
    const char  *chain_seq;
};
typedef struct nfc_action_t nfc_action_t;

/* ========== 完整快照类型 + 前置声明 ========== */
typedef struct {
    nfc_action_t act;           /* 深拷贝动作 (按值拷贝, 内部字符串指针重定向到 buf) */
    /* 各字符串深拷贝缓冲区: 深拷贝时 act.xxx 指针指向下面字段 */
    char uid_buf[24];
    char uid2_buf[24];
    char img_buf[SNAPSHOT_IMG_LEN];
    char carousel_buf[SNAPSHOT_CAROUSEL_LEN];
    char video_buf[SNAPSHOT_VIDEO_LEN];
    char audio_buf[SNAPSHOT_AUDIO_LEN];
    char jump_buf[SNAPSHOT_JUMP_LEN];
    char night_buf[SNAPSHOT_NIGHT_LEN];
    char chain_buf[SNAPSHOT_CHAIN_LEN];
} action_snapshot_t;

/* ---------- 前置声明 ---------- */
static void action_snapshot(action_snapshot_t *dst, const nfc_action_t *src);
static void execute_action(const nfc_action_t *a);
static void execute_carousel(const nfc_action_t *a, const char *hex);

static const nfc_action_t g_default_actions[] = {
    { RULE_NORMAL, NULL, NULL, 0, NULL, true, SCR_HOME, false, NULL, NULL,
      NULL, -1, -1, NULL, -1, -1, NULL, NULL },
};
#define N_DEFAULT (sizeof(g_default_actions) / sizeof(g_default_actions[0]))

static nfc_action_t *s_actions = NULL;
static int           s_nactions = 0;
static bool          s_heap = false;
/* C4: 最近一次 parse_map_file() 实际解析出的规则条数(<0 = 未解析/失败),
 * 供 reload 判断"文件写了但一条都没加载"的情况, 避免 APP 误报成功。 */
static int           s_last_parsed = -1;

/* ---------------- N2: 状态追踪 ---------------- */

/* 刷卡计数 */
static struct {
    char uid[24];
    int  count;
} s_swipe_counts[MAX_TRACKED_CARDS];

/* 轮播索引 */
static struct {
    char uid[24];
    int  index;
} s_carousel_idx[MAX_TRACKED_CARDS];

/* 组合检测: 上次刷的 UID + 时间 */
static char     s_last_uid[24] = {0};
static uint32_t s_last_swipe_time = 0;

/* 最近触发的组合(显示用) */
static char s_last_combo_uid1[24] = {0};
static char s_last_combo_uid2[24] = {0};

/* 卡片捕获模式(UI 绑定用): 扩展版同时回传 NDEF, 旧版字段保持兼容 */
static bool            s_capture_mode = false;
static void          (*s_capture_cb_old)(const char *uid_hex) = NULL;
static nfc_capture_cb_t s_capture_cb_ext = NULL;

/* N1: 最近读到的 NDEF 内容 + 读卡时间戳(用于停留时长累计) */
static ndef_record_t s_last_ndef;
static bool          s_last_ndef_valid = false;
static char          s_last_ndef_uid[24] = {0};
static uint32_t      s_last_card_in_ms  = 0;   /* 开始在场的时间戳(ms) */
static uint32_t      s_last_stay_accum_ms = 0; /* 上次离场时累计的在场时长(ms) */
static TimerHandle_t s_stay_timer = NULL;      /* 一次性软件定时器, 到时触发长贴彩蛋 */
static StaticTimer_t s_stay_timer_buf;
static char          s_stay_watch_uid[24] = {0}; /* 长贴计时观察的 UID (匹配到才触发) */
static bool          s_stay_long_fired = false;   /* 本轮卡已触发过长贴彩蛋, 避免重复 */

/* N1: 离场由 nfc 轮询任务的 nfc_set_card_leave_callback 通知(见 nfc_action_on_card_leave) */

/* ---- P1-03: CHAIN 执行状态 ----
 * 原实现为每个非 delay 步骤创建一个 esp_timer 一次性定时器, 回调直接在
 * esp_timer 服务任务里跑 gif/video/audio 等长任务, 且句柄从不删除。
 * 现改为:
 *   1) schedule_chain() 解析出完整步骤表, 向 pages worker 投递一个"链执行器";
 *   2) 执行器按原时间轴顺序串行执行(等价于原 esp_timer 回调串行), 步骤间只做
 *      可取消的短睡眠, 不占用 esp_timer 服务任务, 也不占 LVGL 线程;
 *   3) 取消/重载通过 s_chain_epoch 作废旧链, 执行器在每步前后检查并释放状态。
 * 锁纪律: s_chain_exec_mutex 串行化"动作执行"; s_chain_state_mutex 只保护 epoch,
 *        且只在极短时间内持有。获取顺序: exec -> state -> 动作内部锁(LVGL/fatfs),
 *        不存在反向获取, 不与 s_action_mutex / NFC 总线锁成环。 */
static SemaphoreHandle_t s_chain_state_mutex = NULL;
static StaticSemaphore_t s_chain_state_mutex_buf;
static SemaphoreHandle_t s_chain_exec_mutex = NULL;
static StaticSemaphore_t s_chain_exec_mutex_buf;
static uint32_t s_chain_epoch = 0;   /* 取消/重载时递增, 旧执行器据此退出 */

/* 互斥锁: 保护 s_actions/s_nactions/s_heap/s_swipe_counts/s_carousel_idx/
 *        s_last_uid/s_last_swipe_time/s_last_combo_uid1/uid2/s_capture_*
 *        s_last_ndef_* / s_stay_* / s_last_stay_accum_ms
 * 注意: NFC 任务与 UI 任务并发访问上述状态时必须持锁,
 *       锁内禁止调用 LVGL/audio/video 等可能阻塞的副作用 */
static SemaphoreHandle_t s_action_mutex = NULL;
static StaticSemaphore_t s_action_mutex_buf;

static inline void action_lock(void)
{
    if (s_action_mutex) xSemaphoreTake(s_action_mutex, portMAX_DELAY);
}
static inline void action_unlock(void)
{
    if (s_action_mutex) xSemaphoreGive(s_action_mutex);
}

/* ---------------- 小工具 ---------------- */

static char *str_dup(const char *s)
{
    if (!s || s[0] == '\0') return NULL;
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

static void str_trim(char *s)
{
    if (!s) return;
    char *p = s;
    while (*p == ' ' || *p == '\t') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' ||
                       s[len - 1] == '\r' || s[len - 1] == '\n')) {
        s[--len] = '\0';
    }
}

static void str_toupper(char *s)
{
    for (; *s; s++) {
        if (*s >= 'a' && *s <= 'z') *s = (char)(*s - 32);
    }
}

static bool parse_bool(const char *s)
{
    if (!s) return false;
    if (!strcasecmp(s, "1") || !strcasecmp(s, "true") ||
        !strcasecmp(s, "t")  || !strcasecmp(s, "yes")  ||
        !strcasecmp(s, "on")) {
        return true;
    }
    return false;
}

static nfc_screen_t parse_screen(const char *s)
{
    if (!s) return SCR_NONE;
    if (!strcasecmp(s, "HOME"))    return SCR_HOME;
    if (!strcasecmp(s, "GALLERY")) return SCR_GALLERY;
    return SCR_NONE;
}

static const char *screen_to_str(nfc_screen_t s)
{
    switch (s) {
        case SCR_HOME:    return "HOME";
        case SCR_GALLERY: return "GALLERY";
        default:          return "NONE";
    }
}

static int parse_int_def(const char *s, int def)
{
    if (!s || s[0] == '\0') return def;
    char *endp = NULL;
    long v = strtol(s, &endp, 10);
    if (endp == s) return def;
    return (int)v;
}

/* 严格判断字段是否为合法开关记号(0/1/true/false/...)。
 * parse_bool() 对任何非真值都返回 false, 无法区分"明确写 0"和"把文件名写进了开关列",
 * 后者会让规则命中却全程无声且日志看不出原因 —— 解析期校验需要这个更严格的判断。 */
static bool is_bool_token(const char *s)
{
    if (!s || s[0] == '\0') return true;   /* 空 = 未设置 */
    return !strcasecmp(s, "0")     || !strcasecmp(s, "1") ||
           !strcasecmp(s, "true")  || !strcasecmp(s, "false") ||
           !strcasecmp(s, "t")     || !strcasecmp(s, "f") ||
           !strcasecmp(s, "yes")   || !strcasecmp(s, "no") ||
           !strcasecmp(s, "on")    || !strcasecmp(s, "off");
}

static bool name_has_ext(const char *s, const char *ext)
{
    if (!s || !ext) return false;
    size_t n = strlen(s), m = strlen(ext);
    return n >= m && !strcasecmp(s + n - m, ext);
}

static bool is_audio_name(const char *s)
{
    return name_has_ext(s, ".wav") || name_has_ext(s, ".mp3");
}

static bool is_video_name(const char *s)
{
    return name_has_ext(s, ".avi") || name_has_ext(s, ".mjpeg") || name_has_ext(s, ".mjpg");
}

/* 解析期列位校验(只报错, 不改变现有解析结果):
 * 最常见的静默失效是"文件名写进了开关列"——例如把 zzz.mp3 写在 VIDEO 列,
 * parse_bool() 对它返回 0、AUDIO 列为空, 刷卡命中但不播音频, 串口也只有一行
 * "未配置 AUDIO 且 SOUND=0"。这里把列错位在加载规则时就明确指出来。
 * i_* 为各字段在 fields[] 中的下标, first_col 为 fields[0] 对应的 CSV 列号(1 基),
 * 用于把报错定位到用户肉眼可见的"第 N 列"。 */
static void validate_columns(const char *ctx, char *const fields[], int nf,
                             int i_sound, int i_screen, int i_video,
                             int i_vf, int i_audio, int first_col)
{
    /* 注意: 本函数运行在启动期的 main 任务里(栈仅 3.5KB), 日志必须短。
     * 每条只报"第几列 + 期望 + 实际", 原始规则行统一在最后打一条。 */
    bool bad = false;

    if (nf > i_sound && !is_bool_token(fields[i_sound])) {
        ESP_LOGE(TAG, "规则第%d列(SOUND)应为0/1, 实际\"%s\"%s",
                 first_col + i_sound, fields[i_sound],
                 is_audio_name(fields[i_sound]) ? "; 音频应放 AUDIO 列" : "");
        bad = true;
    }
    if (nf > i_screen && fields[i_screen][0] && parse_screen(fields[i_screen]) == SCR_NONE) {
        ESP_LOGW(TAG, "规则第%d列(SCREEN)应为HOME/GALLERY/空, 实际\"%s\"",
                 first_col + i_screen, fields[i_screen]);
        bad = true;
    }
    if (nf > i_video && !is_bool_token(fields[i_video])) {
        if (is_audio_name(fields[i_video])) {
            ESP_LOGE(TAG, "规则第%d列(VIDEO)应为0/1, 实际是音频\"%s\"; 音频应写第%d列AUDIO, "
                     "第%d列VF留空(例: UID,img,0,HOME,0,,%s)",
                     first_col + i_video, fields[i_video], first_col + i_audio,
                     first_col + i_vf, fields[i_video]);
        } else if (is_video_name(fields[i_video])) {
            ESP_LOGE(TAG, "规则第%d列(VIDEO)应为0/1, 视频\"%s\"应放第%d列VF且VIDEO=1",
                     first_col + i_video, fields[i_video], first_col + i_vf);
        } else {
            ESP_LOGW(TAG, "规则第%d列(VIDEO)应为0/1, 实际\"%s\"(按0处理)",
                     first_col + i_video, fields[i_video]);
        }
        bad = true;
    }
    if (nf > i_vf && is_audio_name(fields[i_vf])) {
        ESP_LOGE(TAG, "规则第%d列(VF)是视频列, 音频\"%s\"应写第%d列AUDIO",
                 first_col + i_vf, fields[i_vf], first_col + i_audio);
        bad = true;
    }
    if (nf > i_vf && fields[i_vf][0] && is_bool_token(fields[i_video]) &&
        !parse_bool(fields[i_video])) {
        ESP_LOGW(TAG, "规则第%d列VF=\"%s\"但第%d列VIDEO=0, 视频不会播放",
                 first_col + i_vf, fields[i_vf], first_col + i_video);
        bad = true;
    }
    if (nf > i_audio && is_video_name(fields[i_audio])) {
        ESP_LOGE(TAG, "规则第%d列(AUDIO)是音频列, 视频\"%s\"应放第%d列VF且VIDEO=1",
                 first_col + i_audio, fields[i_audio], first_col + i_vf);
        bad = true;
    }
    if (bad) {
        ESP_LOGW(TAG, "出错规则: %s", ctx);
    }
}

/* ==================== N1 打卡日志 ==================== */

/* 把 UTC timeval 格式化成 "YYYY-MM-DDTHH:MM:SSZ" ISO 字符串 */
static void format_iso_time(const struct timeval *tv, char *out, size_t out_size)
{
    if (out == NULL || out_size == 0) return;
    out[0] = '\0';
    time_t s = tv ? tv->tv_sec : 0;
    struct tm tm_buf;
    if (gmtime_r(&s, &tm_buf) == NULL) return;
    size_t w = strftime(out, out_size, "%Y-%m-%dT%H:%M:%SZ", &tm_buf);
    (void)w;
}

/* ---------------- 打卡日志缓存(N1 优化) ----------------
 * 原实现: UI 每 2 秒刷新要做 2 次全文件行数统计 + 3 次"从文件头逐字符扫描"的
 * 读取, 日志越长越慢且每次都持全局 fatfs 锁。现在计数与末尾 3 行在模块内维护:
 * 开机/追加/清空时更新, UI 只读内存; 只有查询历史行(非末尾 3 行)才走慢路径。 */
#define PUNCH_TAIL_MAX 3
static portMUX_TYPE s_punch_mux = portMUX_INITIALIZER_UNLOCKED;
static int  s_punch_count  = -1;                       /* -1 = 尚未加载 */
static char s_punch_tail[PUNCH_TAIL_MAX][128];         /* 末尾行(旧→新) */
static int  s_punch_tail_n = 0;

/* 全量重建缓存(调用方必须已持 fatfs_lock, 且不可再调 fatfs_lock) */
static void punch_cache_rebuild_unlocked(void)
{
    int count = -1;
    char tail[PUNCH_TAIL_MAX][128];
    int tail_n = 0;
    int head = 0;
    memset(tail, 0, sizeof(tail));

    FILE *f = fopen(NFC_PUNCH_LOG_PATH, "r");
    if (f != NULL) {
        count = 0;
        char line[160];
        while (fgets(line, sizeof(line), f) != NULL) {
            size_t L = strlen(line);
            while (L > 0 && (line[L - 1] == '\n' || line[L - 1] == '\r')) {
                line[--L] = '\0';
            }
            count++;
            strlcpy(tail[head], line, sizeof(tail[head]));
            head = (head + 1) % PUNCH_TAIL_MAX;
            if (tail_n < PUNCH_TAIL_MAX) tail_n++;
        }
        fclose(f);
        /* 环形缓冲还原成"旧→新"顺序 */
        char ordered[PUNCH_TAIL_MAX][128];
        memset(ordered, 0, sizeof(ordered));
        for (int i = 0; i < tail_n; i++) {
            int src = (head - tail_n + i + PUNCH_TAIL_MAX) % PUNCH_TAIL_MAX;
            memcpy(ordered[i], tail[src], sizeof(ordered[i]));
        }
        memcpy(tail, ordered, sizeof(tail));
    }

    taskENTER_CRITICAL(&s_punch_mux);
    s_punch_count  = count;
    s_punch_tail_n = tail_n;
    memcpy(s_punch_tail, tail, sizeof(s_punch_tail));
    taskEXIT_CRITICAL(&s_punch_mux);
}

esp_err_t nfc_punch_log_append(const char *uid_hex, const char *ndef_summary, const char *rule_type)
{
    /* SD 卡文件操作必须持 fatfs_lock: 与 GIF/图片解码、BLE 图传等并发访问
     * 同一 FATFS 卷会把卷共享状态(win[] 扇区缓冲等)踩坏 → 随机重启 */
    fatfs_lock();
    FILE *f = fopen(NFC_PUNCH_LOG_PATH, "a");
    if (!f) {
        fatfs_unlock();
        ESP_LOGW(TAG, "打卡日志无法追加: %s", NFC_PUNCH_LOG_PATH);
        return ESP_FAIL;
    }
    struct timeval tv;
    gettimeofday(&tv, NULL);
    char isots[32] = {0};
    format_iso_time(&tv, isots, sizeof(isots));
    /* CSV 转义: 摘要里的逗号/引号需要保护, 这里限制长度且按原样写, 不允许换行吗 */
    char safe_ndef[80] = {0};
    char safe_rule[24] = {0};
    if (ndef_summary) strncpy(safe_ndef, ndef_summary, sizeof(safe_ndef) - 1);
    if (rule_type)   strncpy(safe_rule, rule_type,   sizeof(safe_rule) - 1);
    /* 把换行/逗号替换掉, 防止破坏 CSV 结构 */
    for (char *p = safe_ndef; *p; p++) {
        if (*p == ',' || *p == '\n' || *p == '\r') *p = ' ';
    }
    fprintf(f, "%s,%s,%s,%s\n", isots, uid_hex ? uid_hex : "", safe_ndef, safe_rule);
    fclose(f);

    /* 同步缓存(仍持 fatfs 锁): 未知历史时重建一次, 否则增量计数+推入末尾行 */
    bool need_rebuild;
    taskENTER_CRITICAL(&s_punch_mux);
    need_rebuild = (s_punch_count < 0);
    taskEXIT_CRITICAL(&s_punch_mux);
    if (need_rebuild) {
        punch_cache_rebuild_unlocked();
    } else {
        char cache_line[128];
        snprintf(cache_line, sizeof(cache_line), "%s,%s,%s,%s",
                 isots, uid_hex ? uid_hex : "", safe_ndef, safe_rule);
        taskENTER_CRITICAL(&s_punch_mux);
        if (s_punch_count >= 0) {
            s_punch_count++;
            if (s_punch_tail_n < PUNCH_TAIL_MAX) {
                s_punch_tail_n++;
            } else {
                memmove(s_punch_tail[0], s_punch_tail[1],
                        sizeof(s_punch_tail[0]) * (PUNCH_TAIL_MAX - 1));
            }
            strlcpy(s_punch_tail[s_punch_tail_n - 1], cache_line, sizeof(s_punch_tail[0]));
        }
        taskEXIT_CRITICAL(&s_punch_mux);
    }
    fatfs_unlock();
    return ESP_OK;
}

/* 内部: 统计行数(调用方必须已持 fatfs_lock)。独立出来防止 read() 内部
 * 二次加锁造成非递归互斥量死锁 */
static int punch_log_count_unlocked(void)
{
    FILE *f = fopen(NFC_PUNCH_LOG_PATH, "r");
    if (!f) return -1;
    int lines = 0;
    int c;
    while ((c = fgetc(f)) != EOF) {
        if (c == '\n') lines++;
    }
    fclose(f);
    return lines;
}

int nfc_punch_log_count(void)
{
    int c;
    taskENTER_CRITICAL(&s_punch_mux);
    c = s_punch_count;
    taskEXIT_CRITICAL(&s_punch_mux);
    if (c >= 0) return c;

    /* 缓存未建立(开机时 SD 未挂载等): 慢路径建一次, 之后全部走内存 */
    fatfs_lock();
    punch_cache_rebuild_unlocked();
    fatfs_unlock();
    taskENTER_CRITICAL(&s_punch_mux);
    c = s_punch_count;
    taskEXIT_CRITICAL(&s_punch_mux);
    return c;
}

bool nfc_punch_log_read(int idx, char *out_line, size_t line_size)
{
    if (!out_line || line_size == 0) return false;

    /* 快速路径: 末尾 3 行直接取缓存(UI 打卡页只读这几行) */
    bool hit = false;
    taskENTER_CRITICAL(&s_punch_mux);
    if (s_punch_count >= 0) {
        int want = (idx == -1) ? (s_punch_count - 1) : idx;
        if (want >= s_punch_count - s_punch_tail_n && want < s_punch_count) {
            strlcpy(out_line, s_punch_tail[want - (s_punch_count - s_punch_tail_n)], line_size);
            hit = true;
        }
    }
    taskEXIT_CRITICAL(&s_punch_mux);
    if (hit) return true;

    /* 慢路径: 查询更早的行, 保留原有从文件头扫描的逻辑 */
    fatfs_lock();
    FILE *f = fopen(NFC_PUNCH_LOG_PATH, "r");
    if (!f) {
        fatfs_unlock();
        return false;
    }
    /* 先算总行数(锁内用 unlocked 版本) */
    int total = punch_log_count_unlocked();
    if (total < 0) { fclose(f); fatfs_unlock(); return false; }
    if (idx == -1) idx = total - 1;
    if (idx < 0 || idx >= total) { fclose(f); fatfs_unlock(); return false; }
    /* 线性跳 idx 行 (日志量小, 足够) */
    rewind(f);
    int cur = 0;
    int c;
    while (cur < idx && (c = fgetc(f)) != EOF) {
        if (c == '\n') cur++;
    }
    if (cur != idx) { fclose(f); fatfs_unlock(); return false; }
    if (fgets(out_line, (int)line_size, f) == NULL) {
        fclose(f);
        fatfs_unlock();
        return false;
    }
    fclose(f);
    fatfs_unlock();
    size_t L = strlen(out_line);
    while (L > 0 && (out_line[L - 1] == '\n' || out_line[L - 1] == '\r')) {
        out_line[--L] = '\0';
    }
    return true;
}

esp_err_t nfc_punch_log_clear(void)
{
    fatfs_lock();
    FILE *f = fopen(NFC_PUNCH_LOG_PATH, "w");
    if (!f) {
        fatfs_unlock();
        return ESP_FAIL;
    }
    fclose(f);
    fatfs_unlock();
    taskENTER_CRITICAL(&s_punch_mux);
    s_punch_count  = 0;
    s_punch_tail_n = 0;
    taskEXIT_CRITICAL(&s_punch_mux);
    return ESP_OK;
}

/* ==================== N1 对外 API: 最近 NDEF / 停留时长 ==================== */

bool nfc_action_get_last_ndef(ndef_record_t *out)
{
    if (out == NULL) return false;
    action_lock();
    bool v = s_last_ndef_valid;
    if (v) *out = s_last_ndef;
    action_unlock();
    return v;
}

uint32_t nfc_action_last_stay_ms(void)
{
    action_lock();
    uint32_t now = (uint32_t)esp_log_timestamp();
    uint32_t r;
    if (s_last_card_in_ms == 0) {
        r = s_last_stay_accum_ms;
    } else {
        r = (now - s_last_card_in_ms) + s_last_stay_accum_ms;
    }
    action_unlock();
    return r;
}

/* ==================== N1 NDEF 写入辅助 ==================== */

esp_err_t nfc_action_write_ndef_text(const char *text)
{
    if (!text) return ESP_ERR_INVALID_ARG;
    /* 卡在场前提下才允许写: 先做一次 CC 校验确认仍在场 */
    uint8_t cc[16] = {0};
    esp_err_t r = ntag_read_page(3, cc);
    if (r != ESP_OK || cc[0] != 0xE1) {
        ESP_LOGW(TAG, "NDEF 写失败: 卡不在场或非 NTAG");
        return ESP_ERR_INVALID_STATE;
    }
    r = ndef_write_text(text);
    ESP_LOGI(TAG, "写入 NDEF Text(%uB) %s", (unsigned)strlen(text), r == ESP_OK ? "OK" : "FAIL");
    return r;
}

esp_err_t nfc_action_write_ndef_uri(const char *uri)
{
    if (!uri) return ESP_ERR_INVALID_ARG;
    uint8_t cc[16] = {0};
    esp_err_t r = ntag_read_page(3, cc);
    if (r != ESP_OK || cc[0] != 0xE1) {
        ESP_LOGW(TAG, "NDEF 写失败: 卡不在场或非 NTAG");
        return ESP_ERR_INVALID_STATE;
    }
    r = ndef_write_uri(uri);
    ESP_LOGI(TAG, "写入 NDEF URI(%uB) %s", (unsigned)strlen(uri), r == ESP_OK ? "OK" : "FAIL");
    return r;
}

/* 以逗号分割 s, 各字段指针写入 fields[], 返回字段数(<=NFC_MAP_MAX_FIELDS)。
 * 注意: 原地修改 s, fields[] 指向 s 内部; 调用方需保证 s 的生命周期覆盖 fields 使用期。
 * 字段数上限 NFC_MAP_MAX_FIELDS, 多余字段被忽略; 单字段长度无内部限制, 依赖调用方缓冲足够。 */
static int split_csv(char *s, char *fields[NFC_MAP_MAX_FIELDS])
{
    int n = 0;
    char *p = s;
    fields[n++] = p;
    while (*p && n < NFC_MAP_MAX_FIELDS) {
        if (*p == ',') {
            *p = '\0';
            p++;
            fields[n++] = p;
        } else {
            p++;
        }
    }
    return n;
}

static void uid_to_hex(const uint8_t *uid, uint8_t len, char *out)
{
    static const char *h = "0123456789ABCDEF";
    for (uint8_t i = 0; i < len; i++) {
        out[2 * i]     = h[(uid[i] >> 4) & 0x0F];
        out[2 * i + 1] = h[uid[i] & 0x0F];
    }
    out[2 * len] = '\0';
}

/* 按 | 切分字符串, 返回段数 */
static int split_pipe(char *s, char **parts, int max_parts)
{
    int n = 0;
    char *p = s;
    parts[n++] = p;
    while (*p && n < max_parts) {
        if (*p == '|') {
            *p = '\0';
            p++;
            parts[n++] = p;
        } else {
            p++;
        }
    }
    return n;
}

/* ---------------- 查找规则 ---------------- */

/* 查找普通/默认规则 */
static const nfc_action_t *find_normal_action(const char *key)
{
    for (int i = 0; i < s_nactions; i++) {
        if (s_actions[i].type != RULE_NORMAL) continue;
        if (s_actions[i].uid_hex && strcmp(s_actions[i].uid_hex, key) == 0) {
            return &s_actions[i];
        }
    }
    for (int i = 0; i < s_nactions; i++) {
        if (s_actions[i].type != RULE_NORMAL) continue;
        if (s_actions[i].uid_hex == NULL) {
            return &s_actions[i];
        }
    }
    return NULL;
}

/* 查找计数规则 */
static const nfc_action_t *find_count_action(const char *key)
{
    for (int i = 0; i < s_nactions; i++) {
        if (s_actions[i].type != RULE_COUNT) continue;
        if (s_actions[i].uid_hex && strcmp(s_actions[i].uid_hex, key) == 0) {
            return &s_actions[i];
        }
    }
    return NULL;
}

/* 查找组合规则: 上次刷的 UID + 当前 UID */
static const nfc_action_t *find_combo_action(const char *last_hex, const char *cur_hex)
{
    for (int i = 0; i < s_nactions; i++) {
        if (s_actions[i].type != RULE_COMBO) continue;
        if (s_actions[i].uid_hex && s_actions[i].uid_hex2 &&
            strcmp(s_actions[i].uid_hex, last_hex) == 0 &&
            strcmp(s_actions[i].uid_hex2, cur_hex) == 0) {
            return &s_actions[i];
        }
    }
    return NULL;
}

/* 查找轮播规则 */
static const nfc_action_t *find_carousel_action(const char *key)
{
    for (int i = 0; i < s_nactions; i++) {
        if (s_actions[i].type != RULE_CAROUSEL) continue;
        if (s_actions[i].uid_hex && strcmp(s_actions[i].uid_hex, key) == 0) {
            return &s_actions[i];
        }
    }
    return NULL;
}

/* ---------------- N2: 计数/轮播追踪表 ---------------- */

static int get_swipe_count(const char *hex)
{
    for (int i = 0; i < MAX_TRACKED_CARDS; i++) {
        if (s_swipe_counts[i].uid[0] && strcmp(s_swipe_counts[i].uid, hex) == 0) {
            return s_swipe_counts[i].count;
        }
    }
    return 0;
}

static void inc_swipe_count(const char *hex)
{
    /* 先找已有 */
    for (int i = 0; i < MAX_TRACKED_CARDS; i++) {
        if (s_swipe_counts[i].uid[0] && strcmp(s_swipe_counts[i].uid, hex) == 0) {
            s_swipe_counts[i].count++;
            return;
        }
    }
    /* 找空位 */
    for (int i = 0; i < MAX_TRACKED_CARDS; i++) {
        if (s_swipe_counts[i].uid[0] == '\0') {
            strlcpy(s_swipe_counts[i].uid, hex, sizeof(s_swipe_counts[i].uid));
            s_swipe_counts[i].count = 1;
            return;
        }
    }
    /* 表满, 覆盖第一个 */
    strlcpy(s_swipe_counts[0].uid, hex, sizeof(s_swipe_counts[0].uid));
    s_swipe_counts[0].count = 1;
}

static int get_carousel_index(const char *hex)
{
    for (int i = 0; i < MAX_TRACKED_CARDS; i++) {
        if (s_carousel_idx[i].uid[0] && strcmp(s_carousel_idx[i].uid, hex) == 0) {
            return s_carousel_idx[i].index;
        }
    }
    return 0;
}

static void inc_carousel_index(const char *hex, int max)
{
    /* 找已有 */
    for (int i = 0; i < MAX_TRACKED_CARDS; i++) {
        if (s_carousel_idx[i].uid[0] && strcmp(s_carousel_idx[i].uid, hex) == 0) {
            s_carousel_idx[i].index = (s_carousel_idx[i].index + 1) % max;
            return;
        }
    }
    /* 找空位 */
    for (int i = 0; i < MAX_TRACKED_CARDS; i++) {
        if (s_carousel_idx[i].uid[0] == '\0') {
            strlcpy(s_carousel_idx[i].uid, hex, sizeof(s_carousel_idx[i].uid));
            s_carousel_idx[i].index = 1 % max;
            return;
        }
    }
}

/* ---------------- 模板文件 ---------------- */

static const char *NFC_MAP_TEMPLATE =
    "# NFC 卡片映射表 (nfc_map.txt)\n"
    "# 每行一条规则, 支持 7 种类型:\n"
    "#\n"
    "# 1) 普通规则: UID,IMG,SOUND(0/1),SCREEN(NONE/HOME/GALLERY),VIDEO(0/1),VF[,AUDIO,BRIGHT,STAY_MS,JUMP_IMG]\n"
    "# 2) 计数规则: COUNT:UID:N,IMG,SOUND,SCREEN,VIDEO,VF[,AUDIO,BRIGHT,STAY_MS,JUMP_IMG] (第 N 次刷同一卡才触发)\n"
    "# 3) 组合规则: COMBO:UID1+UID2,IMG,SOUND,SCREEN,VIDEO,VF[,AUDIO,BRIGHT,STAY_MS,JUMP_IMG] (依次刷两张卡触发)\n"
    "# 4) 轮播规则: CAROUSEL:UID,IMG1|IMG2|IMG3,SOUND,SCREEN,VIDEO,VF[,AUDIO,BRIGHT,STAY_MS,JUMP_IMG] (每次刷切换下一张图)\n"
    "# 5) 随机规则: RANDOM:UID,IMG1|IMG2|IMG3,SOUND,SCREEN,VIDEO,VF[,AUDIO,BRIGHT,STAY_MS,JUMP_IMG]\n"
    "# 6) 时段规则: WHEN:UID,HH1-HH2,IMG_DAY,IMG_NIGHT,SOUND,SCREEN,VIDEO,VF[,AUDIO,BRIGHT,STAY_MS,JUMP_IMG]\n"
    "# 7) 动作链:   CHAIN:UID,img=foo.jpg;delay=3000;video=bar.avi;beep=440x120;bright=80\n"
    "#\n"
    "#  字段说明 (前 6 字段兼容旧版文件; 后 4 字段全部可选):\n"
    "#   - UID       : 卡片 UID 十六进制(大写), 留空=未知卡默认动作\n"
    "#   - IMG/VF    : 图片/视频文件名 (SD 卡根目录); 留空=不改图/不切视频\n"
    "#                 IMG 以 .gif 结尾时=动态壁纸(LVGL GIF 解码器, 循环播放),\n"
    "#                 上限 3MB / 480x480; GIF 不写 NVS, 重启后回到上一张 JPEG 壁纸\n"
    "#   - SOUND     : 1=默认提示音 0=静音; 若 AUDIO 字段非空则优先播音频文件\n"
    "#   - SCREEN    : NONE / HOME / GALLERY\n"
    "#   - VIDEO     : 1=触发视频\n"
    "#   - [扩展 7]  AUDIO: 音频文件名 (替代 beep)\n"
    "#   - [扩展 8]  BRIGHT: 亮度 0-100 (-1 或空=不调整)\n"
    "#   - [扩展 9]  STAY_MS: 长贴阈值毫秒 (-1 或空=默认 1500)\n"
    "#   - [扩展 10] JUMP_IMG: 长贴停留时自动切换到该图 (短贴离开后还原上一张)\n"
    "#\n"
    "# 卡片内容 NDEF 自动解析优先级: 卡片本身内容比映射规则更早执行:\n"
    "#   - NDEF Text 形如 \"IMG=xxx.jpg\" = 作为图片名换图, =\"URL=https://...\" = 吐司展示网址\n"
    "#   - NDEF URI 直接吐司展示链接 (碰 Android 手机系统层会自动打开)\n"
    "#   - NDEF 触发成功后仍会继续匹配映射规则 (相当于 \"内容 + 动作\" 双通道)\n"
    "#\n"
    "# 例(贴卡后日志会打印真实 UID, 替换下面的十六进制串即可):\n"
    "04AABBCCDDEEFF,cat.jpg,1,HOME,1,clip.avi\n"
    "COUNT:04AABBCCDDEEFF:3,secret.jpg,1,HOME,0,,welcome.wav,-1,1800,\n"
    "COMBO:04AABBCCDDEEFF+A1B2C3D4,couple.jpg,1,HOME,0,\n"
    "CAROUSEL:A1B2C3D4,01.jpg|02.jpg|03.jpg,1,HOME,0,\n"
    "RANDOM:B1B2C3D4,surprise1.jpg|surprise2.jpg|surprise3.jpg,1,HOME,0,\n"
    "WHEN:C1C2C3D4,08-18,day.jpg,night.jpg,1,HOME,0,\n"
    "CHAIN:D1D2D3D4,img=cover.jpg;delay=2000;video=intro.avi;beep=660x150;bright=90\n"
    "#\n"
    "# GIF 动态壁纸 + 音频 (刷卡=换指定 GIF 循环播放, 同时播 SD 卡音频):\n"
    "E1E2E3E4,cat.gif,0,HOME,0,,hello.wav\n"
    "CHAIN:F1F2F3F4,gif=star.gif;delay=3000;gifstop\n"
    ",default.jpg,1,NONE,0,,beep_start.wav,-1,-1,\n";

static void write_template(void)
{
    /* P1-13: 与图传/解码/热插拔共用同一 FATFS 卷, 必须持 fatfs_lock。
     * 加锁顺序: fatfs 先, 本函数不取 action/NFC 锁, 因此不存在反向嵌套。 */
    if (!fatfs_lock_timeout(NFC_FATFS_LOCK_TIMEOUT_MS)) {
        ESP_LOGW(TAG, "写入映射模板前获取 fatfs 锁超时(%dms), 本次跳过 %s",
                 NFC_FATFS_LOCK_TIMEOUT_MS, NFC_MAP_PATH);
        return;
    }
    FILE *f = fopen(NFC_MAP_PATH, "w");
    if (!f) {
        fatfs_unlock();
        ESP_LOGW(TAG, "无法创建模板 %s (SD 卡可能未挂载/只读)", NFC_MAP_PATH);
        return;
    }
    int wr = fputs(NFC_MAP_TEMPLATE, f);
    int cl = fclose(f);
    fatfs_unlock();
    if (wr == EOF || cl != 0) {
        ESP_LOGW(TAG, "映射模板写入不完整: fputs=%d fclose=%d", wr, cl);
        return;
    }
    ESP_LOGI(TAG, "已写入映射模板 %s, 可在电脑上编辑后重插 SD 卡", NFC_MAP_PATH);
}

/* ---------------- 解析映射文件 ---------------- */

static void free_actions(void)
{
    if (s_heap && s_actions) {
        for (int i = 0; i < s_nactions; i++) {
            if (s_actions[i].uid_hex)         free((void *)s_actions[i].uid_hex);
            if (s_actions[i].uid_hex2)        free((void *)s_actions[i].uid_hex2);
            if (s_actions[i].image)           free((void *)s_actions[i].image);
            if (s_actions[i].video_file)      free((void *)s_actions[i].video_file);
            if (s_actions[i].carousel_images) free(s_actions[i].carousel_images);
            /* N2 扩展字符串字段 */
            if (s_actions[i].audio_file)      free((void *)s_actions[i].audio_file);
            if (s_actions[i].jump_img)        free((void *)s_actions[i].jump_img);
            if (s_actions[i].img_night)       free((void *)s_actions[i].img_night);
            if (s_actions[i].chain_seq)       free((void *)s_actions[i].chain_seq);
        }
        free(s_actions);
    }
    s_actions = NULL;
    s_nactions = 0;
    s_heap = false;
}

/* 把一条规则(含全部字符串)深拷贝到 dst, 保证 dst 拥有自己的堆内存。
 * 只用于内置默认表这种编译期常量: 复制后 free_actions()/release_rule_strings()
 * 释放的每一个指针都来自 str_dup, 不存在释放静态 const 字符串的双重 free 风险。 */
static void clone_action(nfc_action_t *dst, const nfc_action_t *src)
{
    *dst = *src;
    dst->uid_hex         = str_dup(src->uid_hex);
    dst->uid_hex2        = str_dup(src->uid_hex2);
    dst->image           = str_dup(src->image);
    dst->video_file      = str_dup(src->video_file);
    dst->carousel_images = str_dup(src->carousel_images);
    dst->audio_file      = str_dup(src->audio_file);
    dst->jump_img        = str_dup(src->jump_img);
    dst->img_night       = str_dup(src->img_night);
    dst->chain_seq       = str_dup(src->chain_seq);
}

static void load_from_default(void)
{
    /* P1-13: 统一由本函数自己持 action 锁, 调用方(init/reload/解析失败)
     * 都在不持 action 锁的状态下调用, 避免"action → fatfs"反向嵌套。 */
    action_lock();
    free_actions();

    /* P0 修复 (2026-11-04): 原实现直接 s_actions = g_default_actions 并置
     * s_heap=false, 之后 nfc_action_add_rule_ext() 走 realloc(NULL, ...) 等价
     * malloc, 只 memset 了新增项, 前 N 项(默认规则)仍是未初始化内存 →
     * find_normal_action()/free_actions()/保存序列化访问野指针 → 堆破坏。
     * 这里统一把默认表深拷贝到堆, 让 s_heap 恒为 true, 消除"静态表/堆表"双态。
     * 极端 OOM 时退化为空表(s_nactions=0)而不是继续持有静态表, 因为静态表一旦
     * 交给 add_rule_ext 扩容就会再次触发同一缺陷; 默认表仅 1 条规则, 分配失败
     * 说明堆已耗尽, 空表是此时最安全的降级。 */
    nfc_action_t *list = malloc(N_DEFAULT * sizeof(nfc_action_t));
    if (!list) {
        ESP_LOGE(TAG, "默认规则表分配失败, 本次不加载内置默认动作");
        action_unlock();
        return;   /* s_actions=NULL / s_nactions=0 / s_heap=false, 调用方仍可安全新增 */
    }
    for (size_t i = 0; i < N_DEFAULT; i++) {
        clone_action(&list[i], &g_default_actions[i]);
    }
    s_actions = list;
    s_nactions = (int)N_DEFAULT;
    s_heap = true;
    action_unlock();
}

/* P2-17: 扩容失败时必须整体回滚 —— 原实现先把 *cap 放大再 realloc, 失败后
 * *cap 已增大但 *list 仍为旧值(首次为 NULL), 下一次调用因 cnt < cap 跳过扩容,
 * 直接 (*list)[0] = *a 造成空指针写。改为先算新容量, realloc 成功后才提交
 * cap 与 list; 返回 false 交给调用方中止解析并释放本条规则字符串。 */
static void release_rule_strings(nfc_action_t *a);   /* 定义在本文件后部 */
static bool add_action(nfc_action_t **list, int *cnt, int *cap, nfc_action_t *a)
{
    if (*cnt >= *cap) {
        int new_cap = *cap ? *cap * 2 : 8;
        nfc_action_t *tmp = realloc(*list, (size_t)new_cap * sizeof(nfc_action_t));
        if (!tmp) {
            ESP_LOGE(TAG, "映射表内存不足, 停止解析");
            return false;
        }
        *list = tmp;
        *cap  = new_cap;
    }
    (*list)[(*cnt)++] = *a;
    return true;
}

/* 解析一行的 6 个基本 + 4 个扩展字段到 nfc_action_t (调用方已填 a.type/uid_hex/count_target 等头部信息)。
 * payload 指向 "IMG,SOUND,SCREEN,VIDEO,VF[,AUDIO,BRIGHT,STAY_MS,JUMP_IMG]" CSV 字符串;
 * ctx 是原始整行, 仅用于列位校验报错定位。 */
static void parse_common_tail_fields(nfc_action_t *a, const char *payload, const char *ctx)
{
    a->audio_file = NULL;
    a->jump_img   = NULL;
    a->brightness = -1;
    a->stay_ms    = -1;

    char tmp[256];
    strncpy(tmp, payload, sizeof(tmp) - 1);
    tmp[sizeof(tmp) - 1] = '\0';
    char *fields[NFC_MAP_MAX_FIELDS] = {0};
    int nf = split_csv(tmp, fields);
    if (nf < 5) return;
    for (int i = 0; i < nf; i++) str_trim(fields[i]);

    /* tail 的 fields[0] 是整行的第 2 列(UID 之后) */
    validate_columns(ctx, fields, nf, 1, 2, 3, 4, 5, 2);

    a->image      = str_dup(fields[0]);
    a->sound      = parse_bool(fields[1]);
    a->screen     = parse_screen(fields[2]);
    a->video      = parse_bool(fields[3]);
    a->video_file = str_dup(fields[4]);
    /* tail 列位: 0=IMG 1=SOUND 2=SCREEN 3=VIDEO 4=VF 5=AUDIO 6=BRIGHT 7=STAY 8=JUMP */
    if (nf >= 9) {
        a->audio_file = (fields[5][0]) ? str_dup(fields[5]) : NULL;
        a->brightness = parse_int_def(fields[6], -1);
        a->stay_ms    = parse_int_def(fields[7], -1);
        a->jump_img   = (fields[8][0]) ? str_dup(fields[8]) : NULL;
    } else if (nf >= 8) {
        a->audio_file = (fields[5][0]) ? str_dup(fields[5]) : NULL;
        a->brightness = parse_int_def(fields[6], -1);
        a->stay_ms    = parse_int_def(fields[7], -1);
    } else if (nf >= 7) {
        a->audio_file = (fields[5][0]) ? str_dup(fields[5]) : NULL;
        a->brightness = parse_int_def(fields[6], -1);
    } else if (nf >= 6) {
        a->audio_file = (fields[5][0]) ? str_dup(fields[5]) : NULL;
    }
}

static esp_err_t parse_map_file(void)
{
    s_last_parsed = -1;   /* C4: 失败路径统一为 -1, 成功时再写入实际条数 */
    /* P1-13: 读映射文件必须持 fatfs_lock(与图传/解码/热插拔并发保护)。
     * 本函数在持锁期间只做 fgets 与纯内存解析, 不调 LVGL、不碰 NVS;
     * 解析结果先在局部 list 里攒好, 文件关闭并释放 fatfs 锁后才在 action 锁内换表,
     * 保持"fatfs → action"的锁顺序。 */
    if (!fatfs_lock_timeout(NFC_FATFS_LOCK_TIMEOUT_MS)) {
        ESP_LOGW(TAG, "读取 %s 前获取 fatfs 锁超时(%dms), 本次沿用当前规则表",
                 NFC_MAP_PATH, NFC_FATFS_LOCK_TIMEOUT_MS);
        return ESP_ERR_TIMEOUT;
    }
    FILE *f = fopen(NFC_MAP_PATH, "r");
    if (!f) {
        fatfs_unlock();
        ESP_LOGW(TAG, "无法打开映射文件 %s (SD 卡可能未挂载/文件不存在), 回落到内置默认动作",
                 NFC_MAP_PATH);
        return ESP_FAIL;
    }

    nfc_action_t *list = NULL;
    int cap = 0, cnt = 0;
    bool oom = false;   /* P2-17: 扩容失败即中止解析 */
    char line[512]; /* 允许 CHAIN 长步骤字符串 */

    while (fgets(line, sizeof(line), f)) {
        size_t L = strlen(line);
        while (L > 0 && (line[L - 1] == '\n' || line[L - 1] == '\r')) {
            line[--L] = '\0';
        }
        if (line[0] == '\0' || line[0] == '#') continue;

        /* 判断规则类型 */
        rule_type_t rtype = RULE_NORMAL;
        char *payload = line;

        if (strncmp(line, "COUNT:", 6) == 0) {
            rtype = RULE_COUNT;
            payload = line + 6;
        } else if (strncmp(line, "COMBO:", 6) == 0) {
            rtype = RULE_COMBO;
            payload = line + 6;
        } else if (strncmp(line, "CAROUSEL:", 9) == 0) {
            rtype = RULE_CAROUSEL;
            payload = line + 9;
        } else if (strncmp(line, "RANDOM:", 7) == 0) {
            rtype = RULE_RANDOM;
            payload = line + 7;
        } else if (strncmp(line, "WHEN:", 5) == 0) {
            rtype = RULE_WHEN;
            payload = line + 5;
        } else if (strncmp(line, "CHAIN:", 6) == 0) {
            rtype = RULE_CHAIN;
            payload = line + 6;
        }

        nfc_action_t a;
        memset(&a, 0, sizeof(a));
        a.type = rtype;
        a.brightness = -1;
        a.stay_ms    = -1;

        if (rtype == RULE_COUNT) {
            char *comma = strchr(payload, ',');
            if (!comma) continue;
            *comma = '\0';
            char *colon = strrchr(payload, ':');
            if (!colon) { *comma = ','; continue; }
            *colon = '\0';
            a.uid_hex = str_dup(payload);
            if (a.uid_hex) str_toupper((char *)a.uid_hex);
            a.count_target = atoi(colon + 1);
            if (a.count_target <= 0) {
                /* COUNT:UID:0 / 非数字 → 每次刷卡都触发, 视为坏行丢弃 */
                ESP_LOGW(TAG, "COUNT 规则目标次数非法, 丢弃该行");
                if (a.uid_hex) free((void *)a.uid_hex);
                continue;
            }
            *colon = ':';
            char *tail = comma + 1;
            *comma = ',';
            parse_common_tail_fields(&a, tail, line);
        } else if (rtype == RULE_COMBO) {
            char *comma = strchr(payload, ',');
            if (!comma) continue;
            *comma = '\0';
            char *plus = strchr(payload, '+');
            if (!plus) { *comma = ','; continue; }
            *plus = '\0';
            a.uid_hex = str_dup(payload);
            a.uid_hex2 = str_dup(plus + 1);
            if (a.uid_hex) str_toupper((char *)a.uid_hex);
            if (a.uid_hex2) str_toupper((char *)a.uid_hex2);
            *plus = '+';
            char *tail = comma + 1;
            *comma = ',';
            parse_common_tail_fields(&a, tail, line);
        } else if (rtype == RULE_CAROUSEL || rtype == RULE_RANDOM) {
            /* 第一字段 UID, 第二字段 "img1|img2|...", 剩余字段走 parse_common_tail_fields */
            char *comma1 = strchr(payload, ',');
            if (!comma1) continue;
            *comma1 = '\0';
            a.uid_hex = str_dup(payload);
            if (a.uid_hex) str_toupper((char *)a.uid_hex);
            char *rest = comma1 + 1;
            *comma1 = ',';
            char *comma2 = strchr(rest, ',');
            char pipebuf[SNAPSHOT_CAROUSEL_LEN];   /* P2-34: 与快照/保存统一 512 */
            if (comma2) {
                size_t pplen = (size_t)(comma2 - rest);
                if (pplen >= sizeof(pipebuf)) pplen = sizeof(pipebuf) - 1;
                memcpy(pipebuf, rest, pplen);
                pipebuf[pplen] = '\0';
                a.carousel_images = str_dup(pipebuf);
                a.image = NULL;
                a.sound = true;
                a.screen = SCR_HOME;
                a.video = false;
                /* 剩余 tail 是 "SOUND,SCREEN,VIDEO,VF,...", 比公共尾少一个 IMG 列;
                 * 补空前缀对齐 parse_common_tail_fields 的 fields[0]=IMG,
                 * 否则 SOUND 值会被当成图片名、后续列全部左移一位 */
                char tailbuf[512];
                snprintf(tailbuf, sizeof(tailbuf), ",%s", comma2 + 1);
                parse_common_tail_fields(&a, tailbuf, line);
            } else {
                a.carousel_images = str_dup(rest);
                a.sound = true;
                a.screen = SCR_HOME;
                a.video = false;
            }
        } else if (rtype == RULE_WHEN) {
            /* WHEN:UID,HH1-HH2,IMG_DAY,IMG_NIGHT,SOUND,SCREEN,VIDEO,VF[,AUDIO,BRIGHT,STAY_MS,JUMP_IMG] */
            char *comma1 = strchr(payload, ',');
            if (!comma1) continue;
            *comma1 = '\0';
            a.uid_hex = str_dup(payload);
            if (a.uid_hex) str_toupper((char *)a.uid_hex);
            char *rest = comma1 + 1;
            *comma1 = ',';
            /* 第二字段 "HH1-HH2" */
            char *comma2 = strchr(rest, ',');
            if (!comma2) {
                if (a.uid_hex) free((void *)a.uid_hex);
                continue;
            }
            *comma2 = '\0';
            int h1 = -1, h2 = -1;
            if (sscanf(rest, "%d-%d", &h1, &h2) == 2 && h1 >= 0 && h1 < 24 && h2 >= 0 && h2 < 24) {
                a.when_hh1 = h1;
                a.when_hh2 = h2;
            } else {
                a.when_hh1 = -1;
                a.when_hh2 = -1;
            }
            char *rest2 = comma2 + 1;
            *comma2 = ',';
            /* 第三字段 IMG_DAY, 第四字段 IMG_NIGHT 要先 parse, 再用 NIGHT 覆盖 day 版的公共 tail
             * (day/nigh 各字段相同, 只是 IMG 选不同)
             * → 简化: image = day, img_night = night, sound/screen/video/video_file/扩展 都共用同一套 */
            char tmp[384];
            strncpy(tmp, rest2, sizeof(tmp) - 1);
            tmp[sizeof(tmp) - 1] = '\0';
            char *fields[NFC_MAP_MAX_FIELDS] = {0};
            int nf = split_csv(tmp, fields);
            if (nf < 6) { /* day,night,sound,screen,video,vf(VF 可空但逗号要保留) */
                if (a.uid_hex) free((void *)a.uid_hex);
                continue;
            }
            for (int i = 0; i < nf; i++) str_trim(fields[i]);
            /* WHEN 列位: 0DAY 1NIGHT 2SOUND 3SCREEN 4VIDEO 5VF 6AUDIO */
            validate_columns(line, fields, nf, 2, 3, 4, 5, 6, 3);
            a.image     = str_dup(fields[0]);     /* day img */
            a.img_night = str_dup(fields[1]);     /* night img (即使 NDEF fallback 也不会再解析) */
            a.sound      = parse_bool(fields[2]);
            a.screen     = parse_screen(fields[3]);
            a.video      = parse_bool(fields[4]);
            a.video_file = str_dup(fields[5]);
            /* WHEN tail 列位: 0DAY 1NIGHT 2SOUND 3SCREEN 4VIDEO 5VF 6AUDIO 7BRIGHT 8STAY 9JUMP */
            if (nf >= 10) {
                a.audio_file = (fields[6][0]) ? str_dup(fields[6]) : NULL;
                a.brightness = parse_int_def(fields[7], -1);
                a.stay_ms    = parse_int_def(fields[8], -1);
                a.jump_img   = (fields[9][0]) ? str_dup(fields[9]) : NULL;
            } else if (nf >= 9) {
                a.audio_file = (fields[6][0]) ? str_dup(fields[6]) : NULL;
                a.brightness = parse_int_def(fields[7], -1);
                a.stay_ms    = parse_int_def(fields[8], -1);
            } else if (nf >= 8) {
                a.audio_file = (fields[6][0]) ? str_dup(fields[6]) : NULL;
                a.brightness = parse_int_def(fields[7], -1);
            } else if (nf >= 7) {
                a.audio_file = (fields[6][0]) ? str_dup(fields[6]) : NULL;
            }
        } else if (rtype == RULE_CHAIN) {
            /* CHAIN:UID,seq_string (seq 本身以 ';' 分隔步骤, 内部禁止 ',') */
            char *comma = strchr(payload, ',');
            if (!comma) continue;
            *comma = '\0';
            a.uid_hex = str_dup(payload);
            if (a.uid_hex) str_toupper((char *)a.uid_hex);
            char *seq = comma + 1;
            *comma = ',';
            a.chain_seq = str_dup(seq);
            /* 其他字段留 NULL/-1, 由 CHAIN 解释器执行步骤时再用到 (执行时不需 common_tail) */
        } else {
            /* RULE_NORMAL: UID 是第一字段, 剩余直接走 common 6+4 */
            char tmp[384];
            strncpy(tmp, payload, sizeof(tmp) - 1);
            tmp[sizeof(tmp) - 1] = '\0';
            char *fields[NFC_MAP_MAX_FIELDS] = {0};
            int nf = split_csv(tmp, fields);
            if (nf < 5) {
                ESP_LOGW(TAG, "跳过非法行(字段不足): %s", line);
                continue;
            }
            for (int i = 0; i < nf; i++) str_trim(fields[i]);
            /* NORMAL 列位: 0UID 1IMG 2SOUND 3SCREEN 4VIDEO 5VF 6AUDIO */
            validate_columns(line, fields, nf, 2, 3, 4, 5, 6, 1);
            if (fields[0][0] != '\0') {
                str_toupper(fields[0]);
                a.uid_hex = str_dup(fields[0]);
            }
            a.image      = str_dup(fields[1]);
            a.sound      = parse_bool(fields[2]);
            a.screen     = parse_screen(fields[3]);
            a.video      = parse_bool(fields[4]);
            a.video_file = str_dup(fields[5]);
            if (nf >= 10) {
                a.audio_file = (fields[6][0]) ? str_dup(fields[6]) : NULL;
                a.brightness = parse_int_def(fields[7], -1);
                a.stay_ms    = parse_int_def(fields[8], -1);
                a.jump_img   = (fields[9][0]) ? str_dup(fields[9]) : NULL;
            } else if (nf >= 9) {
                a.audio_file = (fields[6][0]) ? str_dup(fields[6]) : NULL;
                a.brightness = parse_int_def(fields[7], -1);
                a.stay_ms    = parse_int_def(fields[8], -1);
            } else if (nf >= 8) {
                a.audio_file = (fields[6][0]) ? str_dup(fields[6]) : NULL;
                a.brightness = parse_int_def(fields[7], -1);
            } else if (nf >= 7) {
                a.audio_file = (fields[6][0]) ? str_dup(fields[6]) : NULL;
            }
        }

        if (!add_action(&list, &cnt, &cap, &a)) {
            /* P2-17: 本条规则的字符串已 str_dup 但未入库, 必须就地释放 */
            release_rule_strings(&a);
            oom = true;
            break;
        }
    }
    int read_err = ferror(f);
    fclose(f);
    fatfs_unlock();

    if (oom) {
        /* P2-17: 已解析部分整批作废, 保持内存中现有规则不变, 避免"半份映射表" */
        for (int i = 0; i < cnt; i++) release_rule_strings(&list[i]);
        free(list);
        ESP_LOGE(TAG, "解析 %s 时内存不足, 本次保持原有规则不变", NFC_MAP_PATH);
        return ESP_ERR_NO_MEM;
    }
    if (read_err) {
        ESP_LOGW(TAG, "读取映射文件 %s 过程中发生 I/O 错误(errno=%d), 已解析 %d 条",
                 NFC_MAP_PATH, errno, cnt);
    }

    if (cnt == 0) {
        ESP_LOGW(TAG, "%s 无有效规则, 回落到内置默认动作", NFC_MAP_PATH);
        if (list) free(list);
        s_last_parsed = 0;
        /* load_from_default 内部持 action 锁; 此处已释放 fatfs 锁且不持 action 锁 */
        load_from_default();
        return ESP_OK;
    }

    action_lock();
    free_actions();
    s_actions = list;
    s_nactions = cnt;
    s_last_parsed = cnt;
    s_heap = true;
    action_unlock();
    ESP_LOGI(TAG, "已从 %s 加载 %d 条卡片动作", NFC_MAP_PATH, cnt);
    return ESP_OK;
}

/* ---------------- 动作执行 ---------------- */

static void load_home_cb(void *arg)
{
    (void)arg;
    lv_scr_load(guider_ui.image);
}

static void nfc_play_video(const nfc_action_t *a)
{
    /* 视频走裸 LCD blit(绕过 LVGL), 而 GIF 壁纸靠 LVGL 定时器持续刷新,
     * 两者同时存在会互相覆盖成闪烁。播放视频前先收掉动态壁纸。 */
    gif_wallpaper_stop();
    if (a && a->video_file) {
        char path[96];
        snprintf(path, sizeof(path), IMG_BASE_PATH "/%s", a->video_file);
        ESP_LOGI(TAG, "播放指定视频: %s", path);
        esp_err_t verr = video_play_file(path);
        if (verr != ESP_OK) {
            ESP_LOGW(TAG, "视频启动失败(%s): %s", esp_err_to_name(verr), path);
        }
    } else {
        ESP_LOGI(TAG, "VIDEO=1 但未配置 VF 文件名, 播放 SD 卡中的演示视频");
        video_play_demo();
    }
}

static void nfc_toast_cb(void *p)
{
    ui_toast((const char *)p);
    /* 所有调用点统一使用 strdup 分配, 避免与字面量混淆 */
    free(p);
}

/* P2-35: ui_async_call 拿不到 LVGL 锁时返回 false, 且 arg 所有权仍在调用方。
 * 旧调用点全部直接 ui_async_call(nfc_toast_cb, strdup(...)), 失败即泄漏;
 * 统一走这个包装, 失败时立刻释放。 */
static void nfc_toast_async(const char *text)
{
    if (text == NULL) return;
    char *p = strdup(text);
    if (p == NULL) return;
    if (!ui_async_call(nfc_toast_cb, p)) free(p);
}

/* ---------------- NVS 落盘转发（内部 RAM 栈） ----------------
 * nfc_card 任务因内部 RAM 不足实际运行在 PSRAM 栈上；动作里的
 * nvs_change_img()/backlight_set_percent() 内部会 nvs_commit，flash 写期间缓存被
 * 关闭，PSRAM 栈会命中 assert(esp_task_stack_is_sane_cache_disabled()) 重启。
 * 因此把落盘请求投递给内部 RAM 栈的小任务，nfc_card 任务自身不再碰内部 flash。 */
typedef enum {
    NFC_PERSIST_IMG = 0,
    NFC_PERSIST_BRIGHT,
} nfc_persist_op_t;

typedef struct {
    uint8_t op;
    uint8_t pct;
    char name[64];
} nfc_persist_req_t;

static QueueHandle_t s_persist_q = NULL;

static void nfc_persist_task(void *arg)
{
    (void)arg;
    nfc_persist_req_t req;
    while (xQueueReceive(s_persist_q, &req, portMAX_DELAY) == pdTRUE) {
        if (req.op == NFC_PERSIST_IMG) {
            esp_err_t r = nvs_change_img(req.name);
            if (r == ESP_OK) {
                app_img_change();
            } else {
                ESP_LOGW(TAG, "壁纸落盘失败(%s): %s", esp_err_to_name(r), req.name);
            }
        } else if (req.op == NFC_PERSIST_BRIGHT) {
            backlight_set_percent(req.pct);
        }
    }
}

static void nfc_persist_init(void)
{
    s_persist_q = xQueueCreate(4, sizeof(nfc_persist_req_t));
    if (s_persist_q == NULL) {
        ESP_LOGE(TAG, "落盘队列创建失败, 动作将直接写 flash(存在 PSRAM 栈重启风险)");
        return;
    }
    if (xTaskCreate(nfc_persist_task, "nfc_persist", 3072, NULL, 3, NULL) != pdPASS) {
        ESP_LOGE(TAG, "落盘任务创建失败, 动作将直接写 flash(存在 PSRAM 栈重启风险)");
        vQueueDelete(s_persist_q);
        s_persist_q = NULL;
        return;
    }
    ESP_LOGI(TAG, "NVS 落盘任务就绪(内部 RAM 栈 3KB), nfc_card 任务不再直接写 flash");
}

/* 非阻塞投递; 队列未就绪时保持旧的直接调用行为 */
static void nfc_persist_img(const char *name)
{
    if (name == NULL || name[0] == '\0') return;
    if (s_persist_q == NULL) {
        if (nvs_change_img((char *)name) == ESP_OK) app_img_change();
        return;
    }
    nfc_persist_req_t req = { .op = NFC_PERSIST_IMG, .pct = 0 };
    strncpy(req.name, name, sizeof(req.name) - 1);
    req.name[sizeof(req.name) - 1] = '\0';
    if (xQueueSend(s_persist_q, &req, 0) != pdTRUE) {
        ESP_LOGW(TAG, "落盘队列满, 丢弃壁纸持久化: %s", name);
    }
}

static void nfc_persist_bright(int pct)
{
    if (pct < 0 || pct > 100) return;
    if (s_persist_q == NULL) {
        backlight_set_percent((uint8_t)pct);
        return;
    }
    nfc_persist_req_t req = { .op = NFC_PERSIST_BRIGHT, .pct = (uint8_t)pct };
    if (xQueueSend(s_persist_q, &req, 0) != pdTRUE) {
        ESP_LOGW(TAG, "落盘队列满, 丢弃亮度持久化: %d", pct);
    }
}

/* ============================================================
 * 公共: 快照 + 基本动作执行 + 轮播执行
 * ============================================================ */

static void snap_strcpy(char *dst, size_t dst_len, const char *src)
{
    if (!dst || dst_len == 0) return;
    dst[0] = '\0';
    if (!src || src[0] == '\0') return;
    strncpy(dst, src, dst_len - 1);
    dst[dst_len - 1] = '\0';
}

static void action_snapshot(action_snapshot_t *dst, const nfc_action_t *src)
{
    memset(dst, 0, sizeof(*dst));
    dst->act = *src;

    snap_strcpy(dst->uid_buf,        sizeof(dst->uid_buf),        src->uid_hex);
    snap_strcpy(dst->uid2_buf,       sizeof(dst->uid2_buf),       src->uid_hex2);
    snap_strcpy(dst->img_buf,        sizeof(dst->img_buf),        src->image);
    snap_strcpy(dst->carousel_buf,   sizeof(dst->carousel_buf),   src->carousel_images);
    snap_strcpy(dst->video_buf,      sizeof(dst->video_buf),      src->video_file);
    snap_strcpy(dst->audio_buf,      sizeof(dst->audio_buf),      src->audio_file);
    snap_strcpy(dst->jump_buf,       sizeof(dst->jump_buf),       src->jump_img);
    snap_strcpy(dst->night_buf,      sizeof(dst->night_buf),      src->img_night);
    snap_strcpy(dst->chain_buf,      sizeof(dst->chain_buf),      src->chain_seq);

    dst->act.uid_hex         = (dst->uid_buf[0])        ? dst->uid_buf        : NULL;
    dst->act.uid_hex2        = (dst->uid2_buf[0])       ? dst->uid2_buf       : NULL;
    dst->act.image           = (dst->img_buf[0])        ? dst->img_buf        : NULL;
    dst->act.carousel_images = (dst->carousel_buf[0])   ? dst->carousel_buf   : NULL;
    dst->act.video_file      = (dst->video_buf[0])      ? dst->video_buf      : NULL;
    dst->act.audio_file      = (dst->audio_buf[0])      ? dst->audio_buf      : NULL;
    dst->act.jump_img        = (dst->jump_buf[0])       ? dst->jump_buf       : NULL;
    dst->act.img_night       = (dst->night_buf[0])      ? dst->night_buf      : NULL;
    dst->act.chain_seq       = (dst->chain_buf[0])      ? dst->chain_buf      : NULL;
}

static void execute_action(const nfc_action_t *a)
{
    if (!a) return;
    /* 刷卡动作规则摘要: 一眼看出这条规则到底配没配声音、引用哪个文件。
     * 排查"刷卡无声"时, 只要看这一行 + 下面的"刷卡音频:"三行即可定位。 */
    ESP_LOGI(TAG, "刷卡动作: IMG=%s SOUND=%d AUDIO=%s VIDEO=%d SCREEN=%d BRIGHT=%d",
             a->image ? a->image : "(空)",
             a->sound,
             (a->audio_file && a->audio_file[0]) ? a->audio_file : "(空)",
             a->video, a->screen, a->brightness);
    /* 1. 亮度 (先改, 后面的 UI 可见度更好) */
    if (a->brightness >= 0 && a->brightness <= 100) {
        nfc_persist_bright(a->brightness);
    }
    /* 2. 图片 (image 非空就换图; video 优先于 image; .gif 走动态壁纸)
     *    GIF 分支刻意不写 NVS: 壁纸名是给 JPEG 解码器用的, 若把 "xxx.gif" 存进去,
     *    下次上电 app_img_change() 会拿它去 DecodeImg() 解码失败——所以 GIF 只作为
     *    本次上电的临时动态壁纸, 重启后回到 JPEG 壁纸。 */
    if (a->video) {
        nfc_play_video(a);
    } else if (a->image && a->image[0]) {
        if (gif_wallpaper_is_gif_name(a->image)) {
            char gpath[96];
            snprintf(gpath, sizeof(gpath), IMG_BASE_PATH "/%s", a->image);
            if (gif_wallpaper_show(gpath) != ESP_OK) {
                /* 加载失败(缺文件/过大/非法 GIF)时保持原壁纸, 不要留黑屏 */
                ESP_LOGW(TAG, "GIF 动态壁纸显示失败: %s", gpath);
            }
        } else {
            gif_wallpaper_stop();   /* 切回 JPEG 壁纸前先收掉可能存在的动态壁纸 */
            nfc_persist_img(a->image);
        }
    }
    /* 3. 音效: 指定 audio_file 时播放 SD 卡音频(支持 WAV/MP3, 扩展名容错);
     *    入队即返回, 实际解码/播放在专用音频任务进行, 失败回退提示音也在那里处理。 */
    if (a->audio_file && a->audio_file[0]) {
        char apath[96];
        snprintf(apath, sizeof(apath), IMG_BASE_PATH "/%s", a->audio_file);
        ESP_LOGI(TAG, "刷卡音频: 入队 SD 卡文件 %s", apath);
        audio_play_file(apath);
    } else if (a->sound) {
        ESP_LOGI(TAG, "刷卡音频: 默认提示音");
        audio_play_beep(880, 150, 70);
    } else {
        ESP_LOGW(TAG, "刷卡音频: 规则未配置 AUDIO 且 SOUND=0, 本次无声(属预期)。"
                 "若本意是播放文件, 请确认文件名在第7列 AUDIO(第5列 VIDEO 只填 0/1, 第6列 VF 留空)");
    }
    /* 4. 跳屏 */
    switch (a->screen) {
        case SCR_HOME:    ui_async_call(load_home_cb, NULL); break;
        case SCR_GALLERY: app_gallery_open();               break;
        default:                                             break;
    }
}

static void execute_carousel(const nfc_action_t *a, const char *hex)
{
    if (!a || !a->carousel_images) return;
    /* P2-34: 快照上游上限已统一到 512; 本地拷贝必须同宽, 否则超过 255 的
     * 后续图片会被静默丢弃(表现为轮播只在前几张之间切换)。 */
    char buf[SNAPSHOT_CAROUSEL_LEN + 1];
    strncpy(buf, a->carousel_images, SNAPSHOT_CAROUSEL_LEN);
    buf[SNAPSHOT_CAROUSEL_LEN] = '\0';
    char *parts[32];
    int n = split_pipe(buf, parts, 32);
    if (n == 0) return;
    int idx = get_carousel_index(hex);
    if (idx < 0 || idx >= n) idx = 0;
    inc_carousel_index(hex, n);
    nfc_action_t tmp = *a;
    tmp.image = parts[idx];
    tmp.carousel_images = NULL;
    execute_action(&tmp);
}

/* ============================================================
 * N2 执行器: RANDOM(随机) / WHEN(时段) / CHAIN(动作链)
 * ============================================================ */

static int now_hour(void)
{
    time_t t = time(NULL);
    struct tm tm_buf;
    if (localtime_r(&t, &tm_buf) == NULL) return -1;
    return tm_buf.tm_hour;
}

/* 随机选一张图/动作: 复用轮播拆分逻辑, 但 index = rand()%n */
static void execute_random(const nfc_action_t *a, const char *hex)
{
    (void)hex;
    if (!a || !a->carousel_images) return;
    char buf[SNAPSHOT_CAROUSEL_LEN + 1];   /* P2-34: 同 CAROUSEL, 不再 255 截断 */
    strncpy(buf, a->carousel_images, SNAPSHOT_CAROUSEL_LEN);
    buf[SNAPSHOT_CAROUSEL_LEN] = '\0';
    char *parts[32];
    int nparts = split_pipe(buf, parts, 32);
    if (nparts == 0) return;
    int idx = (int)(rand() % nparts);
    if (idx < 0) idx = 0;
    nfc_action_t tmp = *a;
    tmp.image = parts[idx];
    tmp.carousel_images = NULL;
    execute_action(&tmp);
}

/* WHEN: 当前小时处于 [hh1, hh2) → img=day 否则 img=night (若越界/非法→回退 day) */
static void execute_when(const nfc_action_t *a)
{
    if (!a) return;
    int h = now_hour();
    bool in_day = false;
    if (h >= 0 && a->when_hh1 >= 0 && a->when_hh2 >= 0) {
        if (a->when_hh1 < a->when_hh2) {
            in_day = (h >= a->when_hh1 && h < a->when_hh2);
        } else { /* 跨零点, 如 22-6: 22<=h 或 h<6 都算 night 外 (= day? 反过来) */
            /* 允许区间跨零点: "WHEN:uid,22-6,..." 指 22~次日6点, 一般是夜间范围,
             * 这里把落在区间内当作"夜间 img_night", 其余时间是白天 image。
             * 用户语义: 区间是"白天窗" 默认, 如果是 22-6 这种反向, 把 in_day 取反即可。
             * 简化: 统一 in_range = 在区间内; 白天区间(h1<h2): image = in_range ? day : night;
             * 夜间区间(h1>h2): image = in_range ? night : day (反向)。 */
            bool in_range = (h >= a->when_hh1 || h < a->when_hh2);
            nfc_action_t tmp = *a;
            tmp.image = in_range ? (a->img_night ? a->img_night : a->image) : a->image;
            tmp.img_night = NULL;
            execute_action(&tmp);
            return;
        }
    }
    nfc_action_t tmp = *a;
    tmp.image = in_day ? a->image : (a->img_night && a->img_night[0] ? a->img_night : a->image);
    tmp.img_night = NULL;
    execute_action(&tmp);
}

/* CHAIN 步骤: ";" 分隔, 支持的 op:
 *   img=<file>   切换图片
 *   delay=<ms>   等待若干毫秒 (累计到时间轴, 不单独占一步)
 *   video=<file> 播放视频
 *   beep=<freq>x<duration_ms> 如 beep=440x120
 *   bright=<pct> 亮度 0-100
 *   screen=HOME|GALLERY  跳屏
 *   toast=<txt>  吐司提示 (无空格, 用 _ 代替空格)
 * P1-03: 改为"解析步骤表 -> 单个 worker 执行器串行执行", 不再使用 esp_timer 回调。 */
typedef struct {
    char  op[12];
    char  arg[128];
    int   fire_at_ms;   /* 相对刷卡时刻的触发延迟 ms */
} chain_step_t;

/* 一次 CHAIN 执行的完整状态(堆分配, 柔性数组按实际步骤数) */
typedef struct {
    TickType_t start_tick;   /* 刷卡触发的 tick, 用于换算每步绝对触发时刻 */
    uint32_t   epoch;        /* 创建时的链代数, 与 s_chain_epoch 不符即视为已取消 */
    int        n;            /* 实际步骤数 */
    chain_step_t steps[];
} chain_run_t;

static void chain_cancel_pending(const char *why);

/* ---- 取消当前刷卡动作 ----
 * 第二十一节起: 卡离场不再调用本函数(媒体自然播完, 壁纸保持)。
 * 只有三类显式取消点会走到这里:
 *   1) 再次刷卡触发新动作 (nfc_card_handler 开头)
 *   2) 用户手动切换/停止壁纸 (相册应用、首页滑动、停止动态壁纸、APP 换图)
 *   3) 关机/进入睡眠 (power_enter_deep_sleep 内的停播放步骤)
 * 三路并行收尾, 顺序按"先停显示、再停声音"排列:
 *   - 视频: 裸 blit 链路(lcd_blit_rgb565), 由 video_play_stop() 置中止标志
 *   - GIF : LVGL 对象, gif_wallpaper_stop() 内部持锁删除并恢复 image_img_1
 *   - 音频: audio_stop() 置 s_tx_abort 并立刻拉低功放 CTRL(不等下一片检查点)
 * 均为幂等: 未播放时调用是安全的空操作。 */
void nfc_action_cancel_current(void)
{
    /* P1-03: 先作废所有尚未触发的 CHAIN 步骤, 再停当前媒体。
     * 原实现里 cancel 步骤之后已排队的 esp_timer 仍会逐个触发; 现在执行器
     * 会在当前步骤结束后检查 epoch 并退出。 */
    chain_cancel_pending("cancel_current");
    ESP_LOGI(TAG, "取消当前刷卡动作: 停止视频 / GIF 动态壁纸 / 音频");
    if (video_play_stop() != ESP_OK) {
        /* 只提示, 不改 CHAIN 的时间轴语义(P1-03) */
        ESP_LOGW(TAG, "视频停止超时: 任务未在 1s 内退出, 继续执行取消流程");
    }
    gif_wallpaper_stop();
    audio_stop();
}

void nfc_action_cancel_for_next_rule(void)
{
    chain_cancel_pending("next-rule");
    ESP_LOGI(TAG, "新动作接管: 停止视频 / 音频 (GIF 展示层保留, 交给下一条动作复用或拆除)");
    if (video_play_stop() != ESP_OK) {
        ESP_LOGW(TAG, "视频停止超时: 任务未在 1s 内退出, 继续执行后续动作");
    }
    audio_stop();
}

/* 动作执行体: 只在 pages worker 中运行, 不持 s_chain_state_mutex。
 * 入参保持非 const: nvs_change_img() 的参数类型不是 const char*, 原回调也传非 const。 */
static void chain_step_run(chain_step_t *st)
{
    if (!st) return;
    if (strcasecmp(st->op, "img") == 0 && st->arg[0]) {
        if (gif_wallpaper_is_gif_name(st->arg)) {
            char path[160];
            snprintf(path, sizeof(path), IMG_BASE_PATH "/%.80s", st->arg);
            gif_wallpaper_show(path);
        } else {
            gif_wallpaper_stop();
            nfc_persist_img(st->arg);
        }
    } else if (strcasecmp(st->op, "gif") == 0 && st->arg[0]) {
        char path[160];
        snprintf(path, sizeof(path), IMG_BASE_PATH "/%.80s", st->arg);
        gif_wallpaper_show(path);
    } else if (strcasecmp(st->op, "gifstop") == 0) {
        gif_wallpaper_stop();
    } else if (strcasecmp(st->op, "cancel") == 0 ||
               strcasecmp(st->op, "stop") == 0) {
        /* 中途取消: 一步掐掉视频 / GIF / 音频, 常用于 CHAIN 末尾
         * 或配合 WHEN 规则做"卡片离开即停止" */
        nfc_action_cancel_current();
    } else if (strcasecmp(st->op, "video") == 0) {
        if (st->arg[0]) {
            char path[160];
            snprintf(path, sizeof(path), IMG_BASE_PATH "/%.80s", st->arg);
            esp_err_t verr = video_play_file(path);
            if (verr != ESP_OK) {
                ESP_LOGW(TAG, "CHAIN 视频启动失败(%s): %s", esp_err_to_name(verr), path);
            }
        } else {
            video_play_demo();
        }
    } else if (strcasecmp(st->op, "beep") == 0) {
        int f = 880, d = 200;
        sscanf(st->arg, "%dx%d", &f, &d);
        audio_play_beep((uint32_t)(f > 0 ? f : 880), (uint32_t)(d > 0 ? d : 200), 70);
    } else if (strcasecmp(st->op, "bright") == 0) {
        int v = atoi(st->arg);
        if (v >= 0 && v <= 100) nfc_persist_bright(v);
    } else if (strcasecmp(st->op, "screen") == 0) {
        if (strcasecmp(st->arg, "GALLERY") == 0) app_gallery_open();
        else ui_async_call(load_home_cb, NULL); /* HOME / 默认 */
    } else if (strcasecmp(st->op, "toast") == 0) {
        char txt[128];
        strncpy(txt, st->arg, sizeof(txt) - 1);
        txt[sizeof(txt) - 1] = '\0';
        for (char *p = txt; *p; p++) if (*p == '_') *p = ' ';
        nfc_toast_async(txt);
    }
}

/* 取消/重载: 递增 epoch 作废所有挂起的链。
 * 正在执行的步骤不会被强制打断(视频/GIF/音频由 nfc_action_cancel_current 停),
 * 执行器在下一步开始前发现代数变化并释放整条链。 */
static void chain_cancel_pending(const char *why)
{
    if (s_chain_state_mutex == NULL) return;
    xSemaphoreTake(s_chain_state_mutex, portMAX_DELAY);
    s_chain_epoch++;
    uint32_t e = s_chain_epoch;
    xSemaphoreGive(s_chain_state_mutex);
    ESP_LOGI(TAG, "CHAIN: %s, 作废挂起步骤 (epoch=%lu)",
             why ? why : "cancel", (unsigned long)e);
}

static bool chain_epoch_is(uint32_t epoch)
{
    if (s_chain_state_mutex == NULL) return true;
    xSemaphoreTake(s_chain_state_mutex, portMAX_DELAY);
    bool ok = (epoch == s_chain_epoch);
    xSemaphoreGive(s_chain_state_mutex);
    return ok;
}

static uint32_t chain_epoch_get(void)
{
    if (s_chain_state_mutex == NULL) return 0;
    xSemaphoreTake(s_chain_state_mutex, portMAX_DELAY);
    uint32_t e = s_chain_epoch;
    xSemaphoreGive(s_chain_state_mutex);
    return e;
}

/* 可取消等待: 每 50ms 检查一次 epoch, 取消后立即返回 false (不阻塞 worker 退出)。
 * deadline 用 TickType_t 差值比较, 可正确处理 tick 回绕(链时长 << 2^31 tick)。 */
static bool chain_wait_until(uint32_t epoch, TickType_t deadline)
{
    while (chain_epoch_is(epoch)) {
        int32_t remain = (int32_t)(deadline - xTaskGetTickCount());
        if (remain <= 0) return true;
        vTaskDelay(remain > pdMS_TO_TICKS(50) ? pdMS_TO_TICKS(50) : (TickType_t)remain);
    }
    return false;
}

/* CHAIN 执行器: 在 pages worker 线程按时间轴串行执行全部步骤。
 * 与原 esp_timer 回调的差异:
 *   - 每步的触发时刻仍以刷卡时刻为基准 (delay 仍累计到时间轴),
 *     前一步超时则下一步立即执行, 与原实现一致;
 *   - 不再占用 esp_timer 服务任务, 不会拖住 BLE/其它定时器;
 *   - 取消后不续接剩余步骤。 */
static void chain_run_exec(void *arg)
{
    chain_run_t *run = (chain_run_t *)arg;
    if (!run) return;

    for (int i = 0; i < run->n; i++) {
        chain_step_t *st = &run->steps[i];
        TickType_t deadline = run->start_tick + (TickType_t)pdMS_TO_TICKS(st->fire_at_ms);
        if (!chain_wait_until(run->epoch, deadline)) {
            ESP_LOGI(TAG, "CHAIN: 已取消, 丢弃剩余 %d 步", run->n - i);
            free(run);
            return;
        }
        /* 动作串行化: 保持"同一时刻只有一个 CHAIN 动作在跑"的原语义,
         * 防止两条链并发操作显示/音频。 */
        if (s_chain_exec_mutex) xSemaphoreTake(s_chain_exec_mutex, portMAX_DELAY);
        if (chain_epoch_is(run->epoch)) {
            ESP_LOGI(TAG, "CHAIN 步骤 %d/%d: %s=%s", i + 1, run->n, st->op, st->arg);
            chain_step_run(st);
        }
        if (s_chain_exec_mutex) xSemaphoreGive(s_chain_exec_mutex);
    }
    free(run);
}

/* 统计非 delay 步骤数(不修改原串), 用于一次性分配步骤表 */
static int chain_count_steps(const char *seq)
{
    int n = 0;
    const char *p = seq;
    while (*p) {
        const char *sep = strchr(p, ';');
        const char *end = sep ? sep : p + strlen(p);
        const char *eq = memchr(p, '=', (size_t)(end - p));
        size_t oplen = (size_t)((eq ? eq : end) - p);
        if (oplen > 0 && !(oplen == 5 && strncasecmp(p, "delay", 5) == 0)) {
            n++;
        }
        if (!sep) break;
        p = sep + 1;
    }
    return n;
}

static void schedule_chain(const nfc_action_t *a)
{
    if (!a || !a->chain_seq) return;

    int nsteps = chain_count_steps(a->chain_seq);
    if (nsteps <= 0) {
        ESP_LOGW(TAG, "CHAIN: 序列无有效步骤: %.64s", a->chain_seq);
        return;
    }

    size_t bytes = sizeof(chain_run_t) + (size_t)nsteps * sizeof(chain_step_t);
    chain_run_t *run = (chain_run_t *)calloc(1, bytes);
    if (!run) {
        ESP_LOGE(TAG, "CHAIN: 步骤表分配失败(%d 步, %u B)", nsteps, (unsigned)bytes);
        return;
    }
    run->start_tick = xTaskGetTickCount();
    run->epoch = chain_epoch_get();

    /* 第二遍: 展开步骤并累计 delay 时间轴 */
    char seqbuf[384];
    strncpy(seqbuf, a->chain_seq, sizeof(seqbuf) - 1);
    seqbuf[sizeof(seqbuf) - 1] = '\0';
    int t_acc = 0;
    int idx = 0;
    char *p = seqbuf;
    while (*p && idx < nsteps) {
        char *sep = strchr(p, ';');
        if (sep) *sep = '\0';
        char *eq = strchr(p, '=');
        char op[12] = {0};
        char arg[128] = {0};
        if (eq) {
            *eq = '\0';
            strlcpy(op, p, sizeof(op));
            strlcpy(arg, eq + 1, sizeof(arg));
        } else {
            strlcpy(op, p, sizeof(op));
        }
        if (strcasecmp(op, "delay") == 0) {
            t_acc += atoi(arg);
        } else if (op[0]) {
            chain_step_t *st = &run->steps[idx];
            strlcpy(st->op, op, sizeof(st->op));
            strlcpy(st->arg, arg, sizeof(st->arg));
            /* 负 delay 视为非法: 钳到 0, 避免执行器长期占住 worker 等一个
             * 永远不会到的时刻(原 esp_timer 对负值会下溢成超大延迟) */
            st->fire_at_ms = (t_acc < 0) ? 0 : t_acc;
            idx++;
        }
        if (!sep) break;
        p = sep + 1;
    }
    run->n = idx;
    if (run->n <= 0) {
        free(run);
        return;
    }

    /* 投递失败(队列满)的降级: 整条链丢弃并记录日志, 不影响 NFC 轮询/其它动作 */
    if (!pages_worker_submit(chain_run_exec, run)) {
        ESP_LOGW(TAG, "CHAIN: pages worker 队列已满, 丢弃本次链(%d 步)", run->n);
        free(run);
        return;
    }
    ESP_LOGI(TAG, "CHAIN: 已投递 %d 步到 worker (epoch=%lu)",
             run->n, (unsigned long)run->epoch);
}

/* ============================================================
 * N1: NDEF 内容解析 + 触发 (UID 映射之前执行, 允许两者叠加)
 * ============================================================ */

/* 锁外调用: 尝试读 NDEF, 返回是否读到 NDEF; 副作用(换图/吐司)可由执行部分处理 */
static void try_read_ndef(ndef_result_t *out)
{
    memset(out, 0, sizeof(*out));
    out->summary[0] = '\0';
    ndef_record_t rec;
    uint32_t t0 = esp_log_timestamp();
    esp_err_t r = ndef_read(&rec);
    ESP_LOGI(TAG, "[分段] NDEF 读取: r=%s 耗时 %lu ms",
             esp_err_to_name(r), (unsigned long)(esp_log_timestamp() - t0));
    if (r != ESP_OK) return;
    out->has_ndef = true;
    out->record   = rec;
    /* 解析结果直接打出来: 规则键取自这段文本, 内容错(重复/截断/编码)一眼可见 */
    ESP_LOGI(TAG, "NDEF 内容: type=%d \"%.48s\"", (int)rec.type, rec.text);
    if (rec.type == NDEF_TEXT) {
        strlcpy(out->summary, rec.text, sizeof(out->summary));
    } else if (rec.type == NDEF_URI) {
        strlcpy(out->summary, rec.text, sizeof(out->summary));
    }
}

/* 根据 NDEF 内容执行副作用 (换图 / URL 吐司 / "URL=..." 文本) */
static void apply_ndef_side_effects(const ndef_result_t *nr)
{
    if (!nr || !nr->has_ndef) return;
    if (nr->record.type == NDEF_TEXT) {
        const char *t = nr->record.text;
        if (strncasecmp(t, "IMG=", 4) == 0) {
            nfc_persist_img(t + 4);
            return;
        }
        if (strncasecmp(t, "URL=", 4) == 0) {
            char m[96];
            snprintf(m, sizeof(m), "NDEF: %s", t + 4);
            nfc_toast_async(m);
            return;
        }
        /* C1: ID=<HEX> 是规则键, 只参与匹配, 不弹"卡内容"吐司 */
        if (strncasecmp(t, "ID=", 3) == 0) {
            return;
        }
        /* 其他文本: 吐司首 48 字 */
        char m[96];
        snprintf(m, sizeof(m), "卡内容: %.48s", t);
        nfc_toast_async(m);
    } else if (nr->record.type == NDEF_URI) {
        char m[128];
        snprintf(m, sizeof(m), "NDEF URL: %.110s", nr->record.text);
        nfc_toast_async(m);
    }
}

/* 这批卡出厂 UID 全部相同(克隆卡), 按 UID 无法区分。用户在 APP 里生成唯一 ID
 * 写进卡内 NDEF 文本("ID=E1A2..."), 刷卡时优先用它匹配规则; 没有 ID= 的卡
 * 继续用物理 UID, 旧规则与旧卡完全不受影响。 */
static bool ndef_id_key(const ndef_result_t *nr, char *out, size_t cap)
{
    if (nr == NULL || !nr->has_ndef || nr->record.type != NDEF_TEXT) {
        return false;
    }
    const char *t = nr->record.text;
    if (strncasecmp(t, "ID=", 3) != 0) {
        return false;
    }
    t += 3;
    size_t n = strlen(t);
    while (n > 0 && (t[n - 1] == ' ' || t[n - 1] == '\r' || t[n - 1] == '\n')) {
        n--;   /* 容错 NDEF 文本尾部空白/换行 */
    }
    if (n < 4 || n > NFC_NDEF_ID_MAX || n + 1 > cap) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        char c = t[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
            return false;
        }
        out[i] = (c >= 'a' && c <= 'f') ? (char)(c - 'a' + 'A') : c;
    }
    out[n] = '\0';
    return true;
}

/* ============================================================
 * N1: 停留计时/长贴彩蛋 — 使用 FreeRTOS 软件定时器
 * ============================================================ */

/* 长贴彩蛋: 定时器回调运行在 Tmr Svc 任务(默认 2KB 栈), 无法承载
 * action_snapshot(~900B 局部) + 换图/视频等重活, 故只做轻量判断,
 * 实际执行投递到 PAGES worker 池(8KB 栈)。 */
typedef struct {
    char uid[24];
} stay_job_t;

static void stay_job_exec(void *arg)
{
    stay_job_t *j = (stay_job_t *)arg;
    char uid[24];
    memcpy(uid, j->uid, sizeof(uid));
    free(j);

    /* 查该 UID 对应的 jump_img / video 标记 (持锁找规则, 快照) */
    action_lock();
    action_snapshot_t snap;
    memset(&snap, 0, sizeof(snap));
    bool have = false;
    for (int i = 0; i < s_nactions; i++) {
        if (s_actions[i].uid_hex && strcmp(s_actions[i].uid_hex, uid) == 0) {
            action_snapshot(&snap, &s_actions[i]);
            have = true;
            break;
        }
    }
    action_unlock();

    if (!have) {
        /* 未知卡长贴: 不播提示音(用户要求取消刷卡触发的"滴") */
        return;
    }
    const nfc_action_t *a = &snap.act;
    if (a->jump_img && a->jump_img[0]) {
        nfc_persist_img(a->jump_img);
    } else if (a->video) {
        nfc_play_video(a);
    }
    /* 无 jump_img/视频的规则: 静默结束, 不蜂鸣 */
}

static void stay_timer_cb(TimerHandle_t tmr)
{
    (void)tmr;
    action_lock();
    char uid[24];
    strncpy(uid, s_stay_watch_uid, sizeof(uid) - 1);
    uid[sizeof(uid) - 1] = '\0';
    bool fired = s_stay_long_fired;
    s_stay_long_fired = true;
    action_unlock();
    if (uid[0] == '\0' || fired) return;

    stay_job_t *j = (stay_job_t *)calloc(1, sizeof(*j));
    if (!j) return;
    memcpy(j->uid, uid, sizeof(uid));
    if (!pages_worker_submit(stay_job_exec, j)) {
        free(j);
    }
}

/* 规则动作分发: 真实刷卡与 APP 手动触发(0x1204)共用, 保证动作执行完全一致。 */
static void dispatch_rule(rule_type_t rule, const action_snapshot_t *snap, const char *hex)
{
    switch (rule) {
        case RULE_COMBO:
            execute_action(&snap->act);
            nfc_toast_async("组合触发!");
            break;
        case RULE_COUNT:
            execute_action(&snap->act);
            nfc_toast_async("计数彩蛋触发!");
            break;
        case RULE_CAROUSEL:
            execute_carousel(&snap->act, hex);
            nfc_toast_async("轮播切换");
            break;
        case RULE_RANDOM:
            execute_random(&snap->act, hex);
            nfc_toast_async("随机动作!");
            break;
        case RULE_WHEN:
            execute_when(&snap->act);
            nfc_toast_async("时段规则");
            break;
        case RULE_CHAIN:
            schedule_chain(&snap->act);
            nfc_toast_async("动作链开始");
            break;
        case RULE_NORMAL:
        default:
            execute_action(&snap->act);
            nfc_toast_async("识别到卡片");
            break;
    }
}

/* 单个 UID 段: 4~20 位十六进制。4~20 用于卡内 NDEF "ID=" 生成的伪 UID
 * (APP 手机读卡后经 0x1204 下发); 8/14/20 仍是 4/7/10 字节物理 UID。已转大写 */
static bool exec_uid_seg_ok(const char *s)
{
    size_t n = strlen(s);
    if (n < 4 || n > NFC_NDEF_ID_MAX) return false;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F'))) return false;
    }
    return true;
}

/* 校验 + 查规则(锁内查找, 锁外返回快照)。snap_out 可为 NULL, 只判"有没有"。
 * 注意: 本函数不做任何动作分发, 可在 BLE 回调上下文安全调用(check)。 */
static esp_err_t resolve_uid_rule(const char *uid_hex, action_snapshot_t *snap_out,
                                  rule_type_t *rule_out, char *u1_out, size_t u1_sz,
                                  char *u2_out, size_t u2_sz)
{
    if (uid_hex == NULL || rule_out == NULL || u1_out == NULL || u2_out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    char buf[NFC_EXEC_PAYLOAD_MAX + 1];
    size_t raw = strlen(uid_hex);
    if (raw == 0 || raw > NFC_EXEC_PAYLOAD_MAX) return ESP_ERR_INVALID_ARG;
    memcpy(buf, uid_hex, raw + 1);
    str_trim(buf);
    size_t n = strlen(buf);
    if (n == 0 || n > NFC_EXEC_PAYLOAD_MAX) return ESP_ERR_INVALID_ARG;
    str_toupper(buf);

    /* COMBO: UID1 + UID2 (只允许两个, 顺序与映射文件一致) */
    char *sep = strchr(buf, NFC_EXEC_SEP);
    char *u1 = buf;
    char *u2 = NULL;
    if (sep) {
        *sep = '\0';
        u2 = sep + 1;
        if (u2[0] == '\0' || strchr(u2, NFC_EXEC_SEP)) return ESP_ERR_INVALID_ARG;
    }
    if (!exec_uid_seg_ok(u1) || (u2 != NULL && !exec_uid_seg_ok(u2))) {
        ESP_LOGW(TAG, "APP 手动触发: UID 格式非法 '%s'", uid_hex);
        return ESP_ERR_INVALID_ARG;
    }
    if (strlen(u1) >= u1_sz || (u2 != NULL && strlen(u2) >= u2_sz)) {
        return ESP_ERR_INVALID_ARG;
    }
    strcpy(u1_out, u1);
    if (u2 != NULL) strcpy(u2_out, u2); else u2_out[0] = '\0';

    rule_type_t rule = RULE_NORMAL;
    bool hit = false;

    action_lock();
    if (u2 != NULL) {
        const nfc_action_t *a = find_combo_action(u1, u2);
        if (a) {
            if (snap_out) action_snapshot(snap_out, a);
            rule = RULE_COMBO;
            hit = true;
        }
    } else {
        /* 与刷卡同优先级: COUNT → CAROUSEL → RANDOM → WHEN → CHAIN → NORMAL
         * (COUNT 手动触发不受次数门槛限制; 不回落默认规则, 未命中要明确报错) */
        const nfc_action_t *a = find_count_action(u1);
        if (a) {
            if (snap_out) action_snapshot(snap_out, a);
            rule = RULE_COUNT;
            hit = true;
        }
        if (!hit) {
            a = find_carousel_action(u1);
            if (a) {
                if (snap_out) action_snapshot(snap_out, a);
                rule = RULE_CAROUSEL;
                hit = true;
            }
        }
        if (!hit) {
            for (int i = 0; i < s_nactions && !hit; i++) {
                if (s_actions[i].type == RULE_RANDOM && s_actions[i].uid_hex &&
                    strcmp(s_actions[i].uid_hex, u1) == 0) {
                    if (snap_out) action_snapshot(snap_out, &s_actions[i]);
                    rule = RULE_RANDOM;
                    hit = true;
                }
            }
        }
        if (!hit) {
            for (int i = 0; i < s_nactions && !hit; i++) {
                if (s_actions[i].type == RULE_WHEN && s_actions[i].uid_hex &&
                    strcmp(s_actions[i].uid_hex, u1) == 0) {
                    if (snap_out) action_snapshot(snap_out, &s_actions[i]);
                    rule = RULE_WHEN;
                    hit = true;
                }
            }
        }
        if (!hit) {
            for (int i = 0; i < s_nactions && !hit; i++) {
                if (s_actions[i].type == RULE_CHAIN && s_actions[i].uid_hex &&
                    strcmp(s_actions[i].uid_hex, u1) == 0) {
                    if (snap_out) action_snapshot(snap_out, &s_actions[i]);
                    rule = RULE_CHAIN;
                    hit = true;
                }
            }
        }
        if (!hit) {
            for (int i = 0; i < s_nactions && !hit; i++) {
                if (s_actions[i].type == RULE_NORMAL && s_actions[i].uid_hex &&
                    strcmp(s_actions[i].uid_hex, u1) == 0) {
                    if (snap_out) action_snapshot(snap_out, &s_actions[i]);
                    rule = RULE_NORMAL;
                    hit = true;
                }
            }
        }
    }
    action_unlock();

    if (!hit) return ESP_ERR_NOT_FOUND;
    *rule_out = rule;
    return ESP_OK;
}

/* BLE 0x1204 同步校验: 只查格式与是否存在规则, 不执行任何动作。
 * 在 GATTS 回调里调用, 仅做字符串处理 + 锁内查表, 栈开销小。 */
esp_err_t nfc_action_check_uid(const char *uid_hex)
{
    rule_type_t rule;
    char u1[21], u2[21];
    return resolve_uid_rule(uid_hex, NULL, &rule, u1, sizeof(u1), u2, sizeof(u2));
}

/* 实际执行: 只能在 nfc_card 工作任务(32KB 栈)里调用, 绝不能在 BLE 回调里调。
 * 由 nfc_post_manual_uid() 入队后, nfc_card 任务出队时调用。 */
esp_err_t nfc_action_execute_uid(const char *uid_hex)
{
    action_snapshot_t snap;
    rule_type_t rule = RULE_NORMAL;
    char u1[21], u2[21];
    esp_err_t r = resolve_uid_rule(uid_hex, &snap, &rule, u1, sizeof(u1), u2, sizeof(u2));
    if (r != ESP_OK) {
        if (r == ESP_ERR_NOT_FOUND) {
            ESP_LOGW(TAG, "APP 手动触发: UID=%s 未命中规则", uid_hex);
        }
        return r;
    }
    ESP_LOGI(TAG, "APP 手动触发(来源=APP): UID=%s%s%s 规则=%d, 执行 (最新动作接管)",
             u1, u2[0] ? "+" : "", u2, (int)rule);
    /* 与真实刷卡一致: 新动作立即接管, 打断正在播的音频/视频。
     * GIF 层不在这里拆: 下一条若是 GIF, show 直接复用; 是 JPEG/视频时各自会拆,
     * 否则拆层触发的整屏重绘会让紧接着的 show 拿不到 LVGL 锁(黑屏)。 */
    nfc_action_cancel_for_next_rule();
    dispatch_rule(rule, &snap, u1);
    return ESP_OK;
}

/* ============================================================
 * 核心卡片回调 — 整合: NDEF 读 + 捕获扩展 + 停留计时 + 打卡 + RANDOM/WHEN/CHAIN
 * ============================================================ */
static void nfc_card_handler(const uint8_t *uid, uint8_t len)
{
    char hex[32];
    uid_to_hex(uid, len, hex);
    ESP_LOGI(TAG, "检测到卡片 物理 UID=%s (len=%d)", hex, len);

    /* 唤醒背光 */
    backlight_mark_activity();

    /* N1: NDEF 内容 (锁外读, 不阻塞 NFC 状态; 如果失败就当做无 NDEF 卡) */
    ndef_result_t ndef;
    try_read_ndef(&ndef);

    /* C1: 卡内写了 "ID=<HEX>" 就用它作规则键(同批卡 UID 相同), 否则用物理 UID */
    char id_key[NFC_NDEF_ID_MAX + 1];
    const char *key = hex;
    if (ndef_id_key(&ndef, id_key, sizeof(id_key))) {
        key = id_key;
        ESP_LOGI(TAG, "卡内唯一 ID=%s, 以它作为规则键", key);
    } else {
        ESP_LOGI(TAG, "卡内无唯一 ID, 以物理 UID 作为规则键");
    }

    /* ---- 锁内: 仅读取/修改共享状态, 拷贝出执行所需信息 ---- */
    action_lock();

    /* 捕获模式(扩展 + 旧签名): 不执行动作, 回调返回规则键 + NDEF */
    if (s_capture_mode && (s_capture_cb_ext || s_capture_cb_old)) {
        nfc_capture_cb_t ext_cb = s_capture_cb_ext;
        void (*old_cb)(const char *) = s_capture_cb_old;
        s_capture_mode = false;
        s_capture_cb_ext = NULL;
        s_capture_cb_old = NULL;
        /* 存一份 NDEF 快照到锁外 */
        ndef_record_t copy = ndef.record;
        bool valid = ndef.has_ndef;
        action_unlock();
        if (ext_cb) ext_cb(key, valid ? &copy : NULL);
        else if (old_cb) old_cb(key);
        return;
    }

    /* N1: 记录最近一次 NDEF 结果与开始在场时间 */
    s_last_ndef_valid = ndef.has_ndef;
    s_last_ndef = ndef.record;
    strncpy(s_last_ndef_uid, key, sizeof(s_last_ndef_uid) - 1);
    s_last_ndef_uid[sizeof(s_last_ndef_uid) - 1] = '\0';
    uint32_t now = (uint32_t)esp_log_timestamp();
    s_last_stay_accum_ms = 0;
    s_last_card_in_ms = now;
    s_stay_long_fired = false;
    strncpy(s_stay_watch_uid, key, sizeof(s_stay_watch_uid) - 1);
    s_stay_watch_uid[sizeof(s_stay_watch_uid) - 1] = '\0';
    if (s_stay_timer) {
        if (xTimerIsTimerActive(s_stay_timer)) xTimerStop(s_stay_timer, 0);
        /* 不再设置周期/启动定时器。注意: FreeRTOS 的 xTimerChangePeriod() 对
         * 休眠定时器会隐式启动它 —— 此前每次刷卡都会把长贴定时器启动,
         * 1.5s 后误触"长贴彩蛋"蜂鸣(用户听到的刷卡"滴")。 */
        /* 用户需求: 只要"短贴", 去掉"卡片停留 stay_ms 后触发彩蛋(jump_img)"机制。
         * 保留定时器对象与 stay_ms/jump_img 的解析(不破坏已有 nfc_map.txt 格式),
         * 但不再启动定时器 —— 刷卡即触发, 不区分长按短按; 卡移走也不撤销(见
         * nfc_action_on_card_leave), 画面与音视频保持到自然结束或显式取消。 */
        /* xTimerStart(s_stay_timer, 0); */
    }

    /* 递增刷卡计数 (按规则键计数: 同 UID 不同 ID= 的卡各算各的) */
    inc_swipe_count(key);
    int cur_count = get_swipe_count(key);

    /* 命中规则的栈上深拷贝快照(各分支互斥, 复用同一份) */
    action_snapshot_t snap;
    rule_type_t rule_used = RULE_NORMAL;
    bool have_rule = false;

    /* 1) 组合规则: 上次刷的 UID + 当前 UID, 5 秒内有效 */
    bool combo_triggered = false;
    char last_uid_snap[24] = {0};
    strlcpy(last_uid_snap, s_last_uid, sizeof(last_uid_snap));
    if (s_last_uid[0] && (now - s_last_swipe_time) < COMBO_TIMEOUT_MS) {
        const nfc_action_t *combo = find_combo_action(s_last_uid, key);
        if (combo) {
            ESP_LOGI(TAG, "组合触发: %s + %s", s_last_uid, key);
            strlcpy(s_last_combo_uid1, s_last_uid, sizeof(s_last_combo_uid1));
            strlcpy(s_last_combo_uid2, key, sizeof(s_last_combo_uid2));
            action_snapshot(&snap, combo);
            have_rule = true;
            rule_used = RULE_COMBO;
            combo_triggered = true;
        }
    }

    /* 更新上次刷卡记录 */
    strncpy(s_last_uid, key, sizeof(s_last_uid) - 1);
    s_last_uid[sizeof(s_last_uid) - 1] = '\0';
    s_last_swipe_time = now;

    if (!combo_triggered) {
        /* 2) 计数规则 */
        const nfc_action_t *cnt_rule = find_count_action(key);
        if (cnt_rule && cur_count >= cnt_rule->count_target) {
            ESP_LOGI(TAG, "计数触发: %s 第 %d 次(目标 %d)", key, cur_count, cnt_rule->count_target);
            action_snapshot(&snap, cnt_rule);
            have_rule = true;
            rule_used = RULE_COUNT;
            for (int i = 0; i < MAX_TRACKED_CARDS; i++) {
                if (s_swipe_counts[i].uid[0] && strcmp(s_swipe_counts[i].uid, key) == 0) {
                    s_swipe_counts[i].count = 0;
                    break;
                }
            }
        } else if (cnt_rule) {
            /* 未达目标提示: 在锁外执行 */
            char msg_buf[64];
            snprintf(msg_buf, sizeof(msg_buf), "第 %d/%d 次", cur_count, cnt_rule->count_target);
            action_unlock();
            nfc_toast_async(msg_buf);
            action_lock();
            /* 继续向下 (轮播/RANDOM/WHEN/普通) */
        }
    }

    if (!have_rule) {
        /* 3) 轮播规则 */
        const nfc_action_t *carousel = find_carousel_action(key);
        if (carousel) {
            action_snapshot(&snap, carousel);
            have_rule = true;
            rule_used = RULE_CAROUSEL;
        }
    }
    if (!have_rule) {
        /* 4) 随机规则 (uid 匹配 RULE_RANDOM) */
        for (int i = 0; i < s_nactions; i++) {
            if (s_actions[i].type == RULE_RANDOM && s_actions[i].uid_hex &&
                strcmp(s_actions[i].uid_hex, key) == 0) {
                action_snapshot(&snap, &s_actions[i]);
                have_rule = true;
                rule_used = RULE_RANDOM;
                break;
            }
        }
    }
    if (!have_rule) {
        /* 5) WHEN 时段规则 */
        for (int i = 0; i < s_nactions; i++) {
            if (s_actions[i].type == RULE_WHEN && s_actions[i].uid_hex &&
                strcmp(s_actions[i].uid_hex, key) == 0) {
                action_snapshot(&snap, &s_actions[i]);
                have_rule = true;
                rule_used = RULE_WHEN;
                break;
            }
        }
    }
    if (!have_rule) {
        /* 6) CHAIN 动作链 */
        for (int i = 0; i < s_nactions; i++) {
            if (s_actions[i].type == RULE_CHAIN && s_actions[i].uid_hex &&
                strcmp(s_actions[i].uid_hex, key) == 0) {
                action_snapshot(&snap, &s_actions[i]);
                have_rule = true;
                rule_used = RULE_CHAIN;
                break;
            }
        }
    }
    if (!have_rule) {
        /* 7) 普通规则 + 默认规则 */
        const nfc_action_t *a = find_normal_action(key);
        if (a) {
            action_snapshot(&snap, a);
            have_rule = true;
            rule_used = RULE_NORMAL;
        }
    }

    /* 把打卡日志所需内容出锁前拷贝 (规则类型名 + 摘要) */
    const char *rule_name = "NONE";
    switch (rule_used) {
        case RULE_NORMAL:    rule_name = have_rule ? "NORMAL" : "NDEF_FALLBACK"; break;
        case RULE_COUNT:     rule_name = "COUNT"; break;
        case RULE_COMBO:     rule_name = "COMBO"; break;
        case RULE_CAROUSEL:  rule_name = "CAROUSEL"; break;
        case RULE_RANDOM:    rule_name = "RANDOM"; break;
        case RULE_WHEN:      rule_name = "WHEN"; break;
        case RULE_CHAIN:     rule_name = "CHAIN"; break;
    }
    char punch_ndef[80];
    strncpy(punch_ndef, ndef.summary, sizeof(punch_ndef) - 1);
    punch_ndef[sizeof(punch_ndef) - 1] = '\0';
    char punch_uid[24];
    strncpy(punch_uid, key, sizeof(punch_uid) - 1);
    punch_uid[sizeof(punch_uid) - 1] = '\0';

    action_unlock();

    /* --- 锁外: NDEF 副作用 → 打卡日志 → 规则副作用 --- */

    /* 新刷卡 = 新动作, 立即接管: 先停掉上一次刷卡触发的视频/音频,
     * 避免旧音频还在队列里把新动作的响应拖后。这是 P2-37 之后保留的
     * "主动覆盖"入口之一(另外两处: 手动换壁纸、关机/睡眠)。
     * GIF 展示层留到 dispatch 里再决定: GIF 规则复用(拆层会触发整屏重绘,
     * 期间新 GIF 拿不到 LVGL 锁 -> 黑屏), JPEG/视频规则各自调用停止。 */
    nfc_action_cancel_for_next_rule();

    /* NDEF 内容触发 (先执行) */
    apply_ndef_side_effects(&ndef);

    /* 打卡日志 (SD 写可能阻塞, 放在锁外) */
    nfc_punch_log_append(punch_uid, punch_ndef, rule_name);

    if (have_rule) {
        dispatch_rule(rule_used, &snap, punch_uid);
    } else {
        audio_play_beep(880, 200, 70);
        nfc_toast_async(ndef.has_ndef ? "NDEF-only 卡" : "未识别卡片");
    }
}

/* P2-37(降级): 卡片离场回调 —— 由 nfc 轮询任务在"连续丢帧判定真离场"时调用。
 * 旧实现会在这里 nfc_action_cancel_current(), 导致"卡一拿开 GIF/音频立即被掐"。
 * 现按用户要求改为"只记录状态, 不撤销":
 *   1) 冻结 N1 在场时长(s_last_card_in_ms 归零), 供 nfc_action_last_stay_ms() 使用;
 *   2) 不打日志以外的副作用 —— 壁纸保持、音频/视频自然播完。
 * 撤销责任改由: 再次刷卡(nfc_card_handler 开头) / 手动切换壁纸 / 关机与睡眠承担。 */
static void nfc_action_on_card_leave(void)
{
    uint32_t now = (uint32_t)esp_log_timestamp();
    action_lock();
    if (s_last_card_in_ms != 0) {
        s_last_stay_accum_ms = (now - s_last_card_in_ms) + s_last_stay_accum_ms;
        s_last_card_in_ms = 0;
    }
    uint32_t stay = s_last_stay_accum_ms;
    action_unlock();
    ESP_LOGI(TAG, "卡片已离场: 在场累计=%lu ms (仅记录状态, 不撤销媒体)", (unsigned long)stay);
}

/* ---------------- 对外 API ---------------- */

/* C4: 映射文件是否存在。取不到 fatfs 锁时保守返回 true(不覆盖用户内容)。 */
static bool nfc_map_file_exists(void)
{
    if (!fatfs_lock_timeout(NFC_FATFS_LOCK_TIMEOUT_MS)) {
        return true;
    }
    FILE *f = fopen(NFC_MAP_PATH, "rb");
    bool exists = (f != NULL);
    if (f) {
        fclose(f);
    }
    fatfs_unlock();
    return exists;
}

void nfc_action_init(void)
{
    s_action_mutex = xSemaphoreCreateMutexStatic(&s_action_mutex_buf);
    /* P1-03: CHAIN 状态锁与动作串行锁(静态分配, 无堆失败路径) */
    s_chain_state_mutex = xSemaphoreCreateMutexStatic(&s_chain_state_mutex_buf);
    s_chain_exec_mutex = xSemaphoreCreateMutexStatic(&s_chain_exec_mutex_buf);
    if (s_chain_state_mutex == NULL || s_chain_exec_mutex == NULL) {
        ESP_LOGE(TAG, "CHAIN 互斥量创建失败, CHAIN 动作将不会执行");
    }

    /* 落盘转发任务: nfc_card 任务栈可能退回 PSRAM, 不能直接写内部 flash */
    nfc_persist_init();

    /* N1 长贴彩蛋: 创建一次性软件定时器, 初始周期取默认值, 刷卡时再改 period */
    s_stay_timer = xTimerCreateStatic("nfc_stay",
                                      pdMS_TO_TICKS(STAY_LONG_PRESS_MS_DEFAULT),
                                      pdFALSE,   /* 一次性 */
                                      NULL,
                                      stay_timer_cb,
                                      &s_stay_timer_buf);

    /* 随机数种子: 用硬件随机给 rand() 做初值, 供 N2 RANDOM 规则使用 */
    srand(esp_random());

    action_lock();
    memset(s_swipe_counts, 0, sizeof(s_swipe_counts));
    memset(s_carousel_idx, 0, sizeof(s_carousel_idx));
    s_last_uid[0] = '\0';
    s_last_swipe_time = 0;
    s_last_card_in_ms = 0;
    s_last_stay_accum_ms = 0;
    s_stay_watch_uid[0] = '\0';
    s_stay_long_fired = false;
    action_unlock();

    /* P1-13: 文件 I/O 在 action 锁外进行(parse/write_template 各自持 fatfs 锁,
     * load_from_default 内部持 action 锁), 锁顺序固定为 fatfs → action。
     * C4: 只有文件不存在时才补模板; 文件存在但解析失败(锁超时/IO错)绝不能覆盖用户规则。 */
    if (parse_map_file() != ESP_OK) {
        if (!nfc_map_file_exists()) {
            write_template();
        }
        load_from_default();
    }

    /* 打卡日志缓存: 开机扫一次文件建立计数/末尾行, 之后 UI 刷新只读内存 */
    fatfs_lock();
    punch_cache_rebuild_unlocked();
    fatfs_unlock();

    nfc_set_card_callback(nfc_card_handler);
    nfc_set_card_leave_callback(nfc_action_on_card_leave);   /* P2-37: 仅记录在场时长, 不撤销媒体 */    /* APP 手动触发(0x1204): 投递到与刷卡同一个工作任务, 绝不在 BLE 回调里跑动作链 */
    nfc_set_manual_uid_callback(nfc_action_execute_uid);
    nfc_start_task();
}

int nfc_action_reload(void)
{
    /* P1-03: 规则重载后旧规则可能已不存在, 先作废尚未触发的 CHAIN 步骤,
     * 避免按旧规则继续执行; 当前正在执行的一步仍会自然收尾。 */
    chain_cancel_pending("reload");
    /* P1-13: 解析与模板写入都在 action 锁外, 各自按 fatfs → action 顺序取锁 */
    esp_err_t r = parse_map_file();
    if (r != ESP_OK) {
        /* C4: 解析失败(锁超时/IO错)只回落默认表, 不再写模板覆盖用户刚写入的文件 */
        load_from_default();
        return -1;
    }
    if (s_last_parsed == 0) {
        /* C4: 文件写了但一条有效规则都没有, 必须回报失败, 否则 APP 会误显示"写入成功" */
        ESP_LOGW(TAG, "reload: %s 解析出 0 条有效规则(已回落默认表)", NFC_MAP_PATH);
        return -1;
    }
    action_lock();
    int n = s_nactions;
    action_unlock();
    return n;
}

int nfc_action_count(void)
{
    action_lock();
    int n = s_nactions;
    action_unlock();
    return n;
}

/* ---- N2: 计数/组合查询 ---- */

void nfc_action_reset_counters(void)
{
    action_lock();
    memset(s_swipe_counts, 0, sizeof(s_swipe_counts));
    memset(s_carousel_idx, 0, sizeof(s_carousel_idx));
    s_last_uid[0] = '\0';
    s_last_swipe_time = 0;
    s_last_combo_uid1[0] = '\0';
    s_last_combo_uid2[0] = '\0';
    action_unlock();
}

int nfc_action_get_swipe_count(const char *uid_hex)
{
    if (uid_hex == NULL) return 0;
    action_lock();
    int c = get_swipe_count(uid_hex);
    action_unlock();
    return c;
}

bool nfc_action_get_last_combo(char *out_uid1, char *out_uid2, size_t buf_size)
{
    action_lock();
    bool found = (s_last_combo_uid1[0] != '\0');
    /* P3-41: buf_size==0 时 buf_size-1 会下溢; 此时只返回 found, 不写缓冲 */
    if (found && buf_size > 0) {
        if (out_uid1) {
            strncpy(out_uid1, s_last_combo_uid1, buf_size - 1);
            out_uid1[buf_size - 1] = '\0';
        }
        if (out_uid2) {
            strncpy(out_uid2, s_last_combo_uid2, buf_size - 1);
            out_uid2[buf_size - 1] = '\0';
        }
    }
    action_unlock();
    return found;
}


/* ==================== N3: UI 编辑映射 ==================== */

/* 把 int 转为传入的缓冲 (serialize_rule 用) */
static const char *out_num(int v, char *buf, size_t buf_size)
{
    snprintf(buf, buf_size, "%d", v);
    return buf;
}

/* 将一条规则序列化为一行文本 — N2 扩展: 支持 7 规则 + 10 字段 (含 AUDIO/BRIGHT/STAY/JUMP)
 * 注意: WH 规则 WHEN 的 img_night / hh1-hh2 与 WHEN/RANDOM/CHAIN 头部单独拼接
 * P2-34: 返回 false 表示该行超出 out_size(会被 snprintf 截断)。调用方必须据此
 * 拒绝落盘 —— 旧实现静默写半行, 重新加载时整条规则损坏或丢字段。 */
static bool serialize_rule(const nfc_action_t *a, char *out, size_t out_size)
{
    /* 公共尾部字段 7-10 (第 6 字段是 video_file), 缺省为空字符串或 -1 输出 "" */
    const char *aud  = a->audio_file ? a->audio_file : "";
    const char *jump = a->jump_img ? a->jump_img : "";
    char nb1[16], nb2[16];
    const char *br_str   = (a->brightness >= 0) ? out_num(a->brightness, nb1, sizeof(nb1)) : "";
    const char *stay_str = (a->stay_ms    >= 0) ? out_num(a->stay_ms,    nb2, sizeof(nb2)) : "";
    int n = -1;

    if (a->type == RULE_NORMAL) {
        n = snprintf(out, out_size, "%s,%s,%d,%s,%d,%s,%s,%s,%s,%s",
                 a->uid_hex ? a->uid_hex : "",
                 a->image ? a->image : "",
                 a->sound ? 1 : 0,
                 screen_to_str(a->screen),
                 a->video ? 1 : 0,
                 a->video_file ? a->video_file : "",
                 aud, br_str, stay_str, jump);
    } else if (a->type == RULE_COUNT) {
        n = snprintf(out, out_size, "COUNT:%s:%d,%s,%d,%s,%d,%s,%s,%s,%s,%s",
                 a->uid_hex ? a->uid_hex : "",
                 a->count_target,
                 a->image ? a->image : "",
                 a->sound ? 1 : 0,
                 screen_to_str(a->screen),
                 a->video ? 1 : 0,
                 a->video_file ? a->video_file : "",
                 aud, br_str, stay_str, jump);
    } else if (a->type == RULE_COMBO) {
        n = snprintf(out, out_size, "COMBO:%s+%s,%s,%d,%s,%d,%s,%s,%s,%s,%s",
                 a->uid_hex ? a->uid_hex : "",
                 a->uid_hex2 ? a->uid_hex2 : "",
                 a->image ? a->image : "",
                 a->sound ? 1 : 0,
                 screen_to_str(a->screen),
                 a->video ? 1 : 0,
                 a->video_file ? a->video_file : "",
                 aud, br_str, stay_str, jump);
    } else if (a->type == RULE_CAROUSEL) {
        n = snprintf(out, out_size, "CAROUSEL:%s,%s,%d,%s,%d,%s,%s,%s,%s,%s",
                 a->uid_hex ? a->uid_hex : "",
                 a->carousel_images ? a->carousel_images : "",
                 a->sound ? 1 : 0,
                 screen_to_str(a->screen),
                 a->video ? 1 : 0,
                 a->video_file ? a->video_file : "",
                 aud, br_str, stay_str, jump);
    } else if (a->type == RULE_RANDOM) {
        n = snprintf(out, out_size, "RANDOM:%s,%s,%d,%s,%d,%s,%s,%s,%s,%s",
                 a->uid_hex ? a->uid_hex : "",
                 a->carousel_images ? a->carousel_images : "",
                 a->sound ? 1 : 0,
                 screen_to_str(a->screen),
                 a->video ? 1 : 0,
                 a->video_file ? a->video_file : "",
                 aud, br_str, stay_str, jump);
    } else if (a->type == RULE_WHEN) {
        char hh[16];
        if (a->when_hh1 >= 0 && a->when_hh2 >= 0 &&
            a->when_hh1 < 24 && a->when_hh2 < 24) {
            snprintf(hh, sizeof(hh), "%02d-%02d",
                     a->when_hh1 & 0x1F, a->when_hh2 & 0x1F);
        } else {
            hh[0] = '\0';
        }
        n = snprintf(out, out_size, "WHEN:%s,%s,%s,%s,%d,%s,%d,%s,%s,%s,%s,%s",
                 a->uid_hex ? a->uid_hex : "",
                 hh,
                 a->image ? a->image : "",
                 a->img_night ? a->img_night : "",
                 a->sound ? 1 : 0,
                 screen_to_str(a->screen),
                 a->video ? 1 : 0,
                 a->video_file ? a->video_file : "",
                 aud, br_str, stay_str, jump);
    } else if (a->type == RULE_CHAIN) {
        /* CHAIN 只有 2 个头部: UID,chain_seq; 扩展字段无法使用, 仍输出 9 字段占位 */
        n = snprintf(out, out_size, "CHAIN:%s,%s",
                 a->uid_hex ? a->uid_hex : "",
                 a->chain_seq ? a->chain_seq : "");
    }
    return (n >= 0 && (size_t)n < out_size);
}

/* 将整个映射表写回文件 */
static esp_err_t save_map_file(void)
{
    /* P2-34: 落盘前先预检。解析侧用 fgets(line[512]), 任何序列化后 ≥512B 的行
     * 都会在下一次加载时被截成两行/丢字段; 旧实现用 384B 缓冲直接 snprintf,
     * 更早就会静默写半行。这里在打开文件(会 truncate)之前就拒绝, 原文件不动。 */
    {
        char probe[512];
        int too_long = -1;
        action_lock();
        for (int i = 0; i < s_nactions; i++) {
            if (!serialize_rule(&s_actions[i], probe, sizeof(probe))) {
                too_long = i;
                break;
            }
        }
        action_unlock();
        if (too_long >= 0) {
            ESP_LOGE(TAG, "第 %d 条规则序列化超过 %u 字节(解析侧行上限), 本次未写 %s",
                     too_long, (unsigned)sizeof(probe), NFC_MAP_PATH);
            return ESP_ERR_INVALID_SIZE;
        }
    }

    /* P1-13: 写映射文件必须持 fatfs_lock。锁顺序固定为 fatfs → action:
     * 先拿 fatfs, 再在序列化循环里短暂持 action 读快照(只 snprintf/fputs, 无 LVGL/NVS),
     * 循环结束后立刻放 action, 真正的落盘(fclose)只占 fatfs 锁。
     * 调用方(add_rule_ext/del_rule)已改为先放 action 锁再调用本函数。 */
    if (!fatfs_lock_timeout(NFC_FATFS_LOCK_TIMEOUT_MS)) {
        ESP_LOGW(TAG, "写入 %s 前获取 fatfs 锁超时(%dms), 本次未落盘(内存规则表保持不变)",
                 NFC_MAP_PATH, NFC_FATFS_LOCK_TIMEOUT_MS);
        return ESP_ERR_TIMEOUT;
    }
    /* C5: 原子落盘。旧实现直接 fopen(NFC_MAP_PATH, "w") 先截断再写, SD 满/
     * 写失败时会把用户规则留成 0 字节(现场已出现)。改为"写同卷临时文件 →
     * 完整落盘校验 → 旧文件改名备份 → 临时文件转正 → 删备份", 任一步失败
     * 都回滚, 正式文件在新内容完整落盘之前绝不被截断。 */
    errno = 0;
    FILE *f = fopen(NFC_MAP_TMP_PATH, "w");
    if (!f) {
        int e = errno;
        fatfs_unlock();
        ESP_LOGE(TAG, "无法写入临时文件 %s (SD 卡可能未挂载/只读, errno=%d)",
                 NFC_MAP_TMP_PATH, e);
        return ESP_FAIL;
    }
    int wr = fputs(NFC_MAP_TEMPLATE, f);
    bool ok = (wr != EOF);
    action_lock();
    for (int i = 0; ok && i < s_nactions; i++) {
        char line[512];   /* P2-34: 与解析侧 line[512] 同一上限(预检已保证不会截断) */
        (void)serialize_rule(&s_actions[i], line, sizeof(line));
        if (fputs(line, f) == EOF || fputc('\n', f) == EOF) {
            ok = false;
        }
    }
    action_unlock();
    int ferr = ferror(f);
    int ce = fclose(f);
    if (!ok || ferr != 0 || ce != 0) {
        remove(NFC_MAP_TMP_PATH);
        fatfs_unlock();
        ESP_LOGE(TAG, "映射文件临时写入失败(fputs=%d ferror=%d fclose=%d), 原文件保持不变: %s",
                 wr, ferr, ce, NFC_MAP_PATH);
        return ESP_FAIL;
    }
    remove(NFC_MAP_BAK_PATH);   /* 清掉上次异常残留的备份 */
    errno = 0;
    bool had_old = (rename(NFC_MAP_PATH, NFC_MAP_BAK_PATH) == 0);
    if (!had_old && errno != ENOENT) {
        int e = errno;
        remove(NFC_MAP_TMP_PATH);
        fatfs_unlock();
        ESP_LOGE(TAG, "备份旧 %s 失败 errno=%d, 本次未落盘", NFC_MAP_PATH, e);
        return ESP_FAIL;
    }
    errno = 0;
    if (rename(NFC_MAP_TMP_PATH, NFC_MAP_PATH) != 0) {
        int e = errno;
        if (had_old) {
            rename(NFC_MAP_BAK_PATH, NFC_MAP_PATH);   /* 回滚: 恢复旧规则 */
        }
        remove(NFC_MAP_TMP_PATH);
        fatfs_unlock();
        ESP_LOGE(TAG, "临时文件转正失败 errno=%d%s", e, had_old ? "(旧文件已回滚)" : "");
        return ESP_FAIL;
    }
    if (had_old) {
        remove(NFC_MAP_BAK_PATH);
    }
    fatfs_unlock();
    return ESP_OK;
}

esp_err_t nfc_action_add_rule(const char *uid_hex, const char *image,
                               bool sound, const char *screen,
                               bool video, const char *video_file)
{
    /* 旧签名(6 参数)直接转调 N2 扩展版 (字段 7-10 传 NULL/-1) */
    return nfc_action_add_rule_ext(RULE_NORMAL_N3, uid_hex, NULL, 0,
                                   image, NULL, NULL, NULL, NULL, -1, -1, -1, -1, NULL,
                                   sound, screen, video, video_file);
}

/* N2 扩展: 公共释放工具 (删除单条规则时释放所有字符串指针) */
static void release_rule_strings(nfc_action_t *a)
{
    if (a->uid_hex)         free((void *)a->uid_hex);
    if (a->uid_hex2)        free((void *)a->uid_hex2);
    if (a->image)           free((void *)a->image);
    if (a->video_file)      free((void *)a->video_file);
    if (a->carousel_images) free(a->carousel_images);
    if (a->audio_file)      free((void *)a->audio_file);
    if (a->jump_img)        free((void *)a->jump_img);
    if (a->img_night)       free((void *)a->img_night);
    if (a->chain_seq)       free((void *)a->chain_seq);
    memset(a, 0, sizeof(*a));
}

esp_err_t nfc_action_add_rule_ext(rule_type_n3_t type_n3,
                                  const char *uid_hex, const char *uid_hex2,
                                  int count_target,
                                  const char *image,
                                  const char *carousel_images,
                                  const char *audio_file,
                                  const char *jump_img,
                                  const char *img_night,
                                  int brightness, int stay_ms,
                                  int when_hh1, int when_hh2,
                                  const char *chain_seq,
                                  bool sound, const char *screen,
                                  bool video, const char *video_file)
{
    /* N3 枚举 → 内部 rule_type_t */
    rule_type_t type = RULE_NORMAL;
    switch (type_n3) {
        case RULE_NORMAL_N3:    type = RULE_NORMAL;    break;
        case RULE_COUNT_N3:     type = RULE_COUNT;     break;
        case RULE_COMBO_N3:     type = RULE_COMBO;     break;
        case RULE_CAROUSEL_N3:  type = RULE_CAROUSEL;  break;
        case RULE_RANDOM_N3:    type = RULE_RANDOM;    break;
        case RULE_WHEN_N3:      type = RULE_WHEN;      break;
        case RULE_CHAIN_N3:     type = RULE_CHAIN;     break;
        default:                return ESP_ERR_INVALID_ARG;
    }
    action_lock();
    /* 先删除同 UID 的已有规则 (RULE_NORMAL/RANDOM/WHEN/CHAIN/COUNT/CAROUSEL 同 uid 替换) */
    if (uid_hex != NULL) {
        int found = -1;
        for (int i = 0; i < s_nactions; i++) {
            /* COMBO 是 uid1+uid2, 除非 type==COMBO 不替换; 这里为简化: 同 UID 同 type 才替换 */
            if (s_actions[i].type != type) continue;
            if (!s_actions[i].uid_hex) continue;
            if (strcmp(s_actions[i].uid_hex, uid_hex) != 0) continue;
            if (type == RULE_COMBO) {
                /* 两卡匹配才算同规则 */
                bool uid2_match = (!s_actions[i].uid_hex2 && !uid_hex2) ||
                                  (s_actions[i].uid_hex2 && uid_hex2 &&
                                   strcmp(s_actions[i].uid_hex2, uid_hex2) == 0);
                if (!uid2_match) continue;
            }
            found = i;
            break;
        }
        if (found >= 0) {
            if (s_heap) release_rule_strings(&s_actions[found]);
            for (int i = found; i < s_nactions - 1; i++) {
                s_actions[i] = s_actions[i + 1];
            }
            s_nactions--;
            memset(&s_actions[s_nactions], 0, sizeof(nfc_action_t));
        }
    }

    nfc_action_t *new_list = realloc(s_heap ? s_actions : NULL,
                                      (s_nactions + 1) * sizeof(nfc_action_t));
    if (!new_list) {
        action_unlock();
        return ESP_ERR_NO_MEM;
    }

    nfc_action_t *a = &new_list[s_nactions];
    memset(a, 0, sizeof(*a));
    a->type            = type;
    a->uid_hex         = str_dup(uid_hex);
    a->uid_hex2        = str_dup(uid_hex2);
    if (a->uid_hex) str_toupper((char *)a->uid_hex);
    if (a->uid_hex2) str_toupper((char *)a->uid_hex2);
    a->count_target    = count_target;
    a->image           = str_dup(image);
    a->carousel_images = (char *)str_dup(carousel_images);
    a->audio_file      = str_dup(audio_file);
    a->jump_img        = str_dup(jump_img);
    a->img_night       = str_dup(img_night);
    a->chain_seq       = str_dup(chain_seq);
    a->brightness      = brightness;
    a->stay_ms         = stay_ms;
    a->when_hh1        = when_hh1;
    a->when_hh2        = when_hh2;
    a->sound           = sound;
    a->screen          = parse_screen(screen);
    a->video           = video;
    a->video_file      = str_dup(video_file);

    s_actions = new_list;
    s_nactions++;
    s_heap = true;

    /* P1-13: 落盘在 action 锁外完成; save_map_file 内部按 fatfs → action 取锁,
     * 避免持 action 锁再取 fatfs 的反向嵌套。 */
    action_unlock();
    return save_map_file();
}

esp_err_t nfc_action_del_rule(const char *uid_hex)
{
    action_lock();
    int found = -1;
    for (int i = 0; i < s_nactions; i++) {
        if (s_actions[i].type != RULE_NORMAL) continue;
        if (uid_hex == NULL && s_actions[i].uid_hex == NULL) {
            found = i;
            break;
        }
        if (uid_hex != NULL && s_actions[i].uid_hex &&
            strcmp(s_actions[i].uid_hex, uid_hex) == 0) {
            found = i;
            break;
        }
    }
    if (found < 0) {
        action_unlock();
        return ESP_ERR_NOT_FOUND;
    }

    /* 释放该条 (使用扩展版释放) */
    if (s_heap) release_rule_strings(&s_actions[found]);
    for (int i = found; i < s_nactions - 1; i++) {
        s_actions[i] = s_actions[i + 1];
    }
    s_nactions--;
    memset(&s_actions[s_nactions], 0, sizeof(nfc_action_t));

    /* P1-13: 同 add_rule_ext, 落盘在 action 锁外完成 */
    action_unlock();
    return save_map_file();
}

bool nfc_action_get_rule(const char *uid_hex, char *out_image, size_t img_size,
                          bool *out_sound, char *out_screen, size_t scr_size,
                          bool *out_video, char *out_video_file, size_t vf_size)
{
    /* 旧 6 参数版转调 扩展版, 扩展字段出参传 NULL / 0 */
    return nfc_action_get_rule_ext(uid_hex, out_image, img_size,
                                   out_sound, out_screen, scr_size,
                                   out_video, out_video_file, vf_size,
                                   NULL, 0, NULL, NULL, NULL, 0, NULL, 0, NULL);
}

bool nfc_action_get_rule_ext(const char *uid_hex,
                             char *out_image, size_t img_size,
                             bool *out_sound, char *out_screen, size_t scr_size,
                             bool *out_video, char *out_video_file, size_t vf_size,
                             char *out_audio, size_t aud_size,
                             int  *out_brightness, int *out_stay_ms,
                             char *out_jump_img, size_t jump_size,
                             char *out_chain_seq, size_t chain_size,
                             rule_type_n3_t *out_type)
{
    action_lock();
    for (int i = 0; i < s_nactions; i++) {
        /* P3-41: 不再只查 RULE_NORMAL。COUNT/COMBO/CAROUSEL/RANDOM/WHEN/CHAIN
         * 同样以 uid_hex 索引, 扩展查询必须能命中它们, 否则 out_type 形同虚设。 */
        bool match = false;
        if (uid_hex == NULL && s_actions[i].uid_hex == NULL) {
            match = true;
        } else if (uid_hex != NULL && s_actions[i].uid_hex &&
                   strcmp(s_actions[i].uid_hex, uid_hex) == 0) {
            match = true;
        }
        if (!match) continue;
        const nfc_action_t *a = &s_actions[i];
        if (out_type) {
            switch (a->type) {
                case RULE_NORMAL:   *out_type = RULE_NORMAL_N3;   break;
                case RULE_COUNT:    *out_type = RULE_COUNT_N3;    break;
                case RULE_COMBO:    *out_type = RULE_COMBO_N3;    break;
                case RULE_CAROUSEL: *out_type = RULE_CAROUSEL_N3; break;
                case RULE_RANDOM:   *out_type = RULE_RANDOM_N3;   break;
                case RULE_WHEN:     *out_type = RULE_WHEN_N3;     break;
                case RULE_CHAIN:    *out_type = RULE_CHAIN_N3;    break;
                default:            *out_type = RULE_NORMAL_N3;   break;
            }
        }
        if (out_image && img_size > 0) {
            strncpy(out_image, a->image ? a->image : "", img_size - 1);
            out_image[img_size - 1] = '\0';
        }
        if (out_sound) *out_sound = a->sound;
        if (out_screen && scr_size > 0) {
            strncpy(out_screen, screen_to_str(a->screen), scr_size - 1);
            out_screen[scr_size - 1] = '\0';
        }
        if (out_video) *out_video = a->video;
        if (out_video_file && vf_size > 0) {
            strncpy(out_video_file, a->video_file ? a->video_file : "", vf_size - 1);
            out_video_file[vf_size - 1] = '\0';
        }
        if (out_audio && aud_size > 0) {
            strncpy(out_audio, a->audio_file ? a->audio_file : "", aud_size - 1);
            out_audio[aud_size - 1] = '\0';
        }
        if (out_brightness) *out_brightness = a->brightness;
        if (out_stay_ms)    *out_stay_ms    = a->stay_ms;
        if (out_jump_img && jump_size > 0) {
            strncpy(out_jump_img, a->jump_img ? a->jump_img : "", jump_size - 1);
            out_jump_img[jump_size - 1] = '\0';
        }
        if (out_chain_seq && chain_size > 0) {
            strncpy(out_chain_seq, a->chain_seq ? a->chain_seq : "", chain_size - 1);
            out_chain_seq[chain_size - 1] = '\0';
        }
        action_unlock();
        return true;
    }
    action_unlock();
    return false;
}

int nfc_action_list_uids(char out_uids[][20], int max_count)
{
    action_lock();
    int n = 0;
    for (int i = 0; i < s_nactions && n < max_count; i++) {
        if (s_actions[i].type != RULE_NORMAL) continue;
        const char *uid = s_actions[i].uid_hex;
        if (uid) {
            strncpy(out_uids[n], uid, 19);
            out_uids[n][19] = '\0';
        } else {
            strncpy(out_uids[n], "(默认)", 19);
            out_uids[n][19] = '\0';
        }
        n++;
    }
    action_unlock();
    return n;
}

/* ---- 卡片捕获模式 ---- */

void nfc_action_start_capture(void (*cb)(const char *uid_hex))
{
    action_lock();
    s_capture_cb_old = cb;
    s_capture_cb_ext = NULL;
    s_capture_mode = true;
    action_unlock();
}

void nfc_action_start_capture_ext(nfc_capture_cb_t cb)
{
    action_lock();
    s_capture_cb_ext = cb;
    s_capture_cb_old = NULL;
    s_capture_mode = true;
    action_unlock();
}

void nfc_action_stop_capture(void)
{
    action_lock();
    s_capture_mode = false;
    s_capture_cb_old = NULL;
    s_capture_cb_ext = NULL;
    action_unlock();
}
