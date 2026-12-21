// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 导出模块内部使用的音视频帧提交器（AudioCommitter / VideoCommitter）、
// 导出 CPU 纹理缓冲池特征与编码器排空至封装器辅助函数。

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <utility>
#include <vector>

#include "yacut/core/audio_layout.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/error.hpp"
#include "yacut/core/present_geometry.hpp"
#include "yacut/core/runtime/audio_request.hpp"
#include "yacut/core/runtime/buffer_pool.hpp"
#include "yacut/core/runtime/frame_output.hpp"
#include "yacut/core/runtime/frame_ref.hpp"
#include "yacut/core/runtime/video_token.hpp"
#include "yacut/editor/bgra_utils.hpp"
#include "yacut/editor/export_wav.hpp"
#include "yacut/editor/subtitle_overlay_renderer.hpp"
#include "yacut/ffmpeg/muxer.hpp"
#include "yacut/ffmpeg/sample_converter.hpp"
#include "yacut/hal/audio_encoder.hpp"
#include "yacut/hal/renderer.hpp"
#include "yacut/hal/video_encoder.hpp"

namespace yacut::editor::detail {

struct ExportCpuTexture : hal::GpuTexture {
  std::vector<std::uint8_t> pixels;
};

inline core::BufferTraits cpu_texture_traits(std::uint32_t width, std::uint32_t height,
                                             hal::PixelFormat format, bool fill_black) {
  core::BufferTraits traits;
  traits.create = [width, height, format, fill_black]() -> void* {
    auto* tex = new ExportCpuTexture{};
    if (format == hal::PixelFormat::nv12) {
      const std::size_t y_bytes = static_cast<std::size_t>(width) * height;
      const std::size_t uv_bytes =
          static_cast<std::size_t>((width + 1U) / 2U) * 2U * ((height + 1U) / 2U);
      tex->pixels.resize(y_bytes + uv_bytes, 0);
    } else if (format == hal::PixelFormat::p010) {
      const std::size_t y_bytes = static_cast<std::size_t>(width) * height * 2U;
      const std::size_t uv_bytes =
          static_cast<std::size_t>((width + 1U) / 2U) * 4U * ((height + 1U) / 2U);
      tex->pixels.resize(y_bytes + uv_bytes, 0);
    } else {
      tex->pixels.resize(static_cast<std::size_t>(width) * height * 4, 0);
      if (fill_black) {
        auto* words = reinterpret_cast<std::uint32_t*>(tex->pixels.data());
        std::fill_n(words, static_cast<std::size_t>(width) * height, 0xFF000000U);
      }
    }
    tex->native_texture = tex->pixels.data();
    tex->width = width;
    tex->height = height;
    tex->format = format;
    tex->kind = hal::TextureKind::cpu_buffer;
    return hal::to_texture_payload(tex);
  };
  traits.destroy = [](void* ptr) { delete hal::texture_storage_cast<ExportCpuTexture>(ptr); };
  return traits;
}

template <typename PullPacketFn>
inline core::Status drain_encoder_to_muxer(PullPacketFn&& pull_packet, ffmpeg::Muxer& mux,
                                           std::uint8_t stream_idx, bool stop_on_eof,
                                           std::mutex* mux_mtx = nullptr) {
  for (;;) {
    auto pkt = pull_packet();
    if (!pkt) {
      if (pkt.error() == core::ErrorCode::not_ready ||
          (stop_on_eof && pkt.error() == core::ErrorCode::container_eof)) {
        return {};
      }
      return pkt.error();
    }
    pkt.value().stream_index = stream_idx;
    if (mux_mtx != nullptr) {
      std::lock_guard<std::mutex> lock(*mux_mtx);
      if (const core::Status written = mux.submit_packet(pkt.value()); !written.ok()) {
        return written;
      }
    } else if (const core::Status written = mux.submit_packet(pkt.value()); !written.ok()) {
      return written;
    }
  }
}

// 音频提交器（由 OfflineAudioSink 回调）：必要时先重采样/重映射声道布局 -> 音频编码 -> 串行写盘。
class AudioCommitter final : public core::IAudioCommitter {
 public:
  AudioCommitter(hal::IAudioEncoder& enc, ffmpeg::Muxer& mux, std::mutex& mux_mtx,
                 std::uint8_t stream_idx, std::uint32_t out_channels)
      : encoder_(enc),
        mux_(mux),
        mux_mtx_(mux_mtx),
        stream_idx_(stream_idx),
        out_channels_(out_channels) {}

  core::Status configure_converter(const core::AudioFormat& in_fmt, std::uint32_t out_rate,
                                   core::ChannelLayout out_layout) {
    const core::ChannelLayout in_layout = in_fmt.effective_layout();
    if (in_fmt.sample_rate == out_rate && in_fmt.channel_count == out_layout.channels &&
        in_layout.effective_mask() == out_layout.effective_mask()) {
      need_convert_ = false;
      return {};
    }
    need_convert_ = true;
    return converter_.configure(ffmpeg::SampleFormat::f32_interleaved, in_fmt.sample_rate,
                                in_layout, ffmpeg::SampleFormat::f32_interleaved, out_rate,
                                out_layout);
  }

  void configure_normalization(const LoudnessNormalizationPlan& plan, std::uint32_t sample_rate) {
    norm_stage_.configure(plan, sample_rate, out_channels_);
  }

  core::Status commit(const core::AudioRequest& req, std::span<const float> interleaved_pcm,
                      std::size_t frames) override {
    if (frames == 0 || interleaved_pcm.empty()) {
      return {};
    }
    std::span<const float> to_encode = interleaved_pcm;
    std::size_t encode_frames = frames;
    if (need_convert_) {
      const std::size_t max_out =
          std::max<std::size_t>(converter_.max_output_frames(frames), 1U);
      resampled_.resize(max_out * static_cast<std::size_t>(out_channels_));
      core::Expected<std::size_t> got =
          converter_.convert(interleaved_pcm, frames, resampled_, max_out);
      if (!got) {
        return got.error();
      }
      if (got.value() == 0) {
        return {};
      }
      encode_frames = got.value();
      to_encode = std::span<const float>(
          resampled_.data(), encode_frames * static_cast<std::size_t>(out_channels_));
    }
    return norm_stage_.process(
        to_encode, encode_frames,
        [this, &req](std::span<const float> pcm, std::size_t out_frames) {
          return submit_and_drain(pcm, out_frames, req.context);
        });
  }

  core::Status flush(const core::TokenContext& context) {
    return norm_stage_.flush(
        [this, &context](std::span<const float> pcm, std::size_t out_frames) {
          return submit_and_drain(pcm, out_frames, context);
        });
  }

 private:
  core::Status submit_and_drain(std::span<const float> pcm, std::size_t frames,
                                const core::TokenContext& context) {
    if (const core::Status st = encoder_.submit(pcm, frames, context); !st.ok()) {
      return st;
    }
    return drain_encoder_to_muxer([&] { return encoder_.next_packet(context); }, mux_,
                                  stream_idx_, /*stop_on_eof=*/false, &mux_mtx_);
  }

  hal::IAudioEncoder& encoder_;
  ffmpeg::Muxer& mux_;
  std::mutex& mux_mtx_;
  std::uint8_t stream_idx_ = 0;
  bool need_convert_ = false;
  std::uint32_t out_channels_ = 2;
  ffmpeg::SampleConverter converter_;
  AudioNormalizationStage norm_stage_;
  std::vector<float> resampled_;
};

struct VideoCommitterConfig {
  const std::atomic<bool>& cancel_requested;
  hal::IGpuContext& gpu_ctx;
  hal::IVideoEncoder& encoder;
  ffmpeg::Muxer& mux;
  std::mutex& mux_mtx;
  core::FrameBufferPool& resample_pool;
  core::FrameBufferPool& yuv_pool;
  hal::PixelFormat yuv_readback_fmt = hal::PixelFormat::nv12;
  hal::PixelFormat platform_export_fmt = hal::PixelFormat::nv12;
  hal::ColorInfo export_color{};
  std::shared_ptr<const core::BakedColorLut3D> output_color_lut;
  bool preserve_alpha = false;
  std::uint32_t target_w = 0;
  std::uint32_t target_h = 0;
  core::FillMode fill_mode = core::FillMode::aspect_fit;
  std::uint8_t stream_idx = 0;
  std::chrono::nanoseconds export_in{0};
  std::chrono::nanoseconds export_duration{0};
  hal::ExportVideoTimeBase video_tb{};
  std::uint64_t& committed_frames;
  std::function<void(std::uint64_t done_frames, std::chrono::nanoseconds pts, double progress,
                     bool has_progress)>
      on_frame_committed;
  const SubtitleOverlayRenderer* subtitle_renderer = nullptr;
  std::vector<std::string> subtitle_track_ids{};
};

class VideoCommitter final : public core::IFrameCommitter {
 public:
  explicit VideoCommitter(VideoCommitterConfig cfg)
      : cfg_(std::move(cfg)),
        prefer_platform_export_(!cfg_.preserve_alpha && cfg_.encoder.accepts_platform_buffer()),
        prefer_yuv_readback_(!cfg_.preserve_alpha) {}

  core::Status commit(const core::VideoToken& token, const core::FrameRef& frame) override {
    if (cfg_.cancel_requested.load(std::memory_order_acquire)) {
      return core::ErrorCode::cancelled;
    }
    const auto* src_tex = frame.as<hal::GpuTexture>();
    if (src_tex == nullptr || src_tex->native_texture == nullptr) {
      return core::ErrorCode::invalid_argument;
    }

    core::FrameRef to_encode = frame;
    bool tried_platform_export = false;
    if (const core::Status prep =
            prepare_frame(token.timeline_ts, frame, *src_tex, to_encode, tried_platform_export);
        !prep.ok()) {
      return prep;
    }

    const std::chrono::nanoseconds rel_pts =
        std::max(std::chrono::nanoseconds::zero(), token.timeline_ts - cfg_.export_in);
    const std::int64_t pts_ticks =
        static_cast<std::int64_t>(token.context.id) * cfg_.video_tb.ticks_per_frame;
    const core::Status sub =
        cfg_.encoder.submit_frame_ticks(to_encode, pts_ticks, 1U, cfg_.video_tb.timescale);
    if (!sub.ok() && tried_platform_export && sub.error() == core::ErrorCode::unsupported_format) {
      // 若编码器在运行期拒绝该 platform_buffer 格式（如软件降级），自动关闭直通并回落读回。
      prefer_platform_export_ = false;
      return commit(token, frame);
    }
    if (!sub.ok()) {
      return sub;
    }

    if (const core::Status drained = drain_encoder_to_muxer(
            [&] { return core::sync_wait(cfg_.encoder.retrieve_packet()); }, cfg_.mux,
            cfg_.stream_idx, /*stop_on_eof=*/false, &cfg_.mux_mtx);
        !drained.ok()) {
      return drained;
    }

    const std::uint64_t done_frames = ++cfg_.committed_frames;
    const bool has_prog = cfg_.export_duration.count() > 0;
    const double ratio =
        has_prog ? std::clamp(static_cast<double>(rel_pts.count()) /
                                  static_cast<double>(cfg_.export_duration.count()),
                              0.0, 0.99)
                 : 0.0;
    if (cfg_.on_frame_committed) {
      // 编码期间封顶 0.99，确保 1.0 仅在 flush + write_trailer + 原子重命名成功后发出。
      cfg_.on_frame_committed(done_frames, token.timeline_ts, ratio, has_prog);
    }
    return {};
  }

 private:
  core::Status prepare_frame(std::chrono::nanoseconds pts, const core::FrameRef& frame,
                             const hal::GpuTexture& src_tex, core::FrameRef& to_encode,
                             bool& tried_platform_export) {
    const std::optional<RenderedSubtitleOverlay> sub_overlay =
        cfg_.subtitle_renderer != nullptr
            ? cfg_.subtitle_renderer->render_at(pts, cfg_.target_w, cfg_.target_h,
                                                cfg_.subtitle_track_ids)
            : std::nullopt;
    const hal::SubtitleOverlayDesc* sub_ptr =
        (sub_overlay.has_value() && sub_overlay->valid()) ? &sub_overlay->desc : nullptr;

    const bool need_readback = (src_tex.kind != hal::TextureKind::cpu_buffer);
    const bool same_size = (src_tex.width == cfg_.target_w && src_tex.height == cfg_.target_h);

    if (need_readback && same_size) {
      return prepare_same_size_gpu_frame(frame, sub_ptr, to_encode, tried_platform_export);
    }
    if (!same_size) {
      return prepare_resampled_frame(frame, src_tex, need_readback, sub_ptr, to_encode);
    }
    if (sub_ptr != nullptr) {
      core::BufferHandle handle = cfg_.resample_pool.acquire();
      if (!handle.valid()) {
        return core::ErrorCode::encode_failed;
      }
      auto* dst_tex = hal::texture_storage_cast<ExportCpuTexture>(handle.data());
      dst_tex->format = hal::PixelFormat::bgra8;
      dst_tex->color = cfg_.export_color;
      // src_tex 已是同尺寸 CPU 输出帧（与 sub_ptr == nullptr 直送编码器路径一致，无需重复过 output_color_lut）。
      const hal::ReadbackTarget rb{dst_tex->pixels.data(), 0, cfg_.target_w, cfg_.target_h,
                                   hal::PixelFormat::bgra8, nullptr, 0, cfg_.export_color,
                                   /*color_lut=*/nullptr, cfg_.preserve_alpha, sub_ptr};
      if (const core::Status st = cfg_.gpu_ctx.readback(frame, rb); !st.ok()) {
        return st;
      }
      to_encode = core::FrameRef(std::move(handle));
    }
    return {};
  }

  core::Status prepare_same_size_gpu_frame(const core::FrameRef& frame,
                                           const hal::SubtitleOverlayDesc* subtitle_overlay,
                                           core::FrameRef& to_encode,
                                           bool& tried_platform_export) {
    if (prefer_platform_export_) {
      auto exported = cfg_.gpu_ctx.export_platform_buffer(
          frame, cfg_.platform_export_fmt, cfg_.export_color, cfg_.output_color_lut,
          subtitle_overlay);
      if (exported) {
        to_encode = std::move(exported.value());
        tried_platform_export = true;
        return {};
      }
      if (exported.error() != core::ErrorCode::unsupported_format) {
        return exported.error();
      }
      prefer_platform_export_ = false;
    }
    if (prefer_yuv_readback_) {
      core::BufferHandle yuv_handle = cfg_.yuv_pool.acquire();
      if (!yuv_handle.valid()) {
        return core::ErrorCode::encode_failed;
      }
      auto* yuv_tex = hal::texture_storage_cast<ExportCpuTexture>(yuv_handle.data());
      yuv_tex->format = cfg_.yuv_readback_fmt;
      const bool is_p010 = (cfg_.yuv_readback_fmt == hal::PixelFormat::p010);
      const std::size_t sample_bytes = is_p010 ? 2U : 1U;
      const std::size_t y_stride = static_cast<std::size_t>(cfg_.target_w) * sample_bytes;
      const std::size_t uv_stride =
          static_cast<std::size_t>((cfg_.target_w + 1U) / 2U) * 2U * sample_bytes;
      std::uint8_t* y_ptr = yuv_tex->pixels.data();
      std::uint8_t* uv_ptr = y_ptr + y_stride * cfg_.target_h;
      const hal::ReadbackTarget rb{y_ptr,      y_stride,  cfg_.target_w,
                                   cfg_.target_h, cfg_.yuv_readback_fmt,
                                   uv_ptr,     uv_stride, cfg_.export_color,
                                   cfg_.output_color_lut, false, subtitle_overlay};
      const core::Status st = cfg_.gpu_ctx.readback(frame, rb);
      if (st.ok()) {
        to_encode = core::FrameRef(std::move(yuv_handle));
        return {};
      }
      if (st.error() != core::ErrorCode::unsupported_format) {
        return st;
      }
      prefer_yuv_readback_ = false;
    }
    core::BufferHandle handle = cfg_.resample_pool.acquire();
    if (!handle.valid()) {
      return core::ErrorCode::encode_failed;
    }
    auto* dst_tex = hal::texture_storage_cast<ExportCpuTexture>(handle.data());
    dst_tex->format = hal::PixelFormat::bgra8;
    dst_tex->color = cfg_.export_color;
    const hal::ReadbackTarget rb{dst_tex->pixels.data(), 0, cfg_.target_w, cfg_.target_h,
                                 hal::PixelFormat::bgra8, nullptr, 0, cfg_.export_color,
                                 cfg_.output_color_lut, cfg_.preserve_alpha, subtitle_overlay};
    if (const core::Status st = cfg_.gpu_ctx.readback(frame, rb); !st.ok()) {
      return st;
    }
    to_encode = core::FrameRef(std::move(handle));
    return {};
  }

  core::Status prepare_resampled_frame(const core::FrameRef& frame, const hal::GpuTexture& src_tex,
                                       bool need_readback,
                                       const hal::SubtitleOverlayDesc* subtitle_overlay,
                                       core::FrameRef& to_encode) {
    core::BufferHandle handle = cfg_.resample_pool.acquire();
    if (!handle.valid()) {
      return core::ErrorCode::encode_failed;
    }
    auto* dst_tex = hal::texture_storage_cast<ExportCpuTexture>(handle.data());
    if (need_readback) {
      readback_scratch_.resize(static_cast<std::size_t>(src_tex.width) * src_tex.height * 4U);
      const hal::ReadbackTarget rb{readback_scratch_.data(), 0, src_tex.width, src_tex.height,
                                   hal::PixelFormat::bgra8, nullptr, 0, cfg_.export_color,
                                   cfg_.output_color_lut, cfg_.preserve_alpha};
      if (const core::Status st = cfg_.gpu_ctx.readback(frame, rb); !st.ok()) {
        return st;
      }
      dst_tex->format = hal::PixelFormat::bgra8;
      dst_tex->color = cfg_.export_color;
      resample_bgra_frame(readback_scratch_.data(), src_tex.width, src_tex.height,
                          dst_tex->pixels.data(), cfg_.target_w, cfg_.target_h, cfg_.fill_mode);
    } else {
      dst_tex->format = src_tex.format;
      dst_tex->color = src_tex.color;
      resample_bgra_frame(static_cast<const std::uint8_t*>(src_tex.native_texture), src_tex.width,
                          src_tex.height, dst_tex->pixels.data(), cfg_.target_w, cfg_.target_h,
                          cfg_.fill_mode);
    }
    if (subtitle_overlay != nullptr) {
      composite_subtitle_overlay_bgra_cpu(dst_tex->pixels.data(), cfg_.target_w, cfg_.target_h, 0,
                                          *subtitle_overlay, cfg_.export_color,
                                          cfg_.preserve_alpha);
    }
    to_encode = core::FrameRef(std::move(handle));
    return {};
  }

  VideoCommitterConfig cfg_;
  std::vector<std::uint8_t> readback_scratch_;
  bool prefer_platform_export_ = true;
  bool prefer_yuv_readback_ = true;
};

}  // namespace yacut::editor::detail
