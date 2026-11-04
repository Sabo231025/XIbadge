#include "esp_lvgl_port.h"
#include "esp_lcd_st77916.h"
#include <stdint.h>

void lcd_init(void);
void lvgl_lcd_init(void);
void touch_init(void);
void get_touch(uint16_t *touchx, uint16_t *touchy);
void lcd_blit_rgb565(int x, int y, int w, int h, const uint16_t *pixels);

/* 深睡/关机前让面板进入低功耗: DISPOFF(0x28) + SLPIN(0x10)。
 * ST77916 的 esp_lcd 驱动未实现 disp_sleep 钩子, 因此直接经 panel IO 发 SLPIN。
 * 失败只记录 WARN, 不阻断关机流程。 */
void lcd_sleep(void);

/* 诊断用: 通过 QSPI 回读 ST77916 的面板ID/电源模式/像素格式。
 * 面板能回话 => 链路通, 问题在数据写入; 全失败/全0 => 面板没在响应(复位/供电/走线)。 */
void lcd_panel_read_probe(void);

/* 诊断用: 强制重发 SLPOUT/DISPON/COLMOD, 排除"面板被留在 sleep 态"。 */
void lcd_panel_wakeup(void);

/* 诊断用: 打印 panel 句柄有效性 */
void lcd_panel_status(void);

/* 诊断用: 对 LCD 7 根线做推挽驱动+回读, 必须在 lcd_init() 之前调用。
 * 驱高读不到 1 或驱低读不到 0 => 该脚被短路/钳位(硬件), 否则线路电气正常。 */
void lcd_pin_probe(void);

/* 诊断用: 绕开 st77916 驱动直接发 CASET/RASET/RAMWR 并返回真实错误码。
 * 驱动内部 tx_color() 的返回值被丢弃, 只有这里能看到 QSPI 写入是否真的成功。 */
void lcd_raw_fill(uint16_t rgb565);
