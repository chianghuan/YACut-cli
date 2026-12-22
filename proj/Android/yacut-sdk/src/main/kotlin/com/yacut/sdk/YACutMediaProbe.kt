// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

package com.yacut.sdk

import android.graphics.BitmapFactory
import java.io.File
import java.util.Locale

/**
 * Media metadata probe & SDK capability queries (mirrors iOS `YACutMediaProbe` + `YACutExportConfig.availablePresets`).
 */
object YACutMediaProbe {
    private val imageExtensions = setOf(
        "jpg", "jpeg", "png", "heic", "heif", "webp", "bmp", "tif", "tiff", "gif",
    )

    /** Engine core version string (e.g. "0.1.0"). */
    val sdkVersion: String
        get() = YACutNative.nativeSdkVersion()

    /**
     * Probes video, audio, or still-image metadata without building a playback graph.
     * Falls back to Android `BitmapFactory` for platform-native still images (e.g. HEIC/WebP).
     */
    @Throws(YACutException::class)
    fun probe(path: String): YACutMediaInfo {
        if (path.isBlank()) {
            throw YACutException(YACutErrorCode.INVALID_ARGUMENT, "Media file path is empty")
        }
        val ext = File(path).extension.lowercase(Locale.ROOT)
        if (ext in imageExtensions) {
            probeImageViaBitmapFactory(path, ext)?.let { return it }
        }
        return try {
            YACutNative.nativeProbeMedia(path)
        } catch (ex: YACutException) {
            probeImageViaBitmapFactory(path, ext) ?: throw ex
        }
    }

    /** Returns all built-in delivery export presets from the C++ SSOT table. */
    fun exportPresets(): List<YACutExportPresetInfo> =
        YACutNative.nativeListExportPresets().toList()

    private fun probeImageViaBitmapFactory(path: String, ext: String): YACutMediaInfo? {
        val file = File(path)
        if (!file.isFile) {
            return null
        }
        val opts = BitmapFactory.Options().apply { inJustDecodeBounds = true }
        BitmapFactory.decodeFile(path, opts)
        if (opts.outWidth <= 0 || opts.outHeight <= 0) {
            return null
        }
        val fmt = ext.ifEmpty { "image" }
        return YACutMediaInfo(
            kind = YACutMediaKind.IMAGE,
            containerFormat = fmt,
            fileSizeBytes = file.length(),
            bitrateBps = 0L,
            durationMs = 0.0,
            width = opts.outWidth,
            height = opts.outHeight,
            fpsNum = 0,
            fpsDen = 1,
            hasVideo = true,
            hasAudio = false,
            hasSubtitles = false,
            videoCodec = fmt,
            audioCodec = "",
            audioSampleRate = 0,
            audioChannels = 0,
            isHdr = false,
            rotationCw = 0,
        )
    }
}
