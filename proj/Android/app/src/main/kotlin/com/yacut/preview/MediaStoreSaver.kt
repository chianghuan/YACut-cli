// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

package com.yacut.preview

import android.content.ContentValues
import android.content.Context
import android.content.Intent
import android.media.MediaScannerConnection
import android.net.Uri
import android.os.Build
import android.os.Environment
import android.provider.MediaStore
import android.provider.OpenableColumns
import android.webkit.MimeTypeMap
import androidx.core.content.FileProvider
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import java.io.File
import java.io.FileInputStream
import java.io.FileOutputStream
import java.util.UUID

data class StagedImportFile(
    val path: String,
    val displayTitle: String,
)

data class GallerySaveResult(
    val success: Boolean,
    val message: String,
)

/**
 * 负责 Android 平台相册/文件导入暂存、MediaStore 导出自动入相册（`Movies/YACut/`）以及系统分享。
 */
object MediaStoreSaver {
    /**
     * 将系统相册或文件选择器返回的 `content://` URI 拷贝到 App 私有缓存目录，
     * 返回可供 C++ `YACutMediaProbe` / `YACutEditor` 直接打开的本地文件路径。
     */
    suspend fun stageContentUri(
        context: Context,
        uri: Uri,
        fallbackTitle: String,
    ): StagedImportFile = withContext(Dispatchers.IO) {
        val resolver = context.contentResolver
        var originalName: String? = null
        resolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)?.use { cursor ->
            if (cursor.moveToFirst()) {
                val idx = cursor.getColumnIndex(OpenableColumns.DISPLAY_NAME)
                if (idx >= 0) {
                    originalName = cursor.getString(idx)
                }
            }
        }

        val mimeType = resolver.getType(uri)
        val extFromName = originalName
            ?.substringAfterLast('.', missingDelimiterValue = "")
            ?.lowercase()
            ?.takeIf { it.isNotBlank() && it.length <= 8 }
        val extFromMime = mimeType
            ?.let { MimeTypeMap.getSingleton().getExtensionFromMimeType(it) }
            ?.lowercase()
        val ext = when {
            extFromName != null -> extFromName
            extFromMime != null -> extFromMime
            mimeType?.startsWith("image/") == true -> "jpg"
            mimeType?.startsWith("audio/") == true -> "m4a"
            mimeType?.contains("json") == true -> "json"
            else -> "mp4"
        }

        val importsDir = File(context.cacheDir, "yacut_imports").apply { mkdirs() }
        val destFile = File(importsDir, "${UUID.randomUUID()}.$ext")
        val inputStream = resolver.openInputStream(uri)
            ?: throw IllegalStateException("无法打开所选文件的输入流")
        inputStream.use { input ->
            FileOutputStream(destFile).use { output ->
                input.copyTo(output, bufferSize = 64 * 1024)
            }
        }

        val title = originalName
            ?.substringBeforeLast('.')
            ?.takeIf { it.isNotBlank() }
            ?: fallbackTitle
        StagedImportFile(path = destFile.absolutePath, displayTitle = title)
    }

    /**
     * 将导出的视频文件（`.mp4` / `.mov`）自动写入系统相册 `Movies/YACut/`。
     * Android 10+（API 29+）使用 `MediaStore.Video.Media` + `IS_PENDING`，无需额外存储权限弹窗；
     * API 26–28 写入公共 `Movies/YACut` 目录并触发媒体扫描。
     */
    suspend fun saveVideoToGallery(context: Context, videoFile: File): GallerySaveResult =
        withContext(Dispatchers.IO) {
            if (!videoFile.isFile) {
                return@withContext GallerySaveResult(false, "导出文件不存在")
            }

            val ext = videoFile.extension.lowercase()
            val mimeType = when (ext) {
                "mov" -> "video/quicktime"
                else -> "video/mp4"
            }

            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                val resolver = context.contentResolver
                val values = ContentValues().apply {
                    put(MediaStore.Video.Media.DISPLAY_NAME, videoFile.name)
                    put(MediaStore.Video.Media.MIME_TYPE, mimeType)
                    put(MediaStore.Video.Media.RELATIVE_PATH, "${Environment.DIRECTORY_MOVIES}/YACut")
                    put(MediaStore.Video.Media.IS_PENDING, 1)
                }

                val collection = MediaStore.Video.Media.getContentUri(MediaStore.VOLUME_EXTERNAL_PRIMARY)
                val itemUri = resolver.insert(collection, values)
                    ?: return@withContext GallerySaveResult(false, "无法创建系统相册媒体条目")

                try {
                    val outStream = resolver.openOutputStream(itemUri)
                        ?: throw IllegalStateException("无法打开相册输出流")
                    outStream.use { out ->
                        FileInputStream(videoFile).use { input ->
                            input.copyTo(out, bufferSize = 64 * 1024)
                        }
                    }

                    val completedValues = ContentValues().apply {
                        put(MediaStore.Video.Media.IS_PENDING, 0)
                    }
                    resolver.update(itemUri, completedValues, null, null)
                    GallerySaveResult(true, "已自动保存到系统相册 (Movies/YACut)")
                } catch (e: Exception) {
                    runCatching { resolver.delete(itemUri, null, null) }
                    GallerySaveResult(false, "保存到相册失败：${e.localizedMessage ?: "未知错误"}")
                }
            } else {
                try {
                    @Suppress("DEPRECATION")
                    val moviesDir = File(
                        Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_MOVIES),
                        "YACut",
                    ).apply { mkdirs() }
                    val target = File(moviesDir, videoFile.name)
                    videoFile.copyTo(target, overwrite = true)
                    MediaScannerConnection.scanFile(
                        context,
                        arrayOf(target.absolutePath),
                        arrayOf(mimeType),
                        null,
                    )
                    GallerySaveResult(true, "已自动保存到系统相册 (Movies/YACut)")
                } catch (e: Exception) {
                    GallerySaveResult(
                        false,
                        "保存到相册失败（可在系统设置开启存储权限或点击下方分享）：${e.localizedMessage ?: "未知错误"}",
                    )
                }
            }
        }

    /**
     * 通过 `FileProvider` 拉起系统分享面板，支持分享 `.mp4` / `.m4a` 或另存为。
     */
    fun shareExportedFile(context: Context, file: File) {
        if (!file.isFile) return
        val authority = "${context.packageName}.fileprovider"
        val contentUri = FileProvider.getUriForFile(context, authority, file)
        val mimeType = when (file.extension.lowercase()) {
            "m4a" -> "audio/mp4"
            "mov" -> "video/quicktime"
            else -> "video/mp4"
        }
        val intent = Intent(Intent.ACTION_SEND).apply {
            type = mimeType
            putExtra(Intent.EXTRA_STREAM, contentUri)
            addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
        }
        val chooser = Intent.createChooser(intent, "分享导出文件").apply {
            addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
        }
        context.startActivity(chooser)
    }
}
