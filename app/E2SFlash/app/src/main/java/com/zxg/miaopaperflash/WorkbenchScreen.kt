package com.zxg.miaopaperflash

import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ColumnScope
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp

private val WbBg = Color(0xFFF3F7F7)
private val WbSurface = Color(0xFFFFFFFF)
private val WbBorder = Color(0xFFB9CECA)
private val WbPrimary = Color(0xFF0F766E)
private val WbText = Color(0xFF172C30)
private val WbMuted = Color(0xFF607579)
private val WbOk = Color(0xFF15803D)
private val WbWarn = Color(0xFFB45309)
private val WbErr = Color(0xFFB91C1C)

@Composable
internal fun WorkbenchScreen(
    versionLabel: String,
    state: UiState,
    target: SelectedDevice?,
    devices: List<ScanEntry>,
    scanning: Boolean,
    scanned: Boolean,
    firmware: FirmwareInfo?,
    book: PreparedBook?,
    bookTitle: String,
    bookQueueCount: Int,
    musicQueueCount: Int,
    lockSlot: Int,
    lockDraft: LockImageDraft?,
    transferMode: TransferMode,
    fontDraft: NamedDraft?,
    musicDraft: NamedDraft?,
    vocabDraft: NamedDraft?,
    vocabAudioDraft: NamedDraft?,
    ttsDraft: NamedDraft?,
    bookListText: String,
    deviceStatusText: String,
    onExportLog: () -> Unit,
    onScan: () -> Unit,
    onStopScan: () -> Unit,
    onSelectDevice: (ScanEntry) -> Unit,
    onChangeDevice: () -> Unit,
    onModeChange: (TransferMode) -> Unit,
    onSyncTime: () -> Unit,
    onFetchStatus: () -> Unit,
    onPickBook: () -> Unit,
    onBookTitleChange: (String) -> Unit,
    onSendBook: () -> Unit,
    onPickFont: () -> Unit,
    onSendFont: () -> Unit,
    onRefreshBooks: () -> Unit,
    onPickLockImage: () -> Unit,
    onEditLockImage: () -> Unit,
    onSendLockImage: () -> Unit,
    onLockSlotChange: (Int) -> Unit,
    onPickMusic: () -> Unit,
    onSendMusic: () -> Unit,
    onPickVocab: () -> Unit,
    onSendVocab: () -> Unit,
    onPickVocabAudio: () -> Unit,
    onSendVocabAudio: () -> Unit,
    onPickTts: () -> Unit,
    onSendTts: () -> Unit,
    onPickFirmware: () -> Unit,
    onFlash: () -> Unit,
    onCancel: () -> Unit,
    onDismissStatus: () -> Unit,
) {
    Column(
        modifier = Modifier
            .fillMaxSize()
            .background(WbBg)
            .verticalScroll(rememberScrollState())
            .padding(horizontal = 14.dp, vertical = 12.dp),
    ) {
        Row(verticalAlignment = Alignment.Top) {
            Column(modifier = Modifier.weight(1f)) {
                Text("MiaoReader 工作台", color = WbText, fontSize = 21.sp, fontWeight = FontWeight.Bold)
                Text(
                    "连接设备后，可对 MiaoPaper 进行设置",
                    color = WbMuted,
                    fontSize = 12.sp,
                    modifier = Modifier.padding(top = 2.dp),
                )
            }
            OutlinedButton(
                onClick = onExportLog,
                contentPadding = PaddingValues(horizontal = 10.dp, vertical = 4.dp),
                modifier = Modifier.height(32.dp),
            ) {
                Text("导出日志", fontSize = 12.sp)
            }
        }
        Text("版本 $versionLabel", color = WbMuted, fontSize = 11.sp, modifier = Modifier.padding(top = 4.dp))

        StatusBanner(state = state, onCancel = onCancel, onDismiss = onDismissStatus)

        WorkbenchCard("连接与传输") {
            Row(verticalAlignment = Alignment.CenterVertically) {
                Column(modifier = Modifier.weight(1f)) {
                    Text(
                        when {
                            target != null -> "已选设备：${target.name}"
                            scanning -> "正在扫描附近的设备…"
                            scanned -> "扫描完成，未发现设备"
                            else -> "蓝牙连接"
                        },
                        color = WbText,
                        fontSize = 13.sp,
                        fontWeight = FontWeight.Medium,
                    )
                    Text(
                        when {
                            target != null -> if (target.model == DeviceModel.READER) "MPP_E2S · 可传输/刷机" else "A5 协议设备"
                            else -> "点击「连接设备」扫描并选择 MPP_E2S"
                        },
                        color = WbMuted,
                        fontSize = 11.sp,
                    )
                }
                if (scanning) {
                    OutlinedButton(
                        onClick = onStopScan,
                        contentPadding = PaddingValues(horizontal = 10.dp, vertical = 4.dp),
                        modifier = Modifier.height(32.dp),
                    ) { Text("停止", fontSize = 12.sp) }
                } else {
                    Button(
                        onClick = onScan,
                        enabled = !state.busy,
                        contentPadding = PaddingValues(horizontal = 12.dp, vertical = 4.dp),
                        modifier = Modifier.height(32.dp),
                        colors = ButtonDefaults.buttonColors(containerColor = WbPrimary),
                    ) { Text(if (target == null) "连接设备" else "重新扫描", fontSize = 12.sp) }
                }
            }
            if (target != null) {
                Row(modifier = Modifier.padding(top = 6.dp)) {
                    OutlinedButton(
                        onClick = onChangeDevice,
                        enabled = !state.busy,
                        contentPadding = PaddingValues(horizontal = 10.dp, vertical = 2.dp),
                        modifier = Modifier.height(30.dp),
                    ) { Text("断开重选", fontSize = 11.sp) }
                }
            }
            if (scanning || devices.isNotEmpty()) {
                Spacer(Modifier.height(6.dp))
                devices.forEach { entry ->
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(vertical = 3.dp)
                            .border(1.dp, WbBorder, RoundedCornerShape(6.dp))
                            .background(WbSurface, RoundedCornerShape(6.dp))
                            .clickable { onSelectDevice(entry) }
                            .padding(horizontal = 10.dp, vertical = 7.dp),
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Column(modifier = Modifier.weight(1f)) {
                            Text(entry.name, color = WbText, fontSize = 13.sp, fontWeight = FontWeight.Medium)
                            Text(
                                "${entry.model} · RSSI ${entry.rssi}",
                                color = WbMuted,
                                fontSize = 11.sp,
                            )
                        }
                        Text("选择", color = WbPrimary, fontSize = 12.sp, fontWeight = FontWeight.SemiBold)
                    }
                }
            }
            Spacer(Modifier.height(10.dp))
            HorizontalDivider(color = WbBorder.copy(alpha = 0.6f))
            Spacer(Modifier.height(10.dp))
            Row(verticalAlignment = Alignment.CenterVertically) {
                Text("上传方式", color = WbText, fontSize = 13.sp, fontWeight = FontWeight.Medium)
                Spacer(Modifier.width(12.dp))
                TransferMode.values().forEach { mode ->
                    val selected = mode == transferMode
                    if (selected) {
                        Button(
                            onClick = { onModeChange(mode) },
                            enabled = !state.busy,
                            contentPadding = PaddingValues(horizontal = 16.dp, vertical = 4.dp),
                            modifier = Modifier.height(32.dp),
                            colors = ButtonDefaults.buttonColors(containerColor = WbPrimary),
                        ) { Text(mode.label, fontSize = 12.sp) }
                    } else {
                        OutlinedButton(
                            onClick = { onModeChange(mode) },
                            enabled = !state.busy,
                            contentPadding = PaddingValues(horizontal = 16.dp, vertical = 4.dp),
                            modifier = Modifier.height(32.dp),
                        ) { Text(mode.label, fontSize = 12.sp) }
                    }
                    Spacer(Modifier.width(8.dp))
                }
            }
            Text(
                if (transferMode == TransferMode.WIFI) {
                    "WiFi：设备按需开热点，手机自动连接并 HTTP 上传；需固件 1.6.3+ 且设备未锁屏。刷机仍走蓝牙。"
                } else {
                    "蓝牙：兼容原版协议，无需切换 WiFi。刷机固定走蓝牙。"
                },
                color = WbMuted,
                fontSize = 11.sp,
                modifier = Modifier.padding(top = 6.dp),
            )
        }

        WorkbenchCard("设备控制") {
            Row(verticalAlignment = Alignment.CenterVertically) {
                Button(
                    onClick = onSyncTime,
                    enabled = !state.busy && target != null,
                    contentPadding = PaddingValues(horizontal = 12.dp, vertical = 4.dp),
                    modifier = Modifier.height(32.dp),
                    colors = ButtonDefaults.buttonColors(containerColor = WbPrimary),
                ) { Text("同步手机时间", fontSize = 12.sp) }
                Spacer(Modifier.width(8.dp))
                OutlinedButton(
                    onClick = onFetchStatus,
                    enabled = !state.busy && target != null && transferMode == TransferMode.WIFI,
                    contentPadding = PaddingValues(horizontal = 12.dp, vertical = 4.dp),
                    modifier = Modifier.height(32.dp),
                ) { Text("读取设备状态", fontSize = 12.sp) }
            }
            if (deviceStatusText.isNotEmpty()) {
                Text(
                    deviceStatusText,
                    color = WbText,
                    fontSize = 11.sp,
                    fontFamily = FontFamily.Monospace,
                    modifier = Modifier.padding(top = 8.dp),
                )
            } else {
                Text(
                    "时间同步支持蓝牙/WiFi；设备状态需 WiFi 模式。",
                    color = WbMuted,
                    fontSize = 11.sp,
                    modifier = Modifier.padding(top = 6.dp),
                )
            }
        }

        WorkbenchCard("锁屏图片") {
            if (lockDraft != null) {
                Row(verticalAlignment = Alignment.CenterVertically) {
                    Image(
                        bitmap = lockDraft.rendered.preview.asImageBitmap(),
                        contentDescription = "锁屏预览",
                        modifier = Modifier
                            .width(125.dp)
                            .height(64.dp)
                            .border(1.dp, WbBorder, RoundedCornerShape(4.dp)),
                    )
                    Spacer(Modifier.width(10.dp))
                    Column(modifier = Modifier.weight(1f)) {
                        Text(lockDraft.fileName, color = WbText, fontSize = 12.sp, maxLines = 2, overflow = TextOverflow.Ellipsis)
                        Text(
                            "250×128 · ${lockDraft.params.ditherMode.label}",
                            color = WbMuted,
                            fontSize = 11.sp,
                        )
                    }
                }
                Spacer(Modifier.height(8.dp))
            } else {
                Text("选择一张图片，可调整抖动/对比度后上传到阅读器锁屏。", color = WbMuted, fontSize = 11.sp)
                Spacer(Modifier.height(8.dp))
            }
            Row(verticalAlignment = Alignment.CenterVertically) {
                Text("目标壁纸槽", color = WbMuted, fontSize = 11.sp)
                Spacer(Modifier.width(8.dp))
                OutlinedButton(
                    onClick = { onLockSlotChange((lockSlot + 9) % 10) },
                    enabled = !state.busy,
                    contentPadding = PaddingValues(horizontal = 8.dp, vertical = 2.dp),
                    modifier = Modifier.height(28.dp),
                ) { Text("◀", fontSize = 12.sp) }
                Text(
                    " 壁纸 ${lockSlot + 1}/10 ",
                    color = WbPrimary,
                    fontSize = 12.sp,
                    fontWeight = FontWeight.SemiBold,
                )
                OutlinedButton(
                    onClick = { onLockSlotChange((lockSlot + 1) % 10) },
                    enabled = !state.busy,
                    contentPadding = PaddingValues(horizontal = 8.dp, vertical = 2.dp),
                    modifier = Modifier.height(28.dp),
                ) { Text("▶", fontSize = 12.sp) }
            }
            Spacer(Modifier.height(6.dp))
            Row {
                OutlinedButton(
                    onClick = onPickLockImage,
                    enabled = !state.busy,
                    contentPadding = PaddingValues(horizontal = 10.dp, vertical = 4.dp),
                    modifier = Modifier.height(32.dp),
                ) { Text(if (lockDraft == null) "选择图片" else "重选图片", fontSize = 12.sp) }
                Spacer(Modifier.width(8.dp))
                OutlinedButton(
                    onClick = onEditLockImage,
                    enabled = !state.busy && lockDraft != null,
                    contentPadding = PaddingValues(horizontal = 10.dp, vertical = 4.dp),
                    modifier = Modifier.height(32.dp),
                ) { Text("调整图片", fontSize = 12.sp) }
                Spacer(Modifier.width(8.dp))
                Button(
                    onClick = onSendLockImage,
                    enabled = !state.busy && target != null && lockDraft != null,
                    contentPadding = PaddingValues(horizontal = 12.dp, vertical = 4.dp),
                    modifier = Modifier.height(32.dp),
                    colors = ButtonDefaults.buttonColors(containerColor = WbPrimary),
                ) { Text("发送锁屏图", fontSize = 12.sp) }
            }
        }

        WorkbenchCard("电子书") {
            Row(verticalAlignment = Alignment.CenterVertically) {
                Text("上传方式", color = WbMuted, fontSize = 11.sp)
                Spacer(Modifier.width(8.dp))
                Text(
                    if (transferMode == TransferMode.WIFI) "WiFi（设备热点 HTTP）" else "蓝牙（兼容模式）",
                    color = WbPrimary,
                    fontSize = 12.sp,
                    fontWeight = FontWeight.SemiBold,
                )
                Spacer(Modifier.weight(1f))
                Text(
                    "当前：${transferMode.label}",
                    color = WbMuted,
                    fontSize = 11.sp,
                )
            }
            Spacer(Modifier.height(8.dp))
            OutlinedTextField(
                value = bookTitle,
                onValueChange = onBookTitleChange,
                label = { Text("书名", fontSize = 12.sp) },
                singleLine = true,
                enabled = !state.busy,
                modifier = Modifier.fillMaxWidth(),
            )
            if (book != null) {
                Text(
                    "${book.fileName} · ${(book.bytes.size + 1023) / 1024} KB · ${book.sourceEncoding}",
                    color = WbMuted,
                    fontSize = 11.sp,
                    modifier = Modifier.padding(top = 4.dp),
                )
            }
            if (bookQueueCount > 1) {
                Text(
                    "批量预检队列：共 $bookQueueCount 本（一次最多 10 本），上传时按文件名自动命名",
                    color = WbPrimary,
                    fontSize = 11.sp,
                    modifier = Modifier.padding(top = 2.dp),
                )
            }
            Spacer(Modifier.height(8.dp))
            Row {
                OutlinedButton(
                    onClick = onPickBook,
                    enabled = !state.busy,
                    contentPadding = PaddingValues(horizontal = 10.dp, vertical = 4.dp),
                    modifier = Modifier.height(32.dp),
                ) { Text("选择电子书", fontSize = 12.sp) }
                Spacer(Modifier.width(8.dp))
                Button(
                    onClick = onSendBook,
                    enabled = !state.busy && target != null && book != null,
                    contentPadding = PaddingValues(horizontal = 12.dp, vertical = 4.dp),
                    modifier = Modifier.height(32.dp),
                    colors = ButtonDefaults.buttonColors(containerColor = WbPrimary),
                ) { Text("上传书籍", fontSize = 12.sp) }
            }
            Spacer(Modifier.height(10.dp))
            HorizontalDivider(color = WbBorder.copy(alpha = 0.6f))
            Spacer(Modifier.height(10.dp))
            Text("中文字库", color = WbText, fontSize = 12.sp, fontWeight = FontWeight.Medium)
            Text(
                fontDraft?.name ?: "未选择（需 261696 字节 GB2312 字库 bin）",
                color = WbMuted,
                fontSize = 11.sp,
                modifier = Modifier.padding(top = 2.dp),
            )
            Spacer(Modifier.height(6.dp))
            Row {
                OutlinedButton(
                    onClick = onPickFont,
                    enabled = !state.busy,
                    contentPadding = PaddingValues(horizontal = 10.dp, vertical = 4.dp),
                    modifier = Modifier.height(32.dp),
                ) { Text("选择字库文件", fontSize = 12.sp) }
                Spacer(Modifier.width(8.dp))
                Button(
                    onClick = onSendFont,
                    enabled = !state.busy && target != null && fontDraft != null,
                    contentPadding = PaddingValues(horizontal = 12.dp, vertical = 4.dp),
                    modifier = Modifier.height(32.dp),
                    colors = ButtonDefaults.buttonColors(containerColor = WbPrimary),
                ) { Text("上传字库", fontSize = 12.sp) }
            }
            Spacer(Modifier.height(10.dp))
            HorizontalDivider(color = WbBorder.copy(alpha = 0.6f))
            Spacer(Modifier.height(10.dp))
            Row(verticalAlignment = Alignment.CenterVertically) {
                Text("书籍列表", color = WbText, fontSize = 12.sp, fontWeight = FontWeight.Medium, modifier = Modifier.weight(1f))
                OutlinedButton(
                    onClick = onRefreshBooks,
                    enabled = !state.busy && target != null && transferMode == TransferMode.WIFI,
                    contentPadding = PaddingValues(horizontal = 10.dp, vertical = 2.dp),
                    modifier = Modifier.height(30.dp),
                ) { Text("刷新书籍列表", fontSize = 11.sp) }
            }
            Text(
                bookListText.ifEmpty { "连接后（WiFi 模式）点击刷新显示书籍列表" },
                color = if (bookListText.isEmpty()) WbMuted else WbText,
                fontSize = 11.sp,
                fontFamily = if (bookListText.isEmpty()) FontFamily.Default else FontFamily.Monospace,
                modifier = Modifier.padding(top = 4.dp),
            )
        }

        WorkbenchCard("媒体与语音模型") {
            MediaRow(
                label = if (musicQueueCount > 1) "音乐（4:1 压缩，队列 $musicQueueCount 首）" else "音乐（4:1 压缩）",
                draft = musicDraft,
                busy = state.busy,
                enabled = target != null,
                onPick = onPickMusic,
                onSend = onSendMusic,
            )
            Spacer(Modifier.height(8.dp))
            MediaRow(
                label = "单词词书",
                draft = vocabDraft,
                busy = state.busy,
                enabled = target != null,
                onPick = onPickVocab,
                onSend = onSendVocab,
            )
            Spacer(Modifier.height(8.dp))
            MediaRow(
                label = "词书音频",
                draft = vocabAudioDraft,
                busy = state.busy,
                enabled = target != null,
                onPick = onPickVocabAudio,
                onSend = onSendVocabAudio,
            )
            Spacer(Modifier.height(8.dp))
            MediaRow(
                label = "语音模型 ltvox_hz_v1.bin",
                draft = ttsDraft,
                busy = state.busy,
                enabled = target != null,
                onPick = onPickTts,
                onSend = onSendTts,
            )
            Text(
                "语音模型上传到 /sdcard/mp/tts/ 后，请在设备【设置→测速】回灌 Flash。",
                color = WbMuted,
                fontSize = 11.sp,
                modifier = Modifier.padding(top = 8.dp),
            )
        }

        WorkbenchCard("固件升级") {
            Text(
                firmware?.let { "${it.fileName} · ${it.version ?: "未知版本"} · ${(it.bytes.size + 1023) / 1024} KB" }
                    ?: "未选择固件（.bin）",
                color = if (firmware == null) WbMuted else WbText,
                fontSize = 12.sp,
            )
            if (firmware != null) {
                Text(
                    "SHA256 ${firmware.sha256.take(24)}…",
                    color = WbMuted,
                    fontSize = 10.sp,
                    fontFamily = FontFamily.Monospace,
                    modifier = Modifier.padding(top = 2.dp),
                )
            }
            Spacer(Modifier.height(8.dp))
            Row {
                OutlinedButton(
                    onClick = onPickFirmware,
                    enabled = !state.busy,
                    contentPadding = PaddingValues(horizontal = 10.dp, vertical = 4.dp),
                    modifier = Modifier.height(32.dp),
                ) { Text("选择固件", fontSize = 12.sp) }
                Spacer(Modifier.width(8.dp))
                Button(
                    onClick = onFlash,
                    enabled = !state.busy && target != null && firmware != null,
                    contentPadding = PaddingValues(horizontal = 12.dp, vertical = 4.dp),
                    modifier = Modifier.height(32.dp),
                    colors = ButtonDefaults.buttonColors(containerColor = WbErr),
                ) { Text("刷入固件（蓝牙）", fontSize = 12.sp) }
            }
            Text(
                "刷机固定走蓝牙，不会使用 WiFi 通道。",
                color = WbMuted,
                fontSize = 11.sp,
                modifier = Modifier.padding(top = 6.dp),
            )
        }

        Spacer(Modifier.height(16.dp))
        Text(
            "提示：锁屏状态下设备会拒绝上传，请先解锁；WiFi 上传需要 Android 10+ 并在系统弹窗允许连接设备热点。",
            color = WbMuted,
            fontSize = 11.sp,
        )
        Spacer(Modifier.height(20.dp))
    }
}

@Composable
private fun WorkbenchCard(title: String, content: @Composable ColumnScope.() -> Unit) {
    Box(modifier = Modifier.fillMaxWidth().padding(top = 14.dp)) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(top = 9.dp)
                .border(1.dp, WbBorder, RoundedCornerShape(8.dp))
                .background(WbSurface, RoundedCornerShape(8.dp))
                .padding(horizontal = 12.dp, vertical = 12.dp),
            content = content,
        )
        Text(
            title,
            color = WbPrimary,
            fontSize = 13.sp,
            fontWeight = FontWeight.SemiBold,
            modifier = Modifier
                .padding(start = 12.dp)
                .background(WbBg)
                .padding(horizontal = 5.dp),
        )
    }
}

@Composable
private fun StatusBanner(state: UiState, onCancel: () -> Unit, onDismiss: () -> Unit) {
    if (!state.busy && state.tone == Tone.NEUTRAL && state.title == "就绪") {
        return
    }
    val accent = when (state.tone) {
        Tone.SUCCESS -> WbOk
        Tone.WARNING -> WbWarn
        Tone.ERROR -> WbErr
        Tone.NEUTRAL -> WbPrimary
    }
    Column(
        modifier = Modifier
            .fillMaxWidth()
            .padding(top = 10.dp)
            .border(1.dp, accent.copy(alpha = 0.5f), RoundedCornerShape(8.dp))
            .background(WbSurface, RoundedCornerShape(8.dp))
            .padding(horizontal = 12.dp, vertical = 10.dp),
    ) {
        Row(verticalAlignment = Alignment.CenterVertically) {
            Text(state.title, color = accent, fontSize = 13.sp, fontWeight = FontWeight.SemiBold, modifier = Modifier.weight(1f))
            if (state.busy) {
                OutlinedButton(
                    onClick = onCancel,
                    contentPadding = PaddingValues(horizontal = 10.dp, vertical = 2.dp),
                    modifier = Modifier.height(28.dp),
                ) { Text("取消", fontSize = 11.sp) }
            } else {
                OutlinedButton(
                    onClick = onDismiss,
                    contentPadding = PaddingValues(horizontal = 10.dp, vertical = 2.dp),
                    modifier = Modifier.height(28.dp),
                ) { Text("知道了", fontSize = 11.sp) }
            }
        }
        if (state.detail.isNotBlank()) {
            Text(
                state.detail,
                color = WbMuted,
                fontSize = 11.sp,
                modifier = Modifier.padding(top = 4.dp),
            )
        }
        if (state.busy) {
            Spacer(Modifier.height(6.dp))
            val p = state.progress
            if (p != null) {
                LinearProgressIndicator(
                    progress = { p.coerceIn(0f, 1f) },
                    modifier = Modifier.fillMaxWidth().height(5.dp),
                    color = WbPrimary,
                    trackColor = WbBorder.copy(alpha = 0.4f),
                )
            } else {
                LinearProgressIndicator(
                    modifier = Modifier.fillMaxWidth().height(5.dp),
                    color = WbPrimary,
                    trackColor = WbBorder.copy(alpha = 0.4f),
                )
            }
        }
    }
}

@Composable
private fun MediaRow(
    label: String,
    draft: NamedDraft?,
    busy: Boolean,
    enabled: Boolean,
    onPick: () -> Unit,
    onSend: () -> Unit,
) {
    Column {
        Text(label, color = WbText, fontSize = 12.sp, fontWeight = FontWeight.Medium)
        Text(
            draft?.name ?: "未选择文件",
            color = WbMuted,
            fontSize = 11.sp,
            maxLines = 1,
            overflow = TextOverflow.Ellipsis,
            modifier = Modifier.padding(top = 1.dp),
        )
        Row(modifier = Modifier.padding(top = 5.dp)) {
            OutlinedButton(
                onClick = onPick,
                enabled = !busy,
                contentPadding = PaddingValues(horizontal = 10.dp, vertical = 2.dp),
                modifier = Modifier.height(30.dp),
            ) { Text("选择文件", fontSize = 11.sp) }
            Spacer(Modifier.width(8.dp))
            Button(
                onClick = onSend,
                enabled = !busy && enabled && draft != null,
                contentPadding = PaddingValues(horizontal = 12.dp, vertical = 2.dp),
                modifier = Modifier.height(30.dp),
                colors = ButtonDefaults.buttonColors(containerColor = WbPrimary),
            ) { Text("上传", fontSize = 11.sp) }
        }
    }
}
