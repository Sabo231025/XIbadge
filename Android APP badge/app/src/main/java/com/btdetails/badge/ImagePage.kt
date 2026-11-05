package com.btdetails.badge

import android.net.Uri
import android.os.Build
import androidx.activity.ComponentActivity
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.PickVisualMediaRequest
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.aspectRatio
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.verticalScroll
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Bluetooth
import androidx.compose.material.icons.outlined.Cached
import androidx.compose.material.icons.outlined.Check
import androidx.compose.material.icons.outlined.Close
import androidx.compose.material.icons.outlined.Delete
import androidx.compose.material.icons.outlined.FileOpen
import androidx.compose.material.icons.outlined.Image
import androidx.compose.material.icons.outlined.Photo
import androidx.compose.material.icons.outlined.PushPin
import androidx.compose.material.icons.outlined.UploadFile
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import coil.compose.AsyncImage
import com.btdetails.badge.permissions.PermissionManager
import com.btdetails.badge.ui.components.EmptyState
import com.btdetails.badge.ui.theme.BadgeRadius
import com.btdetails.badge.ui.theme.BadgeSizes
import com.btdetails.badge.ui.theme.BadgeSpacing
import com.btdetails.badge.ui.theme.pageContentPadding
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

/**
 * 图片页 Tab（v2.0 UI 美化版）
 *
 * 改进：
 *   - 操作按钮区从 88dp Grid 改为独立 Row + ElevatedButton
 *   - 所有按钮高度 ≥48dp，字体 14sp+
 *   - 卡片内边距 16dp，元素间距 12dp
 */
@Composable
fun ImagePage(
    vm: BadgeViewModel,
    permissions: PermissionManager,
    modifier: Modifier = Modifier
) {
    val ctx = LocalContext.current
    val scope = rememberCoroutineScope()
    val ble by vm.bleService.collectAsState()
    val state by (ble?.state ?: remember { MutableStateFlow(BleState.Idle) }).collectAsState()
    val xfer by (ble?.transferState ?: remember {
        MutableStateFlow<TransferState>(TransferState.Idle)
    }).collectAsState()

    val img by vm.selectedImage.collectAsState()
    var name by remember { mutableStateOf(vm.selectedImageName.value) }
    var processing by remember { mutableStateOf(false) }
    var lastJpeg by remember { mutableStateOf<ImageProcessor.Result?>(null) }

    // 永久拒绝后系统不再弹窗，只能引导用户去应用设置
    var needSettings by remember { mutableStateOf(false) }
    val permLauncher = rememberLauncherForActivityResult(
        ActivityResultContracts.RequestMultiplePermissions()) { m ->
        val denied = m.filterValues { !it }.keys.toTypedArray()
        if (denied.isEmpty()) {
            needSettings = false
            vm.toast("权限已授予")
        } else {
            needSettings = permissions.permanentlyDenied(denied).isNotEmpty()
            vm.toast(if (needSettings) "权限已被永久拒绝，请到「应用设置」中开启"
                     else "部分权限被拒绝，相关功能暂不可用")
        }
    }

    val legacyPicker = rememberLauncherForActivityResult(
        ActivityResultContracts.OpenDocument()) { uri: Uri? ->
        if (uri != null) {
            runCatching { ctx.contentResolver.takePersistableUriPermission(uri,
                android.content.Intent.FLAG_GRANT_READ_URI_PERMISSION) }
            vm.selectedImage.value = uri
            name = ImageProcessor.safeJpegName(
                "photo_${System.currentTimeMillis() % 1000000}", vm.imageIndex.value)
            vm.selectedImageName.value = name
            vm.imageIndex.value += 1
            lastJpeg = null
        }
    }
    val photoPicker = rememberLauncherForActivityResult(
        ActivityResultContracts.PickVisualMedia()) { u: Uri? ->
        if (u != null) {
            vm.selectedImage.value = u
            name = ImageProcessor.safeJpegName(
                "photo_${System.currentTimeMillis() % 1000000}", vm.imageIndex.value)
            vm.selectedImageName.value = name
            vm.imageIndex.value += 1
            lastJpeg = null
        }
    }

    // ===== 通用文件上传: GIF 动态壁纸 / 音频 / 视频 / NFC 映射表 =====
    var pendingFile by remember { mutableStateOf<Pair<String, ByteArray>?>(null) }  // (文件名, 字节)
    // P3-07: 上传成功即释放整包字节, 避免 5MB 文件常驻页面状态
    LaunchedEffect(xfer, pendingFile?.first) {
        val s = xfer
        if (s is TransferState.Success && pendingFile?.first == s.filename) pendingFile = null
    }
    val fileExtAllowed = remember { arrayOf("gif", "mp3", "wav", "avi", "mjpeg", "txt") }
    val filePicker = rememberLauncherForActivityResult(
        ActivityResultContracts.OpenDocument()) { uri: Uri? ->
        if (uri != null) {
            scope.launch {
                val picked = runCatching {
                    withContext(Dispatchers.IO) {
                        /* 大小预检: 先查 OpenableColumns.SIZE, 防止选中 1GB 视频
                         * 整读进内存 OOM(此前是 readBytes 后才判大小) */
                        ctx.contentResolver.query(uri, null, null, null, null)?.use { c ->
                            val szIdx = c.getColumnIndex(android.provider.OpenableColumns.SIZE)
                            if (c.moveToFirst() && szIdx >= 0 && !c.isNull(szIdx)) {
                                val sz = c.getLong(szIdx)
                                if (sz > BleProtocol.MAX_IMAGE_SIZE) {
                                    error("文件过大 ${sz / 1024 / 1024}MB（上限 5MB）")
                                }
                            }
                        }
                        val raw = ctx.contentResolver.openInputStream(uri)?.use { it.readBytes() }
                            ?: error("无法读取文件")
                        val dn = ctx.contentResolver.query(uri, null, null, null, null)?.use { c ->
                            val idx = c.getColumnIndex(android.provider.OpenableColumns.DISPLAY_NAME)
                            if (c.moveToFirst() && idx >= 0) c.getString(idx) else null
                        } ?: "file"
                        dn to raw
                    }
                }.onFailure { vm.toast("读取失败：${it.message}") }.getOrNull()
                if (picked != null) {
                    val (dn, raw) = picked
                    val dot = dn.lastIndexOf('.')
                    val ext = if (dot >= 0) dn.substring(dot + 1).lowercase() else ""
                    when {
                        ext !in fileExtAllowed ->
                            vm.toast("不支持的类型 .$ext（允许: gif/mp3/wav/avi/mjpeg/txt）")
                        raw.size > BleProtocol.MAX_IMAGE_SIZE ->
                            vm.toast("文件过大 ${raw.size / 1024}KB（上限 5MB）")
                        else -> {
                            val base = dn.substring(0, if (dot >= 0) dot else dn.length)
                                .filter { c -> c in 'a'..'z' || c in 'A'..'Z' || c in '0'..'9' ||
                                        c == '-' || c == '_' }
                                .ifBlank { "file" }
                                .take((BleProtocol.FILENAME_MAX - 1 - ext.length).coerceAtLeast(1))
                            val fname = "$base.$ext"
                            pendingFile = fname to raw
                            vm.toast("已选择 $fname（${raw.size / 1024}KB），连接后点击上传")
                        }
                    }
                }
            }
        }
    }

    LaunchedEffect(Unit) {
        permissions.recomputeFlags()
        val need = permissions.imagePermissions().filter { !permissions.isGranted(it) }
        if (need.isEmpty()) return@LaunchedEffect
        // 进页面只申请一次；已被永久拒绝就直接给"去应用设置"入口，不再弹无效对话框
        if (permissions.permanentlyDenied(need.toTypedArray()).isNotEmpty()) {
            needSettings = true
        } else {
            permissions.markRuntimePermissionsAsked()
            permLauncher.launch(need.toTypedArray())
        }
    }

    androidx.compose.foundation.layout.Column(
        modifier
            .fillMaxSize()
            .padding(pageContentPadding())
            .verticalScroll(rememberScrollState()),
        horizontalAlignment = Alignment.CenterHorizontally,
        verticalArrangement = Arrangement.spacedBy(BadgeSpacing.sm)
    ) {
        if (needSettings) {
            TextButton(onClick = { PermissionManager.openAppSettings(ctx) }) {
                Text("部分权限已被永久拒绝，点击去「应用设置」开启",
                    color = MaterialTheme.colorScheme.error)
            }
        }

        // 连接状态统一由顶部状态栏展示；这里只保留“未连接时的唯一下拉动作”，
        // 不再重复展示设备名/MAC/断开按钮（三处状态已收敛为一处权威）。
        ConnectActionRow(state, onScan = {
            if (state is BleState.Scanning) {
                // 扫描期间按钮变成"取消扫描"，不再强制等 10s 超时
                ble?.cancelScan()
            } else if (!permissions.bleReady.value) {
                val need = permissions.blePermissions().filter { !permissions.isGranted(it) }
                if (need.isEmpty()) {
                    permissions.recomputeFlags()
                    ble?.scanAndConnect()
                } else if (permissions.permanentlyDenied(need.toTypedArray()).isNotEmpty()) {
                    needSettings = true
                    vm.toast("蓝牙权限已被永久拒绝，请到「应用设置」中开启")
                } else {
                    permissions.markRuntimePermissionsAsked()
                    permLauncher.launch(need.toTypedArray())
                }
            } else ble?.scanAndConnect()
        })

        Card(
            Modifier.fillMaxWidth(),
            colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surface),
            shape = BadgeRadius.cardShape,
            border = BorderStroke(1.dp, MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.7f)),
        ) {
            Column(
                Modifier.padding(BadgeSizes.cardPad),
                horizontalAlignment = Alignment.CenterHorizontally,
                verticalArrangement = Arrangement.spacedBy(BadgeSpacing.sm)
            ) {
                if (img == null) {
                    Box(
                        Modifier.fillMaxWidth().aspectRatio(4f / 3f).heightIn(max = 320.dp)
                            .background(MaterialTheme.colorScheme.surfaceVariant, BadgeRadius.innerShape),
                        contentAlignment = Alignment.Center
                    ) {
                        EmptyState(
                            icon = Icons.Outlined.Photo,
                            title = "未选择图片",
                            subtitle = "点击下方「选图」从相册选择",
                        )
                    }
                } else {
                    if (processing) {
                        Box(
                            Modifier.fillMaxWidth().aspectRatio(4f / 3f).heightIn(max = 320.dp),
                            contentAlignment = Alignment.Center
                        ) {
                            Column(horizontalAlignment = Alignment.CenterHorizontally) {
                                CircularProgressIndicator(Modifier.size(48.dp))
                                Spacer(Modifier.height(BadgeSpacing.sm))
                                Text(
                                    "正在处理 360×360 JPEG…",
                                    style = MaterialTheme.typography.bodySmall,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                                )
                            }
                        }
                    } else {
                        AsyncImage(
                            model = img,
                            contentDescription = "已选择的图片预览",
                            contentScale = ContentScale.Crop,
                            modifier = Modifier.fillMaxWidth().aspectRatio(4f / 3f).heightIn(max = 320.dp),
                        )
                        lastJpeg?.let { r ->
                            Text(
                                "预览：${r.originalWidth}×${r.originalHeight} → 360×360  ${r.compressedKb} KB  质量Q${r.qualityUsed}",
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.onSurface,
                            )
                        }
                    }
                }

                OutlinedTextField(
                    value = name,
                    onValueChange = { s ->
                        // ASCII 白名单过滤（isLetterOrDigit 会放行 Unicode 字母，
                        // 转 US_ASCII 时被替换为 '?' 触发固件文件名校验拒绝）
                        val clean = s.filter { c ->
                            c in 'a'..'z' || c in 'A'..'Z' || c in '0'..'9' ||
                            c == '-' || c == '_' || c == '.'
                        }
                        /* 只保留"基础名"再统一补 .jpg: 旧实现每次输入都追加, 输入 a.jpg 会变成
                         * a.jpg.jpg, 删空则得到以 '.' 开头的非法名 .jpg。substringBeforeLast
                         * 会剥掉用户自己输入的扩展名; 基础名为空时保持空串, 由发送侧明确报错。 */
                        val base = clean.substringBeforeLast('.').take(BleProtocol.FILENAME_MAX - 4)
                        name = if (base.isEmpty()) "" else "$base.jpg"
                        vm.selectedImageName.value = name
                    },
                    label = { Text("存储文件名（≤${BleProtocol.FILENAME_MAX} ASCII 字符，自动补 .jpg）", fontSize = 13.sp) },
                    singleLine = true,
                    modifier = Modifier.fillMaxWidth()
                )

                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(12.dp)
                ) {
                    OutlinedButton(
                        onClick = {
                            if (Build.VERSION.SDK_INT >= 33) {
                                runCatching {
                                    photoPicker.launch(PickVisualMediaRequest(
                                        ActivityResultContracts.PickVisualMedia.ImageOnly))
                                }.onFailure {
                                    legacyPicker.launch(arrayOf("image/*"))
                                }
                            } else {
                                legacyPicker.launch(arrayOf("image/*"))
                            }
                        },
                        modifier = Modifier.weight(1f).height(48.dp)
                    ) {
                        Icon(Icons.Outlined.FileOpen, null, Modifier.size(BadgeSizes.iconInline))
                        Spacer(Modifier.width(BadgeSpacing.xs))
                        Text("选图", style = MaterialTheme.typography.labelLarge)
                    }
                    OutlinedButton(
                        enabled = img != null && !processing,
                        onClick = {
                            scope.launch {
                                processing = true
                                runCatching {
                                    val uri = img ?: return@runCatching null
                                    withContext(Dispatchers.IO) {
                                        ImageProcessor.processUri(ctx, uri)
                                    }
                                }.onSuccess { r ->
                                    if (r != null) {
                                        lastJpeg = r
                                        vm.toast("已处理：${r.compressedKb} KB  Q${r.qualityUsed}")
                                    }
                                }.onFailure { t ->
                                    vm.toast("图片处理失败：${t.message}")
                                }
                                processing = false
                            }
                        },
                        modifier = Modifier.weight(1f).height(48.dp)
                    ) {
                        Icon(Icons.Outlined.Cached, null, Modifier.size(BadgeSizes.iconInline))
                        Spacer(Modifier.width(BadgeSpacing.xs))
                        Text("预处理", style = MaterialTheme.typography.labelLarge)
                    }
                }
            }
        }

        // ===== 通用文件上传卡片 =====
        Card(
            Modifier.fillMaxWidth(),
            colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surface),
            shape = BadgeRadius.cardShape,
            border = BorderStroke(1.dp, MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.7f)),
        ) {
            Column(
                Modifier.padding(BadgeSizes.cardPad),
                verticalArrangement = Arrangement.spacedBy(BadgeSpacing.sm)
            ) {
                Row(verticalAlignment = Alignment.CenterVertically) {
                    Icon(Icons.Outlined.UploadFile, null, Modifier.size(BadgeSizes.iconInline))
                    Spacer(Modifier.width(BadgeSpacing.xs))
                    Text("上传文件到吧唧", style = MaterialTheme.typography.titleMedium)
                }
                Text(
                    "GIF→动态壁纸 · MP3/WAV→刷卡音频 · AVI→视频 · TXT→NFC映射表(nfc_map.txt 自动热重载) · 上限 5MB",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                val pf = pendingFile
                if (pf != null) {
                    Text(
                        "待上传：${pf.first}（${pf.second.size / 1024}KB）",
                        style = MaterialTheme.typography.bodySmall,
                    )
                }
                Row(
                    Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(BadgeSpacing.sm)
                ) {
                    OutlinedButton(
                        onClick = {
                            runCatching {
                                filePicker.launch(arrayOf("image/gif", "audio/*", "video/*", "text/plain"))
                            }
                        },
                        modifier = Modifier.weight(1f).height(BadgeSizes.buttonHeight)
                    ) {
                        Icon(Icons.Outlined.FileOpen, null, Modifier.size(BadgeSizes.iconInline))
                        Spacer(Modifier.width(BadgeSpacing.xs))
                        Text("选择文件", style = MaterialTheme.typography.labelLarge)
                    }
                    OutlinedButton(
                        enabled = pf != null && state is BleState.Connected && !processing,
                        onClick = {
                            val f = pendingFile
                            if (f != null) ble?.sendImage(f.first, f.second)
                        },
                        modifier = Modifier.weight(1f).height(BadgeSizes.buttonHeight)
                    ) {
                        Text("上传", style = MaterialTheme.typography.labelLarge)
                    }
                }
            }
        }

        // 操作按钮区：推送到设备 / 切换到此图 / 删除设备端
        Column(
            modifier = Modifier.fillMaxWidth(),
            verticalArrangement = Arrangement.spacedBy(BadgeSpacing.sm)
        ) {
            Button(
                onClick = {
                    if (processing) return@Button   // P3-07: 防重复点击/并发解码
                    scope.launch {
                        /* 统一兜底: ImageProcessor.processUri 对解码失败/过小图片会抛
                         * IllegalArgumentException / IllegalStateException, 未捕获会一路崩到
                         * 协程之外(整应用崩溃), 且 processing 永久停在 true 使按钮转圈卡死。
                         * 这里与"预处理"按钮保持一致的失败语义: 提示用户 + 复位状态。 */
                        val jpeg = runCatching {
                            lastJpeg ?: run {
                                processing = true
                                try {
                                    val uri = img ?: error("尚未选择图片")
                                    withContext(Dispatchers.IO) {
                                        ImageProcessor.processUri(ctx, uri)
                                    }.also { lastJpeg = it }
                                } finally {
                                    processing = false
                                }
                            }
                        }.onFailure { t ->
                            processing = false
                            vm.toast("图片处理失败：${t.message ?: t::class.simpleName}")
                        }.getOrNull()

                        if (jpeg != null) {
                            ble?.sendImage(name, jpeg.jpegBytes)
                        }
                    }
                },
                enabled = state is BleState.Connected && img != null && name.isNotBlank() && !processing,
                modifier = Modifier.fillMaxWidth().height(BadgeSizes.buttonHeight),
            ) {
                Icon(Icons.Outlined.PushPin, null, Modifier.size(BadgeSizes.iconInline))
                Spacer(Modifier.width(BadgeSpacing.xs))
                Text("推送到吧唧设备", style = MaterialTheme.typography.titleSmall)
            }

            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(BadgeSpacing.sm)
            ) {
                OutlinedButton(
                    onClick = {
                        val ok = ble?.switchImage(name) == true
                        vm.toast(if (ok) "已发送切图指令" else "发送失败：请检查连接/文件名")
                    },
                    enabled = state is BleState.Connected && name.isNotBlank(),
                    modifier = Modifier.weight(1f).height(BadgeSizes.buttonHeight)
                ) {
                    Icon(Icons.Outlined.Check, null, Modifier.size(BadgeSizes.iconInline))
                    Spacer(Modifier.width(BadgeSpacing.xs))
                    Text("切换到此图", style = MaterialTheme.typography.labelLarge)
                }
                OutlinedButton(
                    onClick = {
                        val ok = ble?.deleteImage(name) == true
                        vm.toast(if (ok) "已发送删除指令" else "发送失败：请检查连接/文件名")
                    },
                    enabled = state is BleState.Connected && name.isNotBlank(),
                    modifier = Modifier.weight(1f).height(BadgeSizes.buttonHeight),
                    colors = ButtonDefaults.outlinedButtonColors(contentColor = MaterialTheme.colorScheme.error)
                ) {
                    Icon(Icons.Outlined.Delete, null, Modifier.size(BadgeSizes.iconInline))
                    Spacer(Modifier.width(BadgeSpacing.xs))
                    Text("删除设备端", style = MaterialTheme.typography.labelLarge)
                }
            }
        }

        // 使用说明：从裸文本改为信息卡，避免与操作区混排
        Surface(
            shape = BadgeRadius.innerShape,
            color = MaterialTheme.colorScheme.surfaceVariant,
            modifier = Modifier.fillMaxWidth(),
        ) {
            Column(
                Modifier.padding(BadgeSpacing.md),
                verticalArrangement = Arrangement.spacedBy(BadgeSpacing.xxs)
            ) {
                Text("使用说明", style = MaterialTheme.typography.titleSmall)
                Text(
                    "图片先发送到设备存储；再次按「切换」才能出现在吧唧屏幕。",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                Text(
                    "若切图失败，请检查文件名及固件版本。",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
        }

        Spacer(Modifier.height(BadgeSpacing.xl))
    }
}

@Composable
private fun ConnectActionRow(
    state: BleState,
    onScan: () -> Unit,
) {
    // 已连接时不再占用首屏空间，状态由顶部状态栏展示
    if (state is BleState.Connected) return
    val connecting = state is BleState.Connecting
    val scanning = state is BleState.Scanning
    Row(
        Modifier
            .fillMaxWidth()
            .padding(top = BadgeSpacing.xxs),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(BadgeSpacing.sm),
    ) {
        Icon(
            Icons.Outlined.Bluetooth,
            contentDescription = null,
            tint = MaterialTheme.colorScheme.onSurfaceVariant,
            modifier = Modifier.size(BadgeSizes.iconInline),
        )
        Column(Modifier.weight(1f)) {
            Text(
                text = if (scanning) "正在扫描 XI-BADGE…" else "尚未连接吧唧",
                style = MaterialTheme.typography.titleSmall,
                color = MaterialTheme.colorScheme.onSurface,
                maxLines = 1,
            )
            Text(
                text = when {
                    scanning -> "请让吧唧保持开机并靠近手机"
                    state is BleState.Disconnected && !state.autoReconnecting -> state.reason
                    else -> "扫描并配对你的吧唧"
                },
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
        }
        Button(
            onClick = onScan,
            enabled = !connecting,
            modifier = Modifier.height(BadgeSizes.buttonHeight),
        ) {
            when {
                connecting -> CircularProgressIndicator(
                    Modifier.size(18.dp),
                    strokeWidth = 2.dp,
                    color = MaterialTheme.colorScheme.onPrimary
                )
                scanning -> Icon(Icons.Outlined.Close, null, Modifier.size(18.dp))
                else -> Icon(Icons.Outlined.Bluetooth, null, Modifier.size(18.dp))
            }
            Spacer(Modifier.width(6.dp))
            Text(
                if (connecting) "连接中…" else if (scanning) "取消扫描" else "扫描连接",
                style = MaterialTheme.typography.labelLarge,
            )
        }
    }
}
