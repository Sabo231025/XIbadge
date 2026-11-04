#include "power.h"

#include "gpio.h"        /* PIN_KEY, PIN_TP_INT */
#include "backlight.h"   /* backlight_mark_activity / get_last_activity */
#include "battery.h"     /* battery_draw_indicator (可选) */
#include "audio.h"       /* audio_stop / audio_pa_enable */
#include "lcd.h"         /* lcd_sleep */

#include "esp_sleep.h"
#include "esp_log.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "nvs.h"
#include "esp_task_wdt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "POWER";

#define LONG_PRESS_MS        3000
#define IDLE_SLEEP_MIN       5
#define POWER_TASK_PERIOD_MS 100

/* P1-12 关机序列参数 */
#define BUSY_GRACE_MS          2000   /* 有忙碌任务时最多等这么久, 超时仍关机 */
#define KEY_RELEASE_TIMEOUT_MS 5000   /* 关机时等待用户松手的上限 */
#define KEY_WAIT_POLL_MS       50     /* 等待轮询粒度: 50ms, 足够省电且松手响应及时 */

/* 忙碌锁僵死判定: 持有超过该时长且无任何进展(未调用 power_busy_touch)时,
 * 认为对端已异常断开, 强制解锁以免设备永远无法进入低功耗。10 分钟足够
 * 传完 5MB 图片上限(BLE 实际速率下约 1-3 分钟)。 */
#define BUSY_STALE_MS        (10 * 60 * 1000)

static bool     s_long_press_en = true;
static uint32_t s_idle_sleep_ms = IDLE_SLEEP_MIN * 60 * 1000;
static bool     s_indicator_on  = false;   /* 是否在屏上显示电量指示 */

/* 忙碌锁: 由 BLE 收包(图传/语音)与视频播放持有, power_task 每周期检查。
 * 计数与时间戳在临界区内读写, 保证与 power_task 之间的可见性。 */
static portMUX_TYPE s_busy_mux     = portMUX_INITIALIZER_UNLOCKED;
static int          s_busy_count   = 0;
static int64_t      s_busy_last_us = 0;

/* ---------------- 忙碌锁 API ---------------- */

void power_busy_lock(void)
{
    portENTER_CRITICAL(&s_busy_mux);
    s_busy_count++;
    s_busy_last_us = esp_timer_get_time();
    portEXIT_CRITICAL(&s_busy_mux);
    ESP_LOGD(TAG, "忙碌锁 +1 (count=%d)", s_busy_count);
}

void power_busy_unlock(void)
{
    portENTER_CRITICAL(&s_busy_mux);
    if (s_busy_count > 0) {
        s_busy_count--;
        s_busy_last_us = esp_timer_get_time();
    }
    int left = s_busy_count;
    portEXIT_CRITICAL(&s_busy_mux);
    ESP_LOGD(TAG, "忙碌锁 -1 (count=%d)", left);
}

void power_busy_touch(void)
{
    portENTER_CRITICAL(&s_busy_mux);
    s_busy_last_us = esp_timer_get_time();
    portEXIT_CRITICAL(&s_busy_mux);
}

bool power_is_busy(void)
{
    portENTER_CRITICAL(&s_busy_mux);
    bool busy = (s_busy_count > 0);
    portEXIT_CRITICAL(&s_busy_mux);
    return busy;
}

void power_enter_deep_sleep(void)
{
    /* P1-12: 固定关机顺序 —— 停播放/关 PA → 关背光 → LCD 睡 → 判按键 → 深睡。
     * 原实现直接 esp_deep_sleep_start(): 用户手指仍按住 KEY 时 ext1 ANY_LOW 会立刻
     * 触发, 形成"睡-醒"循环或根本无法入睡; PA/LCD/背光也未关闭。
     * 每一步失败只记录日志, 绝不中断关机。 */
    ESP_LOGI(TAG, "关机序列开始: 停播放->关PA->关背光->LCD睡->判按键->深睡");

    /* 0) 忙碌宽限: 用户主动长按优先, 最多等 2s 让 BLE/视频收尾, 超时继续关机 */
    if (power_is_busy()) {
        ESP_LOGW(TAG, "关机时有忙碌任务, 最多等待 %d ms", BUSY_GRACE_MS);
        int64_t t_busy = esp_timer_get_time();
        while (power_is_busy() &&
               (esp_timer_get_time() - t_busy) < (int64_t)BUSY_GRACE_MS * 1000) {
#ifdef CONFIG_ESP_TASK_WDT_EN
            esp_task_wdt_reset();
#endif
            vTaskDelay(pdMS_TO_TICKS(KEY_WAIT_POLL_MS));
        }
        if (power_is_busy()) {
            ESP_LOGW(TAG, "忙碌任务未结束, 继续关机(未落盘数据可能丢失)");
        } else {
            ESP_LOGI(TAG, "忙碌任务已结束, 继续关机");
        }
    }

    /* 1) 停播放并关 PA (audio_stop 内部会拉低 PA, 这里再显式关一次保证电平) */
    audio_stop();
    audio_pa_enable(false);

    /* 2) 关背光: 强制熄灭并锁存, 空闲定时器/触摸活动不会再把屏幕点亮 */
    backlight_off_for_sleep();
    ESP_LOGI(TAG, "背光已关闭");

    /* 3) LCD 休眠: DISPOFF + SLPIN, 失败只 WARN 不阻断 */
    lcd_sleep();

    /* 4) 判按键: 长按路径此时手指通常仍按住, 等释放或超时(不能卡死) */
    bool held = (gpio_get_level(PIN_KEY) == 0);
    if (held) {
        ESP_LOGI(TAG, "按键仍按住, 等待释放(上限 %d ms)", KEY_RELEASE_TIMEOUT_MS);
        int64_t t_key = esp_timer_get_time();
        while ((esp_timer_get_time() - t_key) / 1000 < KEY_RELEASE_TIMEOUT_MS) {
#ifdef CONFIG_ESP_TASK_WDT_EN
            esp_task_wdt_reset();
#endif
            if (gpio_get_level(PIN_KEY) != 0) break;
            vTaskDelay(pdMS_TO_TICKS(KEY_WAIT_POLL_MS));
        }
        held = (gpio_get_level(PIN_KEY) == 0);
    }

    /* 机械防抖: 刚判定释放时再确认 100ms 仍为高, 避免抖动在 ext1 ANY_LOW 下
     * 立刻触发唤醒(表现为"关机后马上自己开机/闪一下")。 */
    if (!held) {
        vTaskDelay(pdMS_TO_TICKS(100));
        if (gpio_get_level(PIN_KEY) == 0) {
            held = true;
            ESP_LOGW(TAG, "按键释放后又检测到低电平, 按仍按住处理");
        }
    }

    if (held) {
        ESP_LOGW(TAG, "按键释放超时(%d ms), 仍进入深睡; 本次 KEY 不作唤醒源, 仅触摸可唤醒",
                 KEY_RELEASE_TIMEOUT_MS);
    } else {
        ESP_LOGI(TAG, "按键已释放, 准备深睡");
    }

    /* 5) 唤醒源: ext1 ANY_LOW(RTC GPIO 低有效), KEY/TP_INT 均为内部上拉。
     * 若进睡时 KEY 仍按住, 必须把 KEY 从唤醒掩码中剔除: ext1 是电平触发,
     * 已为低的脚会在入睡瞬间立即唤醒, 永远睡不下去(或醒来又睡形成循环)。
     * 此时只保留 TP_INT(触摸)作为唤醒源; 已松开的正常路径则保留 KEY+TP_INT。 */
    uint64_t wake_mask = (1ULL << PIN_TP_INT) | (held ? 0ULL : (1ULL << PIN_KEY));
    esp_err_t e_wake = esp_sleep_enable_ext1_wakeup(wake_mask, ESP_EXT1_WAKEUP_ANY_LOW);
    if (e_wake != ESP_OK) {
        ESP_LOGE(TAG, "ext1 唤醒源配置失败: %s (继续深睡, 只能靠复位唤醒)",
                 esp_err_to_name(e_wake));
    } else {
        ESP_LOGI(TAG, "唤醒源 ext1(ANY_LOW) 掩码=0x%llx (bit0=KEY bit4=TP_INT)",
                 (unsigned long long)wake_mask);
    }

    /* 输入脚上拉: KEY/TP_INT 低有效, 上拉保证"松开=高"不会被误判为唤醒。
     * GPIO0/GPIO4 均属 RTC IO(S3: 0~21), 其上拉配置在深睡期间保持。 */
    gpio_set_pull_mode(PIN_KEY, GPIO_PULLUP_ONLY);
    gpio_set_pull_mode(PIN_TP_INT, GPIO_PULLUP_ONLY);

    /* 6) 输出脚钳位: 再次关 PA(并发提示音可能在关机序列中重新开过),
     *    然后 hold 住 PA/背光为低, 防止深睡期间引脚悬空导致功放自激/背光微亮。 */
    audio_pa_enable(false);
    gpio_hold_en(PIN_PA_CTRL);
    gpio_hold_en(PIN_LCD_EN);
    gpio_deep_sleep_hold_en();

    ESP_LOGI(TAG, "进入深度睡眠 (KEY=%d TP_INT=%d, 唤醒: %s)",
             gpio_get_level(PIN_KEY), gpio_get_level(PIN_TP_INT),
             held ? "仅触摸/GPIO4" : "KEY/GPIO0 或 触摸/GPIO4");
    esp_deep_sleep_start();
    /* 不会返回 */
}

esp_sleep_wakeup_cause_t power_get_wakeup_cause(void)
{
    return esp_sleep_get_wakeup_cause();
}

/* P2-30: 只更新运行态, 不写 NVS(设置页滑块拖动过程用);
 * 松手后由 power_set_idle_sleep() 持久化一次。 */
void power_apply_idle_sleep(uint32_t minutes)
{
    if (minutes < 1) minutes = 1;
    if (minutes > 720) minutes = 720;
    s_idle_sleep_ms = minutes * 60 * 1000;
}

void power_set_idle_sleep(uint32_t minutes)
{
    power_apply_idle_sleep(minutes);
    /* 持久化: APP 配置服务 cmd 12 下发后重启恢复 */
    nvs_handle_t h;
    if (nvs_open("config", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, "sleep_min", (int32_t)(s_idle_sleep_ms / 60000));
        nvs_commit(h);
        nvs_close(h);
    }
}

void power_set_long_press_enabled(bool en)
{
    s_long_press_en = en;
}

static void power_task(void *arg)
{
    (void)arg;

    /* KEY(BOOT) 作为输入, 内部上拉(低有效)。
     * 注意: gpio_set_pull_mode 的参数必须用 GPIO_PULLUP_ONLY, 不能用
     * GPIO_PULLUP_ENABLE——后者在 IDF 5.x 是开关枚举值 1, 会被解释成
     * GPIO_PULLDOWN_ONLY, 反而把脚配成下拉。 */
    gpio_set_direction(PIN_KEY, GPIO_MODE_INPUT);
    gpio_set_pull_mode(PIN_KEY, GPIO_PULLUP_ONLY);
    /* TP_INT(GPIO4) 仅作诊断读数: FPC 未接时该脚悬空 */
    gpio_set_direction(PIN_TP_INT, GPIO_MODE_INPUT);
    gpio_set_pull_mode(PIN_TP_INT, GPIO_PULLUP_ONLY);
    vTaskDelay(pdMS_TO_TICKS(10));
    ESP_LOGI(TAG, "启动电平: KEY/GPIO0=%d (未按应=1), TP_INT/GPIO4=%d (FPC未接悬空)",
             gpio_get_level(PIN_KEY), gpio_get_level(PIN_TP_INT));

#ifdef CONFIG_ESP_TASK_WDT_EN
    /* 常驻任务注册看门狗: 本任务卡死则长按与闲置睡眠全部失效, 设备再也无法
     * 进入低功耗, 只能物理复位 */
    esp_task_wdt_add(NULL);
#endif

    int64_t key_start = -1;
    uint32_t indicator_tick = 0;

    while (1) {
        int64_t now = esp_timer_get_time();
#ifdef CONFIG_ESP_TASK_WDT_EN
        esp_task_wdt_reset();
#endif
        int lvl = gpio_get_level(PIN_KEY);   /* 0 = 按下 */

        if (lvl == 0) {
            if (key_start < 0) key_start = now;
            if (s_long_press_en && (now - key_start) / 1000 >= LONG_PRESS_MS) {
                backlight_mark_activity();   /* 重置, 防唤醒后立刻再睡 */
                power_enter_deep_sleep();
            }
        } else {
            if (key_start >= 0) {
                backlight_mark_activity();   /* 短按 = 一次用户活动 */
            }
            key_start = -1;
        }

        /* 闲置自动睡眠: 忙碌锁持有期间跳过, 防止 BLE 大文件传输/视频播放
         * 进行到一半被强制深度睡眠(设备重启且接收缓冲丢失)。 */
        bool busy = false;
        bool stale = false;
        portENTER_CRITICAL(&s_busy_mux);
        if (s_busy_count > 0) {
            busy = true;
            if ((now - s_busy_last_us) / 1000 >= BUSY_STALE_MS) {
                /* 对端异常断开导致锁未释放: 强制解锁, 恢复正常低功耗行为 */
                s_busy_count = 0;
                busy = false;
                stale = true;
            }
        }
        portEXIT_CRITICAL(&s_busy_mux);

        if (stale) {
            ESP_LOGW(TAG, "忙碌锁僵死 %d 分钟无进展, 强制解除(传输可能已中断)",
                     BUSY_STALE_MS / 60000);
        }

        if (!busy) {
            int64_t idle_us = now - backlight_get_last_activity_us();
            if (idle_us >= (int64_t)s_idle_sleep_ms * 1000) {
                power_enter_deep_sleep();
            }
        }

        /* 电量指示: 每秒刷新一次(若已开启) */
        if (s_indicator_on) {
            indicator_tick++;
            if (indicator_tick >= (1000 / POWER_TASK_PERIOD_MS)) {
                indicator_tick = 0;
                /* 电量指示改由 LVGL 顶部状态栏统一绘制(pages.c ui_status_bar)，
                 * 避免与状态栏在右上角重复绘制。 */
                /* battery_draw_indicator(); */
            }
        }

        vTaskDelay(pdMS_TO_TICKS(POWER_TASK_PERIOD_MS));
    }
}

void power_init(void)
{
    /* P1-12: 深睡前对 PA/背光做了 gpio_hold_en + gpio_deep_sleep_hold_en。
     * 这两个 hold 在唤醒后仍保持生效(pad 输出被锁死), 必须先释放, 否则
     * 背光/LEDC 永远拉不亮(黑屏)。这里在背光初始化之前释放即可。 */
    gpio_deep_sleep_hold_dis();
    gpio_hold_dis(PIN_PA_CTRL);
    gpio_hold_dis(PIN_LCD_EN);

    /* 唤醒后首次启动, 记录原因(可用于日志/恢复) */
    esp_sleep_wakeup_cause_t cause = power_get_wakeup_cause();
    if (cause == ESP_SLEEP_WAKEUP_EXT1) {
        uint64_t bits = esp_sleep_get_ext1_wakeup_status();
        ESP_LOGI(TAG, "从深度睡眠唤醒 (ext1), 唤醒脚位=0x%llx (bit0=KEY, bit4=TP_INT)",
                 (unsigned long long)bits);
    } else if (cause == ESP_SLEEP_WAKEUP_UNDEFINED) {
        ESP_LOGI(TAG, "冷启动 (非深度睡眠唤醒)");
    } else {
        ESP_LOGI(TAG, "启动, 唤醒原因=%d", cause);
    }

    /* 电量指示默认开启(若硬件未接分压, 会显示 "--") */
    s_indicator_on = true;

    /* 闲置睡眠超时恢复(APP 配置服务 cmd 12 持久化; 无记录用默认 5min) */
    {
        nvs_handle_t h;
        if (nvs_open("config", NVS_READONLY, &h) == ESP_OK) {
            int32_t v = 0;
            if (nvs_get_i32(h, "sleep_min", &v) == ESP_OK && v >= 1 && v <= 720) {
                s_idle_sleep_ms = (uint32_t)v * 60 * 1000;
            }
            nvs_close(h);
        }
    }

    BaseType_t r = xTaskCreate(power_task, "power", 2560, NULL, 4, NULL);
    if (r != pdPASS) {
        ESP_LOGE(TAG, "电源任务创建失败");
        return;
    }
    ESP_LOGI(TAG, "电源管理已启动 (长按 %dms 睡眠, 闲置 %dmin 自动睡眠)",
             LONG_PRESS_MS, IDLE_SLEEP_MIN);
}
