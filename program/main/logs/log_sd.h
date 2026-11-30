#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* 把 ESP_LOG 串口输出额外落盘到 /sdcard/log/boot.log (排障用)。
 * 必须在 fatfs_init() 之后调用; 调一次即可。SD 未挂载时静默跳过。 */
void log_sd_init(void);

#ifdef __cplusplus
}
#endif
