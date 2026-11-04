#pragma once

/* ===================================================================
 * P5.3: pages 模块内部共享符号 (跨编译单元)
 * -------------------------------------------------------------------
 * 仅限 pages*.c 内部使用；外部模块一律包含 pages.h。
 * =================================================================== */

#include <stdbool.h>
#include <stddef.h>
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

/* pages.c: 读侧安全拷贝当前壁纸名(P2-29)。临界区内只做定长拷贝, 副本在锁外使用;
 * 返回拷贝长度, 0 表示当前无壁纸名。禁止在锁外直接解引用 img_filename。 */
size_t nvs_img_filename_copy(char *out, size_t cap);

#ifdef __cplusplus
}
#endif
