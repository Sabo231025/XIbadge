package com.btdetails.badge

import android.content.Intent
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
import androidx.compose.material.icons.automirrored.outlined.InsertDriveFile
import androidx.compose.material.icons.outlined.Bluetooth
import androidx.compose.material.icons.outlined.Cached
import androidx.compose.material.icons.outlined.Check
import androidx.compose.material.icons.outlined.Close
import androidx.compose.material.icons.outlined.Delete
import androidx.compose.material.icons.outlined.FileOpen
import androidx.compose.material.icons.outlined.FolderOpen
import androidx.compose.material.icons.outlined.Image
import androidx.compose.material.icons.outlined.Movie
import androidx.compose.material.icons.outlined.MusicNote
import androidx.compose.material.icons.outlined.Photo
import androidx.compose.material.icons.outlined.PlayArrow
import androidx.compose.material.icons.outlined.PushPin
import androidx.compose.material.icons.outlined.Share
import androidx.compose.material.icons.outlined.UploadFile
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.FilterChip
import androidx.compose.material3.Icon
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Surface
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateMapOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import coil.compose.AsyncImage
import com.btdetails.badge.permissions.PermissionManager
import com.btdetails.badge.settings.PhoneNfcExecCard
import com.btdetails.badge.settings.PhoneNfcExecState
import com.btdetails.badge.settings.PhoneNfcState
import com.btdetails.badge.ui.components.CollapsibleGroupHeader
import com.btdetails.badge.ui.components.EmptyState
import com.btdetails.badge.ui.components.FilterSearchField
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
internal fun ImagePage(
    vm: BadgeViewModel,
    permissions: PermissionManager,
    phoneNfc: PhoneNfcState,
    phoneNfcExec: PhoneNfcExecState,
    phoneNfcReadMode: Boolean,
    onPhoneNfcReadModeChange: (Boolean) -> Unit,
    modifier: Modifier = Modifier
) {
    val ctx = LocalContext.current
    val scope = rememberCoroutineScope()
    val ble by vm.bleService.collectAsState()
    val state by (ble?.state ?: remember { MutableStateFlow(BleState.Idle) }).collectAsState()
    val xfer by (ble?.transferState ?: remember {
        MutableStateFlow<TransferState>(TransferState.Idle)
    }).collectAsState()

    /* ---------------- v1.7 设备文件: 列表 / 读取 / 删除 ---------------- */
    val devFiles by (ble?.deviceFiles ?: remember {
        MutableStateFlow<List<DeviceFile>?>(null)
    }).collectAsState()
    val fileRead by (ble?.fileRead ?: remember {
        MutableStateFlow<FileReadState>(FileReadState.Idle)
    }).collectAsState()
    var pendingDelete by remember { mutableStateOf<String?>(null) }
    // 设备文件列表的搜索词与分组展开态（key = DeviceFileKind.name）
    var fileQuery by remember { mutableStateOf("") }
    val fileExpanded = remember { mutableStateMapOf<String, Boolean>() }
    val fileShowLimit = remember { mutableStateMapOf<String, Int>() }

    LaunchedEffect(ble) {
        val svc = ble ?: return@LaunchedEffect
        svc.deleteEvents.collect { r ->
            val msg = when (r.status) {
                BleProtocol.IMG_DEL_OK -> "已删除 ${r.filename}"
                BleProtocol.IMG_DEL_NOT_FOUND -> "设备上不存在 ${r.filename}"
                BleProtocol.IMG_DEL_BUSY -> "${r.filename} 正在播放或读取中，未删除"
                BleProtocol.IMG_DEL_IS_DIR -> "目标是目录，已拒绝删除"
                else -> "删除失败（status=${r.status}）"
            }
            vm.toast(msg)
            svc.requestFileList()
        }
    }
    // 连上设备后自动拉一次列表, 省去手动刷新
    LaunchedEffect(state is BleState.Connected) {
        if (state is BleState.Connected) {
            ble?.requestFileList()
        }
    }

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

    /* ---- GIF 预处理（上传前压平透明底 + 可选圆屏裁切）----
     * 设备端 GIF 直刷关闭了圆角遮罩, 源 GIF 的透明像素会变成不透明、圆屏边缘发脏。
     * 这里保留原始字节, 处理结果替换 pendingFile 后再上传; 文件名保持不变,
     * 设备端仍按 .gif 扩展名识别为动态壁纸, 播放路径完全不变。 */
    var gifOriginal by remember { mutableStateOf<Pair<String, ByteArray>?>(null) }
    var gifResult by remember { mutableStateOf<GifProcessor.Result?>(null) }
    var gifBusy by remember { mutableStateOf(false) }
    var gifAuto by remember { mutableStateOf(true) }       // 选图后自动处理
    var gifBlackBg by remember { mutableStateOf(true) }    // 底色: 黑(默认) / 白
    var gifCircular by remember { mutableStateOf(true) }   // 按 360 圆屏裁成圆形
    var gifPreserve by remember { mutableStateOf(false) }  // 保持源分辨率(不缩放/不裁圆)

    // P3-07: 上传成功即释放整包字节, 避免 5MB 文件常驻页面状态
    LaunchedEffect(xfer, pendingFile?.first) {
        val s = xfer
        if (s is TransferState.Success && pendingFile?.first == s.filename) {
            pendingFile = null
            gifOriginal = null
            gifResult = null
        }
    }

    fun runGifProcess(src: Pair<String, ByteArray>) {
        if (gifBusy) return
        scope.launch {
            gifBusy = true
            val opts = GifProcessor.Options(
                background = if (gifBlackBg) 0xFF000000.toInt() else 0xFFFFFFFF.toInt(),
                circularCrop = gifCircular && !gifPreserve,
                preserveSize = gifPreserve,
            )
            runCatching {
                withContext(Dispatchers.Default) { GifProcessor.processBytes(src.second, opts) }
            }.onSuccess { r ->
                gifResult = r
                pendingFile = src.first to r.gifBytes
                vm.toast(
                    "GIF 已压平：${r.width}×${r.height} · ${r.frames} 帧 · ${r.sizeKb}KB" +
                            if (r.droppedFrames > 0) "（为控体积抽掉 ${r.droppedFrames} 帧）" else ""
                )
            }.onFailure { t ->
                vm.toast("GIF 预处理失败：${t.message ?: t::class.simpleName}")
            }
            gifBusy = false
        }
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
                            gifOriginal = null
                            gifResult = null
                            val isGif = ext == "gif"
                            if (isGif) {
                                gifOriginal = fname to raw
                                if (gifAuto) runGifProcess(fname to raw)
                            }
                            vm.toast(
                                if (isGif && gifAuto)
                                    "已选择 $fname（${raw.size / 1024}KB），正在压平透明底…"
                                else
                                    "已选择 $fname（${raw.size / 1024}KB），连接后点击上传"
                            )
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
                /* GIF 预处理选项：设备端直刷不显示圆角遮罩, 必须先把透明底压平,
                 * 否则动画里的透明区域会变成不透明、圆屏边缘发脏。 */
                if (pf != null && pf.first.endsWith(".gif", ignoreCase = true)) {
                    Text(
                        "GIF 预处理：上传前把透明区域压平成底色；可保持源分辨率，或缩放为 360×360 圆屏。",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    Row(Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically) {
                        Text(
                            "选图后自动预处理",
                            style = MaterialTheme.typography.bodySmall,
                            modifier = Modifier.weight(1f),
                        )
                        Switch(checked = gifAuto, onCheckedChange = { gifAuto = it },
                            enabled = !gifBusy)
                    }
                    Row(Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically) {
                        Text(
                            "保持原尺寸（不缩放、不裁圆）",
                            style = MaterialTheme.typography.bodySmall,
                            modifier = Modifier.weight(1f),
                        )
                        Switch(checked = gifPreserve, onCheckedChange = { gifPreserve = it },
                            enabled = !gifBusy)
                    }
                    Row(Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically) {
                        Text(
                            "按 360 圆屏裁成圆形",
                            style = MaterialTheme.typography.bodySmall,
                            color = if (gifPreserve) MaterialTheme.colorScheme.onSurfaceVariant
                                    else MaterialTheme.colorScheme.onSurface,
                            modifier = Modifier.weight(1f),
                        )
                        Switch(checked = gifCircular && !gifPreserve,
                            onCheckedChange = { gifCircular = it },
                            enabled = !gifBusy && !gifPreserve)
                    }
                    Row(
                        Modifier.fillMaxWidth(),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(BadgeSpacing.xs),
                    ) {
                        Text("底色", style = MaterialTheme.typography.bodySmall)
                        FilterChip(
                            selected = gifBlackBg,
                            onClick = { gifBlackBg = true },
                            label = { Text("黑") },
                            enabled = !gifBusy,
                        )
                        FilterChip(
                            selected = !gifBlackBg,
                            onClick = { gifBlackBg = false },
                            label = { Text("白") },
                            enabled = !gifBusy,
                        )
                        Spacer(Modifier.weight(1f))
                        OutlinedButton(
                            onClick = { gifOriginal?.let { runGifProcess(it) } },
                            enabled = gifOriginal != null && !gifBusy,
                            modifier = Modifier.height(BadgeSizes.buttonHeight),
                        ) {
                            Text("重新处理", style = MaterialTheme.typography.labelLarge)
                        }
                    }
                    val r = gifResult
                    if (gifBusy) {
                        Row(verticalAlignment = Alignment.CenterVertically) {
                            CircularProgressIndicator(Modifier.size(16.dp), strokeWidth = 2.dp)
                            Spacer(Modifier.width(BadgeSpacing.xs))
                            Text("正在压平 / 裁切 GIF…", style = MaterialTheme.typography.bodySmall)
                        }
                    } else if (r != null) {
                        Text(
                            "已处理：源 ${r.sourceWidth}×${r.sourceHeight} → ${r.width}×${r.height} · " +
                                    "${r.frames}/${r.sourceFrames} 帧 · " +
                                    "${r.sizeKb}KB（原 ${(gifOriginal?.second?.size ?: r.gifBytes.size) / 1024}KB）",
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.primary,
                        )
                        if (r.width > 480 || r.height > 480) {
                            Text(
                                "注意：超过设备 480×480 的画布上限，可能无法播放",
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.error,
                            )
                        }
                    }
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
                        enabled = pf != null && state is BleState.Connected &&
                                !processing && !gifBusy,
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

        /* ---------------- v1.7 设备文件：列表 / 读回 / 播放 / 删除 ---------------- */
        Card(
            colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surface),
            border = BorderStroke(1.dp, MaterialTheme.colorScheme.outlineVariant),
            modifier = Modifier.fillMaxWidth(),
        ) {
            Column(
                Modifier.padding(BadgeSpacing.md),
                verticalArrangement = Arrangement.spacedBy(BadgeSpacing.xs)
            ) {
                Row(verticalAlignment = Alignment.CenterVertically) {
                    Icon(Icons.Outlined.FolderOpen, null,
                        Modifier.size(BadgeSizes.iconInline),
                        tint = MaterialTheme.colorScheme.primary)
                    Spacer(Modifier.width(BadgeSpacing.xs))
                    Text("设备文件", style = MaterialTheme.typography.titleSmall,
                        modifier = Modifier.weight(1f))
                    TextButton(
                        onClick = {
                            if (ble?.requestFileList() != true) vm.toast("请先连接吧唧")
                        },
                        enabled = state is BleState.Connected && fileRead !is FileReadState.Running,
                    ) { Text("刷新") }
                }
                Text(
                    "/sdcard 根目录全部可读文件（自动按类型分组，可搜索文件名）",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )

                when {
                    state !is BleState.Connected -> Text(
                        "连接吧唧后可列出并读取设备上的文件",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    devFiles == null -> Row(verticalAlignment = Alignment.CenterVertically) {
                        CircularProgressIndicator(Modifier.size(16.dp), strokeWidth = 2.dp)
                        Spacer(Modifier.width(BadgeSpacing.xs))
                        Text("正在读取文件列表…", style = MaterialTheme.typography.bodySmall)
                    }
                    devFiles.isNullOrEmpty() -> Text(
                        "设备上没有文件",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    else -> {
                        val all = devFiles.orEmpty()
                        val q = fileQuery.trim()
                        val matched = if (q.isEmpty()) all else all.filter {
                            it.name.contains(q, ignoreCase = true)
                        }
                        FilterSearchField(
                            value = fileQuery,
                            onValueChange = { fileQuery = it },
                            placeholder = "搜索文件名（共 ${all.size} 个文件）",
                        )
                        if (matched.isEmpty()) {
                            Text(
                                if (q.isEmpty()) "设备上没有文件" else "没有匹配「$q」的文件",
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                            )
                        } else {
                            // 文件多时默认折叠，避免一屏铺开几十条；文件少时直接展开省一次点击
                            val defaultOpen = all.size <= DEVICE_GROUP_AUTO_OPEN_MAX
                            DEVICE_FILE_KINDS.forEach { kind ->
                                val items = matched.filter { deviceFileKindOf(it.name) == kind }
                                if (items.isEmpty()) return@forEach
                                val open = if (q.isNotEmpty()) true
                                else fileExpanded[kind.name] ?: defaultOpen
                                CollapsibleGroupHeader(
                                    title = kind.label,
                                    count = items.size,
                                    expanded = open,
                                    onToggle = { fileExpanded[kind.name] = !open },
                                    leading = kind.icon,
                                )
                                if (open) {
                                    val limit = fileShowLimit[kind.name] ?: DEVICE_GROUP_PAGE
                                    val shown = items.take(limit)
                                    shown.forEach { f ->
                                        DeviceFileRow(
                                            file = f,
                                            connected = state is BleState.Connected,
                                            busy = fileRead is FileReadState.Running &&
                                                    (fileRead as FileReadState.Running).filename == f.name,
                                            onDownload = { ble?.readDeviceFile(f.name) },
                                            onPlay = {
                                                val ext = f.name.substringAfterLast('.', "").lowercase()
                                                when (ext) {
                                                    /* 视频: 固件解 MJPEG 容器(.avi/.mjpeg/.mjpg) */
                                                    "avi", "mjpeg", "mjpg", "mp4" -> {
                                                        ble?.playVideo(f.name)
                                                        vm.toast("已发送播放指令")
                                                    }
                                                    /* 图片 / GIF: 走 0x0B02 切壁纸。
                                                     * 旧实现把它们当音频发 0xF3, 固件按 WAV 解析必然失败,
                                                     * 回落成一声 880Hz 提示音 —— 这就是"只响一声蜂鸣"的来源。 */
                                                    "jpg", "jpeg", "gif" -> {
                                                        if (ble?.switchImage(f.name) == true) {
                                                            vm.toast("已切换到 ${f.name}")
                                                        } else {
                                                            vm.toast("请先连接吧唧")
                                                        }
                                                    }
                                                    "wav", "mp3" -> {
                                                        ble?.playAudio(f.name)
                                                        vm.toast("已发送播放指令")
                                                    }
                                                    else -> vm.toast("设备不支持播放 .$ext 文件")
                                                }
                                            },
                                            onDelete = { pendingDelete = f.name },
                                        )
                                    }
                                    val remain = items.size - shown.size
                                    if (remain > 0) {
                                        TextButton(onClick = {
                                            fileShowLimit[kind.name] = limit + DEVICE_GROUP_PAGE
                                        }) {
                                            Text("再显示 ${minOf(DEVICE_GROUP_PAGE, remain)} 项（剩余 $remain）")
                                        }
                                    }
                                }
                            }
                        }
                    }
                }

                when (val r = fileRead) {
                    is FileReadState.Running -> {
                        val total = devFiles?.firstOrNull { it.name == r.filename }?.size ?: 0L
                        val p = if (total > 0) (r.bytes.toFloat() / total).coerceIn(0f, 1f) else 0f
                        LinearProgressIndicator(
                            progress = { p },
                            modifier = Modifier.fillMaxWidth(),
                        )
                        Row(verticalAlignment = Alignment.CenterVertically) {
                            Text(
                                "读取中 ${r.filename}  ${fmtSize(r.bytes)}" +
                                        (if (total > 0) " / ${fmtSize(total)}" else "") +
                                        "  ${fmtSize(r.bps.toLong())}/s",
                                style = MaterialTheme.typography.bodySmall,
                                modifier = Modifier.weight(1f),
                            )
                            TextButton(onClick = { ble?.cancelRead() }) { Text("取消") }
                        }
                    }
                    is FileReadState.Done -> {
                        Text("已读回 ${r.filename}（${fmtSize(r.bytes)}，${r.elapsedMs} ms）",
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.primary)
                        Row {
                            TextButton(onClick = {
                                runCatching {
                                    val uri = androidx.core.content.FileProvider.getUriForFile(
                                        ctx, "${ctx.packageName}.fileprovider", r.file)
                                    val mime = mimeOf(r.file.name)
                                    val send = Intent(Intent.ACTION_SEND).apply {
                                        type = mime
                                        putExtra(Intent.EXTRA_STREAM, uri)
                                        addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
                                    }
                                    ctx.startActivity(Intent.createChooser(send, "分享 ${r.file.name}"))
                                }.onFailure { vm.toast("分享失败：${it.message}") }
                            }) {
                                Icon(Icons.Outlined.Share, null, Modifier.size(BadgeSizes.iconInline))
                                Spacer(Modifier.width(BadgeSpacing.xxs))
                                Text("分享")
                            }
                            TextButton(onClick = { ble?.requestFileList() }) { Text("刷新列表") }
                        }
                    }
                    is FileReadState.Failed -> Text(
                        "读取失败：${r.reason}",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.error,
                    )
                    else -> {}
                }
            }
        }

        pendingDelete?.let { target ->
            AlertDialog(
                onDismissRequest = { pendingDelete = null },
                title = { Text("删除设备文件") },
                text = { Text("确定删除 $target？此操作不可恢复。") },
                confirmButton = {
                    TextButton(onClick = {
                        pendingDelete = null
                        if (ble?.deleteDeviceFile(target) != true) vm.toast("发送失败：请检查连接")
                    }) { Text("删除", color = MaterialTheme.colorScheme.error) }
                },
                dismissButton = {
                    TextButton(onClick = { pendingDelete = null }) { Text("取消") }
                },
            )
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

        // 手机读卡入口：放在页面最底部；开关与读卡状态为 App 级常驻，切页面不中断
        PhoneNfcExecCard(
            nfc = phoneNfc,
            exec = phoneNfcExec,
            readMode = phoneNfcReadMode,
            onReadModeChange = onPhoneNfcReadModeChange,
            connected = state is BleState.Connected,
        )

        Spacer(Modifier.height(BadgeSpacing.xl))
    }
}

/** 文件数不超过该值时分组默认展开，否则默认折叠 */
private const val DEVICE_GROUP_AUTO_OPEN_MAX = 12

/** 单个分组的首屏条数与「再显示」步长 */
private const val DEVICE_GROUP_PAGE = 20

/** 设备文件按扩展名归类，顺序即列表展示顺序 */
private enum class DeviceFileKind(val label: String, val icon: ImageVector) {
    IMAGE("图片 / 动图", Icons.Outlined.Image),
    AUDIO("音频", Icons.Outlined.MusicNote),
    VIDEO("视频", Icons.Outlined.Movie),
    OTHER("其它", Icons.AutoMirrored.Outlined.InsertDriveFile),
}

private val DEVICE_FILE_KINDS = DeviceFileKind.entries

private fun deviceFileKindOf(name: String): DeviceFileKind =
    when (name.substringAfterLast('.', "").lowercase()) {
        "jpg", "jpeg", "png", "bmp", "gif", "webp" -> DeviceFileKind.IMAGE
        "wav", "mp3", "aac", "m4a", "flac", "ogg" -> DeviceFileKind.AUDIO
        "avi", "mp4", "mjpeg", "mjpg", "mov" -> DeviceFileKind.VIDEO
        else -> DeviceFileKind.OTHER
    }

@Composable
private fun DeviceFileRow(
    file: DeviceFile,
    connected: Boolean,
    busy: Boolean,
    onDownload: () -> Unit,
    onPlay: () -> Unit,
    onDelete: () -> Unit,
) {
    val enabled = connected && !busy
    Column(
        Modifier.fillMaxWidth().padding(vertical = BadgeSpacing.xxs),
        verticalArrangement = Arrangement.spacedBy(BadgeSpacing.xxs),
    ) {
        Row(verticalAlignment = Alignment.CenterVertically) {
            Icon(
                Icons.Outlined.FileOpen, null,
                Modifier.size(BadgeSizes.iconInline),
                tint = MaterialTheme.colorScheme.onSurfaceVariant,
            )
            Spacer(Modifier.width(BadgeSpacing.xs))
            Text(
                file.name,
                style = MaterialTheme.typography.bodyMedium,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
                modifier = Modifier.weight(1f),
            )
            Text(
                fmtSize(file.size),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
        Row(horizontalArrangement = Arrangement.spacedBy(BadgeSpacing.xxs)) {
            TextButton(onClick = onDownload, enabled = enabled) { Text("下载") }
            TextButton(onClick = onPlay, enabled = enabled) { Text("播放") }
            TextButton(
                onClick = onDelete,
                enabled = enabled,
                colors = ButtonDefaults.textButtonColors(contentColor = MaterialTheme.colorScheme.error),
            ) { Text("删除") }
        }
    }
}

private fun fmtSize(b: Long): String = when {
    b >= 1024L * 1024L -> String.format("%.1f MB", b / 1048576.0)
    b >= 1024L -> String.format("%.1f KB", b / 1024.0)
    else -> "$b B"
}

private fun mimeOf(name: String): String =
    when (name.substringAfterLast('.', "").lowercase()) {
        "jpg", "jpeg" -> "image/jpeg"
        "png" -> "image/png"
        "gif" -> "image/gif"
        "mp3" -> "audio/mpeg"
        "wav" -> "audio/wav"
        "mp4" -> "video/mp4"
        "avi" -> "video/x-msvideo"
        "txt" -> "text/plain"
        else -> "application/octet-stream"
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
