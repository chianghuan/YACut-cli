// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

package com.yacut.preview

import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.CheckCircle
import androidx.compose.material.icons.filled.Movie
import androidx.compose.material.icons.filled.PauseCircle
import androidx.compose.material.icons.filled.PlayArrow
import androidx.compose.material.icons.filled.SaveAlt
import androidx.compose.material.icons.filled.Share
import androidx.compose.material.icons.filled.Verified
import androidx.compose.material.icons.filled.Warning
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.ModalBottomSheet
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.rememberModalBottomSheetState
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import java.io.File
import kotlin.math.roundToInt

@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun ExportSheet(
    uiState: PreviewUiState,
    presets: List<ExportPresetOption>,
    onStartExport: (ExportPresetOption) -> Unit,
    onPauseExport: () -> Unit,
    onResumeExport: () -> Unit,
    onCancelExport: () -> Unit,
    onRetrySaveToGallery: (File) -> Unit,
    onShareFile: (File) -> Unit,
    onDismiss: () -> Unit,
) {
    val sheetState = rememberModalBottomSheetState(skipPartiallyExpanded = true)
    var selectedPresetId by rememberSaveable { mutableStateOf("web_compat_h264") }
    val selectedPreset = presets.firstOrNull { it.id == selectedPresetId } ?: presets.first()

    ModalBottomSheet(
        onDismissRequest = onDismiss,
        sheetState = sheetState,
        containerColor = YACutColors.SheetBackground,
        contentColor = Color.White,
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .fillMaxHeight(0.86f),
        ) {
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(horizontal = 16.dp, vertical = 4.dp),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.SpaceBetween,
            ) {
                Text(
                    text = "导出视频",
                    fontSize = 17.sp,
                    fontWeight = FontWeight.Bold,
                    color = Color.White,
                )
                TextButton(onClick = onDismiss) {
                    Text("完成", color = YACutColors.Accent)
                }
            }

            HorizontalDivider(color = Color.White.copy(alpha = 0.08f))

            LazyColumn(
                modifier = Modifier.fillMaxWidth(),
                contentPadding = PaddingValues(horizontal = 16.dp, vertical = 12.dp),
                verticalArrangement = Arrangement.spacedBy(12.dp),
            ) {
                item {
                    Text(
                        text = "交付预设（Preset）",
                        fontSize = 12.sp,
                        fontWeight = FontWeight.SemiBold,
                        color = Color.White.copy(alpha = 0.6f),
                    )
                }

                item {
                    Surface(
                        color = YACutColors.CardBackground,
                        shape = RoundedCornerShape(12.dp),
                        modifier = Modifier.fillMaxWidth(),
                    ) {
                        Column {
                            presets.forEachIndexed { index, preset ->
                                Row(
                                    modifier = Modifier
                                        .fillMaxWidth()
                                        .clickable(enabled = !uiState.isExporting) {
                                            selectedPresetId = preset.id
                                        }
                                        .padding(horizontal = 14.dp, vertical = 11.dp),
                                    verticalAlignment = Alignment.CenterVertically,
                                    horizontalArrangement = Arrangement.SpaceBetween,
                                ) {
                                    Column(
                                        modifier = Modifier.weight(1f),
                                        verticalArrangement = Arrangement.spacedBy(2.dp),
                                    ) {
                                        Text(
                                            text = preset.title,
                                            fontSize = 14.sp,
                                            fontWeight = FontWeight.SemiBold,
                                            color = Color.White,
                                        )
                                        Text(
                                            text = preset.detail,
                                            fontSize = 12.sp,
                                            color = Color.White.copy(alpha = 0.6f),
                                        )
                                    }
                                    if (selectedPresetId == preset.id) {
                                        Icon(
                                            imageVector = Icons.Filled.CheckCircle,
                                            contentDescription = "已选预设",
                                            tint = YACutColors.Accent,
                                            modifier = Modifier.size(20.dp),
                                        )
                                    }
                                }
                                if (index < presets.lastIndex) {
                                    HorizontalDivider(
                                        color = Color.White.copy(alpha = 0.08f),
                                        modifier = Modifier.padding(start = 14.dp),
                                    )
                                }
                            }
                        }
                    }
                }

                item {
                    Text(
                        text = "导出状态",
                        fontSize = 12.sp,
                        fontWeight = FontWeight.SemiBold,
                        color = Color.White.copy(alpha = 0.6f),
                    )
                }

                item {
                    Surface(
                        color = YACutColors.CardBackground,
                        shape = RoundedCornerShape(12.dp),
                        modifier = Modifier.fillMaxWidth(),
                    ) {
                        Column(
                            modifier = Modifier.padding(14.dp),
                            verticalArrangement = Arrangement.spacedBy(10.dp),
                        ) {
                            when {
                                uiState.isExporting -> {
                                    Row(
                                        modifier = Modifier.fillMaxWidth(),
                                        horizontalArrangement = Arrangement.SpaceBetween,
                                        verticalAlignment = Alignment.CenterVertically,
                                    ) {
                                        Text(
                                            text = if (uiState.isExportResuming) {
                                                "正在从断点无损续导…"
                                            } else {
                                                "正在后台硬编导出…"
                                            },
                                            fontSize = 14.sp,
                                            fontWeight = FontWeight.Medium,
                                            color = Color.White,
                                        )
                                        Text(
                                            text = "${(uiState.exportProgress * 100.0).roundToInt()}%",
                                            fontSize = 14.sp,
                                            fontWeight = FontWeight.Bold,
                                            fontFamily = FontFamily.Monospace,
                                            color = YACutColors.Accent,
                                        )
                                    }

                                    LinearProgressIndicator(
                                        progress = { uiState.exportProgress.toFloat().coerceIn(0f, 1f) },
                                        modifier = Modifier.fillMaxWidth(),
                                        color = YACutColors.Accent,
                                        trackColor = Color.White.copy(alpha = 0.14f),
                                    )

                                    uiState.exportStatusNote?.let { note ->
                                        Text(
                                            text = note,
                                            fontSize = 12.sp,
                                            color = Color.White.copy(alpha = 0.65f),
                                        )
                                    }

                                    Row(
                                        modifier = Modifier.fillMaxWidth(),
                                        horizontalArrangement = Arrangement.spacedBy(10.dp),
                                    ) {
                                        OutlinedButton(
                                            onClick = onPauseExport,
                                            modifier = Modifier.weight(1f),
                                        ) {
                                            Icon(
                                                imageVector = Icons.Filled.PauseCircle,
                                                contentDescription = null,
                                                modifier = Modifier.size(16.dp),
                                            )
                                            Spacer(modifier = Modifier.width(4.dp))
                                            Text("暂停断点")
                                        }
                                        OutlinedButton(
                                            onClick = onCancelExport,
                                            colors = ButtonDefaults.outlinedButtonColors(
                                                contentColor = YACutColors.LatencyRed,
                                            ),
                                            modifier = Modifier.weight(1f),
                                        ) {
                                            Text("取消导出")
                                        }
                                    }
                                }

                                uiState.isExportPausedForResume -> {
                                    Row(
                                        modifier = Modifier.fillMaxWidth(),
                                        horizontalArrangement = Arrangement.SpaceBetween,
                                        verticalAlignment = Alignment.CenterVertically,
                                    ) {
                                        Row(
                                            verticalAlignment = Alignment.CenterVertically,
                                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                                        ) {
                                            Icon(
                                                imageVector = Icons.Filled.PauseCircle,
                                                contentDescription = null,
                                                tint = YACutColors.Accent,
                                                modifier = Modifier.size(18.dp),
                                            )
                                            Text(
                                                text = "导出已暂停（断点已保存）",
                                                fontSize = 14.sp,
                                                fontWeight = FontWeight.SemiBold,
                                                color = YACutColors.Accent,
                                            )
                                        }
                                        Text(
                                            text = "${(uiState.exportProgress * 100.0).roundToInt()}%",
                                            fontSize = 14.sp,
                                            fontWeight = FontWeight.Bold,
                                            fontFamily = FontFamily.Monospace,
                                            color = Color.White,
                                        )
                                    }

                                    LinearProgressIndicator(
                                        progress = { uiState.exportProgress.toFloat().coerceIn(0f, 1f) },
                                        modifier = Modifier.fillMaxWidth(),
                                        color = YACutColors.Accent,
                                        trackColor = Color.White.copy(alpha = 0.14f),
                                    )

                                    uiState.exportStatusNote?.let { note ->
                                        Text(
                                            text = note,
                                            fontSize = 12.sp,
                                            color = Color.White.copy(alpha = 0.65f),
                                        )
                                    }

                                    Button(
                                        onClick = onResumeExport,
                                        colors = ButtonDefaults.buttonColors(
                                            containerColor = YACutColors.Accent,
                                            contentColor = Color.Black,
                                        ),
                                        modifier = Modifier.fillMaxWidth(),
                                    ) {
                                        Icon(
                                            imageVector = Icons.Filled.PlayArrow,
                                            contentDescription = null,
                                            modifier = Modifier.size(18.dp),
                                        )
                                        Spacer(modifier = Modifier.width(6.dp))
                                        Text("立即从断点续导", fontWeight = FontWeight.Bold)
                                    }

                                    OutlinedButton(
                                        onClick = onCancelExport,
                                        colors = ButtonDefaults.outlinedButtonColors(
                                            contentColor = YACutColors.LatencyRed,
                                        ),
                                        modifier = Modifier.fillMaxWidth(),
                                    ) {
                                        Text("放弃断点并清理缓存")
                                    }
                                }

                                else -> {
                                    Button(
                                        onClick = { onStartExport(selectedPreset) },
                                        colors = ButtonDefaults.buttonColors(
                                            containerColor = YACutColors.Accent,
                                            contentColor = Color.Black,
                                        ),
                                        modifier = Modifier.fillMaxWidth(),
                                    ) {
                                        Icon(
                                            imageVector = Icons.Filled.Movie,
                                            contentDescription = null,
                                            modifier = Modifier.size(18.dp),
                                        )
                                        Spacer(modifier = Modifier.width(6.dp))
                                        Text("开始后台导出", fontWeight = FontWeight.Bold)
                                    }

                                    val outputFile = uiState.exportOutputFile
                                    if (outputFile != null) {
                                        HorizontalDivider(color = Color.White.copy(alpha = 0.08f))

                                        if (uiState.isSavingToGallery) {
                                            Row(
                                                verticalAlignment = Alignment.CenterVertically,
                                                horizontalArrangement = Arrangement.spacedBy(8.dp),
                                            ) {
                                                CircularProgressIndicator(
                                                    modifier = Modifier.size(16.dp),
                                                    strokeWidth = 2.dp,
                                                    color = YACutColors.Accent,
                                                )
                                                Text(
                                                    text = "导出完成，正在自动保存到系统相册…",
                                                    fontSize = 13.sp,
                                                    color = Color.White,
                                                )
                                            }
                                        } else if (uiState.exportSavedToGallery) {
                                            Row(
                                                verticalAlignment = Alignment.CenterVertically,
                                                horizontalArrangement = Arrangement.spacedBy(6.dp),
                                            ) {
                                                Icon(
                                                    imageVector = Icons.Filled.Verified,
                                                    contentDescription = null,
                                                    tint = YACutColors.LatencyGreen,
                                                    modifier = Modifier.size(18.dp),
                                                )
                                                Text(
                                                    text = uiState.exportSaveMessage ?: "导出完成并已自动保存到系统相册",
                                                    fontSize = 13.sp,
                                                    fontWeight = FontWeight.SemiBold,
                                                    color = YACutColors.LatencyGreen,
                                                )
                                            }
                                        } else {
                                            Row(
                                                verticalAlignment = Alignment.CenterVertically,
                                                horizontalArrangement = Arrangement.spacedBy(6.dp),
                                            ) {
                                                Icon(
                                                    imageVector = Icons.Filled.Verified,
                                                    contentDescription = null,
                                                    tint = YACutColors.LatencyGreen,
                                                    modifier = Modifier.size(18.dp),
                                                )
                                                Text(
                                                    text = "导出完成：${outputFile.name}",
                                                    fontSize = 13.sp,
                                                    color = YACutColors.LatencyGreen,
                                                )
                                            }
                                            uiState.exportSaveMessage?.let { msg ->
                                                Text(
                                                    text = msg,
                                                    fontSize = 12.sp,
                                                    color = Color.White.copy(alpha = 0.65f),
                                                )
                                            }
                                        }

                                        val ext = outputFile.extension.lowercase()
                                        if (!uiState.exportSavedToGallery && !uiState.isSavingToGallery &&
                                            (ext == "mp4" || ext == "mov")
                                        ) {
                                            OutlinedButton(
                                                onClick = { onRetrySaveToGallery(outputFile) },
                                                modifier = Modifier.fillMaxWidth(),
                                            ) {
                                                Icon(
                                                    imageVector = Icons.Filled.SaveAlt,
                                                    contentDescription = null,
                                                    modifier = Modifier.size(16.dp),
                                                )
                                                Spacer(modifier = Modifier.width(6.dp))
                                                Text("重试保存到系统相册")
                                            }
                                        }

                                        OutlinedButton(
                                            onClick = { onShareFile(outputFile) },
                                            modifier = Modifier.fillMaxWidth(),
                                        ) {
                                            Icon(
                                                imageVector = Icons.Filled.Share,
                                                contentDescription = null,
                                                modifier = Modifier.size(16.dp),
                                            )
                                            Spacer(modifier = Modifier.width(6.dp))
                                            Text("更多分享 / 另存为")
                                        }
                                    }

                                    uiState.exportError?.let { err ->
                                        Row(
                                            verticalAlignment = Alignment.CenterVertically,
                                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                                        ) {
                                            Icon(
                                                imageVector = Icons.Filled.Warning,
                                                contentDescription = null,
                                                tint = YACutColors.WarningOrange,
                                                modifier = Modifier.size(16.dp),
                                            )
                                            Text(
                                                text = err,
                                                fontSize = 12.sp,
                                                color = YACutColors.WarningOrange,
                                            )
                                        }
                                    }
                                }
                            }
                        }
                    }
                }

                item { Spacer(modifier = Modifier.height(16.dp)) }
            }
        }
    }
}
