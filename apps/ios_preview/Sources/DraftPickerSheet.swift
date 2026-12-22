// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

import PhotosUI
import SwiftUI
import UniformTypeIdentifiers

struct DraftPickerSheet: View {
    @ObservedObject var viewModel: PreviewViewModel
    let onPickPhoto: () -> Void
    let onPickFile: () -> Void

    @Environment(\.presentationMode) private var presentationMode

    var body: some View {
        NavigationView {
            List {
                Section(header: Text("导入本地素材")) {
                    Button(action: onPickPhoto) {
                        HStack(spacing: 12) {
                            Image(systemName: "photo.on.rectangle.angled")
                                .foregroundColor(.blue)
                                .frame(width: 24)
                            VStack(alignment: .leading, spacing: 2) {
                                Text("从系统相册选择视频 / 图片")
                                    .foregroundColor(.primary)
                                Text("自动封装为单轨草稿并走 VideoToolbox 硬解")
                                    .font(.caption)
                                    .foregroundColor(.secondary)
                            }
                        }
                    }

                    Button(action: onPickFile) {
                        HStack(spacing: 12) {
                            Image(systemName: "folder.fill")
                                .foregroundColor(.orange)
                                .frame(width: 24)
                            VStack(alignment: .leading, spacing: 2) {
                                Text("从“文件”导入草稿 JSON 或媒体")
                                    .foregroundColor(.primary)
                                Text("支持 .json / .mp4 / .mov / .m4a / 图片")
                                    .font(.caption)
                                    .foregroundColor(.secondary)
                            }
                        }
                    }
                }

                Section(header: Text("内置 720p 引擎能力示例（\(viewModel.sampleDrafts.count)）")) {
                    ForEach(viewModel.sampleDrafts) { item in
                        Button(action: {
                            viewModel.loadSampleDraft(item, autoPlay: true)
                            presentationMode.wrappedValue.dismiss()
                        }) {
                            HStack(alignment: .top, spacing: 10) {
                                VStack(alignment: .leading, spacing: 4) {
                                    HStack(spacing: 6) {
                                        Text(item.title)
                                            .font(.subheadline.weight(.semibold))
                                            .foregroundColor(.primary)
                                        if viewModel.currentPath == item.path {
                                            Image(systemName: "checkmark.circle.fill")
                                                .font(.caption)
                                                .foregroundColor(.green)
                                        }
                                    }

                                    Text(item.subtitle)
                                        .font(.caption)
                                        .foregroundColor(.secondary)

                                    HStack(spacing: 6) {
                                        ForEach(item.tags, id: \.self) { tag in
                                            Text(tag)
                                                .font(.system(size: 10, weight: .semibold))
                                                .padding(.horizontal, 6)
                                                .padding(.vertical, 2)
                                                .background(Color.blue.opacity(0.18))
                                                .foregroundColor(Color(red: 0.35, green: 0.78, blue: 1.0))
                                                .cornerRadius(4)
                                        }
                                    }
                                    .padding(.top, 2)
                                }
                                Spacer()
                            }
                            .padding(.vertical, 4)
                        }
                    }
                }
            }
            .listStyle(InsetGroupedListStyle())
            .navigationTitle("选择草稿 / 素材")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .navigationBarTrailing) {
                    Button("关闭") {
                        presentationMode.wrappedValue.dismiss()
                    }
                }
            }
        }
        .navigationViewStyle(StackNavigationViewStyle())
    }
}

// MARK: - iOS 15 兼容相册选择器（PHPickerViewController）
struct PhotoLibraryPicker: UIViewControllerRepresentable {
    let onStartLoading: () -> Void
    let onPickedURL: (URL, String) -> Void
    let onError: (String) -> Void

    @Environment(\.presentationMode) private var presentationMode

    func makeUIViewController(context: Context) -> PHPickerViewController {
        var config = PHPickerConfiguration(photoLibrary: .shared())
        config.selectionLimit = 1
        config.preferredAssetRepresentationMode = .compatible
        config.filter = .any(of: [.videos, .images])
        let picker = PHPickerViewController(configuration: config)
        picker.delegate = context.coordinator
        return picker
    }

    func updateUIViewController(_ uiViewController: PHPickerViewController, context: Context) {}

    func makeCoordinator() -> Coordinator {
        Coordinator(parent: self)
    }

    final class Coordinator: NSObject, PHPickerViewControllerDelegate {
        let parent: PhotoLibraryPicker

        init(parent: PhotoLibraryPicker) {
            self.parent = parent
        }

        func picker(_ picker: PHPickerViewController, didFinishPicking results: [PHPickerResult]) {
            parent.presentationMode.wrappedValue.dismiss()
            guard let provider = results.first?.itemProvider else { return }

            parent.onStartLoading()

            if provider.hasItemConformingToTypeIdentifier(UTType.movie.identifier) {
                loadFile(from: provider, typeId: UTType.movie.identifier, defaultExt: "mov", title: "相册视频")
                return
            }

            if provider.hasItemConformingToTypeIdentifier(UTType.image.identifier) {
                loadImage(from: provider)
                return
            }

            parent.onError("不支持所选相册素材类型")
        }

        private func loadFile(from provider: NSItemProvider, typeId: String, defaultExt: String, title: String) {
            provider.loadFileRepresentation(forTypeIdentifier: typeId) { url, error in
                if let tempURL = url {
                    self.stageAndDeliver(tempURL: tempURL, defaultExt: defaultExt, title: title)
                } else {
                    let reason = error?.localizedDescription ?? "无法读取相册文件"
                    DispatchQueue.main.async {
                        self.parent.onError("相册导入失败：\(reason)")
                    }
                }
            }
        }

        private func loadImage(from provider: NSItemProvider) {
            // 优先直接拷贝原图文件；失败时（如部分 Live Photo / 特殊格式）回退到 UIImage 导出 JPEG。
            provider.loadFileRepresentation(forTypeIdentifier: UTType.image.identifier) { url, _ in
                if let tempURL = url, self.stageAndDeliver(tempURL: tempURL, defaultExt: "jpg", title: "相册图片", reportError: false) {
                    return
                }

                if provider.canLoadObject(ofClass: UIImage.self) {
                    provider.loadObject(ofClass: UIImage.self) { object, error in
                        guard let image = object as? UIImage,
                              let jpegData = image.jpegData(compressionQuality: 0.95) else {
                            let reason = error?.localizedDescription ?? "无法解码相册图片"
                            DispatchQueue.main.async {
                                self.parent.onError("相册图片导入失败：\(reason)")
                            }
                            return
                        }
                        let stagingDir = FileManager.default.temporaryDirectory.appendingPathComponent("YACutPhotoStaging", isDirectory: true)
                        do {
                            try FileManager.default.createDirectory(at: stagingDir, withIntermediateDirectories: true)
                            let dest = stagingDir.appendingPathComponent("\(UUID().uuidString).jpg")
                            try jpegData.write(to: dest, options: .atomic)
                            DispatchQueue.main.async {
                                self.parent.onPickedURL(dest, "相册图片")
                            }
                        } catch {
                            DispatchQueue.main.async {
                                self.parent.onError("相册图片暂存失败：\(error.localizedDescription)")
                            }
                        }
                    }
                } else {
                    DispatchQueue.main.async {
                        self.parent.onError("无法读取所选相册图片")
                    }
                }
            }
        }

        @discardableResult
        private func stageAndDeliver(tempURL: URL, defaultExt: String, title: String, reportError: Bool = true) -> Bool {
            let stagingDir = FileManager.default.temporaryDirectory.appendingPathComponent("YACutPhotoStaging", isDirectory: true)
            do {
                try FileManager.default.createDirectory(at: stagingDir, withIntermediateDirectories: true)
                let ext = tempURL.pathExtension.isEmpty ? defaultExt : tempURL.pathExtension.lowercased()
                let copied = stagingDir.appendingPathComponent("\(UUID().uuidString).\(ext)")
                if FileManager.default.fileExists(atPath: copied.path) {
                    try FileManager.default.removeItem(at: copied)
                }
                try FileManager.default.copyItem(at: tempURL, to: copied)
                DispatchQueue.main.async {
                    self.parent.onPickedURL(copied, title)
                }
                return true
            } catch {
                if reportError {
                    DispatchQueue.main.async {
                        self.parent.onError("拷贝相册素材失败：\(error.localizedDescription)")
                    }
                }
                return false
            }
        }
    }
}

// MARK: - iOS 15 兼容文件选择器（UIDocumentPickerViewController）
struct DocumentFilePicker: UIViewControllerRepresentable {
    let onPickedURL: (URL) -> Void

    @Environment(\.presentationMode) private var presentationMode

    func makeUIViewController(context: Context) -> UIDocumentPickerViewController {
        let types: [UTType] = [.json, .movie, .mpeg4Movie, .quickTimeMovie, .audio, .image]
        let picker = UIDocumentPickerViewController(forOpeningContentTypes: types, asCopy: true)
        picker.allowsMultipleSelection = false
        picker.delegate = context.coordinator
        return picker
    }

    func updateUIViewController(_ uiViewController: UIDocumentPickerViewController, context: Context) {}

    func makeCoordinator() -> Coordinator {
        Coordinator(parent: self)
    }

    final class Coordinator: NSObject, UIDocumentPickerDelegate {
        let parent: DocumentFilePicker

        init(parent: DocumentFilePicker) {
            self.parent = parent
        }

        func documentPicker(_ controller: UIDocumentPickerViewController, didPickDocumentsAt urls: [URL]) {
            parent.presentationMode.wrappedValue.dismiss()
            if let first = urls.first {
                parent.onPickedURL(first)
            }
        }

        func documentPickerWasCancelled(_ controller: UIDocumentPickerViewController) {
            parent.presentationMode.wrappedValue.dismiss()
        }
    }
}
