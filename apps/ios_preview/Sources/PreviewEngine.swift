// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

import Foundation
import QuartzCore
import UIKit
#if canImport(YACut)
import YACut
#endif

/// App 层预览状态快照（由 App 层 PreviewEngine 组合 YACutEditor / YACutPlayer 状态生成）。
struct PreviewSnapshot {
    var playheadMs: Double = 0
    var durationMs: Double = 0
    var progress: Double = 0
    var isPlaying: Bool = false
    var isLooping: Bool = true
    var isMuted: Bool = false
    var volume: Float = 1.0
    var canvasWidth: Int = 0
    var canvasHeight: Int = 0
    var fps: Int = 30
    var presentedFrames: UInt64 = 0
    var lastSeekUs: Int64 = -1
    var usingMetal: Bool = false
    var hdrEdrActive: Bool = false
    var edrHeadroom: Float = 1.0
    var backendSummary: String = "待加载"
    var formattedTimecode: String = "00:00.000"
    var metrics: [YACutStageMetric] = []
}

/// 导出终态/暂停态结果，用于驱动 ExportSheet 与后台续导。
enum ExportRunOutcome {
    case completed(outputURL: URL, presetId: String)
    case pausedAtCheckpoint(progress: Double, presetId: String, outputURL: URL)
    case cancelled
    case failed(String)
}

/// 持久化到 Caches/YACutResume 的导出断点元数据。
private struct PersistedExportCheckpoint: Codable {
    let draftPath: String
    let draftJSON: String?
    let presetId: String
    let outputPath: String
    let checkpointJSON: String
    let progress: Double
}

/// App 层预览引擎编排器：
/// 基于 YACut.framework 提供的标准 SDK 接口（YACutEditor / YACutPlayer / YACutExporter / YACutGrabber / YACutMediaProbe）
/// 封装草稿加载、媒体自动封包、Scrub 手势策略、后台克隆导出、断点续导与生命周期管理。
final class PreviewEngine {
    private let lock = NSLock()
    private weak var metalLayer: CAMetalLayer?
    private var drawableWidth: UInt32 = 1
    private var drawableHeight: UInt32 = 1

    private var editor: YACutEditor?
    private var currentDraftPath: String = ""
    private var currentDraftJSON: String = ""
    private var backgrounded: Bool = false
    private var suspended: Bool = false
    private var loopEnabled: Bool = true
    private var muted: Bool = false
    private var volume: Float = 1.0

    // Scrub 业务状态（App 层策略：拖动前若在播放则松手自动恢复）
    private var isScrubbing: Bool = false
    private var scrubWasPlaying: Bool = false
    private var scrubPreviewMs: Double = 0
    private var lastSeekUs: Int64 = -1

    // 后台导出会话（基于 editor.cloneEditor() 独立导出，不阻塞前台预览）
    private var exportEditor: YACutEditor?
    private var isExportingFlag: Bool = false
    private var isCheckpointingFlag: Bool = false
    private var activeExportPresetId: String = ""
    private var activeExportOutputPath: String = ""
    private var activeExportDraftPath: String = ""
    private var activeExportDraftJSON: String = ""
    private var activeExportProgress: Double = 0.0
    private var backgroundTaskID: UIBackgroundTaskIdentifier = .invalid
    private let exportQueue = DispatchQueue(label: "com.yacut.preview.export", qos: .userInitiated)
    private let checkpointQueue = DispatchQueue(label: "com.yacut.preview.checkpoint", qos: .userInitiated)

    // 回调：运行时事件 / 断点状态变更通知给 ViewModel
    var onRuntimeStatusChanged: (() -> Void)?
    var onExportCheckpointPaused: ((Double, String) -> Void)?

    deinit {
        shutdown()
    }

    func attach(metalLayer: CAMetalLayer, drawableWidth: UInt32, drawableHeight: UInt32) {
        let w = max(1, drawableWidth)
        let h = max(1, drawableHeight)
        lock.lock()
        self.metalLayer = metalLayer
        self.drawableWidth = w
        self.drawableHeight = h
        let ed = self.editor
        lock.unlock()
        ed?.updateDrawableWidth(w, height: h)
    }

    func updateDrawableSize(width: UInt32, height: UInt32) {
        let w = max(1, width)
        let h = max(1, height)
        lock.lock()
        self.drawableWidth = w
        self.drawableHeight = h
        let ed = self.editor
        lock.unlock()
        ed?.updateDrawableWidth(w, height: h)
    }

    /// 加载草稿 JSON 或本地音视频/图片文件（自动使用 YACutMediaProbe 探测并封装为 v2 草稿）。
    func loadFile(atPath path: String, autoPlay: Bool) -> (errorMessage: String?, warnings: [String]) {
        guard !path.isEmpty else {
            return ("文件路径为空", [])
        }

        // 若正在进行其他导出先取消；仅当切到不同草稿时才清理磁盘断点，
        // 保留同草稿的持久化断点以便冷启动重新加载后自动无损续导。
        cancelActiveExportOnly()
        if let persisted = Self.loadPersistedCheckpoint(),
           !persisted.draftPath.isEmpty && persisted.draftPath != path {
            clearPersistedCheckpoint(discardFiles: true)
        }

        let url = URL(fileURLWithPath: path)
        let resourceRoot = url.deletingLastPathComponent().path
        let draftJSON: String
        do {
            draftJSON = try prepareDraftJSON(for: url)
        } catch {
            return ("无法解析草稿或媒体文件：\(error.localizedDescription)", [])
        }

        // 若磁盘草稿内容已变化，主动清理过期断点，避免误向用户展示失效续导入口。
        if let persisted = Self.loadPersistedCheckpoint() {
            let pathMismatch = persisted.draftPath.isEmpty || persisted.draftPath != path
            let jsonMismatch = (persisted.draftJSON != nil && persisted.draftJSON != draftJSON)
            if pathMismatch || jsonMismatch {
                clearPersistedCheckpoint(discardFiles: true)
            }
        }

        lock.lock()
        let layer = self.metalLayer
        let drawW = self.drawableWidth
        let drawH = self.drawableHeight
        let isBg = self.backgrounded
        let wantLoop = self.loopEnabled
        let wantMute = self.muted
        let wantVol = self.volume
        let oldEditor = self.editor
        self.editor = nil
        self.currentDraftPath = ""
        self.currentDraftJSON = ""
        self.suspended = false
        self.isScrubbing = false
        self.scrubWasPlaying = false
        self.lastSeekUs = -1
        lock.unlock()

        try? oldEditor?.releaseResources()

        guard let targetLayer = layer else {
            return ("Metal 渲染画布尚未挂载", [])
        }

        let editorCfg = YACutEditorConfig()
        editorCfg.resourceRoot = resourceRoot.isEmpty ? "." : resourceRoot
        editorCfg.fpsNum = 30
        editorCfg.fpsDen = 1
        editorCfg.preferGPU = true
        editorCfg.enableMetrics = true

        let newEditor: YACutEditor
        do {
            newEditor = try YACutEditor(config: editorCfg)
        } catch {
            return ("创建 YACutEditor 失败：\(error.localizedDescription)", [])
        }

        do {
            try newEditor.loadDraftJSON(draftJSON)
        } catch {
            return ("草稿加载失败：\(error.localizedDescription)", [])
        }

        let warnings = newEditor.warnings
        if newEditor.durationMs <= 0 {
            return ("草稿没有可播放的内容", warnings)
        }

        let playerCfg = YACutPlayerConfig()
        playerCfg.fillMode = .aspectFit
        playerCfg.enableAudio = true
        playerCfg.allowSilentAudioFallback = true
        playerCfg.enableHDREDR = true

        newEditor.setBackgrounded(isBg)
        newEditor.setRuntimeEventHandler { [weak self] event in
            self?.handleRuntimeEvent(event)
        }
        do {
            try newEditor.attachPlayer(
                with: targetLayer,
                drawableWidth: drawW,
                drawableHeight: drawH,
                config: playerCfg
            )
        } catch {
            return ("绑定渲染画布或打开解码器失败：\(error.localizedDescription)", warnings)
        }

        let player = newEditor.player
        try? player.setLoopEnabled(wantLoop)
        try? player.setMuted(wantMute)
        try? player.setVolume(wantVol)

        // 同步预呈首帧，消除起播黑屏。
        try? player.seek(toMs: 0)

        if autoPlay && !isBg {
            do {
                try player.play()
            } catch {
                try? newEditor.releaseResources()
                return ("启动播放失败：\(error.localizedDescription)", warnings)
            }
        }

        lock.lock()
        self.editor = newEditor
        self.currentDraftPath = path
        self.currentDraftJSON = draftJSON
        self.suspended = false
        lock.unlock()

        return (nil, warnings)
    }

    func togglePlayPause() {
        lock.lock()
        let ed = self.editor
        let isBg = self.backgrounded
        lock.unlock()
        guard let player = ed?.player else { return }
        if player.snapshot.state == .playing {
            try? player.pause()
        } else if !isBg {
            try? player.play()
        }
    }

    func stopAndRewind() {
        lock.lock()
        let ed = self.editor
        lock.unlock()
        guard let player = ed?.player else { return }
        try? player.stop()
        try? player.seek(toMs: 0)
    }

    func step(byMs deltaMs: Double) {
        lock.lock()
        let ed = self.editor
        lock.unlock()
        guard let ed = ed else { return }
        let player = ed.player
        let target = min(max(0, player.snapshot.playheadMs + deltaMs), ed.durationMs)
        try? player.seek(toMs: target)
    }

    func beginScrub(fraction: Double) {
        lock.lock()
        let ed = self.editor
        let clamped = min(max(fraction, 0.0), 1.0)
        let targetMs = (ed?.durationMs ?? 0) * clamped
        if !self.isScrubbing {
            self.isScrubbing = true
            self.scrubWasPlaying = (ed?.player.snapshot.state == .playing)
        }
        self.scrubPreviewMs = targetMs
        lock.unlock()

        guard let player = ed?.player else { return }
        try? player.beginScrub()
        try? player.scrub(toMs: targetMs, accuracy: .autoVelocity)
    }

    func scrub(toFraction fraction: Double) {
        lock.lock()
        let ed = self.editor
        let clamped = min(max(fraction, 0.0), 1.0)
        let targetMs = (ed?.durationMs ?? 0) * clamped
        self.scrubPreviewMs = targetMs
        lock.unlock()

        try? ed?.player.scrub(toMs: targetMs, accuracy: .autoVelocity)
    }

    func endScrub(atFraction fraction: Double) {
        lock.lock()
        let ed = self.editor
        let clamped = min(max(fraction, 0.0), 1.0)
        let targetMs = (ed?.durationMs ?? 0) * clamped
        self.isScrubbing = false
        self.scrubPreviewMs = targetMs
        let resume = self.scrubWasPlaying
        self.scrubWasPlaying = false
        lock.unlock()

        guard let player = ed?.player else { return }
        let started = CFAbsoluteTimeGetCurrent()
        try? player.endScrub(atMs: targetMs, hasFinalPosition: true)
        let elapsedUs = Int64((CFAbsoluteTimeGetCurrent() - started) * 1_000_000.0)
        lock.lock()
        self.lastSeekUs = elapsedUs
        lock.unlock()
        if resume {
            try? player.play()
        }
    }

    func setLoopEnabled(_ enabled: Bool) {
        lock.lock()
        self.loopEnabled = enabled
        let ed = self.editor
        lock.unlock()
        try? ed?.player.setLoopEnabled(enabled)
    }

    func setMuted(_ muted: Bool) {
        lock.lock()
        self.muted = muted
        let ed = self.editor
        lock.unlock()
        try? ed?.player.setMuted(muted)
    }

    func setVolume(_ volume: Float) {
        let clamped = min(max(volume, 0.0), 2.0)
        lock.lock()
        self.volume = clamped
        let ed = self.editor
        lock.unlock()
        try? ed?.player.setVolume(clamped)
    }

    func setBackgrounded(_ backgrounded: Bool) {
        if backgrounded {
            handleDidEnterBackground()
        } else {
            handleWillEnterForeground()
        }
    }

    /// 退后台生命周期入口：
    /// - 预览态：阻断 Metal 提交并执行 suspend(light)（保留热解码管线便于回前台瞬时恢复）；
    /// - 导出态：向系统申请 beginBackgroundTask，在即将到期前调用 pauseAndCheckpoint()、落盘断点 JSON 并 suspend(deep)。
    func handleDidEnterBackground() {
        lock.lock()
        if self.backgrounded {
            lock.unlock()
            return
        }
        self.backgrounded = true
        let ed = self.editor
        let exporting = self.isExportingFlag
        lock.unlock()

        ed?.setBackgrounded(true)
        if ed != nil {
            try? ed?.suspend(with: .light)
            lock.lock()
            self.suspended = true
            lock.unlock()
        }

        if exporting {
            beginExportBackgroundTask()
        }
    }

    /// 内存告警生命周期入口：
    /// - 后台态：立即执行 suspend(deep)（若在导出则先 pauseAndCheckpoint 落盘再深释放）；
    /// - 前台活跃态：调用 trimMemory() 裁剪瞬态 GPU/纹理池，不打断当前播放。
    func handleDidReceiveMemoryWarning() {
        lock.lock()
        let isBg = self.backgrounded
        let ed = self.editor
        let expEd = self.exportEditor
        let exporting = self.isExportingFlag
        lock.unlock()

        if isBg {
            if exporting {
                checkpointQueue.async { [weak self] in
                    self?.pauseExportAndSuspendDeep()
                }
            } else if let ed = ed {
                try? ed.suspend(with: .deep)
                lock.lock()
                self.suspended = true
                lock.unlock()
            }
        } else {
            ed?.trimMemory()
            expEd?.trimMemory()
        }
    }

    /// 回前台生命周期入口：
    /// - 结束后台任务保活，恢复预览画布并刷新挂起前书签首帧（resumePlayback: false，避免突兀外放声音）；
    /// - 返回是否存在可自动续导的磁盘断点（由 ViewModel 触发自动续导）。
    @discardableResult
    func handleWillEnterForeground() -> Bool {
        endExportBackgroundTask()

        lock.lock()
        let wasBackgrounded = self.backgrounded
        self.backgrounded = false
        let ed = self.editor
        let layer = self.metalLayer
        let drawW = self.drawableWidth
        let drawH = self.drawableHeight
        let wasSuspended = self.suspended
        let wantLoop = self.loopEnabled
        let wantMute = self.muted
        let wantVol = self.volume
        lock.unlock()

        if !wasBackgrounded && !wasSuspended {
            return hasPendingExportCheckpoint()
        }

        ed?.setBackgrounded(false)

        if let ed = ed, let layer = layer, (wasSuspended || ed.currentTarget != .player) {
            let playerCfg = YACutPlayerConfig()
            playerCfg.fillMode = .aspectFit
            playerCfg.enableAudio = true
            playerCfg.allowSilentAudioFallback = true
            playerCfg.enableHDREDR = true

            if (try? ed.resumePlayer(
                with: layer,
                drawableWidth: drawW,
                drawableHeight: drawH,
                config: playerCfg,
                resumePlayback: false
            )) != nil {
                try? ed.player.setLoopEnabled(wantLoop)
                try? ed.player.setMuted(wantMute)
                try? ed.player.setVolume(wantVol)
                lock.lock()
                self.suspended = false
                lock.unlock()
            }
        }

        return hasPendingExportCheckpoint()
    }

    private func handleRuntimeEvent(_ event: YACutRuntimeEvent) {
        switch event.kind {
        case .surfaceLost:
            lock.lock()
            let isBg = self.backgrounded
            let ed = self.editor
            let layer = self.metalLayer
            let drawW = self.drawableWidth
            let drawH = self.drawableHeight
            lock.unlock()
            if !isBg, let ed = ed, let layer = layer {
                try? ed.replaceSurface(with: layer, drawableWidth: drawW, drawableHeight: drawH)
            }
        case .deviceLost:
            lock.lock()
            let isBg = self.backgrounded
            let ed = self.editor
            let layer = self.metalLayer
            let drawW = self.drawableWidth
            let drawH = self.drawableHeight
            lock.unlock()
            if !isBg, let ed = ed, let layer = layer {
                try? ed.resumePlayer(
                    with: layer,
                    drawableWidth: drawW,
                    drawableHeight: drawH,
                    config: nil,
                    resumePlayback: false
                )
            }
        case .audioFallbackSilent, .audioRecovered, .exportSuspended:
            break
        @unknown default:
            break
        }
        onRuntimeStatusChanged?()
    }

    private func beginExportBackgroundTask() {
        let startTask: () -> Void = { [weak self] in
            guard let self = self else { return }
            self.lock.lock()
            let shouldStart = self.isExportingFlag && self.backgrounded
            self.lock.unlock()
            guard shouldStart else {
                self.endExportBackgroundTask()
                return
            }

            self.endExportBackgroundTask()

            let taskID = UIApplication.shared.beginBackgroundTask(withName: "YACutBackgroundExport") { [weak self] in
                self?.pauseExportAndSuspendDeep()
            }

            if taskID == .invalid {
                self.checkpointQueue.async { [weak self] in
                    self?.pauseExportAndSuspendDeep()
                }
                return
            }

            self.lock.lock()
            let shouldKeep = self.isExportingFlag && self.backgrounded
            if shouldKeep {
                self.backgroundTaskID = taskID
            }
            self.lock.unlock()

            if !shouldKeep {
                UIApplication.shared.endBackgroundTask(taskID)
            }
        }

        if Thread.isMainThread {
            startTask()
        } else {
            DispatchQueue.main.async(execute: startTask)
        }
    }

    private func endExportBackgroundTask() {
        lock.lock()
        let taskID = self.backgroundTaskID
        self.backgroundTaskID = .invalid
        lock.unlock()

        guard taskID != .invalid else { return }
        if Thread.isMainThread {
            UIApplication.shared.endBackgroundTask(taskID)
        } else {
            DispatchQueue.main.async {
                UIApplication.shared.endBackgroundTask(taskID)
            }
        }
    }

    private func pauseExportAndSuspendDeep() {
        defer {
            endExportBackgroundTask()
        }

        lock.lock()
        if self.isCheckpointingFlag {
            lock.unlock()
            return
        }
        let expEd = self.exportEditor
        let previewEd = self.editor
        let exporting = self.isExportingFlag
        let draftPath = self.activeExportDraftPath
        let draftJSON = self.activeExportDraftJSON
        let presetId = self.activeExportPresetId
        let outputPath = self.activeExportOutputPath
        let progress = self.activeExportProgress
        if exporting && expEd != nil {
            self.isCheckpointingFlag = true
        }
        lock.unlock()

        if exporting, let expEd = expEd {
            if let cp = try? expEd.exporter.pauseAndCheckpoint() {
                let snap = expEd.exporter.snapshot
                let latestProgress = max(progress, min(max(snap.progress, 0.0), 1.0))
                let persisted = PersistedExportCheckpoint(
                    draftPath: draftPath,
                    draftJSON: draftJSON.isEmpty ? nil : draftJSON,
                    presetId: presetId,
                    outputPath: outputPath,
                    checkpointJSON: cp.toJSON(),
                    progress: latestProgress
                )
                Self.savePersistedCheckpoint(persisted)
                DispatchQueue.main.async { [weak self] in
                    self?.onExportCheckpointPaused?(latestProgress, presetId)
                }
            }
            try? expEd.suspend(with: .deep)
            lock.lock()
            self.isCheckpointingFlag = false
            lock.unlock()
        }

        if let previewEd = previewEd {
            try? previewEd.suspend(with: .deep)
            lock.lock()
            self.suspended = true
            lock.unlock()
        }
    }

    func snapshot() -> PreviewSnapshot {
        lock.lock()
        let ed = self.editor
        let isLoop = self.loopEnabled
        let isMuted = self.muted
        let vol = self.volume
        let scrubbing = self.isScrubbing
        let previewMs = self.scrubPreviewMs
        let seekUs = self.lastSeekUs
        lock.unlock()

        var out = PreviewSnapshot()
        out.isLooping = isLoop
        out.isMuted = isMuted
        out.volume = vol
        out.lastSeekUs = seekUs

        guard let ed = ed else {
            return out
        }

        let snap = ed.player.snapshot
        let dur = ed.durationMs
        let pos = scrubbing ? previewMs : snap.playheadMs
        out.playheadMs = pos
        out.durationMs = dur
        out.progress = dur > 0 ? min(max(pos / dur, 0.0), 1.0) : 0.0
        out.isPlaying = (snap.state == .playing)
        out.canvasWidth = Int(ed.canvasWidth)
        out.canvasHeight = Int(ed.canvasHeight)
        out.fps = ed.fpsNum > 0 ? Int(ed.fpsNum) : 30
        out.presentedFrames = ed.presentedFrames
        out.usingMetal = ed.usingMetalSurface
        out.hdrEdrActive = ed.hdrEdrActive
        out.edrHeadroom = ed.edrHeadroom
        out.formattedTimecode = Self.formatTimecode(ms: pos)
        out.metrics = ed.metricsSnapshot

        if out.usingMetal {
            if out.hdrEdrActive {
                out.backendSummary = String(format: "Metal GPU · HDR EDR (%.1fx)", out.edrHeadroom)
            } else if ed.player.silentAudioFallback {
                out.backendSummary = "Metal GPU 零回读 · 静音兜底"
            } else {
                out.backendSummary = "Metal GPU 零回读 · AudioQueue"
            }
        }
        return out
    }

    func currentDraftJson() -> String {
        lock.lock()
        let raw = self.currentDraftJSON
        lock.unlock()
        guard !raw.isEmpty, let data = raw.data(using: .utf8) else {
            return ""
        }
        if let obj = try? JSONSerialization.jsonObject(with: data),
           let pretty = try? JSONSerialization.data(withJSONObject: obj, options: [.prettyPrinted, .sortedKeys]),
           let formatted = String(data: pretty, encoding: .utf8) {
            return formatted
        }
        return raw
    }

    func currentPlanDump() -> String {
        lock.lock()
        let ed = self.editor
        lock.unlock()
        return ed?.dumpPlan() ?? ""
    }

    /// 使用 YACutEditor.cloneEditor() + YACutExporter 在后台导出，不中断前台预览。
    func startExport(
        toPath outputPath: String,
        presetName: String,
        progress: @escaping (Double) -> Void,
        completion: @escaping (ExportRunOutcome) -> Void
    ) -> Bool {
        clearPersistedCheckpoint(discardFiles: true)

        lock.lock()
        guard !self.isExportingFlag, let ed = self.editor else {
            lock.unlock()
            return false
        }
        let draftPath = self.currentDraftPath
        let draftJSON = self.currentDraftJSON
        self.isExportingFlag = true
        self.activeExportPresetId = presetName
        self.activeExportOutputPath = outputPath
        self.activeExportDraftPath = draftPath
        self.activeExportDraftJSON = draftJSON
        self.activeExportProgress = 0.0
        lock.unlock()

        let cloned: YACutEditor
        do {
            cloned = try ed.cloneEditor()
        } catch {
            lock.lock()
            self.isExportingFlag = false
            lock.unlock()
            return false
        }

        let cfg = YACutExportConfig(presetName: presetName, outputPath: outputPath)
        cfg.fpsNum = ed.fpsNum
        cfg.fpsDen = ed.fpsDen

        lock.lock()
        self.exportEditor = cloned
        lock.unlock()

        runExportWorker(
            cloned: cloned,
            config: cfg,
            checkpoint: nil,
            presetName: presetName,
            outputPath: outputPath,
            progress: progress,
            completion: completion
        )
        return true
    }

    func hasPendingExportCheckpoint() -> Bool {
        guard let persisted = Self.loadPersistedCheckpoint() else {
            return false
        }
        lock.lock()
        let currentPath = self.currentDraftPath
        let currentJSON = self.currentDraftJSON
        let exporting = self.isExportingFlag
        let hasEditor = (self.editor != nil)
        lock.unlock()
        guard hasEditor && !exporting else {
            return false
        }
        if !persisted.draftPath.isEmpty && !currentPath.isEmpty && persisted.draftPath != currentPath {
            return false
        }
        if let savedJSON = persisted.draftJSON, !currentJSON.isEmpty, savedJSON != currentJSON {
            clearPersistedCheckpoint(discardFiles: true)
            return false
        }
        guard let checkpoint = try? YACutExportCheckpoint(fromJSON: persisted.checkpointJSON),
              checkpoint.valid else {
            clearPersistedCheckpoint(discardFiles: true)
            return false
        }
        return true
    }

    func pendingExportCheckpointInfo() -> (presetId: String, progress: Double, outputPath: String)? {
        guard let persisted = Self.loadPersistedCheckpoint() else {
            return nil
        }
        return (persisted.presetId, persisted.progress, persisted.outputPath)
    }

    /// 从持久化断点自动续导（无损拼接分段并清理暂存目录）。
    func resumePendingExport(
        progress: @escaping (Double) -> Void,
        completion: @escaping (ExportRunOutcome) -> Void
    ) -> Bool {
        guard let persisted = Self.loadPersistedCheckpoint(),
              let checkpoint = try? YACutExportCheckpoint(fromJSON: persisted.checkpointJSON),
              checkpoint.valid else {
            clearPersistedCheckpoint(discardFiles: true)
            return false
        }

        lock.lock()
        guard !self.isExportingFlag, let ed = self.editor else {
            lock.unlock()
            return false
        }
        let pathMismatch = !persisted.draftPath.isEmpty && !self.currentDraftPath.isEmpty &&
            persisted.draftPath != self.currentDraftPath
        let jsonMismatch = (persisted.draftJSON != nil && !self.currentDraftJSON.isEmpty &&
            persisted.draftJSON != self.currentDraftJSON)
        if pathMismatch || jsonMismatch {
            lock.unlock()
            YACutExporter.discardCheckpoint(checkpoint)
            clearPersistedCheckpoint(discardFiles: true)
            return false
        }
        self.isExportingFlag = true
        self.activeExportPresetId = persisted.presetId
        self.activeExportOutputPath = persisted.outputPath
        self.activeExportDraftPath = persisted.draftPath
        self.activeExportDraftJSON = self.currentDraftJSON
        self.activeExportProgress = persisted.progress
        lock.unlock()

        let cloned: YACutEditor
        do {
            cloned = try ed.cloneEditor()
        } catch {
            lock.lock()
            self.isExportingFlag = false
            lock.unlock()
            return false
        }

        let cfg = YACutExportConfig(presetName: persisted.presetId, outputPath: persisted.outputPath)
        cfg.fpsNum = ed.fpsNum
        cfg.fpsDen = ed.fpsDen

        lock.lock()
        self.exportEditor = cloned
        lock.unlock()

        runExportWorker(
            cloned: cloned,
            config: cfg,
            checkpoint: checkpoint,
            presetName: persisted.presetId,
            outputPath: persisted.outputPath,
            progress: progress,
            completion: completion
        )
        return true
    }

    private func runExportWorker(
        cloned: YACutEditor,
        config cfg: YACutExportConfig,
        checkpoint: YACutExportCheckpoint?,
        presetName: String,
        outputPath: String,
        progress: @escaping (Double) -> Void,
        completion: @escaping (ExportRunOutcome) -> Void
    ) {
        exportQueue.async { [weak self] in
            guard let self = self else { return }
            let outputURL = URL(fileURLWithPath: outputPath)
            do {
                try cloned.attachExporter(with: cfg)
                let progressBridge: (YACutExportSnapshot) -> Void = { [weak self] snap in
                    let clamped = min(max(snap.progress, 0.0), 1.0)
                    self?.lock.lock()
                    self?.activeExportProgress = clamped
                    self?.lock.unlock()
                    progress(clamped)
                }
                if let checkpoint = checkpoint {
                    do {
                        try cloned.exporter.start(from: checkpoint, progressHandler: progressBridge)
                    } catch {
                        // 指纹不匹配（草稿/素材已变更）或断点文件失效时自动清理磁盘残留，防止死锁。
                        YACutExporter.discardCheckpoint(checkpoint)
                        self.clearPersistedCheckpoint(discardFiles: true)
                        throw error
                    }
                } else {
                    try cloned.exporter.start(progressHandler: progressBridge)
                }
                try cloned.exporter.wait()

                let finalSnap = cloned.exporter.snapshot
                if finalSnap.state == .paused {
                    try? cloned.suspend(with: .deep)
                    self.lock.lock()
                    self.exportEditor = nil
                    self.isExportingFlag = false
                    let checkpointing = self.isCheckpointingFlag
                    self.lock.unlock()
                    // 若由 pauseExportAndSuspendDeep() 触发，则等待其落盘断点与深挂起完成后由 defer 结束后台任务。
                    if !checkpointing {
                        self.endExportBackgroundTask()
                    }

                    let pausedProgress = min(max(finalSnap.progress, 0.0), 1.0)
                    DispatchQueue.main.async {
                        completion(.pausedAtCheckpoint(progress: pausedProgress, presetId: presetName, outputURL: outputURL))
                    }
                    return
                }

                try? cloned.detachTarget()
                Self.removePersistedCheckpointFile()

                self.lock.lock()
                self.exportEditor = nil
                self.isExportingFlag = false
                self.lock.unlock()
                self.endExportBackgroundTask()

                DispatchQueue.main.async {
                    completion(.completed(outputURL: outputURL, presetId: presetName))
                }
            } catch {
                let finalSnap = cloned.exporter.snapshot
                if finalSnap.state == .paused {
                    try? cloned.suspend(with: .deep)
                    self.lock.lock()
                    self.exportEditor = nil
                    self.isExportingFlag = false
                    let checkpointing = self.isCheckpointingFlag
                    self.lock.unlock()
                    if !checkpointing {
                        self.endExportBackgroundTask()
                    }

                    let pausedProgress = min(max(finalSnap.progress, 0.0), 1.0)
                    DispatchQueue.main.async {
                        completion(.pausedAtCheckpoint(progress: pausedProgress, presetId: presetName, outputURL: outputURL))
                    }
                    return
                }

                try? cloned.detachTarget()
                if let checkpoint = checkpoint {
                    YACutExporter.discardCheckpoint(checkpoint)
                }
                self.clearPersistedCheckpoint(discardFiles: true)

                self.lock.lock()
                self.exportEditor = nil
                self.isExportingFlag = false
                self.lock.unlock()
                self.endExportBackgroundTask()

                let outcome: ExportRunOutcome = (finalSnap.state == .cancelled)
                    ? .cancelled
                    : .failed("导出失败：\(error.localizedDescription)")
                DispatchQueue.main.async {
                    completion(outcome)
                }
            }
        }
    }

    private func cancelActiveExportOnly() {
        lock.lock()
        let expEd = self.exportEditor
        lock.unlock()
        try? expEd?.exporter.cancel()
        endExportBackgroundTask()
    }

    func cancelExport() {
        cancelActiveExportOnly()
        clearPersistedCheckpoint(discardFiles: true)
    }

    func discardPendingCheckpoint() {
        clearPersistedCheckpoint(discardFiles: true)
    }

    private func clearPersistedCheckpoint(discardFiles: Bool) {
        if discardFiles,
           let persisted = Self.loadPersistedCheckpoint(),
           let cp = try? YACutExportCheckpoint(fromJSON: persisted.checkpointJSON) {
            YACutExporter.discardCheckpoint(cp)
        }
        Self.removePersistedCheckpointFile()
    }

    private static func checkpointFileURL() -> URL {
        let base = FileManager.default.urls(for: .cachesDirectory, in: .userDomainMask).first
            ?? FileManager.default.temporaryDirectory
        return base
            .appendingPathComponent("YACutResume", isDirectory: true)
            .appendingPathComponent("pending_export_checkpoint.json")
    }

    private static func savePersistedCheckpoint(_ record: PersistedExportCheckpoint) {
        let url = checkpointFileURL()
        let dir = url.deletingLastPathComponent()
        do {
            try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
            let data = try JSONEncoder().encode(record)
            try data.write(to: url, options: .atomic)
        } catch {
            // 持久化失败不阻塞系统退后台收尾。
        }
    }

    private static func loadPersistedCheckpoint() -> PersistedExportCheckpoint? {
        let url = checkpointFileURL()
        guard let data = try? Data(contentsOf: url) else {
            return nil
        }
        return try? JSONDecoder().decode(PersistedExportCheckpoint.self, from: data)
    }

    private static func removePersistedCheckpointFile() {
        let url = checkpointFileURL()
        try? FileManager.default.removeItem(at: url)
    }

    /// 使用 YACutEditor.cloneEditor() + YACutGrabber 抓取当前播放头单帧 UIImage。
    func grabCurrentFrame() -> UIImage? {
        lock.lock()
        let ed = self.editor
        lock.unlock()
        guard let ed = ed,
              let cloned = try? ed.cloneEditor() else {
            return nil
        }
        let ptsMs = ed.player.snapshot.playheadMs
        defer { try? cloned.releaseResources() }
        guard (try? cloned.attachGrabber(with: nil)) != nil,
              let frame = try? cloned.grabber.grabFrame(atMs: ptsMs, options: nil) else {
            return nil
        }
        return frame.image
    }

    func shutdown() {
        cancelActiveExportOnly()
        lock.lock()
        let ed = self.editor
        self.editor = nil
        self.exportEditor = nil
        self.isExportingFlag = false
        self.suspended = false
        lock.unlock()
        try? ed?.releaseResources()
    }

    // MARK: - Draft Preparation (App 层通过 YACutMediaProbe 探测媒体并封装草稿)

    private func prepareDraftJSON(for url: URL) throws -> String {
        if url.pathExtension.lowercased() == "json" {
            return try String(contentsOf: url, encoding: .utf8)
        }

        let probe = try YACutMediaProbe.probeFile(atPath: url.path)
        let filename = url.lastPathComponent

        switch probe.kind {
        case .image:
            let (w, h) = Self.clampedEvenCanvas(width: probe.width, height: probe.height, maxSide: 1920)
            return try Self.encodeDraft([
                "version": 2,
                "canvas": ["width": w, "height": h],
                "assets": ["img": ["path": filename]],
                "tracks": [[
                    "id": "t1",
                    "kind": "video",
                    "clips": [[
                        "id": "c1",
                        "type": "image",
                        "asset": "img",
                        "timeline": ["start": 0, "end": 5000],
                    ]],
                ]],
            ])

        case .audio:
            let durMs = max(1, Int(probe.durationMs.rounded()))
            return try Self.encodeDraft([
                "version": 2,
                "canvas": ["width": 1280, "height": 720],
                "assets": ["a": ["path": filename]],
                "tracks": [[
                    "id": "a1",
                    "kind": "audio",
                    "clips": [[
                        "id": "c1",
                        "type": "audio",
                        "asset": "a",
                        "timeline": ["start": 0, "end": durMs],
                        "source": ["in": 0],
                    ]],
                ]],
            ])

        default:
            let w = probe.width > 0 ? Int(probe.width) : 1280
            let h = probe.height > 0 ? Int(probe.height) : 720
            let durMs = probe.durationMs > 0 ? max(1, Int(probe.durationMs.rounded())) : 10000
            return try Self.encodeDraft([
                "version": 2,
                "canvas": ["width": w, "height": h],
                "assets": ["a": ["path": filename]],
                "tracks": [[
                    "id": "t1",
                    "kind": "video",
                    "clips": [[
                        "id": "c1",
                        "type": "video",
                        "asset": "a",
                        "timeline": ["start": 0, "end": durMs],
                        "source": ["in": 0],
                    ]],
                ]],
            ])
        }
    }

    private static func clampedEvenCanvas(width: UInt32, height: UInt32, maxSide: UInt32) -> (Int, Int) {
        var w = width > 0 ? width : 1280
        var h = height > 0 ? height : 720
        let maxDim = max(w, h)
        if maxDim > maxSide {
            let scale = Double(maxSide) / Double(maxDim)
            w = max(2, UInt32(Double(w) * scale))
            h = max(2, UInt32(Double(h) * scale))
        }
        w = max(2, w & ~1)
        h = max(2, h & ~1)
        return (Int(w), Int(h))
    }

    private static func encodeDraft(_ dict: [String: Any]) throws -> String {
        let data = try JSONSerialization.data(withJSONObject: dict, options: [])
        guard let json = String(data: data, encoding: .utf8) else {
            throw NSError(domain: YACutErrorDomain, code: YACutErrorCode.internal.rawValue)
        }
        return json
    }

    private static func formatTimecode(ms: Double) -> String {
        let totalMs = max(0, Int(ms.rounded()))
        let hours = totalMs / 3_600_000
        let minutes = (totalMs / 60_000) % 60
        let seconds = (totalMs / 1_000) % 60
        let millis = totalMs % 1_000
        if hours > 0 {
            return String(format: "%02d:%02d:%02d.%03d", hours, minutes, seconds, millis)
        }
        return String(format: "%02d:%02d.%03d", minutes, seconds, millis)
    }
}
