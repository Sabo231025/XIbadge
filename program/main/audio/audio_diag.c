/*
 * 音频隔离实验(可一键关闭, 见 audio_diag.h 的 AUDIO_DIAG_ENABLE)。
 *
 * 全部测试音频由设备本地生成, 不经过 BLE / App:
 *   前 1/3 时长: 440Hz 正弦; 后 2/3: 300Hz -> 3000Hz 线性扫频。
 * 每段 3s, 按 10ms 一块提交, 前 700ms 预灌(模拟 App 2.5× 预灌), 段间静音 1.2s。
 */
#include "audio_diag.h"

#include "audio.h"
#include "voice_loop.h"
#include "fatfs.h"
#include "gpio.h"

#include "esp_log.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if AUDIO_DIAG_ENABLE

static const char *TAG = "AUDIO_DIAG";

#define DIAG_SECONDS       3u
#define DIAG_RATE16        16000u
#define DIAG_RATE44        44100u
#define DIAG_BLOCK_MS      10u
#define DIAG_PREFILL_MS    700u
#define DIAG_GAP_MS        1200u
#define DIAG_BOOT_DELAY_MS 6000u
/* 喂块节奏: 预灌后按 2 倍实时喂(每 2 块歇 10ms)。若按 1 倍实时喂, 注入任务自身的
 * 循环开销会略慢于播放, 700ms lookahead 会被慢慢抽干 → 人为卡顿, 污染 A/B 听感。
 * 2 倍速时由 lookahead 背压自然限速, 环稳定在 700ms 左右, 播放无断点。 */
#define DIAG_FEED_BLOCKS_PER_TICK 2u
#define DIAG_WAV_PATH      IMG_BASE_PATH "/diag_tone.wav"

/* 绝对样本索引 -> 波形值(与块切分无关, 天然跨块连续) */
static int16_t diag_tone(uint32_t idx, uint32_t rate)
{
    const double pi = 3.14159265358979323846;
    double t = (double)idx / (double)rate;
    double phase;
    if (idx < rate) {                       /* 第 1 秒: 440Hz */
        phase = 2.0 * pi * 440.0 * t;
    } else {                                /* 后 2 秒: 300 -> 3000Hz 线性扫频 */
        double span = (double)(DIAG_SECONDS * rate - rate) / (double)rate;  /* 2s */
        double tt = t - 1.0;
        double f0 = 300.0;
        double f1 = 3000.0;
        double k = (f1 - f0) / span;
        phase = 2.0 * pi * (f0 * tt + 0.5 * k * tt * tt);
    }
    double v = sin(phase) * 0.85 * 32767.0;
    if (v > 32767.0) v = 32767.0;
    if (v < -32768.0) v = -32768.0;
    return (int16_t)v;
}

/* 提交一块 16k 单声道; 队列满(背压)最多重试 4s。成功即所有权转移。
 * 重试窗口必须长于"环内 lookahead 已满 + 播放器一次 1024 帧消费"的等待,
 * 否则本地注入会被误判为失败而提前截断(实测 1s 窗口会在第 158 块中断)。 */
static bool diag_push16(const int16_t *pcm, size_t frames)
{
    for (int i = 0; i < 800; i++) {
        esp_err_t r = voice_loop_play_pcm16(pcm, frames);
        if (r == ESP_OK) return true;
        if (r != ESP_ERR_INVALID_STATE) {
            ESP_LOGE(TAG, "play_pcm16 失败: %s", esp_err_to_name(r));
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    ESP_LOGE(TAG, "play_pcm16 背压超时(4s)");
    return false;
}

static bool diag_push44(const int16_t *pcm, size_t frames)
{
    for (int i = 0; i < 800; i++) {
        esp_err_t r = voice_loop_play_pcm44_stereo(pcm, frames);
        if (r == ESP_OK) return true;
        if (r != ESP_ERR_INVALID_STATE) {
            ESP_LOGE(TAG, "play_pcm44 失败: %s", esp_err_to_name(r));
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    ESP_LOGE(TAG, "play_pcm44 背压超时(4s)");
    return false;
}

static void diag_wait_idle(const char *name)
{
    int waited = 0;
    while (voice_loop_busy() && waited < 6000) {
        vTaskDelay(pdMS_TO_TICKS(50));
        waited += 50;
    }
    ESP_LOGI(TAG, "%s 收尾: 额外等待 %dms, busy=%d, PSRAM 空闲=%uKB",
             name, waited, (int)voice_loop_busy(),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
}

/* 16k 单声道 -> 重采样 -> I2S(与 AI 下行 TTS 完全相同的设备侧路径) */
static void diag_run_mono(const char *name, bool dac_once)
{
    const uint32_t rate = DIAG_RATE16;
    const size_t blk = rate / 100;                  /* 10ms = 160 样本 */
    const uint32_t nblk = DIAG_SECONDS * rate / blk;
    const uint32_t prefill_blk = DIAG_PREFILL_MS / DIAG_BLOCK_MS;

    audio_debug_set_dac_cfg_once(dac_once);
    uint32_t cfg0 = audio_debug_dac_cfg_count();
    ESP_LOGW(TAG, "==== %s 开始: 16k 单声道 -> 重采样 44.1k -> I2S | DAC 配置=%s | 音量=%u ====",
             name, dac_once ? "本会话只配一次" : "每片都配(产品默认)",
             (unsigned)audio_get_beep_volume());

    uint32_t ok = 0;
    for (uint32_t b = 0; b < nblk; b++) {
        int16_t *pcm = heap_caps_malloc(blk * sizeof(int16_t),
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (pcm == NULL) {
            ESP_LOGE(TAG, "%s 分配块失败(第 %u 块)", name, (unsigned)b);
            break;
        }
        for (size_t i = 0; i < blk; i++) {
            pcm[i] = diag_tone(b * (uint32_t)blk + (uint32_t)i, rate);
        }
        if (!diag_push16(pcm, blk)) {
            free(pcm);
            break;
        }
        ok++;
        if (b >= prefill_blk && (b % DIAG_FEED_BLOCKS_PER_TICK) == (DIAG_FEED_BLOCKS_PER_TICK - 1)) {
            vTaskDelay(pdMS_TO_TICKS(DIAG_BLOCK_MS));
        }
    }
    voice_loop_dl_stream_end();
    ESP_LOGI(TAG, "%s 提交完成: %u/%u 块", name, (unsigned)ok, (unsigned)nblk);
    diag_wait_idle(name);
    ESP_LOGI(TAG, "%s 结束: ES8311 配置次数=%u (本段)",
             name, (unsigned)(audio_debug_dac_cfg_count() - cfg0));
}

/* 44.1k 立体声直通(不经重采样) */
static void diag_run_stereo44(const char *name)
{
    const uint32_t rate = DIAG_RATE44;
    const size_t blk = rate / 100;                  /* 10ms = 441 帧 */
    const uint32_t nblk = DIAG_SECONDS * rate / blk;
    const uint32_t prefill_blk = DIAG_PREFILL_MS / DIAG_BLOCK_MS;

    audio_debug_set_dac_cfg_once(false);
    uint32_t cfg0 = audio_debug_dac_cfg_count();
    ESP_LOGW(TAG, "==== %s 开始: 44.1k 立体声直通 -> I2S(不重采样) | DAC 配置=每片都配 ====",
             name);

    uint32_t ok = 0;
    for (uint32_t b = 0; b < nblk; b++) {
        int16_t *pcm = heap_caps_malloc(blk * 2 * sizeof(int16_t),
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (pcm == NULL) {
            ESP_LOGE(TAG, "%s 分配块失败(第 %u 块)", name, (unsigned)b);
            break;
        }
        for (size_t i = 0; i < blk; i++) {
            int16_t v = diag_tone(b * (uint32_t)blk + (uint32_t)i, rate);
            pcm[i * 2]     = v;
            pcm[i * 2 + 1] = v;
        }
        if (!diag_push44(pcm, blk)) {
            free(pcm);
            break;
        }
        ok++;
        if (b >= prefill_blk && (b % DIAG_FEED_BLOCKS_PER_TICK) == (DIAG_FEED_BLOCKS_PER_TICK - 1)) {
            vTaskDelay(pdMS_TO_TICKS(DIAG_BLOCK_MS));
        }
    }
    voice_loop_dl_stream_end();
    ESP_LOGI(TAG, "%s 提交完成: %u/%u 块", name, (unsigned)ok, (unsigned)nblk);
    diag_wait_idle(name);
    ESP_LOGI(TAG, "%s 结束: ES8311 配置次数=%u (本段)",
             name, (unsigned)(audio_debug_dac_cfg_count() - cfg0));
}

/* 设备本地生成 44.1k 立体声 WAV 到 SD 卡, 再用已知良好的文件通路播放 */
static bool diag_write_wav(const char *path)
{
    const uint32_t frames = DIAG_SECONDS * DIAG_RATE44;
    const uint32_t data_bytes = frames * 4;
    int16_t *pcm = heap_caps_malloc(data_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (pcm == NULL) {
        ESP_LOGE(TAG, "WAV 缓冲分配失败(%u 字节)", (unsigned)data_bytes);
        return false;
    }
    for (uint32_t i = 0; i < frames; i++) {
        int16_t v = diag_tone(i, DIAG_RATE44);
        pcm[i * 2]     = v;
        pcm[i * 2 + 1] = v;
    }

    uint8_t hdr[44];
    uint32_t riff_size = 36u + data_bytes;
    memcpy(hdr + 0,  "RIFF", 4);
    hdr[4]  = (uint8_t)(riff_size & 0xFF);
    hdr[5]  = (uint8_t)((riff_size >> 8) & 0xFF);
    hdr[6]  = (uint8_t)((riff_size >> 16) & 0xFF);
    hdr[7]  = (uint8_t)((riff_size >> 24) & 0xFF);
    memcpy(hdr + 8,  "WAVE", 4);
    memcpy(hdr + 12, "fmt ", 4);
    hdr[16] = 16; hdr[17] = 0; hdr[18] = 0; hdr[19] = 0;   /* fmt 块大小 */
    hdr[20] = 1;  hdr[21] = 0;                             /* PCM */
    hdr[22] = 2;  hdr[23] = 0;                             /* 立体声 */
    hdr[24] = (uint8_t)(DIAG_RATE44 & 0xFF);
    hdr[25] = (uint8_t)((DIAG_RATE44 >> 8) & 0xFF);
    hdr[26] = 0; hdr[27] = 0;
    uint32_t byte_rate = DIAG_RATE44 * 4;
    hdr[28] = (uint8_t)(byte_rate & 0xFF);
    hdr[29] = (uint8_t)((byte_rate >> 8) & 0xFF);
    hdr[30] = (uint8_t)((byte_rate >> 16) & 0xFF);
    hdr[31] = (uint8_t)((byte_rate >> 24) & 0xFF);
    hdr[32] = 4; hdr[33] = 0;                              /* block align */
    hdr[34] = 16; hdr[35] = 0;                             /* 16bit */
    memcpy(hdr + 36, "data", 4);
    hdr[40] = (uint8_t)(data_bytes & 0xFF);
    hdr[41] = (uint8_t)((data_bytes >> 8) & 0xFF);
    hdr[42] = (uint8_t)((data_bytes >> 16) & 0xFF);
    hdr[43] = (uint8_t)((data_bytes >> 24) & 0xFF);

    bool ok = false;
    if (fatfs_lock_timeout(3000)) {
        FILE *f = fopen(path, "wb");
        if (f != NULL) {
            size_t w1 = fwrite(hdr, 1, sizeof(hdr), f);
            size_t w2 = fwrite(pcm, 1, data_bytes, f);
            int ce = fclose(f);
            ok = (w1 == sizeof(hdr) && w2 == data_bytes && ce == 0);
            if (!ok) {
                ESP_LOGE(TAG, "WAV 写入不完整: hdr=%u/%u data=%u/%u fclose=%d",
                         (unsigned)w1, (unsigned)sizeof(hdr), (unsigned)w2,
                         (unsigned)data_bytes, ce);
            }
        } else {
            ESP_LOGE(TAG, "WAV 打开失败: %s", path);
        }
        fatfs_unlock();
    } else {
        ESP_LOGE(TAG, "WAV 写入等文件系统锁超时");
    }
    free(pcm);
    return ok;
}

static void diag_run_wav(void)
{
    ESP_LOGW(TAG, "==== T4 开始: SD WAV(设备生成 44.1k 立体声) -> audio_play_file ====");
    if (!fatfs_is_mounted()) {
        ESP_LOGW(TAG, "T4 跳过: SD 卡未挂载");
        return;
    }
    if (!diag_write_wav(DIAG_WAV_PATH)) {
        ESP_LOGW(TAG, "T4 跳过: 测试 WAV 写入失败");
        return;
    }
    ESP_LOGI(TAG, "T4 测试文件已写入: %s", DIAG_WAV_PATH);
    esp_err_t r = audio_play_file(DIAG_WAV_PATH);
    if (r != ESP_OK) {
        ESP_LOGE(TAG, "T4 audio_play_file 失败: %s", esp_err_to_name(r));
    }
    ESP_LOGI(TAG, "T4 结束: result=%s", esp_err_to_name(r));
    /* audio_play_file 是异步排队: 文件必须留到播放结束再删, 否则音频任务读不到
     * (上一轮实测删除过早 → ESP_ERR_NOT_FOUND, 只播了默认提示音)。 */
    vTaskDelay(pdMS_TO_TICKS(5000));
    remove(DIAG_WAV_PATH);
    ESP_LOGI(TAG, "T4 测试文件已删除");
}

static void audio_diag_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(DIAG_BOOT_DELAY_MS));

    ESP_LOGW(TAG, "实验开始(每段 3s: 前 1s 440Hz + 后 2s 300→3000Hz 扫频; 段间静音 1.2s)");
    ESP_LOGI(TAG, "启动基线: PSRAM 空闲=%uKB, 内部空闲=%uKB",
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));

    diag_run_mono("T1", false);
    vTaskDelay(pdMS_TO_TICKS(DIAG_GAP_MS));
    diag_run_mono("T2", true);
    vTaskDelay(pdMS_TO_TICKS(DIAG_GAP_MS));
    diag_run_stereo44("T3");
    vTaskDelay(pdMS_TO_TICKS(DIAG_GAP_MS));
    diag_run_wav();

    ESP_LOGW(TAG, "实验结束: T1/T2=16k 重采样(T1 每片配 DAC, T2 会话只配一次), "
                  "T3=44.1k 直通, T4=SD 文件; 请按段反馈听感");
    vTaskDelete(NULL);
}

void audio_diag_start(void)
{
    static bool s_started = false;
    if (s_started) return;
    s_started = true;
    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(
        audio_diag_task, "audio_diag", 8 * 1024, NULL, 5, NULL, 1,
        MALLOC_CAP_SPIRAM);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "实验任务创建失败");
    }
}

#else  /* AUDIO_DIAG_ENABLE == 0: 实验代码不编译, 产品行为不变 */

void audio_diag_start(void)
{
}

#endif /* AUDIO_DIAG_ENABLE */
