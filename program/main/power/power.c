#include "power.h"

#include "gpio.h"        /* PIN_KEY, PIN_TP_INT */
#include "backlight.h"   /* backlight_mark_activity / get_last_activity */

#include "audio.h"       /* audio_stop / audio_pa_enable / audio_power_down_for_sleep */
#include "nfc.h"         /* nfc_power_down_for_sleep */
#include "lcd.h"         /* lcd_sleep */
#include "pages.h"       /* app_img_flush_pending: 关机前把轮播中的壁纸落盘 */

#include "esp_sleep.h"
#include "esp_log.h"
#include "esp_attr.h"        /* RTC_DATA_ATTR: 深睡前后保留的启动计数/睡标记 */
#include "driver/gpio.h"
#include "driver/rtc_io.h"   /* rtc_gpio_deinit: 清除 ext1 唤醒留下的 RTC 复用 */
#include "esp_timer.h"
#include "nvs.h"
#include "esp_task_wdt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "POWER";

#define LONG_PRESS_MS        3000
#define POWER_TASK_PERIOD_MS 100

/* P1-12 关机序列参数 */
#define BUSY_GRACE_MS          2000   /* 有忙碌任务时最多等这么久, 超时仍关机 */
#define KEY_RELEASE_TIMEOUT_MS 5000   /* 关机时等待用户松手的上限 */
#define KEY_WAIT_POLL_MS       50     /* 等待轮询粒度: 50ms, 足够省电且松手响应及时 */
#define KEY_RELEASE_DEBOUNCE_MS 500   /* 松手后的防抖复核窗口: 覆盖按键回弹/抖动 */

/* 忙碌锁僵死判定: 持有超过该时长且无任何进展(未调用 power_busy_touch)时,
 * 认为对端已异常断开, 强制解锁以免设备永远无法进入低功耗。10 分钟足够
 * 传完 5MB 图片上限(BLE 实际速率下约 1-3 分钟)。 */
#define BUSY_STALE_MS        (10 * 60 * 1000)

/* 深睡唤醒源是否包含触摸 INT。
 * 置 0(当前): 只保留 KEY 一个唤醒源 —— 触摸模组在总线异常/自身休眠时会释放
 * INT 线, 板上又没有外部上拉, 该脚可能被读成低电平, 使 ext1 ANY_LOW 在入睡
 * 瞬间立即唤醒(APP 点关机后"立刻重启"的典型表现)。APP 的关机提示本来就是
 * "需手动上电恢复", 因此关掉触摸唤醒、保证关机可靠。
 * 置 1: 恢复"触摸可唤醒"; 仅当 TP_INT 能被上拉到高电平时才加入掩码。 */
#define POWER_WAKE_ON_TOUCH 0

/* 诊断: 强制不设唤醒源(mask=0), 用于区分"关机后 70mA"是唤醒/睡醒循环还是器件常开。
 * 仅临时构建置 1; 置 1 后 KEY 无法唤醒, 只能靠 USB 重插/复位键恢复, 验证完必须改回 0。 */
#define POWER_DIAG_NO_WAKE 0

/* 诊断: 分步关机。置 1 时关机流程改为 9 步, 每步停留 5s 并打一条带编号的 WARN,
 * 便于用电流表逐步对照, 定位到底是哪一路负载。验证完必须改回 0(恢复快速关机)。 */
#define POWER_DIAG_STEPWISE 0
#define POWER_DIAG_STEP_DELAY_MS 5000
/* 可选: LCD 睡屏(屏黑/背光灭)后额外停留, 用于测"关屏但 SoC 仍在跑"的底盘电流。
 * 0 = 不额外停留。 */
#define POWER_DIAG_SCREEN_OFF_HOLD_MS 20000

/* 深睡取证: RTC 慢速内存, 深睡唤醒后保留、断电复位清零。
 * boot_cnt 每次启动 +1; sleep_marker 在进入深睡前置 1。
 * 判断依据: 关机后若 boot_cnt 持续增长且 sleep_marker 常为 1, 说明反复"睡→醒/重启";
 * 若 boot_cnt 不变, 说明芯片确实一直停在深睡, 70mA 来自 3V3 上未关断的器件。 */
RTC_DATA_ATTR static uint32_t s_rtc_boot_cnt;
RTC_DATA_ATTR static uint32_t s_rtc_sleep_marker;

static bool     s_long_press_en = true;

/* KEY 极性(按下时的电平):
 *   0 = 常态高、按下为低(内部上拉有效、按键对地); 唤醒用 ext1(ANY_LOW);
 *   1 = 常态低、按下为高(按键接 3V3 + 外部下拉); 唤醒用 ext0(level=1)。
 * 由开机 300ms 基线自动判定(常态电平的相反值 = 按下电平), 也可用宏强制覆盖。 */
#define PIN_KEY_ACTIVE_HIGH (-1)   /* -1 = 自动判定; 0/1 = 强制指定 */

static bool     s_key_active_high = false;   /* 按下为高? (本吧唧实测为 true) */
static bool     s_key_idle_level   = 0;      /* 未按下时的原始电平 */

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

#if POWER_DIAG_STEPWISE
/* ---------------- 分步关机诊断 ----------------
 * 目的: 关机动作放慢, 每一步停 5s 并打一条编号 WARN, 让电流表能逐步对照读数。
 * 每一步的"电流差"就是该步关掉的那一路负载。 */
static void power_diag_delay_ms(uint32_t ms)
{
    int64_t t0 = esp_timer_get_time();
    while ((esp_timer_get_time() - t0) < (int64_t)ms * 1000) {
#ifdef CONFIG_ESP_TASK_WDT_EN
        esp_task_wdt_reset();
#endif
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

static void power_diag_step(int idx, const char *name, uint32_t extra_ms)
{
    uint32_t ms = (uint32_t)POWER_DIAG_STEP_DELAY_MS + extra_ms;
    ESP_LOGW(TAG, "DIAG 步骤%d/9: %s —— 请记录电流 (停留 %ums)",
             idx, name, (unsigned)ms);
    power_diag_delay_ms(ms);
}

static void power_diag_run(void)
{
    ESP_LOGW(TAG, "DIAG 分步关机开始: 共 9 步, 每步停留 %dms, 屏黑后额外停留 %dms",
             POWER_DIAG_STEP_DELAY_MS, POWER_DIAG_SCREEN_OFF_HOLD_MS);

    /* 0: 运行态基线(屏幕亮) */
    power_diag_step(0, "运行态基线(屏幕亮)", 0);

    /* 1: 停播放 + 关 PA */
    audio_stop();
    audio_pa_enable(false);
    power_diag_step(1, "已停播放+关PA", 0);

    /* 2: 关背光 */
    backlight_off_for_sleep();
    power_diag_step(2, "已关背光(Q2基极=0)", 0);

    /* 3: LCD DISPOFF+SLPIN, 屏黑但 SoC 仍在跑(底盘电流) */
    lcd_sleep();
    power_diag_step(3, "LCD DISPOFF+SLPIN(屏黑, SoC仍在跑)", POWER_DIAG_SCREEN_OFF_HOLD_MS);

    /* 4: ES8311 power-down */
    audio_power_down_for_sleep();
    audio_pa_enable(false);
    power_diag_step(4, "ES8311 power-down", 0);

    /* 5: PN532 RST 拉低 */
    nfc_power_down_for_sleep();
    gpio_set_level(PIN_NFC_RST, 0);
    power_diag_step(5, "PN532 RST 拉低", 0);

    /* 6: 触摸 RST 拉低 + INT 浮空 */
    gpio_set_level(PIN_TP_RST, 0);
    gpio_hold_en(PIN_TP_RST);
    gpio_set_pull_mode(PIN_TP_INT, GPIO_FLOATING);
    power_diag_step(6, "触摸 RST 拉低/INT 浮空", 0);

    /* 7: MODEM 电源域关闭 */
    esp_err_t e_pd = esp_sleep_pd_config(ESP_PD_DOMAIN_MODEM, ESP_PD_OPTION_OFF);
    if (e_pd != ESP_OK) {
        ESP_LOGW(TAG, "MODEM 电源域关闭失败: %s", esp_err_to_name(e_pd));
    }
    power_diag_step(7, "MODEM 电源域已关", 0);

    /* 8: 输出脚钳位 */
    gpio_hold_en(PIN_PA_CTRL);
    gpio_hold_en(PIN_LCD_EN);
    gpio_deep_sleep_hold_en();
    ESP_LOGW(TAG, "DIAG 步骤8/9: 输出脚钳位(PA_CTRL=%d LCD_EN=%d TP_RST=%d NFC_RST=%d LCD_RST=%d) —— 请记录电流",
             gpio_get_level(PIN_PA_CTRL), gpio_get_level(PIN_LCD_EN),
             gpio_get_level(PIN_TP_RST), gpio_get_level(PIN_NFC_RST),
             gpio_get_level(PIN_LCD_RST));
    power_diag_delay_ms(POWER_DIAG_STEP_DELAY_MS);

    /* 唤醒源: 只留 KEY */
    gpio_set_pull_mode(PIN_KEY, GPIO_PULLUP_ONLY);
    vTaskDelay(pdMS_TO_TICKS(30));
    bool key_low = (gpio_get_level(PIN_KEY) == 0);
    if (key_low) {
        ESP_LOGW(TAG, "DIAG: KEY 仍为低, 等待释放(上限 5s)");
        int64_t t_key = esp_timer_get_time();
        while ((esp_timer_get_time() - t_key) / 1000 < 5000) {
#ifdef CONFIG_ESP_TASK_WDT_EN
            esp_task_wdt_reset();
#endif
            if (gpio_get_level(PIN_KEY) != 0) break;
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        key_low = (gpio_get_level(PIN_KEY) == 0);
    }
    uint64_t mask = key_low ? 0 : (1ULL << PIN_KEY);
    if (mask != 0) {
        if (esp_sleep_enable_ext1_wakeup(mask, ESP_EXT1_WAKEUP_ANY_LOW) == ESP_OK) {
            rtc_gpio_pullup_en(PIN_KEY);
            rtc_gpio_pulldown_dis(PIN_KEY);
        }
    }

    s_rtc_sleep_marker = 1;
    ESP_LOGW(TAG, "DIAG 步骤9/9: 进入深度睡眠 (KEY=%d, 掩码=0x%llx) —— 记录最终电流",
             gpio_get_level(PIN_KEY), (unsigned long long)mask);
    esp_deep_sleep_start();
}
#endif

void power_enter_deep_sleep(void)
{
#if POWER_DIAG_STEPWISE
    power_diag_run();   /* 不返回 */
#endif
    /* P1-12: 固定关机顺序 —— 停播放/关 PA → 关背光 → LCD 睡 → 判按键 → 深睡。
     * 原实现直接 esp_deep_sleep_start(): 用户手指仍按住 KEY 时 ext1 ANY_LOW 会立刻
     * 触发, 形成"睡-醒"循环或根本无法入睡; PA/LCD/背光也未关闭。
     * 每一步失败只记录日志, 绝不中断关机。 */
    ESP_LOGW(TAG, "关机序列开始: 停播放->关PA->关背光->LCD睡->判按键->深睡");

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

    /* 1b) 把仍由 3V3 供电的外设也停掉: PN532 / 触摸。
     * 这两项是深睡电流的大头(各自 mA 级); 唤醒后系统重启会重新初始化,
     * 不牺牲任何功能(触摸唤醒本来就关闭, 只保留 KEY)。
     * ES8311 的 power-down 放到最后(见步骤 6), 避免关机等待期间又被提示音拉起。 */
    nfc_power_down_for_sleep();
    /* CST816S 保持复位(深睡不需要它工作), 避免其正常/自动休眠电流 */
    gpio_set_level(PIN_TP_RST, 0);
    gpio_hold_en(PIN_TP_RST);
    ESP_LOGW(TAG, "关机步骤1b: NFC_RST(GPIO%d)=%d TP_RST(GPIO%d)=%d",
             PIN_NFC_RST, gpio_get_level(PIN_NFC_RST),
             PIN_TP_RST, gpio_get_level(PIN_TP_RST));

    /* 2) 关背光: 强制熄灭并锁存, 空闲定时器/触摸活动不会再把屏幕点亮 */
    backlight_off_for_sleep();
    ESP_LOGW(TAG, "关机步骤2: 背光已关, LCD_EN(GPIO%d)=%d (Q2 NPN 基极, 低=关断)",
             PIN_LCD_EN, gpio_get_level(PIN_LCD_EN));

    /* 3) LCD 休眠: DISPOFF + SLPIN, 失败只 WARN 不阻断 */
    lcd_sleep();
    ESP_LOGW(TAG, "关机步骤3: LCD 已发 DISPOFF+SLPIN, LCD_RST(GPIO%d)=%d",
             PIN_LCD_RST, gpio_get_level(PIN_LCD_RST));

    /* 3b) 深睡不需要 WiFi/BT, 显式关掉 MODEM 电源域(失败只告警) */
    esp_err_t e_pd = esp_sleep_pd_config(ESP_PD_DOMAIN_MODEM, ESP_PD_OPTION_OFF);
    if (e_pd != ESP_OK) {
        ESP_LOGW(TAG, "MODEM 电源域关闭失败: %s", esp_err_to_name(e_pd));
    }

    /* 4) ★ 唤醒脚预处理(关机可靠性的关键) ★
     * 网表事实: KEY(GPIO0, SW1/SW2) 与触摸 TP_INT(GPIO4) 都是"对地有效", 板上
     * 没有任何外部上拉。旧实现把 TP_INT 完全交给触摸驱动、深睡时不再配置该脚:
     * 一旦触摸控制器不驱动它(上电探测失败/总线异常/自身休眠), 该脚悬空会被读成
     * 低电平, 而 ext1 是 ANY_LOW 电平触发 —— 入睡瞬间立即唤醒, 表现就是
     * "APP 点关机后立刻又重启"(实际深睡只持续了微秒级)。
     * 现在睡前主动给两脚开上拉, 并按真实电平决定掩码: 只有"释放态(高)"的脚
     * 才进唤醒掩码; 已按住/被钳低的脚一律排除(否则同样会立即唤醒)。
     * 注意 KEY 保持既有自动极性用于运行期长按判定, 这里只看物理电平。 */
    gpio_set_pull_mode(PIN_KEY, GPIO_PULLUP_ONLY);
    gpio_set_pull_mode(PIN_TP_INT, GPIO_PULLUP_ONLY);
    vTaskDelay(pdMS_TO_TICKS(30));   /* 等上拉把线拉稳再采样 */

    bool key_low = (gpio_get_level(PIN_KEY) == 0);
    if (key_low) {
        ESP_LOGI(TAG, "按键仍按住/被拉低, 等待释放(上限 %d ms)", KEY_RELEASE_TIMEOUT_MS);
        int64_t t_key = esp_timer_get_time();
        while ((esp_timer_get_time() - t_key) / 1000 < KEY_RELEASE_TIMEOUT_MS) {
#ifdef CONFIG_ESP_TASK_WDT_EN
            esp_task_wdt_reset();
#endif
            if (gpio_get_level(PIN_KEY) != 0) break;
            vTaskDelay(pdMS_TO_TICKS(KEY_WAIT_POLL_MS));
        }
        key_low = (gpio_get_level(PIN_KEY) == 0);
    }

    /* 机械防抖: 刚判定释放后延长到 500ms 再复核, 避免松手瞬间的抖动/回弹在
     * 电平唤醒下立刻触发唤醒(表现为"关机后马上自己开机/闪一下")。 */
    if (!key_low) {
        vTaskDelay(pdMS_TO_TICKS(KEY_RELEASE_DEBOUNCE_MS));
        if (gpio_get_level(PIN_KEY) == 0) {
            key_low = true;
            ESP_LOGW(TAG, "按键释放后又检测到低电平, 按仍按住处理");
        }
    }

    bool tp_low = (gpio_get_level(PIN_TP_INT) == 0);
    if (key_low) {
        ESP_LOGW(TAG, "按键释放超时或仍被拉低, KEY 本次不作唤醒源");
    }
    if (tp_low) {
        ESP_LOGW(TAG, "TP_INT 当前为低(触摸控制器未驱动/仍报中断), 本次不作唤醒源");
    }
#if !POWER_WAKE_ON_TOUCH
    ESP_LOGI(TAG, "触摸唤醒已关闭(深睡只保留 KEY), 避免触摸 INT 悬空/残留中断导致入睡即醒");
#endif
    /* 触摸不参与唤醒: 采样完后去掉 TP_INT 内部上拉。
     * 触摸已在复位态, 若其 INT 被拉低, 保留上拉会经 45k 产生约 70µA 漏电。 */
    gpio_set_pull_mode(PIN_TP_INT, GPIO_FLOATING);

    /* 5) 唤醒源: 两个低有效脚统一走 ext1(ANY_LOW), 与硬件真实极性一致。
     * 掩码只收"当前为高"的脚; 若两脚都为低, 本次不设唤醒源(真正关机,
     * 只能靠复位键/USB 重新上电), 避免"睡-醒"循环或假重启。 */
    uint64_t mask = 0;
    if (!key_low) mask |= (1ULL << PIN_KEY);
#if POWER_WAKE_ON_TOUCH
    if (!tp_low)  mask |= (1ULL << PIN_TP_INT);
#endif
#if POWER_DIAG_NO_WAKE
    mask = 0;
    ESP_LOGW(TAG, "诊断模式 POWER_DIAG_NO_WAKE=1: 本次强制不设唤醒源");
#endif

    if (mask == 0) {
        ESP_LOGW(TAG, "KEY 与 TP_INT 均为低: 本次不设唤醒源, 仅能靠复位键/USB 重新上电");
    } else {
        esp_err_t e_ext1 = esp_sleep_enable_ext1_wakeup(mask, ESP_EXT1_WAKEUP_ANY_LOW);
        if (e_ext1 == ESP_OK) {
            ESP_LOGI(TAG, "唤醒源 ext1(ANY_LOW) 掩码=0x%llx (bit0=KEY bit4=TP_INT, 仅收高电平脚)",
                     (unsigned long long)mask);
        } else {
            ESP_LOGE(TAG, "ext1 唤醒源配置失败: %s (继续深睡, 只能靠复位唤醒)",
                     esp_err_to_name(e_ext1));
        }
    }

    /* 深睡期间数字域上拉失效, 必须给唤醒脚开 RTC 域上拉, 保证"松开=高"
     * (旧实现只配了 KEY, 触摸脚悬空 → 正是本 bug 的来源)。
     * 排除在掩码外的脚不配置, 避免与被外部钳低的线较劲。 */
    if (!key_low) {
        rtc_gpio_pullup_en(PIN_KEY);
        rtc_gpio_pulldown_dis(PIN_KEY);
    }
#if POWER_WAKE_ON_TOUCH
    if (!tp_low) {
        rtc_gpio_pullup_en(PIN_TP_INT);
        rtc_gpio_pulldown_dis(PIN_TP_INT);
    }
#endif

    /* 6) 输出脚钳位: 再次关 PA(并发提示音可能在关机序列中重新开过),
     *    然后 hold 住 PA/背光为低, 防止深睡期间引脚悬空导致功放自激/背光微亮。
     *    ES8311 放到这里才 power-down, 保证前面等待按键释放期间即使有提示音
     *    也不会在入睡前把 codec 重新拉起。 */
    audio_power_down_for_sleep();
    audio_pa_enable(false);
    ESP_LOGW(TAG, "深睡外设断电完成: ES8311/PN532/触摸已停, MODEM域已关, 仅 KEY 唤醒");
    gpio_hold_en(PIN_PA_CTRL);
    gpio_hold_en(PIN_LCD_EN);
    gpio_deep_sleep_hold_en();

    /* 取证: 睡前最后的实际引脚电平 + 睡标记。若 70mA 在真深睡下仍存在,
     * 这些脚必须全为 0; 若哪个为 1 就是对应器件没关断的直接证据。 */
    s_rtc_sleep_marker = 1;
    ESP_LOGW(TAG, "关机后引脚钳位状态: PA_CTRL(GPIO%d)=%d LCD_EN(GPIO%d)=%d "
             "TP_RST(GPIO%d)=%d NFC_RST(GPIO%d)=%d LCD_RST(GPIO%d)=%d (hold 已开)",
             PIN_PA_CTRL, gpio_get_level(PIN_PA_CTRL),
             PIN_LCD_EN, gpio_get_level(PIN_LCD_EN),
             PIN_TP_RST, gpio_get_level(PIN_TP_RST),
             PIN_NFC_RST, gpio_get_level(PIN_NFC_RST),
             PIN_LCD_RST, gpio_get_level(PIN_LCD_RST));

    ESP_LOGW(TAG, "进入深度睡眠 (KEY=%d TP_INT=%d, 唤醒掩码=0x%llx: %s%s)",
             gpio_get_level(PIN_KEY), gpio_get_level(PIN_TP_INT),
             (unsigned long long)mask,
             key_low ? "KEY不可用" : "KEY",
             tp_low ? " TP_INT不可用" : (key_low ? " 仅触摸" : "+触摸"));
    /* 关机是落盘点: 轮播运行期只改 RAM, 这里同步写回 NVS 一次 */
    if (app_img_flush_pending() != ESP_OK) {
        ESP_LOGW(TAG, "关机前壁纸落盘失败(继续关机)");
    }
    esp_deep_sleep_start();
    /* 不会返回 */
}

esp_sleep_wakeup_cause_t power_get_wakeup_cause(void)
{
    return esp_sleep_get_wakeup_cause();
}

void power_set_long_press_enabled(bool en)
{
    s_long_press_en = en;
}

static void power_task(void *arg)
{
    (void)arg;

    /* KEY(BOOT/GPIO0) 作为输入。 ★ 只动这一个脚 ★
     * GPIO4(TP_INT) 由 CST816S 驱动接管(int_gpio_num), 这里绝不能
     * rtc_gpio_deinit/gpio_reset_pin —— 会把触摸中断配置清掉, 实测导致
     * 触摸完全失灵; GPIO6(TP_RST)/GPIO2/3(I2C) 同理完全不碰。
     * 先 rtc_gpio_deinit + gpio_reset_pin: GPIO0 曾作为 ext1/ext0 唤醒源
     * 被切到 RTC 复用, 唤醒后若不清除, 普通 GPIO 读数和上拉都可能不生效。 */
    esp_err_t rc_deinit = rtc_gpio_deinit(PIN_KEY);
    esp_err_t rc_reset  = gpio_reset_pin(PIN_KEY);
    esp_err_t rc_dir    = gpio_set_direction(PIN_KEY, GPIO_MODE_INPUT);
    esp_err_t rc_pu     = gpio_set_pull_mode(PIN_KEY, GPIO_PULLUP_ONLY);
    ESP_LOGI(TAG, "引脚复位范围: 仅 PIN_KEY(GPIO%d), 未触碰 TP_RST(GPIO6)/TP_INT(GPIO4)/I2C(GPIO2,3) "
             "[deinit=%d reset=%d dir=%d pull=%d]",
             PIN_KEY, (int)rc_deinit, (int)rc_reset, (int)rc_dir, (int)rc_pu);

    /* 常态电平基线: 连续采样 300ms, 多数派即"未按下"的常态;
     * 按下电平 = 常态的相反值。本吧唧硬件实测常态=低、按下=高。 */
    vTaskDelay(pdMS_TO_TICKS(50));
    int hi_cnt = 0;
    for (int i = 0; i < 10; i++) {
        if (gpio_get_level(PIN_KEY) != 0) hi_cnt++;
        vTaskDelay(pdMS_TO_TICKS(30));
    }
    s_key_idle_level = (hi_cnt >= 8) ? 1 : 0;
#if PIN_KEY_ACTIVE_HIGH >= 0
    s_key_active_high = (PIN_KEY_ACTIVE_HIGH != 0);
    ESP_LOGI(TAG, "KEY 极性由宏强制: 按下=%s (常态电平=%d)", s_key_active_high ? "高" : "低", s_key_idle_level);
#else
    s_key_active_high = (s_key_idle_level == 0);
#endif
    /* 内部偏置跟随常态电平: 常态高→上拉, 常态低→下拉 */
    gpio_set_pull_mode(PIN_KEY, s_key_idle_level ? GPIO_PULLUP_ONLY : GPIO_PULLDOWN_ONLY);

    ESP_LOGI(TAG, "启动电平: KEY/GPIO0=%d TP_INT/GPIO4=%d, 基线(高电平占比 %d/10) => KEY 常态=%s, 按下=%s",
             gpio_get_level(PIN_KEY), gpio_get_level(PIN_TP_INT), hi_cnt,
             s_key_idle_level ? "高" : "低", s_key_active_high ? "高(ext0 唤醒)" : "低(ext1 唤醒)");

#ifdef CONFIG_ESP_TASK_WDT_EN
    /* 常驻任务注册看门狗: 本任务卡死则长按与闲置睡眠全部失效, 设备再也无法
     * 进入低功耗, 只能物理复位 */
    esp_task_wdt_add(NULL);
#endif

    int64_t key_start = -1;
    /* 按键"武装": 必须先观察到一次"常态(释放)"电平, 才允许进入长按计时。
     * 没有这道闸门时, 上电/唤醒瞬间若引脚还没稳定, 可能被当成"一直按着"
     * → 开机 3 秒就误关机(P1-12 复测暴露的问题)。 */
    bool key_armed = false;
    int prev_lvl = -1;

    const int lvl_active = s_key_active_high ? 1 : 0;
    const int lvl_idle   = s_key_idle_level;

    while (1) {
        int64_t now = esp_timer_get_time();
#ifdef CONFIG_ESP_TASK_WDT_EN
        esp_task_wdt_reset();
#endif
        int lvl = gpio_get_level(PIN_KEY);

        /* 电平边沿日志(永久, 只在变化时打一条): 用于核对按键真实极性,
         * 无明显按下/松开边沿即可判定接线或按键接触问题。 */
        if (lvl != prev_lvl) {
            ESP_LOGI(TAG, "KEY 电平变化: %d -> %d (常态=%d 按下=%d)",
                     prev_lvl, lvl, lvl_idle, lvl_active);
            prev_lvl = lvl;
        }

        if (lvl == lvl_idle) {
            /* 释放态: 若之前有按下, 计一次短按活动, 并武装长按闸门 */
            if (key_start >= 0) {
                backlight_mark_activity();   /* 短按 = 一次用户活动 */
            }
            key_start = -1;
            key_armed = true;
        } else if (key_armed) {
            if (key_start < 0) key_start = now;
            if (s_long_press_en && (now - key_start) / 1000 >= LONG_PRESS_MS) {
                backlight_mark_activity();   /* 重置, 防唤醒后立刻再睡 */
                power_enter_deep_sleep();
            }
        }

        /* 测试阶段约束: 只保留用户手动触发(APP 关机 / KEY 长按)进入深睡。
         * 定时闲置睡眠、低电自动睡眠等自动逻辑一律不启用 —— 原"闲置 N 分钟
         * 自动睡眠"分支已移除, 避免演示/测试过程中设备自己睡过去。 */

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

    /* 唤醒后首次启动, 记录原因(可用于日志/恢复)。用 WARN: LOGI 被编译掉 */
    s_rtc_boot_cnt++;
    ESP_LOGW(TAG, "RTC 启动计数=%lu, 上次睡标记=%lu (1=上电前由本固件进入过深睡; "
             "关机后若计数持续增长=反复唤醒/重启, 不增长=一直停在深睡)",
             (unsigned long)s_rtc_boot_cnt, (unsigned long)s_rtc_sleep_marker);
    s_rtc_sleep_marker = 0;
    esp_sleep_wakeup_cause_t cause = power_get_wakeup_cause();
    if (cause == ESP_SLEEP_WAKEUP_EXT1) {
        uint64_t bits = esp_sleep_get_ext1_wakeup_status();
        ESP_LOGW(TAG, "从深度睡眠唤醒 (ext1), 唤醒脚位=0x%llx (bit0=KEY, bit4=TP_INT)",
                 (unsigned long long)bits);
    } else if (cause == ESP_SLEEP_WAKEUP_EXT0) {
        ESP_LOGW(TAG, "从深度睡眠唤醒 (ext0), 按键 KEY/GPIO0 高电平");
    } else if (cause == ESP_SLEEP_WAKEUP_UNDEFINED) {
        ESP_LOGW(TAG, "冷启动 (非深度睡眠唤醒)");
    } else {
        ESP_LOGW(TAG, "启动, 唤醒原因=%d", cause);
    }

    /* 历史遗留键清理: 旧固件的"自动休眠"设置已废弃(该功能早已不存在),
     * 开机删除一次, 避免残留无效配置误导排查。 */
    {
        nvs_handle_t h;
        if (nvs_open("config", NVS_READWRITE, &h) == ESP_OK) {
            (void)nvs_erase_key(h, "sleep_min");
            (void)nvs_commit(h);
            nvs_close(h);
        }
    }

    BaseType_t r = xTaskCreate(power_task, "power", 2560, NULL, 4, NULL);
    if (r != pdPASS) {
        ESP_LOGE(TAG, "电源任务创建失败");
        return;
    }
    ESP_LOGI(TAG, "电源管理已启动 (仅手动关机: KEY 长按 %dms / APP 关机; 自动睡眠已禁用)",
             LONG_PRESS_MS);}
