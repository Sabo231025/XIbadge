package com.btdetails.badge.settings

import android.content.Context
import android.os.Build
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Bluetooth
import androidx.compose.material.icons.outlined.Notifications
import androidx.compose.material.icons.outlined.SpeakerPhone
import androidx.compose.material.icons.outlined.Wifi
import androidx.compose.material3.Button
import androidx.compose.material3.FilterChip
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.btdetails.badge.BadgeViewModel
import com.btdetails.badge.BleService
import com.btdetails.badge.notify.NotifySyncLevel
import com.btdetails.badge.permissions.PermissionManager
import com.btdetails.badge.ui.components.CardItem
import com.btdetails.badge.ui.theme.extendedColors

// ==================== B. 权限与系统 ====================

@Composable
internal fun NotificationSyncCard(ctx: Context, ble: BleService?) {
    val extended = extendedColors()
    CardItem(Icons.Outlined.Notifications, "通知同步 → 吧唧屏幕") {
        val enabled = remember(ble) {
            PermissionManager.hasNotificationListenerEnabled(ctx) &&
                    (ble != null)
        }
        Row(
            verticalAlignment = Alignment.CenterVertically,
            modifier = Modifier.fillMaxWidth()
        ) {
            Text(
                if (enabled) "✓ 监听服务已启用，将把微信/QQ/短信/钉钉推送至吧唧"
                else "未启用：前往系统通知使用权设置",
                fontSize = 14.sp,
                modifier = Modifier.weight(1f),
                color = if (enabled) extended.success else extended.warning
            )
            Button(
                onClick = { PermissionManager.openNotificationListenerSettings(ctx) },
                modifier = Modifier.height(48.dp)
            ) {
                Text("前往设置", fontSize = 14.sp)
            }
        }
    }
}

@Composable
internal fun NotifySyncLevelCard(ctx: Context, vm: BadgeViewModel) {
    // P2-14: 级别持久化到 DataStore，通知监听服务直接读取，切换后立即生效
    val level = vm.settingsNotifySyncLevel.value
    val hint = when (level) {
        NotifySyncLevel.FULL -> "标题 + 正文；命中验证码规则时正文会替换为固定提示"
        NotifySyncLevel.TITLE_ONLY -> "只发送标题，正文不上屏（默认）"
        NotifySyncLevel.OFF -> "白名单应用的通知不再转发到吧唧"
    }
    CardItem(Icons.Outlined.Notifications, "通知同步级别",
        desc = "控制白名单应用向吧唧屏幕转发的内容范围") {
        Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(10.dp)
            ) {
                listOf(
                    NotifySyncLevel.FULL to "完整",
                    NotifySyncLevel.TITLE_ONLY to "仅标题",
                    NotifySyncLevel.OFF to "关闭",
                ).forEach { (lv, label) ->
                    FilterChip(
                        selected = level == lv,
                        onClick = { vm.saveNotifySyncLevel(ctx, lv) },
                        label = { Text(label, fontSize = 14.sp) },
                        modifier = Modifier.weight(1f).height(48.dp)
                    )
                }
            }
            Text(
                hint,
                fontSize = 12.sp,
                color = MaterialTheme.colorScheme.onSurfaceVariant
            )
        }
    }
}

@Composable
internal fun PermissionCard(
    ctx: Context,
    permissions: PermissionManager,
    vm: BadgeViewModel
) {
    val extended = extendedColors()
    Surface(
        shape = RoundedCornerShape(16.dp),
        tonalElevation = 2.dp,
        shadowElevation = 1.dp
    ) {
        Column(
            Modifier.fillMaxWidth().padding(16.dp),
            verticalArrangement = Arrangement.spacedBy(10.dp)
        ) {
            Row(verticalAlignment = Alignment.CenterVertically) {
                Icon(
                    Icons.Outlined.Bluetooth, null,
                    tint = MaterialTheme.colorScheme.primary, modifier = Modifier.size(22.dp)
                )
                Spacer(Modifier.width(10.dp))
                Text(
                    "运行时权限",
                    fontWeight = FontWeight.W600,
                    fontSize = 15.sp,
                    modifier = Modifier.weight(1f)
                )
                OutlinedButton(
                    onClick = {
                        permissions.requestAll(
                            onAllGranted = { vm.toast("✓ 权限全部授予") },
                            onDenied = { denied ->
                                val msg = "未授予：${denied.joinToString { it.substringAfterLast('.') }}"
                                vm.toast(msg)
                            }
                        )
                    },
                    modifier = Modifier.height(48.dp)
                ) { Text("一键申请", fontSize = 14.sp) }
            }
            val rows = listOf(
                Triple(Icons.Outlined.Bluetooth, "蓝牙 (BLE 扫描/连接)",
                    PermissionManager.hasBlePermissions(ctx)),
                Triple(Icons.Outlined.Wifi, "存储/相册 (读取图片)",
                    PermissionManager.hasStoragePermission(ctx)),
                Triple(Icons.Outlined.SpeakerPhone, "麦克风 (PTT 录音)",
                    PermissionManager.hasMicPermission(ctx)),
            )
            rows.forEach { (ic, label, ok) ->
                Row(verticalAlignment = Alignment.CenterVertically) {
                    Icon(
                        ic, null, Modifier.size(20.dp),
                        tint = if (ok) extended.success else MaterialTheme.colorScheme.error
                    )
                    Spacer(Modifier.width(10.dp))
                    Text(label, fontSize = 14.sp, modifier = Modifier.weight(1f))
                    Text(
                        if (ok) "✓ 已授权" else "✗ 未授权",
                        color = if (ok) extended.success else MaterialTheme.colorScheme.error,
                        fontWeight = FontWeight.W500,
                        fontSize = 14.sp
                    )
                }
            }
            HorizontalDivider(Modifier.padding(vertical = 6.dp))
            Text(
                "Android 版本：${Build.VERSION.RELEASE} (API ${Build.VERSION.SDK_INT})\n" +
                "设备：${Build.BRAND} ${Build.MODEL}",
                fontSize = 12.sp, color = MaterialTheme.colorScheme.onSurfaceVariant
            )
        }
    }
}
