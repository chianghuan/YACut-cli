// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

import SwiftUI
#if canImport(YACut)
import YACut
#endif

private enum ActivePreviewSheet: String, Identifiable {
    case draftPicker
    case export
    case photoPicker
    case filePicker

    var id: String { rawValue }
}

struct ContentView: View {
    @ObservedObject var viewModel: PreviewViewModel
    @State private var activeSheet: ActivePreviewSheet? = nil
    @State private var showVolumeSlider = false

    private var accentColor: Color { Color(red: 0.16, green: 0.68, blue: 1.0) }
    private var panelBackground: Color { Color(red: 0.08, green: 0.09, blue: 0.11) }
    private var cardBackground: Color { Color(red: 0.13, green: 0.14, blue: 0.17) }

    var body: some View {
        ZStack {
            Color.black.ignoresSafeArea()

            VStack(spacing: 0) {
                topBar

                ZStack(alignment: .topLeading) {
                    MetalCanvasView(viewModel: viewModel)
                        .frame(maxWidth: .infinity, maxHeight: .infinity)
                        .background(Color.black)

                    // 顶部状态徽章 + 可折叠性能 HUD
                    VStack(alignment: .leading, spacing: 8) {
                        statusBadgeRow
                        if viewModel.showMetricsHUD {
                            MetricsOverlayView(
                                metrics: viewModel.snapshot.metrics,
                                presentedFrames: viewModel.snapshot.presentedFrames,
                                lastSeekUs: viewModel.snapshot.lastSeekUs
                            )
                        }
                    }
                    .padding(.horizontal, 12)
                    .padding(.top, 10)

                    // 加载中或错误提示浮层
                    if viewModel.isLoading {
                        VStack(spacing: 10) {
                            ProgressView()
                                .progressViewStyle(CircularProgressViewStyle(tint: .white))
                                .scaleEffect(1.2)
                            Text("正在加载并预热首帧…")
                                .font(.caption)
                                .foregroundColor(.white.opacity(0.9))
                        }
                        .padding(.horizontal, 20)
                        .padding(.vertical, 14)
                        .background(Color.black.opacity(0.72))
                        .cornerRadius(12)
                        .frame(maxWidth: .infinity, maxHeight: .infinity)
                    } else if let error = viewModel.errorMessage {
                        VStack(spacing: 10) {
                            Image(systemName: "exclamationmark.triangle.fill")
                                .font(.title2)
                                .foregroundColor(.orange)
                            Text(error)
                                .font(.subheadline)
                                .foregroundColor(.white)
                                .multilineTextAlignment(.center)
                            Button("切换草稿") {
                                activeSheet = .draftPicker
                            }
                            .font(.caption.bold())
                            .padding(.horizontal, 14)
                            .padding(.vertical, 7)
                            .background(accentColor)
                            .foregroundColor(.black)
                            .cornerRadius(8)
                        }
                        .padding(18)
                        .background(Color.black.opacity(0.84))
                        .cornerRadius(14)
                        .padding(24)
                        .frame(maxWidth: .infinity, maxHeight: .infinity)
                    }
                }

                controlDeck
            }
        }
        .sheet(item: $activeSheet) { sheet in
            switch sheet {
            case .draftPicker:
                DraftPickerSheet(
                    viewModel: viewModel,
                    onPickPhoto: {
                        activeSheet = nil
                        DispatchQueue.main.asyncAfter(deadline: .now() + 0.35) {
                            activeSheet = .photoPicker
                        }
                    },
                    onPickFile: {
                        activeSheet = nil
                        DispatchQueue.main.asyncAfter(deadline: .now() + 0.35) {
                            activeSheet = .filePicker
                        }
                    }
                )
            case .export:
                ExportSheet(viewModel: viewModel)
            case .photoPicker:
                PhotoLibraryPicker(
                    onStartLoading: { viewModel.beginImporting() },
                    onPickedURL: { url, title in
                        viewModel.importLocalMedia(from: url, suggestedTitle: title)
                    },
                    onError: { msg in
                        viewModel.failImporting(msg)
                    }
                )
            case .filePicker:
                DocumentFilePicker { url in
                    viewModel.importLocalMedia(from: url)
                }
            }
        }
    }

    // MARK: - 顶部工具栏
    private var topBar: some View {
        HStack(spacing: 10) {
            Button(action: { activeSheet = .draftPicker }) {
                HStack(spacing: 6) {
                    Image(systemName: "film.stack")
                        .font(.system(size: 14, weight: .semibold))
                        .foregroundColor(accentColor)
                    Text(viewModel.currentTitle)
                        .font(.system(size: 14, weight: .semibold))
                        .foregroundColor(.white)
                        .lineLimit(1)
                    Image(systemName: "chevron.down")
                        .font(.system(size: 11, weight: .semibold))
                        .foregroundColor(.white.opacity(0.6))
                }
                .padding(.horizontal, 10)
                .padding(.vertical, 7)
                .background(cardBackground)
                .cornerRadius(8)
            }

            Spacer(minLength: 4)

            // 导入菜单（相册 / 文件）
            Menu {
                Button(action: { activeSheet = .photoPicker }) {
                    Label("从相册导入视频 / 图片", systemImage: "photo.on.rectangle")
                }
                Button(action: { activeSheet = .filePicker }) {
                    Label("从文件导入草稿 / 媒体", systemImage: "folder")
                }
            } label: {
                Image(systemName: "plus.circle.fill")
                    .font(.system(size: 20))
                    .foregroundColor(.white.opacity(0.9))
            }

            // 缩放模式切换
            Button(action: { viewModel.toggleFillMode() }) {
                Image(systemName: viewModel.isAspectFill ? "arrow.down.right.and.arrow.up.left" : "arrow.up.left.and.arrow.down.right")
                    .font(.system(size: 15, weight: .semibold))
                    .foregroundColor(viewModel.isAspectFill ? accentColor : .white.opacity(0.85))
                    .frame(width: 32, height: 32)
                    .background(cardBackground)
                    .cornerRadius(8)
            }

            // 性能 HUD 开关
            Button(action: { withAnimation(.easeInOut(duration: 0.2)) { viewModel.showMetricsHUD.toggle() } }) {
                Image(systemName: "gauge")
                    .font(.system(size: 15, weight: .semibold))
                    .foregroundColor(viewModel.showMetricsHUD ? accentColor : .white.opacity(0.85))
                    .frame(width: 32, height: 32)
                    .background(cardBackground)
                    .cornerRadius(8)
            }

            // 导出 MP4
            Button(action: { activeSheet = .export }) {
                HStack(spacing: 4) {
                    Image(systemName: "square.and.arrow.up")
                        .font(.system(size: 12, weight: .bold))
                    Text("导出")
                        .font(.system(size: 13, weight: .bold))
                }
                .padding(.horizontal, 10)
                .padding(.vertical, 7)
                .background(accentColor)
                .foregroundColor(.black)
                .cornerRadius(8)
            }
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 8)
        .background(panelBackground)
    }

    // MARK: - 画布左上角实时状态徽章
    private var statusBadgeRow: some View {
        HStack(spacing: 6) {
            Circle()
                .fill(viewModel.snapshot.isPlaying ? Color.green : Color.orange)
                .frame(width: 7, height: 7)

            Text(viewModel.snapshot.backendSummary)
                .font(.system(size: 11, weight: .semibold, design: .monospaced))
                .foregroundColor(.white.opacity(0.92))

            if viewModel.snapshot.canvasWidth > 0 && viewModel.snapshot.canvasHeight > 0 {
                Text("· \(String(viewModel.snapshot.canvasWidth))×\(String(viewModel.snapshot.canvasHeight)) @\(String(viewModel.snapshot.fps))fps")
                    .font(.system(size: 11, weight: .medium, design: .monospaced))
                    .foregroundColor(.white.opacity(0.68))
            }
        }
        .padding(.horizontal, 9)
        .padding(.vertical, 5)
        .background(Color.black.opacity(0.58))
        .cornerRadius(6)
    }

    // MARK: - 底部时间线与播控面板
    private var controlDeck: some View {
        VStack(spacing: 10) {
            // 时间码 + 时长 + Seek 耗时
            HStack {
                Text(viewModel.snapshot.formattedTimecode)
                    .font(.system(size: 13, weight: .bold, design: .monospaced))
                    .foregroundColor(accentColor)

                Text("/ \(formatMillis(viewModel.snapshot.durationMs))")
                    .font(.system(size: 12, weight: .medium, design: .monospaced))
                    .foregroundColor(.white.opacity(0.55))

                Spacer()

                if viewModel.snapshot.lastSeekUs >= 0 {
                    Text(String(format: "Seek %.1f ms", Double(viewModel.snapshot.lastSeekUs) / 1000.0))
                        .font(.system(size: 11, weight: .medium, design: .monospaced))
                        .foregroundColor(.white.opacity(0.65))
                }
            }

            // 高精度拖拽 Scrub 时间条
            ScrubBar(
                fraction: viewModel.scrubFraction,
                accentColor: accentColor,
                onBegin: { viewModel.beginScrub(fraction: $0) },
                onChange: { viewModel.scrub(to: $0) },
                onEnd: { viewModel.endScrub(at: $0) }
            )
            .frame(height: 28)

            // 可展开音量条
            if showVolumeSlider {
                HStack(spacing: 10) {
                    Image(systemName: "speaker.fill")
                        .font(.caption)
                        .foregroundColor(.white.opacity(0.65))
                    Slider(
                        value: Binding(
                            get: { Double(viewModel.snapshot.volume) },
                            set: { viewModel.setVolume(Float($0)) }
                        ),
                        in: 0.0...1.5
                    )
                    .accentColor(accentColor)
                    Text("\(Int((viewModel.snapshot.volume * 100).rounded()))%")
                        .font(.system(size: 11, design: .monospaced))
                        .foregroundColor(.white.opacity(0.75))
                        .frame(width: 38, alignment: .trailing)
                }
                .padding(.horizontal, 4)
                .transition(.opacity)
            }

            // 主播控按钮行
            HStack(spacing: 0) {
                Button(action: { viewModel.toggleLoop() }) {
                    VStack(spacing: 3) {
                        Image(systemName: "repeat")
                            .font(.system(size: 17, weight: .semibold))
                        Text("循环")
                            .font(.system(size: 10))
                    }
                    .foregroundColor(viewModel.snapshot.isLooping ? accentColor : .white.opacity(0.55))
                    .frame(maxWidth: .infinity)
                }

                Button(action: { viewModel.stopAndRewind() }) {
                    Image(systemName: "backward.end.fill")
                        .font(.system(size: 19))
                        .foregroundColor(.white.opacity(0.9))
                        .frame(maxWidth: .infinity)
                }

                Button(action: { viewModel.stepBy(ms: -1000) }) {
                    VStack(spacing: 2) {
                        Image(systemName: "gobackward")
                            .font(.system(size: 18, weight: .semibold))
                        Text("-1s")
                            .font(.system(size: 9, weight: .semibold, design: .monospaced))
                    }
                    .foregroundColor(.white.opacity(0.9))
                    .frame(maxWidth: .infinity)
                }

                Button(action: { viewModel.togglePlayPause() }) {
                    ZStack {
                        Circle()
                            .fill(accentColor)
                            .frame(width: 50, height: 50)
                        Image(systemName: viewModel.snapshot.isPlaying ? "pause.fill" : "play.fill")
                            .font(.system(size: 21, weight: .bold))
                            .foregroundColor(.black)
                            .offset(x: viewModel.snapshot.isPlaying ? 0 : 1.5)
                    }
                }
                .frame(maxWidth: .infinity)

                Button(action: { viewModel.stepBy(ms: 1000) }) {
                    VStack(spacing: 2) {
                        Image(systemName: "goforward")
                            .font(.system(size: 18, weight: .semibold))
                        Text("+1s")
                            .font(.system(size: 9, weight: .semibold, design: .monospaced))
                    }
                    .foregroundColor(.white.opacity(0.9))
                    .frame(maxWidth: .infinity)
                }

                Button(action: { viewModel.toggleMute() }) {
                    Image(systemName: viewModel.snapshot.isMuted ? "speaker.slash.fill" : "speaker.wave.2.fill")
                        .font(.system(size: 18))
                        .foregroundColor(viewModel.snapshot.isMuted ? .orange : .white.opacity(0.9))
                        .frame(maxWidth: .infinity)
                }

                Button(action: { withAnimation { showVolumeSlider.toggle() } }) {
                    VStack(spacing: 3) {
                        Image(systemName: "slider.horizontal.3")
                            .font(.system(size: 17, weight: .semibold))
                        Text("音量")
                            .font(.system(size: 10))
                    }
                    .foregroundColor(showVolumeSlider ? accentColor : .white.opacity(0.55))
                    .frame(maxWidth: .infinity)
                }
            }
            .padding(.top, 2)
        }
        .padding(.horizontal, 14)
        .padding(.top, 10)
        .padding(.bottom, 12)
        .background(panelBackground)
    }

    private func formatMillis(_ ms: Double) -> String {
        let total = max(0, Int(ms.rounded()))
        let minutes = (total / 60000) % 60
        let seconds = (total / 1000) % 60
        let rem = total % 1000
        return String(format: "%02d:%02d.%03d", minutes, seconds, rem)
    }
}

private struct ScrubBar: View {
    let fraction: Double
    let accentColor: Color
    let onBegin: (Double) -> Void
    let onChange: (Double) -> Void
    let onEnd: (Double) -> Void

    @State private var dragging = false

    var body: some View {
        GeometryReader { geo in
            let width = max(1.0, geo.size.width)
            let clamped = min(max(fraction, 0.0), 1.0)
            let fillWidth = width * CGFloat(clamped)

            ZStack(alignment: .leading) {
                Capsule()
                    .fill(Color.white.opacity(0.18))
                    .frame(height: dragging ? 7 : 5)

                Capsule()
                    .fill(accentColor)
                    .frame(width: fillWidth, height: dragging ? 7 : 5)

                Circle()
                    .fill(Color.white)
                    .frame(width: dragging ? 18 : 14, height: dragging ? 18 : 14)
                    .shadow(color: .black.opacity(0.5), radius: 3)
                    .offset(x: min(max(fillWidth - (dragging ? 9 : 7), 0), width - (dragging ? 18 : 14)))
            }
            .frame(maxHeight: .infinity)
            .contentShape(Rectangle())
            .gesture(
                DragGesture(minimumDistance: 0)
                    .onChanged { value in
                        let frac = min(max(Double(value.location.x / width), 0.0), 1.0)
                        if !dragging {
                            dragging = true
                            onBegin(frac)
                        } else {
                            onChange(frac)
                        }
                    }
                    .onEnded { value in
                        let frac = min(max(Double(value.location.x / width), 0.0), 1.0)
                        dragging = false
                        onEnd(frac)
                    }
            )
        }
    }
}
