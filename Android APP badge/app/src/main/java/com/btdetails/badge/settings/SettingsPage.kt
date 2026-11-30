package com.btdetails.badge.settings

import androidx.activity.compose.BackHandler
import androidx.compose.animation.Crossfade
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.testTag
import com.btdetails.badge.BadgeViewModel
import com.btdetails.badge.BleState
import com.btdetails.badge.permissions.PermissionManager
import kotlinx.coroutines.flow.MutableStateFlow

/**
 * 设置页 Tab（2026-11-11 信息架构重构）。
 *
 * 结构：首页分类入口 → 二级子页。
 *  - [SettingsHomeScreen]：设备状态条 + 9 个分类入口，一屏内看全；
 *  - [SettingsDetailScreen]：每类 2~4 张设置卡，进去基本不用滚动。
 *
 * 本次重构只改变「设置项怎么摆、怎么到达」，卡片实现、ViewModel 状态、
 * BLE 调用与权限流程全部原样复用，未新增也未删减任何设置项。
 */
@Composable
internal fun SettingsPageScreen(
    vm: BadgeViewModel,
    permissions: PermissionManager,
    phoneNfc: PhoneNfcState,
    modifier: Modifier = Modifier
) {
    val ble by vm.bleService.collectAsState()
    /* 离开设置页（切 Tab/返回）时主动中止 NFC 分片会话：
     * 发送协程会在下一检查点退出并向固件补发 ABORT(flags bit1)，避免固件侧残留半帧会话。 */
    val bleRef = rememberUpdatedState(ble)
    DisposableEffect(Unit) {
        onDispose { bleRef.value?.cancelNfcFileWrite() }
    }
    val bleState by (ble?.state ?: remember {
        MutableStateFlow(BleState.Idle)
    }).collectAsState()
    val devInfo by (ble?.devInfoResult ?: remember {
        MutableStateFlow<String?>(null)
    }).collectAsState()
    /* 固件能力集: 固件实际暴露的 BLE 服务短 UUID 集合(由 GATT 服务发现结果生成)。
     * 固件未实现的服务(通知推送 0x1100 / NFC 编辑 0x1200 / 设备配置 0x1400)
     * 据此把入口置灰, 避免用户点到"必然失败且无明确反馈"的功能。
     * OTA 固件升级已于 2026-11-04 整体下线（仅保留 USB 烧录），不再出现在能力集。 */
    val capabilities by (ble?.capabilities ?: remember {
        MutableStateFlow<Set<Int>>(emptySet())
    }).collectAsState()
    /* 未连接时 capabilities 为空, 此时不应把入口全部置灰(会让人误以为功能缺失),
     * 故只在"已连接且能力集非空"时才判定为不支持。 */
    val connected = bleState is BleState.Connected
    fun unsupported(shortUuid: Int) =
        connected && capabilities.isNotEmpty() && !capabilities.contains(shortUuid)

    val enableCloud by vm.enableCloud.collectAsState()

    /* 用 String 存分类名而非枚举本身：rememberSaveable 不必自定义 Saver，
     * 进程重建/旋转后仍停留在原来的子页。 */
    var openSectionName by rememberSaveable { mutableStateOf<String?>(null) }
    val openSection = SettingsSection.fromName(openSectionName)

    BackHandler(enabled = openSection != null) { openSectionName = null }

    Crossfade(
        targetState = openSection,
        modifier = modifier.testTag("settings_page"),
        label = "settingsPage",
    ) { section ->
        if (section == null) {
            SettingsHomeScreen(
                bleState = bleState,
                enableCloud = enableCloud,
                onOpen = { openSectionName = it.name },
            )
        } else {
            SettingsDetailScreen(
                section = section,
                onBack = { openSectionName = null },
                vm = vm,
                permissions = permissions,
                ble = ble,
                bleState = bleState,
                devInfo = devInfo,
                connected = connected,
                unsupported = { unsupported(it) },
                phoneNfc = phoneNfc,
            )
        }
    }
}
