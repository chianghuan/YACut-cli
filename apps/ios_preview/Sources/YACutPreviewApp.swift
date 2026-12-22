// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

import SwiftUI
import UIKit

@main
struct YACutPreviewApp: App {
    @StateObject private var viewModel = PreviewViewModel()
    @Environment(\.scenePhase) private var scenePhase

    var body: some Scene {
        WindowGroup {
            ContentView(viewModel: viewModel)
                .preferredColorScheme(.dark)
                .onChange(of: scenePhase) { newPhase in
                    switch newPhase {
                    case .active:
                        viewModel.handleWillEnterForeground()
                    case .background:
                        viewModel.handleDidEnterBackground()
                    case .inactive:
                        // 系统权限弹窗 / 相册选择器等短暂非活跃态不阻断 Metal 提交，避免导入或授权返回时丢首帧。
                        break
                    @unknown default:
                        break
                    }
                }
                .onReceive(NotificationCenter.default.publisher(for: UIApplication.didEnterBackgroundNotification)) { _ in
                    viewModel.handleDidEnterBackground()
                }
                .onReceive(NotificationCenter.default.publisher(for: UIApplication.willEnterForegroundNotification)) { _ in
                    viewModel.handleWillEnterForeground()
                }
                .onReceive(NotificationCenter.default.publisher(for: UIApplication.didReceiveMemoryWarningNotification)) { _ in
                    viewModel.handleDidReceiveMemoryWarning()
                }
        }
    }
}
