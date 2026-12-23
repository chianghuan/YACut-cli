// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

import Metal
import QuartzCore
import SwiftUI
import UIKit

final class MetalHostingUIView: UIView {
    override class var layerClass: AnyClass {
        return CAMetalLayer.self
    }

    var metalLayer: CAMetalLayer {
        return layer as! CAMetalLayer
    }

    var onLayerReady: ((CAMetalLayer, UInt32, UInt32) -> Void)?
    var onDrawableResize: ((UInt32, UInt32) -> Void)?

    private var didNotifyReady = false
    private var lastWidthPx: UInt32 = 0
    private var lastHeightPx: UInt32 = 0

    override init(frame: CGRect) {
        super.init(frame: frame)
        commonInit()
    }

    required init?(coder: NSCoder) {
        super.init(coder: coder)
        commonInit()
    }

    private func commonInit() {
        backgroundColor = .black
        isOpaque = true
        contentMode = .scaleToFill
        metalLayer.device = MTLCreateSystemDefaultDevice()
        metalLayer.contentsScale = UIScreen.main.scale
        metalLayer.framebufferOnly = true
    }

    override func didMoveToWindow() {
        super.didMoveToWindow()
        if let screen = window?.screen {
            contentScaleFactor = screen.scale
            metalLayer.contentsScale = screen.scale
        }
        notifySizeIfNeeded()
    }

    override func layoutSubviews() {
        super.layoutSubviews()
        notifySizeIfNeeded()
    }

    private func notifySizeIfNeeded() {
        let scale = window?.screen.scale ?? UIScreen.main.scale
        let w = UInt32(max(1.0, (bounds.width * scale).rounded()))
        let h = UInt32(max(1.0, (bounds.height * scale).rounded()))
        guard bounds.width > 1.0 && bounds.height > 1.0 else { return }

        metalLayer.contentsScale = scale
        if !didNotifyReady {
            didNotifyReady = true
            lastWidthPx = w
            lastHeightPx = h
            let layer = metalLayer
            DispatchQueue.main.async { [weak self] in
                self?.onLayerReady?(layer, w, h)
            }
        } else if w != lastWidthPx || h != lastHeightPx {
            lastWidthPx = w
            lastHeightPx = h
            DispatchQueue.main.async { [weak self] in
                self?.onDrawableResize?(w, h)
            }
        }
    }
}

struct MetalCanvasView: UIViewRepresentable {
    @ObservedObject var viewModel: PreviewViewModel

    func makeUIView(context: Context) -> MetalHostingUIView {
        let view = MetalHostingUIView(frame: .zero)
        view.onLayerReady = { [weak viewModel] layer, w, h in
            viewModel?.attachMetalLayer(layer, widthPx: w, heightPx: h)
        }
        view.onDrawableResize = { [weak viewModel] w, h in
            viewModel?.updateDrawableSize(widthPx: w, heightPx: h)
        }

        let doubleTap = UITapGestureRecognizer(target: context.coordinator, action: #selector(Coordinator.handleDoubleTap))
        doubleTap.numberOfTapsRequired = 2
        view.addGestureRecognizer(doubleTap)

        let singleTap = UITapGestureRecognizer(target: context.coordinator, action: #selector(Coordinator.handleSingleTap))
        singleTap.numberOfTapsRequired = 1
        singleTap.require(toFail: doubleTap)
        view.addGestureRecognizer(singleTap)

        return view
    }

    func updateUIView(_ uiView: MetalHostingUIView, context: Context) {
        context.coordinator.viewModel = viewModel
    }

    func makeCoordinator() -> Coordinator {
        Coordinator(viewModel: viewModel)
    }

    final class Coordinator: NSObject {
        weak var viewModel: PreviewViewModel?

        init(viewModel: PreviewViewModel) {
            self.viewModel = viewModel
        }

        @objc func handleSingleTap() {
            viewModel?.togglePlayPause()
        }

        @objc func handleDoubleTap() {
            viewModel?.stopAndRewind()
        }
    }
}
