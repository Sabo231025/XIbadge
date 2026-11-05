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
#define PIN_TP_RST 41      /* TP_RST (原 GPIO6, 为电池 ADC 腾出, 物理脚 U1-47, 网表 NC 空闲) */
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

/* ---------------- 电池电压检测 (TP4065 / VBAT) ----------------
 * 原理图 VBAT 网仅连: TP4065-BAT(U4-5) / 电池座(CN1-1) / PMOS(Q1-3) / R5,
 * 并未引到任何 ESP32 GPIO —— 需在板上补一处飞线分压:
 *     VBAT ──[R1 100k]──► GPIO6 ──[R2 200k]──► GND
 *     GPIO6 与 GND 间再并 100nF (ADC 采样去噪)
 * 注意: R2/(R1+R2) = 200k/300k = 2/3, 4.2V 时引脚实际约 2.8V,
 * 超过 12dB 衰减约 2.45V 的有效量程 → 满电附近 ADC 会饱和。
 * 代码 BAT_DIV_R1/R2_KOHM 与还原系数按当前 100k/200k 计算(1.5x)。
 * 量产建议改 R2=100k (1/2 分压, 4.2V→2.1V), 并同步把 BAT_DIV_R2_KOHM 改为 100。
 *
 * 选 GPIO6 (ADC1_CH5, U1-11) 的依据:
 *  - ADC1(GPIO1..10) 其余全被占: 0=KEY 1=背光 2/3=I2C 4=TP_INT
 *    5=TF_DAT1(经R21连卡座, 卡内上拉会污染ADC) 7=LCD_RST 8=NFC_RST 9/10=LCD;
 *  - ADC2(GPIO11..20) 与 Wi-Fi 互斥(WiFi 活跃时读数失败), 本机 WiFi 常开, 不可用;
 *  - GPIO6 原 TP_RST 已搬至 GPIO41(纯输出复位线, 任意 GPIO 可胜任);
 *  - GPIO6 非 strapping 脚(S3 只有 0/3/45/46 是), 上电无副作用。
 * ⚠️ 焊好分压前电量读数是浮空乱值, 属正常现象。
 */
#define BATTERY_SENSE_ENABLED 1     /* 分压飞线焊好即生效 */
#define PIN_BAT_ADC           6     /* GPIO6 = ADC1_CH5 (TP_RST 原脚, 已腾出) */
#define BAT_DIV_R1_KOHM       100   /* 分压上臂 R1(kΩ) */
#define BAT_DIV_R2_KOHM       200   /* 分压下臂 R2(kΩ, 接地) */
#define BAT_ADC_ATTEN         3      /* = ADC_ATTEN_DB_11 (数值, 避免牵连未含 ADC 头的模块) */

void test_display(esp_lcd_panel_handle_t panel_handle);
