package com.btdetails.badge

import android.util.Log
import kotlin.contracts.ExperimentalContracts
import kotlin.contracts.InvocationKind
import kotlin.contracts.contract

/**
 * P3.5: 统一 runCatching 日志封装 —— 避免每处 try/catch 写散且漏掉 Log.e。
 *
 * 行为:
 *  - T? 为 null → Result.failure(NullPointerException), 打印 E
 *  - 抛 Throwable → Result.failure(t), 打印 E(tag,"$desc 失败",t)
 *  - 成功 → Result.success(v)
 *  正常路径不会打日志(仅异常时), 不污染 logcat。
 */
@OptIn(ExperimentalContracts::class)
inline fun <T> runCatchingLog(tag: String, desc: String? = null, block: () -> T): Result<T> {
    contract { callsInPlace(block, InvocationKind.UNKNOWN) }
    return runCatching { block() }
        .onFailure { t ->
            val what = if (desc.isNullOrBlank()) "操作" else desc
            Log.e(tag, "$what 失败: ${t.message}", t)
        }
}

/** P3.5: DashScope / 云端通用错误分类 —— 用于 UI 给用户精准提示 ("API Key 错误" vs "流量超限" vs "请检查网络")。 */
sealed interface CloudError {
    /** 本地 IO/网络层失败, 无 HTTP 响应 (未连上或连接中断) */
    data class Network(val cause: Throwable) : CloudError
    /** 4xx: 鉴权 (401/403) / 参数 (400) / 未找到模型 (404) 等 */
    data class Client(val httpCode: Int, val body: String?) : CloudError
    /** 429 / QPS 超限 / 并发超限 */
    data class RateLimited(val httpCode: Int, val body: String?) : CloudError
    /** 5xx: DashScope 服务端异常 */
    data class Server(val httpCode: Int, val body: String?) : CloudError
    /** 业务失败 (DashScope 200 但 code != "") */
    data class Business(val dashCode: String, val message: String?) : CloudError

    /** 给终端用户的单行提示, 不暴露密钥/堆栈 */
    fun userHint(): String = when (this) {
        is Network -> "网络连接失败，请检查网络后重试"
        is Client -> when (httpCode) {
            401, 403 -> "鉴权失败 (HTTP $httpCode)，请检查 DashScope API Key"
            400 -> "请求参数错误 (HTTP 400)，请检查模型配置"
            404 -> "接口不存在 (HTTP 404)，请检查模型/端点名称"
            else -> "请求失败 (HTTP $httpCode)"
        }
        is RateLimited -> "触发 DashScope 限流(HTTP $httpCode)，请稍后再试或升级套餐"
        is Server -> "DashScope 服务端错误 (HTTP $httpCode)，请稍后再试"
        is Business -> "DashScope 业务错误: $dashCode${message?.let{" ($it)"}?:""}"
    }
}

/**
 * 日志脱敏 + 截断：只用于 Log 输出，绝不把 API Key / Authorization 头写进日志。
 *
 * - `sk-xxx` → `sk-***`；`Bearer xxx` → `Bearer ***`
 * - JSON 里的 api_key/apiKey 值 → `***`
 * - 换行压平，超过 [maxLen] 截断并加 `…`
 */
fun redactForLog(text: String?, maxLen: Int = 300): String {
    if (text.isNullOrBlank()) return "(空)"
    var s = text
        .replace(Regex("""sk-[A-Za-z0-9_\-.]{6,}"""), "sk-***")
        .replace(Regex("""(?i)bearer\s+[A-Za-z0-9_\-.]{6,}"""), "Bearer ***")
        .replace(
            Regex("""(?i)"?(api[_-]?key|access[_-]?token)"?\s*[:=]\s*"[^"]*""""),
            "\"api_key\":\"***\""
        )
        .replace(Regex("""[\r\n\t]+"""), " ")
        .replace(Regex("""\s{2,}"""), " ")
        .trim()
    if (s.length > maxLen) s = s.take((maxLen - 1).coerceAtLeast(1)) + "…"
    return s
}

/**
 * 兜底诊断日志：部分厂商 ROM(vivo) 在 persist.sys.log.ctrl=no 时直接丢弃第三方应用的
 * logcat 输出, 且非 root 无法 setprop(实测 Permission denied)。调试构建下除 Log 外再
 * 追加一份到应用外部私有目录 diag.log（adb pull 可直接取），release 仍只走 Log。
 *
 * 只在 BuildConfig.DEBUG 且 init(context) 被调用后落盘；写入失败静默忽略，绝不影响业务。
 */
object DiagLog {
    private const val MAX_BYTES = 1024L * 1024
    private const val FILE_NAME = "diag.log"
    private val fmt = java.text.SimpleDateFormat("MM-dd HH:mm:ss.SSS", java.util.Locale.US)

    @Volatile private var target: java.io.File? = null

    fun init(context: android.content.Context) {
        if (!BuildConfig.DEBUG) return
        runCatching {
            val dir = context.getExternalFilesDir(null) ?: context.filesDir
            target = java.io.File(dir, FILE_NAME)
        }
    }

    fun i(tag: String, msg: String) {
        android.util.Log.i(tag, msg)
        append("I", tag, msg, null)
    }

    fun w(tag: String, msg: String) {
        android.util.Log.w(tag, msg)
        append("W", tag, msg, null)
    }

    fun e(tag: String, msg: String, tr: Throwable? = null) {
        android.util.Log.e(tag, msg, tr)
        append("E", tag, msg, tr)
    }

    private fun append(level: String, tag: String, msg: String, tr: Throwable?) {
        val f = target ?: return
        synchronized(this) {
            runCatching {
                if (f.length() > MAX_BYTES) f.delete()
                java.io.FileWriter(f, true).use { w ->
                    w.append(fmt.format(java.util.Date()))
                        .append(' ').append(level).append(' ')
                        .append(tag).append(": ").append(msg).append('\n')
                    if (tr != null) {
                        val sw = java.io.StringWriter()
                        tr.printStackTrace(java.io.PrintWriter(sw))
                        w.append(sw.toString())
                    }
                }
            }
        }
    }
}
