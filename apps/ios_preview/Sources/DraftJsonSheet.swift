// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

import SwiftUI
import UIKit

struct DraftJsonSheet: View {
    @ObservedObject var viewModel: PreviewViewModel
    @State private var selectedTab: Int = 0
    @State private var copied: Bool = false

    @Environment(\.presentationMode) private var presentationMode

    private var activeText: String {
        if selectedTab == 0 {
            let json = viewModel.currentDraftJson()
            return json.isEmpty ? "// 当前尚未加载草稿" : json
        } else {
            let dump = viewModel.currentPlanDump()
            return dump.isEmpty ? "// 当前无渲染计划" : dump
        }
    }

    private var lineCount: Int {
        activeText.components(separatedBy: .newlines).count
    }

    var body: some View {
        NavigationView {
            VStack(spacing: 0) {
                VStack(spacing: 8) {
                    Picker("查看模式", selection: $selectedTab) {
                        Text("草稿 JSON").tag(0)
                        Text("渲染计划 (Plan)").tag(1)
                    }
                    .pickerStyle(SegmentedPickerStyle())

                    HStack {
                        Text(viewModel.currentTitle)
                            .font(.caption.weight(.semibold))
                            .foregroundColor(.primary)
                            .lineLimit(1)
                        Spacer()
                        Text("\(lineCount) 行 · \(activeText.utf8.count) B")
                            .font(.system(size: 11, design: .monospaced))
                            .foregroundColor(.secondary)
                    }
                }
                .padding(.horizontal, 14)
                .padding(.vertical, 10)
                .background(Color(UIColor.secondarySystemBackground))

                if !viewModel.warnings.isEmpty {
                    VStack(alignment: .leading, spacing: 4) {
                        Label("加载告警（\(viewModel.warnings.count)）", systemImage: "exclamationmark.triangle.fill")
                            .font(.caption.bold())
                            .foregroundColor(.orange)
                        ForEach(viewModel.warnings, id: \.self) { warn in
                            Text("• \(warn)")
                                .font(.system(size: 11, design: .monospaced))
                                .foregroundColor(.orange.opacity(0.9))
                        }
                    }
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .padding(.horizontal, 14)
                    .padding(.vertical, 8)
                    .background(Color.orange.opacity(0.12))
                }

                ScrollView([.vertical, .horizontal]) {
                    Text(activeText)
                        .font(.system(size: 12, design: .monospaced))
                        .foregroundColor(Color(red: 0.86, green: 0.92, blue: 0.98))
                        .textSelection(.enabled)
                        .frame(maxWidth: .infinity, alignment: .leading)
                        .padding(14)
                }
                .background(Color(red: 0.06, green: 0.07, blue: 0.09))
            }
            .navigationTitle("草稿文本")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .navigationBarLeading) {
                    Button(action: {
                        UIPasteboard.general.string = activeText
                        copied = true
                        DispatchQueue.main.asyncAfter(deadline: .now() + 1.5) {
                            copied = false
                        }
                    }) {
                        HStack(spacing: 4) {
                            Image(systemName: copied ? "checkmark" : "doc.on.doc")
                            Text(copied ? "已复制" : "复制")
                        }
                    }
                }
                ToolbarItem(placement: .navigationBarTrailing) {
                    Button("完成") {
                        presentationMode.wrappedValue.dismiss()
                    }
                }
            }
        }
        .navigationViewStyle(StackNavigationViewStyle())
    }
}
