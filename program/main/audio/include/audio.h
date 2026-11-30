#pragma once

#include "driver/i2s_std.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ES8311 I2C 从机地址 (7-bit) */
#define ES8311_I2C_ADDR 0x18

/**
 * @brief 音频子系统初始化
 *        - 配置 I2S 标准通道 (ESP32-S3 作为主设备, MCLK/BCLK/LRCK 由 MCU 输出)
 *        - 通过共享 I2C 总线 (I2C_MASTER_NUM) 初始化 ES8311 Codec
 *        - 配置 NS4150B 功放使能脚 (PIN_PA_CTRL), 默认静音
 *
 * @return ESP_OK 表示初始化完成 (即使无音频流也返回 OK)
 */
esp_err_t audio_init(void);

/**
 * @brief 打开/关闭功放
 * @param enable true=取消静音并上电功放, false=静音并断电
 */
void audio_pa_enable(bool enable);

/**
 * @brief 获取已初始化的 I2S 标准通道句柄 (供后续播放使用)
 */
i2s_chan_handle_t audio_get_i2s_tx_handle(void);

/**
 * @brief 启用 ES8311 麦克风(ADC)通路
 *
 * 开启 ES8311 ADC + MIC 偏置 + ADC 数字音量,选择 MIC1P 单端输入到 L 通道(右通道静音)。
 * 与现有 I2S TX 通道共享 BCLK/WS,可与播放并存(全双工)。
 *
 * @note  必须在 audio_init() 之后调用,否则 ES8311 未配置。
 * @return ESP_OK 成功;若 ES8311 未初始化则返回 ESP_ERR_INVALID_STATE。
 */
esp_err_t audio_init_mic(void);

/**
 * @brief 获取已初始化的 I2S 标准 RX 通道句柄 (供后续录音使用)
 *
 * 使用前必须先调用 audio_init_mic() 开启 ES8311 ADC 通路。
 * 共享主时钟/位时钟/字选择与 TX 通道。
 */
i2s_chan_handle_t audio_get_i2s_rx_handle(void);

/**
 * @brief 从麦克风读取 PCM 样本
 *
 * 阻塞读取指定字节数;返回后缓冲区包含立体声 16-bit little-endian PCM 帧。
 *
 * @param[out] data   输出缓冲区
 * @param[in]  bytes  期望读取字节数(必须为 4 的倍数 — 每帧 4 字节 L+R 16-bit)
 * @param[in]  timeout_ms 最长等待时间,0 = 永久等待
 * @return ESP_OK 成功,其他参见 esp_err_t
 */
esp_err_t audio_record(void *data, size_t bytes, uint32_t timeout_ms);

/**
 * @brief 播放一段提示音 (软件生成正弦音, 无需音频文件)
 *
 * 首次调用时自动使能 I2S TX 通道并解除 ES8311 DAC 静音 + 功放, 播放结束后
 * 自动静音功放回馈省电。采样率固定 44.1kHz / 立体声 16-bit, 与 I2S 初始化一致。
 *
 * @param[in] freq_hz     提示音频率 (Hz)
 * @param[in] duration_ms 持续时间 (ms)
 * @param[in] volume     音量 0~100 (对数曲线: 100=满幅, 0=静音, 约 -0.6dB/档;
 *                        WAV/MP3/TTS 播放共用同一曲线与 NVS 音量档)
 * @return ESP_OK 成功, 其他参见 esp_err_t
 *
 * @note  ES8311 寄存器时序已按官方 datasheet(Rev 10.0) 与 esp-bsp 驱动对齐:
 *        DAC 上电=0x12 / HP 驱动输出=0x13 / mute=0x31 / 音量=0x32(0dB=0xBF);
 *        开机自检含关键寄存器写后回读校验与全量 dump。
 */
esp_err_t audio_play_beep(uint32_t freq_hz, uint32_t duration_ms, uint8_t volume);

/**
 * @brief 播放裸 PCM 音频 (来自 AI 对话的回复音频)
 *
 * 直接把 16-bit 立体声 PCM 帧写入 I2S TX 通道播放, 采样率须与 I2S 配置一致 (44.1kHz)。
 * 用于播放手机经 BLE 回传的 TTS 音频 (手机侧负责把 TTS 重采样为 44.1k 立体声)。
 * 首次调用自动使能 TX + 解除 ES8311 DAC 静音 + 打开功放, 播放结束后静音功放。
 * 音量走系统"提示音音量"档(NVS, 对数曲线), 不再满幅输出。
 *
 * @param[in] pcm_stereo 立体声 16-bit PCM 缓冲 (L/R 交错)
 * @param[in] frames     帧数 (每帧 = 2 个 int16)
 * @return ESP_OK 成功
 */
esp_err_t audio_play_pcm(const int16_t *pcm_stereo, size_t frames);

/**
 * @brief 播放 SD 卡上的 WAV 音频文件 (NFC AUDIO 字段)
 *
 * 读取整个 WAV(PCM) 文件进内存后解析 RIFF/fmt/data 块, 统一转换为 I2S 固定配置
 * (44.1kHz/16bit/立体声) 再播放: 8bit 无符号→16bit 有符号, 单声道→双声道复制,
 * 采样率≠44.1k 时最近邻重采样。音量取 audio_get_beep_volume()。
 *
 * @param[in] path WAV 文件完整路径 (如 "/sdcard/ding.wav"), 建议 PCM 8/16bit,
 *                 8k~48k 采样率, 短音效(整文件缓存上限 2MB)
 * @return ESP_OK 成功; ESP_ERR_NOT_FOUND 文件不存在; ESP_ERR_NOT_SUPPORTED 格式不支持
 *         (非 PCM/位宽非 8|16/声道非 1|2/采样率超范围); 其他参见 esp_err_t
 */
esp_err_t audio_play_file(const char *path);

/**
 * @brief 播放 SD 卡上的 MP3 文件 (NFC AUDIO 字段, 流式解码)
 * @details 固件原本只认 WAV(PCM), 不支持压缩格式; MP3 压缩比高, 一段几十秒的音乐
 *          若解成 WAV 会远超 2MB 内存上限, 故单独做一路流式解码(dr_mp3): 边从 SD 读
 *          边解边喂 I2S, 常驻内存只有一小块解码缓冲。
 *          输出固定 44.1k/16bit/立体声(与 I2S 配置一致): 采样率不同会软件线性插值
 *          重采样; 单声道复制到左右; 多声道取前两个。复用 s_tx_abort 中止 + 功放即时静音。
 * @param[in] path MP3 文件完整路径 (如 "/sdcard/zzz.mp3")
 * @return ESP_OK 成功; ESP_ERR_NOT_FOUND 打不开; ESP_ERR_NOT_SUPPORTED 非 mp3/损坏
 */
esp_err_t audio_play_mp3(const char *path);

/**
 * @brief 中止当前正在进行的音频播放(提示音 / PCM / WAV)
 *
 * 置位中止标志并立刻静音功放; 正在分片写入的播放循环会在下一片之前退出。
 * 用于"刷卡中途取消刷卡动作"。没有正在播放时调用是安全的空操作。
 */
void audio_stop(void);

/**
 * @brief 查询文件音频是否正在播放
 *
 * audio_play_file() 是"入队即返回", 因此调用方不能以它的返回值判断播放是否结束。
 * 该函数返回 audio_playback_task 当前是否仍在播放某个文件。
 */
bool audio_is_playing(void);

/**
 * @brief 音频输出是否忙(文件播放 / TTS PCM / 对讲 / 功放仍在开)
 *
 * 供"不要在播报中做重操作"的场景使用(如壁纸轮播避让)。
 */
bool audio_is_busy(void);

/**
 * @brief 音频硬件自检: 播一声 1kHz 短鸣并把关键状态打到日志
 *
 * 排查"刷卡无声"的分水岭:
 *   - 听得到 -> codec/功放/喇叭都正常, 问题在 NFC 动作链路或音频文件
 *   - 听不到 -> 问题在功放使能脚 / I2S 时钟 / codec 输出通路 / 喇叭本身
 */
void audio_selftest(void);

/**
 * @brief 调试/实验入口(可回退): 切换 TTS 路径的 ES8311 DAC 配置频率
 *
 * 产品默认(false): audio_play_pcm 每片(≤1024 帧, 约 23ms)都执行一次
 * es8311_dac_power_on()(4 次 I2C 写, 约 43 次/秒)。
 * 传入 true 则同一 PA 播放会话内只配置一次(PA 关断后自动复位), 仅用于
 * 隔离实验的 A/B 听感对比, 不改变任何音频数据/格式。默认 false,
 * 不影响产品行为。
 */
void audio_debug_set_dac_cfg_once(bool on);

/**
 * @brief 调试/实验入口: 自启动以来 es8311_dac_power_on() 实际执行次数
 *        (用于量化"每片都配"到底配了多少次)
 */
uint32_t audio_debug_dac_cfg_count(void);

/**
 * @brief 读取系统音量（提示音/语音播报共用，取值 0~100，默认 50）
 *        返回 audio_init 时缓存的 NVS("settings"/"beep_vol") 值, 播放路径
 *        内不读 NVS —— 避免音频任务在 PSRAM 栈回退状态下发起 flash 操作
 *        触发缓存禁用断言(cache_utils.c:127, 实测播 MP3 必现重启)。
 */
uint8_t audio_get_beep_volume(void);

/**
 * @brief 更新系统音量缓存(0~100)。设置页滑块改动后调用, 与其 NVS 持久化
 *        写入配套; 本函数只改内存缓存, 不写 NVS。
 */
void audio_set_beep_volume(uint8_t vol);

/**
 * @brief 深睡前把 ES8311 置入 power-down
 *
 * 关机路径原本只停播放/关功放, ES8311 仍保持 CSM_ON、DAC/HP/模拟时钟供电,
 * 深睡时可持续消耗数 mA。本函数在 audio_stop() 之后写寄存器:
 * 关 DAC/HP/模拟/PGA/时钟, 最后 CSM_OFF。唤醒后系统重启, audio_init()
 * 会重新初始化, 不影响功能。
 */
void audio_power_down_for_sleep(void);

#ifdef __cplusplus
}
#endif
