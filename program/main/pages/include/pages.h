#include "esp_err.h"
#include "lvgl.h"

void app_wifi_page_open(void);
void app_wifi_page_close(void);
void pages_worker_init(void);   /* P4.1: pages 后台 worker 池(须在首次 app_img_change/gallery 前调用) */
/* ---------- 通用 overlay 安全关闭 (P1-07) ----------
 * 从对象自身的 LV_EVENT_GESTURE/CLICKED 回调里关闭 overlay 时必须走这里:
 * 内部先摘句柄再 lv_indev_reset + lv_obj_delete_async, 禁止在事件回调中同步 lv_obj_del。
 * 重复调用安全(第二次直接返回 false)。 */
bool ui_overlay_close_async(lv_obj_t **p);
void app_gallery_open(void);
void app_gallery_close(void);
void app_gallery_apply(void);
bool app_gallery_is_open(void);
bool app_gallery_handle_gesture(lv_dir_t dir);
void app_settings_page_open(void);
void app_settings_page_close(void);
void ui_home_ui_set_visible(bool visible);
bool ui_home_ui_is_visible(void);
void ui_home_ui_toggle_visible(void);
esp_err_t nvs_change_img(char *imgname);
void app_img_change();

/* ---- 轮播"仅 RAM"切图 + 关键时刻落盘 ----
 * 自动轮播期间只更新内存中的当前壁纸名(不写 NVS); 关闭轮播/熄屏/关机/手动
 * 切换时调用 flush 把最后一张写回 NVS。 */
esp_err_t app_img_set_current_ram(const char *name);
esp_err_t app_img_flush_pending(void);        /* 同步: 关机等必须完成的场景 */
void app_img_flush_pending_async(void);       /* 异步: UI 回调里用, 不阻塞 LVGL */

/* ---- 壁纸轮播(设置页可开关/设间隔/顺序或随机) ---- */
void app_slideshow_init(void);              /* 开机初始化(读取 NVS 并启动定时器, 须在 LVGL 线程) */
void ui_home_wallpaper_next(bool random);   /* 切到下一张/随机一张壁纸(内部走 worker, 不阻塞 LVGL) */
void pwm_init();
void ui_apply_round_clip(void);

/* ---- 统一提示(错误 / 空状态 / 临时 toast) ---- */
void ui_toast(const char *msg);
/* 跨线程安全版本: worker/esp_timer/BTC 等非 LVGL 线程必须用这个(P1-06)。
 * 消息在内部 strdup, 调用后无需释放; 若已在 LVGL 线程则同步直接创建。 */
void ui_toast_async(const char *msg);
void ui_show_error(const char *title, const char *msg);

/* ---- 顶部状态指示条(时间/WiFi/BLE/NFC/SD) ---- */
void ui_status_bar_create(void);
void ui_status_bar_update(void);
void ui_status_bar_set_visible(bool visible);

/** @brief 设置主题强调色(BLE 配置 cmd 3): 持久化并实时应用到状态栏底色 */
void ui_theme_accent_set(uint8_t r, uint8_t g, uint8_t b);

/* ---- BLE 连接管理页(点状态条 BT 进入: 连接态/对端MAC/断开) ---- */
void ui_ble_page_open(void);
void ui_ble_page_close(void);
bool ui_ble_page_is_open(void);

/* ---- 视频播放页 + 控制条 ---- */
void ui_video_page_open(void);
void ui_video_page_close(void);
bool ui_video_page_is_open(void);

/* ---- 语音对话状态浮层(聆听/思考/播报 + 字幕) ---- */
void ui_voice_set_state(int state, const char *text);
void ui_voice_show(void);
void ui_voice_hide(void);

/* ---- 关于/设备信息页(固件版本/MAC/IP/SD/堆/运行时长) ---- */
void ui_about_page_open(void);
void ui_about_page_close(void);
bool ui_about_page_is_open(void);

/* ---- NFC 设置页(状态+映射+重载) ---- */
void ui_nfc_page_open(void);
void ui_nfc_page_close(void);
bool ui_nfc_page_is_open(void);

/* 首页手势: 上/下滑切换壁纸(持久化 NVS), 左滑打开功能列表(main.c UI 初始化时调用一次) */
void ui_home_gesture_init(void);

/* 功能列表页(首页左滑进入, 右滑返回; 原首页快捷按钮全部收编于此) */
void ui_funclist_open(void);

/** @brief 非 LVGL 线程安全版 lv_async_call(内部持 lvgl_port_lock 入队)。
 *  @return true=已入队(arg 所有权转移给回调); false=入队失败(调用方须自行释放 arg) */
bool ui_async_call(lv_async_cb_t cb, void *arg);
void ui_funclist_close(void);
bool ui_funclist_is_open(void);

/* ---- NFC 卡片绑定页(N3: 触摸屏直接绑定卡片到动作) ---- */
void ui_nfc_page_open_bind(void);
void ui_nfc_page_close_bind(void);
void ui_nfc_page_open_bind_result(void);
bool ui_nfc_page_is_open_bind(void);
