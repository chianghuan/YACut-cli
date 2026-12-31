// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

package com.yacut.preview

import android.content.Context
import android.content.res.AssetManager
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import java.io.File
import java.io.FileOutputStream

data class SampleDraftItem(
    val id: String,
    val filename: String,
    val title: String,
    val subtitle: String,
    val tags: List<String>,
    val path: String,
)

/**
 * 负责将打包在 APK `assets/sample_data/` 中的 720p 示例草稿、素材、字体与 `.yafx` 特效包
 * 解压至 `context.filesDir/sample_data/`，以便 C++ `YACutEditor` 直接读取真实文件路径。
 */
object SampleDataManager {
    private const val ASSET_ROOT = "sample_data"
    private const val STAMP_FILENAME = ".yacut_sample_data_stamp"

    private data class DraftMeta(
        val title: String,
        val subtitle: String,
        val tags: List<String>,
    )

    private val draftMetadata: Map<String, DraftMeta> = mapOf(
        "31-preview-bundled-effects-showcase-720p.json" to DraftMeta(
            "官方随包 16 特效全景展示",
            "7 转场 + 6 滤镜 + 3 Lua/Skia 生成器",
            listOf("推荐", "随包", "全特效"),
        ),
        "30-preview-generator-lua-vector-multi-outlet-720p.json" to DraftMeta(
            "Lua/Skia 矢量 + 霓虹箭头 + 多输出蒙版",
            "3-Pass 霓虹 Bloom、柱状图与圆形画中画",
            listOf("推荐", "Skia", "Lua"),
        ),
        "29-preview-skia-mask-plaintext-yafx-720p.json" to DraftMeta(
            "Skia 矢量 + 跨轨遮罩 + 明文 YAFX",
            "Track Matte 镂空、SVG/Lottie 与实时 Shader",
            listOf("推荐", "遮罩", "Skia"),
        ),
        "26-preview-text-yafx-and-subtitle-720p.json" to DraftMeta(
            "综合特效 + 富文本 + 字幕",
            "Post-ODT 字幕叠层与多通道 .yafx 特效",
            listOf("字幕", "YAFX"),
        ),
        "25-preview-subtitle-burnin-720p.json" to DraftMeta(
            "字幕渲染与 Post-ODT 叠层",
            "多轨道字幕、描边阴影与实时合成",
            listOf("字幕", "Post-ODT"),
        ),
        "28-preview-subtitle-spans-720p.json" to DraftMeta(
            "富文本卡拉OK字幕",
            "局部样式 Span 与逐字高亮字幕",
            listOf("字幕", "富文本"),
        ),
        "23-preview-text-rich-spans-720p.json" to DraftMeta(
            "多样式富文本排版",
            "HarfBuzz 塑形、混排字号与背景底框",
            listOf("文字", "排版"),
        ),
        "24-preview-text-layered-pip-720p.json" to DraftMeta(
            "文字图层 + 画中画",
            "多层视频与标题文字叠加",
            listOf("文字", "PiP"),
        ),
        "27-preview-rtl-arabic-bidi-720p.json" to DraftMeta(
            "阿拉伯语 RTL 双向文本",
            "Unicode BiDi 与连字塑形验证",
            listOf("RTL", "BiDi"),
        ),
        "17-preview-yafx-burn-wipe-720p.json" to DraftMeta(
            "YAFX 火焰擦除转场",
            "自定义 Vulkan 着色器转场",
            listOf("YAFX", "转场"),
        ),
        "18-preview-yafx-lua-burn-wipe-720p.json" to DraftMeta(
            "Lua 驱动 YAFX 动态转场",
            "脚本参数曲线驱动 GPU 着色器",
            listOf("Lua", "YAFX"),
        ),
        "19-preview-yafx-multipass-glow-720p.json" to DraftMeta(
            "多通道辉光特效",
            "Multi-Pass Bloom / Glow 管线",
            listOf("Multi-Pass", "Vulkan"),
        ),
        "20-preview-yafx-clip-effect-720p.json" to DraftMeta(
            "片段级 YAFX 滤镜",
            "单片段风格化滤镜与参数动画",
            listOf("滤镜", "动画"),
        ),
        "21-preview-blend-stretch-loudness-720p.json" to DraftMeta(
            "混合模式 + 变速变调 + 响度",
            "GPU Blend、WSOLA 变速与音频处理",
            listOf("混合", "音频"),
        ),
        "14-preview-phase-b-transform-rotation-720p.json" to DraftMeta(
            "关键帧位移与旋转动画",
            "Ease 贝塞尔曲线驱动空间变换",
            listOf("关键帧", "变换"),
        ),
        "15-preview-phase-b-crop-opacity-720p.json" to DraftMeta(
            "裁剪与透明度动画",
            "Crop 蒙版与淡入淡出合成",
            listOf("裁剪", "透明度"),
        ),
        "16-preview-phase-b-audio-ducking-720p.json" to DraftMeta(
            "多轨音频闪避 (Ducking)",
            "人声与 BGM 音量关键帧混音",
            listOf("音频", "混音"),
        ),
        "12-preview-image-overlay-720p.json" to DraftMeta(
            "静态贴纸图片叠加",
            "静态图解码与 Alpha 合成",
            listOf("图片", "Alpha"),
        ),
        "13-preview-renderplan-overlap-720p.json" to DraftMeta(
            "多轨时间重叠合成",
            "RenderPlan 拓扑调度与层序",
            listOf("多轨", "合成"),
        ),
        "10-preview-video-embedded-audio-720p.json" to DraftMeta(
            "音画同步基础播放",
            "MediaCodec 硬解 + AAudio",
            listOf("基础", "音画同步"),
        ),
        "09-preview-reverse-edit-720p.json" to DraftMeta(
            "倒放与剪辑拼接",
            "GOP 逆序帧缓存与多片段衔接",
            listOf("倒放", "剪辑"),
        ),
    )

    suspend fun ensureExtractedAndDiscover(context: Context): List<SampleDraftItem> =
        withContext(Dispatchers.IO) {
            val destRoot = File(context.filesDir, ASSET_ROOT)
            val expectedStamp = computeExpectedStamp(context)
            val stampFile = File(destRoot, STAMP_FILENAME)
            val existingStamp = runCatching {
                if (stampFile.isFile) stampFile.readText().trim() else ""
            }.getOrDefault("")

            val draftsDir = File(destRoot, "drafts")
            val needsExtract = existingStamp != expectedStamp ||
                !draftsDir.isDirectory ||
                (draftsDir.list()?.isEmpty() != false)

            if (needsExtract) {
                if (destRoot.exists()) {
                    destRoot.deleteRecursively()
                }
                destRoot.mkdirs()
                copyAssetTree(context.assets, ASSET_ROOT, destRoot)
                stampFile.writeText(expectedStamp)
            }

            val bundledFontsDir = File(destRoot, "bundled_fonts")
            if (bundledFontsDir.isDirectory) {
                runCatching {
                    android.system.Os.setenv("YACUT_FONTS_DIR", bundledFontsDir.absolutePath, true)
                }
            }

            discoverExtractedDrafts(draftsDir)
        }

    private fun computeExpectedStamp(context: Context): String {
        val assetStamp = runCatching {
            context.assets.open("$ASSET_ROOT/manifest.stamp").bufferedReader().use { it.readText().trim() }
        }.getOrDefault("")
        val pkgVersion = runCatching {
            val info = context.packageManager.getPackageInfo(context.packageName, 0)
            "${info.versionName}_${info.lastUpdateTime}"
        }.getOrDefault("dev")
        return "$pkgVersion|$assetStamp"
    }

    private fun copyAssetTree(assets: AssetManager, assetPath: String, target: File) {
        val children = assets.list(assetPath)
        if (children == null || children.isEmpty()) {
            target.parentFile?.mkdirs()
            assets.open(assetPath).use { input ->
                FileOutputStream(target).use { output ->
                    input.copyTo(output, bufferSize = 32 * 1024)
                }
            }
            return
        }

        if (!target.exists()) {
            target.mkdirs()
        }
        for (child in children) {
            val childAssetPath = "$assetPath/$child"
            val childTarget = File(target, child)
            copyAssetTree(assets, childAssetPath, childTarget)
        }
    }

    private fun discoverExtractedDrafts(draftsDir: File): List<SampleDraftItem> {
        val files = draftsDir.listFiles()
            ?.filter { it.isFile && it.name.endsWith(".json", ignoreCase = true) }
            ?.sortedBy { it.name }
            ?: return emptyList()

        val items = files.map { file ->
            val meta = draftMetadata[file.name]
            if (meta != null) {
                SampleDraftItem(
                    id = file.name,
                    filename = file.name,
                    title = meta.title,
                    subtitle = meta.subtitle,
                    tags = meta.tags,
                    path = file.absolutePath,
                )
            } else {
                SampleDraftItem(
                    id = file.name,
                    filename = file.name,
                    title = file.name.removeSuffix(".json"),
                    subtitle = "内置测试草稿",
                    tags = listOf("草稿"),
                    path = file.absolutePath,
                )
            }
        }.toMutableList()

        // 把最新推荐草稿 31 / 30 / 29 放到前列方便直接点选。
        for (prefix in listOf("29-", "30-", "31-")) {
            val featuredIdx = items.indexOfFirst { it.filename.startsWith(prefix) }
            if (featuredIdx > 0) {
                val featured = items.removeAt(featuredIdx)
                items.add(0, featured)
            }
        }
        return items
    }
}
