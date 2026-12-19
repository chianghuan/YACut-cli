// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/exporter.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "yacut/core/coroutine/detached.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/platform/atomic_file.hpp"
#include "yacut/core/runtime/buffer_pool.hpp"
#include "yacut/core/runtime/epoch_source.hpp"
#include "yacut/core/runtime/frame_output.hpp"
#include "yacut/core/runtime/token_admission.hpp"
#include "yacut/core/runtime/token_pump.hpp"
#include "yacut/editor/bgra_utils.hpp"
#include "yacut/editor/editor_runtime.hpp"
#include "yacut/editor/export_wav.hpp"
#include "yacut/editor/editor_pipeline.hpp"
#include "yacut/ffmpeg/audio_encoder.hpp"
#include "yacut/ffmpeg/muxer.hpp"
#include "yacut/ffmpeg/sample_converter.hpp"
#include "yacut/ffmpeg/soft_video_encoder.hpp"
#include "yacut/hal/audio_encoder.hpp"
#include "yacut/hal/renderer.hpp"

namespace yacut::editor {
namespace {

constexpr std::size_t kExportAdmissionCapacity = 4;
constexpr std::chrono::nanoseconds kAudioInterleaveLead = std::chrono::milliseconds(200);

using core::atomic_replace_file;
using detail::align_even_min2;
using detail::resample_bgra_frame;
using detail::round_to_even_min2;

bool resolve_target_dimensions(const ExportVideoOptions& video, std::uint32_t canvas_w,
                               std::uint32_t canvas_h, std::uint32_t& out_w,
                               std::uint32_t& out_h) noexcept {
  if (canvas_w == 0 || canvas_h == 0) {
    return false;
  }
  if (video.width == 0 && video.height == 0) {
    const ExportSize resolved = resolve_export_size(video.resolution_preset, canvas_w, canvas_h);
    if (resolved.width < 2 || resolved.height < 2) {
      return false;
    }
    out_w = resolved.width;
    out_h = resolved.height;
    return true;
  }
  if (video.width > 0 && video.height == 0) {
    if (video.width < 2 || (video.width & 1U) != 0U) {
      return false;
    }
    out_w = video.width;
    out_h = round_to_even_min2(static_cast<double>(video.width) * static_cast<double>(canvas_h) /
                               static_cast<double>(canvas_w));
    return true;
  }
  if (video.width == 0 && video.height > 0) {
    if (video.height < 2 || (video.height & 1U) != 0U) {
      return false;
    }
    out_h = video.height;
    out_w = round_to_even_min2(static_cast<double>(video.height) * static_cast<double>(canvas_w) /
                               static_cast<double>(canvas_h));
    return true;
  }
  if (video.width < 2 || video.height < 2 || (video.width & 1U) != 0U ||
      (video.height & 1U) != 0U) {
    return false;
  }
  out_w = video.width;
  out_h = video.height;
  return true;
}

struct ExportCpuTexture : hal::GpuTexture {
  std::vector<std::uint8_t> pixels;
};

core::BufferTraits cpu_texture_traits(std::uint32_t width, std::uint32_t height,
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

std::filesystem::path make_staging_path(const std::filesystem::path& output_path) {
  static std::atomic<std::uint64_t> counter{0};
  const std::uint64_t seq = counter.fetch_add(1, std::memory_order_relaxed);
  std::filesystem::path staged = output_path;
  staged += ".mf_" + std::to_string(seq) + ".part";
  return staged;
}

template <typename PullPacketFn>
core::Status drain_encoder_to_muxer(PullPacketFn&& pull_packet, ffmpeg::Muxer& mux,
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

struct ExportTokenSignal {
  std::mutex mutex;
  std::condition_variable cv;
  std::size_t in_flight = 0;
  bool failed = false;
  core::Status failure_status{};
};

core::Task<void> run_export_video_token(std::shared_ptr<EditorPipeline> graph,
                                        std::shared_ptr<ExportTokenSignal> signal,
                                        core::VideoToken token,
                                        core::TokenAdmission::Slot slot) {
  const core::VideoResult result = co_await graph->video().execute(token);
  slot.release();
  // 在递减 in_flight 唤醒导出线程之前释放 EditorPipeline，避免 ~EditorPipeline() 在工作线程晚于
  // ~EditorRuntime() 析构成员运行。
  graph.reset();
  {
    std::lock_guard<std::mutex> lock(signal->mutex);
    if (result.status == core::ExecStatus::failed && !signal->failed) {
      signal->failed = true;
      signal->failure_status = core::ErrorCode::encode_failed;
    }
    if (signal->in_flight > 0) {
      --signal->in_flight;
    }
  }
  signal->cv.notify_all();
  co_return;
}

hal::AudioCodec to_hal_audio_codec(AudioExportCodec codec) noexcept {
  switch (codec) {
    case AudioExportCodec::aac_lc:
      return hal::AudioCodec::aac;
    case AudioExportCodec::mp3:
      return hal::AudioCodec::mp3;
    case AudioExportCodec::pcm_s16le:
      return hal::AudioCodec::pcm_s16le;
    case AudioExportCodec::pcm_f32le:
      return hal::AudioCodec::pcm_f32le;
    case AudioExportCodec::flac:
      return hal::AudioCodec::flac;
    case AudioExportCodec::opus:
      return hal::AudioCodec::opus;
    case AudioExportCodec::alac:
      return hal::AudioCodec::alac;
  }
  return hal::AudioCodec::aac;
}

std::unique_ptr<hal::IVideoEncoder> try_create_registered_video_encoder(
    const core::BackendRegistry& backends, std::string_view name,
    const hal::VideoEncoderConfig& base_cfg, core::Status& last_status) {
  core::Expected<std::unique_ptr<core::Backend>> created =
      backends.create(core::BackendKind::encoder, name);
  if (!created || !created.value()) {
    last_status = created ? core::ErrorCode::backend_creation_failed : created.error();
    return nullptr;
  }
  auto* backend = dynamic_cast<hal::VideoEncoderBackend*>(created.value().get());
  if (backend == nullptr) {
    last_status = core::ErrorCode::backend_creation_failed;
    return nullptr;
  }
  std::unique_ptr<hal::IVideoEncoder> enc = backend->take_encoder();
  if (!enc) {
    last_status = core::ErrorCode::backend_creation_failed;
    return nullptr;
  }
  hal::VideoEncoderConfig cfg = base_cfg;
  cfg.selected_capabilities = enc->query_capabilities();
  last_status = enc->configure(cfg);
  if (!last_status.ok()) {
    return nullptr;
  }
  return enc;
}

std::unique_ptr<hal::IVideoEncoder> create_configured_video_encoder(
    const core::BackendRegistry& backends, const ExportVideoOptions& opts,
    const hal::VideoEncoderConfig& base_cfg, core::Status& out_status) {
  std::unique_ptr<hal::IVideoEncoder> encoder;
  core::Status last_hw_status{};
  if (!opts.preferred_backend.empty()) {
    encoder = try_create_registered_video_encoder(backends, opts.preferred_backend, base_cfg,
                                                  last_hw_status);
  } else {
    for (const core::BackendInfo& info : backends.available(core::BackendKind::encoder)) {
      encoder =
          try_create_registered_video_encoder(backends, info.name, base_cfg, last_hw_status);
      if (encoder) {
        break;
      }
    }
  }
  if (encoder) {
    out_status = {};
    return encoder;
  }
  if (!opts.allow_software_fallback) {
    out_status =
        last_hw_status.ok() ? core::Status(core::ErrorCode::unsupported_format) : last_hw_status;
    return nullptr;
  }
  auto fallback = std::make_unique<ffmpeg::FFmpegSoftVideoEncoder>();
  hal::VideoEncoderConfig cfg = base_cfg;
  cfg.selected_capabilities = fallback->query_capabilities();
  out_status = fallback->configure(cfg);
  if (!out_status.ok()) {
    return nullptr;
  }
  return fallback;
}

std::unique_ptr<hal::IAudioEncoder> try_create_registered_audio_encoder(
    const core::BackendRegistry& backends, std::string_view name,
    const hal::AudioEncoderConfig& cfg) {
  core::Expected<std::unique_ptr<core::Backend>> created =
      backends.create(core::BackendKind::audio_encoder, name);
  if (!created || !created.value()) {
    return nullptr;
  }
  auto* backend = dynamic_cast<hal::AudioEncoderBackend*>(created.value().get());
  if (backend == nullptr) {
    return nullptr;
  }
  std::unique_ptr<hal::IAudioEncoder> enc = backend->take_encoder();
  if (!enc) {
    return nullptr;
  }
  if (!enc->configure(cfg).ok()) {
    return nullptr;
  }
  return enc;
}

std::unique_ptr<hal::IAudioEncoder> create_configured_audio_encoder(
    const core::BackendRegistry& backends, const ExportAudioOptions& opts,
    const hal::AudioEncoderConfig& cfg, core::Status& out_status) {
  std::unique_ptr<hal::IAudioEncoder> encoder;
  if (!opts.preferred_backend.empty()) {
    encoder = try_create_registered_audio_encoder(backends, opts.preferred_backend, cfg);
  } else {
    for (const core::BackendInfo& info : backends.available(core::BackendKind::audio_encoder)) {
      encoder = try_create_registered_audio_encoder(backends, info.name, cfg);
      if (encoder) {
        break;
      }
    }
  }
  if (encoder) {
    out_status = {};
    return encoder;
  }
  if (!opts.allow_software_fallback) {
    out_status = core::ErrorCode::audio_encode_config_unsupported;
    return nullptr;
  }
  auto fallback = std::make_unique<ffmpeg::AudioEncoder>();
  out_status = fallback->configure(cfg);
  if (!out_status.ok()) {
    return nullptr;
  }
  return fallback;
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

  void configure_normalization(const detail::LoudnessNormalizationPlan& plan,
                               std::uint32_t sample_rate) {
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
  detail::AudioNormalizationStage norm_stage_;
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
            prepare_frame(frame, *src_tex, to_encode, tried_platform_export);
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
  core::Status prepare_frame(const core::FrameRef& frame, const hal::GpuTexture& src_tex,
                             core::FrameRef& to_encode, bool& tried_platform_export) {
    const bool need_readback = (src_tex.kind != hal::TextureKind::cpu_buffer);
    const bool same_size = (src_tex.width == cfg_.target_w && src_tex.height == cfg_.target_h);

    if (need_readback && same_size) {
      return prepare_same_size_gpu_frame(frame, to_encode, tried_platform_export);
    }
    if (!same_size) {
      return prepare_resampled_frame(frame, src_tex, need_readback, to_encode);
    }
    return {};
  }

  core::Status prepare_same_size_gpu_frame(const core::FrameRef& frame, core::FrameRef& to_encode,
                                           bool& tried_platform_export) {
    if (prefer_platform_export_) {
      auto exported = cfg_.gpu_ctx.export_platform_buffer(
          frame, cfg_.platform_export_fmt, cfg_.export_color, cfg_.output_color_lut);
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
                                   cfg_.output_color_lut};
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
                                 cfg_.output_color_lut, cfg_.preserve_alpha};
    if (const core::Status st = cfg_.gpu_ctx.readback(frame, rb); !st.ok()) {
      return st;
    }
    to_encode = core::FrameRef(std::move(handle));
    return {};
  }

  core::Status prepare_resampled_frame(const core::FrameRef& frame, const hal::GpuTexture& src_tex,
                                       bool need_readback, core::FrameRef& to_encode) {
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
    to_encode = core::FrameRef(std::move(handle));
    return {};
  }

  VideoCommitterConfig cfg_;
  std::vector<std::uint8_t> readback_scratch_;
  bool prefer_platform_export_ = true;
  bool prefer_yuv_readback_ = true;
};

struct VideoSinkDetachGuard {
  EditorPipeline* graph = nullptr;
  ~VideoSinkDetachGuard() {
    if (graph != nullptr) {
      graph->video().detach_sink();
    }
  }
};

}  // namespace

ExportSize resolve_export_size(ResolutionPreset preset, std::uint32_t canvas_width,
                               std::uint32_t canvas_height) noexcept {
  if (canvas_width == 0 || canvas_height == 0) {
    return ExportSize{0, 0};
  }
  std::uint32_t short_edge = 0;
  switch (preset) {
    case ResolutionPreset::match_canvas:
      return ExportSize{align_even_min2(canvas_width), align_even_min2(canvas_height)};
    case ResolutionPreset::p480:
      short_edge = 480;
      break;
    case ResolutionPreset::p720:
      short_edge = 720;
      break;
    case ResolutionPreset::p1080:
      short_edge = 1080;
      break;
    case ResolutionPreset::p1440_2k:
      short_edge = 1440;
      break;
    case ResolutionPreset::p2160_4k:
      short_edge = 2160;
      break;
  }
  if (canvas_width >= canvas_height) {
    const std::uint32_t w = round_to_even_min2(static_cast<double>(short_edge) *
                                               static_cast<double>(canvas_width) /
                                               static_cast<double>(canvas_height));
    return ExportSize{w, short_edge};
  }
  const std::uint32_t h = round_to_even_min2(static_cast<double>(short_edge) *
                                             static_cast<double>(canvas_height) /
                                             static_cast<double>(canvas_width));
  return ExportSize{short_edge, h};
}

class YACutExporter::Impl {
 public:
  ~Impl() {
    static_cast<void>(cancel());
    join_worker();
  }

  void set_progress_callback(ProgressCallback callback) {
    std::lock_guard<std::mutex> lock(mutex_);
    progress_callback_ = std::move(callback);
  }

  bool active() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_;
  }

  bool running() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return snapshot_.state == ExportState::running;
  }

  ExportSnapshot snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return snapshot_;
  }

  core::Status activate(std::shared_ptr<EditorRuntime> runtime, std::shared_ptr<EditorPipeline> graph,
                        EditorContent content, ExportConfig config, std::uint64_t epoch) {
    if (!runtime || !graph) {
      return core::ErrorCode::invalid_argument;
    }
    if (config.output_path.empty()) {
      return core::ErrorCode::invalid_argument;
    }
    if (!config.video.enabled && !config.audio.enabled) {
      return core::ErrorCode::invalid_argument;
    }
    if (config.video.enabled) {
      const core::RationalFps video_fps = config.video.fps.value_or(runtime->fps);
      if (!video_fps.valid()) {
        return core::ErrorCode::invalid_argument;
      }
      config.video.fps = video_fps;
      std::uint32_t tw = 0;
      std::uint32_t th = 0;
      if (!resolve_target_dimensions(config.video, content.canvas_width, content.canvas_height, tw,
                                     th)) {
        return core::ErrorCode::invalid_argument;
      }
    }
    if (content.duration <= std::chrono::nanoseconds::zero()) {
      return core::ErrorCode::not_ready;
    }

    const std::chrono::nanoseconds in_ts =
        std::clamp(config.export_in, std::chrono::nanoseconds::zero(), content.duration);
    const std::chrono::nanoseconds out_ts =
        (config.export_out > std::chrono::nanoseconds::zero())
            ? std::clamp(config.export_out, in_ts, content.duration)
            : content.duration;
    if (out_ts <= in_ts) {
      return core::ErrorCode::invalid_argument;
    }

    join_worker();
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (snapshot_.state == ExportState::running) {
        return core::ErrorCode::invalid_argument;
      }
      runtime_ = std::move(runtime);
      graph_ = std::move(graph);
      content_ = std::move(content);
      config_ = std::move(config);
      export_in_ = in_ts;
      export_out_ = out_ts;
      epoch_ = epoch;
      active_ = true;
      cancel_requested_.store(false, std::memory_order_release);

      ExportSnapshot fresh;
      fresh.state = ExportState::idle;
      fresh.draft_duration = content_.duration;
      fresh.export_duration = out_ts - in_ts;
      fresh.exported_pts = in_ts;
      snapshot_ = std::move(fresh);
    }
    return {};
  }

  core::Status deactivate() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (snapshot_.state == ExportState::running) {
        return core::ErrorCode::invalid_argument;
      }
    }
    join_worker();
    std::shared_ptr<EditorPipeline> graph;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      active_ = false;
      graph = std::move(graph_);
      runtime_.reset();
    }
    if (graph) {
      graph->video().detach_sink();
      if (graph->audio() != nullptr) {
        graph->audio()->detach_sink();
      }
    }
    return {};
  }

  core::Status start(ProgressCallback on_progress) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!active_) {
        return core::ErrorCode::not_ready;
      }
      if (snapshot_.state == ExportState::running) {
        return core::ErrorCode::invalid_argument;
      }
      if (on_progress) {
        progress_callback_ = std::move(on_progress);
      }
      cancel_requested_.store(false, std::memory_order_release);
      snapshot_.state = ExportState::running;
      snapshot_.committed_frames = 0;
      snapshot_.bytes_written = 0;
      snapshot_.exported_pts = export_in_;
      snapshot_.progress = 0.0;
      snapshot_.error = {};
    }
    join_worker();
    worker_ = std::thread([this] { run_export(); });
    return {};
  }

  core::Status cancel() {
    std::shared_ptr<EditorPipeline> graph;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (snapshot_.state != ExportState::running) {
        return {};
      }
      cancel_requested_.store(true, std::memory_order_release);
      graph = graph_;
    }
    epochs_.advance();
    if (graph) {
      graph->abort_in_flight(/*permanent=*/false);
    }
    return wait();
  }

  core::Status wait() {
    join_worker();
    std::lock_guard<std::mutex> lock(mutex_);
    if (snapshot_.state == ExportState::completed) {
      return {};
    }
    if (snapshot_.state == ExportState::cancelled) {
      return core::ErrorCode::cancelled;
    }
    if (!snapshot_.error.ok()) {
      return snapshot_.error;
    }
    return {};
  }

 private:
  struct RunContext {
    std::shared_ptr<EditorRuntime> runtime;
    std::shared_ptr<EditorPipeline> graph;
    EditorContent content;
    ExportConfig config;
    std::chrono::nanoseconds export_in{0};
    std::chrono::nanoseconds export_out{0};
    std::chrono::nanoseconds export_duration{0};
    std::filesystem::path output_path;
    std::filesystem::path staged_path;
    std::uint64_t run_epoch = 1;
    bool has_video = false;
    bool has_audio = false;
  };

  void join_worker() {
    if (worker_.joinable() && worker_.get_id() != std::this_thread::get_id()) {
      worker_.join();
    }
  }

  void notify_progress(const ExportSnapshot& snap) {
    ProgressCallback cb;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      snapshot_ = snap;
      cb = progress_callback_;
    }
    if (cb) {
      cb(snap);
    }
  }

  void report_audio_progress(std::chrono::nanoseconds exported_pts, double progress,
                             bool has_progress) {
    ExportSnapshot snap = snapshot();
    snap.exported_pts = exported_pts;
    if (has_progress) {
      snap.progress = progress;
    }
    notify_progress(snap);
  }

  void finish_with(ExportState state, core::Status error, std::uint64_t bytes_written = 0,
                   bool force_complete_progress = false) {
    ExportSnapshot snap;
    ProgressCallback cb;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      snapshot_.state = state;
      snapshot_.error = error;
      if (bytes_written > 0) {
        snapshot_.bytes_written = bytes_written;
      }
      if (force_complete_progress) {
        snapshot_.exported_pts = export_out_;
        snapshot_.progress = 1.0;
      }
      snap = snapshot_;
      cb = progress_callback_;
    }
    if (cb) {
      cb(snap);
    }
  }

  RunContext capture_run_context() {
    RunContext ctx;
    std::uint64_t base_epoch = 1;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      ctx.runtime = runtime_;
      ctx.graph = graph_;
      ctx.content = content_;
      ctx.config = config_;
      ctx.export_in = export_in_;
      ctx.export_out = export_out_;
      base_epoch = epoch_;
    }
    ctx.export_duration = ctx.export_out - ctx.export_in;
    ctx.output_path = std::filesystem::path(ctx.config.output_path);
    ctx.staged_path = make_staging_path(ctx.output_path);
    if (ctx.output_path.has_parent_path()) {
      std::error_code ec;
      std::filesystem::create_directories(ctx.output_path.parent_path(), ec);
    }
    ctx.run_epoch = std::max<std::uint64_t>(base_epoch, epochs_.current() + 1);
    while (epochs_.current() < ctx.run_epoch) {
      epochs_.advance();
    }
    ctx.has_video = ctx.config.video.enabled;
    ctx.has_audio = ctx.config.audio.enabled && ctx.graph->audio() != nullptr &&
                    ctx.graph->audio()->has_tracks();
    return ctx;
  }

  core::Status setup_video_encoder(const RunContext& run, std::uint32_t& target_w,
                                   std::uint32_t& target_h, std::string& active_backend,
                                   std::unique_ptr<hal::IVideoEncoder>& out_encoder) const {
    if (!resolve_target_dimensions(run.config.video, run.content.canvas_width,
                                   run.content.canvas_height, target_w, target_h)) {
      return core::ErrorCode::invalid_argument;
    }
    hal::VideoEncoderConfig enc_cfg;
    enc_cfg.codec = run.config.video.codec;
    enc_cfg.width = target_w;
    enc_cfg.height = target_h;
    const core::RationalFps video_fps = run.config.video.fps.value_or(run.runtime->fps);
    enc_cfg.fps_numerator = video_fps.num;
    enc_cfg.fps_denominator = video_fps.den;
    enc_cfg.bitrate = run.config.video.rate_control.target_bitrate_bps;
    enc_cfg.max_bitrate = run.config.video.rate_control.max_bitrate_bps;
    enc_cfg.input_color = run.config.video.color;
    enc_cfg.hdr_metadata = run.config.video.hdr_metadata;
    enc_cfg.profile = run.config.video.profile;
    enc_cfg.speed_preset = run.config.video.speed_preset;
    enc_cfg.rate_control = run.config.video.rate_control.mode;
    enc_cfg.quality_preset = run.config.video.rate_control.quality_preset;
    enc_cfg.quality = run.config.video.rate_control.quality;
    enc_cfg.keyframe_interval = run.config.video.keyframe_interval;
    enc_cfg.max_b_frames = run.config.video.max_b_frames;
    enc_cfg.closed_gop = run.config.video.closed_gop;
    enc_cfg.preserve_alpha = run.config.video.preserve_alpha ||
                             run.config.video.profile == hal::VideoProfile::prores_4444 ||
                             run.config.video.profile == hal::VideoProfile::prores_4444_xq;

    core::Status enc_status;
    out_encoder = create_configured_video_encoder(run.runtime->backends, run.config.video, enc_cfg,
                                                  enc_status);
    if (!out_encoder || !enc_status.ok()) {
      return enc_status.ok() ? core::Status(core::ErrorCode::unsupported_format) : enc_status;
    }
    active_backend = std::string(out_encoder->backend_name());
    return {};
  }

  core::Status setup_audio_encoder(const RunContext& run, hal::AudioStreamParams& out_params,
                                   detail::ResolvedAudioFormat& out_format,
                                   std::string& active_backend,
                                   std::unique_ptr<hal::IAudioEncoder>& out_encoder) const {
    const core::AudioFormat afmt = run.graph->audio()->format();
    const core::Expected<detail::ResolvedAudioFormat> resolved =
        detail::resolve_audio_output_format(run.config.audio, afmt);
    if (!resolved) {
      return resolved.error();
    }
    out_format = resolved.value();

    hal::AudioEncoderConfig a_cfg;
    a_cfg.codec = to_hal_audio_codec(run.config.audio.codec);
    a_cfg.sample_rate = out_format.sample_rate;
    a_cfg.channel_count = out_format.layout.channels;
    a_cfg.channel_layout = out_format.layout;
    a_cfg.bitrate = run.config.audio.bitrate_bps;

    core::Status a_status{};
    out_encoder = create_configured_audio_encoder(run.runtime->backends, run.config.audio, a_cfg,
                                                  a_status);
    if (!out_encoder || !a_status.ok()) {
      return a_status.ok() ? core::Status(core::ErrorCode::audio_encode_config_unsupported)
                           : a_status;
    }
    active_backend = std::string(out_encoder->backend_name());
    core::Expected<hal::AudioStreamParams> params = out_encoder->stream_params();
    if (!params) {
      return params.error();
    }
    out_params = params.value();
    return {};
  }

  core::Status open_export_muxer(const RunContext& run, const hal::IVideoEncoder* video_encoder,
                                 const hal::AudioStreamParams& audio_stream_params,
                                 ffmpeg::Muxer& muxer, std::uint8_t& video_stream_idx,
                                 std::uint8_t& audio_stream_idx) const {
    std::vector<hal::StreamParams> streams;
    if (run.has_video) {
      video_stream_idx = static_cast<std::uint8_t>(streams.size());
      hal::StreamParams vp;
      vp.kind = hal::StreamKind::video;
      vp.video = video_encoder->stream_params();
      streams.push_back(vp);
    }
    if (run.has_audio) {
      audio_stream_idx = static_cast<std::uint8_t>(streams.size());
      hal::StreamParams ap;
      ap.kind = hal::StreamKind::audio;
      ap.audio = audio_stream_params;
      streams.push_back(ap);
    }
    if (streams.empty()) {
      return core::ErrorCode::invalid_argument;
    }

    std::string mux_format = run.config.container.format;
    if (mux_format == "mkv") {
      mux_format = "matroska";
    }
    const bool is_mp4_family =
        (mux_format == "mp4" || mux_format == "mov" || mux_format == "m4a");
    hal::MuxOptions mux_opts;
    mux_opts.interleave = true;
    mux_opts.fast_start = run.config.container.fast_start && is_mp4_family;
    mux_opts.metadata = run.config.container.metadata;
    if (const core::Status opened =
            muxer.open(run.staged_path.string(), mux_format, streams, mux_opts);
        !opened.ok()) {
      return opened;
    }
    return muxer.write_header();
  }

  core::Status run_video_export_phase(
      const RunContext& run, hal::IVideoEncoder& video_encoder, ffmpeg::Muxer& muxer,
      std::mutex& mux_mutex, std::uint32_t target_w, std::uint32_t target_h,
      std::uint8_t video_stream_idx, core::RationalFps export_fps, std::uint64_t total_frames,
      std::uint64_t& committed_video_frames,
      const std::function<core::Status(std::chrono::nanoseconds)>& pump_audio_interleaved) {
    // 编码前重采样缓冲池、GPU YUV（NV12 / 10-bit P010）直出回读缓冲池与 CFR 空隙帧池。
    const bool preserve_alpha = run.config.video.preserve_alpha ||
                                run.config.video.profile == hal::VideoProfile::prores_4444 ||
                                run.config.video.profile == hal::VideoProfile::prores_4444_xq;
    struct TransparentCanvasGuard {
      EditorRuntime* rt = nullptr;
      ~TransparentCanvasGuard() {
        if (rt != nullptr) {
          rt->clear_transparent_canvas.store(false, std::memory_order_release);
        }
      }
    } transparent_guard{run.runtime.get()};
    run.runtime->clear_transparent_canvas.store(preserve_alpha, std::memory_order_release);

    hal::ColorInfo export_color = run.config.video.color;
    if (preserve_alpha) {
      export_color.alpha = hal::AlphaMode::straight;
    }
    std::shared_ptr<const core::BakedColorLut3D> output_color_lut;
    if (run.runtime->color_backend != nullptr) {
      output_color_lut = run.runtime->color_backend->bake_output_lut(
          run.runtime->working_primaries, export_color);
    }

    const bool prefer_10bit_yuv =
        (run.config.video.color.bit_depth == hal::BitDepth::bit10 ||
         run.config.video.codec == hal::VideoCodec::prores ||
         run.config.video.profile == hal::VideoProfile::hevc_main10);
    const hal::PixelFormat yuv_readback_fmt =
        prefer_10bit_yuv ? hal::PixelFormat::p010 : hal::PixelFormat::nv12;
    const hal::PixelFormat platform_export_fmt =
        (run.config.video.codec == hal::VideoCodec::prores)
            ? hal::PixelFormat::p210
            : (prefer_10bit_yuv ? hal::PixelFormat::p010 : hal::PixelFormat::nv12);
    struct RenderResGuard {
      VideoPipeline* pipe = nullptr;
      ~RenderResGuard() {
        if (pipe != nullptr) {
          pipe->set_render_resolution_override(0U, 0U);
        }
      }
    } render_res_guard{};

    // 当导出尺寸与草稿 canvas 同宽高比且更小（如 4K 草稿导出 1080p）时，
    // 直接将管线有效渲染分辨率降至目标尺寸：上游 4K 素材自动降采样省 4× 算力，
    // 且保持 same_size == true 直通 GPU 零拷贝硬件编码。
    std::uint32_t effective_render_w = run.content.canvas_width;
    std::uint32_t effective_render_h = run.content.canvas_height;
    if (target_w >= 2U && target_h >= 2U && run.content.canvas_width >= 2U &&
        run.content.canvas_height >= 2U && target_w <= run.content.canvas_width &&
        target_h <= run.content.canvas_height &&
        (target_w < run.content.canvas_width || target_h < run.content.canvas_height)) {
      const double canvas_ar = static_cast<double>(run.content.canvas_width) /
                               static_cast<double>(run.content.canvas_height);
      const double target_ar = static_cast<double>(target_w) / static_cast<double>(target_h);
      if (std::abs(canvas_ar - target_ar) / canvas_ar <= 0.01) {
        effective_render_w = target_w;
        effective_render_h = target_h;
        render_res_guard.pipe = &run.graph->video();
        run.graph->video().set_render_resolution_override(target_w, target_h);
      }
    }

    core::FrameBufferPool resample_pool(
        cpu_texture_traits(target_w, target_h, hal::PixelFormat::bgra8, false), 2);
    core::FrameBufferPool yuv_pool(
        cpu_texture_traits(target_w, target_h, yuv_readback_fmt, false), 2);
    core::FrameBufferPool black_pool(
        cpu_texture_traits(effective_render_w, effective_render_h, hal::PixelFormat::bgra8,
                           /*fill_black=*/!preserve_alpha),
        2);

    const hal::ExportVideoTimeBase video_tb =
        hal::compute_export_video_time_base(export_fps.num, export_fps.den);
    VideoCommitter video_committer(VideoCommitterConfig{
        cancel_requested_,
        run.graph->renderer().context(),
        video_encoder,
        muxer,
        mux_mutex,
        resample_pool,
        yuv_pool,
        yuv_readback_fmt,
        platform_export_fmt,
        export_color,
        output_color_lut,
        preserve_alpha,
        target_w,
        target_h,
        run.config.video.fill_mode,
        video_stream_idx,
        run.export_in,
        run.export_duration,
        video_tb,
        committed_video_frames,
        [this](std::uint64_t done_frames, std::chrono::nanoseconds pts, double progress,
               bool has_progress) {
          ExportSnapshot snap = snapshot();
          snap.committed_frames = done_frames;
          snap.exported_pts = pts;
          if (has_progress) {
            snap.progress = progress;
          }
          notify_progress(snap);
        },
    });

    auto transparent_factory = [&black_pool]() -> core::FrameRef {
      core::BufferHandle handle = black_pool.acquire();
      return handle.valid() ? core::FrameRef(std::move(handle)) : core::FrameRef{};
    };

    if (const core::Status attached =
            run.graph->video().attach_export_sink(video_committer, transparent_factory);
        !attached.ok()) {
      return attached;
    }
    // 声明在 video_committer / black_pool / resample_pool 之后：无论正常离开或提前返回，
    // 均严格先 detach_sink() 再析构局部 committer 与缓冲池。
    VideoSinkDetachGuard video_sink_guard{run.graph.get()};

    // 空槽全速背压驱动：4 槽并发流水解码/合成，ExportSink 按 TokenId 保序送编码器。
    core::TokenAdmission admission(kExportAdmissionCapacity);
    auto signal = std::make_shared<ExportTokenSignal>();

    core::Status run_error{};
    std::uint64_t issued = 0;
    while (issued < total_frames) {
      if (cancel_requested_.load(std::memory_order_acquire)) {
        run_error = core::ErrorCode::cancelled;
        break;
      }
      {
        std::lock_guard<std::mutex> lock(signal->mutex);
        if (signal->failed) {
          run_error = signal->failure_status;
          break;
        }
      }

      // 协同步进音频，使音频交错水位始终领先视频 <= 200ms，防封装缓冲暴涨。
      const auto cur_vpts = std::max(run.export_in, snapshot().exported_pts);
      if (const core::Status a_st =
              pump_audio_interleaved(std::min(run.export_out, cur_vpts + kAudioInterleaveLead));
          !a_st.ok()) {
        run_error = a_st;
        break;
      }

      core::VideoToken token;
      token.context.id = issued;
      token.context.epoch = run.run_epoch;
      token.context.speed = 1.0;
      token.context.output_kind = core::OutputKind::export_;
      token.context.cancel = epochs_.view();
      token.context.clock = nullptr;
      token.context.late_drop_threshold = std::chrono::nanoseconds::zero();
      token.timeline_ts = run.export_in + export_fps.timestamp(issued);

      core::Expected<core::TokenAdmission::Slot> acquired = admission.try_acquire(token);
      if (!acquired) {
        std::unique_lock<std::mutex> lock(signal->mutex);
        signal->cv.wait_for(lock, std::chrono::milliseconds(5), [&] {
          return admission.available() > 0 || signal->failed ||
                 cancel_requested_.load(std::memory_order_acquire);
        });
        continue;
      }
      ++issued;

      {
        std::lock_guard<std::mutex> lock(signal->mutex);
        ++signal->in_flight;
      }
      core::dispatch_on(
          run.runtime->token,
          run_export_video_token(run.graph, signal, std::move(token), std::move(acquired).value()));
    }

    // 等待全部在途视频 Token 彻底排空（安全释放对 committer / encoder / pool 的引用）。
    if (!run_error.ok()) {
      epochs_.advance();
      run.graph->abort_in_flight(/*permanent=*/false);
    }
    {
      std::unique_lock<std::mutex> lock(signal->mutex);
      signal->cv.wait(lock, [&] { return signal->in_flight == 0; });
      if (run_error.ok() && signal->failed) {
        run_error = signal->failure_status;
      }
    }
    return run_error;
  }

  detail::WavExportResult run_muxed_export(const RunContext& run,
                                           std::unique_ptr<hal::IVideoEncoder> video_encoder,
                                           std::uint32_t target_w, std::uint32_t target_h,
                                           std::string active_video_backend) {
    // 2b. 配置音频编码器（当启用音频且草稿存在有效音轨时），必要时执行 Pass 1 响度计量。
    std::unique_ptr<hal::IAudioEncoder> audio_encoder;
    hal::AudioStreamParams audio_stream_params{};
    detail::ResolvedAudioFormat audio_out_fmt{};
    std::string active_audio_backend;
    detail::LoudnessNormalizationPlan norm_plan{};
    if (run.has_audio) {
      if (const core::Status st = setup_audio_encoder(run, audio_stream_params, audio_out_fmt,
                                                      active_audio_backend, audio_encoder);
          !st.ok()) {
        return detail::WavExportResult{ExportState::failed, st, 0};
      }
      if (run.config.audio.target_lufs.has_value()) {
        core::Expected<detail::LoudnessNormalizationPlan> measured =
            detail::measure_export_loudness(*run.graph, run.config.audio, audio_out_fmt,
                                            run.export_in, run.export_out, run.run_epoch,
                                            epochs_.view(), cancel_requested_);
        if (!measured) {
          const ExportState st =
              (measured.error() == core::ErrorCode::cancelled ||
               cancel_requested_.load(std::memory_order_acquire))
                  ? ExportState::cancelled
                  : ExportState::failed;
          return detail::WavExportResult{
              st, st == ExportState::cancelled ? core::ErrorCode::cancelled : measured.error(), 0};
        }
        norm_plan = measured.value();
      }
    }

    // 3. 装配封装器并打开同目录 .part 临时文件（staged_guard 声明在 muxer 之前，保证先关句柄再删文件）。
    detail::StagedFileGuard staged_guard(run.staged_path);
    ffmpeg::Muxer muxer;
    std::uint8_t video_stream_idx = 0;
    std::uint8_t audio_stream_idx = 0;
    if (const core::Status opened = open_export_muxer(
            run, video_encoder.get(), audio_stream_params, muxer, video_stream_idx,
            audio_stream_idx);
        !opened.ok()) {
      return detail::WavExportResult{ExportState::failed, opened, 0};
    }

    // 4. 经 EpochBarrier 复位复用的解码器与 Reader 到 export_in，不重建硬解会话。
    if (const core::Status synced = run.graph->barrier().run(run.run_epoch, run.export_in);
        !synced.ok()) {
      return detail::WavExportResult{ExportState::failed, synced, 0};
    }

    // 5. 计算总帧数、上报初始后端快照，并挂载音频提交器。
    std::mutex mux_mutex;
    std::uint64_t committed_video_frames = 0;
    const core::RationalFps export_fps = run.config.video.fps.value_or(run.runtime->fps);
    std::uint64_t total_frames = 0;
    if (run.has_video) {
      while (export_fps.timestamp(total_frames) < run.export_duration) {
        ++total_frames;
      }
      if (total_frames == 0) {
        total_frames = 1;
      }
    }

    {
      ExportSnapshot init_snap = snapshot();
      init_snap.total_frames = total_frames;
      init_snap.active_video_backend = std::move(active_video_backend);
      init_snap.active_audio_backend = std::move(active_audio_backend);
      notify_progress(init_snap);
    }

    std::unique_ptr<AudioCommitter> audio_committer;
    detail::AudioSinkDetachGuard audio_sink_guard(run.graph.get(), false);
    std::int64_t audio_next_sample = 0;
    std::int64_t audio_end_sample = 0;
    if (run.has_audio) {
      const core::AudioFormat afmt = run.graph->audio()->format();
      audio_committer = std::make_unique<AudioCommitter>(*audio_encoder, muxer, mux_mutex,
                                                         audio_stream_idx,
                                                         audio_out_fmt.layout.channels);
      if (const core::Status conv_ok = audio_committer->configure_converter(
              afmt, audio_out_fmt.sample_rate, audio_out_fmt.layout);
          !conv_ok.ok()) {
        return detail::WavExportResult{ExportState::failed, conv_ok, 0};
      }
      audio_committer->configure_normalization(norm_plan, audio_out_fmt.sample_rate);
      if (const core::Status attached =
              run.graph->audio()->attach_offline_sink(*audio_committer);
          !attached.ok()) {
        return detail::WavExportResult{ExportState::failed, attached, 0};
      }
      audio_sink_guard.arm();
      audio_next_sample = core::time_to_sample(run.export_in, afmt.sample_rate);
      audio_end_sample = core::time_to_sample(run.export_out, afmt.sample_rate);
    }

    auto pump_audio_until = [&](std::chrono::nanoseconds target_ts,
                                bool flush_tail) -> core::Status {
      if (!run.has_audio) {
        return {};
      }
      const core::AudioFormat afmt = run.graph->audio()->format();
      const std::int64_t target_sample =
          flush_tail ? audio_end_sample
                     : std::min(audio_end_sample, core::time_to_sample(target_ts, afmt.sample_rate));
      return detail::pump_audio_range(*run.graph->audio(), audio_next_sample, target_sample,
                                      run.run_epoch, epochs_.view(), cancel_requested_, flush_tail);
    };

    // 6. 音视频主编码循环。
    core::Status run_error{};
    if (run.has_video) {
      run_error = run_video_export_phase(
          run, *video_encoder, muxer, mux_mutex, target_w, target_h, video_stream_idx,
          export_fps, total_frames, committed_video_frames,
          [&](std::chrono::nanoseconds target_ts) {
            return pump_audio_until(target_ts, /*flush_tail=*/false);
          });
    } else if (run.has_audio) {
      const core::AudioFormat afmt = run.graph->audio()->format();
      detail::AudioPumpProgress prog{
          afmt.sample_rate, run.export_in, run.export_out,
          [this](std::chrono::nanoseconds pts, double progress, bool has_progress) {
            report_audio_progress(pts, progress, has_progress);
          }};
      run_error = detail::pump_audio_range(*run.graph->audio(), audio_next_sample, audio_end_sample,
                                           run.run_epoch, epochs_.view(), cancel_requested_,
                                           /*flush_tail=*/true, &prog);
    }

    // 7. 尾部排空：补齐剩余音频 -> 响度限幅尾帧排空 -> 视频/音频编码器 flush -> write_trailer -> close -> 原子重命名。
    if (run_error.ok() && run.has_audio) {
      run_error = pump_audio_until(run.export_out, /*flush_tail=*/true);
      if (run_error.ok() && audio_committer != nullptr) {
        core::TokenContext flush_ctx{};
        flush_ctx.epoch = run.run_epoch;
        flush_ctx.output_kind = core::OutputKind::export_;
        run_error = audio_committer->flush(flush_ctx);
      }
    }
    if (run_error.ok() && run.has_video) {
      run_error = video_encoder->flush();
      if (run_error.ok()) {
        run_error = drain_encoder_to_muxer(
            [&] { return core::sync_wait(video_encoder->retrieve_packet()); }, muxer,
            video_stream_idx, /*stop_on_eof=*/true);
      }
    }
    if (run_error.ok() && run.has_audio) {
      run_error = audio_encoder->flush();
      if (run_error.ok()) {
        run_error = drain_encoder_to_muxer([&] { return audio_encoder->next_packet(); }, muxer,
                                           audio_stream_idx, /*stop_on_eof=*/true);
      }
    }

    // 卸下导出 Sink（保留底层热解码器与 Reader），销毁编码器前先完成封装收尾。
    audio_sink_guard.detach();
    run.graph->video().detach_sink();

    if (run_error.ok()) {
      run_error = muxer.write_trailer();
    }
    // 严格先 close 释放文件句柄再重命名/清理，防止 Windows ERROR_SHARING_VIOLATION。
    muxer.close();
    video_encoder.reset();
    audio_encoder.reset();

    if (run_error.ok() && !cancel_requested_.load(std::memory_order_acquire)) {
      const core::Status replaced = atomic_replace_file(run.staged_path, run.output_path);
      if (replaced.ok()) {
        staged_guard.disarm();
        std::error_code ec;
        const std::uint64_t final_bytes =
            static_cast<std::uint64_t>(std::filesystem::file_size(run.output_path, ec));
        return detail::WavExportResult{ExportState::completed, {}, final_bytes};
      }
      run_error = replaced;
    }

    // 取消或失败回滚：彻底删除 .part 临时文件，绝不污染原目标路径。
    staged_guard.cleanup();
    const ExportState final_state =
        (run_error.error() == core::ErrorCode::cancelled ||
         cancel_requested_.load(std::memory_order_acquire))
            ? ExportState::cancelled
            : ExportState::failed;
    return detail::WavExportResult{
        final_state, final_state == ExportState::cancelled ? core::ErrorCode::cancelled : run_error,
        0};
  }

  void run_export() {
    const RunContext run = capture_run_context();

    // 1. 解析目标输出尺寸并配置视频编码器（如启用视频）：优先走 BackendRegistry 平台硬编，
    // 不可用且 allow_software_fallback=true 时无感回落 FFmpeg 许可分流软编。
    std::uint32_t target_w = 0;
    std::uint32_t target_h = 0;
    std::unique_ptr<hal::IVideoEncoder> video_encoder;
    std::string active_video_backend;
    if (run.has_video) {
      if (const core::Status st =
              setup_video_encoder(run, target_w, target_h, active_video_backend, video_encoder);
          !st.ok()) {
        finish_with(ExportState::failed, st);
        return;
      }
    }

    // 2. 分流纯音频 WAV 直写路径与通用封装路径；两者均在返回前完成句柄关闭与 .part 清理。
    detail::WavExportResult res;
    if (!run.has_video && run.has_audio && run.config.container.format == "wav") {
      res = detail::run_wav_export(detail::WavExportContext{
          *run.graph,
          run.config,
          run.output_path,
          run.staged_path,
          run.export_in,
          run.export_out,
          run.run_epoch,
          epochs_.view(),
          cancel_requested_,
          [this](std::string_view backend) {
            ExportSnapshot init_snap = snapshot();
            init_snap.active_audio_backend = std::string(backend);
            notify_progress(init_snap);
          },
          [this](std::chrono::nanoseconds pts, double progress, bool has_progress) {
            report_audio_progress(pts, progress, has_progress);
          },
      });
    } else {
      res = run_muxed_export(run, std::move(video_encoder), target_w, target_h,
                             std::move(active_video_backend));
    }
    finish_with(res.state, res.error, res.bytes_written,
                /*force_complete_progress=*/res.state == ExportState::completed);
  }

  mutable std::mutex mutex_;
  std::shared_ptr<EditorRuntime> runtime_;
  std::shared_ptr<EditorPipeline> graph_;
  EditorContent content_;
  ExportConfig config_;
  std::chrono::nanoseconds export_in_{0};
  std::chrono::nanoseconds export_out_{0};
  std::uint64_t epoch_ = 1;
  bool active_ = false;
  core::EpochSource epochs_{1};
  std::atomic<bool> cancel_requested_{false};
  ExportSnapshot snapshot_{};
  ProgressCallback progress_callback_;
  std::thread worker_;
};

YACutExporter::YACutExporter() : impl_(std::make_unique<Impl>()) {}

YACutExporter::~YACutExporter() = default;

void YACutExporter::set_progress_callback(ProgressCallback callback) {
  impl_->set_progress_callback(std::move(callback));
}

core::Status YACutExporter::start(ProgressCallback on_progress) {
  return impl_->start(std::move(on_progress));
}

core::Status YACutExporter::cancel() { return impl_->cancel(); }

core::Status YACutExporter::wait() { return impl_->wait(); }

ExportSnapshot YACutExporter::snapshot() const { return impl_->snapshot(); }

bool YACutExporter::active() const noexcept { return impl_->active(); }

bool YACutExporter::running() const noexcept { return impl_->running(); }

core::Status YACutExporter::activate(std::shared_ptr<EditorRuntime> runtime,
                                     std::shared_ptr<EditorPipeline> graph, EditorContent content,
                                     ExportConfig config, std::uint64_t epoch) {
  return impl_->activate(std::move(runtime), std::move(graph), std::move(content),
                         std::move(config), epoch);
}

core::Status YACutExporter::deactivate() { return impl_->deactivate(); }

}  // namespace yacut::editor
