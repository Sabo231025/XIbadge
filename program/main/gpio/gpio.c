#include "gpio.h"
#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_lcd_st77916.h"
#include "esp_lvgl_port.h"

static const char *TAG = "GPIO";

void test_display(esp_lcd_panel_handle_t panel_handle){
    uint16_t *color_buf = malloc(LCD_WID * 100 * sizeof(uint16_t));  // 10行，每行360像素（RGB565）
    if (color_buf == NULL) {
        ESP_LOGE(TAG, "红色缓冲区分配失败");
        return;
    }
    for (int i = 0; i < LCD_WID * 100; i++) {
        color_buf[i] = 0xF800;
    }
    esp_err_t err = esp_lcd_panel_draw_bitmap(
        panel_handle,
        0, 0,
        LCD_WID - 1, 100,
        color_buf
    );
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "绘制红色条失败: %s", esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "红色条绘制命令已发送");
    }
    free(color_buf);
}
