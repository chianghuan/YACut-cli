// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

package com.yacut.preview

import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.yacut.sdk.YACutPerfMetric
import java.util.Locale

@Composable
fun PerfMetricsOverlay(
    metrics: List<YACutPerfMetric>,
    presentedFrames: Long,
    lastSeekUs: Long,
    modifier: Modifier = Modifier,
) {
    Column(
        modifier = modifier
            .background(Color.Black.copy(alpha = 0.58f), RoundedCornerShape(7.dp))
            .padding(horizontal = 9.dp, vertical = 7.dp),
        verticalArrangement = Arrangement.spacedBy(3.dp),
    ) {
        Row(
            horizontalArrangement = Arrangement.spacedBy(8.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Text(
                text = "PERF HUD (1s p50/p95)",
                fontSize = 10.sp,
                fontWeight = FontWeight.Bold,
                fontFamily = FontFamily.Monospace,
                color = YACutColors.HudTitle,
            )
            Text(
                text = "frames=$presentedFrames",
                fontSize = 10.sp,
                fontFamily = FontFamily.Monospace,
                color = Color.White.copy(alpha = 0.65f),
            )
            if (lastSeekUs >= 0L) {
                Text(
                    text = String.format(Locale.US, "seek=%.1fms", lastSeekUs / 1000.0),
                    fontSize = 10.sp,
                    fontFamily = FontFamily.Monospace,
                    color = Color.White.copy(alpha = 0.65f),
                )
            }
        }

        if (metrics.isEmpty()) {
            Text(
                text = "采集首秒窗口中…",
                fontSize = 10.sp,
                fontFamily = FontFamily.Monospace,
                color = Color.White.copy(alpha = 0.55f),
            )
        } else {
            for (item in metrics) {
                Row(
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Text(
                        text = item.name,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                        fontSize = 10.sp,
                        fontFamily = FontFamily.Monospace,
                        color = Color.White.copy(alpha = 0.88f),
                        modifier = Modifier.width(126.dp),
                    )
                    if (item.hasPresent) {
                        // 汇点节点（render.present / audio.output）的 wall 包含预渲染提前等待，
                        // 真正上屏耗时为 presentP50Ms，按 presentP50Ms 着色避免把健康的提前缓冲误标红。
                        Text(
                            text = String.format(Locale.US, "pres %.1fms", item.presentP50Ms),
                            fontSize = 10.sp,
                            fontFamily = FontFamily.Monospace,
                            color = latencyColor(item.presentP50Ms),
                        )
                        Text(
                            text = String.format(Locale.US, "(buf %.0fms)", item.p50Ms),
                            fontSize = 10.sp,
                            fontFamily = FontFamily.Monospace,
                            color = Color.White.copy(alpha = 0.55f),
                        )
                    } else {
                        Text(
                            text = String.format(Locale.US, "%.1f / %.1f ms", item.p50Ms, item.p95Ms),
                            fontSize = 10.sp,
                            fontFamily = FontFamily.Monospace,
                            color = latencyColor(item.p50Ms),
                        )
                    }
                }
            }
        }
    }
}

private fun latencyColor(ms: Double): Color = when {
    ms < 8.0 -> YACutColors.LatencyGreen
    ms < 16.0 -> YACutColors.LatencyAmber
    else -> YACutColors.LatencyRed
}
