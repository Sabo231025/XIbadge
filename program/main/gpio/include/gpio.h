#pragma once
#include "esp_lvgl_port.h"

/* ============================================================
 * ESP32-S3R8 吧唧项目 — 引脚/接口定义 (更新后原理图 2026-08-23)
 * 主控: ESP32-S3R8 (QFN-56, 内置8MB Octal PSRAM因占GPIO33-37与音频冲突未用; 外挂ESP-PSRAM64H 8MB Quad PSRAM于GPIO26-32)
 * 外设: ST77916 屏(QSPI) + CST816S 触摸(FPC一体) + ES8311/NS4150B 音频
 *       + PN532 NFC + microSD(U10) + TP4056 充电 + SGM6036 3.3V LDO
 * 注: 旧硬件(ESP32 + CST816S + SHT温湿度 + 电机)已移除, 本文件为其替代映射
 * ============================================================ */

/* ---------------- I2C (触摸 / PN532 / ES8311 控制) ---------------- */
#define PIN_NUM_SCL 2
#define PIN_NUM_SDA 3
/* 手焊板 R10/R11 实际为 10kΩ(BOM 0603WAF1002, 非注释旧称的 5.1k),
 * 400kHz 要求上升时间 ≤300ns(总线电容需 <35pF), FPC+三从机实际 80~150pF,
 * 10k 上拉时 tr 约 0.7~1.3µs → 400kHz 下三个设备全部超时。
 * 降到 100kHz(允许 tr≤1µs)先验证链路, 硬件整改(换 4.7k 上拉)后可恢复 400k。 */
#define I2C_MASTER_FREQ_HZ  100000
#define I2C_MASTER_NUM I2C_NUM_0

/* ---------------- LCD (ST77916, QSPI 4-line) ---------------- */
#define PIN_LCD_EN  1      /* LCDA_EN 背光使能 (LEDC) */
#define PIN_LCD_D0  11     /* LCD_SPID0 */
#define PIN_LCD_D1  13     /* LCD_SPID1 */
#define PIN_LCD_D2  14     /* LCD_SPID2 */
#define PIN_LCD_D3  9      /* LCD_SPID3 */
#define PIN_LCD_CLK 12     /* LCD_SCK */
#define PIN_LCD_CS  10     /* LCD_CS */
#define PIN_LCD_RST 7      /* LCD_RST */

#define LCD_HIGH 360
#define LCD_WID  360

/* ---------------- 触摸 CST816S (FPC1 一体) ---------------- */
/* TP_RST 实际接在 GPIO6: 网表 U1-11(GPIO6) -> FPC1-2(TP_RST), 2026-11-05 已由
 * 硬件实物(万用表)再次确认。此前写的 41 是 U1-47, 网表标注 NC —— 固件一直在
 * 驱动一个空脚, 复位线实际从未被拉低/拉高, 只能靠悬空电平与 CST816S 上电复位
 * 侥幸工作。GPIO6 现已无其他用途(电池 ADC 已移除), 41 保持不使用(NC)。 */
#define PIN_TP_RST 6
#define PIN_TP_INT 4       /* I2C_INT */

#define SPI_LCD_HOST SPI2_HOST

/* ---------------- microSD 卡 (U10, SPI 模式) ---------------- */
#define PIN_SD_CLK  17     /* CLX  */
#define PIN_SD_MOSI 18     /* CMD  */
#define PIN_SD_MISO 46     /* DAT0 */
#define PIN_SD_CS   38     /* CD/DAT3 */
#define SD_SPI_HOST SPI3_HOST
#define IMG_BASE_PATH "/sdcard"   /* 图片存储根路径(替换旧 /spiflash) */

/* ---------------- 音频 ES8311 + NS4150B ---------------- */
#define PIN_I2S_MCLK 37    /* MCLK  (GPIO37 U1-42) -> ES8311 MCLK */
#define PIN_I2S_BCLK 36    /* SCLK  (GPIO36 SCLK) -> ES8311 BCLK  */
#define PIN_I2S_LRCK 35    /* LRCK  (GPIO35 LRCK) -> ES8311 LRCK  */
#define PIN_I2S_DO   33    /* DSDIN (GPIO33 U1-38) -> ES8311 DSDIN (MCU->Codec) */
#define PIN_I2S_DI   34    /* ASDOUT(GPIO34 U1-39) -> ES8311 ASDOUT(Codec->MCU) */
#define PIN_PA_CTRL  21    /* CTRL  NS4150B 功放使能 */

/* ---------------- NFC PN532 (I2C) ---------------- */
#define PIN_NFC_IRQ  40    /* P70_IRQ: 网表U1-45(MTDO)=物理脚45=真实GPIO40 (NOT GPIO45) */
#define PIN_NFC_RST  8     /* RSTPD_N (U1-13 / GPIO8, 新板 NFC_RST 已挪至 GPIO8, 释放 GPIO26 给 PSRAM CS) */

/* ---------------- 用户按键 ---------------- */
#define PIN_KEY      0      /* BOOT0 (SW1/SW2 共地) */

/* 电池电压检测已整体移除(2026-11-05): 原 GPIO6/ADC1_CH5 分压方案随功能一起下线。
 * GPIO6 已归还给 TP_RST(见上), 不得再改作 ADC 或其他用途。 */

void test_display(esp_lcd_panel_handle_t panel_handle);