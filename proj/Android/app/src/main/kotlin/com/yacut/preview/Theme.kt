// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

package com.yacut.preview

import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.darkColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.ui.graphics.Color

object YACutColors {
    val Accent = Color(0xFF29ADFF)
    val PanelBackground = Color(0xFF14171C)
    val CardBackground = Color(0xFF21242B)
    val SheetBackground = Color(0xFF181B22)
    val CodeBackground = Color(0xFF0F1217)
    val CodeText = Color(0xFFDBEBF9)
    val HudTitle = Color(0xFF59CCFF)
    val LatencyGreen = Color(0xFF61E68F)
    val LatencyAmber = Color(0xFFFFCC4D)
    val LatencyRed = Color(0xFFFF6B61)
    val TagBlueText = Color(0xFF59C7FF)
    val WarningOrange = Color(0xFFFF9F43)
}

private val YACutDarkColorScheme = darkColorScheme(
    primary = YACutColors.Accent,
    onPrimary = Color.Black,
    secondary = YACutColors.HudTitle,
    onSecondary = Color.Black,
    background = Color.Black,
    onBackground = Color.White,
    surface = YACutColors.PanelBackground,
    onSurface = Color.White,
    surfaceVariant = YACutColors.CardBackground,
    onSurfaceVariant = Color(0xFFB4BCC8),
    error = YACutColors.LatencyRed,
    onError = Color.Black,
)

@Composable
fun YACutPreviewTheme(content: @Composable () -> Unit) {
    MaterialTheme(
        colorScheme = YACutDarkColorScheme,
        content = content,
    )
}
