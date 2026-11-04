#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

/* 视频安全区: 顶部留给状态栏, 底部留给控制条(均不被视频裸 blit 覆盖) */
#define VIDEO_TOP_RESERVED    28
#define VIDEO_BOTTOM_RESERVED 72

#ifdef __cplusplus
extern "C" {
#endif

/** @brief 注册播放结束回调(自然播完/失败/中止都会调用; 传 NULL 注销) */
void video_set_end_callback(void (*cb)(void));

/**
 * @brief 单帧视频原语: 解码指定 JPEG 文件并直接 blit 到 LCD(居中)
 *
 * 复用现有 DecodeImg() (esp_jpeg) 解码 + lcd_blit_rgb565() 上屏，
 * 与画廊走同一套解码链路。供快速验证解码->上屏，也作为逐帧基础。
 *
 * @param path SD 卡上的 JPEG 路径, 如 "/sdcard/foo.jpg"
 * @return ESP_OK 成功上屏; 其他见 esp_err_t
 */
esp_err_t video_play_frame(const char *path);

/**
 * @brief Demo 入口: 取 SD 卡第一个 .avi/.mjpeg 视频循环播放(异步)。
 *
 * 找不到视频时返回 ESP_ERR_NOT_FOUND(提示用户放一个到 IMG_BASE_PATH)。
 * 这是"先单帧验证再扩展"的最终落点: 已接入真实 MJPEG 多帧循环。
 */
esp_err_t video_play_demo(void);

/**
 * @brief 播放 SD 卡上的 MJPEG 视频(.avi 容器 或 .mjpeg 裸流)。
 *
 * 异步: 立即返回, 解码-上屏循环在独立任务中执行(避免阻塞 NFC/LVGL)。
 * 支持的封装:
 *   - AVI: 解析 RIFF/LIST/movi, 抽取每个 "00dc"(MJPEG) 帧解码。
 *   - MJPEG 裸流: 直接扫描 FFD8..FFD9 边界逐张解码。
 * 循环播放; 调 video_play_stop() 中止。已在上演时再次调用会先停后播。
 *
 * @param path 视频文件路径, 如 "/sdcard/clip.avi"
 * @return ESP_OK 已开始播放; ESP_ERR_INVALID_ARG 空路径; 其他见 esp_err_t
 */
esp_err_t video_play_file(const char *path);

/**
 * @brief 中止正在进行的视频播放(若在播放)。
 * @return ESP_OK 已中止或本就空闲
 */
esp_err_t video_play_stop(void);

/**
 * @brief 是否正在播放视频。
 */
bool video_is_playing(void);

/* ---------------- 进度与拖动 seek ----------------
 * 视频以"帧"为最小单位。UI 用 video_get_current_frame()/video_get_total_frames()
 * 计算进度; 拖动进度条时调 video_seek_frame()/video_seek_ratio()。
 * 未播放或总帧未知时 total 返回 0。
 */
uint32_t video_get_total_frames(void);
uint32_t video_get_current_frame(void);
uint32_t video_get_fps(void);

/* 软 seek: 跳到第 frame 帧(从0计)。播放循环会快进(不解码)到目标帧后恢复。
 * frame 超出 total 时按末帧处理。不在播放则忽略。 */
void video_seek_frame(uint32_t frame);

/* 按 0..1000 千分比 seek (permille=500 即中点) */
void video_seek_ratio(uint16_t permille);

#ifdef __cplusplus
}
#endif
