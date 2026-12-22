// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

import SwiftUI
#if canImport(YACut)
import YACut
#endif

struct MetricsOverlayView: View {
    let metrics: [YACutStageMetric]
    let presentedFrames: UInt64
    let lastSeekUs: Int64

    var body: some View {
        VStack(alignment: .leading, spacing: 4) {
            HStack(spacing: 8) {
                Text("STAGE HUD (1s p50/p95)")
                    .font(.system(size: 10, weight: .bold, design: .monospaced))
                    .foregroundColor(Color(red: 0.35, green: 0.80, blue: 1.0))
                Text("frames=\(presentedFrames)")
                    .font(.system(size: 10, design: .monospaced))
                    .foregroundColor(.white.opacity(0.65))
            }

            if metrics.isEmpty {
                Text("采集首秒窗口中…")
                    .font(.system(size: 10, design: .monospaced))
                    .foregroundColor(.white.opacity(0.55))
            } else {
                ForEach(metrics, id: \.name) { item in
                    HStack(spacing: 6) {
                        Text(item.name)
                            .lineLimit(1)
                            .truncationMode(.middle)
                            .frame(width: 126, alignment: .leading)
                            .foregroundColor(.white.opacity(0.88))
                        if item.hasPresent {
                            // 汇点节点（editor.sink / audio.realtime_sink）的 wall 包含预渲染提前等待，
                            // 真正上屏耗时为 presentP50Ms，按 presentP50Ms 着色避免把健康的提前缓冲误标红。
                            Text(String(format: "pres %.1fms", item.presentP50Ms))
                                .foregroundColor(latencyColor(item.presentP50Ms))
                            Text(String(format: "(buf %.0fms)", item.p50Ms))
                                .foregroundColor(.white.opacity(0.55))
                        } else {
                            Text(String(format: "%.1f / %.1f ms", item.p50Ms, item.p95Ms))
                                .foregroundColor(latencyColor(item.p50Ms))
                        }
                    }
                    .font(.system(size: 10, design: .monospaced))
                }
            }
        }
        .padding(.horizontal, 9)
        .padding(.vertical, 7)
        .background(Color.black.opacity(0.56))
        .cornerRadius(7)
    }

    private func latencyColor(_ ms: Double) -> Color {
        if ms < 8.0 { return Color(red: 0.38, green: 0.90, blue: 0.56) }
        if ms < 16.0 { return Color(red: 1.0, green: 0.80, blue: 0.30) }
        return Color(red: 1.0, green: 0.42, blue: 0.38)
    }
}
