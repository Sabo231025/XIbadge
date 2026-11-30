#include "esp_err.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "driver/spi_common.h"
#include "driver/spi_master.h"
#include "esp_spiffs.h"
#include "sdmmc_cmd.h"
#include "fatfs.h"
#include "gpio.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

static const char *TA = "FATFS";
static SemaphoreHandle_t s_fs_mutex;
static bool s_sd_mounted = false;
/* 热插拔支持: 保存挂载句柄与总线/槽位配置, 拔卡后可自动重新挂载 */
static sdmmc_card_t *s_sd_card = NULL;
static sdmmc_host_t s_sd_host_cfg;
static sdspi_device_config_t s_sd_slot_cfg;
static volatile bool s_sd_alive = false;   /* 卡在位且可读(SD 监控任务维护) */

bool fatfs_is_mounted(void) { return s_sd_mounted; }
bool fatfs_sd_alive(void) { return s_sd_alive; }

void fatfs_lock(void)
{
    if (s_fs_mutex != NULL) {
        xSemaphoreTake(s_fs_mutex, portMAX_DELAY);
    }
}

/* 带超时版本: 供不能无限等待的调用方(如 NFC 映射文件热重载/保存)使用。
 * 超时返回 false, 调用方负责打日志并降级; 此函数本身不释放调用方未持有的锁。
 * 互斥量未创建时沿用 fatfs_lock 的放行语义返回 true, 避免初始化前调用死等。 */
bool fatfs_lock_timeout(uint32_t timeout_ms)
{
    if (s_fs_mutex == NULL) {
        return true;
    }
    return xSemaphoreTake(s_fs_mutex, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

void fatfs_unlock(void)
{
    if (s_fs_mutex != NULL) {
        xSemaphoreGive(s_fs_mutex);
    }
}





/* SD 卡写入自检: 挂载后立刻写 4KB 再回读校验。
 * 目的: 让"能挂载能读、但写不了"这类问题在启动日志里就暴露出来,
 * 而不是等到用户推图失败(临时文件 fopen 失败 errno=5)才发现。 */
static void fatfs_write_selftest(void)
{
    const char *path = IMG_BASE_PATH "/.wtest";
    const size_t n = 4096;
    uint8_t *buf = malloc(n);
    if (buf == NULL) {
        ESP_LOGW(TA, "写入自检跳过: 内存不足");
        return;
    }
    for (size_t i = 0; i < n; i++) {
        buf[i] = (uint8_t)(i * 7u + 3u);
    }

    FILE *f = fopen(path, "wb");
    if (f == NULL) {
        ESP_LOGE(TA, "SD 卡不可写! fopen(wb) 失败 errno=%d —— 图传必然失败", errno);
        free(buf);
        return;
    }
    size_t w = fwrite(buf, 1, n, f);
    int ce = fclose(f);
    if (w != n || ce != 0) {
        ESP_LOGE(TA, "SD 卡写入失败! fwrite=%u/%u fclose=%d errno=%d "
                     "(检查 SPI 频率/走线/卡写保护/卡是否损坏)",
                 (unsigned)w, (unsigned)n, ce, errno);
        free(buf);
        remove(path);
        return;
    }

    memset(buf, 0, n);
    f = fopen(path, "rb");
    if (f == NULL) {
        ESP_LOGE(TA, "写入自检: 回读打开失败 errno=%d", errno);
        free(buf);
        return;
    }
    size_t r = fread(buf, 1, n, f);
    fclose(f);
    bool ok = (r == n);
    if (ok) {
        for (size_t i = 0; i < n; i++) {
            if (buf[i] != (uint8_t)(i * 7u + 3u)) { ok = false; break; }
        }
    }
    ESP_LOGI(TA, "SD 卡写入自检%s (回读 %u 字节)", ok ? "通过" : "失败: 数据不一致", (unsigned)r);
    free(buf);
    remove(path);
}

/* SD 热插拔: 尝试挂载一次(卡不在位时静默失败), fatfs_init 与监控任务共用。
 * 只允许在 s_sd_mounted == false 时调用(SPI 总线只初始化一次, 在 fatfs_init 里)。 */
static bool sd_try_mount(void)
{
    esp_vfs_fat_sdmmc_mount_config_t mount_config = {
        .format_if_mount_failed = false,
        .max_files = 8,
        .allocation_unit_size = 16 * 1024,
    };
    sdmmc_card_t *card = NULL;
    esp_err_t err = esp_vfs_fat_sdspi_mount(IMG_BASE_PATH, &s_sd_host_cfg, &s_sd_slot_cfg,
                                            &mount_config, &card);
    if (err != ESP_OK) {
        return false;
    }
    s_sd_card = card;
    s_sd_mounted = true;
    ESP_LOGI(TA, "SD 卡挂载成功: %s", IMG_BASE_PATH);
    /* 打印卡的 CSD/接口信息(容量/速度等级/协商频率上限), 排查读卡慢时先看这里.
     * 注意: sdmmc_card_print_info 直接写 stdout, 不受日志级别控制, 每次开机
     * 固定输出 6 行; 量产默认关闭, 排查时把下面的开关改成 1 再烧录. */
    #define FATFS_CARD_INFO_LOG 0
#if FATFS_CARD_INFO_LOG
    sdmmc_card_print_info(stdout, card);
#endif
    /* 自检与孤儿清理必须持锁: 热插拔重挂载瞬间, 其他任务可能已开始持锁 IO */
    fatfs_lock();
    fatfs_write_selftest();
    /* 开机清理孤儿临时文件: 图传断点续传的 .tmp_* 与 NFC 编辑的 .nfc_*.tmp,
     * 中断/断连后残留在卡上(0 字节或半截), 不会被任何会话恢复 —— 开机时
     * 不可能有进行中的传输, 直接删除。残留文件曾被误设为壁纸导致无壁纸。 */
    {
        DIR *d = opendir(IMG_BASE_PATH);
        if (d != NULL) {
            struct dirent *e;
            int removed = 0;
            while ((e = readdir(d)) != NULL) {
                if (strncmp(e->d_name, ".tmp_", 5) == 0 ||
                    strncmp(e->d_name, ".nfc_", 5) == 0) {
                    char p[300];
                    snprintf(p, sizeof(p), IMG_BASE_PATH "/%s", e->d_name);
                    if (remove(p) == 0) removed++;
                }
            }
            closedir(d);
            if (removed > 0) ESP_LOGI(TA, "已清理 %d 个孤儿临时文件", removed);
        }
    }
    fatfs_unlock();
    return true;
}

/* SD 监控任务: 2s 周期探测"卡在位且可读"(状态栏 SD 图标的实时依据)。
 * 拔卡 → opendir 探测失败 → 卸载等待重插; 插回 → 自动重新挂载。
 * 阻塞型任务(可能等 fatfs_lock 数秒), 按项目惯例不注册 TWDT。 */
#define SD_MONITOR_PERIOD_MS 2000
static void sd_monitor_task(void *arg)
{
    (void)arg;
    for (;;) {
        bool alive = false;
        if (s_sd_mounted) {
            fatfs_lock();
            DIR *d = opendir(IMG_BASE_PATH);
            if (d != NULL) {
                /* 只 opendir 不够: 卡接触不良时会出现"能开目录但读不出数据"
                 * (实测 errno=5, 目录列表为空但文件数据其实还在), 至少成功
                 * 读一条目录项(或确认是空目录)才判定可读 */
                errno = 0;
                struct dirent *e = readdir(d);
                alive = (e != NULL) || (errno == 0);
                closedir(d);
            }
            fatfs_unlock();
            if (!alive) {
                /* 卡疑似拔出: 卸载 VFS 等待重插。只有卸载真正成功才能清状态:
                 * 仍有打开句柄时 esp_vfs_fat_sdcard_unmount() 会失败而 VFS 保持注册,
                 * 此时若把 s_sd_mounted 置 false, 下一轮 sd_try_mount() 会一直返回
                 * ESP_ERR_INVALID_STATE, 热插拔后再也挂不上。失败时保留挂载状态,
                 * 下一轮重试(通常只是有任务恰好还开着文件, 很快会关闭)。 */
                fatfs_lock();
                esp_err_t uerr = esp_vfs_fat_sdcard_unmount(IMG_BASE_PATH, s_sd_card);
                fatfs_unlock();
                if (uerr == ESP_OK) {
                    s_sd_card = NULL;
                    s_sd_mounted = false;
                    ESP_LOGW(TA, "SD 卡探测失败, 已卸载等待重新插入");
                } else {
                    ESP_LOGW(TA, "SD 卡探测失败, 但卸载未成功(%s), 保留挂载状态下轮重试",
                             esp_err_to_name(uerr));
                }
            }
        } else {
            if (sd_try_mount()) {
                alive = true;
                ESP_LOGI(TA, "SD 卡重新插入, 热挂载成功");
            }
        }
        s_sd_alive = alive;
        vTaskDelay(pdMS_TO_TICKS(SD_MONITOR_PERIOD_MS));
    }
}

void fatfs_init(void) {
    /* 更新后原理图: 图片存储改为 microSD 卡 (U10, SPI 模式)
     * CLK17 / MOSI(CMD)18 / MISO(DAT0)46 / CS(DAT3)38 -> SPI3_HOST */
    esp_err_t err;

    /* 注意: SDSPI_*_DEFAULT 宏展开是花括号初始化器, 不能直接赋值, 须套复合字面量 */
    s_sd_host_cfg = (sdmmc_host_t)SDSPI_HOST_DEFAULT();
    s_sd_host_cfg.slot = SD_SPI_HOST;
    /* 20MHz 下实测: 挂载与读取正常, 但写入返回 FR_DISK_ERR(errno=5), 图传临时文件
     * 无法创建。SPI 模式 SD 卡对走线质量敏感, 降至 10MHz 换取稳定性(吞吐仍远高于
     * BLE 图传速率, 不是瓶颈)。若仍偶发可再降到 5000。 */
    /* 10MHz 下仍偶发"探测失败→整卡卸载"(实测: 相册批量解码的连续读突发
     * 必触发一次掉线, 缩略图全黑)。按预留方案降到 5MHz 换取突发读稳定。
     * 2026-11 阶段6 曾升到 10MHz 复测; 用户反馈"播放音频要等很久才出声",
     * 是本次唯一影响所有文件读的改动, 先回退这一行做对照组(其余阶段保留)。 */
    s_sd_host_cfg.max_freq_khz = 5000;

    /* v5.5.5: sdspi_device_config_t 不再包含 gpio_miso/mosi/sck,
     * 需要先通过 spi_bus_initialize 配置 SPI 总线引脚 */
    spi_bus_config_t bus_cfg = {
        .mosi_io_num = PIN_SD_MOSI,
        .miso_io_num = PIN_SD_MISO,
        .sclk_io_num = PIN_SD_CLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        /* 单次 SPI 传输上限: 2048 → 8192(8KB)。SDSPI 按此申请 DMA 缓冲,
         * 8KB 能把 512B 扇区的多次小传输合并成大块, 提升顺序读吞吐;
         * 频率仍保持 5MHz(走线稳定性优先, 不一起提高)。 */
        .max_transfer_sz = 8192,
    };
    err = spi_bus_initialize(SD_SPI_HOST, &bus_cfg, SDSPI_DEFAULT_DMA);
    if (err != ESP_OK) {
        ESP_LOGE(TA, "SD SPI bus init failed: %s", esp_err_to_name(err));
        return;
    }

    s_sd_slot_cfg = (sdspi_device_config_t)SDSPI_DEVICE_CONFIG_DEFAULT();
    s_sd_slot_cfg.host_id = SD_SPI_HOST;
    s_sd_slot_cfg.gpio_cs = PIN_SD_CS;

    /* 互斥锁须先于首次挂载创建: 自检/监控任务的文件操作都会走 fatfs_lock */
    if (s_fs_mutex == NULL) {
        s_fs_mutex = xSemaphoreCreateMutex();
    }

    if (!sd_try_mount()) {
        ESP_LOGW(TA, "SD 卡未挂载(未插卡/接触不良/卡异常), 每 %d 秒自动重试, 其余功能正常",
                 SD_MONITOR_PERIOD_MS / 1000);
    }
    s_sd_alive = s_sd_mounted;

    /* 热插拔监控任务(2s 周期探测 + 自动重挂载) */
    if (xTaskCreate(sd_monitor_task, "sd_mon", 6144, NULL, 2, NULL) != pdPASS) {
        ESP_LOGE(TA, "SD 监控任务创建失败(热插拔不可用)");
    }
}



/* ---- 媒体资产清单 (排查"刷卡无声/换图失败"用) ----
 * 打印 /sdcard 根下所有 .wav / .gif / .jpg / .png 及其大小。
 * 目的: 一眼看出 nfc_map.txt 里引用的文件名到底在不在卡上 ——
 *       文件不存在时 audio_play_file() 只返回 ESP_ERR_NOT_FOUND,
 *       换图路径更是会直接静默失败, 不打印清单很难判断是"软件坏"还是"没拷文件"。 */
void fatfs_list_media_assets(void)
{
    fatfs_lock();
    DIR *dir = opendir(IMG_BASE_PATH);
    if (dir == NULL) {
        ESP_LOGE(TA, "媒体清单: 无法打开目录 %s (SD 卡未挂载?)", IMG_BASE_PATH);
        fatfs_unlock();
        return;
    }
    static const char *exts[] = { ".wav", ".gif", ".jpg", ".jpeg", ".png" };
    int counts[sizeof(exts) / sizeof(exts[0])] = { 0 };

    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.') continue;   /* 跳过 . / .. / 隐藏文件 */
        struct stat st;
        char full[512];
        snprintf(full, sizeof(full), "%s/%s", IMG_BASE_PATH, entry->d_name);
        if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) continue;

        const char *dot = strrchr(entry->d_name, '.');
        if (dot == NULL) continue;
        for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i++) {
            if (strcasecmp(dot, exts[i]) == 0) {
                ESP_LOGI(TA, "媒体清单 %s: %s (%ld 字节)",
                         exts[i], entry->d_name, (long)st.st_size);
                counts[i]++;
                break;
            }
        }
    }
    closedir(dir);
    fatfs_unlock();
    ESP_LOGI(TA, "媒体清单统计: wav=%d gif=%d jpg/jpeg=%d png=%d",
             counts[0], counts[1], counts[2] + counts[3], counts[4]);
}


void fatfs_remove_allData(const char *dir_path) {
    fatfs_lock();
    DIR *dir = opendir(dir_path);
    if (dir == NULL) {
        ESP_LOGE(TA, "无法打开目录: %s", dir_path);
        fatfs_unlock();
        return;
    }
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }
        char full_path[512];
        snprintf(full_path, sizeof(full_path), "%s/%s", dir_path, (char*)entry->d_name);
        struct stat file_stat;
        if (stat(full_path, &file_stat) != 0) {
            continue;
        }
        remove(full_path);
        ESP_LOGE(TA, "删除文件: %s", full_path);
    }
    closedir(dir);
    fatfs_unlock();
}

/* 假定调用方已持 s_fs_mutex 的版本: 供 fat_get_all_img_names() 在整段遍历
 * 已持锁的情况下复用, 避免对非递归互斥量重复加锁。 */
static bool fats_img_isOK_locked(const char *img_path)
{
    struct stat file_stat;
    if (img_path == NULL || stat(img_path, &file_stat) != 0 ||
        file_stat.st_size < 2) {
        return false;
    }

    uint8_t hdr[2];
    FILE *f = fopen(img_path, "rb");
    if (f == NULL) {
        return false;
    }

    errno = 0;
    size_t n = fread(hdr, 1, sizeof(hdr), f);
    fclose(f);

    if (n != sizeof(hdr)) {
        return false;
    }
    return hdr[0] == 0xFF && hdr[1] == 0xD8;
}

bool fats_img_isOK(char *img_path)
{
    fatfs_lock();
    bool ok = fats_img_isOK_locked(img_path);
    fatfs_unlock();
    return ok;
}

esp_err_t fatfs_write_file(const char *path, const uint8_t *data, size_t len)
{
    if (path == NULL || data == NULL || len == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    fatfs_lock();
    esp_err_t ret = ESP_FAIL;
    FILE *f = fopen(path, "wb");
    if (f == NULL) {
        ESP_LOGE(TA, "write open failed: %s", path);
        goto done;
    }

    size_t written = 0;
    while (written < len) {
        size_t n = fwrite(data + written, 1, len - written, f);
        if (n == 0) {
            ESP_LOGE(TA, "write failed at %zu/%zu errno=%d", written, len, errno);
            goto done;
        }
        written += n;
    }

    if (fflush(f) != 0) {
        ESP_LOGE(TA, "fflush failed: %s errno=%d", path, errno);
        goto done;
    }

    ret = ESP_OK;

done:
    if (f != NULL) {
        fclose(f);
    }
    fatfs_unlock();
    return ret;
}

/* 原实现有两个问题:
 *  1) 三次调用完全相同(本意是"逐步降级"但没改 cap), 属于无效重试;
 *  2) 强制 MALLOC_CAP_INTERNAL —— 本板内部 RAM 只有约 245KB(RAM 192K + 21K + DRAM 32K),
 *     还要同时供养 Bluedroid / WiFi / LVGL / SD 卡 DMA buffer, 一张 20KB 图片就
 *     分不出来, 于是日志里刷 "input buffer alloc failed" → "图片解码失败"。
 * 图片解码缓冲不参与 DMA, 完全该放 PSRAM(8MB)。改为 PSRAM 优先的降级链。 */
static void *fatfs_alloc(size_t size)
{
    void *ptr = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ptr == NULL) {
        ptr = heap_caps_malloc(size, MALLOC_CAP_8BIT);
    }
    if (ptr == NULL) {
        ptr = malloc(size);
    }
    return ptr;
}

static esp_err_t fatfs_read_file(const char *path, uint8_t **out_data, size_t *out_size)
{
    *out_data = NULL;
    *out_size = 0;

    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        ESP_LOGE(TA, "OPEN ERROR: %s", path);
        return ESP_FAIL;
    }

    if (fseek(f, 0, SEEK_END) != 0) {
        ESP_LOGE(TA, "fseek end failed: %s", path);
        fclose(f);
        return ESP_FAIL;
    }

    long file_size = ftell(f);
    if (file_size <= 0) {
        ESP_LOGE(TA, "invalid file size: %s", path);
        fclose(f);
        return ESP_FAIL;
    }

    if (fseek(f, 0, SEEK_SET) != 0) {
        ESP_LOGE(TA, "fseek set failed: %s", path);
        fclose(f);
        return ESP_FAIL;
    }

    uint8_t *buf = fatfs_alloc((size_t)file_size);
    if (buf == NULL) {
        ESP_LOGE(TA, "input buffer alloc failed (%ld bytes)", file_size);
        fclose(f);
        return ESP_ERR_NO_MEM;
    }

    size_t total = 0;
    while (total < (size_t)file_size) {
        errno = 0;
        size_t n = fread(buf + total, 1, (size_t)file_size - total, f);
        if (n == 0) {
            if (ferror(f)) {
                ESP_LOGE(TA, "fread error at %zu/%ld errno=%d", total, file_size, errno);
            }
            break;
        }
        total += n;
    }
    fclose(f);

    if (total != (size_t)file_size) {
        ESP_LOGE(TA, "文件读取不完整（预期：%ld 字节，实际：%zu 字节，errno=%d）",
                 file_size, total, errno);
        free(buf);
        return ESP_FAIL;
    }

    *out_data = buf;
    *out_size = total;
    return ESP_OK;
}

esp_err_t DecodeImg(char *imgpath, uint8_t **imgData, esp_jpeg_image_output_t *outimage)
{
    if (imgpath == NULL || imgData == NULL || outimage == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    *imgData = NULL;
    memset(outimage, 0, sizeof(*outimage));

    esp_err_t ret = ESP_FAIL;
    uint8_t *imgEncoderData = NULL;
    uint8_t *out_buf = NULL;
    size_t file_size = 0;

    /* 锁内只做"读文件 + 探测尺寸 + 分配输出缓冲"; 真正耗时的 esp_jpeg_decode
     * 放到锁外执行 —— 否则一张 1080p 图解码几百 ms 会把 MP3 流式读、BLE 写卡、
     * SD 监控任务全部堵住(播放中会造成 I2S 欠载)。 */
    fatfs_lock();

    ret = fatfs_read_file(imgpath, &imgEncoderData, &file_size);
    if (ret != ESP_OK) {
        goto done;
    }

    if (file_size < 2) {
        ESP_LOGE(TA, "文件过小,不是有效JPEG: %s", imgpath);
        ret = ESP_FAIL;
        goto done;
    }
    if (imgEncoderData[0] != 0xFF || imgEncoderData[1] != 0xD8) {
        ESP_LOGE(TA, "JPEG起始标记缺失: %s", imgpath);
        ret = ESP_FAIL;
        goto done;
    }

    /* 按源图实际尺寸分配: esp_jpeg 的输出尺寸由 SOF0 决定的原始宽高(×scale),
     * 不再是固定 360x360。SD 卡里若有 1080p/4K 照片, 原来的 259KB 固定缓冲
     * 必然 ESP_ERR_NO_MEM(典型 1/8 缩略图就要 381KB)。 */
    {
        esp_jpeg_image_cfg_t probe = {
            .indata = imgEncoderData,
            .indata_size = (uint32_t)file_size,
            .outbuf = NULL,
            .outbuf_size = 0,
            .out_format = JPEG_IMAGE_FORMAT_RGB565,
            .out_scale = JPEG_IMAGE_SCALE_0,
        };
        if (esp_jpeg_get_image_info(&probe, outimage) != ESP_OK ||
            outimage->width == 0 || outimage->height == 0 ||
            outimage->output_len == 0) {
            ESP_LOGE(TA, "无法解析 JPEG 尺寸(渐进式/损坏?): %s", imgpath);
            memset(outimage, 0, sizeof(*outimage));
            ret = ESP_FAIL;
            goto done;
        }
    }

    out_buf = fatfs_alloc(outimage->output_len);
    if (out_buf == NULL) {
        ESP_LOGE(TA, "output buffer alloc failed (%u bytes)", (unsigned)outimage->output_len);
        ret = ESP_ERR_NO_MEM;
        goto done;
    }
    ret = ESP_OK;

done:
    fatfs_unlock();

    if (ret == ESP_OK) {
        esp_jpeg_image_cfg_t jpeg_cfg = {
            .indata = imgEncoderData,
            .indata_size = (uint32_t)file_size,
            .outbuf = out_buf,
            .outbuf_size = (uint32_t)outimage->output_len,
            .out_format = JPEG_IMAGE_FORMAT_RGB565,
            .out_scale = JPEG_IMAGE_SCALE_0,
        };
        ret = esp_jpeg_decode(&jpeg_cfg, outimage);   /* 锁外解码 */
        if (ret == ESP_OK) {
            *imgData = out_buf;
            out_buf = NULL;
        }
    }

    free(imgEncoderData);
    free(out_buf);
    return ret;
}

/* 缩放解码核心: fixed_scale 按指定档位; auto_min_dim > 0 时先探测源尺寸, 再选
 * "缩得最小但仍不小于 auto_min_dim"的 1/2、1/4、1/8 档位。
 * 输出缓冲按缩放后的实际尺寸精确申请(1/2、1/4、1/8),
 * 不再假设源图是 360x360 —— 1080p 的 1/4 也有 259KB, 全尺寸 4K 更要 24MB。 */
static esp_err_t decode_img_scaled_impl(char *imgpath, uint8_t fixed_scale, uint16_t auto_min_dim,
                                        uint8_t **imgData, esp_jpeg_image_output_t *outimage)
{
    if (imgpath == NULL || imgData == NULL || outimage == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (fixed_scale > (uint8_t)JPEG_IMAGE_SCALE_1_8) {
        fixed_scale = 0;
    }

    *imgData = NULL;
    memset(outimage, 0, sizeof(*outimage));

    esp_err_t ret = ESP_FAIL;
    uint8_t *imgEncoderData = NULL;
    uint8_t *out_buf = NULL;
    size_t file_size = 0;
    uint8_t use_scale = fixed_scale;

    /* 与 DecodeImg 相同: 锁内只读文件/探测/分配, 解码在锁外 */
    fatfs_lock();

    ret = fatfs_read_file(imgpath, &imgEncoderData, &file_size);
    if (ret != ESP_OK) {
        goto done;
    }
    if (file_size < 2 ||
        imgEncoderData[0] != 0xFF || imgEncoderData[1] != 0xD8) {
        ESP_LOGE(TA, "缩略图解码: 非法 JPEG: %s", imgpath);
        ret = ESP_FAIL;
        goto done;
    }

    {
        esp_jpeg_image_cfg_t probe = {
            .indata = imgEncoderData,
            .indata_size = (uint32_t)file_size,
            .outbuf = NULL,
            .outbuf_size = 0,
            .out_format = JPEG_IMAGE_FORMAT_RGB565,
            .out_scale = JPEG_IMAGE_SCALE_0,
        };
        if (auto_min_dim > 0) {
            /* 先按原尺寸探测, 用长边决定缩放档位 */
            esp_jpeg_image_output_t src = {0};
            if (esp_jpeg_get_image_info(&probe, &src) != ESP_OK ||
                src.width == 0 || src.height == 0) {
                ESP_LOGE(TA, "缩放解码: 无法解析 JPEG 尺寸(渐进式/损坏?): %s", imgpath);
                ret = ESP_FAIL;
                goto done;
            }
            uint16_t m = src.width > src.height ? src.width : src.height;
            use_scale = 0;
            while (use_scale < (uint8_t)JPEG_IMAGE_SCALE_1_8 &&
                   (uint16_t)(m >> (use_scale + 1)) >= auto_min_dim) {
                use_scale++;
            }
            ESP_LOGW(TA, "自动缩放解码: 源 %ux%u -> 1/%d (目标≥%u)",
                     src.width, src.height, 1 << use_scale, auto_min_dim);
            probe.out_scale = (esp_jpeg_image_scale_t)use_scale;
        }
        if (esp_jpeg_get_image_info(&probe, outimage) != ESP_OK ||
            outimage->width == 0 || outimage->height == 0 ||
            outimage->output_len == 0) {
            ESP_LOGE(TA, "缩略图解码: 无法解析 JPEG 尺寸(渐进式/损坏?): %s", imgpath);
            memset(outimage, 0, sizeof(*outimage));
            ret = ESP_FAIL;
            goto done;
        }
    }

    out_buf = fatfs_alloc(outimage->output_len);
    if (out_buf == NULL) {
        ESP_LOGE(TA, "缩略图 output buffer alloc failed (%u bytes)",
                 (unsigned)outimage->output_len);
        ret = ESP_ERR_NO_MEM;
        goto done;
    }
    ret = ESP_OK;

done:
    fatfs_unlock();

    if (ret == ESP_OK) {
        esp_jpeg_image_cfg_t jpeg_cfg = {
            .indata = imgEncoderData,
            .indata_size = (uint32_t)file_size,
            .outbuf = out_buf,
            .outbuf_size = (uint32_t)outimage->output_len,
            .out_format = JPEG_IMAGE_FORMAT_RGB565,
            .out_scale = (esp_jpeg_image_scale_t)use_scale,
        };
        ret = esp_jpeg_decode(&jpeg_cfg, outimage);   /* 锁外解码 */
        if (ret == ESP_OK) {
            *imgData = out_buf;
            out_buf = NULL;
        }
    }

    free(imgEncoderData);
    free(out_buf);
    return ret;
}

/* 按指定档位缩放解码(相册缩略图等固定尺寸场景) */
esp_err_t DecodeImgScaled(char *imgpath, uint8_t scale, uint8_t **imgData, esp_jpeg_image_output_t *outimage)
{
    return decode_img_scaled_impl(imgpath, scale, 0, imgData, outimage);
}

/* 自动档位缩放解码(壁纸/相册大图预览): 按源图长边选 1/2、1/4、1/8 中
 * "最小但仍不小于 min_dim"的档位, 兼顾内存与显示尺寸 */
esp_err_t DecodeImgScaledAuto(char *imgpath, uint16_t min_dim, uint8_t **imgData, esp_jpeg_image_output_t *outimage)
{
    return decode_img_scaled_impl(imgpath, 0, min_dim, imgData, outimage);
}


uint8_t fat_get_all_img_names(char names[][FAT_IMG_NAME_LEN], uint8_t max_count)
{
    uint8_t count = 0;
    /* 相册/壁纸热路径: 被 UI、BLE、壁纸等多个任务并发调用, 必须与图传/视频/GIF
     * 的卷访问串行化, 否则会在挂载/卸载切换时踩到已释放的 VFS 状态。
     * 整段遍历持锁, 内部改用 fats_img_isOK_locked() 避免重入死锁。 */
    fatfs_lock();
    DIR *dir = opendir(IMG_BASE_PATH);
    if (dir == NULL) {
        fatfs_unlock();
        return 0;
    }

    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL && count < max_count) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }

        const char *dot = strrchr(entry->d_name, '.');
        if (dot == NULL) {
            continue;
        }
        if (strcasecmp(dot, ".jpg") != 0 && strcasecmp(dot, ".jpeg") != 0 &&
            strcasecmp(dot, ".png") != 0 && strcasecmp(dot, ".bin") != 0) {
            continue;
        }

        char full_path[512];
        snprintf(full_path, sizeof(full_path), IMG_BASE_PATH "/%s", entry->d_name);
        if (!fats_img_isOK_locked(full_path)) {
            continue;
        }

        strlcpy(names[count], entry->d_name, FAT_IMG_NAME_LEN);
        count++;
    }
    closedir(dir);
    fatfs_unlock();
    return count;
}

/* 查询 SD 卡容量: 用 FatFS 原生 f_getfree, 避免 newlib 缺失 statvfs 的问题 */
esp_err_t fatfs_get_space(uint64_t *total_bytes, uint64_t *free_bytes)
{
    if (total_bytes == NULL || free_bytes == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *total_bytes = 0;
    *free_bytes = 0;

    fatfs_lock();
    FATFS *fs = NULL;
    DWORD fre_clust = 0;
    /* "0:" 对应 esp_vfs_fat 注册的第一个卷(SD 卡) */
    FRESULT res = f_getfree("0:", &fre_clust, &fs);
    /* P3-47: fs 指向 FatFs 内部卷对象, 解锁后 sd_monitor 可能 umount 释放它;
     * 必须在锁内把用到的字段拷贝到局部变量, 之后不再解引用 fs。 */
    uint32_t csize = 0;
    uint32_t n_fatent = 0;
#if FF_MAX_SS != FF_MIN_SS
    uint32_t ssize = 0;
#endif
    if (res == FR_OK && fs != NULL) {
        csize = fs->csize;
        n_fatent = fs->n_fatent;
#if FF_MAX_SS != FF_MIN_SS
        ssize = fs->ssize;
#endif
    }
    fatfs_unlock();

    if (res != FR_OK || fs == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

#if FF_MAX_SS != FF_MIN_SS
    uint32_t sector_size = ssize;           /* 可变扇区大小(锁内已拷贝) */
#else
    uint32_t sector_size = FF_MIN_SS;       /* 固定扇区大小(通常 512) */
#endif
    uint32_t cluster_size = csize * sector_size;
    uint64_t total = (uint64_t)(n_fatent - 2) * cluster_size;
    uint64_t freeb = (uint64_t)fre_clust * cluster_size;

    *total_bytes = total;
    *free_bytes = freeb;
    return ESP_OK;
}
