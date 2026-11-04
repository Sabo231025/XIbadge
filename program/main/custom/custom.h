/*
* Copyright 2024 NXP
* NXP Proprietary. This software is owned or controlled by NXP and may only be used strictly in
* accordance with the applicable license terms. By expressly accepting such terms or by downloading, installing,
* activating and/or otherwise using the software, you are agreeing that you have read, and that you agree to
* comply with and are bound by, such license terms.  If you do not agree to be bound by the applicable license
* terms, then you may not retain, install, activate or otherwise use the software.
*/

#ifndef __CUSTOM_H_
#define __CUSTOM_H_
#ifdef __cplusplus
extern "C" {
#endif

#include "gui_guider.h"

void custom_init(lv_ui *ui);

/** @brief 直接设置 12/24 小时制(true=24h)并持久化, 立即刷新时钟显示(BLE 配置用) */
void custom_set_time_format(bool use_24h);
/** @brief 读取当前时间制式(true=24h) */
bool custom_is_24h(void);

void analog_clock_ready_cb();
#ifdef __cplusplus
}
#endif
#endif /* EVENT_CB_H_ */
