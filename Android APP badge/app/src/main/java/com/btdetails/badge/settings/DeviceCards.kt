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
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Bluetooth
import androidx.compose.material.icons.outlined.BluetoothDisabled
import androidx.compose.material.icons.outlined.PermDeviceInformation
import androidx.compose.material.icons.outlined.Refresh
import androidx.compose.material.icons.outlined.SmartButton
import androidx.compose.material.icons.outlined.SpeakerPhone
import androidx.compose.material.icons.outlined.Timer
import androidx.compose.material.icons.outlined.Warning
import androidx.compose.material.icons.outlined.Wifi
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.PasswordVisualTransformation
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.btdetails.badge.BadgeViewModel
import com.btdetails.badge.BleProtocol
import com.btdetails.badge.BleService
import com.btdetails.badge.BleState
import com.btdetails.badge.BuildConfig
import com.btdetails.badge.ui.components.CardItem
import com.btdetails.badge.ui.theme.BadgeRadius
import com.btdetails.badge.ui.theme.BadgeSizes
import com.btdetails.badge.ui.theme.BadgeSpacing
import org.json.JSONObject

// ==================== A0 / A5 ~ A8 设备连接、快捷操作、媒体、WiFi、时间、设备信息 ====================

@Composable
internal fun DeviceConnectionCard(ble: BleService?, bleState: BleState) {
    // A0 设备连接状态
    CardItem(Icons.Outlined.Bluetooth, "设备连接状态") {
        Row(
            verticalAlignment = Alignment.CenterVertically,
            modifier = Modifier.fillMaxWidth()
        ) {
            Column(Modifier.weight(1f)) {
                Row(verticalAlignment = Alignment.CenterVertically) {
                    Icon(
                        if (bleState is BleState.Connected) Icons.Outlined.Bluetooth
                        else Icons.Outlined.BluetoothDisabled,
                        null,
                        tint = if (bleState is BleState.Connected) MaterialTheme.colorScheme.primary
                               else MaterialTheme.colorScheme.outline,
                        modifier = Modifier.size(26.dp)
                    )
                    Spacer(Modifier.width(8.dp))
                    Text(
                        when (val s = bleState) {
                            is BleState.Connected -> "已连接 ${s.deviceName}"
                            is BleState.Scanning -> "扫描中..."
                            is BleState.Connecting -> "连接中..."
                            is BleState.Disconnected -> "已断开"
                            else -> "未连接"
                        },
                        fontSize = 15.sp,
                        fontWeight = FontWeight.W600
                    )
                }
                if (bleState is BleState.Connected) {
                    Spacer(Modifier.height(6.dp))
                    Text(
                        "MAC: ${(bleState as BleState.Connected).mac}   RSSI: ${(bleState as BleState.Connected).rssi} dBm",
                        fontSize = 12.sp,
                        color = MaterialTheme.colorScheme.onSurfaceVariant
                    )
                }
            }
            OutlinedButton(
                onClick = { ble?.readDeviceInfo() },
                modifier = Modifier.height(48.dp)
            ) {
                Icon(Icons.Outlined.Refresh, null, Modifier.size(18.dp))
                Spacer(Modifier.width(6.dp))
                Text("读取设备信息", fontSize = 14.sp)
            }
        }
    }
}

@Composable
internal fun QuickActionsCard(ble: BleService?, vm: BadgeViewModel) {
    // A5 快捷操作：仅保留非破坏性动作
    CardItem(Icons.Outlined.SmartButton, "快捷操作") {
        OutlinedButton(
            onClick = { ble?.beep(300); vm.toast("吧唧蜂鸣中...") },
            modifier = Modifier.fillMaxWidth().height(BadgeSizes.buttonHeight)
        ) { Text("蜂鸣", style = MaterialTheme.typography.labelLarge) }
    }

}

/** 危险操作分级：重启/关机单独成卡，error 描边与说明文字降低误触 */
@Composable
internal fun DangerZoneCard(ble: BleService?, vm: BadgeViewModel) {
    var showPowerOffDialog by remember { mutableStateOf(false) }

    Surface(
        shape = BadgeRadius.cardShape,
        color = MaterialTheme.colorScheme.surface,
        border = BorderStroke(1.dp, MaterialTheme.colorScheme.error.copy(alpha = 0.4f)),
        modifier = Modifier.fillMaxWidth(),
    ) {
        Column(
            Modifier.padding(BadgeSizes.cardPad),
            verticalArrangement = Arrangement.spacedBy(BadgeSpacing.sm)
        ) {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(BadgeSpacing.xs),
            ) {
                Icon(
                    Icons.Outlined.Warning,
                    contentDescription = null,
                    tint = MaterialTheme.colorScheme.error,
                    modifier = Modifier.size(BadgeSizes.iconInline),
                )
                Text(
                    "重启 / 关机",
                    style = MaterialTheme.typography.titleMedium,
                    color = MaterialTheme.colorScheme.error,
                )
            }
            Text(
                "重启会中断当前图片/文件传输；关机后需手动上电才能恢复。",
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(BadgeSpacing.sm)
            ) {
                OutlinedButton(
                    onClick = { ble?.reboot(); vm.toast("设备重启中...") },
                    modifier = Modifier.weight(1f).height(BadgeSizes.buttonHeight),
                    colors = ButtonDefaults.outlinedButtonColors(contentColor = MaterialTheme.colorScheme.error)
                ) { Text("重启", style = MaterialTheme.typography.labelLarge) }
                OutlinedButton(
                    onClick = { showPowerOffDialog = true },
                    modifier = Modifier.weight(1f).height(BadgeSizes.buttonHeight),
                    colors = ButtonDefaults.outlinedButtonColors(contentColor = MaterialTheme.colorScheme.error)
                ) { Text("关机", style = MaterialTheme.typography.labelLarge) }
            }
        }
    }

    if (showPowerOffDialog) {
        AlertDialog(
            onDismissRequest = { showPowerOffDialog = false },
            title = { Text("关机确认", style = MaterialTheme.typography.titleMedium) },
            text = { Text("确定要关闭吧唧设备吗？", style = MaterialTheme.typography.bodyMedium) },
            confirmButton = {
                TextButton(onClick = {
                    ble?.powerOff()
                    vm.toast("设备已关机")
                    showPowerOffDialog = false
                }) { Text("关机") }
            },
            dismissButton = {
                TextButton(onClick = { showPowerOffDialog = false }) { Text("取消") }
            }
        )
    }
}

@Composable
internal fun MediaControlCard(ble: BleService?, vm: BadgeViewModel) {
    // A6 媒体控制
    CardItem(Icons.Outlined.SpeakerPhone, "媒体控制（视频）") {
        /* 固件解码器只支持 MJPEG(ESP32-S3 无 H.264 解码), 支持后缀 .avi/.mjpeg/.mjpg。
         * 原默认 demo.mp4 + 提示 "(.mp4)" 会让人直接放普通手机视频上去 → 必然播不了。 */
        var vname by remember { mutableStateOf("demo.avi") }
        Row(
            verticalAlignment = Alignment.CenterVertically,
            modifier = Modifier.fillMaxWidth()
        ) {
            OutlinedTextField(
                value = vname,
                onValueChange = { s ->
                    // ASCII 白名单过滤，与固件 img_filename_valid 一致
                    vname = s.filter { c ->
                        c in 'a'..'z' || c in 'A'..'Z' || c in '0'..'9' ||
                        c == '-' || c == '_' || c == '.'
                    }.take(22)
                },
                modifier = Modifier.weight(1f),
                label = { Text("视频文件名(.avi/.mjpeg)", fontSize = 13.sp) },
                singleLine = true
            )
            Spacer(Modifier.width(10.dp))
            Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                Button(
                    onClick = {
                        /* 固件只有 MJPEG 解码器: 后缀不对时直接提示, 而不是发过去
                         * 后设备静默无反应(用户会以为"视频功能坏了")。 */
                        val supported = vname.endsWith(".avi", true) ||
                                vname.endsWith(".mjpeg", true) ||
                                vname.endsWith(".mjpg", true)
                        if (supported) {
                            ble?.playVideo(vname); vm.toast("已发送播放")
                        } else {
                            vm.toast("仅支持 MJPEG 视频(.avi/.mjpeg)，普通 mp4 需先用 ffmpeg 转码")
                        }
                    },
                    modifier = Modifier.height(48.dp),
                    contentPadding = PaddingValues(
                        horizontal = 16.dp, vertical = 0.dp
                    )
                ) { Text("播放", fontSize = 14.sp) }
                OutlinedButton(
                    onClick = { ble?.stopVideo(); vm.toast("已停止") },
                    modifier = Modifier.height(48.dp),
                    contentPadding = PaddingValues(
                        horizontal = 16.dp, vertical = 0.dp
                    )
                ) { Text("停止", fontSize = 14.sp) }
            }
        }
    }
}

@Composable
internal fun WifiConfigCard(ble: BleService?, vm: BadgeViewModel) {
    // A7 WiFi + 时间
    CardItem(Icons.Outlined.Wifi, "WiFi 配置") {
        var ssid by remember { mutableStateOf("") }
        var pwd by remember { mutableStateOf("") }
        // 输入被字节上限截断时给出明确提示，避免"填了长密码连不上"却不知道为什么
        var ssidCut by remember { mutableStateOf(false) }
        var pwdCut by remember { mutableStateOf(false) }
        Column(verticalArrangement = Arrangement.spacedBy(10.dp)) {
            Row(verticalAlignment = Alignment.Bottom) {
                Column(
                    modifier = Modifier.weight(1f),
                    verticalArrangement = Arrangement.spacedBy(10.dp)
                ) {
                    OutlinedTextField(
                        value = ssid,
                        // P0 修复：SSID 上限是 32 字节(802.11 标准)，中文按 UTF-8 字节截断
                        onValueChange = {
                            val t = BleProtocol.truncateUtf8Bytes(it, 32)
                            ssidCut = t != it
                            ssid = t
                        },
                        label = { Text("WiFi SSID", fontSize = 13.sp) },
                        singleLine = true,
                        isError = ssidCut,
                        supportingText = if (ssidCut) {
                            { Text("已超出 32 字节上限，多余部分未保留", fontSize = 13.sp, color = MaterialTheme.colorScheme.error) }
                        } else null,
                        modifier = Modifier.fillMaxWidth()
                    )
                    OutlinedTextField(
                        value = pwd,
                        // P0 修复：密码上限是 64 字节，中文按 UTF-8 字节截断（原 take(64) 按字符，
                        // 中文可达 192 字节 → 协议层校验异常未捕获 → APP 崩溃）
                        onValueChange = {
                            val t = BleProtocol.truncateUtf8Bytes(it, 64)
                            pwdCut = t != it
                            pwd = t
                        },
                        label = { Text("WiFi 密码", fontSize = 13.sp) },
                        singleLine = true,
                        // 密码不明文展示
                        visualTransformation = PasswordVisualTransformation(),
                        isError = pwdCut,
                        supportingText = if (pwdCut) {
                            { Text("已超出 64 字节上限，多余部分未保留", fontSize = 13.sp, color = MaterialTheme.colorScheme.error) }
                        } else null,
                        modifier = Modifier.fillMaxWidth()
                    )
                }
                Spacer(Modifier.width(10.dp))
                Button(
                    onClick = {
                        if (ssid.isBlank()) { vm.toast("请输入 SSID"); return@Button }
                        // 配置通道无 ACK 回执：按实际入队结果提示，文案不承诺"已生效"
                        val sent = ble?.sendWifiConfig(ssid, pwd) == true
                        vm.toast(
                            if (sent) "已发送 WiFi 配置，请观察设备连接状态"
                            else "发送失败：设备未连接或固件不支持 WiFi 配置"
                        )
                    },
                    modifier = Modifier.height(48.dp),
                    contentPadding = PaddingValues(
                        horizontal = 16.dp, vertical = 0.dp
                    )
                ) { Text("下发", fontSize = 14.sp) }
            }
        }
    }
}

@Composable
internal fun TimeSyncCard(ble: BleService?, vm: BadgeViewModel) {
    CardItem(Icons.Outlined.Timer, "时间同步") {
        Row(
            verticalAlignment = Alignment.CenterVertically,
            modifier = Modifier.fillMaxWidth()
        ) {
            Text(
                "将手机当前时间同步到吧唧 RTC",
                fontSize = 14.sp,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
                modifier = Modifier.weight(1f)
            )
            Button(
                onClick = { ble?.sendTimeSync(); vm.toast("已下发时间同步") },
                modifier = Modifier.height(48.dp)
            ) {
                Text("立即同步", fontSize = 14.sp)
            }
        }
    }
}

@Composable
internal fun DeviceInfoCard(devInfo: String?) {
    // A8 设备信息
    CardItem(Icons.Outlined.PermDeviceInformation, "设备信息") {
        val info = devInfo
        val parsed = runCatching { info?.let { parseDeviceInfo(it) } }.getOrNull()
        Column(
            modifier = Modifier.fillMaxWidth(),
            verticalArrangement = Arrangement.spacedBy(6.dp)
        ) {
            if (parsed != null) {
                parsed.forEach { (k, v) ->
                    Text("$k: $v", fontSize = 14.sp, color = MaterialTheme.colorScheme.onSurface)
                }
            } else if (info != null) {
                Text(info, fontSize = 14.sp, color = MaterialTheme.colorScheme.onSurface)
            } else {
                Text(
                    "尚未读取（点击「读取设备信息」按钮获取固件版本/分辨率等信息）",
                    fontSize = 14.sp,
                    color = MaterialTheme.colorScheme.onSurfaceVariant
                )
            }
            HorizontalDivider(Modifier.padding(top = 4.dp))
            Text(
                "APP 版本：${BuildConfig.VERSION_NAME} (${BuildConfig.VERSION_CODE})",
                fontSize = 12.sp,
                color = MaterialTheme.colorScheme.onSurfaceVariant
            )
            Text(
                "协议版本：v${BleProtocol.VERSION}",
                fontSize = 12.sp,
                color = MaterialTheme.colorScheme.onSurfaceVariant
            )
        }
    }
}

private fun parseDeviceInfo(json: String): List<Pair<String, String>> {
    val out = mutableListOf<Pair<String, String>>()
    runCatching {
        val o = JSONObject(json.trim().trim('"'))
        for (k in o.keys()) {
            val v = o.opt(k)?.toString() ?: continue
            out += when (k) {
                "fw" -> "固件版本" to v
                "chip" -> "芯片型号" to v
                "scr" -> "屏幕分辨率" to v
                "sd" -> "SD卡容量" to v
                "wifi_ip" -> "WiFi IP" to v
                "nfc_chip" -> "NFC芯片" to v
                else -> k to v
            }
        }
    }
    return out
}
