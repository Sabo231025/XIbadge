package com.btdetails.badge.settings

import android.app.Activity
import android.content.Context
import android.content.ContextWrapper
import android.nfc.NdefMessage
import android.nfc.NdefRecord
import android.nfc.NfcAdapter
import android.nfc.Tag
import android.nfc.tech.Ndef
import android.nfc.tech.NdefFormatable
import android.os.SystemClock
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Nfc
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.Stable
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleEventObserver
import androidx.lifecycle.LifecycleOwner
import com.btdetails.badge.BleService
import com.btdetails.badge.ui.components.CardItem
import com.btdetails.badge.ui.theme.extendedColors
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import java.util.Locale

/** 手机读到的一张卡：物理 UID、卡内 NDEF 文本、以及最终用于匹配规则的键 */
internal data class PhoneTag(
    val uidHex: String,
    val ndefText: String?,
    val keyHex: String,
)

/**
 * 手机 NFC 前台读卡状态（reader mode）。
 *
 * 读：贴卡 → 优先取卡内 NDEF `ID=<HEX>`，否则用物理 UID → 由 [PhoneNfcExecEffect]
 *     经 BLE 0x1204 exec_uid 下发执行。
 * 写：一次性请求，下一次贴卡把 `ID=<HEX>` 写进卡内 NDEF（吧唧不再写卡）。
 *
 * 状态由 MainActivity 根部持有，跨 Tab 常驻；只在「应用处于 RESUMED + 系统 NFC 打开 +
 * (读卡开关打开或等待写卡)」时启用 reader mode，退到后台自动关闭并在回到前台时恢复。
 */
@Stable
internal class PhoneNfcState {
    /** null=还在检测；false=手机无 NFC 硬件 */
    var supported by mutableStateOf<Boolean?>(null)
    /** 系统 NFC 开关是否打开 */
    var systemEnabled by mutableStateOf(false)
    /** 非 null 表示等待贴卡写入该 HEX */
    var pendingWrite by mutableStateOf<String?>(null)
    /** 写卡结果（成功/失败文案），UI 直接展示 */
    var writeStatus by mutableStateOf<String?>(null)
    /** 最近一次读到的卡 */
    var lastTag by mutableStateOf<PhoneTag?>(null)
    /** 读卡序号：每次接受一张卡 +1，用来触发一次下发（同键去抖后仍能重复执行） */
    var readSeq by mutableIntStateOf(0)
    /** 最近一次事件文案 */
    var lastEvent by mutableStateOf("未开启手机读卡")

    internal var lastReadKey: String? = null
    internal var lastReadAt: Long = 0L

    fun requestWrite(hex: String) {
        val id = hex.trim().uppercase(Locale.US)
        if (id.length !in 4..20 || id.any { it !in '0'..'9' && it !in 'A'..'F' }) {
            writeStatus = "❌ 请先生成或填写 4~20 位 HEX 唯一 ID"
            return
        }
        if (supported != true || !systemEnabled) {
            writeStatus = "❌ 手机不支持 NFC 或系统 NFC 未开启"
            return
        }
        writeStatus = null
        pendingWrite = id
        lastEvent = "📲 请把卡贴到手机 NFC 区域，正在写入 ID=$id ..."
    }

    fun cancelWrite() {
        if (pendingWrite == null) return
        pendingWrite = null
        writeStatus = "⏹ 已取消写卡"
        lastEvent = "⏹ 已取消写卡"
    }
}

/** 读卡 → 下发执行的运行状态（由 MainActivity 级别持有，页面只负责展示） */
@Stable
internal class PhoneNfcExecState {
    /** 正在等待固件执行结果 */
    var busy by mutableStateOf(false)
    /** 最近一次执行的展示文案 */
    var status by mutableStateOf("等待读卡")
}

/** 4~20 位 HEX 的 `ID=` 前缀文本 → 键；不满足返回 null（回落到物理 UID） */
private fun extractIdKey(text: String?): String? {
    val t = text?.trim().orEmpty()
    if (t.length < 7 || !t.startsWith("ID=", ignoreCase = true)) return null
    val v = t.substring(3).trim().uppercase(Locale.US)
    return v.takeIf {
        it.length in 4..20 && it.all { c -> c in '0'..'9' || c in 'A'..'F' }
    }
}

private fun ByteArray.toHex(): String = joinToString("") { String.format(Locale.US, "%02X", it) }

/** NDEF 文本/URI 记录 → 字符串（读不到返回 null） */
private fun parseNdefText(msg: NdefMessage?): String? {
    msg ?: return null
    for (r in msg.records) {
        if (r.tnf == NdefRecord.TNF_WELL_KNOWN && r.type.contentEquals(NdefRecord.RTD_TEXT)) {
            val p = r.payload
            if (p.isEmpty()) continue
            val status = p[0].toInt()
            val langLen = status and 0x3F
            val start = 1 + langLen
            if (start > p.size) continue
            val charset = if (status and 0x80 != 0) Charsets.UTF_16 else Charsets.UTF_8
            return String(p, start, p.size - start, charset)
        }
        if (r.tnf == NdefRecord.TNF_WELL_KNOWN && r.type.contentEquals(NdefRecord.RTD_URI)) {
            runCatching { r.toUri()?.toString() }.getOrNull()?.let { return it }
        }
    }
    return null
}

private fun readNdefText(tag: Tag): String? {
    val ndef = Ndef.get(tag) ?: return null
    runCatching { ndef.cachedNdefMessage }.getOrNull()?.let { cached ->
        parseNdefText(cached)?.let { return it }
    }
    return try {
        ndef.connect()
        parseNdefText(ndef.ndefMessage)
    } catch (e: Exception) {
        null
    } finally {
        runCatching { ndef.close() }
    }
}

/** 把 `ID=<HEX>` 写入标签；已格式化用 Ndef，空白卡用 NdefFormatable */
private fun writeTagId(tag: Tag, hex: String): String {
    val msg = NdefMessage(arrayOf(NdefRecord.createTextRecord("en", "ID=$hex")))
    val ndef = Ndef.get(tag)
    if (ndef != null) {
        if (!ndef.isWritable) return "❌ 标签为只读，无法写入 ID=$hex"
        return try {
            ndef.connect()
            ndef.writeNdefMessage(msg)
            "✅ 唯一 ID 已写入卡内（$hex），刷这张卡就会按它匹配规则"
        } catch (e: Exception) {
            "❌ 写卡失败：${e.message ?: e.javaClass.simpleName}"
        } finally {
            runCatching { ndef.close() }
        }
    }
    val fmt = NdefFormatable.get(tag) ?: return "❌ 该标签不支持 NDEF（可能不是 NTAG/Ultralight）"
    return try {
        fmt.connect()
        fmt.format(msg)
        "✅ 卡已格式化并写入唯一 ID（$hex）"
    } catch (e: Exception) {
        "❌ 格式化写卡失败：${e.message ?: e.javaClass.simpleName}"
    } finally {
        runCatching { fmt.close() }
    }
}

private fun Context.findActivity(): Activity? {
    var c = this
    while (c is ContextWrapper) {
        if (c is Activity) return c
        c = c.baseContext
    }
    return null
}

private const val READER_FLAGS =
    NfcAdapter.FLAG_READER_NFC_A or NfcAdapter.FLAG_READER_NFC_B or
        NfcAdapter.FLAG_READER_NFC_F or NfcAdapter.FLAG_READER_NFC_V

/**
 * 管理 App 级 NFC reader mode（只在 MainActivity 根部调用一次）。
 *
 * reader mode 只在「应用 RESUMED + 系统 NFC 打开 + (读卡开关打开或等待写卡)」时启用；
 * 退到后台（ON_PAUSE）自动关闭并释放，回到前台（ON_RESUME）按 [readMode] 自动恢复。
 * 开关本身由 ViewModel 持久化，页面切换不会销毁本状态。
 */
@Composable
internal fun rememberPhoneNfcState(readMode: Boolean): PhoneNfcState {
    val ctx = LocalContext.current
    val state = remember { PhoneNfcState() }
    val activity = remember(ctx) { ctx.findActivity() }
    val lifecycleOwner = remember(activity) { activity as? LifecycleOwner }
    var resumed by remember {
        mutableStateOf(lifecycleOwner?.lifecycle?.currentState == Lifecycle.State.RESUMED)
    }

    DisposableEffect(lifecycleOwner) {
        val ad = activity?.let { NfcAdapter.getDefaultAdapter(it) }
        state.supported = ad != null
        state.systemEnabled = ad?.isEnabled == true
        val observer = lifecycleOwner?.let {
            LifecycleEventObserver { _, event ->
                when (event) {
                    Lifecycle.Event.ON_RESUME -> {
                        resumed = true
                        ad?.let { a -> state.systemEnabled = a.isEnabled }
                    }
                    Lifecycle.Event.ON_PAUSE -> resumed = false
                    else -> {}
                }
            }
        }
        observer?.let { lifecycleOwner.lifecycle.addObserver(it) }
        onDispose { observer?.let { lifecycleOwner.lifecycle.removeObserver(it) } }
    }

    val readerCallback = remember(state) {
        NfcAdapter.ReaderCallback { tag ->
            val pending = state.pendingWrite
            if (pending != null) {
                val result = writeTagId(tag, pending)
                state.pendingWrite = null
                state.writeStatus = result
                state.lastEvent = result
            } else {
                val uid = tag.id.toHex()
                val text = readNdefText(tag)
                val key = extractIdKey(text) ?: uid
                val now = SystemClock.elapsedRealtime()
                /* 同一张卡 1.2s 内重复回调只算一次，避免一次贴卡连续触发多条动作 */
                if (state.lastReadKey == key && now - state.lastReadAt < 1200L) return@ReaderCallback
                state.lastReadKey = key
                state.lastReadAt = now
                state.lastTag = PhoneTag(uid, text, key)
                state.readSeq += 1
                state.lastEvent = "🎴 读到卡片：键=$key"
            }
        }
    }

    val shouldRun = activity != null && resumed && state.systemEnabled &&
        (readMode || state.pendingWrite != null)
    DisposableEffect(activity, shouldRun) {
        val act = activity ?: return@DisposableEffect onDispose {}
        val ad = NfcAdapter.getDefaultAdapter(act) ?: return@DisposableEffect onDispose {}
        if (shouldRun) {
            runCatching { ad.enableReaderMode(act, readerCallback, READER_FLAGS, null) }
        }
        onDispose {
            runCatching { ad.disableReaderMode(act) }
        }
    }

    /* 写卡是一次性请求：30s 内没贴卡就自动取消，避免 reader mode 一直挂着 */
    LaunchedEffect(state.pendingWrite) {
        val pending = state.pendingWrite ?: return@LaunchedEffect
        delay(30_000)
        if (state.pendingWrite == pending) {
            state.pendingWrite = null
            state.writeStatus = "❌ 写卡超时（30 秒内没有贴卡）"
            state.lastEvent = "❌ 写卡超时（30 秒内没有贴卡）"
        }
    }

    return state
}

/**
 * 读卡 → 下发执行的 App 级副作用。放在 MainActivity 根部，跨页面生效：
 * 读到卡后按现有逻辑经 BLE 0x1204 exec_uid 下发给吧唧，页面只展示 [PhoneNfcExecState]。
 */
@Composable
internal fun PhoneNfcExecEffect(
    ble: BleService?,
    connected: Boolean,
    readMode: Boolean,
    nfc: PhoneNfcState,
    exec: PhoneNfcExecState,
) {
    val nfcExecResult by (ble?.nfcExecResult
        ?: remember { MutableStateFlow<Result<Unit>?>(null) }).collectAsState()

    // 只对"新读到的一张卡"下发，避免开关重开/连接变化时把上一张旧卡再执行一遍
    var lastHandledSeq by remember { mutableStateOf(0) }
    val tag = nfc.lastTag
    LaunchedEffect(nfc.readSeq, connected, readMode) {
        if (!readMode) return@LaunchedEffect
        val seq = nfc.readSeq
        if (seq == 0 || seq == lastHandledSeq) return@LaunchedEffect
        lastHandledSeq = seq
        val t = tag ?: return@LaunchedEffect
        if (nfc.pendingWrite != null) return@LaunchedEffect
        if (!connected || ble == null) {
            exec.status = "⚠️ 未连接吧唧，只显示读到的键：${t.keyHex}"
            return@LaunchedEffect
        }
        exec.busy = true
        exec.status = "🟡 已读到 ${t.keyHex}，正在下发执行 ..."
        if (!ble.execNfcUid(t.keyHex)) {
            exec.busy = false
            exec.status = "❌ 执行命令下发失败"
        }
    }
    LaunchedEffect(nfcExecResult, exec.busy) {
        if (!exec.busy) return@LaunchedEffect
        val r = nfcExecResult ?: return@LaunchedEffect
        exec.busy = false
        r.onSuccess {
            exec.status = "✅ 吧唧已命中规则并开始执行（键=${nfc.lastTag?.keyHex}）"
        }.onFailure {
            exec.status = "❌ ${it.message ?: "执行失败"}"
        }
    }
    LaunchedEffect(exec.busy) {
        if (!exec.busy) return@LaunchedEffect
        delay(8_000)
        if (exec.busy) {
            exec.busy = false
            exec.status = "❌ 执行超时（8 秒未收到固件结果）"
        }
    }
    LaunchedEffect(connected) {
        if (!connected) exec.busy = false
    }
}

/**
 * 手机读卡卡片的展示部分：开关 + 状态 + 最近读到的卡。
 * reader mode 注册在 [rememberPhoneNfcState]，下发在 [PhoneNfcExecEffect]，卡片本身不注册。
 */
@Composable
internal fun PhoneNfcExecCard(
    nfc: PhoneNfcState,
    exec: PhoneNfcExecState,
    readMode: Boolean,
    onReadModeChange: (Boolean) -> Unit,
    connected: Boolean,
) {
    val extendedColor = extendedColors()
    val tag = nfc.lastTag

    CardItem(
        Icons.Outlined.Nfc,
        "手机读卡（本地执行）",
        desc = "贴一下卡，由手机读取标签并把动作下发给吧唧执行；开关在 App 内常驻，切到其它页面仍继续读",
    ) {
        val enabledHint = when {
            nfc.supported == null -> "🟡 正在检测手机 NFC ..."
            nfc.supported == false -> "❌ 这台手机没有 NFC 硬件，无法使用本功能"
            !nfc.systemEnabled -> "⚠️ 系统 NFC 未开启，请先在系统设置里打开 NFC"
            else -> if (connected) "✅ 手机 NFC 就绪，吧唧已连接" else "⚠️ 手机 NFC 就绪，但吧唧未连接"
        }
        Text(
            enabledHint,
            fontSize = 12.sp,
            color = when {
                !connected || nfc.supported == false || !nfc.systemEnabled ->
                    extendedColor.warning
                else -> extendedColor.success
            },
            modifier = Modifier.fillMaxWidth(),
        )

        Spacer(Modifier.height(8.dp))
        Row(
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.SpaceBetween,
            modifier = Modifier.fillMaxWidth(),
        ) {
            Column(Modifier.weight(1f)) {
                Text("开启手机读卡（读卡即执行）", fontSize = 13.sp, fontWeight = FontWeight.W600)
                Text(
                    "开关会保存；离开 App 或退到后台自动暂停并释放 NFC，回到前台自动恢复",
                    fontSize = 11.sp,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
            Switch(
                checked = readMode,
                onCheckedChange = onReadModeChange,
                // 系统 NFC 关闭时也允许操作开关：开关值持久化，用户可先保存/取消偏好
                enabled = nfc.supported == true,
            )
        }

        if (tag != null) {
            Spacer(Modifier.height(8.dp))
            Surface(
                modifier = Modifier.fillMaxWidth(),
                shape = RoundedCornerShape(10.dp),
                color = MaterialTheme.colorScheme.surfaceContainerLowest,
            ) {
                Column(Modifier.fillMaxWidth().padding(10.dp)) {
                    Text("物理 UID", fontSize = 11.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
                    Text(
                        tag.uidHex,
                        fontFamily = FontFamily.Monospace,
                        fontSize = 13.sp,
                        color = MaterialTheme.colorScheme.onSurface,
                    )
                    Spacer(Modifier.height(4.dp))
                    Text(
                        "卡内唯一 ID",
                        fontSize = 11.sp,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    Text(
                        extractIdKey(tag.ndefText) ?: "（无，按物理 UID 匹配）",
                        fontFamily = FontFamily.Monospace,
                        fontSize = 13.sp,
                        color = MaterialTheme.colorScheme.onSurface,
                    )
                    Spacer(Modifier.height(4.dp))
                    Text("本次使用的键：${tag.keyHex}", fontSize = 12.sp, fontWeight = FontWeight.W600)
                }
            }
        }

        Spacer(Modifier.height(8.dp))
        Text(
            when {
                nfc.pendingWrite != null -> "🟡 等待贴卡写卡：${nfc.pendingWrite}"
                exec.busy -> "🟡 正在下发执行 ..."
                else -> exec.status
            },
            fontSize = 13.sp,
            color = when {
                nfc.pendingWrite != null || exec.busy -> extendedColor.warning
                exec.status.startsWith("❌") -> MaterialTheme.colorScheme.error
                exec.status.startsWith("✅") || exec.status.startsWith("🎴") -> extendedColor.success
                else -> MaterialTheme.colorScheme.onSurfaceVariant
            },
            modifier = Modifier.fillMaxWidth(),
        )
        if (nfc.pendingWrite != null) {
            androidx.compose.material3.TextButton(
                onClick = { nfc.cancelWrite() },
                modifier = Modifier.height(36.dp),
            ) { Text("取消写卡", fontSize = 12.sp) }
        }

        Spacer(Modifier.height(6.dp))
        Text(
            "限制：这批卡物理 UID 全部相同，必须先用「写入这张卡」写入不同的卡内 ID；" +
                "读卡时请只贴近手机，不要同时贴吧唧（两个读场会抢卡）；手机锁屏时可能无法读取。",
            fontSize = 11.sp,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
    }
}
