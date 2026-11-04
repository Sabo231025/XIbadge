#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化电池电压检测。
 *
 * 受 gpio.h 中 BATTERY_SENSE_ENABLED 控制:
 *   =0  (当前板默认): VBAT 未引到 MCU, 初始化仅打印提示, 后续读取返回
 *       ESP_ERR_NOT_SUPPORTED, 屏上指示显示 "--"。
 *   =1  : 需先在硬件上加 VBAT 分压电阻到 PIN_BAT_ADC(见 gpio.h 注释),
 *       此函数配置 ADC + 标定, 之后可读取电压/电量。
 *
 * @return ESP_OK 成功(或已正确降级); 其他见 esp_err_t
 */
esp_err_t battery_init(void);

/** @brief 是否有可用的电池检测硬件(= BATTERY_SENSE_ENABLED) */
bool battery_available(void);

/**
 * @brief 读取电池电压(VBAT, 单位 mV)
 * @param mv 输出: 电压毫伏; 不可用时返回 ESP_ERR_NOT_SUPPORTED
 */
esp_err_t battery_get_voltage_mv(uint32_t *mv);

/**
 * @brief 读取电量百分比(0..100)
 * @param pct 输出; 不可用时返回 ESP_ERR_NOT_SUPPORTED
 */
esp_err_t battery_get_percent(uint8_t *pct);

/** @brief 在屏右上角绘制电量指示(电池图标 + 填充比例) */
void battery_draw_indicator(void);

#ifdef __cplusplus
}
#endif
