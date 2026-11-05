package com.btdetails.badge.permissions

import android.Manifest
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.net.Uri
import android.os.Build
import android.provider.Settings
import androidx.activity.ComponentActivity
import androidx.activity.result.contract.ActivityResultContracts
import androidx.core.content.ContextCompat
import androidx.fragment.app.Fragment
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow

/**
 * 权限适配工具（v1.1：Android 9-16+ 全版本）
 *
 * 设计原则：
 *  - 声明式权限组：按系统版本自动选择所需权限列表
 *  - 调用侧只需 `requestAll()`，内部处理：
 *       API 28-30: ACCESS_FINE_LOCATION + RECORD_AUDIO + READ_EXTERNAL_STORAGE
 *       API 31-32: BLUETOOTH_SCAN + BLUETOOTH_CONNECT
 *                  (SCAN 在 Manifest 中已声明 neverForLocation, 扫描无需位置权限;
 *                   ACCESS_FINE_LOCATION 在 Manifest 中限 maxSdkVersion="30",
 *                   若在此分支申请将永远被拒, 导致"一键申请"永远报未授予)
 *       API 33+:   BLUETOOTH_SCAN/CONNECT + RECORD_AUDIO + READ_MEDIA_IMAGES
 *  - 永久拒绝 → 跳转应用设置页
 *  - 通知监听权限另走 Settings.ACTION_NOTIFICATION_LISTENER_SETTINGS
 *
 * 使用方式：在 Activity/Fragment `onCreate` 处 `register(this)` 绑定生命周期。
 */
class PermissionManager(private val activity: ComponentActivity) {

    private val _bleReady = MutableStateFlow(false)
    val bleReady: StateFlow<Boolean> = _bleReady.asStateFlow()
    private val _storageReady = MutableStateFlow(false)
    val storageReady: StateFlow<Boolean> = _storageReady.asStateFlow()
    private val _micReady = MutableStateFlow(false)
    val micReady: StateFlow<Boolean> = _micReady.asStateFlow()

    /**
     * 待处理的申请队列。
     *
     * 原先用两个单槽字段存回调：ImagePage 与设置页共用同一个实例（由 Activity 注入），
     * 若两次请求在第一次结果回来前发生，后一次会把前一次的回调覆盖掉，前一个调用方
     * 永远收不到结果。改为队列后，一次只有一个请求在飞，其余排队依次执行。
     */
    private data class PendingRequest(
        val perms: Array<String>,
        val onAllGranted: () -> Unit,
        val onDenied: (List<String>) -> Unit,
    )

    private val pending = ArrayDeque<PendingRequest>()
    private var inFlight: PendingRequest? = null

    private val requestLauncher = activity.registerForActivityResult(
        ActivityResultContracts.RequestMultiplePermissions()
    ) { map ->
        val denied = map.filter { !it.value }.map { it.key }
        recomputeFlags()
        val req = inFlight
        inFlight = null
        if (req != null) {
            if (denied.isEmpty()) req.onAllGranted() else req.onDenied(denied)
        }
        launchNext()
    }

    fun recomputeFlags() {
        _bleReady.value = hasBlePermissions(activity)
        _storageReady.value = hasStoragePermission(activity)
        _micReady.value = ContextCompat.checkSelfPermission(activity,
            Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED
    }

    fun requestAll(
        onAllGranted: () -> Unit = {},
        onDenied: (List<String>) -> Unit = {}
    ) {
        pending.addLast(PendingRequest(permissions(), onAllGranted, onDenied))
        launchNext()
    }

    /** 启动队列中的下一个申请；已有请求在飞时直接返回，等回调里再推进 */
    private fun launchNext() {
        if (inFlight != null) return
        val next = pending.removeFirstOrNull() ?: return
        inFlight = next
        requestLauncher.launch(next.perms)
    }

    /** 蓝牙所需的运行时权限（Android 12+ 为 BLUETOOTH_*, 更低版本为位置权限） */
    fun blePermissions(): Array<String> = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
        // BLUETOOTH_SCAN 已声明 neverForLocation, 扫描无需位置权限;
        // 且 Manifest 中 ACCESS_FINE_LOCATION 带 maxSdkVersion="30", 在此申请必然被拒
        arrayOf(Manifest.permission.BLUETOOTH_SCAN, Manifest.permission.BLUETOOTH_CONNECT)
    } else {
        arrayOf(Manifest.permission.ACCESS_FINE_LOCATION,
            Manifest.permission.ACCESS_COARSE_LOCATION)
    }

    /** 存储权限（Android 13+ 为 READ_MEDIA_IMAGES） */
    private fun storagePermission(): String =
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU)
            Manifest.permission.READ_MEDIA_IMAGES
        else
            Manifest.permission.READ_EXTERNAL_STORAGE

    /**
     * 图片页实际需要的权限：蓝牙 + 存储 + 麦克风。
     * 不再捆绑 POST_NOTIFICATIONS——它与选图/推图无关，打包申请会在选图场景弹无关弹窗。
     */
    fun imagePermissions(): Array<String> =
        blePermissions() + storagePermission() + Manifest.permission.RECORD_AUDIO

    fun permissions(): Array<String> {
        val list = imagePermissions().toMutableList()
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            /* Android 13+: 缺此权限时前台服务的常驻通知会被系统隐藏,
             * 用户看不到"服务运行中", 且 APP 无法发出任何提示。 */
            list += Manifest.permission.POST_NOTIFICATIONS
        }
        return list.toTypedArray()
    }

    fun isGranted(permission: String): Boolean =
        ContextCompat.checkSelfPermission(activity, permission) == PackageManager.PERMISSION_GRANTED

    /**
     * 找出"永久拒绝"的权限：系统不会再弹窗，只能引导用户去应用设置手动开启。
     *
     * 判定需要"曾经申请过"的前置条件——从未申请时
     * `shouldShowRequestPermissionRationale` 同样返回 false，无法与永久拒绝区分。
     */
    fun permanentlyDenied(perms: Array<String>): List<String> {
        if (!hasAskedRuntimePermissions()) return emptyList()
        return perms.filter { p ->
            !isGranted(p) && !activity.shouldShowRequestPermissionRationale(p)
        }
    }

    private fun prefs() =
        activity.getSharedPreferences("permission_state", Context.MODE_PRIVATE)

    fun hasAskedRuntimePermissions(): Boolean =
        prefs().getBoolean(KEY_ASKED_RUNTIME, false)

    /** 发起运行时权限申请前调用，供后续区分"从未申请"与"永久拒绝" */
    fun markRuntimePermissionsAsked() {
        prefs().edit().putBoolean(KEY_ASKED_RUNTIME, true).apply()
    }

    companion object {

        private const val KEY_ASKED_RUNTIME = "asked_runtime_perms"


        fun hasBlePermissions(ctx: Context): Boolean {
            val scan = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S)
                ContextCompat.checkSelfPermission(ctx, Manifest.permission.BLUETOOTH_SCAN) == PackageManager.PERMISSION_GRANTED
            else
                ContextCompat.checkSelfPermission(ctx, Manifest.permission.ACCESS_FINE_LOCATION) == PackageManager.PERMISSION_GRANTED
            val connect = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S)
                ContextCompat.checkSelfPermission(ctx, Manifest.permission.BLUETOOTH_CONNECT) == PackageManager.PERMISSION_GRANTED
            else true
            return scan && connect
        }

        fun hasStoragePermission(ctx: Context): Boolean {
            return if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU)
                ContextCompat.checkSelfPermission(ctx, Manifest.permission.READ_MEDIA_IMAGES) == PackageManager.PERMISSION_GRANTED
            else
                ContextCompat.checkSelfPermission(ctx, Manifest.permission.READ_EXTERNAL_STORAGE) == PackageManager.PERMISSION_GRANTED
        }

        fun hasMicPermission(ctx: Context) =
            ContextCompat.checkSelfPermission(ctx, Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED

        /** Android 13+ 是否具备发布通知的权限(低于 13 恒为 true) */
        fun hasNotificationPermission(ctx: Context): Boolean {
            if (Build.VERSION.SDK_INT < Build.VERSION_CODES.TIRAMISU) return true
            return ContextCompat.checkSelfPermission(
                ctx, Manifest.permission.POST_NOTIFICATIONS
            ) == PackageManager.PERMISSION_GRANTED
        }

        fun hasNotificationListenerEnabled(ctx: Context): Boolean {
            val flat = Settings.Secure.getString(ctx.contentResolver,
                "enabled_notification_listeners")
            if (flat.isNullOrBlank()) return false
            return flat.split(':').any { it.startsWith(ctx.packageName) }
        }

        fun openAppSettings(ctx: Context) {
            ctx.startActivity(Intent(Settings.ACTION_APPLICATION_DETAILS_SETTINGS).apply {
                data = Uri.fromParts("package", ctx.packageName, null)
                addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
            })
        }

        fun openNotificationListenerSettings(ctx: Context) {
            ctx.startActivity(Intent(Settings.ACTION_NOTIFICATION_LISTENER_SETTINGS).apply {
                addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
            })
        }
    }
}

// 重载便于 Fragment 调用
fun PermissionManager(fragment: Fragment): PermissionManager =
    PermissionManager(fragment.requireActivity())
