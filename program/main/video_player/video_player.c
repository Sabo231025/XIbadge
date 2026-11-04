#include "video_player.h"

#include "fatfs.h"      /* DecodeImg, FAT_IMG_NAME_LEN, fat_get_all_img_names */
#include "lcd.h"        /* lcd_blit_rgb565 */
#include "gpio.h"       /* LCD_WID, LCD_HIGH, IMG_BASE_PATH */

#include "jpeg_decoder.h"   /* esp_jpeg_decode / esp_jpeg_image_cfg_t / output */
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "string.h"
#include "stdlib.h"
#include "stdio.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <dirent.h>

static const char *TAG = "VIDEO";

/* newlib 下 strdup 未必声明, 用本地实现保证可移植 */
static char *v_strdup(const char *s)
{
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

/* 单帧解码输出缓冲(360x360 RGB565)上限 */
#define FRAME_BUF_PX (360 * 360)
#define FRAME_BUF_BYTES (FRAME_BUF_PX * 2)

/* P4.2: 视频整文件读入 PSRAM 的上限。8MB PSRAM 中图传(最大5MB)与视频可能
 * 先后使用, 预留 2MB 余量给语音缓冲/LVGL; 超限文件拒绝播放并留日志。 */
#define VIDEO_MAX_FILE_BYTES (6ULL * 1024 * 1024)

/* ---------------- 播放状态 (P1-09) ----------------
 * 三态: 空闲 / 启动中(任务已创建, 正在整读+预扫描) / 播放中。
 * "启动中"也算占用: video_play_file() 必须先等旧任务完全退出, 否则会覆盖
 * s_task, 让两个任务共享 s_stop/s_vid_scaled, 出现关不掉的残影播放。 */
typedef enum {
    VIDEO_IDLE = 0,
    VIDEO_STARTING,
    VIDEO_PLAYING
} video_state_t;

/* 单次 fread 分块大小: 停止请求的最坏响应时间 ≈ 一块 SD 读取时间(几十 ms) */
#define VIDEO_READ_CHUNK (64 * 1024)

static TaskHandle_t s_task    = NULL;
static volatile video_state_t s_state = VIDEO_IDLE;
static volatile uint32_t s_task_gen = 0;   /* 每次成功启动 +1, 旧任务退出时据此不误清新任务 */
static void (*s_end_cb)(void) = NULL;   /* 播放结束回调(ble.c 注册, 清忙碌状态) */
static volatile bool s_stop    = false;

/* s_task / s_state / s_stop 的短临界区: 只做赋值与读取, 绝不持锁做
 * 文件 IO / 解码 / blit。s_stop 是 32 位 volatile bool, 单次读写在 Xtensa 上
 * 天然原子, 任务侧可直接读; 写入仍在临界区内, 与状态迁移保持顺序。 */
static portMUX_TYPE s_state_lock = portMUX_INITIALIZER_UNLOCKED;

/* 进度/seek 状态(volatile: 写者=播放任务+UI任务, 读者=UI定时器) */
static volatile uint32_t s_total_frames  = 0;   /* 预扫描所得总帧数; 0=未知 */
static volatile uint32_t s_current_frame = 0;   /* 当前帧序号(从0计) */
static volatile uint32_t s_fps_v         = 15;  /* 实际播放帧率 */
static volatile int32_t  s_seek_target   = -1;  /* 目标帧序号; -1=无seek */

/* seek 临界区自旋锁: 保护 s_seek_target 的读-改-清零原子性 */
static portMUX_TYPE s_seek_lock = portMUX_INITIALIZER_UNLOCKED;

/* ===================================================================
 *  共用小工具
 * =================================================================== */
static uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static bool is_fourcc(const uint8_t *p, const char *s)
{
    return memcmp(p, s, 4) == 0;
}

/* 视频安全区: 顶部留给状态栏, 底部留给控制条(均不被视频裸 blit 覆盖) */
#define VID_SAFE_X      0
#define VID_SAFE_Y      VIDEO_TOP_RESERVED
#define VID_SAFE_W      LCD_WID
#define VID_SAFE_H      (LCD_HIGH - VIDEO_TOP_RESERVED - VIDEO_BOTTOM_RESERVED)

/* 缩放缓冲(PSRAM 优先), 懒分配。
 * 播放任务(blit_to_safe_area)与单帧 API(video_play_frame)可能在不同任务里
 * 首次进入: 堆分配不能放临界区, 因此采用"临界区外分配 + 临界区内安装",
 * 竞争者释放自己的副本, 保证全局只有一块缓冲、不会两个线程写同一指针。 */
static uint16_t *s_vid_scaled = NULL;

static uint16_t *vid_scaled_buf(int w, int h)
{
    taskENTER_CRITICAL(&s_state_lock);
    uint16_t *cur = s_vid_scaled;
    taskEXIT_CRITICAL(&s_state_lock);
    if (cur != NULL) {
        return cur;
    }

    uint16_t *p = heap_caps_malloc((size_t)w * h * sizeof(uint16_t), MALLOC_CAP_SPIRAM);
    if (p == NULL) {
        p = malloc((size_t)w * h * sizeof(uint16_t));
    }
    if (p == NULL) {
        return NULL;
    }

    taskENTER_CRITICAL(&s_state_lock);
    if (s_vid_scaled == NULL) {
        s_vid_scaled = p;
        p = NULL;                 /* 安装成功, 由全局持有 */
    }
    uint16_t *winner = s_vid_scaled;
    taskEXIT_CRITICAL(&s_state_lock);
    free(p);                      /* 竞争失败则释放自己的副本 */
    return winner;
}

/* 把一帧 RGB565 以 contain 方式缩放绘制到视频安全区(黑边 letterbox),
 * 使 LVGL 顶部的状态栏与底部的控制条像素区不被视频裸 blit 覆盖。 */
static void blit_to_safe_area(const uint16_t *src, int sw, int sh)
{
    const int dw = VID_SAFE_W, dh = VID_SAFE_H;
    uint16_t *scaled = vid_scaled_buf(dw, dh);
    if (scaled == NULL) {
        return;
    }
    memset(scaled, 0, (size_t)dw * dh * sizeof(uint16_t));  /* 黑底 */
    if (src != NULL && sw > 0 && sh > 0) {
        int ow, oh;
        if ((long)sw * dh > (long)sh * dw) { ow = dw; oh = (int)((long)dw * sh / sw); }
        else                               { oh = dh; ow = (int)((long)dh * sw / sh); }
        int ox = (dw - ow) / 2;
        int oy = (dh - oh) / 2;
        for (int j = 0; j < oh; j++) {
            int sy = (int)((long)j * sh / oh);
            uint16_t *dp = scaled + ((long)(oy + j) * dw + ox);
            const uint16_t *sp = src + (long)sy * sw;
            for (int i = 0; i < ow; i++) {
                dp[i] = sp[(int)((long)i * sw / ow)];
            }
        }
    }
    lcd_blit_rgb565(VID_SAFE_X, VID_SAFE_Y, dw, dh, scaled);
}

/* ===================================================================
 *  解码 + 上屏 单帧
 * =================================================================== */
static void decode_and_blit(const uint8_t *jpeg, size_t len, uint8_t *fb, uint32_t fps)
{
    if (len < 2 || jpeg[0] != 0xFF || jpeg[1] != 0xD8) {
        return; /* 非 JPEG SOI, 跳过 */
    }
    /* 先用 get_image_info 拿到尺寸, 超过帧缓冲则跳过, 避免越界写 */
    esp_jpeg_image_cfg_t probe = {
        .indata      = (uint8_t *)jpeg,
        .indata_size = (uint32_t)len,
        .outbuf      = NULL,
        .outbuf_size = 0,
        .out_format  = JPEG_IMAGE_FORMAT_RGB565,
    };
    esp_jpeg_image_output_t info;
    memset(&info, 0, sizeof(info));
    if (esp_jpeg_get_image_info(&probe, &info) != ESP_OK ||
        info.width == 0 || info.height == 0 ||
        (size_t)info.width * info.height * 2 > FRAME_BUF_BYTES) {
        ESP_LOGW(TAG, "帧尺寸超界或无法解析(%ux%u), 跳过", info.width, info.height);
        return;
    }

    esp_jpeg_image_cfg_t cfg = {
        .indata      = (uint8_t *)jpeg,
        .indata_size = (uint32_t)len,
        .outbuf      = fb,
        .outbuf_size = FRAME_BUF_BYTES,
        .out_format  = JPEG_IMAGE_FORMAT_RGB565,
        .out_scale   = JPEG_IMAGE_SCALE_0,
    };
    esp_jpeg_image_output_t out;
    memset(&out, 0, sizeof(out));

    int64_t t0 = esp_timer_get_time();
    esp_err_t r = esp_jpeg_decode(&cfg, &out);
    int64_t t1 = esp_timer_get_time();
    if (r != ESP_OK || out.width == 0) {
        ESP_LOGE(TAG, "帧解码失败");
        return;
    }

    blit_to_safe_area((const uint16_t *)fb, (int)out.width, (int)out.height);

    /* FPS 控时: 扣除解码+上屏耗时, 余下延时 */
    int32_t dec_ms   = (int32_t)((t1 - t0) / 1000);
    int32_t interval = (int32_t)(1000 / fps);
    int32_t rem      = interval - dec_ms;
    if (rem > 0) {
        vTaskDelay(pdMS_TO_TICKS(rem));
    }
}

/* 帧发射: 每遇到一帧 MJPEG 调一次。
 * - 递增当前帧计数
 * - 若有 seek 请求且尚未到达目标帧: 跳过解码(快进), 仅推进计数
 * - 到达或越过目标帧: 清除 seek, 恢复正常解码上屏
 * 返回 true 表示正常解码了一帧(用于控时), false 表示跳过(无需控时) */
static bool emit_frame(const uint8_t *jpeg, size_t len, uint8_t *fb, uint32_t fps)
{
    s_current_frame++;

    /* 临界区: 原子读取 seek 目标, 若已到达则原子清零,
     * 防止 UI 任务在"读-清零"间隙写入新 seek 被覆盖(lost-update) */
    taskENTER_CRITICAL(&s_seek_lock);
    int32_t tgt = s_seek_target;
    if (tgt >= 0 && (int32_t)s_current_frame >= tgt) {
        s_seek_target = -1;              /* 到达目标, 清除 seek */
    }
    taskEXIT_CRITICAL(&s_seek_lock);

    if (tgt >= 0 && (int32_t)s_current_frame < tgt) {
        return false;                    /* 快进中: 不解码 */
    }

    decode_and_blit(jpeg, len, fb, fps);
    return true;
}

/* 预扫描: 统计 movi 内 00dc/01dc 帧数(不解码) */
static uint32_t avi_count_frames(const uint8_t *base, size_t sz)
{
    uint32_t cnt = 0;
    size_t p = 0;
    while (p + 8 <= sz) {
        const uint8_t *id  = base + p;
        uint32_t       csz = rd_le32(base + p + 4);
        size_t step = 8 + csz; if (step & 1) step++;
        if (is_fourcc(id, "LIST")) {
            const uint8_t *body = base + p + 8;
            if ((size_t)(body - base) + 4 <= sz && csz >= 4) {
                size_t lsz = csz - 4;
                if (lsz > sz - (size_t)(body - base) - 4) lsz = sz - (size_t)(body - base) - 4;
                cnt += avi_count_frames(body + 4, lsz);
            }
        } else if (is_fourcc(id, "00dc") || is_fourcc(id, "01dc")) {
            cnt++;
        }
        if (step < 8) break;              /* 防御: 损坏 chunk */
        p += step;
    }
    return cnt;
}

/* 预扫描: 统计裸 MJPEG 流帧数(用与播放相同的 FFD8..FFD9 配对, 准确) */
static bool mjpeg_next_frame(const uint8_t *buf, size_t size,
                             size_t *pp, size_t *start, size_t *len);   /* 前向声明 */
static uint32_t mjpeg_count_frames(const uint8_t *buf, size_t size)
{
    uint32_t cnt = 0;
    size_t p = 0, start = 0, len = 0;
    while (mjpeg_next_frame(buf, size, &p, &start, &len)) {
        cnt++;
        if (p >= size) break;
    }
    return cnt;
}

/* ===================================================================
 *  AVI 解析 (RIFF / LIST / movi / 00dc)
 * =================================================================== */

/* 从 hdrl 中找视频流 strh, 提取 fps = dwRate / dwScale */
static void avi_find_fps(const uint8_t *base, size_t sz, uint32_t *fps)
{
    size_t p = 0;
    while (p + 8 <= sz) {
        const uint8_t *id  = base + p;
        uint32_t       csz = rd_le32(base + p + 4);
        const uint8_t *body = base + p + 8;
        size_t step = 8 + csz; if (step & 1) step++;
        if (csz < 4 || p + step > sz) break;   /* 防御: csz<4 下溢 / 声明尺寸越界 */

        if (is_fourcc(id, "LIST")) {
            size_t lsz = csz - 4;
            if (lsz > sz - (size_t)(body - base) - 4) lsz = sz - (size_t)(body - base) - 4;
            if (is_fourcc(body, "hdrl")) {
                avi_find_fps(body + 4, lsz, fps);
            } else if (is_fourcc(body, "strl")) {
                size_t q = 0;
                while (q + 8 <= lsz) {
                    const uint8_t *sid  = body + 4 + q;
                    uint32_t       ssz  = rd_le32(body + 4 + q + 4);
                    const uint8_t *sbody = body + 4 + q + 8;
                    size_t sstep = 8 + ssz; if (sstep & 1) sstep++;
                    /* 防御: 声明尺寸越过 strl 边界, 或 strh 不足 AVISTREAMHEADER
                     * 的 28 字节(dwRate@24 越界), 都不能继续读 */
                    if (q + sstep > lsz) break;
                    if (is_fourcc(sid, "strh") && ssz >= 28) {
                        /* AVISTREAMHEADER: fccType@0, dwScale@20, dwRate@24 */
                        if (is_fourcc(sbody, "vids") || is_fourcc(sbody, "VIDS")) {
                            uint32_t scale = rd_le32(sbody + 20);
                            uint32_t rate  = rd_le32(sbody + 24);
                            if (scale > 0 && rate > 0) *fps = rate / scale;
                        }
                    }
                    q += sstep;
                }
            }
        }
        p += step;
    }
}

/* 递归遍历 chunk: LIST 下钻(rec/strl 等), 00dc/01dc 即 MJPEG 帧。
 * stop 用 volatile(跨任务停止标志), 这里只读; 递归调用保持同一类型。 */
static void avi_iterate(const uint8_t *base, size_t sz, uint8_t *fb,
                        uint32_t fps, volatile bool *stop)
{
    size_t p = 0;
    while (p + 8 <= sz && !*stop) {
        const uint8_t *id  = base + p;
        uint32_t       csz = rd_le32(base + p + 4);
        const uint8_t *body = base + p + 8;
        size_t step = 8 + csz; if (step & 1) step++;

        if (is_fourcc(id, "LIST")) {
            if ((size_t)(body - base) + 4 <= sz && csz >= 4) {
                size_t lsz = csz - 4;
                if (lsz > sz - (size_t)(body - base) - 4) lsz = sz - (size_t)(body - base) - 4;
                avi_iterate(body + 4, lsz, fb, fps, stop);
            }
        } else if (is_fourcc(id, "00dc") || is_fourcc(id, "01dc")) {
            if (body + csz <= base + sz) {
                emit_frame(body, csz, fb, fps);
            }
        }
        p += step;
    }
}

static void avi_play(const uint8_t *file, size_t size, uint8_t *fb, uint32_t *fps_out)
{
    uint32_t fps = 15;
    avi_find_fps(file, size, &fps);
    if (fps < 1 || fps > 60) fps = 15;
    *fps_out = fps;

    const uint8_t *movi = NULL;
    size_t movi_sz = 0;
    size_t p = 12; /* 跳过 "RIFF" + size + "AVI " */
    while (p + 8 <= size) {
        const uint8_t *id  = file + p;
        uint32_t       csz = rd_le32(file + p + 4);
        const uint8_t *body = file + p + 8;
        size_t step = 8 + csz; if (step & 1) step++;
        if (csz < 4 || p + step > size) break;   /* 防御: 下溢/越界 */
        if (is_fourcc(id, "LIST") && is_fourcc(body, "movi")) {
            movi = body + 4;
            movi_sz = csz - 4;   /* 取最后一个 movi */
            if (movi_sz > size - (size_t)(movi - file)) movi_sz = size - (size_t)(movi - file);
        }
        p += step;
    }
    if (movi && movi_sz > 0) {
        avi_iterate(movi, movi_sz, fb, fps, &s_stop);
    } else {
        ESP_LOGE(TAG, "AVI 未找到 movi 视频流");
    }
}

/* ===================================================================
 *  裸 MJPEG 流 (FFD8 .. FFD9 逐张)
 * =================================================================== */
static bool mjpeg_next_frame(const uint8_t *buf, size_t size,
                             size_t *pp, size_t *start, size_t *len)
{
    size_t p = *pp;
    while (p + 1 < size) {
        if (buf[p] == 0xFF && buf[p + 1] == 0xD8) {     /* SOI */
            size_t s = p;
            size_t q = p + 2;
            while (q + 1 < size) {
                if (buf[q] == 0xFF && buf[q + 1] == 0xD9) { /* EOI */
                    *start = s;
                    *len   = (q + 2) - s;
                    *pp    = q + 2;
                    return true;
                }
                q++;
            }
            *start = s;
            *len   = size - s;
            *pp    = size;
            return true;
        }
        p++;
    }
    return false;
}

/* ===================================================================
 *  播放任务
 * =================================================================== */

/* 状态/句柄的快照与迁移: 全部走 s_state_lock 短临界区 */
static video_state_t video_state_get(void)
{
    taskENTER_CRITICAL(&s_state_lock);
    video_state_t st = s_state;
    taskEXIT_CRITICAL(&s_state_lock);
    return st;
}

static bool video_has_task(void)
{
    taskENTER_CRITICAL(&s_state_lock);
    bool has = (s_task != NULL);
    taskEXIT_CRITICAL(&s_state_lock);
    return has;
}

/* 任务退出: 只有"自己这一代"才允许清状态。
 * 注意 s_task 要在结束回调之后才摘空 —— video_play_stop() 以 s_task==NULL
 * 判断"任务已完全退出", 这样新一次播放绝不会在旧任务的 s_end_cb 之前启动,
 * 旧任务的结束通知也就不会误清掉新播放的忙碌状态。 */
static void video_task_exit(uint32_t gen, const char *path)
{
    bool owner;
    taskENTER_CRITICAL(&s_state_lock);
    owner = (gen == s_task_gen);
    if (owner) s_state = VIDEO_IDLE;   /* s_task 先保留, 见上 */
    taskEXIT_CRITICAL(&s_state_lock);

    free((void *)path);
    if (owner && s_end_cb) s_end_cb();

    taskENTER_CRITICAL(&s_state_lock);
    if (owner && gen == s_task_gen) s_task = NULL;
    taskEXIT_CRITICAL(&s_state_lock);
}

static void video_task(void *arg)
{
    char *path = (char *)arg;
    ESP_LOGI(TAG, "视频播放任务启动: %s", path);

    /* 本任务所属的代(启动函数在创建前已把 s_state 置为 STARTING) */
    uint32_t my_gen;
    taskENTER_CRITICAL(&s_state_lock);
    my_gen = s_task_gen;
    taskEXIT_CRITICAL(&s_state_lock);

    FILE *f = NULL;
    /* SD 卡访问持锁: 与 GIF/图片解码、BLE 图传并发访问同一 FATFS 卷会踩坏卷共享状态 */
    fatfs_lock();
    if (s_stop) {          /* 启动后立刻被要求退出: 连文件都不打开 */
        fatfs_unlock();
        goto exit;
    }
    f = fopen(path, "rb");
    if (!f) {
        ESP_LOGE(TAG, "无法打开视频文件: %s", path);
        fatfs_unlock();
        goto exit;
    }
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsz <= 0) {
        fclose(f);
        fatfs_unlock();
        goto exit;
    }
    if ((unsigned long long)fsz > VIDEO_MAX_FILE_BYTES) {
        ESP_LOGE(TAG, "视频文件过大(%ldB > %luB 上限), 拒绝整读入内存", fsz,
                 (unsigned long)VIDEO_MAX_FILE_BYTES);
        fclose(f);
        fatfs_unlock();
        goto exit;
    }

    uint8_t *file = heap_caps_malloc((size_t)fsz, MALLOC_CAP_SPIRAM);
    if (!file) file = malloc((size_t)fsz);
    if (!file) {
        fclose(f);
        fatfs_unlock();
        goto exit;
    }
    /* 分块读取: 每块检查 s_stop, 使"点开立刻退出"在几十毫秒内响应,
     * 而不是等整个(最大 6MB)文件读完才看到停止标志 */
    size_t off = 0;
    bool read_ok = true;
    while (off < (size_t)fsz) {
        if (s_stop) { read_ok = false; break; }
        size_t chunk = (size_t)fsz - off;
        if (chunk > VIDEO_READ_CHUNK) chunk = VIDEO_READ_CHUNK;
        size_t got = fread(file + off, 1, chunk, f);
        if (got != chunk) { read_ok = false; break; }
        off += got;
    }
    if (!read_ok) {
        ESP_LOGW(TAG, "%s: 启动阶段%s", path,
                 s_stop ? "读取被停止请求中止" : "读取视频文件失败");
        fclose(f);
        fatfs_unlock();
        free(file);
        goto exit;
    }
    fclose(f);
    fatfs_unlock();

    if (s_stop) {          /* 读完但已请求停止: 不再进入解码/播放 */
        free(file);
        goto exit;
    }

    uint8_t *fb = heap_caps_malloc(FRAME_BUF_BYTES, MALLOC_CAP_SPIRAM);
    if (!fb) fb = malloc(FRAME_BUF_BYTES);
    if (!fb) {
        free(file);
        goto exit;
    }

    taskENTER_CRITICAL(&s_state_lock);
    if (my_gen == s_task_gen) s_state = VIDEO_PLAYING;
    taskEXIT_CRITICAL(&s_state_lock);
    s_current_frame = 0;
    s_seek_target   = -1;

    bool is_avi = (fsz >= 12 && is_fourcc(file, "RIFF") && is_fourcc(file + 8, "AVI "));
    if (is_avi) {
        /* 预扫描总帧数(找最后一个 movi, 统计其内 00dc/01dc) */
        const uint8_t *movi = NULL;
        size_t movi_sz = 0;
        size_t pp = 12;
        while (pp + 8 <= (size_t)fsz) {
            const uint8_t *id  = file + pp;
            uint32_t       csz = rd_le32(file + pp + 4);
            const uint8_t *body = file + pp + 8;
            size_t step = 8 + csz; if (step & 1) step++;
            if (is_fourcc(id, "LIST") && is_fourcc(body, "movi")) {
                movi = body + 4;
                movi_sz = csz - 4;
            }
            pp += step;
        }
        if (movi && movi_sz > 0) {
            s_total_frames = avi_count_frames(movi, movi_sz);
        }

        uint32_t fps = 15;
        avi_play(file, (size_t)fsz, fb, &fps);
        s_fps_v = fps;
        ESP_LOGI(TAG, "AVI 播放结束 (fps=%u, 总帧=%u)", fps, (unsigned)s_total_frames);
    } else {
        uint32_t fps = 15; /* 裸流默认 15fps */
        s_fps_v = fps;
        s_total_frames = mjpeg_count_frames(file, (size_t)fsz);
        size_t p = 0, start = 0, len = 0;
        while (mjpeg_next_frame(file, (size_t)fsz, &p, &start, &len) && !s_stop) {
            emit_frame(file + start, len, fb, fps);
        }
        ESP_LOGI(TAG, "MJPEG 裸流播放结束 (总帧=%u)", (unsigned)s_total_frames);
    }

    free(fb);
    free(file);

exit:
    /* 播放结束(自然播完/失败/中止)通知: ble.c 依赖它清 s_media_playing
     * 并释放忙碌锁 —— 否则视频播完后锁滞留, 自动深睡被永久抑制。
     * 只有"自己这一代"才发通知, 旧任务不会清掉新任务的状态。 */
    video_task_exit(my_gen, path);
    vTaskDelete(NULL);
}

/* ===================================================================
 *  对外 API
 * =================================================================== */

void video_set_end_callback(void (*cb)(void))
{
    s_end_cb = cb;
}

/* 停止播放: 同时覆盖"启动中"与"播放中"。
 *   - s_stop=true 先置位, 任务在入口/每 64KB 读取/每帧都会看到;
 *   - 以 s_task==NULL 判定"任务已完全退出"(任务在结束回调之后才摘句柄);
 *   - 超时返回 ESP_ERR_TIMEOUT, 由调用方决定提示/重试, 不再假装成功。 */
esp_err_t video_play_stop(void)
{
    taskENTER_CRITICAL(&s_state_lock);
    s_stop = true;
    bool busy = (s_state != VIDEO_IDLE) || (s_task != NULL);
    taskEXIT_CRITICAL(&s_state_lock);
    if (!busy) return ESP_OK;

    int tries = 0;
    while (busy && tries < 50) {          /* 至多 1s */
        vTaskDelay(pdMS_TO_TICKS(20));
        taskENTER_CRITICAL(&s_state_lock);
        busy = (s_state != VIDEO_IDLE) || (s_task != NULL);
        taskEXIT_CRITICAL(&s_state_lock);
        tries++;
    }
    if (busy) {
        ESP_LOGW(TAG, "停止超时: 视频任务未在 1s 内退出(状态=%d)", (int)s_state);
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

bool video_is_playing(void)
{
    /* 启动中也算"播放中": UI 的开关不会在整读阶段误判为空闲而重复启动 */
    return video_state_get() != VIDEO_IDLE;
}

uint32_t video_get_total_frames(void)
{
    return s_total_frames;
}

uint32_t video_get_current_frame(void)
{
    return s_current_frame;
}

uint32_t video_get_fps(void)
{
    return s_fps_v;
}

void video_seek_frame(uint32_t frame)
{
    if (video_state_get() != VIDEO_PLAYING) return;
    /* 单次流式播放: 只支持前进 seek(快进跳帧不解码)。
     * 目标在当前帧之前时无法倒退, 视为无效(用户可重播实现倒退)。 */
    /* 临界区: 判断+写入原子化, 防止 emit_frame 在间隙清零 */
    taskENTER_CRITICAL(&s_seek_lock);
    if (s_total_frames > 0 && frame >= s_total_frames) {
        frame = s_total_frames - 1;
    }
    if ((int32_t)frame > (int32_t)s_current_frame) {
        s_seek_target = (int32_t)frame;
    }
    taskEXIT_CRITICAL(&s_seek_lock);
}

void video_seek_ratio(uint16_t permille)
{
    if (permille > 1000) permille = 1000;
    if (s_total_frames == 0) return;
    uint32_t tgt = (uint32_t)((uint64_t)s_total_frames * permille / 1000);
    video_seek_frame(tgt);
}

esp_err_t video_play_file(const char *path)
{
    if (path == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    /* 旧任务(启动中或播放中)必须先完全退出, 否则覆盖 s_task 会让两个任务
     * 共享 s_stop/s_vid_scaled (P1-09)。停止失败(超时)时拒绝启动, 把错误
     * 交给调用方, 绝不带着旧任务继续。 */
    if (video_has_task() || video_state_get() != VIDEO_IDLE) {
        esp_err_t err = video_play_stop();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "上一段视频未在限时内退出, 拒绝启动新任务: %s", path);
            return err;   /* ESP_ERR_TIMEOUT */
        }
    }

    char *pc = v_strdup(path);
    if (!pc) {
        return ESP_ERR_NO_MEM;
    }

    taskENTER_CRITICAL(&s_state_lock);
    s_stop  = false;
    s_state = VIDEO_STARTING;   /* 创建前就占用: 停止/再次启动都能看到 */
    s_task_gen++;               /* 新的一代: 旧任务退出时不会清新任务的状态 */
    uint32_t gen = s_task_gen;
    taskEXIT_CRITICAL(&s_state_lock);

    TaskHandle_t h = NULL;
    BaseType_t r = xTaskCreate(video_task, "video", 8192, pc, 5, &h);
    if (r != pdPASS) {
        taskENTER_CRITICAL(&s_state_lock);
        if (gen == s_task_gen) s_state = VIDEO_IDLE;
        taskEXIT_CRITICAL(&s_state_lock);
        free(pc);
        return ESP_ERR_NO_MEM;
    }

    /* 登记句柄(与任务退出共用同一临界区): 若任务已极快失败退出(请求停止/
     * 打不开文件), 状态已回到 IDLE, 不能再把已删除任务的句柄写回去。 */
    taskENTER_CRITICAL(&s_state_lock);
    if (gen == s_task_gen && s_state == VIDEO_STARTING) {
        s_task = h;
    }
    taskEXIT_CRITICAL(&s_state_lock);
    return ESP_OK;
}

esp_err_t video_play_frame(const char *path)
{
    if (path == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t *data = NULL;
    esp_jpeg_image_output_t out;
    memset(&out, 0, sizeof(out));

    esp_err_t ret = DecodeImg((char *)path, &data, &out);
    if (ret != ESP_OK || data == NULL) {
        ESP_LOGE(TAG, "解码失败: %s", path);
        if (data) free(data);
        return (ret == ESP_OK) ? ESP_FAIL : ret;
    }

    blit_to_safe_area((const uint16_t *)data, (int)out.width, (int)out.height);
    ESP_LOGI(TAG, "单帧上屏: %s (%dx%d)", path, out.width, out.height);

    free(data);
    return ESP_OK;
}

esp_err_t video_play_demo(void)
{
    /* 找 SD 卡上第一个 .avi / .mjpeg / .mjpg 视频 */
    char video_name[64] = {0};
    bool found = false;

    /* 本函数可能在 LVGL 线程被调用; 目录遍历同样属于卷访问, 必须与图传/
     * 图片解码/GIF 的 fatfs_lock 串行化(video_task 内部读文件已持锁)。 */
    fatfs_lock();
    DIR *dir = opendir(IMG_BASE_PATH);
    if (dir) {
        struct dirent *e;
        while ((e = readdir(dir)) != NULL) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            size_t L = strlen(e->d_name);
            if (L >= 4) {
                const char *ext = e->d_name + L - 4;
                if (!strcasecmp(ext, ".avi") || !strcasecmp(ext, ".mjpeg") ||
                    !strcasecmp(ext, ".mjpg")) {
                    strncpy(video_name, e->d_name, sizeof(video_name) - 1);
                    found = true;
                    break;
                }
            }
        }
        closedir(dir);
    }
    fatfs_unlock();

    if (!found) {
        ESP_LOGW(TAG, "SD 卡无视频(.avi/.mjpeg), demo 跳过 (放一个到 %s)", IMG_BASE_PATH);
        return ESP_ERR_NOT_FOUND;
    }

    char path[96];
    snprintf(path, sizeof(path), IMG_BASE_PATH "/%s", video_name);
    ESP_LOGI(TAG, "demo 播放: %s", path);
    return video_play_file(path);
}
