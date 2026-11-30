#include "gpio.h"
#include "driver/gpio.h"
#include "esp_lvgl_port.h"
#include "esp_lcd_st77916.h"
#include "esp_err.h"
#include "esp_log.h"
#include "lcd.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_io.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_lcd_touch_cst816s.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include <string.h>

static const char *TAG = "LCD";

#define LCD_BLIT_CHUNK_LINES 10

/* 单块 DMA 完成等待上限。一块 = 360x10x2 = 7200 B, 40MHz QSPI(4 数据线) 约 360 μs,
 * 50 ms 有 100 倍以上余量; 超时只用于判定驱动/DMA 异常, 不是正常路径。 */
#define LCD_BLIT_DONE_TIMEOUT_MS 200

/* QSPI 时钟。40MHz 是原设定。
 * 2026-11-02 排查"有背光无画面"时曾降到 10MHz 验证信号完整性, 结果症状完全相同
 * (面板仍整颗不响应), 说明不是时钟问题, 已恢复 40MHz。 */
#define LCD_QSPI_PCLK_HZ (40 * 1000 * 1000)

static DMA_ATTR uint16_t s_blit_dma_buf[LCD_WID * LCD_BLIT_CHUNK_LINES];

/* GIF/视频直刷的大块缓冲: 每块之后都要等一次 DMA 完成中断 + 任务唤醒(实测每个
 * 等待约 3ms, 远大于 3.6KB 数据本身 0.37ms 的传输时间)。把块从 10 行加大到
 * ~16KB, 180x180 的 GIF 就从 18 块降到 5 块, 唤醒开销降到 1/3 以下。 */
#define LCD_BLIT_BIG_BUF_BYTES (16 * 1024)
static uint16_t *s_blit_big_buf;

static void lcd_rgb565_swap(uint16_t *buf, size_t px_count)
{
    for (size_t i = 0; i < px_count; i++) {
        uint16_t c = buf[i];
        buf[i] = (uint16_t)((c << 8) | (c >> 8));
    }
}

static lv_disp_t * disp_handle = NULL;
static esp_lcd_panel_handle_t panel_handle = NULL;
static esp_lcd_panel_io_handle_t io_handle = NULL;
static esp_lcd_touch_handle_t touch_handle;
static esp_lcd_panel_io_handle_t tp_io_handle = NULL;

/* ================= 刷屏 DMA 完成同步 (P1-10) =================
 * lcd_blit_rgb565() 只有一块 s_blit_dma_buf, 而 esp_lcd_panel_draw_bitmap()
 * 入队后立即返回(IDF 在 tx_color 末尾就 release_bus), 上一块数据可能还在 DMA
 * 里; 下一轮 memcpy 直接覆盖 → 撕裂/错行/随机花块。这里用 on_color_trans_done
 * 中断给出二值信号量, 每块 draw 前等上一块真正读完。 */
static SemaphoreHandle_t s_blit_done_sem = NULL;
/* 直刷期间的在途块计数: 每次 draw 前 +1, on_color_trans_done 里 -1。
 * 不用"抑制信号"那套: 音频任务会把本任务抢占几毫秒, 大块(16KB≈3ms)的完成
 * 中断正好落在这段时间里就会被抑制掉, 之后 busy 永远清不掉, 每帧都超时放弃,
 * 屏幕一帧都刷不出去(纯黑)。计数法只认"提交了几块, 完成了几块", 丢中断才会
 * 出问题, 而中断本身不会丢。 */
static volatile int  s_blit_pending = 0;      /* 已提交未完成的块数 */
static volatile bool s_blit_in_frame = false; /* 只在直刷帧内才统计完成中断 */

static bool lcd_color_trans_done_cb(esp_lcd_panel_io_handle_t panel_io,
                                    esp_lcd_panel_io_event_data_t *edata, void *user_ctx)
{
    (void)panel_io;
    (void)edata;
    (void)user_ctx;
    BaseType_t need_yield = pdFALSE;

    if (s_blit_in_frame && s_blit_pending > 0) {
        s_blit_pending--;
        if (s_blit_done_sem != NULL) {
            xSemaphoreGiveFromISR(s_blit_done_sem, &need_yield);
        }
    }

    /* 同一个 panel_io 只有一个 on_color_trans_done 槽: 本回调取代了
     * esp_lvgl_port 在 lvgl_port_add_disp() 里注册的那个, 必须在这里转发
     * lvgl_port_flush_ready(), 否则 LVGL 永远等不到 flush 完成(刷屏卡死)。 */
    if (disp_handle != NULL) {
        lvgl_port_flush_ready(disp_handle);
    }
    return (need_yield == pdTRUE);
}

/* 等已提交的块全部读完。超时返回 false 且**保留** pending —— 调用方必须放弃
 * 本帧剩余块, 由下一次刷屏开头再等。任何情况下都不允许继续覆盖在途缓冲。 */
static bool lcd_blit_wait_done(void)
{
    int guard = 0;
    while (s_blit_pending > 0) {
        if (xSemaphoreTake(s_blit_done_sem, pdMS_TO_TICKS(LCD_BLIT_DONE_TIMEOUT_MS)) != pdTRUE) {
            return false;
        }
        if (++guard > 32) {
            return false;
        }
    }
    return true;
}


void lcd_init(){
    /* 刷屏完成同步用的信号量: 必须在任何 lcd_blit_rgb565() 之前就绪 */
    if (s_blit_done_sem == NULL) {
        s_blit_done_sem = xSemaphoreCreateBinary();
        if (s_blit_done_sem == NULL) {
            ESP_LOGE(TAG, "blit 完成信号量创建失败: 视频/GIF 刷屏将整体跳过(不刷脏数据)");
        }
    }
    const spi_bus_config_t buscfg = ST77916_PANEL_BUS_QSPI_CONFIG(PIN_LCD_CLK,
                                                                    PIN_LCD_D0,
                                                                    PIN_LCD_D1,
                                                                    PIN_LCD_D2,
                                                                    PIN_LCD_D3,
                                                                    LCD_HIGH * 80 * sizeof(uint16_t));
    esp_err_t ret = spi_bus_initialize(SPI_LCD_HOST, &buscfg, SPI_DMA_CH_AUTO);
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGE("LCD", "spi_bus_initialize 失败: %s, 显示不可用", esp_err_to_name(ret));
        return;
    }
    /* 不用 ST77916_PANEL_IO_QSPI_CONFIG 宏, 需要显式控制时钟。
     *
     * 缓冲策略: LVGL 画布放内部 RAM, SPI 直接 DMA 出去(40MHz QSPI)。
     * 不走 PSRAM 的理由: LVGL 往 PSRAM 画像素的同时 GDMA 又在同一颗 PSRAM
     * 取上一帧, 两者抢带宽, 实测会 "DMA TX underflow detected" → flush 失败
     * → LVGL 卡在 wait_for_flushing → 任务看门狗。内部 RAM 缓冲无此竞争,
     * 也不需要 spi_master 的中转缓冲(内部 RAM 剩余不足以分配 51KB 中转块)。 */
    const esp_lcd_panel_io_spi_config_t io_config = {
        .cs_gpio_num = PIN_LCD_CS,
        .dc_gpio_num = -1,
        .spi_mode = 0,
        .pclk_hz = LCD_QSPI_PCLK_HZ,
        .trans_queue_depth = 10,
        .on_color_trans_done = NULL,
        .user_ctx = NULL,
        .lcd_cmd_bits = 32,     /* QSPI: 8bit 命令 + 24bit 地址 */
        .lcd_param_bits = 8,
        .flags = {
            .quad_mode = true,
        },
    };
    ret = esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)SPI_LCD_HOST, &io_config, &io_handle);
    if (ret != ESP_OK) {
        ESP_LOGE("LCD", "esp_lcd_new_panel_io_spi 失败: %s, 显示不可用", esp_err_to_name(ret));
        return;
    }
    ESP_LOGI(TAG, "QSPI 总线已建立: CLK=%d D0=%d D1=%d D2=%d D3=%d CS=%d RST=%d, pclk=%d MHz",
             PIN_LCD_CLK, PIN_LCD_D0, PIN_LCD_D1, PIN_LCD_D2, PIN_LCD_D3,
             PIN_LCD_CS, PIN_LCD_RST, LCD_QSPI_PCLK_HZ / 1000000);

    const st77916_vendor_config_t vendor_config = {
        .flags = {
            .use_qspi_interface = 1,
        },
    };
    const esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = PIN_LCD_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
        .vendor_config = &vendor_config,
    };
    ret = esp_lcd_new_panel_st77916(io_handle, &panel_config, &panel_handle);
    if (ret != ESP_OK) {
        ESP_LOGE("LCD", "esp_lcd_new_panel_st77916 失败: %s, 显示不可用", esp_err_to_name(ret));
        return;
    }
    esp_err_t e_reset = esp_lcd_panel_reset(panel_handle);
    esp_err_t e_init  = esp_lcd_panel_init(panel_handle);
    esp_err_t e_on    = esp_lcd_panel_disp_on_off(panel_handle, true);
    /* 这三个返回值以前全被忽略 —— 面板初始化失败时系统照常跑, 表现就是
     * "有背光无画面"且日志一片安静。诊断时先看这里。 */
    ESP_LOGI(TAG, "panel 初始化: reset=%s init=%s disp_on=%s (io=%p panel=%p)",
             esp_err_to_name(e_reset), esp_err_to_name(e_init), esp_err_to_name(e_on),
             (void *)io_handle, (void *)panel_handle);
}

/* ================= 诊断: 显示链路自检 =================
 * 2026-11-02 "有背光无画面" 排查用。三个问题依次回答:
 *   1) 面板在不在总线上 / 能不能回话   -> lcd_panel_read_probe()
 *   2) 面板是不是被留在 sleep 态       -> lcd_panel_wakeup()
 *   3) 刷屏调用是否真的失败           -> lcd_blit_rgb565() 内的返回值检查
 */

void lcd_panel_status(void)
{
    ESP_LOGI(TAG, "句柄状态: io=%p panel=%p", (void *)io_handle, (void *)panel_handle);
}

void lcd_pin_probe(void)
{
    /* 推挽驱高/驱低再回读, 判断这 7 根线是否存在对地短路或强负载钳位。
     * 必须赶在 lcd_init() 之前跑 —— spi_bus_initialize 会把这几脚切到 SPI 矩阵,
     * 之后再 gpio_set_direction 会打断输出通路。 */
    static const struct { int pin; const char *name; } pins[] = {
        { PIN_LCD_RST, "RST " },
        { PIN_LCD_CS,  "CS  " },
        { PIN_LCD_CLK, "CLK " },
        { PIN_LCD_D0,  "D0  " },
        { PIN_LCD_D1,  "D1  " },
        { PIN_LCD_D2,  "D2  " },
        { PIN_LCD_D3,  "D3  " },
    };
    int bad = 0;
    for (size_t i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
        gpio_config_t c = {
            .pin_bit_mask = 1ULL << pins[i].pin,
            .mode = GPIO_MODE_INPUT_OUTPUT,
            .pull_up_en = GPIO_PULLUP_DISABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        if (gpio_config(&c) != ESP_OK) {
            ESP_LOGE(TAG, "引脚 %s(GPIO%d) 配置失败", pins[i].name, pins[i].pin);
            continue;
        }
        gpio_set_level(pins[i].pin, 1);
        vTaskDelay(pdMS_TO_TICKS(2));
        int hi = gpio_get_level(pins[i].pin);
        gpio_set_level(pins[i].pin, 0);
        vTaskDelay(pdMS_TO_TICKS(2));
        int lo = gpio_get_level(pins[i].pin);

        if (hi == 1 && lo == 0) {
            ESP_LOGI(TAG, "引脚 %s(GPIO%-2d): 电气正常 (驱高回读=%d 驱低回读=%d)",
                     pins[i].name, pins[i].pin, hi, lo);
        } else {
            bad++;
            ESP_LOGE(TAG, "引脚 %s(GPIO%-2d): 异常! 驱高回读=%d 驱低回读=%d → 该脚对地短路或被强钳位",
                     pins[i].name, pins[i].pin, hi, lo);
        }
        gpio_reset_pin(pins[i].pin);   /* 交还给后续 spi_bus_initialize 重新映射 */
    }
    ESP_LOGI(TAG, "引脚自检结束: %s", bad ? "存在异常引脚, 见上面 ERRO 行" : "7 根线电气全部正常 → 面板/QSPI 初始化原因");
}

void lcd_raw_fill(uint16_t rgb565)
{
    if (io_handle == NULL) {
        ESP_LOGE(TAG, "raw_fill 跳过: io_handle 为空");
        return;
    }
    /* 完全绕开 st77916 驱动: 自己拼 CASET/RASET/RAMWR 并检查每一步返回值。
     * 驱动里 tx_color() 的返回值是被丢弃的(esp_lcd_st77916.c 第474行),
     * 所以经驱动刷屏永远"成功", 真正的错误码只有在这里才看得到。 */
    const uint32_t OP_WRITE_CMD   = 0x02ULL << 24;
    const uint32_t OP_WRITE_COLOR = 0x32ULL << 24;

    uint8_t caset[4] = { 0x00, 0x00, (uint8_t)((LCD_WID - 1) >> 8), (uint8_t)((LCD_WID - 1) & 0xFF) };
    uint8_t raset[4] = { 0x00, 0x00, (uint8_t)((LCD_HIGH - 1) >> 8), (uint8_t)((LCD_HIGH - 1) & 0xFF) };

    esp_err_t e1 = esp_lcd_panel_io_tx_param(io_handle, (int)(OP_WRITE_CMD | (0x2AULL << 8)), caset, sizeof(caset));
    esp_err_t e2 = esp_lcd_panel_io_tx_param(io_handle, (int)(OP_WRITE_CMD | (0x2BULL << 8)), raset, sizeof(raset));
    if (e1 != ESP_OK || e2 != ESP_OK) {
        ESP_LOGE(TAG, "raw_fill 窗口设置失败: CASET=%s RASET=%s", esp_err_to_name(e1), esp_err_to_name(e2));
        return;
    }

    const int lines = 8;
    size_t px = (size_t)LCD_WID * lines;
    uint16_t swapped = (uint16_t)((rgb565 << 8) | (rgb565 >> 8));   /* 面板要大端 */
    for (size_t i = 0; i < px; i++) {
        s_blit_dma_buf[i] = swapped;
    }

    esp_err_t first_err = ESP_OK;
    int fails = 0;
    int blocks = 0;
    for (int y = 0; y < LCD_HIGH; y += lines) {
        esp_err_t e = esp_lcd_panel_io_tx_color(io_handle,
                                               (int)(OP_WRITE_COLOR | (0x2CULL << 8)),
                                               s_blit_dma_buf, px * sizeof(uint16_t));
        blocks++;
        if (e != ESP_OK) {
            if (fails == 0) first_err = e;
            fails++;
        }
    }
    if (fails) {
        ESP_LOGE(TAG, "raw_fill(0x%04X) 真实结果: %d/%d 块失败, 首错=%s",
                 rgb565, fails, blocks, esp_err_to_name(first_err));
    } else {
        ESP_LOGI(TAG, "raw_fill(0x%04X) 真实结果: %d 块全部写入成功(驱动层无错)", rgb565, blocks);
    }
}


void lcd_panel_read_probe(void)
{
    if (io_handle == NULL) {
        ESP_LOGE(TAG, "回读自检跳过: io_handle 为空 (spi/panel_io 创建失败)");
        return;
    }

    /* QSPI 读: 操作码 0x0B 放最高字节, 命令放次高字节(与驱动的 tx_param 约定一致) */
    const struct { uint8_t cmd; const char *name; size_t len; } items[] = {
        { 0x04, "RDDID(面板ID)",     3 },
        { 0x0A, "RDDPM(电源模式)",   1 },
        { 0x0C, "RDDCOLMOD(像素格式)", 1 },
    };

    for (size_t i = 0; i < sizeof(items) / sizeof(items[0]); i++) {
        uint8_t buf[4] = { 0 };
        uint32_t lcd_cmd = (0x0BULL << 24) | ((uint32_t)items[i].cmd << 8);
        esp_err_t e = esp_lcd_panel_io_rx_param(io_handle, (int)lcd_cmd, buf, items[i].len);
        if (e != ESP_OK) {
            ESP_LOGE(TAG, "回读 %s 失败: %s", items[i].name, esp_err_to_name(e));
        } else if (items[i].len == 1) {
            ESP_LOGI(TAG, "回读 %s = 0x%02X", items[i].name, buf[0]);
        } else {
            ESP_LOGI(TAG, "回读 %s = %02X %02X %02X", items[i].name, buf[0], buf[1], buf[2]);
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    ESP_LOGI(TAG, "回读自检结束: ID 全 00/全 FF 或报错 => 面板没在响应; ID 正常 => 链路通, 查写入侧");
}

void lcd_panel_wakeup(void)
{
    if (io_handle == NULL) {
        return;
    }
    /* 走驱动的 panel 接口(会带上 QSPI 写操作码), 不要自己拼 esp_lcd_panel_io_tx_param */
    if (panel_handle) {
        /* 先软复位再来一遍完整的开屏流程 */
        esp_err_t e1 = esp_lcd_panel_reset(panel_handle);
        esp_err_t e2 = esp_lcd_panel_init(panel_handle);   /* 内含 SLPOUT+120ms+DISPON */
        vTaskDelay(pdMS_TO_TICKS(120));
        esp_err_t e3 = esp_lcd_panel_disp_on_off(panel_handle, true);
        ESP_LOGI(TAG, "强制重初始化: reset=%s init=%s disp_on=%s",
                 esp_err_to_name(e1), esp_err_to_name(e2), esp_err_to_name(e3));
    }
}

void touch_init(){
    /* 复位时序由 esp_lcd_touch_cst816s 驱动完成(esp_lcd_touch_cst816s.c: reset()):
     *   GPIO6 配为推挽输出 -> 拉低(reset 有效电平, .levels.reset=0) 保持 200ms
     *   -> 拉高释放 200ms -> 再发 I2C 读 CHIP_ID。200ms 远大于 CST816S 复位脉宽
     *   下限(µs 级), 也覆盖了复位释放后的内部启动时间, 因此不需要在应用层重做。
     * 推挽而非"输入+上拉": TP_RST 是点到点单驱动网络(网表 U1-11 -> FPC1-2, 无
     * 第二驱动源), 推挽可主动给出确定高电平, 不依赖触摸模组/外部上拉是否存在。 */
    const esp_lcd_touch_config_t tp_cfg = {
        .x_max = LCD_WID,
        .y_max = LCD_HIGH,
        .rst_gpio_num = PIN_TP_RST,
        .int_gpio_num = PIN_TP_INT,
        .levels = {
            .reset = 0,
            .interrupt = 0,
        },
        .flags = {
            .swap_xy = 0,
            .mirror_x = 0,   /* 与显示旋转保持一致: 面板本身不再翻转, 触摸也不翻转 */
            .mirror_y = 0,
        },
    };
    const esp_lcd_panel_io_i2c_config_t tp_io_config = ESP_LCD_TOUCH_IO_I2C_CST816S_CONFIG();
    esp_err_t ret = esp_lcd_new_panel_io_i2c((esp_lcd_i2c_bus_handle_t)I2C_MASTER_NUM, &tp_io_config, &tp_io_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "触摸 I2C panel_io 创建失败: %s (触摸不可用, 系统继续启动)", esp_err_to_name(ret));
        return;
    }
    ret = esp_lcd_touch_new_i2c_cst816s(tp_io_handle, &tp_cfg, &touch_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "CST816S 探测失败: %s (检查排线/I2C接线, 触摸不可用, 系统继续启动)", esp_err_to_name(ret));
        touch_handle = NULL;
    }
}

void lvgl_lcd_init(){
    const lvgl_port_cfg_t lvgl_cfg = {
        .task_priority = 4,
        .task_stack = 10240,
        .task_affinity = 1,
        .task_max_sleep_ms = 500,
        .timer_period_ms = 16
    };
    lvgl_port_init(&lvgl_cfg);
    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = io_handle,
        .panel_handle = panel_handle,
        /* 双缓冲: 每块 360x10 = 7.2KB, 两块合计 14.4KB(比旧单缓冲 17.3KB 少 2.9KB),
         * 为 DMA 连续内存留出余量(DMA 连续块曾掉到 0KB → 白屏/刷屏失败)。
         * 条带数从 30 增到 36, 整屏刷新耗时略增, 换取稳定性。 */
        .buffer_size = LCD_WID * 10,
        .double_buffer = true,
        .hres = LCD_WID,
        .vres = LCD_HIGH,
        .monochrome = false,
        .color_format = LV_COLOR_FORMAT_RGB565,
        .rotation = {
            .swap_xy = false,
            .mirror_x = false,   /* 两个 mirror 同时为 true 等于旋转 180°(文字倒置) */
            .mirror_y = false,
        },
        .flags = {
            .buff_dma = true,      /* 缓冲必须在内部 RAM: SPI DMA 直接取, 无中转拷贝 */
            .buff_spiram = false,  /* 不放 PSRAM: 与 GDMA 抢带宽会 underflow */
            .swap_bytes = true,
        }
    };
    disp_handle = lvgl_port_add_disp(&disp_cfg);

    /* 必须在 lvgl_port_add_disp() 之后注册: 它先注册了自己的 on_color_trans_done,
     * 我们再覆盖成 lcd_color_trans_done_cb(内部会转发 lvgl_port_flush_ready)。 */
    const esp_lcd_panel_io_callbacks_t blit_cbs = {
        .on_color_trans_done = lcd_color_trans_done_cb,
    };
    esp_err_t cb_err = esp_lcd_panel_io_register_event_callbacks(io_handle, &blit_cbs, NULL);
    if (cb_err != ESP_OK) {
        ESP_LOGE(TAG, "blit 完成回调注册失败: %s (视频/GIF 刷屏无同步保障)", esp_err_to_name(cb_err));
    }

    if (touch_handle != NULL) {
        lvgl_port_touch_cfg_t touch_cgf = {
            .disp = disp_handle,
            .handle = touch_handle,
        };
        lvgl_port_add_touch(&touch_cgf);
    } else {
        ESP_LOGW(TAG, "触摸句柄为空, 跳过 LVGL 触摸注册 (无触摸, 其余功能正常)");
    }
}

void lcd_blit_rgb565(int x, int y, int w, int h, const uint16_t *pixels)
{
    if (panel_handle == NULL || pixels == NULL || w <= 0 || h <= 0) {
        return;
    }
    if (w > LCD_WID) {
        ESP_LOGE(TAG, "blit width %d exceeds %d", w, LCD_WID);
        return;
    }
    if (s_blit_done_sem == NULL) {
        ESP_LOGE(TAG, "blit 跳过: 完成信号量未创建 (lcd_init 未成功)");
        return;
    }

    /* 分块行数按"每块约 16KB"算, 并回退到静态小缓冲的行数 */
    int chunk_lines = LCD_BLIT_BIG_BUF_BYTES / (w * (int)sizeof(uint16_t));
    if (chunk_lines < LCD_BLIT_CHUNK_LINES) {
        chunk_lines = LCD_BLIT_CHUNK_LINES;
    }
    uint16_t *dst = s_blit_dma_buf;
    if (chunk_lines > LCD_BLIT_CHUNK_LINES) {
        if (s_blit_big_buf == NULL) {
            s_blit_big_buf = (uint16_t *)heap_caps_malloc(LCD_BLIT_BIG_BUF_BYTES,
                                                          MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        }
        if (s_blit_big_buf != NULL) {
            dst = s_blit_big_buf;
        } else {
            chunk_lines = LCD_BLIT_CHUNK_LINES;
        }
    }

    /* 250ms: GIF 模式下 LVGL 任务与音频同核(优先级更低), 可能在持锁期间被
     * 抢占数十毫秒; 等待太短会导致整帧 blit 被丢弃(画面直接卡住)。 */
    if (!lvgl_port_lock(250)) {
        ESP_LOGE(TAG, "blit lock failed");
        return;
    }

    /* 上一帧的末块(或上一帧超时放弃后在途的块)可能还在 DMA 中, 先等它读完,
     * 否则第一块 memcpy 就会覆盖在途数据。 */
    if (!lcd_blit_wait_done()) {
        ESP_LOGE(TAG, "blit 放弃: 上一块 DMA 超过 %d ms 未完成 (x=%d y=%d w=%d h=%d)",
                 LCD_BLIT_DONE_TIMEOUT_MS, x, y, w, h);
        lvgl_port_unlock();
        return;
    }

    /* 拿锁前 LVGL 可能刚提交最后一条刷新带(约 1.6ms), 它在本帧期间完成会被
     * 计入我们的 pending。等它落地再开始统计。 */
    vTaskDelay(pdMS_TO_TICKS(2));

    s_blit_pending = 0;
    s_blit_in_frame = true;

    int fail_cnt = 0;
    esp_err_t first_err = ESP_OK;

    for (int row = 0; row < h; row += chunk_lines) {
        int lines = chunk_lines;
        if (row + lines > h) {
            lines = h - row;
        }

        /* 首块不用等(开头已确认没有在途块); 其余块在 memcpy 前必须等上一块读完。 */
        if (row > 0) {
            if (!lcd_blit_wait_done()) {
                ESP_LOGE(TAG, "blit 放弃本帧剩余块: 第 %d 行块 DMA 超过 %d ms 未完成 (x=%d y=%d w=%d h=%d)",
                         row, LCD_BLIT_DONE_TIMEOUT_MS, x, y, w, h);
                lvgl_port_unlock();
                return;   /* pending 保持非 0, 下一次刷屏开头会重新等 */
            }
        }

        size_t px = (size_t)w * lines;
        memcpy(dst, pixels + (size_t)row * w, px * sizeof(uint16_t));
        lcd_rgb565_swap(dst, px);
        s_blit_pending = 1;
        esp_err_t e = esp_lcd_panel_draw_bitmap(panel_handle, x, y + row, x + w, y + row + lines, dst);
        if (e != ESP_OK) {
            s_blit_pending = 0;   /* 提交失败不会有完成中断 */
            if (fail_cnt == 0) {
                first_err = e;
            }
            fail_cnt++;
        }
    }

    /* 等最后一块读完再放锁: 保证缓冲不再被 DMA 引用, 也让下一帧从干净状态开始。 */
    if (!lcd_blit_wait_done()) {
        ESP_LOGE(TAG, "blit 末块等待超时 (x=%d y=%d w=%d h=%d)", x, y, w, h);
    }
    s_blit_in_frame = false;

    /* 返回值以前从没检查过: QSPI 写入失败时 LVGL 以为刷成功了, 界面静默黑屏。 */
    if (fail_cnt) {
        ESP_LOGE(TAG, "draw_bitmap 失败 %d/%d 块, 首错=%s (x=%d y=%d w=%d h=%d)",
                 fail_cnt, (h + chunk_lines - 1) / chunk_lines,
                 esp_err_to_name(first_err), x, y, w, h);
    }

    lvgl_port_unlock();
}

void get_touch(uint16_t* touchx,uint16_t* touchy){
    if (touch_handle == NULL) {
        *touchx = 0;
        *touchy = 0;
        return;
    }
    uint8_t max = 1;
    max = touch_handle->data.points;
    *touchx = touch_handle->data.coords[0].x;
    *touchy = touch_handle->data.coords[0].y;
    printf("%x\n",max);
}

/* 深睡/关机前面板休眠 (P1-12 关机序列的一步)。
 * 与 LVGL 刷屏串行化: 锁超时不阻断关机(此时背光已关, 画面不可见), 只告警。
 * st77916 驱动只实现了 disp_on_off, 没有 disp_sleep 钩子, 所以 SLPIN 直接
 * 通过 panel IO 发送; 命令格式与驱动内部的 tx_param 一致(8bit 命令)。 */
void lcd_sleep(void)
{
    if (panel_handle == NULL || io_handle == NULL) {
        ESP_LOGW(TAG, "LCD 未初始化, 跳过休眠");
        return;
    }
    bool locked = lvgl_port_lock(200);
    if (!locked) {
        ESP_LOGW(TAG, "LCD 休眠: LVGL 锁超时, 直接发命令");
    }
    esp_err_t e_off = esp_lcd_panel_disp_on_off(panel_handle, false);
    esp_err_t e_slp = esp_lcd_panel_io_tx_param(io_handle, 0x10, NULL, 0);   /* SLPIN */
    if (locked) lvgl_port_unlock();
    if (e_off != ESP_OK || e_slp != ESP_OK) {
        ESP_LOGW(TAG, "LCD 休眠部分失败: disp_off=%s slpin=%s",
                 esp_err_to_name(e_off), esp_err_to_name(e_slp));
    } else {
        ESP_LOGI(TAG, "LCD 已休眠 (DISPOFF + SLPIN)");
    }
}