#include "driver/i2c.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"

#include "esp_err.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_flash.h"
#include "esp_check.h"
#include "esp_chip_info.h"
#include "esp_system.h"
#include "esp_sleep.h"
#include "driver/rtc_io.h"
#include "esp_core_dump.h"
#include "nvs_flash.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"

#include "lv_demos.h"
#include "string.h"

#include "gpio.h"
#include "wifi.h"
#include "lcd.h"
#include "fatfs.h"
#include "log_sd.h"
#include "pages.h"
#include "ble.h"
#include "gui_guider.h"
#include "events_init.h"
#include "fonts.h"
#include "custom.h"
#include "time_sync.h"
#include "audio.h"
#include "audio_diag.h"
#include "voice_capture.h"
#include "nfc.h"
#include "nfc_action.h"
#include "gif_wallpaper.h"
#include "power.h"
#include "xi_l2d_test.h"
#include "ai_page.h"

/* 1 = 开机打印 LCD 引脚电气自检 + QSPI 回读面板 ID(验证面板是否应答)。
 * 面板活着时 RDDID 会读出真实 ID; 全 00/全 FF = 面板没在响应。 */
#define LCD_DIAG 0   /* P3-43: 量产关闭引脚推挽/QSPI 回读诊断, 缩短启动时间 */

/* ---------------- 功耗诊断开关(仅排障, 量产必须全 0) ----------------
 * DIAG_MINIMAL_BOOT=1: 最小系统 —— 不初始化任何外设, 钳低使能脚后直接深睡。
 *   用于判断 70mA 是否来自"被初始化的外设"; 若仍 70mA 则与固件初始化无关。
 * DIAG_SKIP_AUDIO / DIAG_SKIP_NFC: 二分对照, 单独跳过音频/NFC 初始化。 */
#define DIAG_MINIMAL_BOOT 0
#define DIAG_MINIMAL_SLEEP_DELAY_MS 15000
#define DIAG_SKIP_AUDIO 0
#define DIAG_SKIP_NFC 0

esp_err_t i2c_init(void){
    /* ---- 手焊板硬件诊断: 装驱动前先用裸 GPIO 测 SCL/SDA 空闲电平 ----
     * 高阻读一次(看外部10k上拉R10/R11是否存在), 内部上拉再读一次(看是否被强拉低):
     *   两次都=1 → 上拉正常、无短路
     *   高阻=0、内部上拉=1 → R10/R11 虚焊/漏贴(线悬空)
     *   内部上拉后仍=0 → 线对GND短路或某从机把线钳死, 查锡桥
     * 注: 测量结束后 i2c_param_config() 会重新接管引脚。 */
    gpio_config_t bus_probe = {
        .pin_bit_mask = (1ULL << PIN_NUM_SCL) | (1ULL << PIN_NUM_SDA),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&bus_probe);
    vTaskDelay(pdMS_TO_TICKS(2));
    int scl_hiZ = gpio_get_level(PIN_NUM_SCL);
    int sda_hiZ = gpio_get_level(PIN_NUM_SDA);
    gpio_set_pull_mode(PIN_NUM_SCL, GPIO_PULLUP_ONLY);
    gpio_set_pull_mode(PIN_NUM_SDA, GPIO_PULLUP_ONLY);
    vTaskDelay(pdMS_TO_TICKS(2));
    int scl_pu = gpio_get_level(PIN_NUM_SCL);
    int sda_pu = gpio_get_level(PIN_NUM_SDA);
    ESP_LOGI("I2C", "总线电平 SCL[高阻=%d 内拉=%d] SDA[高阻=%d 内拉=%d] (空闲均应为1)",
             scl_hiZ, scl_pu, sda_hiZ, sda_pu);
    if (scl_pu == 0 || sda_pu == 0) {
        ESP_LOGE("I2C", "SCL/SDA 内部上拉仍拉不高 → 对GND短路/从机钳位, 查 U1-7/8、R10/R11、U6-27/28、U11-1/19、FPC1-3/4 锡桥");
    } else if (scl_hiZ == 0 || sda_hiZ == 0) {
        ESP_LOGW("I2C", "高阻读0但内部上拉能拉高 → R10/R11 虚焊或漏贴(外部上拉缺失)");
    }

    /* 板载 10kΩ 外部上拉(R10/R11,3V3↔SCL/SDA)已满足,I2C 总线不使用 ESP32 内部 45kΩ 弱上拉,
     * 避免内外双上拉不对称造成边沿过冲。 */
    i2c_config_t i2c_conf = {
        .scl_io_num = PIN_NUM_SCL,
        .sda_io_num = PIN_NUM_SDA,
        .mode = I2C_MODE_MASTER,
        .scl_pullup_en = false,   /* ESP-IDF v5.5: 通过 i2c_config_t 字段关闭内部上拉,
                                   * 取代老版本 i2c_set_pullup_enable() API */
        .sda_pullup_en = false,
        .master.clk_speed = I2C_MASTER_FREQ_HZ,
    };
    /* P0: 参数配置失败提前返回, 不再静默忽略 */
    esp_err_t ret = i2c_param_config(I2C_MASTER_NUM, &i2c_conf);
    if (ret != ESP_OK) {
        return ret;
    }
    ret = i2c_driver_install(I2C_MASTER_NUM, i2c_conf.mode,0,0, 0);
    if (ret != ESP_OK) {
        return ret;
    }
    /* 硬件调试: 扫描总线上三个已知设备, 判断是整条 I2C 不通还是单个设备不响应
     * 0x15=CST816S触摸 0x24=PN532 NFC 0x18=ES8311音频Codec */
    const struct { uint8_t addr; const char *name; } devs[] = {
        { 0x15, "CST816S触摸" }, { 0x24, "PN532 NFC" }, { 0x18, "ES8311音频" },
    };
    for (size_t i = 0; i < sizeof(devs)/sizeof(devs[0]); i++) {
        i2c_cmd_handle_t cmd = i2c_cmd_link_create();
        esp_err_t probe;
        if (cmd == NULL) {
            probe = ESP_ERR_NO_MEM;   /* 内存不足: 记为无响应, 不拿 NULL 句柄冒险 */
        } else {
            i2c_master_start(cmd);
            i2c_master_write_byte(cmd, (devs[i].addr << 1) | I2C_MASTER_WRITE, true);
            i2c_master_stop(cmd);
            probe = i2c_master_cmd_begin(I2C_MASTER_NUM, cmd, pdMS_TO_TICKS(10));
            i2c_cmd_link_delete(cmd);
        }
        if (probe == ESP_OK) {
            ESP_LOGI("I2C", "0x%02X %s: ACK", devs[i].addr, devs[i].name);
        } else {
            ESP_LOGW("I2C", "0x%02X %s: 无响应 (%s)", devs[i].addr, devs[i].name, esp_err_to_name(probe));
        }
    }
    /* 注: 不再做 0x01~0x77 全地址扫描。逐个 NACK 会触发老驱动 i2c_hw_fsm_reset
     * (总线恢复 + 关/开外设时钟), 连续上百次容易在 ISR 里长时间屏蔽中断,
     * 实测会触发 "Interrupt wdt timeout on CPU0" 反复重启。上面 3 个已知设备
     * 已足够判断总线是否可用。 */
    return ESP_OK;
}




void nvs_init(){
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        /* P3.2: erase 失败不再 panic abort, 降级运行(无持久化但 BLE/LVGL 基本功能可用).
         * 原 ESP_ERROR_CHECK 在 NVS 硬件故障时会造成无限重启。 */
        esp_err_t erase_ret = nvs_flash_erase();
        if (erase_ret != ESP_OK) {
            ESP_LOGE("MAIN", "NVS erase 失败: %s, 降级运行(无持久化)", esp_err_to_name(erase_ret));
            return;
        }
        ret = nvs_flash_init();
    }
    /* P3.2: 最终 init 仍失败时降级, 避免 NVS 硬件故障导致重启风暴 */
    if (ret != ESP_OK) {
        ESP_LOGE("MAIN", "NVS init 失败: %s, 降级运行(无持久化)", esp_err_to_name(ret));
    }
}


/* 启动耗时对比打点: 1 = 只额外输出 2 行 BOOT(INFO) 日志, 其余日志仍按 WARN 过滤;
 * 对比结束改回 0 重新编译烧录即可恢复干净日志(打点本身不改变启动路径). */
#define BOOT_TIME_LOG 0

static void ui_init_async_cb(void *arg)
{
    LV_UNUSED(arg);
    setup_ui(&guider_ui);
    events_init(&guider_ui);
    events_init_image(&guider_ui);
    custom_init(&guider_ui);
    ui_apply_round_clip();   /* 圆屏内切圆遮罩：裁掉四角不可见区域 */
    ui_home_gesture_init();  /* 首页手势: 上/下滑切壁纸, 左滑开功能列表 */
    ui_status_bar_create();     /* 顶部状态指示条(时间/WiFi/BLE/NFC/SD) */
    voice_capture_set_state_cb(ui_voice_set_state);  /* 语音状态驱动浮层 */
    app_img_change();
    app_slideshow_init();   /* 壁纸轮播: 读 NVS 恢复开关/间隔/模式并启动定时器 */
#if XI_L2D_TEST_ENABLE
    xi_l2d_test_open();  /* 独立自检页: 待机+嘴型 12.5fps 直刷（会挡住首页） */
#endif
    ai_page_init();      /* 注册 KEY 手势：短按进 AI 页 / 双击换模式 / 长按说话 */
#if BOOT_TIME_LOG
    ESP_LOGW("BOOT", "home ready");
#endif
}


/* P3.1: 复位原因可观测性——开机打印上次复位原因, 并检查/上报 coredump。
 * - esp_reset_reason(): 区分上电/深睡唤醒/看门狗/panic/掉电, 异常重启计数告警
 * - esp_core_dump_image_get(): 若 flash 有 coredump 数据, 打印 panic reason
 *   并擦除(上报通道未实现前先落 UART; 后续可通过 BLE 上传 APP)
 * 72h 老化测试期间据此判断"正常深睡"与"异常重启", 复现后可定位崩溃栈 */
static const char *reset_reason_str(esp_reset_reason_t r)
{
    switch (r) {
        case ESP_RST_UNKNOWN:    return "UNKNOWN(原始上电或无法判定)";
        case ESP_RST_POWERON:    return "POWERON(上电复位)";
        case ESP_RST_EXT:        return "EXT(外部引脚复位)";
        case ESP_RST_SW:         return "SW(软件 esp_restart)";
        case ESP_RST_PANIC:      return "PANIC(异常/panic 重启)";
        case ESP_RST_INT_WDT:    return "INT_WDT(中断看门狗)";
        case ESP_RST_TASK_WDT:   return "TASK_WDT(任务看门狗)";
        case ESP_RST_WDT:        return "WDT(其他看门狗)";
        case ESP_RST_DEEPSLEEP:  return "DEEPSLEEP(深睡唤醒)";
        case ESP_RST_BROWNOUT:   return "BROWNOUT(欠压复位)";
        case ESP_RST_USB:        return "USB(USB 串口/外设复位)";
        default:                 return "OTHER";
    }
}

#define CRASH_COUNT_KEY  "crash_cnt"
#define CRASH_COUNT_NAMESPACE "sys_diag"

static void check_reset_reason_and_coredump(void)
{
    static const char *TAG = "RSTD";
    esp_reset_reason_t reason = esp_reset_reason();
    /* 用 WARN 输出: CONFIG_LOG_MAXIMUM_LEVEL=2 会把 LOGI 编译掉, 关机功耗取证必须能上串口 */
    ESP_LOGW(TAG, "上次复位原因: %s (%d)", reset_reason_str(reason), (int)reason);

    /* 先打印 NVS 里累计的异常重启次数(本次启动前), 便于复测时直接对比是否新增 */
    {
        nvs_handle_t h;
        uint32_t prev = 0;
        if (nvs_open(CRASH_COUNT_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
            if (nvs_get_u32(h, CRASH_COUNT_KEY, &prev) != ESP_OK) prev = 0;
            nvs_close(h);
        }
        ESP_LOGW(TAG, "NVS 异常重启累计=%lu (本次启动前)", (unsigned long)prev);
    }

    /* 异常重启(panic/WDT/欠压)计数到 NVS, 超过阈值时告警提示用户反馈 */
    bool abnormal = (reason == ESP_RST_PANIC || reason == ESP_RST_INT_WDT ||
                     reason == ESP_RST_TASK_WDT || reason == ESP_RST_WDT ||
                     reason == ESP_RST_BROWNOUT);
    if (abnormal) {
        nvs_handle_t h;
        if (nvs_open(CRASH_COUNT_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
            uint32_t cnt = 0;
            nvs_get_u32(h, CRASH_COUNT_KEY, &cnt);   /* 首次读失败返回 ESP_ERR_NVS_NOT_FOUND, cnt 保持 0 */
            cnt++;
            nvs_set_u32(h, CRASH_COUNT_KEY, cnt);
            nvs_commit(h);
            nvs_close(h);
            ESP_LOGW(TAG, "检测到异常重启, 累计计数=%lu (阈值3). 持续异常请反馈日志",
                     (unsigned long)cnt);
        }
    } else if (reason == ESP_RST_POWERON || reason == ESP_RST_DEEPSLEEP) {
        /* 正常启动/唤醒, 清零计数 */
        nvs_handle_t h;
        if (nvs_open(CRASH_COUNT_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
            nvs_set_u32(h, CRASH_COUNT_KEY, 0);
            nvs_commit(h);
            nvs_close(h);
        }
    }

    /* 检查 flash 中的 coredump 数据 */
    size_t cd_addr = 0, cd_size = 0;
    esp_err_t cd_err = esp_core_dump_image_get(&cd_addr, &cd_size);
    if (cd_err == ESP_OK && cd_size > 0) {
        ESP_LOGW(TAG, "发现 coredump: addr=0x%08X size=%u bytes", (unsigned)cd_addr, (unsigned)cd_size);
#if CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH && CONFIG_ESP_COREDUMP_DATA_FORMAT_ELF
        char panic_reason[128] = {0};
        if (esp_core_dump_get_panic_reason(panic_reason, sizeof(panic_reason)) == ESP_OK) {
            ESP_LOGW(TAG, "上次 panic 原因: %s", panic_reason);
        }
        /* coredump 摘要解析 (仅 TO_FLASH+ELF 模式可用) */
        esp_core_dump_summary_t *summary = malloc(sizeof(esp_core_dump_summary_t));
        if (summary) {
            if (esp_core_dump_get_summary(summary) == ESP_OK) {
                ESP_LOGW(TAG, "崩溃任务: %s, TCB=0x%08X, PC=0x%08X",
                         summary->exc_task, (unsigned)summary->exc_tcb,
                         (unsigned)summary->exc_pc);
            }
            free(summary);
        }
#endif
        /* 保留现场不擦除: 串口只打印摘要, 事后可用
         * idf.py -p COM3 coredump-info 解出完整任务栈/寄存器; 确认分析完再手动擦除 */
        ESP_LOGI(TAG, "coredump 已保留(未擦除): 可用 idf.py coredump-info 离线解析");
    } else {
        ESP_LOGI(TAG, "无 coredump 数据 (正常)");
    }
}

/* P3.5: 栈水位监控 esp_timer 回调 (全局函数, 不可嵌套在 app_main 内).
 * 通过名字查询关键任务的高水位线, < 256 words 打 WARN 预警。 */
static void stack_watermark_cb(void *arg)
{
    (void)arg;
    /* 内部堆余量: 实测耗尽时连 i2c 命令链(几十字节)都分配失败 → 任务崩溃 */
    {
        size_t free_int = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
        /* DMA 可用内部块是 I2S/LCD 缓冲加厚时真正能拿到的那一份, 与普通内部块分开看 */
        size_t largest_dma = heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        size_t free_ps = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
        ESP_LOGD("MAIN", "[堆] 内部空闲=%uKB 最大连续=%uKB DMA最大连续=%uKB PSRAM空闲=%uKB",
                 (unsigned)(free_int / 1024), (unsigned)(largest / 1024),
                 (unsigned)(largest_dma / 1024), (unsigned)(free_ps / 1024));
        if (largest < 20 * 1024) {
            ESP_LOGW("MAIN", "[堆] 内部最大连续块 <20KB, 有分配失败风险!");
        }
    }
    /* esp_timer 自身任务 */
    UBaseType_t timer_wm = uxTaskGetStackHighWaterMark(NULL);
    ESP_LOGD("MAIN", "[栈水位] esp_timer=%lu words", (unsigned long)timer_wm);
    if (timer_wm < 256) {
        ESP_LOGW("MAIN", "[栈水位] esp_timer任务余量过低!!! (%lu words)", timer_wm);
    }
    /* 通用任务: 按名字查询. xTaskGetHandle 找不到返回 NULL (不影响继续) */
    const char *watched[] = {"main", "esp_timer", "tiT", "wifi", "BTU", "BTC_TASK", "ipc0", "ipc1", "audio_pb", "nfc_card"};
    for (size_t i = 0; i < sizeof(watched) / sizeof(watched[0]); ++i) {
        TaskHandle_t th = xTaskGetHandle(watched[i]);
        if (th == NULL) continue;
        UBaseType_t wm = uxTaskGetStackHighWaterMark(th);
        ESP_LOGD("MAIN", "[栈水位] %-10s = %lu words", watched[i], (unsigned long)wm);
        if (wm < 192) {
            ESP_LOGW("MAIN", "[栈水位] %s 余量过低!!! (%lu words)", watched[i], wm);
        }
    }
}

void app_main(void)
{
#if BOOT_TIME_LOG
    ESP_LOGW("BOOT", "app_main enter");
#endif
    /* P0: 初始化逐项检查——非关键子系统失败时降级运行并留痕(便于定位),
     * 避免带病静默启动; NVS 为全局依赖, 失败仍直接中止。
     * 看门狗: sdkconfig 已启用 ESP_TASK_WDT + PANIC, 超时 10s 后自动复位,
     * 现场卡死可自愈; 10s 是为 20MHz Flash 下的大图解码/SD 写入留余量。
     */
    static const char *MAIN_TAG = "MAIN";

    /* 分段堆探针: 仅排查内存分布时打开, 量产关闭 */
    #define HEAP_PROBE_ENABLE 0
#if HEAP_PROBE_ENABLE
    #define HEAP_PROBE(stage) do { \
        ESP_LOGI(MAIN_TAG, "[HP] %-12s 内部空闲=%uKB 最大连续=%uKB DMA连续=%uKB", \
                 (stage), \
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024), \
                 (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024), \
                 (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL) / 1024)); \
    } while (0)
#else
    #define HEAP_PROBE(stage) do { } while (0)
#endif

    /* P3-45: SPIRAM_IGNORE_NOTFOUND=y 时 PSRAM 缺失不 abort, 但后续 LVGL/GIF/
     * 图传/音频大缓冲会隐性失败。启动时用 ERROR 级别显著告警(而非仅一行 WARN),
     * 便于上板/产线第一时间发现"黑屏但无错误码"。 */
#if CONFIG_SPIRAM
    if (heap_caps_get_total_size(MALLOC_CAP_SPIRAM) == 0) {
        ESP_LOGE(MAIN_TAG, "PSRAM 未初始化: 壁纸/图传/音频大缓冲将退化到内部 RAM, 可能黑屏或 OOM");
    }
#endif

    /* ★ 必须在任何外设初始化之前: 释放上一轮关机遗留在 RTC 域的 pad hold ★
     * 关机流程对 TP_RST(GPIO6)/NFC_RST(GPIO8) 做了 gpio_hold_en, 深睡唤醒或
     * 复位后 hold 仍生效在低电平, 导致 CST816S 与 PN532 一直被按在复位态
     * (表现为 I2C 0x15/0x24 NACK, 而 0x18 ES8311 正常, 误判成"总线锁死")。
     * gpio_hold_dis 只能清单脚, 且必须在 touch_init/nfc_init 之前调用。 */
    gpio_deep_sleep_hold_dis();
    gpio_hold_dis(PIN_TP_RST);
    gpio_hold_dis(PIN_NFC_RST);

#if DIAG_MINIMAL_BOOT
    {
        /* 最小系统诊断: 不初始化 I2C/屏/触摸/音频/NFC/SD/WiFi/BLE, 只把可控使能脚
         * 钳位为低, 停留 DIAG_MINIMAL_SLEEP_DELAY_MS 后直接深睡。
         * 用途: 若此版本深睡后仍是 70mA, 说明负载与"被初始化的外设"无关。 */
        ESP_LOGW(MAIN_TAG, "最小系统诊断: 复位原因=%d (未初始化任何外设), %dms 后深睡",
                 (int)esp_reset_reason(), DIAG_MINIMAL_SLEEP_DELAY_MS);
        gpio_config_t io = {
            .pin_bit_mask = (1ULL << PIN_PA_CTRL) | (1ULL << PIN_LCD_EN) |
                            (1ULL << PIN_NFC_RST) | (1ULL << PIN_TP_RST) |
                            (1ULL << PIN_LCD_RST),
            .mode = GPIO_MODE_OUTPUT,
            .pull_up_en = GPIO_PULLUP_DISABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        gpio_config(&io);
        gpio_set_level(PIN_PA_CTRL, 0);
        gpio_set_level(PIN_LCD_EN, 0);
        gpio_set_level(PIN_NFC_RST, 0);
        gpio_set_level(PIN_TP_RST, 0);
        gpio_set_level(PIN_LCD_RST, 0);
        gpio_hold_en(PIN_PA_CTRL);
        gpio_hold_en(PIN_LCD_EN);
        gpio_hold_en(PIN_NFC_RST);
        gpio_hold_en(PIN_TP_RST);
        gpio_hold_en(PIN_LCD_RST);
        gpio_deep_sleep_hold_en();
        gpio_set_pull_mode(PIN_KEY, GPIO_PULLUP_ONLY);
        vTaskDelay(pdMS_TO_TICKS(100));
        uint64_t diag_mask = (gpio_get_level(PIN_KEY) != 0) ? (1ULL << PIN_KEY) : 0;
        if (diag_mask != 0) {
            esp_sleep_enable_ext1_wakeup(diag_mask, ESP_EXT1_WAKEUP_ANY_LOW);
            rtc_gpio_pullup_en(PIN_KEY);
            rtc_gpio_pulldown_dis(PIN_KEY);
        }
        ESP_LOGW(MAIN_TAG, "最小系统: 使能脚已钳低(PA/LCD_EN/NFC_RST/TP_RST/LCD_RST=0), KEY=%d 掩码=0x%llx",
                 gpio_get_level(PIN_KEY), (unsigned long long)diag_mask);
        vTaskDelay(pdMS_TO_TICKS(DIAG_MINIMAL_SLEEP_DELAY_MS));
        ESP_LOGW(MAIN_TAG, "最小系统: 进入深度睡眠(醒来后计数应 +1, 串口应消失)");
        esp_deep_sleep_start();
    }
#endif

    if (i2c_init() != ESP_OK) {
        ESP_LOGE(MAIN_TAG, "I2C 初始化失败: 触摸/音频编解码/NFC 将不可用");
    }
    nvs_init();
    /* P3.1: 复位原因 + coredump 检查必须在 NVS 初始化之后(coredump 摘要解析
     * 与异常计数依赖 NVS), 在其他子系统启动前——若 coredump 暗示上次崩溃
     * 发生在初始化阶段, 可在此提前介入诊断 */
    check_reset_reason_and_coredump();
    HEAP_PROBE("nvs后");
    pages_worker_init();   /* P4.1: worker 池须在 ui_init/app_img_change 可能触发前就绪 */
    time_sync_init();
#if LCD_DIAG
    lcd_pin_probe();                   /* 诊断: LCD 7 根线推挽回读(短路/钳位检查) */
#endif
    lcd_init();                        /* 显示链路接口为 void, 失败时内部留日志 */
    HEAP_PROBE("lcd后");
#if LCD_DIAG
    lcd_panel_status();
    lcd_panel_read_probe();            /* 诊断: QSPI 回读面板 ID, 面板应答与否一眼可见 */
#endif
    touch_init();
    lvgl_lcd_init();
    HEAP_PROBE("lvgl后");
    fatfs_init();
    HEAP_PROBE("fatfs后");
    /* 日志落 SD: 仅排障时按需开启, 默认关闭(常驻会占 4KB 内部栈并在开机阶段
     * 持续写 SD, 把 DMA 连续内存压到 0, 电池供电下曾导致白屏重启)。
     * 需要时改成 1 重新编译; 平时用串口抓日志。 */
#define LOG_SD_ENABLE 0
#if LOG_SD_ENABLE
    log_sd_init();
#endif
    wifi_init();
    HEAP_PROBE("wifi后");
    ble_init();
    HEAP_PROBE("ble后");
    /* 注意顺序: BT 控制器启动需要大块内部 RAM, 必须先于音频任务创建。
     * 音频任务栈首选内部 RAM(64/48KB), 不足时回退 PSRAM —— 回退是安全的:
     * 音频任务已不再发起任何 flash 操作(音量经 audio_init 缓存, SD 走 SPI,
     * PSRAM 堆访问不禁缓存), cache_utils.c:127 断言只在"PSRAM 栈任务自己
     * 发起 flash 操作"时触发(曾因播放路径读 NVS 必现, 已修复)。 */
#if !DIAG_SKIP_AUDIO
    if (audio_init() != ESP_OK) {
        ESP_LOGE(MAIN_TAG, "音频初始化失败: 语音对话/提示音降级为静音");
    }
    HEAP_PROBE("audio后");
    if (voice_capture_init() != ESP_OK) {
        ESP_LOGE(MAIN_TAG, "语音采集初始化失败: AI 对话功能降级");
    }
    if (voice_capture_start_ptt_task() != ESP_OK) {
        ESP_LOGE(MAIN_TAG, "PTT 按键录音任务启动失败");
    }
    HEAP_PROBE("voice后");
#else
    ESP_LOGW(MAIN_TAG, "诊断: DIAG_SKIP_AUDIO=1, 跳过音频/语音初始化");
#endif
#if !DIAG_SKIP_NFC
    if (nfc_init() != ESP_OK) {
        ESP_LOGE(MAIN_TAG, "NFC 初始化失败: 刷卡动作将不可用");
    }
    nfc_action_init();
#else
    ESP_LOGW(MAIN_TAG, "诊断: DIAG_SKIP_NFC=1, 跳过 NFC 初始化");
#endif
    gif_wallpaper_init();   /* GIF 动态壁纸(仅建互斥锁, LVGL 已就绪即可) */

    /* 电源管理(深度睡眠 / 长按关机 / 闲置休眠). 电池采样已于 2026-11-05 整体移除 */
    power_init();

    ui_async_call(ui_init_async_cb, NULL);
    fonts_init();
    pwm_init();

    /* SD 卡媒体资产清单(fatfs_list_media_assets)不再开机遍历:
     * 全目录扫描 + 逐文件日志会拖慢启动, 需要核对文件时在"关于/诊断"里手动调用。 */

    /* P3.5: 启动 30s 周期的栈水位监控定时器 (关键任务长期 <256 words 即越界前兆).
     * 回调函数定义在 app_main 之上 (C 禁止嵌套函数). */
    {
        const esp_timer_create_args_t wm_args = {
            .callback = &stack_watermark_cb,
            .name = "stack_wm",
        };
        esp_timer_handle_t wm_timer = NULL;
        esp_err_t wm_ret = esp_timer_create(&wm_args, &wm_timer);
        if (wm_ret == ESP_OK && wm_timer != NULL) {
            esp_timer_start_periodic(wm_timer, 30ULL * 1000 * 1000); /* 30s (微秒) */
            ESP_LOGI(MAIN_TAG, "栈水位周期监控已启动 (30s)");
        } else {
            ESP_LOGW(MAIN_TAG, "栈水位监控启动失败: %s", esp_err_to_name(wm_ret));
        }
    }

    /* 音频隔离实验(可一键关闭): 见 audio/audio_diag.h 的 AUDIO_DIAG_ENABLE。
     * 宏为 0 时该函数为空, 产品行为完全不变。 */
    audio_diag_start();
}
