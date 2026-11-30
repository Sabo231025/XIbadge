#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "nfc/include/nfc.h"   /* ndef_record_t */

/**
 * @brief 初始化 NFC 卡片动作分发
 *
 * 注册卡片检测回调并启动 NFC 轮询任务。检测到卡片后, 根据 UID 映射表执行:
 *   1. 切换显示图片
 *   2. 播放提示音
 *   3. 跳转界面
 *   4. 播放特定视频
 *
 * 映射表格式(/sdcard/nfc_map.txt, CSV):
 *   普通规则: UID,IMG,SOUND(0/1),SCREEN(NONE/HOME/GALLERY),VIDEO(0/1),VIDEOFILE[,AUDIO,BRIGHT,STAY_MS,JUMP_IMG]
 *   计数规则: COUNT:UID:N,IMG,SOUND,SCREEN,VIDEO,VIDEOFILE[,AUDIO,BRIGHT,STAY_MS,JUMP_IMG]  (第 N 次刷同一卡才触发)
 *   组合规则: COMBO:UID1+UID2,IMG,SOUND,SCREEN,VIDEO,VIDEOFILE[,AUDIO,BRIGHT,STAY_MS,JUMP_IMG] (依次刷两张卡触发)
 *   轮播规则: CAROUSEL:UID,IMG1|IMG2|IMG3,...[,SOUND,SCREEN,VIDEO,VIDEOFILE,AUDIO,BRIGHT,STAY_MS,JUMP_IMG] (每次刷该卡切换下一张图)
 *   随机规则: RANDOM:UID,IMG1|IMG2|IMG3,...,SOUND,SCREEN,VIDEO,VIDEOFILE[,AUDIO,BRIGHT,STAY_MS,JUMP_IMG] (每次等概率选一个动作)
 *   时段规则: WHEN:UID,HH1-HH2,IMG_DAY,IMG_NIGHT,SOUND,SCREEN,VIDEO,VIDEOFILE[,AUDIO,BRIGHT,STAY_MS,JUMP_IMG]
 *   动作链:   CHAIN:UID,SEQ(以 ';' 分隔的步骤, 如 img=foo.jpg;delay=3000;video=bar.avi)
 *
 * 空 UID 行为未知卡默认动作。文件缺失时自动写入模板并回落到内置默认动作。
 * 扩展字段(7-10)全部可选: AUDIO(音频文件名)/BRIGHT(0-100)/STAY_MS(长贴阈值,默认1500)/JUMP_IMG(停留期内切换到的图片)
 *
 * GIF 动态壁纸: IMG 字段以 .gif 结尾时(不区分大小写), 刷卡后把该 GIF 作为循环播放的
 * 动态壁纸显示(上限 3MB / 480x480), 不再走 JPEG 壁纸链路。GIF 不写 NVS, 重启后回到上一张
 * JPEG 壁纸。CHAIN 里可用 gif=xxx.gif 显式加载、gifstop 停止; img=xxx.gif 等价。
 *
 * 须在 nfc_init() 之后调用。
 */
void nfc_action_init(void);

/**
 * @brief 取消当前正在进行的刷卡动作(视频 / GIF 动态壁纸 / 音频), 幂等。
 * @details 卡片贴上即触发, 动作可能在结束前就想掐掉(例如长音频/视频)。
 *          三路并行收尾: video_play_stop() + gif_wallpaper_stop() + audio_stop()。
 *          未播放时调用是安全的空操作, 故可在任意时刻调用。
 */
void nfc_action_cancel_current(void);

/**
 * @brief 新规则接管前的取消: 只停视频 / 音频, 保留 GIF 展示层。
 * @details 供"刷卡 / APP 手动触发"使用。它们紧接着会按规则分发动作:
 *          - 规则是 GIF: gif_wallpaper_show() 直接复用现有展示层, 不触发 LVGL
 *            整屏重绘(GIF 模式下拆层会让 LVGL 重绘壁纸约 600ms 纯 CPU, 与音频
 *            抢核时可达数秒, 期间新 GIF 拿不到 LVGL 锁 -> 黑屏);
 *          - 规则是 JPEG / 视频: execute_action()/nfc_play_video() 内部各自调用
 *            gif_wallpaper_stop() 真正拆除;
 *          - 规则只有音频/提示音: GIF 壁纸保持(与"卡离场不撤销媒体"一致)。
 */
void nfc_action_cancel_for_next_rule(void);

/**
 * @brief 重新从 SD 卡加载 nfc_map.txt 映射表 (热重载, 无需重启)
 * @return 加载到的规则条数; <0 表示文件缺失/失败(已回落默认动作)。
 */
int nfc_action_reload(void);

/** @brief 当前已加载的映射规则条数 */
int nfc_action_count(void);

/* ==================== N2: 组合/计数/轮播 ==================== */

/**
 * @brief 按 UID 手动执行规则 (BLE 0x1204, APP 无卡调试/联调用)
 * @details 与真实刷卡共用同一套规则查找与动作分发, 命中后执行 IMG/SOUND/AUDIO/
 *          VIDEO/SCREEN/BRIGHT/COMBO/CHAIN 全部动作, CHAIN 按时间轴跑完;
 *          与刷卡一样先取消当前动作(最新动作接管)。
 *          差异(有意为之): 不置"卡片在场"状态、不触发离场逻辑、不写刷卡计数/
 *          组合记忆/打卡日志; COUNT 规则命中即执行(不受次数门槛限制)。
 *          组合规则必须显式传 "UID1+UID2" (没有"上次刷卡"可用)。
 * @param uid_hex 8/14/20 位十六进制 UID, 或 "UID1+UID2" 组合串 (ASCII)
 * @return ESP_OK=已开始执行; ESP_ERR_INVALID_ARG=格式非法; ESP_ERR_NOT_FOUND=未命中规则
 */
esp_err_t nfc_action_execute_uid(const char *uid_hex);

/**
 * @brief 仅校验 UID 格式与规则是否存在, 不执行任何动作 (BLE 0x1204 同步阶段用)
 * @details 只做字符串处理 + 锁内查表, 栈开销小, 可在 BLE/GATTS 回调上下文安全调用。
 *          真正的执行必须交给 nfc_post_manual_uid() → nfc_card 任务。
 * @return ESP_OK=格式合法且命中规则; ESP_ERR_INVALID_ARG=格式非法; ESP_ERR_NOT_FOUND=未命中
 */
esp_err_t nfc_action_check_uid(const char *uid_hex);


/** @brief 重置所有刷卡计数与组合记忆(不重新加载文件) */
void nfc_action_reset_counters(void);

/** @brief 获取指定卡片的累计刷卡次数 */
int nfc_action_get_swipe_count(const char *uid_hex);

/** @brief 最近一次触发组合规则的卡片对(调试/显示用), 返回 false=无组合记录 */
bool nfc_action_get_last_combo(char *out_uid1, char *out_uid2, size_t buf_size);

/* ==================== N1: NDEF 内容/停留计时/打卡日志 ==================== */

/** @brief 最近一次刷卡读到的 NDEF 内容; 返回是否有 NDEF 数据(非 NDEF 卡返回 false, out 内容无定义) */
bool nfc_action_get_last_ndef(ndef_record_t *out);

/**
 * @brief 最近一次刷卡的停留时长(毫秒)
 * @return 0 = 卡片未在场, 否则为已累计在场毫秒数
 */
uint32_t nfc_action_last_stay_ms(void);

/**
 * @brief 打卡日志(写到 /sdcard/nfc_punch.log)
 * @details 日志为 CSV: ISO 时间戳,UID 十六进制,NDEF 摘要,规则命中类型
 * @param uid_hex      卡片 UID
 * @param ndef_summary NDEF 文本首 40 字节或 ""
 * @param rule_type    命中的规则分类名(如 "NORMAL"/"COUNT"/"COMBO"/"RANDOM"/"WHEN"/"CHAIN"/"NDEF_FALLBACK")
 * @return ESP_OK 写入成功
 */
esp_err_t nfc_punch_log_append(const char *uid_hex, const char *ndef_summary, const char *rule_type);

/**
 * @brief 打卡日志条目数
 * @return 条目数, <0 代表日志不存在
 */
int nfc_punch_log_count(void);

/**
 * @brief 读取打卡日志指定行(0 = 最旧, -1 = 最新) 到出参; 返回 false 越界
 */
bool nfc_punch_log_read(int idx, char *out_line, size_t line_size);

/** @brief 清空打卡日志 */
esp_err_t nfc_punch_log_clear(void);

/* ==================== N3: UI 编辑映射 ==================== */

/** 规则类型 */
typedef enum {
    RULE_NORMAL_N3 = 0,
    RULE_COUNT_N3,
    RULE_COMBO_N3,
    RULE_CAROUSEL_N3,
    RULE_RANDOM_N3,
    RULE_WHEN_N3,
    RULE_CHAIN_N3,
} rule_type_n3_t;

/**
 * @brief 添加/替换任意规则并持久化到 nfc_map.txt (N2 扩展通用版, 支持 7 种规则)
 * @param type              规则类型 (RULE_*_N3)
 * @param uid_hex           卡片 UID(十六进制), NULL=默认规则
 * @param uid_hex2          组合规则第二张卡 UID, 其他类型传 NULL
 * @param count_target      计数规则目标次数, 其他类型传 0
 * @param image             图片文件名 (NORMAL/COUNT/WHEN 的白天图)
 * @param carousel_images   RANDOM/CAROUSEL 用 "img1|img2|..."
 * @param audio_file        扩展字段: 音频文件名
 * @param jump_img          扩展字段: 长贴彩蛋图片
 * @param img_night         WHEN 规则: 时段外图片
 * @param brightness        扩展字段: 亮度 0-100 (-1 不设置)
 * @param stay_ms           扩展字段: 长贴阈值毫秒 (-1 默认 1500)
 * @param when_hh1          WHEN 规则: 起始小时 0-23 (-1 未设置)
 * @param when_hh2          WHEN 规则: 结束小时 0-23 (-1 未设置)
 * @param chain_seq         CHAIN 规则: "img=foo.jpg;delay=1000;video=bar.avi"
 * @param sound             是否播 beep 提示音
 * @param screen            "NONE"/"HOME"/"GALLERY"
 * @param video             是否触发视频
 * @param video_file        视频文件名
 */
esp_err_t nfc_action_add_rule_ext(rule_type_n3_t type,
                                  const char *uid_hex, const char *uid_hex2,
                                  int count_target,
                                  const char *image,
                                  const char *carousel_images,
                                  const char *audio_file,
                                  const char *jump_img,
                                  const char *img_night,
                                  int brightness, int stay_ms,
                                  int when_hh1, int when_hh2,
                                  const char *chain_seq,
                                  bool sound, const char *screen,
                                  bool video, const char *video_file);

/** 6 字段兼容版本(等同于 add_rule_ext(RULE_NORMAL_N3,...)扩展字段传 NULL/-1) */
esp_err_t nfc_action_add_rule(const char *uid_hex, const char *image,
                               bool sound, const char *screen,
                               bool video, const char *video_file);

/**
 * @brief 删除指定 UID 的映射规则并持久化 (仅删除 RULE_NORMAL 的旧行为)
 * @param uid_hex 卡片 UID(大写十六进制), NULL=删除默认规则
 * @return ESP_OK 成功; ESP_ERR_NOT_FOUND 未找到
 */
esp_err_t nfc_action_del_rule(const char *uid_hex);

/** @brief 获取指定 UID 的规则到输出参数(扩展版本, 10 字段+type); 返回 true=找到 */
bool nfc_action_get_rule_ext(const char *uid_hex,
                              char *out_image, size_t img_size,
                              bool *out_sound,
                              char *out_screen, size_t scr_size,
                              bool *out_video,
                              char *out_video_file, size_t vf_size,
                              char *out_audio_file, size_t af_size,
                              int *out_brightness,
                              int *out_stay_ms,
                              char *out_jump_img, size_t ji_size,
                              char *out_chain_seq, size_t cs_size,
                              rule_type_n3_t *out_type);

/** 6 字段兼容版本 */
bool nfc_action_get_rule(const char *uid_hex, char *out_image, size_t img_size,
                          bool *out_sound, char *out_screen, size_t scr_size,
                          bool *out_video, char *out_video_file, size_t vf_size);

/** @brief 列出所有规则的 UID(用于 UI 列表显示)
 *  @param out_uids  输出缓冲, 每个 UID 最多 20 字节, 以 NULL 结束
 *  @param max_count 最多返回多少个 UID
 *  @return 实际返回的 UID 数量 */
int nfc_action_list_uids(char out_uids[][20], int max_count);

/* ---- 卡片捕获(用于 UI 绑定流程) ---- */

/**
 * @brief 进入捕获模式: 下一次刷卡不执行动作, 而是回调返回 UID + 可选 NDEF 内容
 * @param cb 捕获到 UID 时调用(在 NFC 任务上下文, 不可阻塞)。ndef 可为 NULL 表示卡无 NDEF。
 */
typedef void (*nfc_capture_cb_t)(const char *uid_hex, const ndef_record_t *ndef);

void nfc_action_start_capture_ext(nfc_capture_cb_t cb);
/** 旧签名(不关心 NDEF 内容时使用, 等价于 start_capture_ext + 忽略 ndef 参数) */
void nfc_action_start_capture(void (*cb)(const char *uid_hex));

/** @brief 退出捕获模式, 恢复正常刷卡动作 */
void nfc_action_stop_capture(void);

/* ---- NDEF 写入辅助(UI 绑定页「写壁纸」「写自定义 URL」按钮用) ---- */

/**
 * @brief 将当前壁纸文件名以 NDEF Text 形式写入当前已在场的卡片
 * @details 写入流程 (UI 侧): 保持卡片在场 → 调用本函数 → ntag_write_page 循环间隔 10ms
 *          依赖: 必须先有一次成功的 ndef_read 才能确保卡仍在场, 该函数内部会再次做一次 CC 校验
 * @param text 要写入的 NDEF Text 内容(通常是图片文件名或 URL 文本; 若要写 URI 请用 nfc_action_write_ndef_uri)
 */
esp_err_t nfc_action_write_ndef_text(const char *text);
esp_err_t nfc_action_write_ndef_uri(const char *uri);

