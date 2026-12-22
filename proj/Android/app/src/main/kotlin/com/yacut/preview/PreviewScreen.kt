// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

package com.yacut.preview

import android.view.GestureDetector
import android.view.MotionEvent
import android.view.SurfaceHolder
import android.view.SurfaceView
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.gestures.detectHorizontalDragGestures
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.navigationBarsPadding
import androidx.compose.foundation.layout.offset
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.statusBarsPadding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.VolumeOff
import androidx.compose.material.icons.automirrored.filled.VolumeUp
import androidx.compose.material.icons.filled.AddCircle
import androidx.compose.material.icons.filled.Description
import androidx.compose.material.icons.filled.FastForward
import androidx.compose.material.icons.filled.FastRewind
import androidx.compose.material.icons.filled.Folder
import androidx.compose.material.icons.filled.IosShare
import androidx.compose.material.icons.filled.KeyboardArrowDown
import androidx.compose.material.icons.filled.Movie
import androidx.compose.material.icons.filled.Pause
import androidx.compose.material.icons.filled.PhotoLibrary
import androidx.compose.material.icons.filled.PlayArrow
import androidx.compose.material.icons.filled.Repeat
import androidx.compose.material.icons.filled.SkipPrevious
import androidx.compose.material.icons.filled.Speed
import androidx.compose.material.icons.filled.Tune
import androidx.compose.material.icons.filled.Warning
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.Icon
import androidx.compose.material3.Slider
import androidx.compose.material3.SliderDefaults
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.draw.shadow
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.IntOffset
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.compose.ui.viewinterop.AndroidView
import java.util.Locale
import kotlin.math.max
import kotlin.math.roundToInt

private enum class ActivePreviewSheet {
    DRAFT_PICKER,
    DRAFT_JSON,
    EXPORT,
}

@Composable
fun PreviewScreen(
    viewModel: PreviewViewModel,
    onPickGallery: () -> Unit,
    onPickFile: () -> Unit,
) {
    val uiState by viewModel.uiState.collectAsState()
    var activeSheet by remember { mutableStateOf<ActivePreviewSheet?>(null) }
    var showImportMenu by remember { mutableStateOf(false) }
    var showVolumeSlider by remember { mutableStateOf(false) }

    Column(
        modifier = Modifier
            .fillMaxSize()
            .background(Color.Black),
    ) {
        TopToolbar(
            title = uiState.currentTitle,
            showMetricsHud = uiState.showMetricsHud,
            showImportMenu = showImportMenu,
            onOpenDraftPicker = { activeSheet = ActivePreviewSheet.DRAFT_PICKER },
            onToggleImportMenu = { showImportMenu = !showImportMenu },
            onDismissImportMenu = { showImportMenu = false },
            onPickGallery = {
                showImportMenu = false
                onPickGallery()
            },
            onPickFile = {
                showImportMenu = false
                onPickFile()
            },
            onOpenDraftJson = { activeSheet = ActivePreviewSheet.DRAFT_JSON },
            onToggleMetricsHud = { viewModel.toggleMetricsHud() },
            onOpenExport = { activeSheet = ActivePreviewSheet.EXPORT },
        )

        Box(
            modifier = Modifier
                .weight(1f)
                .fillMaxWidth()
                .background(Color.Black),
        ) {
            VideoSurfaceCanvas(
                onSurfaceCreated = viewModel::onSurfaceCreated,
                onSurfaceChanged = viewModel::onSurfaceChanged,
                onSurfaceDestroyedSync = viewModel::onSurfaceDestroyedSync,
                onSingleTap = viewModel::togglePlayPause,
                onDoubleTap = viewModel::stopAndRewind,
                modifier = Modifier.fillMaxSize(),
            )

            // 左上角实时状态徽章 + 可折叠性能 HUD
            Column(
                modifier = Modifier
                    .align(Alignment.TopStart)
                    .padding(horizontal = 12.dp, vertical = 10.dp),
                verticalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                StatusBadgeRow(
                    snapshot = uiState.snapshot,
                    runtimeNotice = uiState.runtimeNotice,
                )

                AnimatedVisibility(visible = uiState.showMetricsHud) {
                    PerfMetricsOverlay(
                        metrics = uiState.snapshot.metrics,
                        presentedFrames = uiState.snapshot.presentedFrames,
                        lastSeekUs = uiState.snapshot.lastSeekUs,
                    )
                }
            }

            // 加载中或错误提示浮层
            if (uiState.isLoading) {
                Column(
                    modifier = Modifier
                        .align(Alignment.Center)
                        .background(Color.Black.copy(alpha = 0.74f), RoundedCornerShape(12.dp))
                        .padding(horizontal = 20.dp, vertical = 14.dp),
                    horizontalAlignment = Alignment.CenterHorizontally,
                    verticalArrangement = Arrangement.spacedBy(10.dp),
                ) {
                    CircularProgressIndicator(
                        color = Color.White,
                        strokeWidth = 2.5.dp,
                        modifier = Modifier.size(28.dp),
                    )
                    Text(
                        text = uiState.loadingMessage,
                        fontSize = 12.sp,
                        color = Color.White.copy(alpha = 0.9f),
                    )
                }
            } else if (uiState.errorMessage != null) {
                Column(
                    modifier = Modifier
                        .align(Alignment.Center)
                        .padding(24.dp)
                        .background(Color.Black.copy(alpha = 0.84f), RoundedCornerShape(14.dp))
                        .padding(18.dp),
                    horizontalAlignment = Alignment.CenterHorizontally,
                    verticalArrangement = Arrangement.spacedBy(10.dp),
                ) {
                    Icon(
                        imageVector = Icons.Filled.Warning,
                        contentDescription = null,
                        tint = YACutColors.WarningOrange,
                        modifier = Modifier.size(28.dp),
                    )
                    Text(
                        text = uiState.errorMessage ?: "",
                        fontSize = 14.sp,
                        color = Color.White,
                        textAlign = TextAlign.Center,
                    )
                    Button(
                        onClick = { activeSheet = ActivePreviewSheet.DRAFT_PICKER },
                        colors = ButtonDefaults.buttonColors(
                            containerColor = YACutColors.Accent,
                            contentColor = Color.Black,
                        ),
                        shape = RoundedCornerShape(8.dp),
                    ) {
                        Text("切换草稿", fontSize = 12.sp, fontWeight = FontWeight.Bold)
                    }
                }
            }
        }

        ControlDeck(
            uiState = uiState,
            showVolumeSlider = showVolumeSlider,
            onToggleVolumeSlider = { showVolumeSlider = !showVolumeSlider },
            onBeginScrub = viewModel::beginScrub,
            onScrub = viewModel::scrubTo,
            onEndScrub = viewModel::endScrub,
            onToggleLoop = viewModel::toggleLoop,
            onStopAndRewind = viewModel::stopAndRewind,
            onStepBack = { viewModel.stepByMs(-1000.0) },
            onTogglePlayPause = viewModel::togglePlayPause,
            onStepForward = { viewModel.stepByMs(1000.0) },
            onToggleMute = viewModel::toggleMute,
            onVolumeChange = viewModel::setVolume,
        )
    }

    when (activeSheet) {
        ActivePreviewSheet.DRAFT_PICKER -> {
            DraftPickerSheet(
                sampleDrafts = uiState.sampleDrafts,
                currentPath = uiState.currentPath,
                onSelectDraft = { item -> viewModel.loadSampleDraft(item, autoPlay = true) },
                onPickGallery = onPickGallery,
                onPickFile = onPickFile,
                onDismiss = { activeSheet = null },
            )
        }

        ActivePreviewSheet.DRAFT_JSON -> {
            DraftJsonSheet(
                title = uiState.currentTitle,
                draftJsonProvider = viewModel::currentDraftJson,
                planDumpProvider = viewModel::currentPlanDump,
                warnings = uiState.warnings,
                onDismiss = { activeSheet = null },
            )
        }

        ActivePreviewSheet.EXPORT -> {
            ExportSheet(
                uiState = uiState,
                presets = viewModel.exportPresets,
                onStartExport = viewModel::startExport,
                onPauseExport = viewModel::pauseExportToCheckpoint,
                onResumeExport = viewModel::resumeExportFromCheckpointIfNeeded,
                onCancelExport = viewModel::cancelExport,
                onRetrySaveToGallery = viewModel::saveVideoToGallery,
                onShareFile = viewModel::shareExportedFile,
                onDismiss = { activeSheet = null },
            )
        }

        null -> Unit
    }
}

@Composable
private fun TopToolbar(
    title: String,
    showMetricsHud: Boolean,
    showImportMenu: Boolean,
    onOpenDraftPicker: () -> Unit,
    onToggleImportMenu: () -> Unit,
    onDismissImportMenu: () -> Unit,
    onPickGallery: () -> Unit,
    onPickFile: () -> Unit,
    onOpenDraftJson: () -> Unit,
    onToggleMetricsHud: () -> Unit,
    onOpenExport: () -> Unit,
) {
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .background(YACutColors.PanelBackground)
            .statusBarsPadding()
            .padding(horizontal = 12.dp, vertical = 8.dp),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(8.dp),
    ) {
        Row(
            modifier = Modifier
                .weight(1f)
                .clip(RoundedCornerShape(8.dp))
                .background(YACutColors.CardBackground)
                .clickable(onClick = onOpenDraftPicker)
                .padding(horizontal = 10.dp, vertical = 7.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            Icon(
                imageVector = Icons.Filled.Movie,
                contentDescription = null,
                tint = YACutColors.Accent,
                modifier = Modifier.size(16.dp),
            )
            Text(
                text = title,
                fontSize = 13.sp,
                fontWeight = FontWeight.SemiBold,
                color = Color.White,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
                modifier = Modifier.weight(1f, fill = false),
            )
            Icon(
                imageVector = Icons.Filled.KeyboardArrowDown,
                contentDescription = null,
                tint = Color.White.copy(alpha = 0.6f),
                modifier = Modifier.size(16.dp),
            )
        }

        Box {
            Box(
                modifier = Modifier
                    .size(32.dp)
                    .clip(CircleShape)
                    .clickable(onClick = onToggleImportMenu),
                contentAlignment = Alignment.Center,
            ) {
                Icon(
                    imageVector = Icons.Filled.AddCircle,
                    contentDescription = "导入素材",
                    tint = Color.White.copy(alpha = 0.9f),
                    modifier = Modifier.size(22.dp),
                )
            }
            DropdownMenu(
                expanded = showImportMenu,
                onDismissRequest = onDismissImportMenu,
                containerColor = YACutColors.CardBackground,
            ) {
                DropdownMenuItem(
                    text = { Text("从相册导入视频 / 图片", color = Color.White) },
                    leadingIcon = {
                        Icon(
                            imageVector = Icons.Filled.PhotoLibrary,
                            contentDescription = null,
                            tint = YACutColors.Accent,
                        )
                    },
                    onClick = onPickGallery,
                )
                DropdownMenuItem(
                    text = { Text("从文件导入草稿 / 媒体", color = Color.White) },
                    leadingIcon = {
                        Icon(
                            imageVector = Icons.Filled.Folder,
                            contentDescription = null,
                            tint = YACutColors.WarningOrange,
                        )
                    },
                    onClick = onPickFile,
                )
            }
        }

        Box(
            modifier = Modifier
                .size(32.dp)
                .clip(RoundedCornerShape(8.dp))
                .background(YACutColors.CardBackground)
                .clickable(onClick = onOpenDraftJson),
            contentAlignment = Alignment.Center,
        ) {
            Icon(
                imageVector = Icons.Filled.Description,
                contentDescription = "查看草稿 JSON",
                tint = Color.White.copy(alpha = 0.88f),
                modifier = Modifier.size(17.dp),
            )
        }

        Box(
            modifier = Modifier
                .size(32.dp)
                .clip(RoundedCornerShape(8.dp))
                .background(YACutColors.CardBackground)
                .clickable(onClick = onToggleMetricsHud),
            contentAlignment = Alignment.Center,
        ) {
            Icon(
                imageVector = Icons.Filled.Speed,
                contentDescription = "性能 HUD",
                tint = if (showMetricsHud) YACutColors.Accent else Color.White.copy(alpha = 0.85f),
                modifier = Modifier.size(18.dp),
            )
        }

        Row(
            modifier = Modifier
                .clip(RoundedCornerShape(8.dp))
                .background(YACutColors.Accent)
                .clickable(onClick = onOpenExport)
                .padding(horizontal = 10.dp, vertical = 7.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(4.dp),
        ) {
            Icon(
                imageVector = Icons.Filled.IosShare,
                contentDescription = null,
                tint = Color.Black,
                modifier = Modifier.size(14.dp),
            )
            Text(
                text = "导出",
                fontSize = 13.sp,
                fontWeight = FontWeight.Bold,
                color = Color.Black,
            )
        }
    }
}

@Composable
private fun StatusBadgeRow(
    snapshot: PreviewSnapshot,
    runtimeNotice: String?,
) {
    Column(verticalArrangement = Arrangement.spacedBy(5.dp)) {
        Row(
            modifier = Modifier
                .background(Color.Black.copy(alpha = 0.58f), RoundedCornerShape(6.dp))
                .padding(horizontal = 9.dp, vertical = 5.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            Box(
                modifier = Modifier
                    .size(7.dp)
                    .clip(CircleShape)
                    .background(if (snapshot.isPlaying) YACutColors.LatencyGreen else YACutColors.WarningOrange),
            )
            Text(
                text = snapshot.backendSummary,
                fontSize = 11.sp,
                fontWeight = FontWeight.SemiBold,
                fontFamily = FontFamily.Monospace,
                color = Color.White.copy(alpha = 0.92f),
            )
            if (snapshot.canvasWidth > 0 && snapshot.canvasHeight > 0) {
                Text(
                    text = "· ${snapshot.canvasWidth}×${snapshot.canvasHeight} @${snapshot.fps}fps",
                    fontSize = 11.sp,
                    fontWeight = FontWeight.Medium,
                    fontFamily = FontFamily.Monospace,
                    color = Color.White.copy(alpha = 0.68f),
                )
            }
        }

        if (!runtimeNotice.isNullOrBlank()) {
            Text(
                text = runtimeNotice,
                fontSize = 10.sp,
                fontFamily = FontFamily.Monospace,
                color = YACutColors.LatencyAmber,
                modifier = Modifier
                    .background(Color.Black.copy(alpha = 0.64f), RoundedCornerShape(5.dp))
                    .padding(horizontal = 8.dp, vertical = 3.dp),
            )
        }
    }
}

@Composable
private fun VideoSurfaceCanvas(
    onSurfaceCreated: (android.view.Surface, Int, Int) -> Unit,
    onSurfaceChanged: (android.view.Surface, Int, Int) -> Unit,
    onSurfaceDestroyedSync: () -> Unit,
    onSingleTap: () -> Unit,
    onDoubleTap: () -> Unit,
    modifier: Modifier = Modifier,
) {
    AndroidView(
        modifier = modifier,
        factory = { context ->
            SurfaceView(context).apply {
                setZOrderMediaOverlay(false)
                holder.addCallback(
                    object : SurfaceHolder.Callback {
                        override fun surfaceCreated(holder: SurfaceHolder) {
                            val frame = holder.surfaceFrame
                            val w = max(1, if (frame.width() > 0) frame.width() else width)
                            val h = max(1, if (frame.height() > 0) frame.height() else height)
                            onSurfaceCreated(holder.surface, w, h)
                        }

                        override fun surfaceChanged(
                            holder: SurfaceHolder,
                            format: Int,
                            width: Int,
                            height: Int,
                        ) {
                            onSurfaceChanged(holder.surface, max(1, width), max(1, height))
                        }

                        override fun surfaceDestroyed(holder: SurfaceHolder) {
                            // 严格在 surfaceDestroyed 返回前同步解绑 ANativeWindow。
                            onSurfaceDestroyedSync()
                        }
                    },
                )

                val gestureDetector = GestureDetector(
                    context,
                    object : GestureDetector.SimpleOnGestureListener() {
                        override fun onDown(e: MotionEvent): Boolean = true

                        override fun onSingleTapConfirmed(e: MotionEvent): Boolean {
                            onSingleTap()
                            return true
                        }

                        override fun onDoubleTap(e: MotionEvent): Boolean {
                            onDoubleTap()
                            return true
                        }
                    },
                )
                setOnTouchListener { view, event ->
                    val handled = gestureDetector.onTouchEvent(event)
                    if (event.action == MotionEvent.ACTION_UP) {
                        view.performClick()
                    }
                    handled
                }
            }
        },
    )
}

@Composable
private fun ControlDeck(
    uiState: PreviewUiState,
    showVolumeSlider: Boolean,
    onToggleVolumeSlider: () -> Unit,
    onBeginScrub: (Double) -> Unit,
    onScrub: (Double) -> Unit,
    onEndScrub: (Double) -> Unit,
    onToggleLoop: () -> Unit,
    onStopAndRewind: () -> Unit,
    onStepBack: () -> Unit,
    onTogglePlayPause: () -> Unit,
    onStepForward: () -> Unit,
    onToggleMute: () -> Unit,
    onVolumeChange: (Float) -> Unit,
) {
    val snapshot = uiState.snapshot

    Column(
        modifier = Modifier
            .fillMaxWidth()
            .background(YACutColors.PanelBackground)
            .navigationBarsPadding()
            .padding(horizontal = 14.dp, vertical = 10.dp),
        verticalArrangement = Arrangement.spacedBy(8.dp),
    ) {
        // 时间码 + 时长 + Seek 耗时
        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Text(
                text = snapshot.formattedTimecode,
                fontSize = 13.sp,
                fontWeight = FontWeight.Bold,
                fontFamily = FontFamily.Monospace,
                color = YACutColors.Accent,
            )
            Spacer(modifier = Modifier.width(6.dp))
            Text(
                text = "/ ${PreviewEngine.formatTimecode(snapshot.durationMs)}",
                fontSize = 12.sp,
                fontWeight = FontWeight.Medium,
                fontFamily = FontFamily.Monospace,
                color = Color.White.copy(alpha = 0.55f),
            )
            Spacer(modifier = Modifier.weight(1f))
            if (snapshot.lastSeekUs >= 0L) {
                Text(
                    text = String.format(Locale.US, "Seek %.1f ms", snapshot.lastSeekUs / 1000.0),
                    fontSize = 11.sp,
                    fontWeight = FontWeight.Medium,
                    fontFamily = FontFamily.Monospace,
                    color = Color.White.copy(alpha = 0.65f),
                )
            }
        }

        // 高精度拖拽 Scrub 时间条
        ScrubBar(
            fraction = uiState.scrubFraction,
            onBegin = onBeginScrub,
            onChange = onScrub,
            onEnd = onEndScrub,
            modifier = Modifier
                .fillMaxWidth()
                .height(28.dp),
        )

        // 可展开音量条
        AnimatedVisibility(visible = showVolumeSlider) {
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(horizontal = 4.dp),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                Icon(
                    imageVector = Icons.AutoMirrored.Filled.VolumeUp,
                    contentDescription = null,
                    tint = Color.White.copy(alpha = 0.65f),
                    modifier = Modifier.size(16.dp),
                )
                Slider(
                    value = snapshot.volume.coerceIn(0f, 1.5f),
                    onValueChange = onVolumeChange,
                    valueRange = 0f..1.5f,
                    colors = SliderDefaults.colors(
                        thumbColor = Color.White,
                        activeTrackColor = YACutColors.Accent,
                        inactiveTrackColor = Color.White.copy(alpha = 0.2f),
                    ),
                    modifier = Modifier.weight(1f),
                )
                Text(
                    text = "${(snapshot.volume * 100f).roundToInt()}%",
                    fontSize = 11.sp,
                    fontFamily = FontFamily.Monospace,
                    color = Color.White.copy(alpha = 0.75f),
                    textAlign = TextAlign.End,
                    modifier = Modifier.width(38.dp),
                )
            }
        }

        // 主播控按钮行
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(top = 2.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            TransportLabeledButton(
                icon = Icons.Filled.Repeat,
                label = "循环",
                tint = if (snapshot.isLooping) YACutColors.Accent else Color.White.copy(alpha = 0.55f),
                onClick = onToggleLoop,
                modifier = Modifier.weight(1f),
            )

            Box(
                modifier = Modifier
                    .weight(1f)
                    .clip(RoundedCornerShape(8.dp))
                    .clickable(onClick = onStopAndRewind)
                    .padding(vertical = 8.dp),
                contentAlignment = Alignment.Center,
            ) {
                Icon(
                    imageVector = Icons.Filled.SkipPrevious,
                    contentDescription = "回到起点",
                    tint = Color.White.copy(alpha = 0.9f),
                    modifier = Modifier.size(24.dp),
                )
            }

            TransportLabeledButton(
                icon = Icons.Filled.FastRewind,
                label = "-1s",
                tint = Color.White.copy(alpha = 0.9f),
                monospaceLabel = true,
                onClick = onStepBack,
                modifier = Modifier.weight(1f),
            )

            Box(
                modifier = Modifier.weight(1.2f),
                contentAlignment = Alignment.Center,
            ) {
                Box(
                    modifier = Modifier
                        .size(50.dp)
                        .clip(CircleShape)
                        .background(YACutColors.Accent)
                        .clickable(onClick = onTogglePlayPause),
                    contentAlignment = Alignment.Center,
                ) {
                    Icon(
                        imageVector = if (snapshot.isPlaying) Icons.Filled.Pause else Icons.Filled.PlayArrow,
                        contentDescription = if (snapshot.isPlaying) "暂停" else "播放",
                        tint = Color.Black,
                        modifier = Modifier.size(28.dp),
                    )
                }
            }

            TransportLabeledButton(
                icon = Icons.Filled.FastForward,
                label = "+1s",
                tint = Color.White.copy(alpha = 0.9f),
                monospaceLabel = true,
                onClick = onStepForward,
                modifier = Modifier.weight(1f),
            )

            Box(
                modifier = Modifier
                    .weight(1f)
                    .clip(RoundedCornerShape(8.dp))
                    .clickable(onClick = onToggleMute)
                    .padding(vertical = 8.dp),
                contentAlignment = Alignment.Center,
            ) {
                Icon(
                    imageVector = if (snapshot.isMuted) Icons.AutoMirrored.Filled.VolumeOff else Icons.AutoMirrored.Filled.VolumeUp,
                    contentDescription = if (snapshot.isMuted) "取消静音" else "静音",
                    tint = if (snapshot.isMuted) YACutColors.WarningOrange else Color.White.copy(alpha = 0.9f),
                    modifier = Modifier.size(22.dp),
                )
            }

            TransportLabeledButton(
                icon = Icons.Filled.Tune,
                label = "音量",
                tint = if (showVolumeSlider) YACutColors.Accent else Color.White.copy(alpha = 0.55f),
                onClick = onToggleVolumeSlider,
                modifier = Modifier.weight(1f),
            )
        }
    }
}

@Composable
private fun TransportLabeledButton(
    icon: androidx.compose.ui.graphics.vector.ImageVector,
    label: String,
    tint: Color,
    onClick: () -> Unit,
    modifier: Modifier = Modifier,
    monospaceLabel: Boolean = false,
) {
    Column(
        modifier = modifier
            .clip(RoundedCornerShape(8.dp))
            .clickable(onClick = onClick)
            .padding(vertical = 4.dp),
        horizontalAlignment = Alignment.CenterHorizontally,
        verticalArrangement = Arrangement.spacedBy(2.dp),
    ) {
        Icon(
            imageVector = icon,
            contentDescription = label,
            tint = tint,
            modifier = Modifier.size(20.dp),
        )
        Text(
            text = label,
            fontSize = 10.sp,
            fontWeight = if (monospaceLabel) FontWeight.SemiBold else FontWeight.Normal,
            fontFamily = if (monospaceLabel) FontFamily.Monospace else FontFamily.Default,
            color = tint,
        )
    }
}

@Composable
private fun ScrubBar(
    fraction: Double,
    onBegin: (Double) -> Unit,
    onChange: (Double) -> Unit,
    onEnd: (Double) -> Unit,
    modifier: Modifier = Modifier,
) {
    var barWidthPx by remember { mutableFloatStateOf(1f) }
    var dragging by remember { mutableStateOf(false) }
    var dragFraction by remember { mutableFloatStateOf(fraction.toFloat().coerceIn(0f, 1f)) }
    val density = LocalDensity.current

    val activeFraction = if (dragging) dragFraction else fraction.toFloat().coerceIn(0f, 1f)
    val trackHeight = if (dragging) 7.dp else 5.dp
    val thumbSize = if (dragging) 18.dp else 14.dp
    val thumbSizePx = with(density) { thumbSize.toPx() }
    val fillWidthPx = (barWidthPx * activeFraction).coerceIn(0f, barWidthPx)
    val thumbOffsetX = (fillWidthPx - thumbSizePx / 2f).coerceIn(0f, max(0f, barWidthPx - thumbSizePx))

    Box(
        modifier = modifier
            .onSizeChanged { size -> barWidthPx = max(1f, size.width.toFloat()) }
            .pointerInput(Unit) {
                detectTapGestures { offset ->
                    val frac = (offset.x / barWidthPx).toDouble().coerceIn(0.0, 1.0)
                    onBegin(frac)
                    onEnd(frac)
                }
            }
            .pointerInput(Unit) {
                detectHorizontalDragGestures(
                    onDragStart = { offset ->
                        val frac = (offset.x / barWidthPx).coerceIn(0f, 1f)
                        dragging = true
                        dragFraction = frac
                        onBegin(frac.toDouble())
                    },
                    onHorizontalDrag = { change, _ ->
                        change.consume()
                        val frac = (change.position.x / barWidthPx).coerceIn(0f, 1f)
                        dragFraction = frac
                        onChange(frac.toDouble())
                    },
                    onDragEnd = {
                        val finalFrac = dragFraction.toDouble().coerceIn(0.0, 1.0)
                        dragging = false
                        onEnd(finalFrac)
                    },
                    onDragCancel = {
                        val finalFrac = dragFraction.toDouble().coerceIn(0.0, 1.0)
                        dragging = false
                        onEnd(finalFrac)
                    },
                )
            },
        contentAlignment = Alignment.CenterStart,
    ) {
        Box(
            modifier = Modifier
                .fillMaxWidth()
                .height(trackHeight)
                .clip(CircleShape)
                .background(Color.White.copy(alpha = 0.18f)),
        )

        Box(
            modifier = Modifier
                .width(with(density) { fillWidthPx.toDp() })
                .height(trackHeight)
                .clip(CircleShape)
                .background(YACutColors.Accent),
        )

        Box(
            modifier = Modifier
                .offset { IntOffset(thumbOffsetX.roundToInt(), 0) }
                .size(thumbSize)
                .shadow(3.dp, CircleShape)
                .clip(CircleShape)
                .background(Color.White),
        )
    }
}
