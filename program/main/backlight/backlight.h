#pragma once

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化背光管理：LEDC 配置 + 空闲调光 + 触摸/NFC 唤醒 + 亮度持久化
 *
 * 取代原先 pages.c 中的 pwm_init() LEDC 配置。调用点不变（main.c 仍调 pwm_init()）。
 */
void backlight_init(void);

/**
 * @brief 设置激活亮度并持久化到 NVS
 * @param percent 1..100（0 视为 1，避免全灭无法看清）
 */
void backlight_set_percent(uint8_t percent);

/**
 * @brief 只应用激活亮度, 不写 NVS (P2-30: 设置页滑块拖动过程用)
 * @param percent 1..100（0 视为 1）
 *
 * 拖动中每档调用一次仅改 LEDC 占空比; 松手后再调 backlight_set_percent() 持久化一次。
 */
void backlight_apply_percent(uint8_t percent);

/** @brief 读取当前激活亮度 (1..100) */
uint8_t backlight_get_percent(void);

/** @brief 背光是否处于熄灭态(自动熄屏或睡眠强制熄灭) */
bool backlight_is_off(void);

/**
 * @brief 标记一次用户活动（任务上下文中调用）
 *
 * 触摸中断 / NFC 中断会通过 ISR 置位待处理标志，由空闲定时器在任务上下文中
 * 调用本函数恢复亮度；也可在其它交互（如 BLE 收图）中直接调用。
 */
void backlight_mark_activity(void);

/**
 * @brief 读取上次用户活动的时间戳(微秒, esp_timer 基准)
 *
 * 供电源管理模块判断"闲置多久"以触发自动深度睡眠。
 */
int64_t backlight_get_last_activity_us(void);

/**
 * @brief 配置空闲策略
 * @param dim_ms   无操作后多久进入调光（毫秒）
 * @param off_ms   无操作后多久进入熄灭（毫秒，需 > dim_ms）
 * @param dim_pct  调光时的亮度百分比 (1..100)
 */
void backlight_set_idle_thresholds(uint32_t dim_ms, uint32_t off_ms, uint8_t dim_pct);

/**
 * @brief 只更新运行态空闲策略, 不写 NVS (P2-30: 滑块拖动过程用)
 *
 * 松手后由调用方调 backlight_set_idle_thresholds() 持久化一次。
 */
void backlight_apply_idle_thresholds(uint32_t dim_ms, uint32_t off_ms, uint8_t dim_pct);

/**
 * @brief 关机/深睡前强制关闭背光（不持久化亮度，不可被空闲定时器/活动回调重新点亮）
 *
 * 与 backlight_set_percent(0) 的区别：后者把 0 视为 1%，且随后任何活动都会恢复亮度；
 * 本函数停掉 LEDC 并锁存为全灭，用于关机序列中"关背光"这一步。
 */
void backlight_off_for_sleep(void);

#ifdef __cplusplus
}
#endif
