#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
#include "esp_sleep.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化电源管理: 长按 KEY 睡眠 + 闲置自动深度睡眠。
 *
 * 本板无 PMIC 硬断电(TP4056+SGM6036 始终供电), "省电"指 ESP32 深度睡眠
 * (RTC 域保留, 电流降至数十 µA)。唤醒源: KEY(GPIO0) 与 触摸(GPIO4) 低电平(ext1)。
 * 长按 KEY 3s 进入深度睡眠; 无用户活动达阈值(默认 5min)自动进入深度睡眠。
 */
void power_init(void);

/** @brief 立即进入深度睡眠(由长按/闲置逻辑调用; 不会返回) */
void power_enter_deep_sleep(void);

/** @brief 配置闲置多少分钟后自动深度睡眠(默认 5, 最少 1) */
void power_set_idle_sleep(uint32_t minutes);

/**
 * @brief 只更新运行态闲置睡眠时长, 不写 NVS (P2-30: 滑块拖动过程用)
 *
 * 松手后由调用方调 power_set_idle_sleep() 持久化一次。
 */
void power_apply_idle_sleep(uint32_t minutes);

/** @brief 开关"长按 KEY 睡眠"功能 */
void power_set_long_press_enabled(bool en);

/** @brief 读取本次启动的唤醒原因(深度睡眠唤醒后用) */
esp_sleep_wakeup_cause_t power_get_wakeup_cause(void);

/**
 * @brief 获取"忙碌锁": 持有期间禁止自动深度睡眠(引用计数, 可重入)
 *
 * 背景: 闲置自动睡眠以"最后一次用户活动"为判据, 而 BLE 收包并不算用户活动,
 *       导致大图传输(数分钟)进行到一半被强制深度睡眠——设备重启、接收缓冲丢失。
 * 用法: 传输开始时 lock, 每收到一包调用 power_busy_touch() 刷新进度时间戳,
 *       传输结束或异常中止时 unlock(必须与 lock 严格配对)。
 * 保护: 锁持有超过 10 分钟无任何进展视为对端异常断开, 自动强制解除, 避免
 *       对端崩溃时设备永远无法进入低功耗。
 * 注意: 本锁仅阻止"闲置自动睡眠", 长按 KEY 仍可强制睡眠(用户主动意图优先)。
 */
void power_busy_lock(void);

/** @brief 释放"忙碌锁"(与 power_busy_lock 配对, 多释放一次会被忽略) */
void power_busy_unlock(void);

/** @brief 刷新忙碌进度时间戳, 证明传输仍在进行(防止被判为僵死) */
void power_busy_touch(void);

/** @brief 查询当前是否持有忙碌锁 */
bool power_is_busy(void);

#ifdef __cplusplus
}
#endif
