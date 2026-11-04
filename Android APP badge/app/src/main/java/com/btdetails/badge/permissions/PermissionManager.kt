package com.btdetails.badge.permissions

import android.Manifest
import android.app.Activity
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.net.Uri
import android.os.Build
import android.provider.Settings
import androidx.activity.ComponentActivity
import androidx.activity.result.contract.ActivityResultContracts
import androidx.annotation.RequiresApi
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

    private var onAllGranted: (() -> Unit)? = null
    private var onDenied: ((List<String>) -> Unit)? = null

    private val requestLauncher = activity.registerForActivityResult(
        ActivityResultContracts.RequestMultiplePermissions()
    ) { map ->
        val denied = map.filter { !it.value }.map { it.key }
        recomputeFlags()
        if (denied.isEmpty()) {
            onAllGranted?.invoke()
        } else {
            onDenied?.invoke(denied)
        }
        onAllGranted = null
        onDenied = null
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
        this.onAllGranted = onAllGranted
        this.onDenied = onDenied
        requestLauncher.launch(permissions())
    }

    fun permissions(): Array<String> {
        val list = mutableListOf(Manifest.permission.RECORD_AUDIO)
        when {
            Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU -> {
                list += Manifest.permission.BLUETOOTH_SCAN
                list += Manifest.permission.BLUETOOTH_CONNECT
                list += Manifest.permission.READ_MEDIA_IMAGES
                /* Android 13+: 缺此权限时前台服务的常驻通知会被系统隐藏,
                 * 用户看不到"服务运行中", 且 APP 无法发出任何提示。 */
                list += Manifest.permission.POST_NOTIFICATIONS
            }
            Build.VERSION.SDK_INT >= Build.VERSION_CODES.S -> {
                // Android 12/12L: BLUETOOTH_SCAN 已声明 neverForLocation, 扫描无需位置权限;
                // 且 Manifest 中 ACCESS_FINE_LOCATION 带 maxSdkVersion="30", 在此申请必然被拒,
                // 故只申请蓝牙运行时权限 + 存储权限
                list += Manifest.permission.BLUETOOTH_SCAN
                list += Manifest.permission.BLUETOOTH_CONNECT
                list += Manifest.permission.READ_EXTERNAL_STORAGE
            }
            else -> {
                list += Manifest.permission.ACCESS_FINE_LOCATION
                list += Manifest.permission.ACCESS_COARSE_LOCATION
                list += Manifest.permission.READ_EXTERNAL_STORAGE
            }
        }
        // FOREGROUND_SERVICE 是安装权限，但 API 34+ 需运行时申请
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            // No-op：前台服务权限自动授予
        }
        return list.toTypedArray()
    }

    companion object {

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
