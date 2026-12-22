// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

import SwiftUI
import UIKit

struct ExportSheet: View {
    @ObservedObject var viewModel: PreviewViewModel
    @State private var selectedPresetId: String = "web_compat_h264"
    @State private var showShareSheet: Bool = false

    @Environment(\.presentationMode) private var presentationMode

    private var selectedPreset: ExportPresetOption {
        viewModel.exportPresets.first(where: { $0.id == selectedPresetId }) ?? viewModel.exportPresets[0]
    }

    var body: some View {
        NavigationView {
            Form {
                Section(header: Text("交付预设（Preset）")) {
                    ForEach(viewModel.exportPresets) { preset in
                        Button(action: {
                            if !viewModel.isExporting {
                                selectedPresetId = preset.id
                            }
                        }) {
                            HStack {
                                VStack(alignment: .leading, spacing: 3) {
                                    Text(preset.title)
                                        .font(.subheadline.weight(.semibold))
                                        .foregroundColor(.primary)
                                    Text(preset.detail)
                                        .font(.caption)
                                        .foregroundColor(.secondary)
                                }
                                Spacer()
                                if selectedPresetId == preset.id {
                                    Image(systemName: "checkmark.circle.fill")
                                        .foregroundColor(.blue)
                                }
                            }
                            .padding(.vertical, 2)
                        }
                    }
                }

                Section(header: Text("导出状态")) {
                    if viewModel.isExporting {
                        VStack(alignment: .leading, spacing: 8) {
                            HStack {
                                Text(viewModel.isExportResuming ? "正在从断点无损续导…" : "正在后台硬编导出…")
                                    .font(.subheadline)
                                Spacer()
                                Text("\(Int((viewModel.exportProgress * 100).rounded()))%")
                                    .font(.system(.subheadline, design: .monospaced).bold())
                            }
                            ProgressView(value: viewModel.exportProgress)
                            if let note = viewModel.exportStatusNote {
                                Text(note)
                                    .font(.caption)
                                    .foregroundColor(.secondary)
                            }
                        }
                        .padding(.vertical, 4)

                        Button(role: .destructive, action: { viewModel.cancelExport() }) {
                            Text("取消导出")
                                .frame(maxWidth: .infinity, alignment: .center)
                        }
                    } else if viewModel.isExportPausedForResume {
                        VStack(alignment: .leading, spacing: 8) {
                            HStack {
                                Label("导出已暂停（断点已保存）", systemImage: "pause.circle.fill")
                                    .font(.subheadline.weight(.semibold))
                                    .foregroundColor(.blue)
                                Spacer()
                                Text("\(Int((viewModel.exportProgress * 100).rounded()))%")
                                    .font(.system(.subheadline, design: .monospaced).bold())
                            }
                            ProgressView(value: viewModel.exportProgress)
                            if let note = viewModel.exportStatusNote {
                                Text(note)
                                    .font(.caption)
                                    .foregroundColor(.secondary)
                            }
                        }
                        .padding(.vertical, 4)

                        Button(action: { viewModel.resumeExportFromCheckpointIfNeeded() }) {
                            Label("立即从断点续导", systemImage: "play.fill")
                                .frame(maxWidth: .infinity, alignment: .center)
                        }

                        Button(role: .destructive, action: { viewModel.cancelExport() }) {
                            Text("放弃断点并清理缓存")
                                .frame(maxWidth: .infinity, alignment: .center)
                        }
                    } else {
                        Button(action: { viewModel.startExport(preset: selectedPreset) }) {
                            HStack {
                                Spacer()
                                Image(systemName: "film")
                                Text("开始后台导出")
                                    .fontWeight(.semibold)
                                Spacer()
                            }
                        }

                        if let outputURL = viewModel.exportOutputURL {
                            VStack(alignment: .leading, spacing: 8) {
                                if viewModel.isSavingToPhotos {
                                    HStack(spacing: 8) {
                                        ProgressView()
                                        Text("导出完成，正在自动保存到系统相册…")
                                            .font(.subheadline)
                                    }
                                } else if viewModel.exportSavedToPhotos {
                                    Label("导出完成并已自动保存到系统相册", systemImage: "checkmark.seal.fill")
                                        .font(.subheadline.weight(.semibold))
                                        .foregroundColor(.green)
                                } else {
                                    Label("导出完成：\(outputURL.lastPathComponent)", systemImage: "checkmark.seal.fill")
                                        .font(.subheadline)
                                        .foregroundColor(.green)
                                    if let msg = viewModel.exportSaveMessage {
                                        Text(msg)
                                            .font(.caption)
                                            .foregroundColor(.secondary)
                                    }
                                }

                                if !viewModel.exportSavedToPhotos && !viewModel.isSavingToPhotos &&
                                   (outputURL.pathExtension.lowercased() == "mp4" || outputURL.pathExtension.lowercased() == "mov") {
                                    Button(action: { viewModel.saveVideoToPhotoLibrary(outputURL) }) {
                                        Label("重试保存到系统相册", systemImage: "square.and.arrow.down")
                                    }
                                }

                                Button(action: { showShareSheet = true }) {
                                    Label("更多分享 / 存到“文件”", systemImage: "square.and.arrow.up")
                                        .font(.subheadline)
                                }
                            }
                            .padding(.vertical, 4)
                        }

                        if let err = viewModel.exportError {
                            Label(err, systemImage: "exclamationmark.triangle.fill")
                                .font(.caption)
                                .foregroundColor(.orange)
                        }
                    }
                }
            }
            .navigationTitle("导出视频")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .navigationBarTrailing) {
                    Button("完成") {
                        presentationMode.wrappedValue.dismiss()
                    }
                }
            }
        }
        .navigationViewStyle(StackNavigationViewStyle())
        .sheet(isPresented: $showShareSheet) {
            if let url = viewModel.exportOutputURL {
                ActivityShareSheet(items: [url])
            }
        }
    }
}

// MARK: - iOS 15 兼容系统分享面板（UIActivityViewController）
struct ActivityShareSheet: UIViewControllerRepresentable {
    let items: [Any]

    func makeUIViewController(context: Context) -> UIActivityViewController {
        UIActivityViewController(activityItems: items, applicationActivities: nil)
    }

    func updateUIViewController(_ uiViewController: UIActivityViewController, context: Context) {}
}
