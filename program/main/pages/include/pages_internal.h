#pragma once

/* ===================================================================
 * P5.3: pages 模块内部共享符号 (跨编译单元)
 * -------------------------------------------------------------------
 * 仅限 pages*.c 内部使用；外部模块一律包含 pages.h。
 * =================================================================== */

#include <stdbool.h>
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* pages.c: 向后台 worker 池提交任务; 队列满/未初始化返回 false */
bool pages_worker_submit(void (*fn)(void *arg), void *arg);

/* pages.c: 在对象上启用右滑返回手势 (close_fn 为 void(void) 关闭回调) */
void page_enable_swipe_back(lv_obj_t *obj, void (*close_fn)(void));

/* pages.c 定义: 首页壁纸文件名 (相册页读取用于高亮当前壁纸) */
extern char *img_filename;

#ifdef __cplusplus
}
#endif
