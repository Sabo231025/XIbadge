#include "battery.h"

#include "gpio.h"        /* PIN_BAT_ADC, BATTERY_SENSE_ENABLED, 分压参数 */
#include "lcd.h"         /* lcd_blit_rgb565, LCD_WID/HIGH */

#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_log.h"
#include "string.h"

static const char *TAG = "BAT";

/* 电量指示条尺寸/位置(屏右上角) */
#define BAT_W 44
#define BAT_H 20
#define BAT_X (LCD_WID - BAT_W - 4)
#define BAT_Y 4

#if BATTERY_SENSE_ENABLED
static adc_oneshot_unit_handle_t s_adc = NULL;
static adc_channel_t             s_ch  = ADC_CHANNEL_0;
static adc_cali_handle_t         s_cali = NULL;
static bool s_inited = false;

static uint8_t volt_to_pct(uint32_t mv)
{
    if (mv >= 4200) return 100;
    if (mv <= 3000) return 0;
    static const uint32_t v[8] = {3000,3400,3600,3700,3800,3900,4000,4200};
    static const uint8_t  p[8] = {   0,  15,  35,  50,  65,  80,  90, 100};
    for (int i = 0; i < 7; i++) {
        if (mv >= v[i] && mv <= v[i + 1]) {
            uint32_t t = (mv - v[i]) * 100 / (v[i + 1] - v[i]);
            return (uint8_t)(p[i] + (p[i + 1] - p[i]) * t / 100);
        }
    }
    return 0;
}
#endif

bool battery_available(void)
{
#if BATTERY_SENSE_ENABLED
    return true;
#else
    return false;
#endif
}

esp_err_t battery_init(void)
{
#if BATTERY_SENSE_ENABLED
    adc_unit_t unit = (PIN_BAT_ADC >= 11 && PIN_BAT_ADC <= 20)
                      ? ADC_UNIT_2 : ADC_UNIT_1;
    adc_channel_t ch = (unit == ADC_UNIT_1)
                       ? (adc_channel_t)(PIN_BAT_ADC - 1)    /* GPIO1..10 -> CH0..9 */
                       : (adc_channel_t)(PIN_BAT_ADC - 11); /* GPIO11..20 -> CH0..9 */

    adc_oneshot_unit_init_cfg_t init = { .unit_id = unit };
    if (adc_oneshot_new_unit(&init, &s_adc) != ESP_OK) {
        ESP_LOGE(TAG, "ADC 单元初始化失败");
        return ESP_FAIL;
    }
    adc_oneshot_chan_cfg_t chcfg = {
        .atten = (adc_atten_t)BAT_ADC_ATTEN,
        .bitwidth = ADC_BITWIDTH_12,
    };
    if (adc_oneshot_config_channel(s_adc, ch, &chcfg) != ESP_OK) {
        ESP_LOGE(TAG, "ADC 通道配置失败");
        return ESP_FAIL;
    }
    s_ch = ch;

    /* 标定: 使用 v5.x 曲线拟合(adc_cali)方案; 需 sdkconfig 开启
       CONFIG_ADC_CALI_SCHEME_CURVE_FITTING(ESP32-S3 默认开启) */
    adc_cali_curve_fitting_config_t cali_cfg = {
        .unit_id  = unit,
        .chan     = ch,
        .atten    = (adc_atten_t)BAT_ADC_ATTEN,
        .bitwidth = ADC_BITWIDTH_12,
    };
    if (adc_cali_create_scheme_curve_fitting(&cali_cfg, &s_cali) != ESP_OK) {
        ESP_LOGE(TAG, "ADC 曲线拟合标定方案创建失败");
        return ESP_FAIL;
    }
    s_inited = true;
    ESP_LOGI(TAG, "电池检测已启用 (GPIO%d, %s, 分压 %d:%d)",
             PIN_BAT_ADC, unit == ADC_UNIT_1 ? "ADC1" : "ADC2",
             BAT_DIV_R1_KOHM, BAT_DIV_R2_KOHM);
    return ESP_OK;
#else
    ESP_LOGW(TAG, "电池检测未启用(BATTERY_SENSE_ENABLED=0)");
    ESP_LOGW(TAG, "需在硬件上加 VBAT 分压到 GPIO%d 后再置 1 (见 gpio.h 注释)",
             PIN_BAT_ADC);
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t battery_get_voltage_mv(uint32_t *mv)
{
    if (mv == NULL) return ESP_ERR_INVALID_ARG;
#if BATTERY_SENSE_ENABLED
    if (!s_inited) {
        *mv = 0;
        return ESP_ERR_INVALID_STATE;
    }
    int raw = 0;
    esp_err_t r = adc_oneshot_read(s_adc, s_ch, &raw);
    if (r != ESP_OK) {
        ESP_LOGW(TAG, "ADC 读取失败(%s): 若用 ADC2 且 Wi-Fi 开启会冲突",
                 esp_err_to_name(r));
        *mv = 0;
        return r;
    }
    int pin_mv = 0;
    if (adc_cali_raw_to_voltage(s_cali, raw, &pin_mv) != ESP_OK) {
        ESP_LOGW(TAG, "ADC 标定电压转换失败");
        *mv = 0;
        return ESP_FAIL;
    }
    /* 还原 VBAT: Vpin = VBAT * R2/(R1+R2) -> VBAT = Vpin*(R1+R2)/R2 */
    uint32_t ratio = (BAT_DIV_R1_KOHM + BAT_DIV_R2_KOHM) * 1000 / BAT_DIV_R2_KOHM;
    *mv = (uint32_t)pin_mv * ratio / 1000;
    return ESP_OK;
#else
    *mv = 0;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t battery_get_percent(uint8_t *pct)
{
    if (pct == NULL) return ESP_ERR_INVALID_ARG;
#if BATTERY_SENSE_ENABLED
    uint32_t mv = 0;
    esp_err_t r = battery_get_voltage_mv(&mv);
    if (r != ESP_OK) {
        *pct = 0;
        return r;
    }
    *pct = volt_to_pct(mv);
    return ESP_OK;
#else
    *pct = 0;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

void battery_draw_indicator(void)
{
    static uint16_t buf[BAT_W * BAT_H];
    memset(buf, 0, sizeof(buf));   /* 黑底 */

    /* 调色 */
    uint16_t col = 0x07E0;         /* 绿 */
    bool     ok  = true;
    uint8_t  pct = 0;
#if BATTERY_SENSE_ENABLED
    if (battery_get_percent(&pct) != ESP_OK) ok = false;
#else
    ok = false;
#endif
    if (!ok) {
        col = 0xF800;             /* 红: 无传感器 */
        pct = 0;
    } else if (pct < 15) {
        col = 0xF800;             /* 红 */
    } else if (pct < 40) {
        col = 0xFFE0;             /* 黄 */
    }

    /* 电池外壳: 主体 + 右侧小突出(nub) */
    int body_w = BAT_W - 6;       /* 留 6px 给 nub */
    int body_h = BAT_H;
    /* 描边 */
    for (int x = 0; x < body_w; x++) {
        buf[x] = 0xFFFF;                       /* 顶边 */
        buf[x + (body_h - 1) * BAT_W] = 0xFFFF;/* 底边 */
    }
    for (int y = 0; y < body_h; y++) {
        buf[y * BAT_W] = 0xFFFF;                   /* 左边 */
        buf[y * BAT_W + body_w - 1] = 0xFFFF;      /* 右边 */
    }
    /* nub */
    for (int y = body_h / 2 - 3; y < body_h / 2 + 3; y++) {
        buf[y * BAT_W + body_w] = 0xFFFF;
        buf[y * BAT_W + body_w + 1] = 0xFFFF;
    }

    /* 电量填充(内框留 2px 边) */
    int ix0 = 2, iy0 = 2;
    int iw = body_w - 4, ih = body_h - 4;
    int fill_w = (ok && iw > 0) ? (iw * pct / 100) : 0;
    for (int y = iy0; y < iy0 + ih; y++) {
        for (int x = ix0; x < ix0 + fill_w; x++) {
            buf[y * BAT_W + x] = col;
        }
    }

    lcd_blit_rgb565(BAT_X, BAT_Y, BAT_W, BAT_H, buf);
}
