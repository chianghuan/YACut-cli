// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

package com.yacut.sdk

import android.graphics.Bitmap
import android.os.Build
import java.io.ByteArrayOutputStream
import java.nio.ByteBuffer
import java.nio.ByteOrder

/**
 * Control plane 3: timeline frame grabber & contact sheet generator
 * (lifetime-bound to its owning [YACutEditor]).
 * Mirrors iOS `YACutGrabber` and C++ `yacut::editor::YACutGrabber`.
 */
class YACutGrabber internal constructor(private val editor: YACutEditor) {

    val isActive: Boolean
        get() {
            val h = editor.handle.get()
            return h != 0L && YACutNative.nativeGrabberIsActive(h)
        }

    val isBatchRunning: Boolean
        get() {
            val h = editor.handle.get()
            return h != 0L && YACutNative.nativeGrabberIsBatchRunning(h)
        }

    /**
     * Synchronously grabs a composited frame at [ptsMs] and encodes it into PNG, JPEG, BMP, or WebP bytes.
     */
    @Throws(YACutException::class)
    fun grabFrame(
        ptsMs: Double,
        format: YACutGrabFormat = YACutGrabFormat.PNG,
        quality: Int = 90,
        maxWidth: Int = 0,
        maxHeight: Int = 0,
    ): YACutGrabResult {
        val raw = YACutNative.nativeGrabberGrabBgra(
            handle = editor.requireHandle(),
            ptsMs = ptsMs.coerceAtLeast(0.0),
            width = maxWidth.coerceAtLeast(0),
            height = maxHeight.coerceAtLeast(0),
            fillMode = YACutFillMode.ASPECT_FIT.nativeValue,
            alignEven = false,
            keyframeOnly = false,
        )
        val clampedQuality = quality.coerceIn(1, 100)
        val encodedBytes = when (format) {
            YACutGrabFormat.BMP -> encodeBgraAsBmp(raw.bgraBytes, raw.width, raw.height, raw.stride)
            YACutGrabFormat.PNG,
            YACutGrabFormat.JPEG,
            YACutGrabFormat.WEBP,
            -> encodeBgraViaBitmap(raw, format, clampedQuality)
        }
        return YACutGrabResult(
            width = raw.width,
            height = raw.height,
            ptsMs = raw.expectedMs,
            actualPtsMs = raw.actualMs,
            bytes = encodedBytes,
        )
    }

    /** Synchronously grabs a composited frame and saves it atomically to [outputPath]. */
    @Throws(YACutException::class)
    fun saveFrame(
        ptsMs: Double,
        outputPath: String,
        format: YACutGrabFormat = YACutGrabFormat.PNG,
        quality: Int = 90,
        options: YACutGrabOptions = YACutGrabOptions(),
    ) {
        if (outputPath.isBlank()) {
            throw YACutException(YACutErrorCode.INVALID_ARGUMENT, "Output path is empty")
        }
        YACutNative.nativeGrabberSaveFrame(
            handle = editor.requireHandle(),
            ptsMs = ptsMs.coerceAtLeast(0.0),
            outputPath = outputPath,
            format = format.nativeValue,
            quality = quality.coerceIn(1, 100),
            width = options.width.coerceAtLeast(0),
            height = options.height.coerceAtLeast(0),
            fillMode = options.fillMode.nativeValue,
            alignEven = options.alignEven,
            keyframeOnly = options.keyframeOnly,
        )
    }

    /** Generates an N x M timeline contact sheet image with optional timecode labels. */
    @Throws(YACutException::class)
    fun saveContactSheet(
        outputPath: String,
        columns: Int = 4,
        rows: Int = 4,
        cellWidth: Int = 320,
        drawTimecode: Boolean = true,
    ) {
        if (outputPath.isBlank()) {
            throw YACutException(YACutErrorCode.INVALID_ARGUMENT, "Output path is empty")
        }
        YACutNative.nativeGrabberSaveContactSheet(
            handle = editor.requireHandle(),
            outputPath = outputPath,
            columns = columns.coerceAtLeast(1),
            rows = rows.coerceAtLeast(1),
            cellWidth = cellWidth.coerceAtLeast(64),
            drawTimecode = drawTimecode,
        )
    }

    @Throws(YACutException::class)
    fun cancelBatch() {
        YACutNative.nativeGrabberCancelBatch(editor.requireHandle())
    }

    @Throws(YACutException::class)
    fun waitBatch() {
        YACutNative.nativeGrabberWaitBatch(editor.requireHandle())
    }

    private fun encodeBgraViaBitmap(
        raw: YACutNative.RawBgraFrame,
        format: YACutGrabFormat,
        quality: Int,
    ): ByteArray {
        val w = raw.width
        val h = raw.height
        if (w <= 0 || h <= 0 || raw.bgraBytes.isEmpty()) {
            throw YACutException(YACutErrorCode.RENDER_FAILED, "Grabbed frame buffer is empty")
        }
        val argbPixels = IntArray(w * h)
        val src = raw.bgraBytes
        val stride = raw.stride
        for (y in 0 until h) {
            val rowBase = y * stride
            val dstBase = y * w
            for (x in 0 until w) {
                val p = rowBase + x * 4
                val b = src[p].toInt() and 0xFF
                val g = src[p + 1].toInt() and 0xFF
                val r = src[p + 2].toInt() and 0xFF
                val a = src[p + 3].toInt() and 0xFF
                argbPixels[dstBase + x] = (a shl 24) or (r shl 16) or (g shl 8) or b
            }
        }
        val bitmap = Bitmap.createBitmap(argbPixels, w, h, Bitmap.Config.ARGB_8888)
        try {
            val out = ByteArrayOutputStream()
            val compressFormat = when (format) {
                YACutGrabFormat.PNG -> Bitmap.CompressFormat.PNG
                YACutGrabFormat.JPEG -> Bitmap.CompressFormat.JPEG
                YACutGrabFormat.WEBP -> {
                    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                        Bitmap.CompressFormat.WEBP_LOSSY
                    } else {
                        @Suppress("DEPRECATION")
                        Bitmap.CompressFormat.WEBP
                    }
                }
                YACutGrabFormat.BMP -> Bitmap.CompressFormat.PNG
            }
            if (!bitmap.compress(compressFormat, quality, out)) {
                throw YACutException(YACutErrorCode.ENCODE_FAILED, "Failed to encode grabbed frame")
            }
            return out.toByteArray()
        } finally {
            bitmap.recycle()
        }
    }

    private fun encodeBgraAsBmp(bgra: ByteArray, width: Int, height: Int, stride: Int): ByteArray {
        val rowBytes = width * 4
        val pixelDataSize = rowBytes * height
        val fileSize = 54 + pixelDataSize
        val buf = ByteBuffer.allocate(fileSize).order(ByteOrder.LITTLE_ENDIAN)
        buf.put('B'.code.toByte())
        buf.put('M'.code.toByte())
        buf.putInt(fileSize)
        buf.putInt(0)
        buf.putInt(54)
        buf.putInt(40)
        buf.putInt(width)
        buf.putInt(-height) // top-down DIB
        buf.putShort(1)
        buf.putShort(32)
        buf.putInt(0)
        buf.putInt(pixelDataSize)
        buf.putInt(2835)
        buf.putInt(2835)
        buf.putInt(0)
        buf.putInt(0)
        for (y in 0 until height) {
            buf.put(bgra, y * stride, rowBytes)
        }
        return buf.array()
    }
}
