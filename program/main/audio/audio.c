#include "audio.h"
#include "gpio.h"
#include "fatfs.h"

#include "nvs.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "driver/i2s_std.h"
#include "driver/i2c.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include <math.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

/* dr_mp3: 单头文件 MP3 解码器(public domain / MIT-0)。
 * 必须在且仅在一个 .c 里先 define DR_MP3_IMPLEMENTATION 再 include, 否则链接期缺实现。
 * 选在 audio.c: 音频解码集中在此, 且本文件已有 I2S/PA 播放基础设施可复用。 */
#define DR_MP3_IMPLEMENTATION
#include "dr_mp3.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846f
#endif

static const char *TAG = "AUDIO";

/* 前置声明: audio_init 打印开机曲线值, 定义在文件后部 */
static float audio_vol_curve(uint8_t vol);

/* I2S 标准通道句柄 (TX, MCU->Codec DSDIN) */
static i2s_chan_handle_t s_i2s_tx_handle = NULL;
/* I2S 标准通道句柄 (RX, Codec->MCU ASDOUT, 仅在 audio_init_mic() 后启用) */
static i2s_chan_handle_t s_i2s_rx_handle = NULL;

/* ---------------- ES8311 寄存器读写 ---------------- */
static esp_err_t es8311_write_reg(uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = {reg, val};
    i2c_cmd_handle_t cmd = i2c_cmd_link_create();
    if (cmd == NULL) return ESP_ERR_NO_MEM;   /* 内存不足: 本寄存器写入失败好过 NULL 崩溃 */
    i2c_master_start(cmd);
    i2c_master_write_byte(cmd, (ES8311_I2C_ADDR << 1) | I2C_MASTER_WRITE, true);
    i2c_master_write(cmd, buf, sizeof(buf), true);
    i2c_master_stop(cmd);
    esp_err_t ret = i2c_master_cmd_begin(I2C_MASTER_NUM, cmd, pdMS_TO_TICKS(100));
    i2c_cmd_link_delete(cmd);
    return ret;
}

/* ES8311 寄存器读(Repeated Start 时序): 播放序列需要"读-改-写" 0x0D 时用 */
static esp_err_t es8311_read_reg(uint8_t reg, uint8_t *val)
{
    if (val == NULL) return ESP_ERR_INVALID_ARG;
    *val = 0;
    i2c_cmd_handle_t cmd = i2c_cmd_link_create();
    if (cmd == NULL) return ESP_ERR_NO_MEM;   /* 内存不足: 读失败好过 NULL 崩溃 */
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

/* 寄存器全量 dump (0x00~0x45 + 芯片 ID): 开机一次, 供远程排查"写进去没生效" */
static void es8311_dump_regs(const char *when)
{
    ESP_LOGI(TAG, "ES8311 寄存器 dump (%s):", when);
    for (uint8_t base = 0x00; base <= 0x40; base += 8) {
        char line[48];
        int off = snprintf(line, sizeof(line), "  %02X:", base);
        for (uint8_t r = base; r < base + 8 && r <= 0x45; r++) {
            uint8_t v = 0;
            if (es8311_read_reg(r, &v) == ESP_OK) {
                off += snprintf(line + off, sizeof(line) - off, " %02X", v);
            } else {
                off += snprintf(line + off, sizeof(line) - off, " --");
            }
        }
        ESP_LOGI(TAG, "%s", line);
    }
    uint8_t id1 = 0, id2 = 0;
    if (es8311_read_reg(0xFD, &id1) == ESP_OK && es8311_read_reg(0xFE, &id2) == ESP_OK) {
        ESP_LOGI(TAG, "  chip ID: %02X %02X (期望 83 11)", id1, id2);
    } else {
        ESP_LOGE(TAG, "  chip ID 读取失败 (I2C 读通路异常)");
    }
}

/* ES8311 基础初始化序列。
 * 寄存器语义以官方 datasheet(Rev 10.0, 2021-01) 为准, 时钟/上电取值与乐鑫官方
 * esp-bsp es8311 驱动逐项对齐(该驱动在 Korvo-2 等量产板上验证过)。
 * 历史教训: 旧实现按猜错的寄存器表写 0x2B/0x2F(实为 ADCEQ 系数), 且从未写过
 * 0x12(PDN_DAC, 默认=断电) / 0x13(HP 驱动输出, 默认关) / 0x32(DAC 音量, 默认
 * -95.5dB), 0x01 写 0x30 又漏掉 DAC 时钟位 —— I2S 写入一切正常但 DAC 根本没开机。
 * 时钟: MCLK=256*fs(44.1k→11.2896MHz), 系数取官方 coeff_div 256 行:
 *   REG02=0x00(预分频1/倍频1) REG03/04=0x10(OSR=64fs 单速) REG05=0x00(mclk 不分频) */
static esp_err_t es8311_init(void)
{
    esp_err_t ret;

    /* 0x00: 复位 → 等 20ms(官方要求) → 解复位 → CSM_ON=1 芯片状态机上电
     * (bit7 CSM_ON 默认 0 = 状态机 power down, 不写芯片不进工作态) */
    ret = es8311_write_reg(0x00, 0x1F); if (ret) return ret;
    vTaskDelay(pdMS_TO_TICKS(20));
    ret = es8311_write_reg(0x00, 0x00); if (ret) return ret;
    ret = es8311_write_reg(0x00, 0x80); if (ret) return ret;

    /* 0x01 时钟管理: MCLK/BCLK/CLKADC/CLKDAC/ANACLK_ADC/ANACLK_DAC 全部打开。
     * 旧值 0x30 把 CLKDAC_ON/ANACLKDAC_ON 清成了 0 → DAC 无时钟。 */
    ret = es8311_write_reg(0x01, 0x3F); if (ret) return ret;
    /* 0x02~0x05 时钟系数 (官方 coeff_div 256fs 行) */
    ret = es8311_write_reg(0x02, 0x00); if (ret) return ret;
    ret = es8311_write_reg(0x03, 0x10); if (ret) return ret;  /* ADC OSR=16 → 64*fs 单速 */
    ret = es8311_write_reg(0x04, 0x10); if (ret) return ret;  /* DAC OSR=16 → 64*fs */
    ret = es8311_write_reg(0x05, 0x00); if (ret) return ret;  /* adc/dac_mclk = dig_mclk */
    /* 0x09/0x0A 串行数据口: 16-bit(bit4:2=3) + I2S 格式(bit1:0=0)。
     * 默认 24-bit 与实际 16-bit 不符(MSB 对齐侥幸可用), 显式写正确值。 */
    ret = es8311_write_reg(0x09, 0x0C); if (ret) return ret;
    ret = es8311_write_reg(0x0A, 0x0C); if (ret) return ret;
    /* 0x0D/0x0E 模拟上电(官方值): PDN_ANA/BIAS 全清 + VMID 启动充电; PGA/ADC 调制器开 */
    ret = es8311_write_reg(0x0D, 0x01); if (ret) return ret;
    ret = es8311_write_reg(0x0E, 0x02); if (ret) return ret;
    /* ★ 0x12: bit1 PDN_DAC=0 → DAC 上电(默认 1=断电, 不写它 DAC 永远是关的) */
    ret = es8311_write_reg(0x12, 0x00); if (ret) return ret;
    /* ★ 0x13: bit4 HPSW=1 → 输出使能到 HP 驱动(默认 0x40 未使能) */
    ret = es8311_write_reg(0x13, 0x10); if (ret) return ret;
    /* 0x1C/0x37: 官方值(ADC EQ 旁路+数字域直流消除; DAC EQ 旁路) */
    ret = es8311_write_reg(0x1C, 0x6A); if (ret) return ret;
    ret = es8311_write_reg(0x37, 0x08); if (ret) return ret;
    /* ★ 0x32 DAC 音量: 0xBF = 0dB(默认 0x00 = -95.5dB ≈ 数字静音)。
     * 0x31 的 DSM/DEM mute 位默认即不静音, 播放路径由 dac_power_on 再保险写一次。 */
    ret = es8311_write_reg(0x32, 0xBF); if (ret) return ret;

    /* 写后回读校验: 防止"写成功但芯片没吃进去"的静默失败 */
    static const struct { uint8_t reg; uint8_t expect; const char *name; } checks[] = {
        { 0x01, 0x3F, "全时钟开" },
        { 0x09, 0x0C, "SDP IN 16bit" },
        { 0x0A, 0x0C, "SDP OUT 16bit" },
        { 0x0D, 0x01, "模拟上电" },
        { 0x0E, 0x02, "PGA/ADC调制器" },
        { 0x12, 0x00, "DAC上电" },
        { 0x13, 0x10, "HP驱动输出" },
        { 0x32, 0xBF, "DAC音量0dB" },
        { 0x37, 0x08, "DAC EQ旁路" },
    };
    for (size_t i = 0; i < sizeof(checks) / sizeof(checks[0]); i++) {
        uint8_t v = 0;
        if (es8311_read_reg(checks[i].reg, &v) != ESP_OK) {
            ESP_LOGE(TAG, "ES8311 0x%02X(%s) 回读失败(I2C 读通路异常)",
                     checks[i].reg, checks[i].name);
            return ESP_ERR_INVALID_RESPONSE;
        }
        if (v != checks[i].expect) {
            ESP_LOGE(TAG, "ES8311 0x%02X(%s) 校验不符: 期望 0x%02X 实读 0x%02X",
                     checks[i].reg, checks[i].name, checks[i].expect, v);
            return ESP_ERR_INVALID_RESPONSE;
        }
    }
    ESP_LOGI(TAG, "ES8311 初始化完成, %u 项关键寄存器回读一致 (I2C 0x%02X)",
             (unsigned)(sizeof(checks) / sizeof(checks[0])), ES8311_I2C_ADDR);
    es8311_dump_regs("init 后");
    return ESP_OK;
}

/* ---------------- I2S 通道配置 ---------------- */
static esp_err_t i2s_init_std(void)
{
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    /* 10×240 帧 ≈ 54ms 深度(原 6 描述符仅 ~32ms): LVGL/GIF 解码等瞬时占用 CPU/
     * PSRAM 总线时, 32ms 一次慢顿就是一次可听见的爆音, 加深到 ~54ms 吸收短时抖动。 */
    chan_cfg.dma_desc_num  = 10;
    chan_cfg.dma_frame_num = 240;
    /* TX (MCU→Codec DSDIN,播放) + RX (Codec→MCU ASDOUT,录音) 同时创建,
     * 共享同一组 BCLK/LRCK(标准模式下 I2S 全双工,同一组位时钟承载 DOUT 和 DIN)。 */
    esp_err_t ret = i2s_new_channel(&chan_cfg, &s_i2s_tx_handle, &s_i2s_rx_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "I2S 新建通道失败: %s", esp_err_to_name(ret));
        return ret;
    }

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(44100),
        .slot_cfg = I2S_STD_MSB_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = PIN_I2S_MCLK,
            .bclk = PIN_I2S_BCLK,
            .ws   = PIN_I2S_LRCK,
            .dout = PIN_I2S_DO,
            .din  = PIN_I2S_DI,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv   = false,
            },
        },
    };
    /* MCLK = 256 * LRCK (44.1k -> 11.2896MHz), 由标准配置自动推导 */
    std_cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;

    /* TX 通道初始化 */
    ret = i2s_channel_init_std_mode(s_i2s_tx_handle, &std_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "I2S TX 通道初始化失败: %s", esp_err_to_name(ret));
        return ret;
    }
    /* RX 通道同样初始化(共享 BCLK/WS;Codec 在 Slave 模式下持续提供 BCLK/WS,
     * 因此 RX 与 TX 共存不会产生时钟竞争)。RX 保持 enable_off(按需在 audio_init_mic 中打开)。 */
    ret = i2s_channel_init_std_mode(s_i2s_rx_handle, &std_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "I2S RX 通道初始化失败: %s", esp_err_to_name(ret));
        return ret;
    }

    ESP_LOGI(TAG, "I2S 初始化完成 (MCLK=%d BCLK=%d LRCK=%d DOUT=%d DIN=%d)",
             PIN_I2S_MCLK, PIN_I2S_BCLK, PIN_I2S_LRCK, PIN_I2S_DO, PIN_I2S_DI);
    return ESP_OK;
}

/* ---------------- PA (NS4150B) 控制 ---------------- */

/* P1-11: 功放改为"播放会话级"开关。
 * 历史问题: 手机把 TTS 切成 20ms 一段逐段下发, audio_play_pcm 每段都
 * PA 开 → I2S 写 → vTaskDelay(30ms) → PA 关。消费 30ms/段 > 生产 20ms/段,
 * 8 深队列必然溢出丢段; 每段的开关还伴随功放瞬态爆音。
 * 现在: 首段开 PA 后保持; 段间不再阻塞(I2S 写入节奏由 i2s_channel_write
 * 自身的 DMA 阻塞决定); 末段写完只启动空闲定时器, 超时才关 PA。
 * 400ms 取值依据: I2S DMA 队列 10 × 240 帧 ≈ 54ms, 单片上限 4KB ≈ 23ms,
 * 关断必须晚于两者之和; 400ms 留约 4 倍余量, 也让句内自然停顿(<400ms)
 * 不触发开关动作(开关本身就有可闻瞬态)。 */
#define AUDIO_PCM_PA_IDLE_MS  400
static esp_timer_handle_t s_pcm_pa_timer = NULL;   /* 懒创建(见 session_start) */

static void audio_pcm_pa_idle_cb(void *arg)
{
    (void)arg;
    audio_pa_enable(false);
}

/* 记录上次写入电平: TTS 连续分段每 20ms 会重发一次"开", 但只有真正
 * 0→1 / 1→0 的跳变才打日志, 否则串口会被每段一条的 PA 日志淹没。 */
static int s_pa_level = -1;

/* ---------------- 音频输出互斥 (P2-33) ----------------
 * 背景: 旧实现没有任何串行化, beep / WAV / MP3 / TTS 四条路径都可能同时
 * i2s_channel_write 同一个 TX 通道, 两段采样流交织成杂音; 且
 * i2s_tx_ensure_started() 的静态标志本身无锁, 两个任务首次并发使能时,
 * 后到者会拿到 ESP_ERR_INVALID_STATE 并被当成失败 → 提示音静默。
 * 这里用一把递归互斥量把"一次播放会话"串起来:
 *   - 文件播放/自检: 从解析前持有到播完(含功放关断), 整段独占;
 *   - TTS PCM: 按 20ms 片持有, 与手机分段下发的模型一致;
 *   - beep: 从写 I2S 持有到等完尾部送出。
 * 递归而非普通二值锁: 文件播放失败会在同一任务内回落到 audio_play_beep(),
 * 普通锁会自锁死; 递归锁允许同一任务重入, 跨任务仍互斥。
 * 不包 audio_stop(): 它是"打断者", 必须能在播放任务持锁期间立刻置位中止
 * 标志并静音功放, 若先抢锁就会等整段播完才生效, 取消语义失效。 */
static SemaphoreHandle_t s_out_mutex = NULL;
#define AUDIO_OUT_WAIT_FOREVER  0xFFFFFFFFu
#define AUDIO_BEEP_LOCK_MS      1000u   /* 等不到就跳过提示音, 不让 LVGL/BLE 线程久等 */
#define AUDIO_PCM_LOCK_MS       2000u   /* 一片 TTS 等不到锁就丢这片, 避免拖着语音任务 */

static bool audio_out_take(uint32_t timeout_ms)
{
    if (s_out_mutex == NULL) return true;   /* 建锁失败/未初始化: 退化为不串行(保可用性) */
    TickType_t ticks = (timeout_ms == AUDIO_OUT_WAIT_FOREVER)
                       ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    return xSemaphoreTakeRecursive(s_out_mutex, ticks) == pdTRUE;
}

static void audio_out_give(void)
{
    if (s_out_mutex) xSemaphoreGiveRecursive(s_out_mutex);
}

void audio_pa_enable(bool enable)
{
    int level = enable ? 1 : 0;
    bool changed = (level != s_pa_level);
    s_pa_level = level;
    /* 任何播放路径主动开 PA 都视为新一轮播放: 取消 TTS 会话遗留的关断计划,
     * 避免 400ms 后把正在播放的提示音/MP3 误关掉。 */
    if (enable && s_pcm_pa_timer) esp_timer_stop(s_pcm_pa_timer);
    gpio_set_level(PIN_PA_CTRL, level);
    if (changed) {
        ESP_LOGI(TAG, "功放 CTRL(GPIO%d) -> %d", PIN_PA_CTRL, level);
    }
}

/* 一段 TTS 开始: 保证 PA 已开, 并取消上一段留下的关断计划。
 * 返回 false 表示定时器不可用, 调用方结束时会走"延时 80ms 再关"的兜底。 */
static bool audio_pcm_pa_session_start(void)
{
    if (s_pcm_pa_timer == NULL) {
        const esp_timer_create_args_t targs = {
            .callback = &audio_pcm_pa_idle_cb,
            .name = "tts_pa",
        };
        if (esp_timer_create(&targs, &s_pcm_pa_timer) != ESP_OK) {
            s_pcm_pa_timer = NULL;
            ESP_LOGW(TAG, "TTS 功放空闲定时器创建失败, 回退为播完即关");
            return false;
        }
    }
    esp_timer_stop(s_pcm_pa_timer);   /* 会话续播: 取消上次的关断计划 */
    audio_pa_enable(true);            /* 幂等: 电平已为 1 时不产生开关动作 */
    return true;
}

/* 一段 TTS 结束: 不再固定阻塞 30ms, 交给空闲定时器延时关断。
 * 定时器不可用时才回退到"等 DMA 尾部(~80ms)再关"的保守路径。 */
static void audio_pcm_pa_session_end(void)
{
    if (s_pcm_pa_timer == NULL) {
        vTaskDelay(pdMS_TO_TICKS(80));
        audio_pa_enable(false);
        return;
    }
    esp_timer_stop(s_pcm_pa_timer);
    esp_timer_start_once(s_pcm_pa_timer, (uint64_t)AUDIO_PCM_PA_IDLE_MS * 1000);
}

/* 播放中止标志: audio_stop() 置位, 播放循环在写下一片之前检测到即退出。
 *
 * 必要性: 播放循环原本是一次 i2s_channel_write(..., 30000ms 超时) 的整段写,
 *        期间没有任何出口 —— 想"刷卡中途取消"根本打断不了。
 *        改成 4KB 分片写 + 每片前检查标志后, 中止延迟 ≤ 单片超时(1s)。
 *
 * 并发: 只有一个写者(NFC 任务 / worker), 读者是置位方, 故 volatile 足够,
 *        不需要加锁(加锁反而会把 abort 卡在持锁的播放循环之外)。 */
static volatile bool s_tx_abort = false;
/* TTS 下行(audio_play_pcm)专用的中止标志: 与文件播放(s_tx_abort)分离,
 * 避免刷卡音频打断 TTS 时两条任务链互相清/置同一标志导致串音 */
static volatile bool s_pcm_abort = false;

/* PSRAM 暂存缓冲(懒分配, 各播放路径专用不复用): 内部堆 250KB 被
 * BT/WiFi/LVGL 占满(实测空闲仅 10KB), 几 KB 的静态缓冲都是压垮骆驼的稻草
 * —— 曾致打开功能列表滚动时 i2c 命令链分配失败 → NFC 任务崩溃重启。 */
static int16_t *audio_psram_stage(const char *owner, size_t bytes)
{
    int16_t *p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
    if (p == NULL) p = malloc(bytes);
    ESP_LOGI(TAG, "音频暂存缓冲(%s, %uB) -> %s", owner,
             (unsigned)bytes, p ? "已分配" : "失败");
    return p;
}
/* 音量静态缓存: NVS 读会走 esp_flash_read → 禁用缓存窗口, 断言要求
 * "发起 flash 操作的任务栈不在 PSRAM"。音频任务在内部 RAM 不足时栈会
 * 回退 PSRAM, 此时播放路径里读 NVS 即触发 cache_utils.c:127 断言重启
 * (实测: 播 MP3 必现)。缓存仅在 audio_init(主任务, 内部栈)填充一次,
 * 设置页改音量经 audio_set_beep_volume() 同步, 播放路径只访问内存。 */
static uint8_t s_beep_vol_cache = 50;



/* ---- 专用音频播放任务 ----
 * 刷卡触发音频播放时, NFC 任务只负责"解析路径 + 入队"(见 audio_play_file), 真正的
 * MP3/WAV 解码与 I2S 写入在独立任务里完成。原因: FATFS/SDMMC/dr_mp3 的调用链很深,
 * 曾在 NFC 任务上即便给了 32KB 栈仍栈溢出 PANIC(vApplicationStackOverflowHook),
 * 溢出还顺带踩坏 I2S RX 的队列句柄, 触发 xQueueIsQueueFullFromISR 断言。把重活挪到
 * 专属大栈任务后, NFC 任务只做轻量的 NFC 轮询 + 切图, 彻底规避该崩溃。
 *
 * 栈必须放内部 RAM: IDF 不支持在 flash 写操作(缓存禁用窗口)期间访问 PSRAM 栈
 * (FREERTOS_TASK_CREATE_ALLOW_EXT_MEM Kconfig help: "only ... never accessed
 * while the cache is disabled"), 否则触发 LoadStoreError → Guru Meditation 重启。
 * 此前用 MALLOC_CAP_SPIRAM 建 64KB PSRAM 栈, 播放期间任一任务做 NVS 写
 * (nvs_change_img/亮度/凭证保存)都可能命中该窗口 → "播几秒后随机重启"。
 * 优先 64KB 内部栈, 放不下降到 32KB, 再不行才退回 PSRAM(带告警保可用性)。
 * 固定绑核 1: 核 0 跑 WiFi/BT 控制器, 解码任务落在核 0 会被高频抢占造成
 * I2S 欠载 → 可听见的卡顿。 */
#define AUDIO_TASK_STACK  (64 * 1024)          /* 64KB, 优先内部 RAM */
#define AUDIO_TASK_PRIO   (5)
typedef struct {
    char path[128];
} audio_req_t;
static QueueHandle_t s_audio_req_q = NULL;
static TaskHandle_t  s_audio_task_h = NULL;
static void audio_playback_task(void *arg);

/* 按内存策略逐级尝试创建音频任务, 全部失败返回 pdFAIL */
static BaseType_t audio_task_create(void)
{
    static const struct {
        configSTACK_DEPTH_TYPE stack;
        UBaseType_t caps;
    } attempts[] = {
        /* PSRAM 栈优先: 内部 RAM(BT+WiFi+LVGL 已占 ~250KB)塞不下 64KB 栈,
         * 硬塞会把内部堆顶到 0 → 其他任务连几十字节的 i2c 命令链都分不出
         * (实测: 打开功能列表滚动时 i2c malloc error ×4 → NFC 任务崩溃重启)。
         * PSRAM 栈现在是安全的 —— 音频任务已不再发起任何 flash 操作
         * (音量走 audio_init 缓存, SD 走 SPI 不禁缓存), cache 禁用窗口的
         * 断言只在"PSRAM 栈任务自己发起 flash 操作"时触发。 */
        { AUDIO_TASK_STACK,        MALLOC_CAP_SPIRAM },
        { AUDIO_TASK_STACK / 2,    MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT },
    };
    for (size_t i = 0; i < sizeof(attempts) / sizeof(attempts[0]); i++) {
        BaseType_t t = xTaskCreatePinnedToCoreWithCaps(
            audio_playback_task, "audio_pb", attempts[i].stack, NULL,
            AUDIO_TASK_PRIO, &s_audio_task_h, 1, attempts[i].caps);
        if (t == pdPASS) {
            ESP_LOGI(TAG, "音频任务已创建: 栈 %uKB %s, 绑核 1",
                     (unsigned)(attempts[i].stack / 1024),
                     (attempts[i].caps & MALLOC_CAP_SPIRAM) ? "PSRAM" : "内部 RAM");
            return pdPASS;
        }
    }
    return pdFAIL;
}

void audio_stop(void)
{
    s_tx_abort = true;
    s_pcm_abort = true;
    audio_pa_enable(false);   /* 立刻静音, 不等循环走到检查点 */
    if (s_audio_req_q) xQueueReset(s_audio_req_q);  /* 丢弃队列中待播请求 */
}

/* ---------------- 对外 API ---------------- */
esp_err_t audio_init(void)
{
    esp_err_t ret;

    /* 音量缓存预热: 此处运行在 main 任务(内部栈), 读 NVS 安全。
     * 此后播放路径一律走 s_beep_vol_cache, 不再触碰 NVS/flash。 */
    {
        nvs_handle_t h;
        uint16_t v = 50;
        bool nvs_ok = (nvs_open("settings", NVS_READWRITE, &h) == ESP_OK);
        if (nvs_ok) {
            if (nvs_get_u16(h, "beep_vol", &v) == ESP_OK && v <= 100) {
                s_beep_vol_cache = (uint8_t)v;
            }
            /* 第二十节 一次性修复: P2-30 曾把 PRESS_LOST 当保存点, 把滚动抢占瞬间的
             * 临时值(常见 0)持久化, 造成"重启后音量 0%"且刷卡静音。用独立标记键
             * vol_fix 只修一次; 修复后 0 仍是合法静音档并正常持久化。 */
            uint8_t fixed = 0;
            if (nvs_get_u8(h, "vol_fix", &fixed) != ESP_OK || fixed != 1) {
                if (s_beep_vol_cache == 0) {
                    s_beep_vol_cache = 50;
                    ESP_LOGW(TAG, "音量一次性修复: 历史持久值 0 -> 默认 50");
                }
                esp_err_t s1 = nvs_set_u16(h, "beep_vol", (uint16_t)s_beep_vol_cache);
                esp_err_t s2 = nvs_set_u8(h, "vol_fix", 1);
                esp_err_t c1 = nvs_commit(h);
                if (s1 != ESP_OK || s2 != ESP_OK || c1 != ESP_OK) {
                    ESP_LOGW(TAG, "音量迁移写入失败: set_u16=%s set_u8=%s commit=%s",
                             esp_err_to_name(s1), esp_err_to_name(s2), esp_err_to_name(c1));
                }
            }
            nvs_close(h);
        }
        ESP_LOGI(TAG, "开机音量: NVS=%s 值=%u 应用=%u 曲线=%.3f",
                 nvs_ok ? "OK" : "打开失败", (unsigned)v,
                 (unsigned)s_beep_vol_cache,
                 (double)audio_vol_curve(s_beep_vol_cache));
    }

    /* P2-33: 音频输出互斥锁。必须在任何播放路径/音频任务启动之前创建。 */
    if (s_out_mutex == NULL) {
        s_out_mutex = xSemaphoreCreateRecursiveMutex();
        if (s_out_mutex == NULL) {
            ESP_LOGW(TAG, "音频输出互斥锁创建失败, 多任务播放将不串行");
        }
    }

    /* PA 使能脚: 默认输出低 (静音/断电)。
     * 关键: 用 GPIO_MODE_INPUT_OUTPUT 而非纯 OUTPUT —— 否则引脚输入缓冲未开,
     *       gpio_get_level() 读到的是断开的 IN 寄存器, 恒返回 0, 自检日志会误报
     *       "功放没使能", 无法区分真硬件故障与读数假阴性。开输入后回读才可信。 */
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << PIN_PA_CTRL),
        .mode = GPIO_MODE_INPUT_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
    gpio_set_level(PIN_PA_CTRL, 0);

    /* I2S 标准通道 (MCU 主, 输出到 ES8311) */
    ret = i2s_init_std();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "I2S 初始化失败, 音频不可用");
        return ret;
    }

    /* ES8311 通过共享 I2C 总线 (已由 i2c_init 安装) 配置 */
    ret = es8311_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "ES8311 初始化失败 (I2C 0x%02X): %s",
                 ES8311_I2C_ADDR, esp_err_to_name(ret));
        /* 不致命: 仍返回 OK 让整机继续运行, 仅音频无声 */
    }

    /* 专用音频播放任务: 把 MP3/WAV 解码 + I2S 写入从 NFC 任务挪到此处,
     * 避免深层 FATFS/SDMMC/dr_mp3 调用链压垮 NFC 任务栈(曾致栈溢出 PANIC)。 */
    s_audio_req_q = xQueueCreate(1, sizeof(audio_req_t));
    if (s_audio_req_q == NULL) {
        ESP_LOGE(TAG, "音频请求队列创建失败, 刷卡音频将不可用");
    } else if (audio_task_create() != pdPASS) {
        ESP_LOGE(TAG, "音频播放任务创建失败, 刷卡音频将不可用");
        vQueueDelete(s_audio_req_q);
        s_audio_req_q = NULL;
    }

    ESP_LOGI(TAG, "音频子系统初始化完成 (PA 默认静音)");
    return ESP_OK;
}

i2s_chan_handle_t audio_get_i2s_tx_handle(void)
{
    return s_i2s_tx_handle;
}

i2s_chan_handle_t audio_get_i2s_rx_handle(void)
{
    return s_i2s_rx_handle;
}

/* ---------------- ES8311 麦克风(ADC)通路配置 ----------------
 *
 * 数据手册实际路径: MIC1P → PGA → ADC 调制器 → ADC 数字音量(0x17) → ASDOUT。
 * 本板 MIC1P 单端输入(ZTS6216 驻极体, 经 100k 偏置电阻)。
 *
 * 只配置 ADC 需要的位, 不再触碰播放(DAC)侧寄存器:
 *   - 旧实现写 0x0D=0x09, 其中 bit3=PDN_DACVREFGEN(1=断电 DAC 模拟参考)。
 *     播放路径 v|0x31 的 OR 操作永远清不掉它 → 每次开机后 DAC 参考都是断的,
 *     是"自检无声"的帮凶之一; DAC 上电统一由 es8311_init 负责, 此处不再动 0x0D。
 *   - 旧实现写 0x44=0xC0: 按数据手册 bit7=ADC2DAC_SEL(1) 会把麦克风输入直接
 *     回灌进 DAC, bit6:4=100 使 ASDOUT 左槽输出 DACL 而非 ADC —— 改为 0x00
 *     (输出 ADC+ADC 双槽, 无回环)。0x44 是 GPIO/回环选择寄存器, 与采样率无关。
 * 0x14=0x00 / 0x15=0x40 沿用旧值: 录音链路实测可用, 不动。 */
static esp_err_t es8311_init_mic(void)
{
    esp_err_t ret;

    /* 0x0E = 0x02: 使能模拟 PGA + ADC 调制器 (datasheet 位义, 官方同值) */
    ret = es8311_write_reg(0x0E, 0x02); if (ret) return ret;
    /* 0x14/0x15: 沿用实测可用的旧配置(不开 DMIC, 不动 ramp) */
    ret = es8311_write_reg(0x14, 0x00); if (ret) return ret;
    ret = es8311_write_reg(0x15, 0x40); if (ret) return ret;
    /* 0x44 = 0x00: ASDOUT 输出 ADC+ADC; 关闭 ADC→DAC 回环(旧值 0xC0 误开) */
    ret = es8311_write_reg(0x44, 0x00); if (ret) return ret;

    ESP_LOGI(TAG, "ES8311 ADC/MIC 通路已启用 (MIC1P → ADC → ASDOUT 双槽)");
    return ESP_OK;
}

esp_err_t audio_init_mic(void)
{
    if (s_i2s_tx_handle == NULL || s_i2s_rx_handle == NULL) {
        ESP_LOGE(TAG, "audio_init_mic 前请先 audio_init()");
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = es8311_init_mic();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "ES8311 ADC 配置失败: %s", esp_err_to_name(ret));
        return ret;
    }
    /* 启用 RX 通道接收 ADC 数据(若已启用则跳过) */
    if (s_i2s_rx_handle != NULL) {
        ret = i2s_channel_enable(s_i2s_rx_handle);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "I2S RX 通道启用失败: %s", esp_err_to_name(ret));
            return ret;
        }
    }
    ESP_LOGI(TAG, "麦克风通路启用 (RX handle 0x%p)", s_i2s_rx_handle);
    return ESP_OK;
}

esp_err_t audio_record(void *data, size_t bytes, uint32_t timeout_ms)
{
    if (s_i2s_rx_handle == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    /* bytes 必须是 4 的倍数(立体声 16-bit × 2 = 4 bytes/帧);
     * i2s_channel_read 期望 size 是 dma_frame_num 的整数倍(240),较小调用会失败 */
    return i2s_channel_read(s_i2s_rx_handle, data, bytes, NULL, pdMS_TO_TICKS(timeout_ms));
}

/* 前向声明: 实现位于 WAV 播放段之前, 三个播放路径共用(幂等, 重复调用安全) */
static bool i2s_tx_ensure_started(void);

/* 播放前确保 DAC 处于工作态(三个播放路径 + 自检共用, 幂等)。
 * 每次全量重写关键位: 即使别的代码动过这些寄存器, 播放也会把它们拉回正确状态。
 * 比读-改-写可靠 —— OR 只能置位、清不掉别人埋下的断电位(旧实现的 v|0x31 就因此
 * 永远清不掉 init_mic 写下的 PDN_DACVREFGEN)。
 * 音量固定 0dB(0xBF): 系统音量由各播放路径对 PCM 做数字缩放实现, 不在 codec 里衰减。 */
static void es8311_dac_power_on(void)
{
    es8311_write_reg(0x12, 0x00);  /* DAC 上电 */
    es8311_write_reg(0x13, 0x10);  /* 输出使能到 HP 驱动 */
    es8311_write_reg(0x31, 0x00);  /* 解除 DSM/DEM mute (真正的静音寄存器在 0x31) */
    es8311_write_reg(0x32, 0xBF);  /* DAC 音量 0dB (真正的音量寄存器在 0x32) */
}

/* 音量曲线: 档位 0~100 → 数字幅度增益。
 * 0 = 完全静音, 每 -1 档 ≈ -0.6dB(10^((v-100)*0.03)), 对数映射让滑条全程有效。
 * 上限 80%: 用户实测满幅输出时喇叭供电不足(失真/破音), 数字幅度硬顶在
 * 满幅的 0.80 倍 —— 档位 100 与旧版 80% 输出一致, 100 档以上无增益。
 * 背景: 2026-10-31 MP3/TTS 满幅输出烧掉小喇叭; 同日用户反馈供电上限 80%。 */
#define AUDIO_VOL_MAX_SCALE 0.8f
static float audio_vol_curve(uint8_t vol)
{
    if (vol == 0) return 0.0f;
    return powf(10.0f, (float)(vol - 100) * 0.03f) * AUDIO_VOL_MAX_SCALE;
}

/* ---------------- 提示音播放 ----------------
 *
 * 用软件生成一段正弦波 PCM 并写入 I2S TX 通道, 经 ES8311 DAC → NS4150B 功放出声。
 * 采样率/位宽/声道与 audio_init() 中 I2S 配置一致 (44.1k / 16bit / 立体声)。 */
esp_err_t audio_play_beep(uint32_t freq_hz, uint32_t duration_ms, uint8_t volume)
{
    if (s_i2s_tx_handle == NULL) {
        ESP_LOGE(TAG, "audio_play_beep: I2S TX 未初始化");
        return ESP_ERR_INVALID_STATE;
    }
    if (volume > 100) volume = 100;
    if (freq_hz == 0 || duration_ms == 0) return ESP_ERR_INVALID_ARG;

    /* P2-33: 与文件/TTS 播放串行。等不到锁就跳过(不让设置页的 LVGL 线程
     * 或 BLE 后台任务被一段长音频拖住), 日志留痕便于现场判断"没响"的原因。 */
    if (!audio_out_take(AUDIO_BEEP_LOCK_MS)) {
        ESP_LOGW(TAG, "audio_play_beep: 音频输出忙(其他播放进行中), 跳过 %u ms 提示音",
                 (unsigned)duration_ms);
        return ESP_ERR_TIMEOUT;
    }

    /* TX 通道首次使用时使能 (audio_init 仅初始化未使能)。
     * 复用幂等的 i2s_tx_ensure_started(), 不要用本函数自己的 tx_started + i2s_channel_enable:
     * 开机自检已通过该路径使能过通道, 独立的 tx_started 仍为 false, 会再调一次
     * i2s_channel_enable(已使能通道) → ESP_ERR_INVALID_STATE → 回退提示音静默失败。 */
    if (!i2s_tx_ensure_started()) {
        ESP_LOGE(TAG, "audio_play_beep: I2S TX 使能失败");
        audio_out_give();
        return ESP_ERR_INVALID_STATE;
    }

    /* ES8311 DAC 通路: 通电 + 解除静音 + 音量 (读改写, 不破坏 ADC 配置) */
    es8311_dac_power_on();

    audio_pa_enable(true); /* 解除功放静音 */

    uint32_t sr = 44100;
    uint32_t n_frames = (uint32_t)sr * duration_ms / 1000;
    uint32_t buf_bytes = n_frames * 4; /* 立体声 16bit = 4 bytes/帧 */
    int16_t *buf = (int16_t *)malloc(buf_bytes);
    if (buf == NULL) {
        audio_pa_enable(false);
        audio_out_give();
        return ESP_ERR_NO_MEM;
    }

    float vol_scale = audio_vol_curve(volume);
    for (uint32_t i = 0; i < n_frames; i++) {
        int16_t s = (int16_t)(sinf(2.0f * M_PI * (float)freq_hz * (float)i / (float)sr)
                              * 32767.0f * vol_scale);
        buf[2 * i]     = s; /* L */
        buf[2 * i + 1] = s; /* R */
    }

    size_t written = 0;
    esp_err_t wr = i2s_channel_write(s_i2s_tx_handle, buf, buf_bytes, &written,
                                     pdMS_TO_TICKS(3000));
    free(buf);

    vTaskDelay(pdMS_TO_TICKS(duration_ms + 30)); /* 等播放尾部送出 */
    audio_pa_enable(false); /* 静音功放回馈省电 */
    audio_out_give();

    return wr;
}

/* ---------------- 播放裸 PCM（来自 AI 对话的回复音频） ----------------
 *
 * 直接把 16-bit 立体声 PCM 帧写入 I2S TX 通道播放（采样率须与 I2S 配置一致=44.1k）。
 * 用于播放手机经 BLE 回传的 TTS 音频（手机侧负责把 TTS 重采样为 44.1k 立体声）。
 * 首次调用自动使能 TX + 解除 ES8311 DAC 静音 + 打开功放；功放按会话保持，
 * 空闲 400ms 后才关闭(见 audio_pcm_pa_session_end)。 */
esp_err_t audio_play_pcm(const int16_t *pcm_stereo, size_t frames)
{
    if (s_i2s_tx_handle == NULL) {
        ESP_LOGE(TAG, "audio_play_pcm: I2S TX 未初始化");
        return ESP_ERR_INVALID_STATE;
    }
    if (pcm_stereo == NULL || frames == 0) return ESP_ERR_INVALID_ARG;

    /* P2-33: 按片串行(锁粒度 = 一片 TTS, 不跨片持有), 与"手机 20ms 一段"
     * 的生产节奏匹配。仅当有长文件播放/其它任务持锁超过 2s 时才丢这一片,
     * 避免把语音下行任务无限期拖住。 */
    if (!audio_out_take(AUDIO_PCM_LOCK_MS)) {
        ESP_LOGW(TAG, "audio_play_pcm: 音频输出忙, 丢弃本片 %u 帧", (unsigned)frames);
        return ESP_ERR_TIMEOUT;
    }

    /* P0 修复: 不能直接 i2s_channel_enable —— IDF v5.5.5 的该函数对已启用通道
     * 返回 ESP_ERR_INVALID_STATE(i2s_common.c: state != READY 即报错)。
     * 原实现导致第二次播放 TTS 起全部静音: 首次播放后 TX 保持 RUNNING,
     * 此后每次进入这里都被提前 return。复用幂等的 i2s_tx_ensure_started()。 */
    if (!i2s_tx_ensure_started()) {
        audio_out_give();
        return ESP_ERR_INVALID_STATE;
    }
    /* ES8311 DAC 通电 + 解除静音 (读改写, 不破坏 ADC 配置) */
    es8311_dac_power_on();
    /* P1-11: PA 按"播放会话"开: 首段开、后续段保持, 空闲 400ms 才由定时器关断 */
    (void)audio_pcm_pa_session_start();

    size_t buf_bytes = frames * 4; /* 立体声 16-bit = 4 字节/帧 */
    const uint8_t *src = (const uint8_t *)pcm_stereo;
    esp_err_t wr = ESP_OK;
    size_t written = 0;
    s_pcm_abort = false;
    /* 音量走系统"提示音音量"通道(对数曲线), TTS 不再满幅输出 */
    const float vol_scale = audio_vol_curve(audio_get_beep_volume());
    /* 分片写入(单片 ≤4KB, 超时 1s): 原来是一次 30s 超时的整段写, 期间退不出来,
     * 导致"刷卡中途取消"对长音频无效。分片后中止延迟 ≤ 1s。
     * 分片同时经暂存缓冲做数字音量缩放, 不改写调用方的缓冲。 */
    static int16_t *stage = NULL;   /* 4KB = 1024 立体声帧, PSRAM(voice_pb 专用) */
    if (stage == NULL) stage = audio_psram_stage("tts_pcm", 4096);
    if (stage == NULL) { audio_pa_enable(false); audio_out_give(); return ESP_ERR_NO_MEM; }
    for (size_t off = 0; off < buf_bytes && !s_pcm_abort; ) {
        size_t chunk = buf_bytes - off;
        /* P0 修复: 此前误写 sizeof(stage)*2(8KB), 而 stage 仅 4096B,
         * TTS 每次播放都越界写 4KB 踩坏相邻静态变量。上限 = sizeof(stage)。 */
        if (chunk > 4096) chunk = 4096;
        chunk &= ~(size_t)3;               /* 保持 4 字节(整帧)对齐 */
        const int16_t *in = (const int16_t *)(src + off);
        size_t n = chunk / 2;
        for (size_t i = 0; i < n; i++) {
            stage[i] = (int16_t)((float)in[i] * vol_scale);
        }
        size_t w = 0;
        esp_err_t w1 = i2s_channel_write(s_i2s_tx_handle, stage, n * 2, &w,
                                          pdMS_TO_TICKS(1000));
        off     += w;
        written += w;
        if (w1 != ESP_OK) { wr = w1; break; }
    }
    if (wr != ESP_OK) {
        ESP_LOGE(TAG, "audio_play_pcm: I2S 写入失败: %s", esp_err_to_name(wr));
    }
    /* P1-11: 去掉每段固定 30ms 阻塞。段间节奏由上面 i2s_channel_write 的 DMA
     * 阻塞天然限速(约等于音频实时时长); 功放由会话空闲定时器在 400ms 无新段
     * 后关断, 既保证 DMA 尾部(~77ms)播完, 又不会切掉最后一段。 */
    audio_pcm_pa_session_end();
    audio_out_give();
    return wr;
}

/* ---------------- WAV 文件播放 (NFC AUDIO 字段) ----------------
 *
 * 整文件读入内存(优先 PSRAM, 上限 2MB)后播放, 避免播放期间长时间持有 SD 锁
 * 阻塞图传/NFC 编辑器; 转换为 I2S 固定配置 44.1k/16bit/立体声输出。 */
#define WAV_MAX_FILE_SIZE (2 * 1024 * 1024)
/* ≤4MB 的 MP3 预读进 PSRAM 播放(更大回退边读边解): 播放期间零 SD 访问,
 * 消除与 LVGL/GIF 解码、打卡日志写卡争用 SD 造成的 I2S 欠载卡顿。 */
#define MP3_PRELOAD_MAX (4 * 1024 * 1024)

typedef struct {
    uint16_t     format;      /* 1 = PCM */
    uint16_t     channels;    /* 1/2 */
    uint32_t     sample_rate; /* Hz */
    uint16_t     bits;        /* 8/16 */
    const uint8_t *data;      /* data 块起始(指向 raw 缓冲内部) */
    uint32_t     data_len;    /* data 块字节数 */
} wav_info_t;

/* 读整个文件; 成功时 *out 需调用方 free */
static esp_err_t wav_read_all(const char *path, uint8_t **out, size_t *out_len)
{
    fatfs_lock();
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        fatfs_unlock();
        return ESP_ERR_NOT_FOUND;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 44 || sz > WAV_MAX_FILE_SIZE) { /* 44B 以下的必不是合法 WAV */
        fclose(f);
        fatfs_unlock();
        return ESP_ERR_INVALID_SIZE;
    }
    uint8_t *buf = heap_caps_malloc((size_t)sz, MALLOC_CAP_SPIRAM);
    if (buf == NULL) buf = malloc((size_t)sz);
    if (buf == NULL) {
        fclose(f);
        fatfs_unlock();
        return ESP_ERR_NO_MEM;
    }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    fatfs_unlock();
    if (rd != (size_t)sz) {
        free(buf);
        return ESP_ERR_INVALID_SIZE;
    }
    *out = buf;
    *out_len = rd;
    return ESP_OK;
}

/* 解析 RIFF 头, 定位 fmt/data 块 (兼容 fmt 带 cbSize 扩展与块间 odd-padding) */
static esp_err_t wav_parse(const uint8_t *buf, size_t len, wav_info_t *w)
{
    if (len < 12 || memcmp(buf, "RIFF", 4) != 0 || memcmp(buf + 8, "WAVE", 4) != 0) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    memset(w, 0, sizeof(*w));
    size_t pos = 12;
    bool have_fmt = false;
    while (pos + 8 <= len) {
        const uint8_t *id = buf + pos;
        uint32_t csz = (uint32_t)buf[pos + 4] | ((uint32_t)buf[pos + 5] << 8) |
                       ((uint32_t)buf[pos + 6] << 16) | ((uint32_t)buf[pos + 7] << 24);
        size_t doff = pos + 8;
        /* 越界钳制: 用 64 位比较, 防 doff+csz 在 32 位机回绕
         * (畸形 csz≈0xFFFFFFFF 时 32 位加法回绕成小值绕过钳制 → data_len≈4GB 越界) */
        if ((uint64_t)doff + csz > (uint64_t)len) csz = (uint32_t)(len - doff);
        if (memcmp(id, "fmt ", 4) == 0 && csz >= 16) {
            w->format      = (uint16_t)(buf[doff + 0] | (buf[doff + 1] << 8));
            w->channels    = (uint16_t)(buf[doff + 2] | (buf[doff + 3] << 8));
            w->sample_rate = (uint32_t)buf[doff + 4] | ((uint32_t)buf[doff + 5] << 8) |
                             ((uint32_t)buf[doff + 6] << 16) | ((uint32_t)buf[doff + 7] << 24);
            w->bits        = (uint16_t)(buf[doff + 14] | (buf[doff + 15] << 8));
            have_fmt = true;
        } else if (memcmp(id, "data", 4) == 0) {
            w->data     = buf + doff;
            w->data_len = csz;
        }
        pos = doff + csz + (csz & 1); /* RIFF 块按 2 字节对齐 */
        if (have_fmt && w->data) break;
    }
    if (!have_fmt || w->data == NULL || w->data_len == 0) return ESP_ERR_NOT_SUPPORTED;
    return ESP_OK;
}

/* TX 通道首次使用时使能 (audio_init 仅初始化未使能), 已使能直接返回。
 * P2-33: 并发首次使能时后到者会收到 ESP_ERR_INVALID_STATE(IDF 的
 * i2s_common.c 对非 READY 状态即报错), 语义就是"通道已在跑", 不能当失败
 * ——旧实现据此返回 false, 让提示音在该轮并发里静默。 */
static bool i2s_tx_ensure_started(void)
{
    static bool tx_started = false;
    if (tx_started) return true;
    esp_err_t r = i2s_channel_enable(s_i2s_tx_handle);
    if (r != ESP_OK && r != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "I2S TX 使能失败: %s", esp_err_to_name(r));
        return false;
    }
    tx_started = true;
    return true;
}

/* 解析 AUDIO 真实文件路径: 规则给的路径若不存在, 退而尝试同名的 .wav<->.mp3 互换。
 * 返回实际可用的路径(写入 out), 并通过 is_mp3 告知该用哪路译码器。
 * 用户常把 mp3 拖进卡却用 .wav 命名(或反之), 此容错让他们不必纠结扩展名,
 * 也能避免"用 WAV 解析器去解 MP3 数据"必然失败。 */
static const char *resolve_audio_path(const char *in, char *out, size_t outsz, bool *is_mp3)
{
    struct stat st;
    *is_mp3 = false;
    /* stat 同样会读 FATFS 卷共享状态, 必须持锁(与解码/预读同一把锁) */
    fatfs_lock();
    int st_ok = stat(in, &st);
    fatfs_unlock();
    if (st_ok == 0) {                       /* 规则给的确切路径存在 */
        strlcpy(out, in, outsz);
        const char *d = strrchr(out, '.');
        *is_mp3 = (d && strcasecmp(d, ".mp3") == 0);
        return out;
    }
    /* 尝试扩展名互换: zzz.wav 不在就试 zzz.mp3, 反之亦然 */
    const char *d = strrchr(in, '.');
    if (d) {
        size_t base = (size_t)(d - in);
        if (base < outsz) {
            const char *alt = (strcasecmp(d, ".wav") == 0) ? ".mp3" : ".wav";
            memcpy(out, in, base);
            out[base] = '\0';
            strncat(out, alt, outsz - base - 1);
            fatfs_lock();
            st_ok = stat(out, &st);
            fatfs_unlock();
            if (st_ok == 0) {
                *is_mp3 = (strcasecmp(alt, ".mp3") == 0);
                return out;
            }
        }
    }
    /* 都找不到: 回退原路径, 让后续 open 报 NOT_FOUND(日志里仍是规则原文件名) */
    strlcpy(out, in, outsz);
    return out;
}

/* 真实播放实现(运行于专用音频任务, 大栈): 内部先解析 .wav<->.mp3 扩展名再分流,
 * 任一路失败(文件缺失/格式不支持)时回退默认提示音, 保证"刷卡一定有听感反馈"。
 * 由 audio_playback_task 调用, 不跑在 NFC 任务栈上。 */
static esp_err_t audio_play_wav(const char *path);
static esp_err_t audio_play_internal(const char *path)
{
    if (s_i2s_tx_handle == NULL) {
        ESP_LOGE(TAG, "audio_play_internal: I2S TX 未初始化");
        return ESP_ERR_INVALID_STATE;
    }
    if (path == NULL || path[0] == '\0') return ESP_ERR_INVALID_ARG;

    /* P2-33: 整段文件播放独占音频输出(含解析/解码/写 I2S/关功放),
     * 与 beep、TTS 片互斥, 不再出现两路采样流交织。本函数只跑在
     * audio_playback_task 上, 永久等待不会拖住别的关键任务。 */
    if (!audio_out_take(AUDIO_OUT_WAIT_FOREVER)) {
        return ESP_ERR_TIMEOUT;
    }

    /* 解析真实音频文件: 规则给的路径若不存在, 退而尝试同名的 .wav<->.mp3 互换。
     * 用户常把 mp3 拖进卡却用 .wav 命名(或反之), 此容错让他们不必纠结扩展名,
     * 且能用正确的译码器(WAV 解析器解不了 MP3, 反之亦然)。 */
    char real_path[128];
    bool is_mp3 = false;
    uint32_t t0 = esp_log_timestamp();
    const char *rp = resolve_audio_path(path, real_path, sizeof(real_path), &is_mp3);
    ESP_LOGI(TAG, "[分段] resolve 路径完成: %s is_mp3=%d 耗时 %lu ms",
             rp, is_mp3, (unsigned long)(esp_log_timestamp() - t0));
    esp_err_t ret = is_mp3 ? audio_play_mp3(rp) : audio_play_wav(rp);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "音频文件播放失败(%s): %s, 回退默认提示音", path, esp_err_to_name(ret));
        audio_play_beep(880, 150, 70);   /* 递归锁: 本任务已持锁, 重入成功 */
    }
    audio_out_give();
    return ret;
}

/* ---------------- WAV 文件播放 (NFC AUDIO 字段) ----------------
 *
 * 整文件读入内存(优先 PSRAM, 上限 2MB)后播放, 避免播放期间长时间持有 SD 锁
 * 阻塞图传/NFC 编辑器; 转换为 I2S 固定配置 44.1k/16bit/立体声输出。
 * 现由 audio_play_internal 在音频任务内调用(不再跑在 NFC 任务栈上)。 */
static esp_err_t audio_play_wav(const char *path)
{
    uint8_t *raw = NULL;
    size_t raw_len = 0;
    esp_err_t err = wav_read_all(path, &raw, &raw_len);
    if (err != ESP_OK) {
        /* 原始路径与互换路径都不存在: 用规则原路径报 NOT_FOUND, 日志一目了然 */
        ESP_LOGW(TAG, "WAV 读取失败(%s): %s", path, esp_err_to_name(err));
        return err;
    }

    wav_info_t w;
    err = wav_parse(raw, raw_len, &w);
    if (err == ESP_OK) {
        if (w.format != 1 || (w.channels != 1 && w.channels != 2) ||
            (w.bits != 8 && w.bits != 16) ||
            w.sample_rate < 8000 || w.sample_rate > 48000) {
            err = ESP_ERR_NOT_SUPPORTED;
        }
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "WAV 格式不支持(%s): fmt=%u ch=%u %uHz %ubit",
                 path, w.format, w.channels, w.sample_rate, w.bits);
        free(raw);
        return err;
    }

    const uint32_t bytes_per_frame = w.channels * (w.bits / 8);
    const uint32_t src_frames = w.data_len / bytes_per_frame;
    if (src_frames == 0) {
        free(raw);
        return ESP_ERR_INVALID_SIZE;
    }

    if (!i2s_tx_ensure_started()) {
        free(raw);
        return ESP_ERR_INVALID_STATE;
    }
    /* ES8311 DAC 通电 + 解除静音 (读改写, 不破坏 ADC 配置) */
    es8311_dac_power_on();
    audio_pa_enable(true);

    /* 增益取"提示音音量"档位(对数曲线)。
     * 历史: 无声排查期曾做"档位 0 → 满幅"兜底, 现反转 —— 满幅输出烧掉过小喇叭,
     * 档位 0 就是静音(硬件好坏由 audio_selftest 判断, 不靠播放路径)。 */
    uint8_t vol = audio_get_beep_volume();
    float   vol_scale = audio_vol_curve(vol);
    /* 最近邻重采样: 固定点步进 step = src_rate<<16 / 44100 */
    const uint32_t OUT_SR = 44100;
    const uint32_t out_frames = (uint32_t)(((uint64_t)src_frames * OUT_SR) / w.sample_rate);
    ESP_LOGI(TAG, "WAV 播放: %s (%uHz %ubit %uch, %u 帧 -> %u 帧, 音量=%u 增益=%.3f)",
             path, w.sample_rate, w.bits, w.channels,
             (unsigned)src_frames, (unsigned)out_frames, (unsigned)vol, (double)vol_scale);
    const uint32_t step_q16 = (uint32_t)(((uint64_t)w.sample_rate << 16) / OUT_SR);

    enum { OUT_CHUNK = 1024 };               /* 1024 帧 = 4KB 立体声 16bit */
    static int16_t *obuf = NULL;             /* PSRAM(音频任务专用), 静态免栈压 */
    if (obuf == NULL) obuf = audio_psram_stage("wav_out", OUT_CHUNK * 4);
    if (obuf == NULL) { audio_pa_enable(false); free(raw); return ESP_ERR_NO_MEM; }

    esp_err_t wr = ESP_OK;
    uint32_t pos_q16 = 0;
    s_tx_abort = false;
    for (uint32_t o = 0; o < out_frames && wr == ESP_OK && !s_tx_abort; o += OUT_CHUNK) {
        uint32_t n = out_frames - o;
        if (n > OUT_CHUNK) n = OUT_CHUNK;
        for (uint32_t j = 0; j < n; j++) {
            uint32_t si = pos_q16 >> 16;
            pos_q16 += step_q16;
            if (si >= src_frames) si = src_frames - 1;
            const uint8_t *fp = w.data + (size_t)si * bytes_per_frame;
            int16_t l, r;
            if (w.bits == 8) { /* 8bit 无符号(中点128) → 16bit 有符号 */
                l = (int16_t)(((int)fp[0] - 128) * 256);
                r = (w.channels == 2) ? (int16_t)(((int)fp[1] - 128) * 256) : l;
            } else {
                l = (int16_t)(fp[0] | (fp[1] << 8));
                r = (w.channels == 2) ? (int16_t)(fp[2] | (fp[3] << 8)) : l;
            }
            obuf[2 * j]     = (int16_t)(l * vol_scale);
            obuf[2 * j + 1] = (int16_t)(r * vol_scale);
        }
        size_t written = 0;
        wr = i2s_channel_write(s_i2s_tx_handle, obuf, n * 4, &written, pdMS_TO_TICKS(1000));
        if (wr != ESP_OK) {
            ESP_LOGE(TAG, "WAV 播放 I2S 写入失败: %s", esp_err_to_name(wr));
        }
    }

    vTaskDelay(pdMS_TO_TICKS(80)); /* 等 DMA 尾部送出 (DMA 队列约 80ms 深度) */
    audio_pa_enable(false);
    free(raw);
    ESP_LOGI(TAG, "WAV 播放完成: %s (%uHz %ubit %uch %lums)", path,
             w.sample_rate, w.bits, w.channels,
             (unsigned long)((uint64_t)out_frames * 1000 / OUT_SR));
    return wr;
}

/* ---------------- 异步播放入口(运行于 NFC 任务, 极轻量) ----------------
 *
 * 只做"入队", 不在 NFC 任务内做任何文件 I/O/解码, 故不占用 NFC 任务栈深度。
 * 队列长度=1 + xQueueOverwrite: 连刷多张卡时只保留最新请求; 新请求会先置 s_tx_abort
 * 打断正在播放的旧音频(音频任务领取后会清空中止标志再播)。 */
esp_err_t audio_play_file(const char *path)
{
    if (s_audio_req_q == NULL) {
        ESP_LOGE(TAG, "audio_play_file: 音频任务未就绪");
        return ESP_ERR_INVALID_STATE;
    }
    if (path == NULL || path[0] == '\0') return ESP_ERR_INVALID_ARG;

    audio_req_t req;
    strncpy(req.path, path, sizeof(req.path) - 1);
    req.path[sizeof(req.path) - 1] = '\0';

    s_tx_abort = true;                 /* 打断可能正在播放的旧音频 */
    xQueueOverwrite(s_audio_req_q, &req);
    ESP_LOGI(TAG, "刷卡音频: 已入队播放请求 %s", req.path);
    return ESP_OK;
}

/* ---------------- 音频播放任务(专用大栈) ---------------- */
static void audio_playback_task(void *arg)
{
    (void)arg;
    audio_req_t req;
    for (;;) {
        if (xQueueReceive(s_audio_req_q, &req, portMAX_DELAY) != pdTRUE) continue;
        uint32_t t0 = esp_log_timestamp();   /* 领取时刻, 与链路各段日志对照定位阻塞段 */
        ESP_LOGI(TAG, "音频任务: 领取播放请求 %s (耗时到日志 ms=%lu)",
                 req.path, (unsigned long)(esp_log_timestamp() - t0));
        s_tx_abort = false;            /* 新播放开始, 清空中止标志 */
        audio_play_internal(req.path);
        ESP_LOGI(TAG, "音频任务: 播放结束 %s (总耗时 ms=%lu)",
                 req.path, (unsigned long)(esp_log_timestamp() - t0));
    }
}

/* ---------------- MP3 文件播放 (NFC AUDIO 字段, 流式解码) ----------------
 *
 * 为什么单独做一路: 固件原本只认 WAV(PCM), 不支持压缩格式; 而用户习惯直接往卡里
 * 拖 mp3。MP3 压缩比高, 一段几十秒的音乐 WAV 化会远超 2MB 内存上限, 故必须
 * 流式解码(dr_mp3)——边从 SD 读边解边喂 I2S, 常驻内存只有一小块解码缓冲。
 *
 * 输出固定 44.1k / 16bit / 立体声(与 I2S 配置一致):
 *   - 采样率不同 -> 软件线性插值重采样到 44.1k
 *   - 单声道     -> 复制到左右声道
 *   - 多声道     -> 取前两个声道
 * 复用全局 s_tx_abort 中止标志 + 功放即时静音, 与 WAV/pcm/beep 一致。
 *
 * 重采样要点(防降采样丢帧): 维护一个跨 chunk 连续的源帧浮点位置 position,
 * 每输出一帧 position += ratio(src_sr/out_sr); 当 position 越过当前 chunk 末尾就
 * 跳出内层循环、读下一段源, consumed 累计已消费帧数, position 保持连续不重置——
 * 这样无论升/降采样都不会整帧丢弃, 只在每个 chunk 边界有单采样级插值误差。
 *
 * SD 卡并发(必读): dr_mp3 自带的 drmp3_init_file() 只在 init 时持 fatfs_lock,
 * 之后解码期内的每次 f_read/f_seek 都不受锁保护 —— 与 GIF 壁纸/图片解码等持锁
 * 任务并发访问同一 FATFS 卷时, 卷共享状态(win[] 扇区缓冲/CLMT/FAT 缓存)会被
 * 交叉踩坏 → 读出乱码、野指针、随机重启。因此这里用自定义 read/seek/tell 回调,
 * 每次底层文件访问都在 fatfs_lock 保护内完成。 */
static size_t mp3_fs_read_cb(void *pUserData, void *pBufferOut, size_t bytesToRead)
{
    fatfs_lock();
    size_t r = fread(pBufferOut, 1, bytesToRead, (FILE *)pUserData);
    fatfs_unlock();
    return r;
}

static drmp3_bool32 mp3_fs_seek_cb(void *pUserData, int offset, drmp3_seek_origin origin)
{
    fatfs_lock();
    int r = fseek((FILE *)pUserData, offset,
                  (origin == DRMP3_SEEK_SET) ? SEEK_SET : SEEK_CUR);
    fatfs_unlock();
    return (r == 0) ? DRMP3_TRUE : DRMP3_FALSE;
}

static drmp3_bool32 mp3_fs_tell_cb(void *pUserData, drmp3_int64 *pCursor)
{
    if (pCursor == NULL) return DRMP3_FALSE;
    fatfs_lock();
    long pos = ftell((FILE *)pUserData);
    fatfs_unlock();
    if (pos < 0) return DRMP3_FALSE;
    *pCursor = (drmp3_int64)pos;
    return DRMP3_TRUE;
}

esp_err_t audio_play_mp3(const char *path)
{
    if (s_i2s_tx_handle == NULL) {
        ESP_LOGE(TAG, "audio_play_mp3: I2S TX 未初始化");
        return ESP_ERR_INVALID_STATE;
    }
    if (path == NULL || path[0] == '\0') return ESP_ERR_INVALID_ARG;

    /* 先尝试整文件预读进 PSRAM(≤4MB): 播放期间零 SD 访问。
     * 此前边读边解与 LVGL/GIF、打卡日志争用 SD, I2S DMA 缓冲只有几十毫秒,
     * 一次慢读就是一次可听见的卡顿。预读失败/超限回退流式路径(走加锁回调)。 */
    uint8_t *blob = NULL;
    size_t   blob_len = 0;
    bool     from_mem = false;
    struct stat st;
    /* 分段计时: 用于区分"刷卡到出声"的延迟花在 SD 预读还是解码初始化 */
    int64_t t_pre0 = esp_timer_get_time();
    fatfs_lock();
    int st_ok = stat(path, &st);
    fatfs_unlock();
    if (st_ok == 0 && st.st_size > 0 && (size_t)st.st_size <= MP3_PRELOAD_MAX) {
        blob_len = (size_t)st.st_size;
        blob = (uint8_t *)heap_caps_malloc(blob_len, MALLOC_CAP_SPIRAM);
        if (blob == NULL) blob = (uint8_t *)malloc(blob_len);
        if (blob != NULL) {
            fatfs_lock();
            FILE *rf = fopen(path, "rb");
            size_t rd = (rf != NULL) ? fread(blob, 1, blob_len, rf) : 0;
            if (rf) fclose(rf);
            fatfs_unlock();
            if (rd == blob_len) {
                from_mem = true;
            } else {
                free(blob);
                blob = NULL;
            }
        }
    }

    /* 文件由本函数自己打开(fclose 责任在我), 解码期间的读取经 mp3_fs_*_cb 持锁进行 */
    fatfs_lock();
    FILE *mf = from_mem ? NULL : fopen(path, "rb");
    fatfs_unlock();
    drmp3 mp3;
    int64_t t_pre1 = esp_timer_get_time();
    bool init_ok = from_mem ? drmp3_init_memory(&mp3, blob, blob_len, NULL)
                            : (mf != NULL && drmp3_init(&mp3, mp3_fs_read_cb,
                                                        mp3_fs_seek_cb, mp3_fs_tell_cb,
                                                        NULL, mf, NULL));
    ESP_LOGI(TAG, "MP3 预读: %s 大小=%ld 内存播放=%d 预读=%lldms 初始化=%lldms",
             path, (long)(st_ok == 0 ? st.st_size : -1), from_mem ? 1 : 0,
             (long long)(t_pre1 - t_pre0) / 1000,
             (long long)(esp_timer_get_time() - t_pre1) / 1000);
    if (!init_ok) {
        if (mf) fclose(mf);
        if (blob) free(blob);
        ESP_LOGE(TAG, "MP3 初始化失败(非 mp3/损坏/打不开): %s", path);
        return ESP_ERR_NOT_SUPPORTED;
    }

    const uint32_t src_sr = mp3.sampleRate;
    const uint32_t src_ch = mp3.channels;
    const uint32_t out_sr = 44100;
    const uint32_t out_ch = 2;              /* 固定立体声 */
    /* 音量走系统"提示音音量"通道(对数曲线)。此前 MP3 满幅输出,
     * 是音量过大/烧喇叭的直接原因。 */
    uint8_t vol = audio_get_beep_volume();
    float vol_scale = audio_vol_curve(vol);
    ESP_LOGI(TAG, "MP3 解码: %s (%uHz %uch -> %uHz %uch, 音量=%u 增益=%.3f)",
             path, src_sr, src_ch, out_sr, out_ch, (unsigned)vol, (double)vol_scale);

    if (!i2s_tx_ensure_started()) {
        drmp3_uninit(&mp3);
        if (mf) fclose(mf);
        if (blob) free(blob);
        return ESP_ERR_INVALID_STATE;
    }
    es8311_dac_power_on();
    audio_pa_enable(true);

    /* 解码缓冲: 一次解 4096 源帧; 立体声 f32 约 32KB, 减少 SD 往返次数,
     * 边界处的插值误差可忽略 */
    const drmp3_uint64 SRC_CHUNK = 4096;
    float *dec = (float *)heap_caps_malloc((size_t)SRC_CHUNK * src_ch * sizeof(float),
                                           MALLOC_CAP_SPIRAM);
    if (dec == NULL) dec = (float *)malloc((size_t)SRC_CHUNK * src_ch * sizeof(float));
    if (dec == NULL) {
        ESP_LOGE(TAG, "MP3 解码缓冲分配失败");
        audio_pa_enable(false);
        drmp3_uninit(&mp3);
        if (mf) fclose(mf);
        if (blob) free(blob);
        return ESP_ERR_NO_MEM;
    }

    const double ratio = (double)src_sr / (double)out_sr;  /* 每输出 1 帧前进的源帧数 */
    double   position = 0.0;          /* 连续源帧位置(跨 chunk 不重置, 防降采样丢帧) */
    uint64_t consumed = 0;            /* 当前 chunk 第 0 帧的全局源帧序号(基线) */
    uint64_t total_out = 0;
    uint64_t written_bytes = 0;
    esp_err_t wr = ESP_OK;
    s_tx_abort = false;

    /* 重采样输出缓冲: 1024 帧 = 4KB 立体声 16bit, PSRAM(音频任务专用) */
    static int16_t *out_buf = NULL;
    if (out_buf == NULL) out_buf = audio_psram_stage("mp3_out", 1024 * 4);
    if (out_buf == NULL) {
        audio_pa_enable(false);
        drmp3_uninit(&mp3);
        if (mf) fclose(mf);
        if (blob) free(blob);
        free(dec);
        return ESP_ERR_NO_MEM;
    }
    const uint32_t OUT_CHUNK = 1024;
    uint32_t out_i = 0;               /* out_buf 中已积攒的帧数 */

    /* 一段源吃光再走下一段: 内层把本段源全部重采样完(输出缓冲满则中途 flush,
     * 但 continue 不跳出), 故绝不会整帧丢弃; position 连续, 跨段衔接无误。 */
    while (!s_tx_abort) {
        drmp3_uint64 got = drmp3_read_pcm_frames_f32(&mp3, SRC_CHUNK, dec);
        if (got == 0) break;          /* EOF */

        while (position < (double)(consumed + got) && !s_tx_abort) {
            double local = position - (double)consumed;
            uint32_t i0 = (uint32_t)local;
            double frac = local - (double)i0;
            uint32_t i1 = (i0 + 1 < (uint32_t)got) ? i0 + 1 : i0;  /* 段尾单样本不插值 */
            for (uint32_t c = 0; c < out_ch; c++) {
                uint32_t sc = (c < src_ch) ? c : 0;   /* 多声道取前2, 单声道 c=0 复用 */
                float s0 = dec[(size_t)i0 * src_ch + sc];
                float s1 = dec[(size_t)i1 * src_ch + sc];
                float s  = (s0 + (s1 - s0) * (float)frac) * vol_scale;
                int v = (int)(s * 32767.0f);
                if (v > 32767) v = 32767;
                if (v < -32768) v = -32768;
                out_buf[out_i * 2 + c] = (int16_t)v;
            }
            if (src_ch == 1) out_buf[out_i * 2 + 1] = out_buf[out_i * 2 + 0]; /* 单声道->立体声 */
            position += ratio;
            out_i++;
            if (out_i == OUT_CHUNK) {                 /* 缓冲满, flush 到 I2S 后继续 */
                size_t w0 = 0;
                size_t need = (size_t)OUT_CHUNK * out_ch * sizeof(int16_t);
                while (w0 < need && !s_tx_abort) {
                    size_t piece = need - w0;
                    if (piece > 4096) piece = 4096;
                    size_t w = 0;
                    esp_err_t w1 = i2s_channel_write(s_i2s_tx_handle,
                                                     (uint8_t *)out_buf + w0, piece, &w,
                                                     pdMS_TO_TICKS(1000));
                    w0 += w;
                    written_bytes += w;
                    if (w1 != ESP_OK) { wr = w1; break; }
                }
                total_out += OUT_CHUNK;
                out_i = 0;
                if (wr != ESP_OK) break;
            }
        }
        consumed += got;               /* 本段源已全部重采样完, 推进基线 */

        if (wr != ESP_OK) break;
    }

    /* flush 残留输出 */
    if (out_i > 0 && wr == ESP_OK) {
        size_t need = (size_t)out_i * out_ch * sizeof(int16_t);
        size_t w0 = 0;
        while (w0 < need && !s_tx_abort) {
            size_t piece = need - w0;
            if (piece > 4096) piece = 4096;
            size_t w = 0;
            esp_err_t w1 = i2s_channel_write(s_i2s_tx_handle,
                                             (uint8_t *)out_buf + w0, piece, &w,
                                             pdMS_TO_TICKS(1000));
            w0 += w;
            written_bytes += w;
            if (w1 != ESP_OK) { wr = w1; break; }
        }
        total_out += out_i;
    }

    vTaskDelay(pdMS_TO_TICKS(80));    /* 等 DMA 尾部送出 */
    audio_pa_enable(false);
    free(dec);
    drmp3_uninit(&mp3);
    if (mf) fclose(mf);     /* 自定义回调模式下文件由本函数打开, 解码器不代管 */
    if (blob) free(blob);   /* 预读的 MP3 数据(流式路径下为 NULL) */
    ESP_LOGI(TAG, "MP3 播放完成: %s (输出 %llu 帧 / %llu 字节, 返回=%s)",
             path, (unsigned long long)total_out, (unsigned long long)written_bytes,
             esp_err_to_name(wr));
    return wr;
}

/* ---------------- 音频硬件自检 ----------------
 * "刷卡无声"排查的第一道分水岭:
 *   - 自检听得到 1kHz 短音 → codec/功放/喇叭都正常, 问题在 NFC 动作链路或音频文件
 *   - 自检也听不到        → 问题在功放使能脚 / I2S 时钟 / codec 输出通路 / 喇叭本身
 * 打印: 音量、功放使能脚回读电平、I2S 请求字节数/实写字节数、返回码。 */
void audio_selftest(void)
{
    if (s_i2s_tx_handle == NULL) {
        ESP_LOGE(TAG, "自检失败: I2S TX 未初始化");
        return;
    }
    /* P2-33: 自检与其它播放串行, 避免自检音混进正在播的音频里 */
    if (!audio_out_take(AUDIO_OUT_WAIT_FOREVER)) {
        ESP_LOGW(TAG, "自检跳过: 音频输出忙");
        return;
    }
    if (!i2s_tx_ensure_started()) {
        ESP_LOGE(TAG, "自检失败: I2S TX 使能失败(通道状态异常)");
        audio_out_give();
        return;
    }

    /* 1kHz / 500ms, 立体声 16bit */
    const uint32_t sr     = 44100;
    const uint32_t frames = sr / 2;
    const size_t   bytes  = frames * 4;
    int16_t *buf = (int16_t *)malloc(bytes);
    if (buf == NULL) {
        ESP_LOGE(TAG, "自检失败: 缓冲分配失败(%u 字节)", (unsigned)bytes);
        audio_out_give();
        return;
    }
    for (uint32_t i = 0; i < frames; i++) {
        int16_t s = (int16_t)(sinf(2.0f * M_PI * 1000.0f * (float)i / (float)sr) * 20000.0f);
        buf[2 * i]     = s;   /* L */
        buf[2 * i + 1] = s;   /* R */
    }

    uint8_t vol = audio_get_beep_volume();
    s_tx_abort  = false;

    es8311_dac_power_on();
    audio_pa_enable(true);

    /* 关键: 回读使能脚真实电平 —— 区分"写了没生效"和"生效了但没声音" */
    int pa_level = gpio_get_level(PIN_PA_CTRL);
    ESP_LOGI(TAG, "自检: 音量=%u, 功放 CTRL(GPIO%d) 回读=%d", vol, PIN_PA_CTRL, pa_level);

    size_t written = 0;
    esp_err_t wr = i2s_channel_write(s_i2s_tx_handle, buf, bytes, &written,
                                     pdMS_TO_TICKS(2000));
    ESP_LOGI(TAG, "自检: I2S 请求 %u 字节 / 实写 %u 字节, 返回=%s",
             (unsigned)bytes, (unsigned)written, esp_err_to_name(wr));

    vTaskDelay(pdMS_TO_TICKS(600));   /* 等 DMA 尾部送出 */
    audio_pa_enable(false);
    free(buf);
    audio_out_give();
}

uint8_t audio_get_beep_volume(void)
{
    return s_beep_vol_cache;
}

void audio_set_beep_volume(uint8_t vol)
{
    if (vol > 100) vol = 100;
    s_beep_vol_cache = vol;
}
