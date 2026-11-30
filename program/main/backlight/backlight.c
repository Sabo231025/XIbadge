#include "backlight.h"
#include "gpio.h"

#include "driver/ledc.h"
#include "nvs_flash.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "lvgl.h"

static const char *TAG = "BACKLIGHT";

#define BL_LEDC_MODE    LEDC_LOW_SPEED_MODE
#define BL_LEDC_CH      LEDC_CHANNEL_0
#define BL_LEDC_TIMER   LEDC_TIMER_0
#define BL_DUTY_MAX    8191u   /* 13-bit 分辨率 */

/* ---------------- 状态 ---------------- */
static uint8_t  s_active_pct     = 80;   /* 激活亮度(用户设定) */
static uint8_t  s_dim_pct        = 15;   /* 调光亮度 */
static uint32_t s_dim_after_ms   = 20000;/* 20s 后调光 */
static uint32_t s_off_after_ms   = 120000;/* 2min 后熄灭 */
static int64_t  s_last_activity_us = 0;
static int      s_cur_state = 2;          /* 0=off 1=dim 2=active，避免重复写 */
static bool     s_forced_off = false;     /* 关机序列已强制熄灭: 禁止被定时器/活动回调重新点亮 */
static lv_timer_t *s_idle_timer = NULL;

/* ---------------- 内部 ---------------- */

static void bl_apply(uint8_t pct)
{
    if (pct > 100) pct = 100;
    uint32_t duty = ((uint32_t)pct * BL_DUTY_MAX) / 100u;
    ledc_set_duty(BL_LEDC_MODE, BL_LEDC_CH, duty);
    ledc_update_duty(BL_LEDC_MODE, BL_LEDC_CH);
}

void backlight_mark_activity(void)
{
    if (s_forced_off) return;   /* 关机序列已开始: 触摸/NFC 活动不再点亮背光 */
    s_last_activity_us = esp_timer_get_time();
    lv_display_trigger_activity(NULL);   /* 重置 LVGL 无输入计时 */
    if (s_cur_state != 2) {
        s_cur_state = 2;
        bl_apply(s_active_pct);
    }
}

int64_t backlight_get_last_activity_us(void)
{
    return s_last_activity_us;
}

static void bl_idle_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (s_forced_off) return;   /* 关机序列已强制熄灭, 定时器不得把背光拉回来 */
    /* 直接采用 LVGL 自己的"无输入时长": 任何触摸事件都会重置它。
     * 不要在这里自己挂 PIN_TP_INT 的 ISR —— 触摸唤醒必须由 CST816S 驱动
     * 的那一个 ISR 负责(esp_lvgl_port 的事件模式靠它把 LVGL 任务叫醒),
     * 同一引脚再注册一次会覆盖掉驱动的 handler, 触摸将完全失效。 */
    uint32_t idle_ms = lv_display_get_inactive_time(NULL);

    int new_state;
    if (idle_ms >= s_off_after_ms) {
        new_state = 0;
    } else if (idle_ms >= s_dim_after_ms) {
        new_state = 1;
    } else {
        new_state = 2;
    }

    if (new_state != s_cur_state) {
        s_cur_state = new_state;
        if (new_state == 0) {
            bl_apply(0);
        } else if (new_state == 1) {
            bl_apply(s_dim_pct);
        } else {
            bl_apply(s_active_pct);
        }
    }
}

static void bl_load_prefs(void)
{
    nvs_handle_t h;
    if (nvs_open("config", NVS_READONLY, &h) == ESP_OK) {
        int32_t v = 0;
        if (nvs_get_i32(h, "brightness", &v) == ESP_OK && v >= 1 && v <= 100) {
            s_active_pct = (uint8_t)v;
        }
        /* 调光/熄灭阈值(秒): APP 配置服务 cmd 10 下发后持久化, 重启恢复 */
        if (nvs_get_i32(h, "bl_dim_s", &v) == ESP_OK && v >= 5 && v <= 1800) {
            s_dim_after_ms = (uint32_t)v * 1000;
        }
        if (nvs_get_i32(h, "bl_off_s", &v) == ESP_OK && v >= 10 && v <= 3600) {
            s_off_after_ms = (uint32_t)v * 1000;
        }
        if (s_off_after_ms <= s_dim_after_ms) s_off_after_ms = s_dim_after_ms + 1000;
        if (nvs_get_i32(h, "bl_dim_pct", &v) == ESP_OK && v >= 1 && v <= 100) {
            s_dim_pct = (uint8_t)v;
        }
        nvs_close(h);
    }
    ESP_LOGI(TAG, "亮度从 NVS 加载: %d%% (dim=%ums off=%ums dim%%=%d)",
             s_active_pct, (unsigned)s_dim_after_ms, (unsigned)s_off_after_ms, s_dim_pct);
}

static void bl_save_prefs(void)
{
    nvs_handle_t h;
    if (nvs_open("config", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, "brightness", (int32_t)s_active_pct);
        nvs_commit(h);
        nvs_close(h);
    }
}

/* ---------------- 对外 API ---------------- */

void backlight_init(void)
{
    /* LEDC 定时器 + 通道（接 PIN_LCD_EN 背光使能） */
    ledc_timer_config_t t = {
        .speed_mode       = BL_LEDC_MODE,
        .timer_num        = BL_LEDC_TIMER,
        .duty_resolution  = LEDC_TIMER_13_BIT,
        .freq_hz          = 5000,
        .clk_cfg          = LEDC_AUTO_CLK,
    };
    ledc_timer_config(&t);

    ledc_channel_config_t c = {
        .speed_mode  = BL_LEDC_MODE,
        .channel     = BL_LEDC_CH,
        .timer_sel   = BL_LEDC_TIMER,
        .intr_type   = LEDC_INTR_DISABLE,
        .gpio_num    = PIN_LCD_EN,
        .duty        = 0,
        .hpoint      = 0,
    };
    ledc_channel_config(&c);

    bl_load_prefs();

    s_last_activity_us = esp_timer_get_time();
    s_cur_state = 2;
    bl_apply(s_active_pct);

    s_idle_timer = lv_timer_create(bl_idle_timer_cb, 1000, NULL);
    ESP_LOGI(TAG, "背光管理已启动 (dim=%ums off=%ums dim%%=%d active%%=%d)",
             s_dim_after_ms, s_off_after_ms, s_dim_pct, s_active_pct);
}

void backlight_set_percent(uint8_t percent)
{
    if (percent < 1)   percent = 1;
    if (percent > 100) percent = 100;
    s_active_pct = percent;
    bl_save_prefs();
    backlight_mark_activity();
}

/* P2-30: 只改运行态并立即应用, 不写 NVS —— 供设置页滑块拖动过程使用,
 * 避免一次拖动产生几十上百次 flash 写。松手后由调用方调 backlight_set_percent()
 * 持久化一次。 */
void backlight_apply_percent(uint8_t percent)
{
    if (percent < 1)   percent = 1;
    if (percent > 100) percent = 100;
    s_active_pct = percent;
    if (s_forced_off) {
        return;   /* 关机序列已锁存熄灭, 拖动不得重新点亮 */
    }
    s_cur_state = 2;
    bl_apply(s_active_pct);
    backlight_mark_activity();   /* 刷新活动时间戳, 重置空闲计时 */
}

uint8_t backlight_get_percent(void)
{
    return s_active_pct;
}

/* 供壁纸轮播等后台功能判断"现在屏幕是不是黑的": 熄屏/强制熄灯时不必再切壁纸 */
bool backlight_is_off(void)
{
    return s_forced_off || (s_cur_state == 0);
}

/* P1-12: 关机/深睡前强制熄灭, 并锁存为不可再点亮。
 * 只改运行态, 不写 NVS —— 下次开机恢复用户原亮度。 */
void backlight_off_for_sleep(void)
{
    s_forced_off = true;
    s_cur_state = 0;
    bl_apply(0);
    /* 停掉 LEDC 并令输出恒为低: 便于随后 gpio_hold_en 在深睡期间钳位,
     * 也避免 PWM 在 1% 附近仍有可闻/可见的微亮。 */
    ledc_stop(BL_LEDC_MODE, BL_LEDC_CH, 0);
}

/* P2-30: 只更新运行态阈值, 不写 NVS(滑块拖动过程用); 松手后由
 * backlight_set_idle_thresholds() 持久化一次。 */
void backlight_apply_idle_thresholds(uint32_t dim_ms, uint32_t off_ms, uint8_t dim_pct)
{
    if (dim_ms < 1000) dim_ms = 1000;
    if (off_ms <= dim_ms) off_ms = dim_ms + 1000;
    if (dim_pct < 1) dim_pct = 1;
    if (dim_pct > 100) dim_pct = 100;
    s_dim_after_ms = dim_ms;
    s_off_after_ms = off_ms;
    s_dim_pct = dim_pct;
}

void backlight_set_idle_thresholds(uint32_t dim_ms, uint32_t off_ms, uint8_t dim_pct)
{
    backlight_apply_idle_thresholds(dim_ms, off_ms, dim_pct);
    /* 阈值持久化(秒), 重启后 bl_load_prefs 恢复 */
    nvs_handle_t h;
    if (nvs_open("config", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, "bl_dim_s", (int32_t)(s_dim_after_ms / 1000));
        nvs_set_i32(h, "bl_off_s", (int32_t)(s_off_after_ms / 1000));
        nvs_set_i32(h, "bl_dim_pct", (int32_t)s_dim_pct);
        nvs_commit(h);
        nvs_close(h);
    }
}
