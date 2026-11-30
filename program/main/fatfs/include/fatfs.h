#include "jpeg_decoder.h"
#include <stdint.h>
#include <stdbool.h>

#define FAT_IMG_NAME_LEN 48

void fatfs_init();
void fatfs_list_all_filenames(const char *dir_path, bool recursive);
/* 打印 /sdcard 根下的所有媒体文件清单(wav/gif/jpg/png), 用于排查"刷卡无声" */
void fatfs_list_media_assets(void);
esp_err_t DecodeImg(char *imgpath,uint8_t** imgData,esp_jpeg_image_output_t *outimage);
/* 按指定缩放解码 JPEG(用于相册缩略图等小图场景,省内存)
 * scale 取值见 esp_jpeg_image_scale_t: 0=原尺寸 1=1/2 2=1/4 3=1/8
 * 调用方负责 free(*imgData) */
esp_err_t DecodeImgScaled(char *imgpath, uint8_t scale, uint8_t **imgData, esp_jpeg_image_output_t *outimage);
/* 自动档位缩放解码(壁纸/相册大图): 按源图长边在 1/2、1/4、1/8 中选
 * "最小但仍不小于 min_dim"的档位。用于避免 1080p/4K 全尺寸解码爆内存。 */
esp_err_t DecodeImgScaledAuto(char *imgpath, uint16_t min_dim, uint8_t **imgData, esp_jpeg_image_output_t *outimage);
void fatfs_remove_allData(const char *dir_path);
bool fats_img_isOK(char* img_path);
esp_err_t fatfs_write_file(const char *path, const uint8_t *data, size_t len);
uint8_t fat_get_all_img_names(char names[][FAT_IMG_NAME_LEN], uint8_t max_count);

/* 查询 SD 卡容量(需已挂载)。
 * 成功返回 ESP_OK 并填入 total_bytes / free_bytes; 未挂载返回 ESP_ERR_INVALID_STATE */
esp_err_t fatfs_get_space(uint64_t *total_bytes, uint64_t *free_bytes);

/* SD 卡访问互斥锁(图传/NFC 编辑器并发写 SD 保护, 与 fatfs.c 内部实现配对使用) */
void fatfs_lock(void);
void fatfs_unlock(void);

/* 带超时的 SD 卡互斥锁: 在 timeout_ms 内拿到锁返回 true;
 * 超时返回 false(调用方必须放弃本次 FAT 访问并降级, 不能继续裸操作)。
 * 互斥量尚未创建( FATFS 初始化前)时按既有 fatfs_lock() 语义放行并返回 true。 */
bool fatfs_lock_timeout(uint32_t timeout_ms);

/* 查询 SD 卡是否已挂载(挂载成功=已插入且可访问; 未挂载=未插入/接触不良/损坏) */
bool fatfs_is_mounted(void);

/* 实时探测卡是否在位且可读(后台监控任务每 2s 用 opendir 探测一次)。
 * 与 fatfs_is_mounted 的区别: 本函数跟随热插拔变化 —— 拔卡后变 false,
 * 重新插卡自动重挂载后变 true。状态栏 SD 图标请用这个。 */
bool fatfs_sd_alive(void);