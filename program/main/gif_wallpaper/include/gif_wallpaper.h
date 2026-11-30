#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 动态壁纸模块初始化(创建互斥锁)
 *
 * 必须在 LVGL 初始化之后、任何 show/stop 之前调用一次。
 */
void gif_wallpaper_init(void);

/**
 * @brief 把 SD 卡上的 GIF 作为独立全屏动态展示层显示在主屏
 *
 * 实现要点:
 *   - 整个 GIF 文件一次读入 PSRAM, 由独立任务(核1、低优先级)用 AnimatedGIF
 *     解码出 RGB565 整帧, 再通过 lcd_blit_rgb565() 直接刷到面板; 解码/刷屏
 *     不经过 LVGL 刷新流程, 音频任务始终可抢占。
 *   - 显示期间创建黑底全屏 layer, 隐藏 JPEG 壁纸/时间/日期/顶部状态栏; 长按可切换 UI 显示/隐藏。
 *   - 固件不做实时缩放, GIF 素材应预处理为 360x360; 停止时自动恢复普通 UI。
 *   - 同一时刻只允许一个动态壁纸; 再次调用会先停旧的再加载新的。
 *   - 播放期间不持有 power 忙碌锁(卡死保护交给闲置睡眠流程), 避免设备无法休眠。
 *
 * @param path GIF 文件完整路径, 如 "/sdcard/cat.gif"
 * @return ESP_OK 已开始显示; ESP_ERR_NOT_FOUND 文件不存在;
 *         ESP_ERR_INVALID_SIZE 文件超过上限(3MB) 或画布超过 480x480;
 *         ESP_ERR_NO_MEM 内存不足; ESP_ERR_TIMEOUT 拿不到 LVGL 锁
 */
esp_err_t gif_wallpaper_show(const char *path);

/**
 * @brief 停止 GIF 展示层并恢复普通 UI(若当前没有动态壁纸则为空操作)
 */
void gif_wallpaper_stop(void);

/**
 * @brief 当前是否有动态壁纸在显示
 */
bool gif_wallpaper_is_active(void);

/**
 * @brief 文件名是否为 GIF(按扩展名 .gif 判断, 不区分大小写)
 *
 * 供 NFC 规则解析器区分"走 GIF 播放器"还是"走 JPEG 壁纸链路"。
 */
bool gif_wallpaper_is_gif_name(const char *filename);

#ifdef __cplusplus
}
#endif
