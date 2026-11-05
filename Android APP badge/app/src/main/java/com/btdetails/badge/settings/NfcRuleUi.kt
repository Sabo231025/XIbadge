package com.btdetails.badge.settings

import com.btdetails.badge.BleProtocol

// ==================== NFC 映射规则编辑器辅助 ====================

/** 规则类型（用于列表徽章显示） */
internal enum class NfcRuleKind(val label: String) {
    PLAIN("普通"), COUNT("计数"), CAROUSEL("轮播"), WHEN("时段"), OTHER("高级")
}

/** 单条规则的 UI 展示信息（不参与协议） */
internal data class NfcRuleUi(val kind: NfcRuleKind, val uid: String, val summary: String)

/** 解析单行规则用于列表概览展示 */
internal fun classifyNfcRule(line: String): NfcRuleUi {
    val t = line.trim()
    val fields = t.split(',')
    return when {
        t.startsWith("COUNT:") -> {
            val head = fields.firstOrNull() ?: t
            val uid = head.removePrefix("COUNT:").substringBeforeLast(':')
            val n = head.substringAfterLast(':')
            NfcRuleUi(NfcRuleKind.COUNT, uid, "第 $n 次 → ${fields.getOrNull(1) ?: "?"}")
        }
        t.startsWith("CAROUSEL:") -> {
            val uid = (fields.firstOrNull() ?: t).removePrefix("CAROUSEL:")
            val imgs = fields.getOrNull(1) ?: ""
            NfcRuleUi(NfcRuleKind.CAROUSEL, uid, "轮播 ${imgs.split('|').size} 图 → $imgs")
        }
        t.startsWith("WHEN:") -> {
            val uid = (fields.firstOrNull() ?: t).removePrefix("WHEN:")
            NfcRuleUi(NfcRuleKind.WHEN, uid,
                "${fields.getOrNull(1) ?: "?"} 白天 ${fields.getOrNull(2) ?: "?"} / 夜间 ${fields.getOrNull(3) ?: "?"}")
        }
        t.startsWith("COMBO:") || t.startsWith("RANDOM:") || t.startsWith("CHAIN:") ->
            NfcRuleUi(NfcRuleKind.OTHER, t.substringBefore(',').substringAfter(':'),
                t.take(42) + if (t.length > 42) "…" else "")
        else -> NfcRuleUi(NfcRuleKind.PLAIN, fields.firstOrNull() ?: "",
            "→ ${fields.getOrNull(1)?.takeIf { it.isNotBlank() } ?: "?"}")
    }
}

/** UID 段的统一 HEX 正则（预编译，避免逐行校验时反复构造） */
private val NFC_UID_HEX_RE = Regex("[0-9A-Fa-f]+")

/**
 * CHAIN 动作串校验。格式与固件 `nfc_action.c` 的 chain 解析对齐：
 * `;` 分隔步骤，步骤为 `op=arg` 或无参 `op`，串内禁止逗号。
 * 只校验"参数是文件名"的 op（img/gif/video），其余数值/文本类参数交给固件按宽松规则解析，
 * 避免把固件本就接受的写法（如 beep=440、bright=）误判为非法。
 * 未知 op 不报错：固件对其静默忽略，新增 op 时不需要同步改 APP。
 */
private fun validateChainSteps(seq: String): String? {
    val steps = seq.split(';').map { it.trim() }.filter { it.isNotEmpty() }
    if (steps.isEmpty()) return "CHAIN 至少需要一个动作 (如 img=a.jpg;delay=3000)"
    for (step in steps) {
        val eq = step.indexOf('=')
        if (eq < 0) continue  // gifstop / cancel / stop 等无参动作
        val op = step.substring(0, eq).trim()
        val arg = step.substring(eq + 1).trim()
        val isFileOp = op.equals("img", true) || op.equals("gif", true) || op.equals("video", true)
        if (isFileOp && arg.isNotEmpty() && !BleProtocol.isFilenameSafe(arg)) {
            return "CHAIN $op 文件名非法: $arg"
        }
    }
    return null
}

/** 单行规则校验，返回 null 表示通过；写回前逐行调用，挡住格式错误避免固件端整批规则失效 */
internal fun validateNfcRuleLine(line: String): String? {
    val t = line.trim()
    if (t.isEmpty()) return null
    // 与固件 parse 保持一致：'#' 开头为注释行，整行忽略。
    // 设备自带 nfc_map.txt 模板前 20 余行均为注释，若不跳过，读取后原样写回会在第一行被拦截。
    if (t.startsWith("#")) return null
    val f = t.split(',')
    if (f.size < 2) return "至少需要 UID 与 IMG 两个逗号分隔字段"
    val head = f[0]
    val prefixes = listOf("COUNT:", "COMBO:", "CAROUSEL:", "WHEN:", "RANDOM:", "CHAIN:")
    // 提取真实 UID 段并校验 HEX。COMBO 为 "UID1+UID2" 组合地址，必须按 '+' 拆成两段分别校验，
    // 否则 "04AA+04BB" 会被整串判为非 HEX —— 这是合法 COMBO 规则永远无法写回的直接原因（P1-01）。
    val rawUid = when {
        head.startsWith("COUNT:") -> head.removePrefix("COUNT:").substringBeforeLast(':')
        head.startsWith("WHEN:") -> head.removePrefix("WHEN:")
        prefixes.any { head.startsWith(it) } -> head.substringAfter(':')
        else -> head
    }
    if (head.startsWith("COMBO:")) {
        val uids = rawUid.split('+')
        // 固件只支持两张卡的组合（首个 '+' 前为 UID1，其余整体为 UID2），故必须恰好两段且均为 HEX
        if (uids.size != 2 || uids.any { !NFC_UID_HEX_RE.matches(it) }) {
            return "COMBO UID 应为两个 HEX，用 + 连接 (如 04AA+04BB)"
        }
    } else if (rawUid.isNotEmpty() && !NFC_UID_HEX_RE.matches(rawUid)) {
        return "UID 应为 HEX 字符 (如 04A1B2C3)"
    }
    // COUNT 计数应为正整数
    if (head.startsWith("COUNT:")) {
        val n = head.removePrefix("COUNT:").substringAfterLast(':')
        if (n.toIntOrNull() == null || n.toInt() < 1) return "COUNT 计数应为正整数 (COUNT:UID:N)"
    }
    // WHEN 时段窗口格式
    if (head.startsWith("WHEN:")) {
        val w = f.getOrNull(1) ?: return "缺少时段字段 HH-HH"
        val m = Regex("(\\d{1,2})-(\\d{1,2})").matchEntire(w) ?: return "时段格式应为 HH-HH (如 9-18)"
        val (a, b) = m.destructured
        if (a.toInt() !in 0..23 || b.toInt() !in 0..23) return "时段小时应在 0-23"
    }
    // CHAIN 第二字段是 "k=v;k=v" 动作串（固件要求串内不含逗号），不能套用通用的
    // "文件名 / SCREEN" 列位校验，否则整串会被当作文件名而误杀（P1-01）。
    if (head.startsWith("CHAIN:")) {
        if (f.size != 2) return "CHAIN 动作串不能含逗号，步骤请用分号分隔"
        return validateChainSteps(f[1])
    }
    // 文件名字段合法性（轮播 IMG 含 | 分隔需拆开逐个校验）
    val nameFields: List<String?> = if (head.startsWith("WHEN:")) {
        listOf(f.getOrNull(2), f.getOrNull(3), f.getOrNull(8))
    } else {
        listOf(f.getOrNull(1), f.getOrNull(2), f.getOrNull(6), f.getOrNull(9))
    }
    for (n in nameFields) {
        if (n.isNullOrEmpty()) continue
        if (n.split('|').any { it.isNotEmpty() && !BleProtocol.isFilenameSafe(it) }) return "文件名非法: $n"
    }
    // SCREEN 字段取值
    val screen = f.getOrNull(if (head.startsWith("WHEN:")) 5 else 3) ?: ""
    if (screen.isNotEmpty() && screen !in listOf("HOME", "GALLERY", "NONE")) {
        return "SCREEN 仅支持 HOME/GALLERY/NONE"
    }
    return null
}
