// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <utility>

#include "yacut/editor/ops/ops.hpp"

namespace yacut::editor {

// ImageLoadOp：在按 ClipId 隔离的 IO 执行器上解码图片素材（优先平台 API，FFmpeg 兜底），
// 并在 OpContext 维护有界 LRU 缓存，避免阻塞 GPU 渲染 Strand 或引发多图草稿内存膨胀。
core::Task<core::NodeOutputs> eval_image_load(OpContext& ctx, const core::ImageLoadOp& op,
                                              std::span<const core::EvaluatedInput>,
                                              const core::VideoToken& token) {
  if (token.cancelled()) {
    co_return core::NodeOutputs::cancelled();
  }

  if (std::optional<core::FrameRef> hit = ctx.find_cached_image(op.source_id); hit.has_value()) {
    co_return core::NodeOutputs::single(std::move(*hit));
  }

  const std::optional<std::string> path = ctx.source_path(op.source_id);
  if (!path.has_value()) {
    co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
  }

  hal::ImageDecodeOptions opts;
  opts.max_width = 4096U;
  opts.max_height = 4096U;
  std::optional<hal::DecodedImage> decoded_img;
  for (auto& dec : ctx.image_decoders) {
    if (!dec) {
      continue;
    }
    if (token.cancelled()) {
      co_return core::NodeOutputs::cancelled();
    }
    auto res = dec->decode_file(*path, opts);
    if (res && res.value().frame.valid()) {
      decoded_img = std::move(res.value());
      break;
    }
  }
  if (token.cancelled()) {
    co_return core::NodeOutputs::cancelled();
  }
  if (!decoded_img.has_value()) {
    co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
  }

  const std::size_t approx_bytes = std::max<std::size_t>(
      decoded_img->frame.size(),
      static_cast<std::size_t>(decoded_img->width) * decoded_img->height * 4U);

  core::BufferHandle pkt_h = ctx.packet_pool.acquire();
  if (!pkt_h.valid()) {
    co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
  }
  auto* pkt = pkt_h.as<DynamicDecodedPacket>();
  pkt->raw_frame = std::move(decoded_img->frame);
  pkt->kind = hal::TextureKind::cpu_buffer;
  pkt->layout = pixel_layout_from_hal(decoded_img->format);
  pkt->width = decoded_img->width;
  pkt->height = decoded_img->height;
  pkt->color = decoded_img->color;
  core::FrameRef cached(std::move(pkt_h));
  ctx.put_cached_image(op.source_id, cached, approx_bytes);
  co_return core::NodeOutputs::single(std::move(cached));
}

}  // namespace yacut::editor
