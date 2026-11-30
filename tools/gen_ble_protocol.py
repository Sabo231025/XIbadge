#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""电子吧唧 BLE 协议双端常量生成器。

单一真源: tools/ble_protocol.json
生成目标:
  1. program/main/ble/include/ble_protocol.h                    (固件 C 头文件)
  2. Android APP badge/app/src/main/java/com/btdetails/badge/BleProtocolGen.kt (Kotlin 常量)

用法:
  python tools/gen_ble_protocol.py            # 按默认相对路径生成
  python tools/gen_ble_protocol.py --check    # CI 模式: 重新生成并比对, 有差异则退出码 1

协议修改流程: 只改 ble_protocol.json -> 运行本脚本 -> 编译两端。禁止手改生成文件。
"""
import json
import os
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(ROOT, "tools", "ble_protocol.json")
OUT_C = os.path.join(ROOT, "program", "main", "ble", "include", "ble_protocol.h")
OUT_KT = os.path.join(ROOT, "Android APP badge", "app", "src", "main", "java",
                      "com", "btdetails", "badge", "BleProtocolGen.kt")

C_HEADER = """\
/* =====================================================================
 * 本文件由 tools/gen_ble_protocol.py 从 tools/ble_protocol.json 自动生成。
 * !!! 禁止手动修改 !!! 协议变更请改 ble_protocol.json 后重新生成。
 * 与 APP 端 BleProtocolGen.kt 严格同步 (协议版本: v{version})。
 * ===================================================================== */
#pragma once

#ifdef __cplusplus
extern "C" {{
#endif

/* ---- 基本信息 ---- */
#define BLE_PROTO_VERSION      "v{version}"
#define BLE_DEVICE_NAME        "{device_name}"

/* ---- 服务/特征 UUID (16-bit) ---- */"""
C_FOOTER = """
#ifdef __cplusplus
}
#endif
"""

KT_HEADER = """\
@file:Suppress("unused", "MemberVisibilityCanBePrivate")

package com.btdetails.badge

import java.util.UUID

/**
 * 本文件由 tools/gen_ble_protocol.py 从 tools/ble_protocol.json 自动生成。
 * !!! 禁止手动修改 !!! 协议变更请改 ble_protocol.json 后重新生成。
 * 与固件 program/main/ble/include/ble_protocol.h 严格同步 (协议版本: v{version})。
 *
 * 帧构建逻辑(非常量)见 [BleProtocol]。
 */
object BleProtocolGen {{
"""
KT_FOOTER = """\
}
"""


def parse_num(s):
    """'0x0B00' / 16000 -> int"""
    return int(s, 16) if isinstance(s, str) and s.lower().startswith("0x") else int(s)


def c_hex(v):
    if v <= 0xFF:
        return f"0x{v:02X}"
    if v <= 0xFFFF:
        return f"0x{v:04X}"
    return f"0x{v:X}"


def gen_c(p):
    L = [C_HEADER.format(version=p["protocol_version"], device_name=p["device_name"])]
    for name, svc in p["services"].items():
        suuid = parse_num(svc["uuid"])
        cname = name.upper()
        if suuid == 0x2902:
            L.append(f"#define BLE_CCC_UUID           {c_hex(suuid)}   /* CCC 描述符 */")
            continue
        L.append(f"#define {cname}_SERVICE_UUID   {c_hex(suuid)}")
        if "inst_id" in svc:
            L.append(f"#define {cname}_SERVICE_INSTID {svc['inst_id']}")
        for ch, cuuid in svc.get("chars", {}).items():
            L.append(f"#define {cname}_{ch.upper()}_UUID      {c_hex(parse_num(cuuid))}")
        L.append("")
    img, voi, med = p["image"], p["voice"], p["media"]
    vst, ai = p["voice_stream"], p["ai"]
    w, t = p["wifi_cfg"], p["time_sync"]
    cfg, cat = p["config"], p["notify_categories"]
    ned = p["nfc_edit_errs"]
    nch = p["nfc_chunk"]
    nex = p["nfc_exec"]
    L += [
        "/* ---- 图传协议 ---- */",
        f"#define IMG_TYPE_HEADER        {c_hex(parse_num(img['type_header']))}   /* 头包首字节 */",
        f"#define IMG_HDR_LEGACY_SIZE    {img['header_legacy_size']}   /* 旧版头包(无 flags)总长 */",
        f"#define IMG_HDR_V13_SIZE       {img['header_v13_size']}   /* v1.3 头包(type+flags+name+len)总长 */",
        f"#define IMG_HDR_FLAGS_RESUME   {img['header_flags_resume']}   /* 头包 flags bit0: APP 支持断点续传 */",
        f"#define IMG_TYPE_SWITCH        {c_hex(parse_num(img['type_switch']))}   /* 编辑包: 切换显示 */",
        f"#define IMG_TYPE_DELETE        {c_hex(parse_num(img['type_delete']))}   /* 编辑包: 删除 */",
        f"#define IMG_TYPE_LIST          {c_hex(parse_num(img['type_list']))}   /* 编辑包: 请求 SD 文件列表(mtu 内分片回传) */",
        f"#define IMG_TYPE_READ          {c_hex(parse_num(img['type_read']))}   /* 编辑包: 打开读会话 / 数据帧首字节 */",
        f"#define IMG_TYPE_READ_ACK      {c_hex(parse_num(img['type_read_ack']))}   /* APP 回执: 读帧 ACK [0xF4][seq][status][0] */",
        f"#define IMG_READ_OVERHEAD      {img['read_overhead']}   /* 读帧固定开销: type+seq+flags+offset4+len2+crc4 */",
        f"#define IMG_READ_CHUNK_MAX     {img['read_chunk_max']}   /* 单帧 payload 上限 */",
        f"#define IMG_READ_FLAG_LAST     {img['read_flag_last']}   /* bit0: 末帧 */",
        f"#define IMG_READ_ERR_FLAG      {img['read_err_flag']}   /* bit7: 错误帧, 低 7 位为错误码 */",
        f"#define IMG_READ_ERR_NOT_FOUND {img['read_err_not_found']}",
        f"#define IMG_READ_ERR_OPEN      {img['read_err_open']}   /* 打开失败/忙/是目录 */",
        f"#define IMG_READ_ERR_TOO_BIG   {img['read_err_too_big']}",
        f"#define IMG_READ_ERR_SD        {img['read_err_sd']}   /* SD 不可用/读失败 */",
        f"#define IMG_READ_ACK_OK        {img['read_ack_ok']}",
        f"#define IMG_READ_ACK_CRC       {img['read_ack_crc']}   /* CRC 或序号错, 需重发 */",
        f"#define IMG_READ_ACK_ABORT     {img['read_ack_abort']}   /* APP 中止会话 */",
        f"#define IMG_DEL_OK             {img['delete_ok']}",
        f"#define IMG_DEL_NOT_FOUND      {img['delete_not_found']}",
        f"#define IMG_DEL_BUSY           {img['delete_busy']}   /* 正在播放/正在读/正在上传 */",
        f"#define IMG_DEL_FAILED         {img['delete_failed']}",
        f"#define IMG_DEL_IS_DIR         {img['delete_is_dir']}   /* 目标是目录, 拒绝删除 */",
        f"#define IMG_TYPE_CRC           {c_hex(parse_num(img['type_crc']))}   /* CRC 尾包/结果 notify 魔数 */",
        f"#define IMG_FILENAME_MAX       {img['filename_max']}   /* 头包文件名字段(不含 NUL) */",
        f"#define IMG_EDIT_NAME_MAX      {img['edit_filename_max']}   /* 编辑包文件名字段(不含 NUL) */",
        f"#define IMG_HDR_SIZE           {img['header_size']}   /* 头包总长 */",
        f"#define IMG_EDIT_SIZE          {img['edit_packet_size']}   /* 编辑包总长 */",
        f"#define IMG_MAX_SIZE           {img['max_size']}   /* 图片上限 5MB */",
        f"#define IMG_CRC_TIMEOUT_MS     {img['crc_timeout_ms']}   /* 等 CRC 尾包超时 */",
        f"#define IMG_RES_OK             {img['result_ok']}",
        f"#define IMG_RES_CRC_MISMATCH   {img['result_crc_mismatch']}",
        f"#define IMG_RES_WRITE_FAILED   {img['result_write_failed']}",
        f"#define IMG_RES_INCOMPLETE     {img['result_incomplete']}",
        f"#define IMG_RES_OVERFLOW       {img['result_overflow']}",
        f"#define IMG_RES_SEQ_ERROR      {img['result_seq_error']}",
        f"#define IMG_RES_NO_CRC         {img['result_no_crc']}",
        f"#define IMG_RES_EXT_UNSUPPORTED {img['result_ext_unsupported']}",
        f"#define IMG_RES_RESUME         {img['result_resume']}   /* 通知 APP 断点续传, offset 4B LE 随后 */",
        "",
        "/* ---- 语音协议 ---- */",
        f"#define VOICE_MAGIC            {c_hex(parse_num(voi['magic']))}   /* 'V''A' 小端 */",
        f"#define VOICE_HDR_SIZE         {voi['hdr_size']}",
        f"#define VOICE_UPLINK_SR        {voi['uplink_sample_rate']}",
        f"#define VOICE_UPLINK_CH        {voi['uplink_channels']}",
        f"#define VOICE_DOWNLINK_SR      {voi['downlink_sample_rate']}",
        f"#define VOICE_DOWNLINK_CH      {voi['downlink_channels']}",
        f"#define VOICE_MAX_PAYLOAD      {voi['max_payload']}   /* MTU 512 - 3B notify 头 */",
        f"#define VOICE_RX_BUF_CAP       {voi['rx_buffer_max']}   /* 下行重组缓冲上限 1MB */",
        "",
        "/* ---- AI 对话流式语音 0x0C01/0x0C02 (v1.6) ---- */",
        f"#define VS_MAGIC0              {c_hex(parse_num(vst['magic0']))}   /* 'V' */",
        f"#define VS_MAGIC1              {c_hex(parse_num(vst['magic1']))}   /* 'S', 与旧 VA(0x41) 区分 */",
        f"#define VS_HDR_SIZE            {vst['hdr_size']}   /* magic 2 + session 4 + seq 2 + flags + len 2 + sr 2 + ch + codec + rsv */",
        f"#define VS_FLAG_FIRST          {vst['flag_first']}   /* bit0 本句首帧 */",
        f"#define VS_FLAG_LAST           {vst['flag_last']}   /* bit1 本句末帧 */",
        f"#define VS_SAMPLE_RATE         {vst['sample_rate']}",
        f"#define VS_CHANNELS            {vst['channels']}",
        f"#define VS_CODEC_PCM16         {vst['codec_pcm16']}",
        f"#define VS_MAX_PAYLOAD         {vst['max_payload']}   /* MTU 512 - 3B ATT - 16B VS 头 */",
        f"#define AI_TURN_MAX_MS         {vst['turn_max_ms']}   /* 单句上限 30s */",
        f"#define AI_TURN_MAX_BYTES      {vst['turn_max_bytes']}   /* 单句上限 960KB */",
        "",
        "/* ---- AI 会话 0x0C03 ai_ctrl / 0x0C04 ai_state (v1.6) ---- */",
        f"#define AI_MSG_HDR_SIZE        {ai['msg_hdr_size']}   /* [type 1B][len 1B] */",
        f"#define AI_PAYLOAD_MAX         {ai['payload_max']}",
        *[f"#define AI_CTRL_{k.upper():<14} {c_hex(parse_num(v))}" for k, v in ai["ctrl"].items()],
        *[f"#define AI_STATE_{k.upper():<14} {c_hex(parse_num(v))}" for k, v in ai["state"].items()],
        *[f"#define AI_MODE_{k.upper():<15} {v}" for k, v in ai["mode"].items()],
        *[f"#define AI_PHASE_{k.upper():<14} {v}" for k, v in ai["phase"].items()],
        *[f"#define AI_ACK_{k.upper():<16} {v}" for k, v in ai["session_ack_reason"].items()],
        *[f"#define AI_SESSION_END_{k.upper():<8} {v}" for k, v in ai["session_end_reason"].items()],
        *[f"#define AI_SPEECH_END_{k.upper():<9} {v}" for k, v in ai["speech_end_reason"].items()],
        *[f"#define AI_TTS_END_{k.upper():<12} {v}" for k, v in ai["tts_end_reason"].items()],
        *[f"#define AI_BARGE_{k.upper():<13} {v}" for k, v in ai["barge_trigger"].items()],
        *[f"#define AI_ERR_{k.upper():<15} {v}" for k, v in ai["err"].items()],
        f"#define AI_THINK_TIMEOUT_MS    {ai['think_timeout_ms']}",
        f"#define AI_SPEAK_STALL_MS      {ai['speak_stall_ms']}",
        f"#define AI_CAPTURE_TAIL_MS     {ai['capture_tail_ms']}",
        "",
        "/* ---- 媒体控制 ---- */",
        f"#define MEDIA_CMD_PLAY         {c_hex(parse_num(med['cmd_play']))}",
        f"#define MEDIA_CMD_PLAY_AUDIO   {c_hex(parse_num(med['cmd_play_audio']))}   /* 播放 SD 卡 WAV 音频 */",
        f"#define MEDIA_CMD_STOP         {c_hex(parse_num(med['cmd_stop']))}",
        f"#define MEDIA_CTRL_SIZE        {med['ctrl_size']}",
        "",
        "/* ---- NFC 编辑错误码 0x1200 ---- */",
        f"#define NFCEDIT_ERR_OK           {ned['err_ok']}",
        f"#define NFCEDIT_ERR_PATH         {ned['err_path']}   /* 文件不在白名单 */",
        f"#define NFCEDIT_ERR_TOO_BIG      {ned['err_too_big']}   /* 内容超 64KB */",
        f"#define NFCEDIT_ERR_SD           {ned['err_sd']}   /* SD 打开/写入失败 */",
        f"#define NFCEDIT_ERR_RELOAD       {ned['err_reload']}   /* 写入后规则热重载失败 */",
        f"#define NFCEDIT_ERR_FRAME        {ned['err_frame']}   /* 帧格式非法 */",
        f"#define NFCEDIT_ERR_BUSY         {ned['err_busy']}   /* 上一次文件任务未完成 */",
        f"#define NFCEDIT_ERR_TIMEOUT      {ned['err_timeout']}   /* 分片会话整帧超时 */",
        f"#define NFCEDIT_ERR_SEQ          {ned['err_seq']}   /* 分片乱序/丢片/重复 */",
        f"#define NFCEDIT_ERR_NO_SESSION   {ned['err_no_session']}   /* 无重组会话却收到 seq>0 */",
        f"#define NFCEDIT_ERR_VER          {ned['err_ver']}   /* 分片版本不支持 */",
        f"#define NFCEDIT_ERR_OVERFLOW     {ned['err_overflow']}   /* 总长/累计长度越界 */",
        f"#define NFCEDIT_ERR_NO_RULE      {ned['err_no_rule']}   /* 未命中任何规则 */",
        f"#define NFCEDIT_ERR_BAD_UID      {ned['err_bad_uid']}   /* uid_hex 格式非法 */",
        f"#define NFCEDIT_ERR_TAG          {ned['err_tag']}   /* 写卡内唯一 ID 失败(卡不在场/不可写) */",
        "",
        "/* ---- NFC 0x1202 分片写入 v1 (v1.4) ---- */",
        f"#define NFC_CHUNK_MAGIC0       {c_hex(parse_num(nch['magic0']))}   /* 'B' */",
        f"#define NFC_CHUNK_MAGIC1       {c_hex(parse_num(nch['magic1']))}   /* '1' */",
        f"#define NFC_CHUNK_VER          {nch['ver']}",
        f"#define NFC_CHUNK_HDR_SIZE     {nch['hdr_size']}   /* magic 2B + ver + flags + session 2B + seq 2B + total 4B + chunk_len 2B */",
        f"#define NFC_CHUNK_FLAG_LAST    {nch['flag_last']}   /* bit0 末片 */",
        f"#define NFC_CHUNK_FLAG_ABORT   {nch['flag_abort']}   /* bit1 APP 主动放弃 */",
        f"#define NFC_CHUNK_MAX_TOTAL    {nch['max_total']}   /* 重组上限 = 4+64+4+65536, 与 NFC_EDIT_WRITE_BUF_CAP 一致 */",
        f"#define NFC_CHUNK_TIMEOUT_MS   {nch['timeout_ms']}   /* 单帧总超时(从 seq=0 起算) */",
        f"#define BLE_CAP_NFC_CHUNK      {nch['cap_bit']}   /* 0x1001 dev_info JSON 'ble_caps' bit0 */",
        "",
        "/* ---- NFC 0x1204 按 UID 执行规则 (v1.5) ---- */",
        f"#define NFC_EXEC_UID_MAX       {nex['uid_hex_max']}   /* 单个 UID 的十六进制长度上限 (10 字节 UID) */",
        f"#define NFC_EXEC_SEP           '{nex['combo_sep']}'   /* COMBO 双 UID 分隔符 */",
        f"#define NFC_EXEC_PAYLOAD_MAX   {nex['payload_max']}   /* 写入值总长上限 = 20 + 1 + 20 */",
        "",
        "/* ---- WiFi 配置 ---- */",
        f"#define WIFI_SSID_MAX          {w['ssid_max']}",
        f"#define WIFI_PWD_MAX           {w['password_max']}",
        f"#define WIFI_CFG_MAX           {w['packet_max']}",
        "",
        "/* ---- 时间同步 ---- */",
        f"#define TIME_SYNC_MIN_TS       {t['min_ts']}ULL",
        f"#define TIME_SYNC_MAX_TS       {t['max_ts']}ULL",
        "",
        "/* ---- 设备配置 0x1400 ---- */",
        f"#define CFG_CMD_BRIGHTNESS     {cfg['cmd_brightness']}",
        f"#define CFG_CMD_ROTATION       {cfg['cmd_rotation']}",
        f"#define CFG_CMD_THEME          {cfg['cmd_theme']}",
        f"#define CFG_CMD_REFRESH        {cfg['cmd_refresh']}",
        f"#define CFG_CMD_POWER_OFF      {cfg['cmd_power_off']}",
        f"#define CFG_CMD_REBOOT         {cfg['cmd_reboot']}",
        f"#define CFG_CMD_BEEP           {cfg['cmd_beep']}",
        f"#define CFG_CMD_READ_FW_VER    {cfg['cmd_read_fw_version']}",
        f"#define CFG_CMD_VOLUME         {cfg['cmd_volume']}",
        f"#define CFG_CMD_BACKLIGHT      {cfg['cmd_backlight']}",
        f"#define CFG_CMD_TIME_FORMAT    {cfg['cmd_time_format']}",
        f"#define CFG_CMD_SLEEP_TIMEOUT  {cfg['cmd_sleep_timeout']}",
        f"#define CFG_HDR_SIZE           {cfg['header_size']}",
        f"#define CFG_PAYLOAD_MAX        {cfg['payload_max']}",
        f"#define CFG_MAX_SIZE           {cfg['max_size']}",
        "",
        "/* ---- 通知类别 ---- */",
        *[f"#define NOTIFY_CAT_{k.upper():<10} {v}" for k, v in cat.items()],
    ]
    L.append(C_FOOTER)
    return "\n".join(L)


def gen_kt(p):
    L = [KT_HEADER.format(version=p["protocol_version"])]
    L.append("    /** 设备 BLE 广播名称 */")
    L.append(f'    const val DEVICE_NAME: String = "{p["device_name"]}"')
    L.append("")
    L.append("    // ================== 服务/特征 UUID ==================")
    for name, svc in p["services"].items():
        suuid = parse_num(svc["uuid"])
        if suuid == 0x2902:
            continue
        kname = "".join(w.capitalize() for w in name.split("_"))
        L.append(f"    val SERVICE_{kname.upper()}: UUID = short128({c_hex(suuid)})")
        for ch, cuuid in svc.get("chars", {}).items():
            cu = parse_num(cuuid)
            L.append(f"    val CHAR_{kname.upper()}_{ch.upper()}: UUID = short128({c_hex(cu)})")
    L.append("    val DESC_CCC: UUID = short128(0x2902)            // CCC 描述符")
    L.append("")
    L.append("    /**")
    L.append("     * 16-bit UUID → 128-bit UUID (蓝牙 SIG 基础 UUID 扩展)。")
    L.append("     * LSB 用十进制补码表示 0x800000805F9B34FB, 避免 Long 字面量溢出。")
    L.append("     */")
    L.append("    fun short128(short: Int): UUID {")
    L.append("        val hi = 0x00000000_0000_1000L or ((short.toLong() and 0xFFFFL) shl 32)")
    L.append("        val lo = -9223371485494954757L")
    L.append("        return UUID(hi, lo)")
    L.append("    }")
    L.append("")
    L.append("    /** 从 128-bit 形式的 16-bit UUID 中还原短 UUID 值 (能力集上报用) */")
    L.append("    fun shortOf(uuid: UUID): Int = ((uuid.mostSignificantBits shr 32) and 0xFFFF).toInt()")
    L.append("")
    img, voi, med = p["image"], p["voice"], p["media"]
    vst, ai = p["voice_stream"], p["ai"]
    w, t = p["wifi_cfg"], p["time_sync"]
    cfg, cat = p["config"], p["notify_categories"]
    ned = p["nfc_edit_errs"]
    nch = p["nfc_chunk"]
    nex = p["nfc_exec"]
    L += [
        "    // ================== 图传协议 ==================",
        f"    const val IMG_TYPE_HEADER: Int = {parse_num(img['type_header'])}",
        f"    const val IMG_HDR_LEGACY_SIZE: Int = {img['header_legacy_size']}   // 旧版头包(无 flags)总长",
        f"    const val IMG_HDR_V13_SIZE: Int = {img['header_v13_size']}   // v1.3 头包(type+flags+name+len)总长",
        f"    const val IMG_HDR_FLAGS_RESUME: Int = {img['header_flags_resume']}   // 头包 flags bit0: 支持断点续传",
        f"    const val IMG_TYPE_SWITCH: Int = {parse_num(img['type_switch'])}",
        f"    const val IMG_TYPE_DELETE: Int = {parse_num(img['type_delete'])}",
        f"    const val IMG_TYPE_LIST: Int = {parse_num(img['type_list'])}   // 文件列表请求(mtu 内分片回传)",
        f"    const val IMG_TYPE_READ: Int = {parse_num(img['type_read'])}   // 打开读会话 / 数据帧首字节",
        f"    const val IMG_TYPE_READ_ACK: Int = {parse_num(img['type_read_ack'])}   // 读帧 ACK [0xF4][seq][status][0]",
        f"    const val IMG_READ_OVERHEAD: Int = {img['read_overhead']}",
        f"    const val IMG_READ_CHUNK_MAX: Int = {img['read_chunk_max']}",
        f"    const val IMG_READ_FLAG_LAST: Int = {img['read_flag_last']}",
        f"    const val IMG_READ_ERR_FLAG: Int = {img['read_err_flag']}",
        f"    const val IMG_READ_ERR_NOT_FOUND: Int = {img['read_err_not_found']}",
        f"    const val IMG_READ_ERR_OPEN: Int = {img['read_err_open']}",
        f"    const val IMG_READ_ERR_TOO_BIG: Int = {img['read_err_too_big']}",
        f"    const val IMG_READ_ERR_SD: Int = {img['read_err_sd']}",
        f"    const val IMG_READ_ACK_OK: Int = {img['read_ack_ok']}",
        f"    const val IMG_READ_ACK_CRC: Int = {img['read_ack_crc']}",
        f"    const val IMG_READ_ACK_ABORT: Int = {img['read_ack_abort']}",
        f"    const val IMG_DEL_OK: Int = {img['delete_ok']}",
        f"    const val IMG_DEL_NOT_FOUND: Int = {img['delete_not_found']}",
        f"    const val IMG_DEL_BUSY: Int = {img['delete_busy']}",
        f"    const val IMG_DEL_FAILED: Int = {img['delete_failed']}",
        f"    const val IMG_DEL_IS_DIR: Int = {img['delete_is_dir']}",
        f"    const val IMG_TYPE_CRC: Int = {parse_num(img['type_crc'])}",
        f"    const val IMG_FILENAME_MAX: Int = {img['filename_max']}",
        f"    const val IMG_EDIT_NAME_MAX: Int = {img['edit_filename_max']}",
        f"    const val IMG_HDR_SIZE: Int = {img['header_size']}",
        f"    const val IMG_EDIT_SIZE: Int = {img['edit_packet_size']}",
        f"    const val IMG_MAX_SIZE: Int = {img['max_size']}          // 图片上限 5MB",
        f"    const val IMG_CRC_TIMEOUT_MS: Long = {img['crc_timeout_ms']}L",
        f"    const val IMG_RES_OK: Int = {img['result_ok']}",
        f"    const val IMG_RES_CRC_MISMATCH: Int = {img['result_crc_mismatch']}",
        f"    const val IMG_RES_WRITE_FAILED: Int = {img['result_write_failed']}",
        f"    const val IMG_RES_INCOMPLETE: Int = {img['result_incomplete']}",
        f"    const val IMG_RES_OVERFLOW: Int = {img['result_overflow']}",
        f"    const val IMG_RES_SEQ_ERROR: Int = {img['result_seq_error']}",
        f"    const val IMG_RES_NO_CRC: Int = {img['result_no_crc']}",
        f"    const val IMG_RES_EXT_UNSUPPORTED: Int = {img['result_ext_unsupported']}",
        f"    const val IMG_RES_RESUME: Int = {img['result_resume']}       // 断点续传, offset 4B LE 随后",
        "",
        "    // ================== 语音协议 ==================",
        f"    const val VOICE_MAGIC: Int = {parse_num(voi['magic'])}      // 'V'(0x56) 'A'(0x41) 小端",
        f"    const val VOICE_HDR_SIZE: Int = {voi['hdr_size']}",
        f"    const val VOICE_UPLINK_SR: Int = {voi['uplink_sample_rate']}",
        f"    const val VOICE_UPLINK_CH: Int = {voi['uplink_channels']}",
        f"    const val VOICE_DOWNLINK_SR: Int = {voi['downlink_sample_rate']}",
        f"    const val VOICE_DOWNLINK_CH: Int = {voi['downlink_channels']}",
        f"    const val VOICE_RX_BUFFER_MAX: Int = {voi['rx_buffer_max']}  // 下行重组缓冲上限 1MB",
        "",
        "    // ================== AI 对话流式语音 0x0C01/0x0C02 (v1.6) ==================",
        f"    const val VS_MAGIC0: Int = {parse_num(vst['magic0'])}   // 'V'",
        f"    const val VS_MAGIC1: Int = {parse_num(vst['magic1'])}   // 'S', 与旧 VA(0x41) 区分",
        f"    const val VS_HDR_SIZE: Int = {vst['hdr_size']}",
        f"    const val VS_FLAG_FIRST: Int = {vst['flag_first']}   // bit0 本句首帧",
        f"    const val VS_FLAG_LAST: Int = {vst['flag_last']}   // bit1 本句末帧",
        f"    const val VS_SAMPLE_RATE: Int = {vst['sample_rate']}",
        f"    const val VS_CHANNELS: Int = {vst['channels']}",
        f"    const val VS_CODEC_PCM16: Int = {vst['codec_pcm16']}",
        f"    const val VS_MAX_PAYLOAD: Int = {vst['max_payload']}   // MTU 512 - 3B ATT - 16B VS 头",
        f"    const val AI_TURN_MAX_MS: Long = {vst['turn_max_ms']}L",
        f"    const val AI_TURN_MAX_BYTES: Int = {vst['turn_max_bytes']}",
        "",
        "    // ================== AI 会话 0x0C03 ai_ctrl / 0x0C04 ai_state (v1.6) ==================",
        f"    const val AI_MSG_HDR_SIZE: Int = {ai['msg_hdr_size']}   // [type 1B][len 1B]",
        f"    const val AI_PAYLOAD_MAX: Int = {ai['payload_max']}",
        *[f"    const val AI_CTRL_{k.upper()}: Int = {parse_num(v)}" for k, v in ai["ctrl"].items()],
        *[f"    const val AI_STATE_{k.upper()}: Int = {parse_num(v)}" for k, v in ai["state"].items()],
        *[f"    const val AI_MODE_{k.upper()}: Int = {v}" for k, v in ai["mode"].items()],
        *[f"    const val AI_PHASE_{k.upper()}: Int = {v}" for k, v in ai["phase"].items()],
        *[f"    const val AI_ACK_{k.upper()}: Int = {v}" for k, v in ai["session_ack_reason"].items()],
        *[f"    const val AI_SESSION_END_{k.upper()}: Int = {v}" for k, v in ai["session_end_reason"].items()],
        *[f"    const val AI_SPEECH_END_{k.upper()}: Int = {v}" for k, v in ai["speech_end_reason"].items()],
        *[f"    const val AI_TTS_END_{k.upper()}: Int = {v}" for k, v in ai["tts_end_reason"].items()],
        *[f"    const val AI_BARGE_{k.upper()}: Int = {v}" for k, v in ai["barge_trigger"].items()],
        *[f"    const val AI_ERR_{k.upper()}: Int = {v}" for k, v in ai["err"].items()],
        f"    const val AI_THINK_TIMEOUT_MS: Long = {ai['think_timeout_ms']}L",
        f"    const val AI_SPEAK_STALL_MS: Long = {ai['speak_stall_ms']}L",
        f"    const val AI_CAPTURE_TAIL_MS: Long = {ai['capture_tail_ms']}L",
        "",
        "    // ================== 媒体控制 ==================",
        f"    const val MEDIA_CMD_PLAY: Int = {parse_num(med['cmd_play'])}",
        f"    const val MEDIA_CMD_PLAY_AUDIO: Int = {parse_num(med['cmd_play_audio'])}  // 播放 SD 卡 WAV 音频",
        f"    const val MEDIA_CMD_STOP: Int = {parse_num(med['cmd_stop'])}",
        f"    const val MEDIA_CTRL_SIZE: Int = {med['ctrl_size']}",
        "",
        "    // ================== NFC 编辑错误码 0x1200 ==================",
        f"    const val NFCEDIT_ERR_OK: Int = {ned['err_ok']}",
        f"    const val NFCEDIT_ERR_PATH: Int = {ned['err_path']}  // 文件不在白名单",
        f"    const val NFCEDIT_ERR_TOO_BIG: Int = {ned['err_too_big']}  // 内容超 64KB",
        f"    const val NFCEDIT_ERR_SD: Int = {ned['err_sd']}  // SD 打开/写入失败",
        f"    const val NFCEDIT_ERR_RELOAD: Int = {ned['err_reload']}  // 写入后规则热重载失败",
        f"    const val NFCEDIT_ERR_FRAME: Int = {ned['err_frame']}  // 帧格式非法",
        f"    const val NFCEDIT_ERR_BUSY: Int = {ned['err_busy']}  // 上一次文件任务未完成",
        f"    const val NFCEDIT_ERR_TIMEOUT: Int = {ned['err_timeout']}  // 分片会话整帧超时",
        f"    const val NFCEDIT_ERR_SEQ: Int = {ned['err_seq']}  // 分片乱序/丢片/重复",
        f"    const val NFCEDIT_ERR_NO_SESSION: Int = {ned['err_no_session']}  // 无重组会话却收到 seq>0",
        f"    const val NFCEDIT_ERR_VER: Int = {ned['err_ver']}  // 分片版本不支持",
        f"    const val NFCEDIT_ERR_OVERFLOW: Int = {ned['err_overflow']}  // 总长/累计长度越界",
        f"    const val NFCEDIT_ERR_NO_RULE: Int = {ned['err_no_rule']}  // 未命中任何规则",
        f"    const val NFCEDIT_ERR_BAD_UID: Int = {ned['err_bad_uid']}  // uid_hex 格式非法",
        f"    const val NFCEDIT_ERR_TAG: Int = {ned['err_tag']}  // 写卡内唯一 ID 失败(卡不在场/不可写)",
        "",
        "    // ================== NFC 0x1202 分片写入 v1 (v1.4) ==================",
        f"    const val NFC_CHUNK_MAGIC0: Int = {parse_num(nch['magic0'])}   // 'B'",
        f"    const val NFC_CHUNK_MAGIC1: Int = {parse_num(nch['magic1'])}   // '1'",
        f"    const val NFC_CHUNK_VER: Int = {nch['ver']}",
        f"    const val NFC_CHUNK_HDR_SIZE: Int = {nch['hdr_size']}",
        f"    const val NFC_CHUNK_FLAG_LAST: Int = {nch['flag_last']}   // bit0 末片",
        f"    const val NFC_CHUNK_FLAG_ABORT: Int = {nch['flag_abort']}   // bit1 APP 主动放弃",
        f"    const val NFC_CHUNK_MAX_TOTAL: Int = {nch['max_total']}",
        f"    const val NFC_CHUNK_TIMEOUT_MS: Long = {nch['timeout_ms']}L",
        f"    const val BLE_CAP_NFC_CHUNK: Int = {nch['cap_bit']}   // dev_info JSON 'ble_caps' bit0",
        "",
        "    // ================== NFC 0x1204 按 UID 执行规则 (v1.5) ==================",
        f"    const val NFC_EXEC_UID_MAX: Int = {nex['uid_hex_max']}   // 单个 UID 十六进制长度上限",
        f"    const val NFC_EXEC_SEP: Char = '{nex['combo_sep']}'   // COMBO 双 UID 分隔符",
        f"    const val NFC_EXEC_PAYLOAD_MAX: Int = {nex['payload_max']}   // 写入值总长上限",
        "",
        "    // ================== WiFi 配置 ==================",
        f"    const val WIFI_SSID_MAX: Int = {w['ssid_max']}",
        f"    const val WIFI_PWD_MAX: Int = {w['password_max']}",
        f"    const val WIFI_CFG_MAX: Int = {w['packet_max']}",
        "",
        "    // ================== 时间同步 ==================",
        f"    const val TIME_SYNC_MIN_TS: Long = {t['min_ts']}L",
        f"    const val TIME_SYNC_MAX_TS: Long = {t['max_ts']}L",
        "",
        "    // ================== 设备配置 0x1400 ==================",
        f"    const val CONFIG_CMD_BRIGHTNESS_SET: Int = {cfg['cmd_brightness']}",
        f"    const val CONFIG_CMD_ROTATION_SET: Int = {cfg['cmd_rotation']}",
        f"    const val CONFIG_CMD_THEME_SET: Int = {cfg['cmd_theme']}",
        f"    const val CONFIG_CMD_REFRESH_SET: Int = {cfg['cmd_refresh']}",
        f"    const val CONFIG_CMD_POWER_OFF: Int = {cfg['cmd_power_off']}",
        f"    const val CONFIG_CMD_REBOOT: Int = {cfg['cmd_reboot']}",
        f"    const val CONFIG_CMD_BEEP: Int = {cfg['cmd_beep']}",
        f"    const val CONFIG_CMD_READ_FW_VERSION: Int = {cfg['cmd_read_fw_version']}",
        f"    const val CONFIG_CMD_VOLUME_SET: Int = {cfg['cmd_volume']}",
        f"    const val CONFIG_CMD_BACKLIGHT_SET: Int = {cfg['cmd_backlight']}",
        f"    const val CONFIG_CMD_TIME_FORMAT_SET: Int = {cfg['cmd_time_format']}",
        f"    const val CONFIG_CMD_SLEEP_TIMEOUT_SET: Int = {cfg['cmd_sleep_timeout']}",
        f"    const val CONFIG_HEADER_SIZE: Int = {cfg['header_size']}",
        f"    const val CONFIG_PAYLOAD_MAX: Int = {cfg['payload_max']}",
        f"    const val CONFIG_MAX_SIZE: Int = {cfg['max_size']}",
        "",
        "    // ================== 通知类别 ==================",
        *[f"    const val NOTIFY_CAT_{k.upper():<8}: Int = {v}" for k, v in cat.items()],
    ]
    L.append(KT_FOOTER)
    return "\n".join(L)


def main():
    with open(SRC, "r", encoding="utf-8") as f:
        p = json.load(f)
    c_text, kt_text = gen_c(p), gen_kt(p)
    check = "--check" in sys.argv
    failed = False
    for path, text, desc in ((OUT_C, c_text, "C"), (OUT_KT, kt_text, "Kotlin")):
        if os.path.exists(path):
            with open(path, "r", encoding="utf-8") as f:
                cur = f.read()
            if cur == text:
                print(f"[OK] {desc} 生成物已是最新: {path}")
                continue
            if check:
                print(f"[DIFF] {desc} 生成物过期: {path}")
                failed = True
                continue
        if check:
            print(f"[MISS] {desc} 生成物不存在: {path}")
            failed = True
            continue
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w", encoding="utf-8", newline="\n") as f:
            f.write(text)
        print(f"[GEN] {desc} -> {path}")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
