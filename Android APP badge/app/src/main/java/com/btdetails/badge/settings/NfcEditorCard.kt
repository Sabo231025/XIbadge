package com.btdetails.badge.settings

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.selection.SelectionContainer
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Delete
import androidx.compose.material.icons.outlined.PlayArrow
import androidx.compose.material.icons.outlined.SmartButton
import androidx.compose.material3.Button
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.FilterChip
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.Stable
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateMapOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.btdetails.badge.BleProtocol
import com.btdetails.badge.BleService
import com.btdetails.badge.ui.components.CardItem
import com.btdetails.badge.ui.components.CollapsibleGroupHeader
import com.btdetails.badge.ui.components.FilterSearchField
import com.btdetails.badge.ui.theme.BadgeSizes
import com.btdetails.badge.ui.theme.BadgeSpacing
import com.btdetails.badge.ui.theme.extendedColors
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow

/** 固件尚未实现的功能, 对应的 16-bit 服务短 UUID */
private val CAP_NFC_EDIT = BleProtocol.shortOf(BleProtocol.SERVICE_NFC_EDIT)

/**
 * ▶ 执行结果 → UI 状态（纯函数，便于单测）。
 * 返回 null 表示"还没有结果"，此时保持 busy 不动，由 6s 超时兜底。
 * 任何失败都必须复位 busy 并给出可见文案，否则就是"点了没反应"。
 */
internal data class NfcExecUiState(val busy: Boolean, val lineIdx: Int, val status: String)

internal fun reduceNfcExecResult(r: Result<Unit>?): NfcExecUiState? = r?.let {
    it.fold(
        onSuccess = {
            // 0 只代表"已命中并开始执行"，长 CHAIN 不会立即结束
            NfcExecUiState(
                busy = false, lineIdx = -1,
                status = "▶️ 已触发（固件已命中规则并开始执行；长 CHAIN 会继续运行）"
            )
        },
        onFailure = { e ->
            NfcExecUiState(busy = false, lineIdx = -1, status = "❌ ${e.message ?: "执行失败"}")
        }
    )
}

/** 生成 4~20 位 HEX 的唯一 ID（用于写进卡内 NDEF，区分同 UID 的克隆卡） */
private fun randomHexId(len: Int): String {
    val chars = "0123456789ABCDEF"
    return buildString { repeat(len) { append(chars.random()) } }
}

/**
 * NFC 编辑器页面内状态(原先分散在 SettingsPage 各 remember 变量中, 集中到一个类)。
 * 仅承载 UI 输入与操作进度, 不参与协议。
 */
@Stable
internal class NfcEditorState {
    var mapText by mutableStateOf("")
    var captureBusy by mutableStateOf(false)
    var readBusy by mutableStateOf(false)
    var writeBusy by mutableStateOf(false)
    var lastStatus by mutableStateOf("等待操作")

    // ── v1.5 按 UID 执行规则 ──
    var execBusy by mutableStateOf(false)
    var execLineIdx by mutableIntStateOf(-1)   // 正在执行的行号(-1=无)

    // ── 快速添加规则表单状态 ──
    var formOpen by mutableStateOf(false)
    var fKind by mutableIntStateOf(0)          // 0普通 1计数 2轮播 3时段
    var fUid by mutableStateOf("")
    var fCount by mutableStateOf("3")
    var fWindow by mutableStateOf("9-18")
    var fImg by mutableStateOf("")             // 普通/计数=图片; 轮播=多图|分隔; 时段=白天图
    var fNightImg by mutableStateOf("")        // 时段=夜间图
    var fAudio by mutableStateOf("")
    var fScreen by mutableIntStateOf(0)        // 0不跳 1HOME 2GALLERY
    var advOpen by mutableStateOf(false)       // 高级 CSV 编辑折叠
}

/**
 * A9 NFC 映射编辑器 (最小闭环 Phase 2: 抓卡→UID 回显 / 读 nfc_map.txt 预览 / 写回后校验)
 */
@Composable
internal fun NfcEditorCard(
    ble: BleService?,
    connected: Boolean,
    unsupported: (Int) -> Boolean,
    phoneNfc: PhoneNfcState,
) {
    val extendedColor = extendedColors()
    val st = remember { NfcEditorState() }
    // 规则列表：搜索词 + 分组展开态（key = kind_<类型> / invalid）
    var ruleQuery by remember { mutableStateOf("") }
    val ruleExpanded = remember { mutableStateMapOf<String, Boolean>() }

    CardItem(
        Icons.Outlined.SmartButton,
        "NFC 映射编辑器",
        desc = if (unsupported(CAP_NFC_EDIT))
            "当前固件未暴露 NFC 编辑服务(0x1200)，需先升级固件（file_read/file_write/capture_uid 三特征缺一不可）"
        else if (connected)
            "远程编辑 SD 卡 nfc_map.txt：抓卡填 UID、读取预览、编辑后写回，固件自动热重载"
        else "连接吧唧设备后自动按固件能力启用/禁用"
    ) {
        val nfcAvailable = connected && !unsupported(CAP_NFC_EDIT)
        // 三路结构化结果订阅
        val capturedUid by (ble?.nfcCapturedUid
            ?: remember { MutableStateFlow<String?>(null) }).collectAsState()
        val nfcReadResult by (ble?.nfcReadResult
            ?: remember { MutableStateFlow<Result<ByteArray>?>(null) }).collectAsState()
        val nfcWriteResult by (ble?.nfcWriteResult
            ?: remember { MutableStateFlow<Result<Unit>?>(null) }).collectAsState()
        val nfcExecResult by (ble?.nfcExecResult
            ?: remember { MutableStateFlow<Result<Unit>?>(null) }).collectAsState()



        // 请求抓卡 → 等结果
        LaunchedEffect(capturedUid, st.captureBusy) {
            if (!st.captureBusy) return@LaunchedEffect
            val uid = capturedUid
            if (uid != null) {
                st.captureBusy = false
                if (uid.isEmpty()) {
                    st.lastStatus = "❌ 抓卡命令下发失败"
                } else {
                    st.fUid = uid  // 自动填入快速添加表单, 免去手动复制
                    st.formOpen = true
                    st.lastStatus = if (uid.length == 16)
                        "🎴 抓到卡：卡内唯一 ID=$uid，已填入表单"
                    else
                        "🎴 抓到卡 UID=$uid。这批卡 UID 相同，建议点「生成唯一 ID」再点「写入这张卡」"
                }
            }
        }
        // 读 nfc_map.txt
        LaunchedEffect(nfcReadResult, st.readBusy) {
            if (!st.readBusy) return@LaunchedEffect
            val r = nfcReadResult ?: return@LaunchedEffect
            st.readBusy = false
            r.onSuccess { bytes ->
                st.mapText = bytes.toString(Charsets.UTF_8)
                st.lastStatus = "📄 读取成功 (${bytes.size} B)，共 ${st.mapText.lineSequence().filterNot { it.isBlank() }.count()} 条非空规则"
            }.onFailure {
                st.lastStatus = "❌ 读取失败: ${it.message}"
            }
        }
        // 写 nfc_map.txt
        LaunchedEffect(nfcWriteResult, st.writeBusy) {
            if (!st.writeBusy) return@LaunchedEffect
            val r = nfcWriteResult ?: return@LaunchedEffect
            st.writeBusy = false
            r.onSuccess {
                st.lastStatus = "✅ 写入成功，固件已自动 nfc_action_reload() 热重载，无需重启吧唧"
            }.onFailure {
                st.lastStatus = "❌ 写入失败: ${it.message}"
            }
        }
        // 手机写卡结果（本地 NDEF 写入，不再经 BLE tag_id.txt）
        LaunchedEffect(phoneNfc.writeStatus) {
            phoneNfc.writeStatus?.let { st.lastStatus = it }
        }
        // v1.5 按 UID 执行 → 等 [0xFD][code]
        LaunchedEffect(nfcExecResult, st.execBusy) {
            if (!st.execBusy) return@LaunchedEffect
            val next = reduceNfcExecResult(nfcExecResult) ?: return@LaunchedEffect
            st.execBusy = next.busy
            st.execLineIdx = next.lineIdx
            st.lastStatus = next.status
        }
        /* 超时兜底（P2-04）：以下场景收不到任何回包，原先 busy 永不复位、按钮永久 disabled：
         *  - 抓卡 10s 内没有刷卡；
         *  - 读取空/不存在的 nfc_map.txt（固件只回空包 EOF，原解析在无缓冲时直接忽略）；
         *  - 写入过程断连或固件漏发 0xFD 状态。
         * 写入上限 15s = 分片整帧 10s 总超时 + 结果回传余量。 */
        LaunchedEffect(st.captureBusy) {
            if (!st.captureBusy) return@LaunchedEffect
            delay(10_000)
            if (st.captureBusy) {
                st.captureBusy = false
                st.lastStatus = "❌ 抓卡超时（10 秒内未读到卡片），请重试"
            }
        }
        LaunchedEffect(st.readBusy) {
            if (!st.readBusy) return@LaunchedEffect
            delay(10_000)
            if (st.readBusy) {
                st.readBusy = false
                st.lastStatus = "❌ 读取超时（10 秒未收到结果），请重试"
            }
        }
        LaunchedEffect(st.writeBusy) {
            if (!st.writeBusy) return@LaunchedEffect
            delay(15_000)
            if (st.writeBusy) {
                st.writeBusy = false
                st.lastStatus = "❌ 写入超时（15 秒未收到固件结果），请重试"
            }
        }
        // 执行是单次小写入，正常几十毫秒回包；6 秒无回包多为链路/固件异常
        LaunchedEffect(st.execBusy) {
            if (!st.execBusy) return@LaunchedEffect
            delay(6_000)
            if (st.execBusy) {
                st.execBusy = false
                st.execLineIdx = -1
                st.lastStatus = "❌ 执行超时（6 秒未收到固件结果），请重试"
            }
        }
        // 断连时立即解锁三个操作：服务端只复位 NFC 缓冲，不感知 UI 的 busy 状态
        LaunchedEffect(connected) {
            if (!connected) {
                st.captureBusy = false
                st.readBusy = false
                st.writeBusy = false
                st.execBusy = false
                st.execLineIdx = -1
                st.lastStatus = "⚠️ 蓝牙已断开，操作已取消"
            }
        }

        NfcSegmentHeader(1, "读取", "抓卡获取 UID，或从设备读取 nfc_map.txt 预览")

        Row(
            horizontalArrangement = Arrangement.spacedBy(8.dp),
            modifier = Modifier.fillMaxWidth()
        ) {
            Button(
                onClick = {
                    if (!nfcAvailable) return@Button
                    st.captureBusy = true
                    if (ble?.requestNfcCapture() == true) {
                        st.lastStatus = "🎙️ 已进入一次性抓卡模式，请在 10 秒内把卡片贴到吧唧背面"
                    } else {
                        st.lastStatus = "❌ 抓卡不可用（固件未暴露 0x1203）"
                        st.captureBusy = false
                    }
                },
                enabled = nfcAvailable && !st.captureBusy,
                modifier = Modifier
                    .height(48.dp)
                    .weight(1f),
                contentPadding = PaddingValues(horizontal = 4.dp, vertical = 0.dp)
            ) { Text("🎴 抓卡填充UID", fontSize = 12.sp, lineHeight = 14.sp) }

            OutlinedButton(
                onClick = {
                    if (!nfcAvailable) return@OutlinedButton
                    st.readBusy = true
                    if (ble?.readNfcFile("nfc_map.txt") == true) {
                        st.lastStatus = "🔍 正在读取 nfc_map.txt ..."
                    } else {
                        st.lastStatus = "❌ 读取不可用 (固件缺 0x1201, 或文件名 >22B)"
                        st.readBusy = false
                    }
                },
                enabled = nfcAvailable && !st.readBusy,
                modifier = Modifier
                    .height(48.dp)
                    .weight(1f),
                contentPadding = PaddingValues(horizontal = 4.dp, vertical = 0.dp)
            ) { Text("📄 读取规则", fontSize = 12.sp, lineHeight = 14.sp) }

            Button(
                onClick = {
                    if (!nfcAvailable) return@Button
                    // 写回前逐行校验, 挡住格式错误避免固件端整批规则失效
                    val errs = st.mapText.lines().mapIndexedNotNull { i, l ->
                        validateNfcRuleLine(l)?.let { "第${i + 1}行 $it" }
                    }
                    if (errs.isNotEmpty()) {
                        st.lastStatus = "❌ 规则校验未通过:\n" + errs.take(3).joinToString("\n") +
                                (if (errs.size > 3) "\n… 共 ${errs.size} 处" else "")
                        return@Button
                    }
                    st.writeBusy = true
                    val bytes = st.mapText.toByteArray(Charsets.UTF_8)
                    if (ble?.writeNfcFile("nfc_map.txt", bytes) == true) {
                        st.lastStatus = "💾 正在写入 nfc_map.txt (${bytes.size} B) ..."
                    } else {
                        st.lastStatus = "❌ 写入不可用 (超过 64KB 或固件缺 0x1202)"
                        st.writeBusy = false
                    }
                },
                enabled = nfcAvailable && !st.writeBusy,
                modifier = Modifier
                    .height(48.dp)
                    .weight(1f),
                contentPadding = PaddingValues(horizontal = 4.dp, vertical = 0.dp)
            ) { Text("💾 写回固件", fontSize = 12.sp, lineHeight = 14.sp) }
        }

        Spacer(Modifier.height(8.dp))
        // 状态行
        Text(
            text = run {
                if (st.captureBusy && capturedUid == null) return@run "🟡 等待刷到卡片（抓卡中，10 秒内未刷到请重试）"
                if (st.readBusy) return@run "🟡 读取 nfc_map.txt 中 ..."
                if (st.writeBusy) return@run "🟡 写入 nfc_map.txt 中 ..."
                if (phoneNfc.pendingWrite != null) return@run "🟡 等待贴卡写卡：请把卡贴到手机 NFC 区域 ..."
                st.lastStatus
            },
            fontSize = 13.sp,
            color = when {
                st.captureBusy || st.readBusy || st.writeBusy || phoneNfc.pendingWrite != null || st.execBusy -> extendedColor.warning
                st.lastStatus.startsWith("❌") -> MaterialTheme.colorScheme.error
                st.lastStatus.startsWith("✅") || st.lastStatus.startsWith("📄") || st.lastStatus.startsWith("🎴") -> extendedColor.success
                else -> MaterialTheme.colorScheme.onSurfaceVariant
            },
            modifier = Modifier.fillMaxWidth()
        )

        // 分片写入耗时会随映射文件增大而变长；提供主动取消入口，向固件补发 ABORT 释放会话
        if (st.writeBusy) {
            TextButton(
                onClick = {
                    ble?.cancelNfcFileWrite()
                    st.writeBusy = false
                    st.lastStatus = "⏹ 已取消写入（固件会释放未完成的分片会话）"
                },
                modifier = Modifier.height(36.dp)
            ) { Text("取消写入", fontSize = 12.sp) }
        }

        // UID 显示（抓卡结果）
        val uidNow: String? = capturedUid  // 用 val 拷贝, 绕开 delegated property smart cast 限制
        if (!uidNow.isNullOrEmpty()) {
            Spacer(Modifier.height(8.dp))
            Surface(
                modifier = Modifier.fillMaxWidth(),
                shape = RoundedCornerShape(10.dp),
                color = MaterialTheme.colorScheme.surfaceContainerLowest,
                border = androidx.compose.foundation.BorderStroke(
                    1.dp, MaterialTheme.colorScheme.outlineVariant
                )
            ) {
                Column(Modifier.padding(10.dp)) {
                    Text("UID Hex",
                        fontSize = 13.sp,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                        fontWeight = FontWeight.W600)
                    Spacer(Modifier.height(2.dp))
                    SelectionContainer {
                        Text(uidNow,
                            fontFamily = androidx.compose.ui.text.font.FontFamily.Monospace,
                            fontSize = 13.sp,
                            color = MaterialTheme.colorScheme.onSurface)
                    }
                }
            }
        }

        HorizontalDivider(Modifier.padding(vertical = 6.dp))
        NfcSegmentHeader(2, "编辑", "用表单追加规则，或展开高级编辑直接修改 CSV")

        // ── 快速添加规则（表单式, 免记 CSV 字段顺序）──
        Spacer(Modifier.height(8.dp))
        TextButton(
            onClick = { st.formOpen = !st.formOpen },
            modifier = Modifier.fillMaxWidth().height(40.dp)
        ) {
            Text(
                if (st.formOpen) "▾ 收起快速添加" else "▸ ➕ 快速添加规则（表单式）",
                fontSize = 13.sp, fontWeight = FontWeight.W600
            )
        }
        if (st.formOpen) {
            Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                // 规则类型
                Row(
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                    modifier = Modifier.fillMaxWidth()
                ) {
                    listOf("普通切图", "计数触发", "图片轮播", "时段切换").forEachIndexed { i, label ->
                        FilterChip(
                            selected = st.fKind == i,
                            onClick = { st.fKind = i },
                            label = { Text(label, fontSize = 13.sp) },
                            modifier = Modifier.weight(1f)
                        )
                    }
                }
                // UID（抓卡已自动填充）
                OutlinedTextField(
                    value = st.fUid,
                    onValueChange = { v -> st.fUid = v.filter { it in "0123456789ABCDEFabcdef" }.uppercase() },
                    label = { Text("卡片 UID (HEX, 抓卡可自动填充)", fontSize = 12.sp) },
                    singleLine = true,
                    trailingIcon = {
                        if (st.fUid.isNotEmpty()) {
                            IconButton(onClick = { st.fUid = "" }) {
                                Icon(Icons.Outlined.Delete, contentDescription = "清空UID",
                                    tint = MaterialTheme.colorScheme.onSurfaceVariant,
                                    modifier = Modifier.size(18.dp))
                            }
                        }
                    },
                    shape = RoundedCornerShape(10.dp),
                    textStyle = androidx.compose.ui.text.TextStyle(
                        fontFamily = androidx.compose.ui.text.font.FontFamily.Monospace, fontSize = 12.sp
                    ),
                    modifier = Modifier.fillMaxWidth()
                )
                // C3: 唯一 ID —— 这批卡出厂 UID 相同, 每张卡写入不同的卡内 ID 后即可区分
                Row(
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                    modifier = Modifier.fillMaxWidth()
                ) {
                    OutlinedButton(
                        onClick = { st.fUid = randomHexId(16) },
                        enabled = !st.writeBusy,
                        modifier = Modifier.weight(1f)
                    ) { Text("🆔 生成唯一 ID", fontSize = 12.sp) }
                    OutlinedButton(
                        onClick = {
                            val id = st.fUid.trim()
                            if (id.length !in 4..20) {
                                st.lastStatus = "❌ 请先生成或填写 4~20 位 HEX 唯一 ID"
                                return@OutlinedButton
                            }
                            phoneNfc.requestWrite(id)
                            st.lastStatus = phoneNfc.writeStatus
                                ?: "📲 请把卡贴到手机 NFC 区域，正在写入唯一 ID ..."
                        },
                        enabled = !st.writeBusy,
                        modifier = Modifier.weight(1f)
                    ) { Text("📲 写入这张卡", fontSize = 12.sp) }
                }
                Text(
                    "这批卡出厂 UID 相同：点「生成唯一 ID」→ 点「写入这张卡」→ 把卡贴到手机 NFC 区；之后刷卡按卡内 ID 匹配规则。",
                    fontSize = 11.sp,
                    color = MaterialTheme.colorScheme.onSurfaceVariant
                )
                // 计数次数字段（仅计数类型）
                if (st.fKind == 1) {
                    OutlinedTextField(
                        value = st.fCount,
                        onValueChange = { v -> st.fCount = v.filter { it.isDigit() }.take(3).ifEmpty { "1" } },
                        label = { Text("第几次刷卡触发 (≥1)", fontSize = 12.sp) },
                        singleLine = true,
                        shape = RoundedCornerShape(10.dp),
                        modifier = Modifier.fillMaxWidth()
                    )
                }
                // 时段窗口（仅时段类型）
                if (st.fKind == 3) {
                    OutlinedTextField(
                        value = st.fWindow,
                        onValueChange = { v -> st.fWindow = v.filter { it.isDigit() || it == '-' }.take(5) },
                        label = { Text("时段 HH-HH (如 9-18 白天用白天图)", fontSize = 12.sp) },
                        singleLine = true,
                        shape = RoundedCornerShape(10.dp),
                        modifier = Modifier.fillMaxWidth()
                    )
                }
                // 图片文件名（label 随类型变化）
                OutlinedTextField(
                    value = st.fImg,
                    onValueChange = { v -> st.fImg = v.filter { c -> c.isLetterOrDigit() || c in "._-" || (st.fKind == 2 && c == '|') } },
                    label = {
                        Text(
                            when (st.fKind) {
                                2 -> "多张图片, 用 | 分隔 (轮播)"
                                3 -> "白天图片文件名"
                                else -> "图片文件名 (如 wallpaper1.jpg)"
                            }, fontSize = 12.sp
                        )
                    },
                    singleLine = true,
                    shape = RoundedCornerShape(10.dp),
                    textStyle = androidx.compose.ui.text.TextStyle(
                        fontFamily = androidx.compose.ui.text.font.FontFamily.Monospace, fontSize = 12.sp
                    ),
                    modifier = Modifier.fillMaxWidth()
                )
                // 夜间图（仅时段类型）
                if (st.fKind == 3) {
                    OutlinedTextField(
                        value = st.fNightImg,
                        onValueChange = { v -> st.fNightImg = v.filter { c -> c.isLetterOrDigit() || c in "._-" } },
                        label = { Text("夜间图片文件名", fontSize = 12.sp) },
                        singleLine = true,
                        shape = RoundedCornerShape(10.dp),
                        modifier = Modifier.fillMaxWidth()
                    )
                }
                // 音频（可选）
                OutlinedTextField(
                    value = st.fAudio,
                    onValueChange = { v -> st.fAudio = v.filter { c -> c.isLetterOrDigit() || c in "._-" } },
                    label = { Text("音频文件名 (可选, WAV)", fontSize = 12.sp) },
                    singleLine = true,
                    shape = RoundedCornerShape(10.dp),
                    textStyle = androidx.compose.ui.text.TextStyle(
                        fontFamily = androidx.compose.ui.text.font.FontFamily.Monospace, fontSize = 12.sp
                    ),
                    modifier = Modifier.fillMaxWidth()
                )
                // 跳转页面
                Row(
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                    modifier = Modifier.fillMaxWidth()
                ) {
                    listOf("不跳转" to 0, "跳首页" to 1, "跳相册" to 2).forEach { (label, v) ->
                        FilterChip(
                            selected = st.fScreen == v,
                            onClick = { st.fScreen = v },
                            label = { Text(label, fontSize = 13.sp) },
                            modifier = Modifier.weight(1f)
                        )
                    }
                }
                // 追加按钮
                val fScreenStr = listOf("NONE", "HOME", "GALLERY")[st.fScreen]
                // UID 可行性直接沿用 exec_uid 的同一判定（4~20 位 HEX），
                // 避免"表单能加、列表说无法编码"的口径不一致。
                val uidOk = BleProtocol.isExecUid(st.fUid)
                val canAdd = when (st.fKind) {
                    2 -> st.fImg.split('|').all { BleProtocol.isFilenameSafe(it) } && st.fImg.isNotBlank() && uidOk
                    3 -> BleProtocol.isFilenameSafe(st.fImg) && BleProtocol.isFilenameSafe(st.fNightImg) &&
                            Regex("\\d{1,2}-\\d{1,2}").matches(st.fWindow) && uidOk
                    else -> BleProtocol.isFilenameSafe(st.fImg) && uidOk
                }
                Button(
                    onClick = {
                        val line = when (st.fKind) {
                            1 -> "COUNT:$st.fUid:${st.fCount.toIntOrNull() ?: 1},$st.fImg,,$fScreenStr,0,0,$st.fAudio,,,"
                            2 -> "CAROUSEL:$st.fUid,$st.fImg,,$fScreenStr,0,0,$st.fAudio,,,"
                            3 -> "WHEN:$st.fUid,$st.fWindow,$st.fImg,$st.fNightImg,,$fScreenStr,0,0,$st.fAudio,,,";
                            else -> "$st.fUid,$st.fImg,,$fScreenStr,0,0,$st.fAudio,,,"
                        }
                        st.mapText = if (st.mapText.isBlank()) line
                        else st.mapText.trimEnd('\r', '\n') + "\n" + line
                        st.lastStatus = "✅ 已添加「${listOf("普通", "计数", "轮播", "时段")[st.fKind]}」规则，点「写回固件」生效"
                    },
                    enabled = canAdd,
                    modifier = Modifier.fillMaxWidth().height(48.dp)
                ) { Text("➕ 追加到规则列表", fontSize = 14.sp) }
                if (!canAdd) {
                    Text("需先填 UID(4~20 位 HEX) 与合法文件名" + if (st.fKind == 2) "，轮播多图用 | 分隔" else "",
                        fontSize = 13.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
                }
            }
        }

        HorizontalDivider(Modifier.padding(vertical = 6.dp))

        NfcSegmentHeader(3, "规则", "查看已保存规则，可单条执行或删除；高级语法在下方 CSV 编辑")

        // ── 规则列表（按类型分组 + 搜索；无法执行的规则默认折叠）──
        val allNfcLines = st.mapText.lines()
        val ruleRows = remember(st.mapText) { buildNfcRuleRows(st.mapText) }
        val invalidCount = ruleRows.count { !it.executable }
        Text(
            "当前规则 (${ruleRows.size} 条)" +
                    if (invalidCount > 0) "，其中 $invalidCount 条无法执行（已折叠）" else "",
            fontSize = 13.sp,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            fontWeight = FontWeight.W600
        )
        Text(
            if (nfcAvailable)
                "执行等同于在该 UID 上刷一次卡：按固件相同优先级匹配并先取消当前动作；提示「已触发」只代表开始执行"
            else "未连接设备或固件不支持 NFC 编辑服务，执行按钮不可用",
            fontSize = 13.sp,
            color = MaterialTheme.colorScheme.onSurfaceVariant
        )
        Spacer(Modifier.height(4.dp))
        if (ruleRows.isEmpty()) {
            Text(
                "暂无规则：可点「📄 读取规则」拉取设备上的 nfc_map.txt，或用上方表单添加",
                fontSize = 12.sp, lineHeight = 16.sp,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
                modifier = Modifier.fillMaxWidth().padding(vertical = 8.dp)
            )
        } else {
            FilterSearchField(
                value = ruleQuery,
                onValueChange = { ruleQuery = it },
                placeholder = "搜索 UID / 文件名 / 规则内容",
            )
            val q = ruleQuery.trim()
            val matched = if (q.isEmpty()) ruleRows else ruleRows.filter {
                it.line.contains(q, ignoreCase = true) ||
                        it.rule.uid.contains(q, ignoreCase = true) ||
                        it.rule.summary.contains(q, ignoreCase = true)
            }
            if (matched.isEmpty()) {
                Text(
                    "没有匹配「$q」的规则",
                    fontSize = 12.sp,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.fillMaxWidth().padding(vertical = 8.dp)
                )
            } else {
                val validRows = matched.filter { it.executable }
                val invalidRows = matched.filterNot { it.executable }
                // 规则少时默认展开；规则多时按分组折叠，避免一屏铺开
                val defaultOpen = validRows.size <= NFC_GROUP_AUTO_OPEN_MAX
                Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
                    NfcRuleKind.entries.forEach { kind ->
                        val rows = validRows.filter { it.rule.kind == kind }
                        if (rows.isEmpty()) return@forEach
                        val key = "kind_${kind.name}"
                        val open = if (q.isNotEmpty()) true else ruleExpanded[key] ?: defaultOpen
                        CollapsibleGroupHeader(
                            title = kind.label,
                            count = rows.size,
                            expanded = open,
                            onToggle = { ruleExpanded[key] = !open },
                        )
                        if (open) rows.forEach { row ->
                            NfcRuleRowItem(
                                row = row,
                                nfcAvailable = nfcAvailable,
                                execBusy = st.execBusy,
                                execRunning = st.execBusy && st.execLineIdx == row.lineIdx,
                                onExec = {
                                    val svc = ble
                                    if (svc == null) {
                                        // 服务为空时不会有任何异步回调, 必须当场复位并提示, 否则只能干等 6s 超时
                                        st.lastStatus = "❌ 执行失败：BLE 服务未就绪，请返回重连后再试"
                                    } else {
                                        st.execBusy = true
                                        st.execLineIdx = row.lineIdx
                                        st.lastStatus = "⏳ 正在触发 ${row.rule.uid}…"
                                        // 结果（0/12/13/本地校验失败）统一由 nfcExecResult 回传
                                        svc.execNfcUid(row.rule.uid)
                                    }
                                },
                                onDelete = {
                                    st.mapText = allNfcLines.toMutableList()
                                        .also { it.removeAt(row.lineIdx) }.joinToString("\n")
                                },
                            )
                        }
                    }
                    if (invalidRows.isNotEmpty()) {
                        val open = if (q.isNotEmpty()) true else ruleExpanded[NFC_INVALID_KEY] ?: false
                        CollapsibleGroupHeader(
                            title = "无法执行",
                            count = invalidRows.size,
                            expanded = open,
                            onToggle = { ruleExpanded[NFC_INVALID_KEY] = !open },
                            tint = MaterialTheme.colorScheme.error,
                        )
                        if (open) {
                            Text(
                                "以下规则格式不合法，或 UID 不是 4~20 位 HEX，固件不会按 UID 执行；可在下方高级编辑中修正后写回",
                                fontSize = 12.sp, lineHeight = 16.sp,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                            )
                            invalidRows.forEach { row ->
                                NfcRuleRowItem(
                                    row = row,
                                    nfcAvailable = nfcAvailable,
                                    execBusy = st.execBusy,
                                    execRunning = false,
                                    onExec = {},
                                    onDelete = {
                                        st.mapText = allNfcLines.toMutableList()
                                            .also { it.removeAt(row.lineIdx) }.joinToString("\n")
                                    },
                                )
                            }
                        }
                    }
                }
            }
        }

        HorizontalDivider(Modifier.padding(vertical = 6.dp))

        // ── 高级编辑（直接改 CSV；COMBO/RANDOM/CHAIN 语法请在此编辑）──
        TextButton(
            onClick = { st.advOpen = !st.advOpen },
            modifier = Modifier.fillMaxWidth().height(BadgeSizes.buttonHeight)
        ) {
            Text(
                if (st.advOpen) "收起高级编辑" else "高级编辑（CSV 语法）",
                style = MaterialTheme.typography.labelLarge
            )
        }
        if (st.advOpen) {
            OutlinedTextField(
                value = st.mapText,
                onValueChange = { st.mapText = it },
                modifier = Modifier
                    .fillMaxWidth()
                    .height(180.dp),
                placeholder = {
                    Text(
                        text = "示例:\n0412ABCD567890,wallpaper1.jpg,1,HOME,0,,beep1.wav,80,1500,\nCOUNT:0412ABCD567890:3,promo3.jpg,1,HOME,0,,,\nCOMBO:04AA+04BB,combo.jpg,1,HOME,1,,\nRANDOM:04CC,r1.jpg|r2.jpg,0,NONE,0,,\nCHAIN:04DD,img=intro.jpg;delay=3000;video=demo.avi",
                        fontSize = 13.sp,
                        lineHeight = 14.sp
                    )
                },
                shape = RoundedCornerShape(10.dp),
                textStyle = androidx.compose.ui.text.TextStyle(
                    fontFamily = androidx.compose.ui.text.font.FontFamily.Monospace,
                    fontSize = 12.sp,
                    lineHeight = 16.sp
                )
            )
        } else if (st.mapText.isNotBlank() && ruleRows.isNotEmpty()) {
            Text("修改请展开高级编辑或用表单重新添加；点「写回固件」前会自动逐行校验",
                fontSize = 13.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
        }
    }
}

/** NFC 编辑器三段式小标题：读取 / 编辑 / 规则 */
@Composable
private fun NfcSegmentHeader(index: Int, title: String, hint: String) {
    Column(Modifier.fillMaxWidth().padding(top = BadgeSpacing.xs, bottom = BadgeSpacing.xs)) {
        Text("$index. $title", style = MaterialTheme.typography.titleSmall)
        Text(
            hint,
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
    }
}

/** 规则列表行：类型/错误徽章 + 摘要 + 执行/删除。无法执行的行禁用「执行」并显示原因。 */
@Composable
private fun NfcRuleRowItem(
    row: NfcRuleRow,
    nfcAvailable: Boolean,
    execBusy: Boolean,
    execRunning: Boolean,
    onExec: () -> Unit,
    onDelete: () -> Unit,
) {
    val err = row.error
    Surface(
        modifier = Modifier.fillMaxWidth(),
        shape = RoundedCornerShape(8.dp),
        color = MaterialTheme.colorScheme.surfaceContainerLowest
    ) {
        Row(
            verticalAlignment = Alignment.CenterVertically,
            modifier = Modifier.padding(horizontal = 8.dp, vertical = 4.dp)
        ) {
            Surface(
                shape = RoundedCornerShape(6.dp),
                color = if (row.executable) MaterialTheme.colorScheme.secondaryContainer
                else MaterialTheme.colorScheme.errorContainer
            ) {
                Text(
                    when {
                        err != null -> "错误"
                        !row.executable -> "不可执行"
                        else -> row.rule.kind.label
                    },
                    fontSize = 13.sp,
                    color = if (row.executable) MaterialTheme.colorScheme.onSecondaryContainer
                    else MaterialTheme.colorScheme.onErrorContainer,
                    modifier = Modifier.padding(horizontal = 6.dp, vertical = 2.dp)
                )
            }
            Spacer(Modifier.width(8.dp))
            Column(Modifier.weight(1f)) {
                Text(
                    if (err != null) "第${row.lineIdx + 1}行 $err" else row.rule.summary,
                    fontSize = 12.sp, lineHeight = 18.sp,
                    maxLines = if (err != null) 4 else 2,
                    color = if (err != null) MaterialTheme.colorScheme.error
                    else MaterialTheme.colorScheme.onSurface
                )
                if (err == null && row.rule.uid.isNotEmpty()) {
                    Text(row.rule.uid,
                        fontSize = 13.sp,
                        fontFamily = androidx.compose.ui.text.font.FontFamily.Monospace,
                        color = MaterialTheme.colorScheme.onSurfaceVariant)
                }
                if (!row.executable && err == null) {
                    Text(
                        row.reason ?: "",
                        fontSize = 13.sp,
                        color = MaterialTheme.colorScheme.error
                    )
                }
            }
            // ▶ 执行：一次只发一条，发送期间转圈；失败可再点重试
            TextButton(
                onClick = { if (nfcAvailable && row.executable && !execBusy) onExec() },
                enabled = nfcAvailable && row.executable && !execBusy,
                contentPadding = PaddingValues(horizontal = 6.dp, vertical = 0.dp),
                modifier = Modifier.height(30.dp)
            ) {
                if (execRunning) {
                    CircularProgressIndicator(
                        Modifier.size(12.dp), strokeWidth = 2.dp
                    )
                } else {
                    Icon(Icons.Outlined.PlayArrow, contentDescription = "执行该规则",
                        modifier = Modifier.size(14.dp))
                }
                Spacer(Modifier.width(2.dp))
                Text("执行", fontSize = 13.sp, maxLines = 1)
            }
            IconButton(
                onClick = onDelete,
                modifier = Modifier.size(30.dp)
            ) {
                Icon(Icons.Outlined.Delete, contentDescription = "删除该行",
                    tint = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.size(16.dp))
            }
        }
    }
}

/** 可执行规则数不超过该值时分组默认展开，否则默认折叠 */
private const val NFC_GROUP_AUTO_OPEN_MAX = 12

/** 「无法执行」分组的展开态 key */
private const val NFC_INVALID_KEY = "invalid"
