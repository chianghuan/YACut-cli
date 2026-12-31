// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

import Combine
import Foundation
import Photos
import QuartzCore
import SwiftUI
#if canImport(YACut)
import YACut
#endif

struct SampleDraftItem: Identifiable, Hashable {
    let id: String
    let filename: String
    let title: String
    let subtitle: String
    let tags: [String]
    let path: String
}

struct ExportPresetOption: Identifiable, Hashable {
    let id: String
    let title: String
    let detail: String
    let fileExtension: String
}

final class PreviewViewModel: ObservableObject {
    @Published var snapshot: PreviewSnapshot = PreviewSnapshot()
    @Published var currentTitle: String = "YACut Preview"
    @Published var currentPath: String = ""
    @Published var isLoading: Bool = false
    @Published var errorMessage: String? = nil
    @Published var warnings: [String] = []
    @Published var showMetricsHUD: Bool = false
    @Published var isScrubbing: Bool = false
    @Published var scrubFraction: Double = 0.0

    @Published var isExporting: Bool = false
    @Published var isExportResuming: Bool = false
    @Published var isExportPausedForResume: Bool = false
    @Published var exportStatusNote: String? = nil
    @Published var exportProgress: Double = 0.0
    @Published var exportOutputURL: URL? = nil
    @Published var exportError: String? = nil
    @Published var isSavingToPhotos: Bool = false
    @Published var exportSavedToPhotos: Bool = false
    @Published var exportSaveMessage: String? = nil

    let sampleDrafts: [SampleDraftItem]
    let exportPresets: [ExportPresetOption] = [
        ExportPresetOption(id: "web_compat_h264", title: "H.264 通用兼容 (MP4)", detail: "BT.709 SDR · 8-bit · 最高兼容性", fileExtension: "mp4"),
        ExportPresetOption(id: "youtube_1080p_sdr", title: "1080p SDR 标准交付", detail: "H.264 · -14 LUFS 响度归一", fileExtension: "mp4"),
        ExportPresetOption(id: "tiktok_1080p_vertical", title: "1080p 竖屏短视频", detail: "H.264 · 移动端社交平台优化", fileExtension: "mp4"),
        ExportPresetOption(id: "mobile_hdr_hlg", title: "移动端 HDR HLG (HEVC)", detail: "HEVC 10-bit · BT.2020 HLG", fileExtension: "mp4"),
        ExportPresetOption(id: "audio_podcast_m4a", title: "纯音频播客 (M4A)", detail: "AAC · -16 LUFS", fileExtension: "m4a"),
    ]

    private let engine = PreviewEngine()
    private var pollTimer: AnyCancellable?
    private var hasAttachedLayer: Bool = false
    private var pendingAutoLoad: Bool = true
    private let engineQueue = DispatchQueue(label: "com.yacut.preview.engine", qos: .userInitiated)

    init() {
        self.sampleDrafts = PreviewViewModel.discoverBundledDrafts()
        engine.onRuntimeStatusChanged = { [weak self] in
            self?.refreshSnapshotAsync()
        }
        engine.onExportCheckpointPaused = { [weak self] progress, _ in
            guard let self = self else { return }
            self.isExporting = false
            self.isExportResuming = false
            self.isExportPausedForResume = true
            self.exportProgress = progress
            self.exportError = nil
            self.exportStatusNote = "导出已在后台安全暂停并保存断点，回到前台将自动无损续导"
        }
        startPolling()
    }

    deinit {
        pollTimer?.cancel()
        engine.shutdown()
    }

    func attachMetalLayer(_ layer: CAMetalLayer, widthPx: UInt32, heightPx: UInt32) {
        engine.attach(metalLayer: layer, drawableWidth: widthPx, drawableHeight: heightPx)
        hasAttachedLayer = true
        if pendingAutoLoad {
            pendingAutoLoad = false
            // 延后到下一 RunLoop 周期触发，避免在 SwiftUI 布局更新阶段修改 @Published 触发警告。
            DispatchQueue.main.async { [weak self] in
                guard let self = self else { return }
                if let preferred = self.sampleDrafts.first(where: { $0.filename.hasPrefix("26-") }) ?? self.sampleDrafts.first {
                    self.loadSampleDraft(preferred, autoPlay: true)
                }
            }
        }
    }

    func updateDrawableSize(widthPx: UInt32, heightPx: UInt32) {
        engine.updateDrawableSize(width: widthPx, height: heightPx)
    }

    func loadSampleDraft(_ item: SampleDraftItem, autoPlay: Bool = true) {
        loadFile(atPath: item.path, displayTitle: item.title, autoPlay: autoPlay)
    }

    func loadFile(atPath path: String, displayTitle: String, autoPlay: Bool = true) {
        guard hasAttachedLayer else { return }
        DispatchQueue.main.async {
            self.isLoading = true
            self.errorMessage = nil
            self.warnings = []
            self.currentTitle = displayTitle
            self.currentPath = path
        }

        engineQueue.async { [weak self] in
            guard let self = self else { return }
            let result = self.engine.loadFile(atPath: path, autoPlay: autoPlay)
            let snap = self.engine.snapshot()

            DispatchQueue.main.async {
                self.isLoading = false
                self.errorMessage = result.errorMessage
                self.warnings = result.warnings
                self.snapshot = snap
                self.scrubFraction = snap.progress
                if result.errorMessage == nil && self.engine.hasPendingExportCheckpoint() {
                    self.resumeExportFromCheckpointIfNeeded()
                } else {
                    self.isExportPausedForResume = false
                    self.isExportResuming = false
                    self.exportStatusNote = nil
                }
            }
        }
    }

    func beginImporting() {
        DispatchQueue.main.async {
            self.isLoading = true
            self.errorMessage = nil
        }
    }

    func failImporting(_ message: String) {
        DispatchQueue.main.async {
            self.isLoading = false
            self.errorMessage = message
        }
    }

    func importLocalMedia(from sourceURL: URL, suggestedTitle: String? = nil) {
        DispatchQueue.main.async {
            self.isLoading = true
            self.errorMessage = nil
        }

        engineQueue.async { [weak self] in
            guard let self = self else { return }
            let accessed = sourceURL.startAccessingSecurityScopedResource()
            defer {
                if accessed {
                    sourceURL.stopAccessingSecurityScopedResource()
                }
            }

            let importsDir = FileManager.default.temporaryDirectory.appendingPathComponent("YACutImports", isDirectory: true)
            do {
                try FileManager.default.createDirectory(at: importsDir, withIntermediateDirectories: true)
                let ext = sourceURL.pathExtension.isEmpty ? "mp4" : sourceURL.pathExtension.lowercased()
                let safeName = "\(UUID().uuidString).\(ext)"
                let destURL = importsDir.appendingPathComponent(safeName)
                if FileManager.default.fileExists(atPath: destURL.path) {
                    try FileManager.default.removeItem(at: destURL)
                }
                try FileManager.default.copyItem(at: sourceURL, to: destURL)
                let title = suggestedTitle ?? sourceURL.deletingPathExtension().lastPathComponent
                DispatchQueue.main.async {
                    self.loadFile(atPath: destURL.path, displayTitle: title, autoPlay: true)
                }
            } catch {
                DispatchQueue.main.async {
                    self.isLoading = false
                    self.errorMessage = "导入素材失败：\(error.localizedDescription)"
                }
            }
        }
    }

    func togglePlayPause() {
        engine.togglePlayPause()
        refreshSnapshotNow()
    }

    func stopAndRewind() {
        engine.stopAndRewind()
        refreshSnapshotNow()
    }

    func stepBy(ms: Double) {
        engine.step(byMs: ms)
        refreshSnapshotNow()
    }

    func beginScrub(fraction: Double) {
        isScrubbing = true
        scrubFraction = min(max(fraction, 0.0), 1.0)
        engine.beginScrub(fraction: scrubFraction)
    }

    func scrub(to fraction: Double) {
        scrubFraction = min(max(fraction, 0.0), 1.0)
        engine.scrub(toFraction: scrubFraction)
    }

    func endScrub(at fraction: Double) {
        let clamped = min(max(fraction, 0.0), 1.0)
        scrubFraction = clamped
        engine.endScrub(atFraction: clamped)
        isScrubbing = false
        refreshSnapshotAsync()
    }

    func toggleLoop() {
        let next = !snapshot.isLooping
        engine.setLoopEnabled(next)
        refreshSnapshotAsync()
    }

    func toggleMute() {
        let next = !snapshot.isMuted
        engine.setMuted(next)
        refreshSnapshotAsync()
    }

    func setVolume(_ value: Float) {
        engine.setVolume(value)
        refreshSnapshotAsync()
    }

    func setBackgrounded(_ backgrounded: Bool) {
        if backgrounded {
            handleDidEnterBackground()
        } else {
            handleWillEnterForeground()
        }
    }

    func handleDidEnterBackground() {
        engine.handleDidEnterBackground()
        refreshSnapshotAsync()
    }

    func handleDidReceiveMemoryWarning() {
        engine.handleDidReceiveMemoryWarning()
        refreshSnapshotAsync()
    }

    func handleWillEnterForeground() {
        let hasCheckpoint = engine.handleWillEnterForeground()
        refreshSnapshotAsync()
        if hasCheckpoint {
            DispatchQueue.main.async { [weak self] in
                self?.resumeExportFromCheckpointIfNeeded()
            }
        }
    }

    func currentDraftJson() -> String {
        engine.currentDraftJson()
    }

    func currentPlanDump() -> String {
        engine.currentPlanDump()
    }

    func startExport(preset: ExportPresetOption) {
        guard !isExporting else { return }
        let exportsDir = FileManager.default.temporaryDirectory.appendingPathComponent("YACutExports", isDirectory: true)
        try? FileManager.default.createDirectory(at: exportsDir, withIntermediateDirectories: true)

        let timestamp = Int(Date().timeIntervalSince1970)
        let outURL = exportsDir.appendingPathComponent("yacut_\(preset.id)_\(timestamp).\(preset.fileExtension)")

        isExporting = true
        isExportResuming = false
        isExportPausedForResume = false
        exportStatusNote = nil
        exportProgress = 0.0
        exportOutputURL = nil
        exportError = nil
        isSavingToPhotos = false
        exportSavedToPhotos = false
        exportSaveMessage = nil

        let started = engine.startExport(
            toPath: outURL.path,
            presetName: preset.id,
            progress: { [weak self] progress in
                self?.exportProgress = progress
            },
            completion: { [weak self] outcome in
                self?.handleExportOutcome(outcome)
            }
        )

        if !started {
            isExporting = false
            exportError = "当前未加载可导出的草稿"
        }
    }

    func resumeExportFromCheckpointIfNeeded() {
        guard !isExporting, engine.hasPendingExportCheckpoint() else { return }
        let info = engine.pendingExportCheckpointInfo()

        isExporting = true
        isExportResuming = true
        isExportPausedForResume = false
        exportProgress = info?.progress ?? exportProgress
        exportError = nil
        exportStatusNote = "检测到未完成的后台导出断点，正在自动无损续导…"

        let started = engine.resumePendingExport(
            progress: { [weak self] progress in
                self?.exportProgress = progress
            },
            completion: { [weak self] outcome in
                self?.handleExportOutcome(outcome)
            }
        )

        if !started {
            isExporting = false
            isExportResuming = false
            exportStatusNote = nil
        }
    }

    private func handleExportOutcome(_ outcome: ExportRunOutcome) {
        self.isExporting = false
        self.isExportResuming = false
        switch outcome {
        case .completed(let outURL, _):
            self.isExportPausedForResume = false
            self.exportStatusNote = nil
            self.exportProgress = 1.0
            self.exportOutputURL = outURL
            self.exportError = nil
            let ext = outURL.pathExtension.lowercased()
            if ext == "mp4" || ext == "mov" {
                self.saveVideoToPhotoLibrary(outURL)
            } else {
                self.exportSaveMessage = "纯音频文件已导出，可点击下方分享或存到“文件”"
            }
        case .pausedAtCheckpoint(let progress, _, _):
            self.isExportPausedForResume = true
            self.exportProgress = progress
            self.exportError = nil
            self.exportStatusNote = "导出已在后台安全暂停并保存断点，回到前台将自动无损续导"
        case .cancelled:
            self.isExportPausedForResume = false
            self.exportStatusNote = nil
            self.exportError = "导出已取消"
        case .failed(let msg):
            self.isExportPausedForResume = false
            self.exportStatusNote = nil
            self.exportError = msg
        }
    }

    func saveVideoToPhotoLibrary(_ videoURL: URL) {
        isSavingToPhotos = true
        exportSavedToPhotos = false
        exportSaveMessage = nil

        PHPhotoLibrary.requestAuthorization(for: .addOnly) { [weak self] status in
            guard let self = self else { return }
            guard status == .authorized || status == .limited else {
                DispatchQueue.main.async {
                    self.isSavingToPhotos = false
                    self.exportSavedToPhotos = false
                    self.exportSaveMessage = "未获得相册写入权限，请在系统“设置”中允许访问相册（或使用下方分享保存）"
                }
                return
            }

            PHPhotoLibrary.shared().performChanges({
                PHAssetChangeRequest.creationRequestForAssetFromVideo(atFileURL: videoURL)
            }) { saved, error in
                DispatchQueue.main.async {
                    self.isSavingToPhotos = false
                    if saved {
                        self.exportSavedToPhotos = true
                        self.exportSaveMessage = "已自动保存到系统相册"
                    } else {
                        self.exportSavedToPhotos = false
                        self.exportSaveMessage = "保存到相册失败：\(error?.localizedDescription ?? "未知错误")"
                    }
                }
            }
        }
    }

    func cancelExport() {
        engine.cancelExport()
        isExportPausedForResume = false
        isExportResuming = false
        exportStatusNote = nil
    }

    private func startPolling() {
        pollTimer = Timer.publish(every: 1.0 / 30.0, on: .main, in: .common)
            .autoconnect()
            .sink { [weak self] _ in
                self?.refreshSnapshotNow()
            }
    }

    private func refreshSnapshotAsync() {
        DispatchQueue.main.async { [weak self] in
            self?.refreshSnapshotNow()
        }
    }

    private func refreshSnapshotNow() {
        let snap = engine.snapshot()
        self.snapshot = snap
        if !isScrubbing {
            self.scrubFraction = snap.progress
        }
    }

    private static func discoverBundledDrafts() -> [SampleDraftItem] {
        guard let root = Bundle.main.resourceURL?.appendingPathComponent("SampleData/drafts") else {
            return []
        }
        guard let files = try? FileManager.default.contentsOfDirectory(atPath: root.path) else {
            return []
        }

        let metadata: [String: (String, String, [String])] = [
            "31-preview-bundled-effects-showcase-720p.json": ("官方随包 16 特效全景展示", "7 转场 + 6 滤镜 + 3 Lua/Skia 生成器", ["推荐", "随包", "全特效"]),
            "30-preview-generator-lua-vector-multi-outlet-720p.json": ("Lua/Skia 矢量 + 霓虹箭头 + 多输出蒙版", "3-Pass 霓虹 Bloom、柱状图与圆形画中画", ["推荐", "Skia", "Lua"]),
            "29-preview-skia-mask-plaintext-yafx-720p.json": ("Skia 矢量 + 跨轨遮罩 + 明文 YAFX", "Track Matte 镂空、SVG/Lottie 与实时 Shader", ["推荐", "遮罩", "Skia"]),
            "26-preview-text-yafx-and-subtitle-720p.json": ("综合特效 + 富文本 + 字幕", "Post-ODT 字幕叠层与多通道 .yafx 特效", ["字幕", "YAFX"]),
            "25-preview-subtitle-burnin-720p.json": ("字幕渲染与 Post-ODT 叠层", "多轨道字幕、描边阴影与实时合成", ["字幕", "Post-ODT"]),
            "28-preview-subtitle-spans-720p.json": ("富文本卡拉OK字幕", "局部样式 Span 与逐字高亮字幕", ["字幕", "富文本"]),
            "23-preview-text-rich-spans-720p.json": ("多样式富文本排版", "HarfBuzz 塑形、混排字号与背景底框", ["文字", "排版"]),
            "24-preview-text-layered-pip-720p.json": ("文字图层 + 画中画", "多层视频与标题文字叠加", ["文字", "PiP"]),
            "27-preview-rtl-arabic-bidi-720p.json": ("阿拉伯语 RTL 双向文本", "Unicode BiDi 与连字塑形验证", ["RTL", "BiDi"]),
            "17-preview-yafx-burn-wipe-720p.json": ("YAFX 火焰擦除转场", "自定义 Metal 着色器转场", ["YAFX", "转场"]),
            "18-preview-yafx-lua-burn-wipe-720p.json": ("Lua 驱动 YAFX 动态转场", "脚本参数曲线驱动 GPU 着色器", ["Lua", "YAFX"]),
            "19-preview-yafx-multipass-glow-720p.json": ("多通道辉光特效", "Multi-Pass Bloom / Glow 管线", ["Multi-Pass", "Metal"]),
            "20-preview-yafx-clip-effect-720p.json": ("片段级 YAFX 滤镜", "单片段风格化滤镜与参数动画", ["滤镜", "动画"]),
            "21-preview-blend-stretch-loudness-720p.json": ("混合模式 + 变速变调 + 响度", "GPU Blend、WSOLA 变速与音频处理", ["混合", "音频"]),
            "14-preview-phase-b-transform-rotation-720p.json": ("关键帧位移与旋转动画", "Ease 贝塞尔曲线驱动空间变换", ["关键帧", "变换"]),
            "15-preview-phase-b-crop-opacity-720p.json": ("裁剪与透明度动画", "Crop 蒙版与淡入淡出合成", ["裁剪", "透明度"]),
            "16-preview-phase-b-audio-ducking-720p.json": ("多轨音频闪避 (Ducking)", "人声与 BGM 音量关键帧混音", ["音频", "混音"]),
            "12-preview-image-overlay-720p.json": ("静态贴纸图片叠加", "ImageIO 解码与 Alpha 合成", ["图片", "Alpha"]),
            "13-preview-renderplan-overlap-720p.json": ("多轨时间重叠合成", "RenderPlan 拓扑调度与层序", ["多轨", "合成"]),
            "10-preview-video-embedded-audio-720p.json": ("音画同步基础播放", "VideoToolbox 硬解 + AudioUnit", ["基础", "音画同步"]),
            "09-preview-reverse-edit-720p.json": ("倒放与剪辑拼接", "GOP 逆序帧缓存与多片段衔接", ["倒放", "剪辑"]),
        ]

        let sortedFiles = files.filter { $0.hasSuffix(".json") }.sorted()
        var items: [SampleDraftItem] = sortedFiles.map { file in
            let fullPath = root.appendingPathComponent(file).path
            if let meta = metadata[file] {
                return SampleDraftItem(id: file, filename: file, title: meta.0, subtitle: meta.1, tags: meta.2, path: fullPath)
            }
            return SampleDraftItem(
                id: file,
                filename: file,
                title: file.replacingOccurrences(of: ".json", with: ""),
                subtitle: "内置测试草稿",
                tags: ["草稿"],
                path: fullPath
            )
        }

        // 把最新推荐草稿 31 / 30 / 29 放到前列方便直接点选。
        for prefix in ["29-", "30-", "31-"] {
            if let idx = items.firstIndex(where: { $0.filename.hasPrefix(prefix) }) {
                let featured = items.remove(at: idx)
                items.insert(featured, at: 0)
            }
        }
        return items
    }
}
