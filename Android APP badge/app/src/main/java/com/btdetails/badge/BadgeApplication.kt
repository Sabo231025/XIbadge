package com.btdetails.badge

import android.app.Application
import android.content.Context
import android.os.Build
import android.os.Process
import android.util.Log
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.launch
import java.io.File
import java.io.FileWriter
import java.io.PrintWriter
import java.io.StringWriter
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

/**
 * P3.3: 自定义 Application —— 安装全局未捕获异常处理器 + 崩溃日志持久化。
 *
 * 原项目未安装 UncaughtExceptionHandler: 任何协程外的未捕获异常(含后台线程 NPE/
 * IO 异常/Android 系统回调异常)直接崩溃进程, 崩溃栈仅在 logcat, 用户未连 ADB
 * 时无任何回溯。
 *
 * 修复:
 *  1) Application.onCreate 时接管 defaultUncaughtExceptionHandler, 捕获后将
 *     完整信息(时间/版本/设备/线程/异常栈)写入 filesDir/crash/crash_<ts>.txt
 *  2) 仍调用原 defaultHandler 执行系统默认行为(弹出"应用已停止"对话框 + 杀进程),
 *     避免用户误以为 APP 卡死。
 *  3) 提供 [CrashLogger.getPendingCrashes] 供启动时 UI 读取未处理的崩溃记录,
 *     提示用户反馈或上报。
 */
class BadgeApplication : Application() {

    val appScope = CoroutineScope(SupervisorJob() + Dispatchers.Default)

    override fun onCreate() {
        super.onCreate()
        instance = this
        CrashLogger.install(this)
        DiagLog.init(this)
    }

    companion object {
        lateinit var instance: BadgeApplication
            private set
    }
}

/**
 * 崩溃日志持久化与查询。单例, 由 BadgeApplication 在进程启动时 install。
 *
 * 日志文件结构: filesDir/crash/crash_yyyyMMdd_HHmmss_SSS.txt
 * 内容: 时间 / APP 版本 / 设备型号 / SDK / 进程ID / 线程 / Throwable 完整栈
 */
object CrashLogger {
    private const val TAG = "CrashLogger"
    private const val CRASH_DIR = "crash"
    private const val MAX_CRASH_FILES = 10
    /** 崩溃文件最长保留天数：数量未超限时也按时间清理，避免"只增不减" */
    private const val MAX_CRASH_AGE_DAYS = 7
    private const val DAY_MS = 24L * 60 * 60 * 1000
    /** 已提示过的崩溃文件后缀（改名后不再进入 getPendingCrashes） */
    private const val REPORTED_SUFFIX = ".reported"

    private lateinit var appContext: Context
    private var defaultHandler: Thread.UncaughtExceptionHandler? = null

    fun install(ctx: Context) {
        appContext = ctx.applicationContext
        defaultHandler = Thread.getDefaultUncaughtExceptionHandler()
        Thread.setDefaultUncaughtExceptionHandler { t, e ->
            handleUncaught(t, e)
            defaultHandler?.uncaughtException(t, e)
        }
        // 裁剪过旧崩溃文件, 避免无限堆积
        (ctx as? BadgeApplication)?.appScope?.launch(Dispatchers.IO) {
            trimCrashFiles()
        }
    }

    /** 将崩溃写入文件, IO 操作必须在调用默认 handler 之前(默认 handler 会杀进程)。 */
    private fun handleUncaught(t: Thread, e: Throwable) {
        runCatching {
            val dir = crashDir().apply { if (!exists()) mkdirs() }
            val ts = SimpleDateFormat("yyyyMMdd_HHmmss_SSS", Locale.US).format(Date())
            val file = File(dir, "crash_${ts}.txt")
            val sw = StringWriter()
            PrintWriter(sw).use { pw ->
                e.printStackTrace(pw)
            }
            val body = buildString {
                appendLine("Timestamp:    ${Date()}")
                appendLine("Version:      ${appVersion(appContext)}")
                appendLine("Manufacturer: ${Build.MANUFACTURER}")
                appendLine("Model:        ${Build.MODEL}")
                appendLine("SDK_INT:      ${Build.VERSION.SDK_INT}")
                appendLine("PID/TID:      ${Process.myPid()} / ${t.id}")
                appendLine("Thread:       ${t.name} (pri=${t.priority})")
                appendLine("--------------- StackTrace ---------------")
                append(sw.toString())
            }
            FileWriter(file, false).use { it.write(body) }
            Log.e(TAG, "崩溃已写入 ${file.absolutePath}")
            trimCrashFilesInternal(dir)
        }.onFailure {
            Log.e(TAG, "崩溃日志写入失败: ${it.message}")
        }
    }

    fun crashDir(): File = File(appContext.filesDir, CRASH_DIR)

    /** 返回当前未处理的崩溃文件列表(按时间倒序)。UI 可展示或上报, 处理完毕后 [markReported] 删。 */
    fun getPendingCrashes(): List<File> {
        val dir = crashDir()
        if (!dir.exists()) return emptyList()
        return dir.listFiles { f -> f.isFile && f.name.startsWith("crash_") && f.name.endsWith(".txt") }
            ?.sortedByDescending { it.lastModified() }
            ?: emptyList()
    }

    /**
     * 标记为已提示：把 `crash_xxx.txt` 改名为 `crash_xxx.txt.reported`。
     *
     * 用改名而不是直接删除，是为了保留原始日志给 `adb pull` 排查；同时
     * [getPendingCrashes] 只列出 `.txt`，改名后就不会在每次启动时重复 toast。
     * 改名失败（少数文件系统）时退化为删除，保证提示不会无限重复。
     */
    fun markReported(files: List<File>) {
        files.forEach { f ->
            val renamed = runCatching { f.renameTo(File(f.parentFile, f.name + REPORTED_SUFFIX)) }
                .getOrDefault(false)
            if (!renamed) runCatching { f.delete() }
        }
    }

    private fun trimCrashFiles() = trimCrashFilesInternal(crashDir())

    /**
     * 按「数量上限 + 保留天数」裁剪崩溃文件。
     *
     * 注意不能写成 `while (files.size > MAX) files.first().delete()`：listFiles 返回的是
     * 固定长度 List，删除元素后 size 不变，循环永不退出（且循环体无任何阻塞），
     * 会分别在启动协程和 UncaughtExceptionHandler 里形成无限空转 —— 后者会让进程
     * 永远走不到默认 handler 的退出路径，表现为崩溃后黑屏且不弹"应用已停止"。
     * 因此这里先算出需要删除的条数，逐条删除后直接返回，删除失败也不重试。
     */
    private fun trimCrashFilesInternal(dir: File) {
        if (!dir.exists()) return
        // 含已提示的 *.txt.reported：它们同样要参与数量/天数清理，否则会永久堆积
        val files = dir.listFiles { f -> f.isFile && f.name.startsWith("crash_") }
            ?.sortedBy { it.lastModified() }
            ?: return
        val excess = (files.size - MAX_CRASH_FILES).coerceAtLeast(0)
        val ageCutoff = System.currentTimeMillis() - MAX_CRASH_AGE_DAYS * DAY_MS
        files.forEachIndexed { index, f ->
            if (index < excess || f.lastModified() < ageCutoff) {
                runCatching { f.delete() }
            }
        }
    }

    private fun appVersion(ctx: Context): String {
        return runCatching {
            val pi = ctx.packageManager.getPackageInfo(ctx.packageName, 0)
            "${pi.versionName} (${pi.longVersionCode})"
        }.getOrDefault("unknown")
    }
}
