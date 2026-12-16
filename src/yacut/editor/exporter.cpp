// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/exporter.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <span>
#include <string>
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
#include "yacut/editor/player_graph.hpp"
#include "yacut/ffmpeg/audio_encoder.hpp"
#include "yacut/ffmpeg/muxer.hpp"
#include "yacut/ffmpeg/sample_converter.hpp"
#include "yacut/ffmpeg/soft_video_encoder.hpp"
#include "yacut/hal/audio_encoder.hpp"
#include "yacut/hal/renderer.hpp"

namespace yacut::editor {
namespace {

constexpr std::size_t kExportAdmissionCapacity = 4;
constexpr std::int64_t kAudioBlockFrames = 1024;
constexpr std::chrono::nanoseconds kAudioInterleaveLead = std::chrono::milliseconds(200);

std::uint32_t align_even(std::uint32_t value) noexcept {
  if (value <= 2) {
    return 2;
  }
  return value & ~1U;
}

std::uint32_t round_to_even(double value) noexcept {
  if (!(value >= 2.0)) {
    return 2;
  }
  const auto rounded = static_cast<std::uint64_t>(std::llround(value / 2.0)) * 2ULL;
  return static_cast<std::uint32_t>(std::max<std::uint64_t>(2ULL, rounded));
}

bool resolve_target_dimensions(const ExportVideoOptions& video, std::uint32_t canvas_w,
                               std::uint32_t canvas_h, std::uint32_t& out_w,
                               std::uint32_t& out_h) noexcept {
  if (canvas_w == 0 || canvas_h == 0) {
    return false;
  }
  if (video.width == 0 && video.height == 0) {
    out_w = align_even(canvas_w);
    out_h = align_even(canvas_h);
    return true;
  }
  if (video.width > 0 && video.height == 0) {
    if (video.width < 2 || (video.width & 1U) != 0U) {
      return false;
    }
    out_w = video.width;
    out_h = round_to_even(static_cast<double>(video.width) * static_cast<double>(canvas_h) /
                          static_cast<double>(canvas_w));
    return true;
  }
  if (video.width == 0 && video.height > 0) {
    if (video.height < 2 || (video.height & 1U) != 0U) {
      return false;
    }
    out_h = video.height;
    out_w = round_to_even(static_cast<double>(video.height) * static_cast<double>(canvas_w) /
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

using detail::resample_bgra_frame;

std::filesystem::path make_staging_path(const std::filesystem::path& output_path) {
  static std::atomic<std::uint64_t> counter{0};
  const std::uint64_t seq = counter.fetch_add(1, std::memory_order_relaxed);
  std::filesystem::path staged = output_path;
  staged += ".mf_" + std::to_string(seq) + ".part";
  return staged;
}

using core::atomic_replace_file;

struct ExportTokenSignal {
  std::mutex mutex;
  std::condition_variable cv;
  std::size_t in_flight = 0;
  bool failed = false;
  core::Status failure_status{};
};

core::Task<void> run_export_video_token(std::shared_ptr<PlayerGraph> graph,
                                        std::shared_ptr<ExportTokenSignal> signal,
                                        core::VideoToken token,
                                        core::TokenAdmission::Slot slot) {
  const core::VideoResult result = co_await graph->video().execute(token);
  slot.release();
  // 在递减 in_flight 唤醒导出线程之前释放 PlayerGraph，避免 ~PlayerGraph() 在工作线程晚于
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

struct WavHeaderBuffer {
  std::uint8_t bytes[68]{};
  std::size_t size = 44;
};

bool should_use_wav_extensible(std::uint32_t channels, core::ChannelLayout requested_layout,
                               core::ChannelLayout effective_layout) noexcept {
  if (channels > 2U) {
    return true;
  }
  if (requested_layout.unspecified()) {
    return false;
  }
  return effective_layout.effective_mask() !=
         core::ChannelLayout::default_for_channels(channels).mask;
}

WavHeaderBuffer build_wav_header(std::uint32_t sample_rate, std::uint32_t channels,
                                 core::ChannelLayout layout, bool is_f32, bool extensible,
                                 std::uint64_t data_bytes) noexcept {
  WavHeaderBuffer hdr;
  const std::uint16_t bits = is_f32 ? 32U : 16U;
  const std::uint16_t ch_u16 = static_cast<std::uint16_t>(channels);
  const std::uint16_t block_align = static_cast<std::uint16_t>(channels * (bits / 8U));
  const std::uint32_t byte_rate = sample_rate * block_align;

  if (!extensible) {
    hdr.size = 44;
    const auto data_u32 = static_cast<std::uint32_t>(
        std::min<std::uint64_t>(data_bytes, 0xFFFFFFFFULL - 36ULL));
    const std::uint32_t riff_size = 36U + data_u32;
    const std::uint32_t fmt_size = 16U;
    const std::uint16_t fmt_tag = is_f32 ? 3U : 1U;  // 3=IEEE_FLOAT, 1=PCM
    std::memcpy(hdr.bytes + 0, "RIFF", 4);
    std::memcpy(hdr.bytes + 4, &riff_size, 4);
    std::memcpy(hdr.bytes + 8, "WAVE", 4);
    std::memcpy(hdr.bytes + 12, "fmt ", 4);
    std::memcpy(hdr.bytes + 16, &fmt_size, 4);
    std::memcpy(hdr.bytes + 20, &fmt_tag, 2);
    std::memcpy(hdr.bytes + 22, &ch_u16, 2);
    std::memcpy(hdr.bytes + 24, &sample_rate, 4);
    std::memcpy(hdr.bytes + 28, &byte_rate, 4);
    std::memcpy(hdr.bytes + 32, &block_align, 2);
    std::memcpy(hdr.bytes + 34, &bits, 2);
    std::memcpy(hdr.bytes + 36, "data", 4);
    std::memcpy(hdr.bytes + 40, &data_u32, 4);
  } else {
    hdr.size = 68;
    const auto data_u32 = static_cast<std::uint32_t>(
        std::min<std::uint64_t>(data_bytes, 0xFFFFFFFFULL - 60ULL));
    const std::uint32_t riff_size = 60U + data_u32;
    const std::uint32_t fmt_size = 40U;
    const std::uint16_t fmt_tag = 0xFFFEU;  // WAVE_FORMAT_EXTENSIBLE
    const std::uint16_t cb_size = 22U;
    const std::uint16_t valid_bits = bits;
    const std::uint32_t channel_mask =
        static_cast<std::uint32_t>(layout.effective_mask() & 0xFFFFFFFFULL);
    const std::uint8_t subformat[16] = {
        static_cast<std::uint8_t>(is_f32 ? 0x03U : 0x01U),
        0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
        0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71,
    };
    std::memcpy(hdr.bytes + 0, "RIFF", 4);
    std::memcpy(hdr.bytes + 4, &riff_size, 4);
    std::memcpy(hdr.bytes + 8, "WAVE", 4);
    std::memcpy(hdr.bytes + 12, "fmt ", 4);
    std::memcpy(hdr.bytes + 16, &fmt_size, 4);
    std::memcpy(hdr.bytes + 20, &fmt_tag, 2);
    std::memcpy(hdr.bytes + 22, &ch_u16, 2);
    std::memcpy(hdr.bytes + 24, &sample_rate, 4);
    std::memcpy(hdr.bytes + 28, &byte_rate, 4);
    std::memcpy(hdr.bytes + 32, &block_align, 2);
    std::memcpy(hdr.bytes + 34, &bits, 2);
    std::memcpy(hdr.bytes + 36, &cb_size, 2);
    std::memcpy(hdr.bytes + 38, &valid_bits, 2);
    std::memcpy(hdr.bytes + 40, &channel_mask, 4);
    std::memcpy(hdr.bytes + 44, subformat, 16);
    std::memcpy(hdr.bytes + 60, "data", 4);
    std::memcpy(hdr.bytes + 64, &data_u32, 4);
  }
  return hdr;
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

}  // namespace

ExportSize resolve_export_size(ResolutionPreset preset, std::uint32_t canvas_width,
                               std::uint32_t canvas_height) noexcept {
  if (canvas_width == 0 || canvas_height == 0) {
    return ExportSize{0, 0};
  }
  std::uint32_t short_edge = 0;
  switch (preset) {
    case ResolutionPreset::match_canvas:
      return ExportSize{align_even(canvas_width), align_even(canvas_height)};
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
    const std::uint32_t w = round_to_even(static_cast<double>(short_edge) *
                                          static_cast<double>(canvas_width) /
                                          static_cast<double>(canvas_height));
    return ExportSize{w, short_edge};
  }
  const std::uint32_t h = round_to_even(static_cast<double>(short_edge) *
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

  core::Status activate(std::shared_ptr<EditorRuntime> runtime, std::shared_ptr<PlayerGraph> graph,
                        PlayerContent content, ExportConfig config, std::uint64_t epoch) {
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
      const core::RationalFps video_fps = config.video.fps.value_or(runtime->clock.fps());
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
    std::shared_ptr<PlayerGraph> graph;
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
    std::shared_ptr<PlayerGraph> graph;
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

  void run_export() {
    std::shared_ptr<EditorRuntime> runtime;
    std::shared_ptr<PlayerGraph> graph;
    PlayerContent content;
    ExportConfig config;
    std::chrono::nanoseconds export_in{0};
    std::chrono::nanoseconds export_out{0};
    std::uint64_t base_epoch = 1;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      runtime = runtime_;
      graph = graph_;
      content = content_;
      config = config_;
      export_in = export_in_;
      export_out = export_out_;
      base_epoch = epoch_;
    }

    const std::chrono::nanoseconds export_duration = export_out - export_in;
    const std::filesystem::path output_path(config.output_path);
    const std::filesystem::path staged_path = make_staging_path(output_path);
    if (output_path.has_parent_path()) {
      std::error_code ec;
      std::filesystem::create_directories(output_path.parent_path(), ec);
    }

    const std::uint64_t run_epoch = std::max<std::uint64_t>(base_epoch, epochs_.current() + 1);
    while (epochs_.current() < run_epoch) {
      epochs_.advance();
    }

    // 1. 解析目标输出尺寸并配置视频编码器（如启用视频）：优先走 BackendRegistry 平台硬编，
    // 不可用且 allow_software_fallback=true 时无感回落 FFmpeg 许可分流软编。
    const bool has_video = config.video.enabled;
    std::uint32_t target_w = 0;
    std::uint32_t target_h = 0;
    std::unique_ptr<hal::IVideoEncoder> video_encoder;
    std::string active_video_backend;

    if (has_video) {
      if (!resolve_target_dimensions(config.video, content.canvas_width, content.canvas_height,
                                     target_w, target_h)) {
        finish_with(ExportState::failed, core::ErrorCode::invalid_argument);
        return;
      }
      hal::VideoEncoderConfig enc_cfg;
      enc_cfg.codec = config.video.codec;
      enc_cfg.width = target_w;
      enc_cfg.height = target_h;
      const core::RationalFps video_fps = config.video.fps.value_or(runtime->clock.fps());
      enc_cfg.fps_numerator = video_fps.num;
      enc_cfg.fps_denominator = video_fps.den;
      enc_cfg.bitrate = config.video.rate_control.target_bitrate_bps;
      enc_cfg.max_bitrate = config.video.rate_control.max_bitrate_bps;
      enc_cfg.input_color = config.video.color;
      enc_cfg.hdr_metadata = config.video.hdr_metadata;
      enc_cfg.profile = config.video.profile;
      enc_cfg.speed_preset = config.video.speed_preset;
      enc_cfg.rate_control = config.video.rate_control.mode;
      enc_cfg.quality_preset = config.video.rate_control.quality_preset;
      enc_cfg.quality = config.video.rate_control.quality;
      enc_cfg.keyframe_interval = config.video.keyframe_interval;
      enc_cfg.max_b_frames = config.video.max_b_frames;
      enc_cfg.closed_gop = config.video.closed_gop;

      core::Status enc_status;
      video_encoder = create_configured_video_encoder(runtime->backends, config.video, enc_cfg,
                                                      enc_status);
      if (!video_encoder || !enc_status.ok()) {
        finish_with(ExportState::failed,
                    enc_status.ok() ? core::Status(core::ErrorCode::unsupported_format)
                                    : enc_status);
        return;
      }
      active_video_backend = std::string(video_encoder->backend_name());
    }

    // 2. 配置音频编码器（当启用音频且草稿存在有效音轨时）。
    const bool has_audio =
        config.audio.enabled && graph->audio() != nullptr && graph->audio()->has_tracks();

    // 2a. 纯音频 WAV（PCM s16le / f32le）直写路径：支持任意采样率/声道布局（>2ch 或自定义布局写 WAVEFORMATEXTENSIBLE）。
    if (!has_video && has_audio && config.container.format == "wav") {
      if (!config.audio.channel_layout.unspecified() && !config.audio.channel_layout.valid()) {
        finish_with(ExportState::failed, core::ErrorCode::invalid_argument);
        return;
      }
      const bool use_f32 = (config.audio.codec == AudioExportCodec::pcm_f32le);
      const core::AudioFormat afmt = graph->audio()->format();
      const std::uint32_t out_rate =
          config.audio.sample_rate > 0 ? config.audio.sample_rate : afmt.sample_rate;
      const core::ChannelLayout out_layout =
          config.audio.channel_layout.valid()
              ? config.audio.channel_layout
              : core::ChannelLayout::default_for_channels(
                    config.audio.channel_count > 0 ? config.audio.channel_count
                                                   : afmt.channel_count);
      const std::uint32_t out_ch = out_layout.channels;
      const bool use_extensible =
          should_use_wav_extensible(out_ch, config.audio.channel_layout, out_layout);

      ffmpeg::SampleConverter converter;
      if (const core::Status conv_ok = converter.configure(
              ffmpeg::SampleFormat::f32_interleaved, afmt.sample_rate, afmt.effective_layout(),
              ffmpeg::SampleFormat::f32_interleaved, out_rate, out_layout);
          !conv_ok.ok()) {
        finish_with(ExportState::failed, conv_ok);
        return;
      }

      std::ofstream wav(staged_path, std::ios::binary | std::ios::trunc);
      if (!wav) {
        finish_with(ExportState::failed, core::ErrorCode::container_open_failed);
        return;
      }
      // 预留 44 字节标准 RIFF/WAV 头或 68 字节 WAVEFORMATEXTENSIBLE 头，写完后回填长度。
      const WavHeaderBuffer placeholder_hdr =
          build_wav_header(out_rate, out_ch, out_layout, use_f32, use_extensible, 0);
      wav.write(reinterpret_cast<const char*>(placeholder_hdr.bytes),
                static_cast<std::streamsize>(placeholder_hdr.size));

      std::uint64_t data_bytes = 0;
      struct WavCommitter final : public core::IAudioCommitter {
        ffmpeg::SampleConverter& conv;
        std::ofstream& out;
        std::uint32_t out_channels;
        bool f32;
        std::uint64_t& written_bytes;
        std::vector<float> resampled;
        std::vector<std::int16_t> pcm16;

        WavCommitter(ffmpeg::SampleConverter& c, std::ofstream& o, std::uint32_t ch, bool is_f32,
                     std::uint64_t& wb)
            : conv(c), out(o), out_channels(ch), f32(is_f32), written_bytes(wb) {}

        core::Status commit(const core::AudioRequest&, std::span<const float> interleaved_pcm,
                            std::size_t frames) override {
          if (frames == 0 || interleaved_pcm.empty()) {
            return {};
          }
          const std::size_t max_out = std::max<std::size_t>(conv.max_output_frames(frames), 1U);
          resampled.resize(max_out * out_channels);
          core::Expected<std::size_t> got = conv.convert(interleaved_pcm, frames, resampled, max_out);
          if (!got) {
            return got.error();
          }
          const std::size_t total_samples = got.value() * out_channels;
          if (total_samples == 0) {
            return {};
          }
          if (f32) {
            const std::size_t bytes = total_samples * sizeof(float);
            out.write(reinterpret_cast<const char*>(resampled.data()),
                      static_cast<std::streamsize>(bytes));
            written_bytes += bytes;
          } else {
            pcm16.resize(total_samples);
            for (std::size_t i = 0; i < total_samples; ++i) {
              const float clamped = std::clamp(resampled[i], -1.0F, 1.0F);
              pcm16[i] = static_cast<std::int16_t>(std::lrint(clamped * 32767.0F));
            }
            const std::size_t bytes = total_samples * sizeof(std::int16_t);
            out.write(reinterpret_cast<const char*>(pcm16.data()),
                      static_cast<std::streamsize>(bytes));
            written_bytes += bytes;
          }
          return out.good() ? core::Status{} : core::Status(core::ErrorCode::container_write_failed);
        }
      };

      WavCommitter wav_committer(converter, wav, out_ch, use_f32, data_bytes);
      if (const core::Status attached = graph->audio()->attach_offline_sink(wav_committer);
          !attached.ok()) {
        wav.close();
        std::error_code ec;
        std::filesystem::remove(staged_path, ec);
        finish_with(ExportState::failed, attached);
        return;
      }
      if (const core::Status synced = graph->barrier().run(run_epoch, export_in); !synced.ok()) {
        graph->audio()->detach_sink();
        wav.close();
        std::error_code ec;
        std::filesystem::remove(staged_path, ec);
        finish_with(ExportState::failed, synced);
        return;
      }

      {
        ExportSnapshot init_snap = snapshot();
        init_snap.active_audio_backend = use_f32 ? "pcm_wav_f32le" : "pcm_wav_s16le";
        notify_progress(init_snap);
      }

      const std::int64_t end_sample = core::time_to_sample(export_out, afmt.sample_rate);
      std::int64_t cur_sample = core::time_to_sample(export_in, afmt.sample_rate);
      core::Status wav_err{};
      while (cur_sample < end_sample) {
        if (cancel_requested_.load(std::memory_order_acquire)) {
          wav_err = core::ErrorCode::cancelled;
          break;
        }
        const std::int64_t count = std::min<std::int64_t>(kAudioBlockFrames, end_sample - cur_sample);
        core::AudioRequest req = graph->audio()->make_request(
            core::SampleRange{cur_sample, count}, run_epoch, epochs_.view(), 1.0, 1.0F, false);
        const core::AudioResult res = core::sync_wait(graph->audio()->execute(req));
        if (res.status == core::ExecStatus::cancelled) {
          wav_err = core::ErrorCode::cancelled;
          break;
        }
        if (res.status == core::ExecStatus::failed) {
          wav_err = core::ErrorCode::audio_encode_failed;
          break;
        }
        cur_sample += count;
        ExportSnapshot snap = snapshot();
        snap.exported_pts = std::min(core::sample_to_time(cur_sample, afmt.sample_rate), export_out);
        if (export_duration.count() > 0) {
          snap.progress = std::clamp(static_cast<double>((snap.exported_pts - export_in).count()) /
                                         static_cast<double>(export_duration.count()),
                                     0.0, 0.99);
        }
        notify_progress(snap);
      }

      graph->audio()->detach_sink();
      if (wav_err.ok()) {
        const WavHeaderBuffer final_hdr =
            build_wav_header(out_rate, out_ch, out_layout, use_f32, use_extensible, data_bytes);
        wav.seekp(0, std::ios::beg);
        wav.write(reinterpret_cast<const char*>(final_hdr.bytes),
                  static_cast<std::streamsize>(final_hdr.size));
        wav.flush();
        if (!wav.good()) {
          wav_err = core::ErrorCode::container_write_failed;
        }
      }
      wav.close();

      if (wav_err.ok() && !cancel_requested_.load(std::memory_order_acquire)) {
        const core::Status replaced = atomic_replace_file(staged_path, output_path);
        if (replaced.ok()) {
          std::error_code ec;
          const std::uint64_t final_bytes =
              static_cast<std::uint64_t>(std::filesystem::file_size(output_path, ec));
          finish_with(ExportState::completed, {}, final_bytes, /*force_complete_progress=*/true);
          return;
        }
        wav_err = replaced;
      }
      std::error_code ec;
      std::filesystem::remove(staged_path, ec);
      if (cancel_requested_.load(std::memory_order_acquire) ||
          wav_err.error() == core::ErrorCode::cancelled) {
        finish_with(ExportState::cancelled, core::ErrorCode::cancelled);
      } else {
        finish_with(ExportState::failed, wav_err);
      }
      return;
    }

    std::unique_ptr<hal::IAudioEncoder> audio_encoder;
    hal::AudioStreamParams audio_stream_params{};
    std::string active_audio_backend;
    std::uint32_t audio_out_rate = 0;
    core::ChannelLayout audio_out_layout{};
    if (has_audio) {
      if (!config.audio.channel_layout.unspecified() && !config.audio.channel_layout.valid()) {
        finish_with(ExportState::failed, core::ErrorCode::invalid_argument);
        return;
      }
      const core::AudioFormat afmt = graph->audio()->format();
      audio_out_rate =
          config.audio.sample_rate > 0 ? config.audio.sample_rate : afmt.sample_rate;
      audio_out_layout =
          config.audio.channel_layout.valid()
              ? config.audio.channel_layout
              : core::ChannelLayout::default_for_channels(
                    config.audio.channel_count > 0 ? config.audio.channel_count
                                                   : afmt.channel_count);

      hal::AudioEncoderConfig a_cfg;
      a_cfg.codec = to_hal_audio_codec(config.audio.codec);
      a_cfg.sample_rate = audio_out_rate;
      a_cfg.channel_count = audio_out_layout.channels;
      a_cfg.channel_layout = audio_out_layout;
      a_cfg.bitrate = config.audio.bitrate_bps;

      core::Status a_status{};
      audio_encoder =
          create_configured_audio_encoder(runtime->backends, config.audio, a_cfg, a_status);
      if (!audio_encoder || !a_status.ok()) {
        finish_with(ExportState::failed,
                    a_status.ok() ? core::Status(core::ErrorCode::audio_encode_config_unsupported)
                                  : a_status);
        return;
      }
      active_audio_backend = std::string(audio_encoder->backend_name());
      core::Expected<hal::AudioStreamParams> params = audio_encoder->stream_params();
      if (!params) {
        finish_with(ExportState::failed, params.error());
        return;
      }
      audio_stream_params = params.value();
    }

    // 3. 装配封装器并打开同目录 .part 临时文件。
    std::vector<hal::StreamParams> streams;
    std::uint8_t video_stream_idx = 0;
    std::uint8_t audio_stream_idx = 0;
    if (has_video) {
      video_stream_idx = static_cast<std::uint8_t>(streams.size());
      hal::StreamParams vp;
      vp.kind = hal::StreamKind::video;
      vp.video = video_encoder->stream_params();
      streams.push_back(vp);
    }
    if (has_audio) {
      audio_stream_idx = static_cast<std::uint8_t>(streams.size());
      hal::StreamParams ap;
      ap.kind = hal::StreamKind::audio;
      ap.audio = audio_stream_params;
      streams.push_back(ap);
    }
    if (streams.empty()) {
      finish_with(ExportState::failed, core::ErrorCode::invalid_argument);
      return;
    }

    ffmpeg::Muxer muxer;
    std::string mux_format = config.container.format;
    if (mux_format == "mkv") {
      mux_format = "matroska";
    }
    const bool is_mp4_family =
        (mux_format == "mp4" || mux_format == "mov" || mux_format == "m4a");
    hal::MuxOptions mux_opts;
    mux_opts.interleave = true;
    mux_opts.fast_start = config.container.fast_start && is_mp4_family;
    mux_opts.metadata = config.container.metadata;
    if (const core::Status opened = muxer.open(staged_path.string(), mux_format, streams, mux_opts);
        !opened.ok()) {
      std::error_code ec;
      std::filesystem::remove(staged_path, ec);
      finish_with(ExportState::failed, opened);
      return;
    }
    if (const core::Status header = muxer.write_header(); !header.ok()) {
      muxer.close();
      std::error_code ec;
      std::filesystem::remove(staged_path, ec);
      finish_with(ExportState::failed, header);
      return;
    }

    // 4. 经 EpochBarrier 复位复用的解码器与 Reader 到 export_in，不重建硬解会话。
    if (const core::Status synced = graph->barrier().run(run_epoch, export_in); !synced.ok()) {
      muxer.close();
      std::error_code ec;
      std::filesystem::remove(staged_path, ec);
      finish_with(ExportState::failed, synced);
      return;
    }

    // 5. 准备编码前重采样缓冲池、CFR 黑底帧池与音视频提交器。
    std::mutex mux_mutex;
    std::uint64_t committed_video_frames = 0;

    const core::RationalFps export_fps = config.video.fps.value_or(runtime->clock.fps());
    core::FixedIntervalClock export_clock(export_fps);
    std::uint64_t total_frames = 0;
    if (has_video) {
      while (export_clock.timestamp(total_frames) < export_duration) {
        ++total_frames;
      }
      if (total_frames == 0) {
        total_frames = 1;
      }
    }

    {
      ExportSnapshot init_snap = snapshot();
      init_snap.total_frames = total_frames;
      init_snap.active_video_backend = active_video_backend;
      init_snap.active_audio_backend = active_audio_backend;
      notify_progress(init_snap);
    }

    // 音频提交器（由 OfflineAudioSink 回调）：必要时先重采样/重映射声道布局 -> 音频编码 -> 串行写盘。
    struct AudioCommitter final : public core::IAudioCommitter {
      hal::IAudioEncoder& encoder;
      ffmpeg::Muxer& mux;
      std::mutex& mux_mtx;
      std::uint8_t stream_idx = 0;
      bool need_convert = false;
      std::uint32_t out_channels = 2;
      ffmpeg::SampleConverter converter;
      std::vector<float> resampled;

      AudioCommitter(hal::IAudioEncoder& enc, ffmpeg::Muxer& m, std::mutex& mtx, std::uint8_t idx,
                     std::uint32_t out_ch)
          : encoder(enc), mux(m), mux_mtx(mtx), stream_idx(idx), out_channels(out_ch) {}

      core::Status configure_converter(const core::AudioFormat& in_fmt, std::uint32_t out_rate,
                                       core::ChannelLayout out_layout) {
        const core::ChannelLayout in_layout = in_fmt.effective_layout();
        if (in_fmt.sample_rate == out_rate && in_fmt.channel_count == out_layout.channels &&
            in_layout.effective_mask() == out_layout.effective_mask()) {
          need_convert = false;
          return {};
        }
        need_convert = true;
        return converter.configure(ffmpeg::SampleFormat::f32_interleaved, in_fmt.sample_rate,
                                   in_layout, ffmpeg::SampleFormat::f32_interleaved, out_rate,
                                   out_layout);
      }

      core::Status commit(const core::AudioRequest& req, std::span<const float> interleaved_pcm,
                          std::size_t frames) override {
        if (frames == 0 || interleaved_pcm.empty()) {
          return {};
        }
        std::span<const float> to_encode = interleaved_pcm;
        std::size_t encode_frames = frames;
        if (need_convert) {
          const std::size_t max_out =
              std::max<std::size_t>(converter.max_output_frames(frames), 1U);
          resampled.resize(max_out * static_cast<std::size_t>(out_channels));
          core::Expected<std::size_t> got =
              converter.convert(interleaved_pcm, frames, resampled, max_out);
          if (!got) {
            return got.error();
          }
          if (got.value() == 0) {
            return {};
          }
          encode_frames = got.value();
          to_encode = std::span<const float>(
              resampled.data(), encode_frames * static_cast<std::size_t>(out_channels));
        }
        if (const core::Status st = encoder.submit(to_encode, encode_frames, req.context);
            !st.ok()) {
          return st;
        }
        for (;;) {
          core::Expected<hal::EncodedPacket> pkt = encoder.next_packet(req.context);
          if (!pkt) {
            if (pkt.error() == core::ErrorCode::not_ready) {
              break;
            }
            return pkt.error();
          }
          pkt.value().stream_index = stream_idx;
          std::lock_guard<std::mutex> lock(mux_mtx);
          if (const core::Status written = mux.submit_packet(pkt.value()); !written.ok()) {
            return written;
          }
        }
        return {};
      }
    };

    std::unique_ptr<AudioCommitter> audio_committer;
    struct AudioSinkDetachGuard {
      PlayerGraph* graph = nullptr;
      bool armed = false;
      void detach() noexcept {
        if (armed && graph != nullptr && graph->audio() != nullptr) {
          graph->audio()->detach_sink();
          armed = false;
        }
      }
      ~AudioSinkDetachGuard() { detach(); }
    } audio_sink_guard{graph.get(), false};
    std::int64_t audio_next_sample = 0;
    std::int64_t audio_end_sample = 0;
    if (has_audio) {
      const core::AudioFormat afmt = graph->audio()->format();
      audio_committer = std::make_unique<AudioCommitter>(*audio_encoder, muxer, mux_mutex,
                                                         audio_stream_idx, audio_out_layout.channels);
      if (const core::Status conv_ok =
              audio_committer->configure_converter(afmt, audio_out_rate, audio_out_layout);
          !conv_ok.ok()) {
        muxer.close();
        std::error_code ec;
        std::filesystem::remove(staged_path, ec);
        finish_with(ExportState::failed, conv_ok);
        return;
      }
      if (const core::Status attached = graph->audio()->attach_offline_sink(*audio_committer);
          !attached.ok()) {
        muxer.close();
        std::error_code ec;
        std::filesystem::remove(staged_path, ec);
        finish_with(ExportState::failed, attached);
        return;
      }
      audio_sink_guard.armed = true;
      audio_next_sample = core::time_to_sample(export_in, afmt.sample_rate);
      audio_end_sample = core::time_to_sample(export_out, afmt.sample_rate);
    }

    auto pump_audio_until = [&](std::chrono::nanoseconds target_ts,
                                bool flush_tail = false) -> core::Status {
      if (!has_audio) {
        return {};
      }
      const core::AudioFormat afmt = graph->audio()->format();
      const std::int64_t target_sample =
          flush_tail ? audio_end_sample
                     : std::min(audio_end_sample, core::time_to_sample(target_ts, afmt.sample_rate));
      while (audio_next_sample < target_sample) {
        if (cancel_requested_.load(std::memory_order_acquire)) {
          return core::ErrorCode::cancelled;
        }
        const std::int64_t remaining = target_sample - audio_next_sample;
        // AAC 编码器要求非末帧必须严格满 1024 样本；未到尾部冲刷前不提交不足一块的零头。
        if (!flush_tail && remaining < kAudioBlockFrames) {
          break;
        }
        const std::int64_t count = std::min<std::int64_t>(kAudioBlockFrames, remaining);
        core::AudioRequest req = graph->audio()->make_request(
            core::SampleRange{audio_next_sample, count}, run_epoch, epochs_.view(), 1.0, 1.0F,
            false);
        const core::AudioResult res = core::sync_wait(graph->audio()->execute(req));
        if (res.status == core::ExecStatus::cancelled) {
          return core::ErrorCode::cancelled;
        }
        if (res.status == core::ExecStatus::failed) {
          return core::ErrorCode::audio_encode_failed;
        }
        audio_next_sample += count;
      }
      return {};
    };

    core::Status run_error{};

    if (has_video) {
      // 编码前重采样缓冲池、GPU YUV（NV12 / 10-bit P010）直出回读缓冲池与 CFR 黑底帧池。
      const bool prefer_10bit_yuv =
          (config.video.color.bit_depth == hal::BitDepth::bit10 ||
           config.video.codec == hal::VideoCodec::prores ||
           config.video.profile == hal::VideoProfile::hevc_main10);
      const hal::PixelFormat yuv_readback_fmt =
          prefer_10bit_yuv ? hal::PixelFormat::p010 : hal::PixelFormat::nv12;
      const hal::PixelFormat platform_export_fmt =
          (config.video.codec == hal::VideoCodec::prores)
              ? hal::PixelFormat::p210
              : (prefer_10bit_yuv ? hal::PixelFormat::p010 : hal::PixelFormat::nv12);
      core::FrameBufferPool resample_pool(
          cpu_texture_traits(target_w, target_h, hal::PixelFormat::bgra8, false), 2);
      core::FrameBufferPool yuv_pool(
          cpu_texture_traits(target_w, target_h, yuv_readback_fmt, false), 2);
      core::FrameBufferPool black_pool(
          cpu_texture_traits(content.canvas_width, content.canvas_height, hal::PixelFormat::bgra8,
                             true),
          2);

      struct VideoCommitter final : public core::IFrameCommitter {
        Impl& owner;
        hal::IGpuContext& gpu_ctx;
        hal::IVideoEncoder& encoder;
        ffmpeg::Muxer& mux;
        std::mutex& mux_mtx;
        core::FrameBufferPool& resample_pool;
        core::FrameBufferPool& yuv_pool;
        hal::PixelFormat yuv_readback_fmt;
        hal::PixelFormat platform_export_fmt;
        hal::ColorInfo export_color;
        std::uint32_t target_w;
        std::uint32_t target_h;
        core::FillMode fill_mode;
        std::uint8_t stream_idx;
        std::chrono::nanoseconds export_in;
        std::chrono::nanoseconds export_duration;
        hal::ExportVideoTimeBase video_tb;
        std::uint64_t total_frames;
        std::uint64_t& committed_frames;
        std::vector<std::uint8_t> readback_scratch;
        bool prefer_platform_export = true;
        bool prefer_yuv_readback = true;

        VideoCommitter(Impl& o, hal::IGpuContext& ctx, hal::IVideoEncoder& enc,
                       ffmpeg::Muxer& m, std::mutex& mtx, core::FrameBufferPool& rp,
                       core::FrameBufferPool& yp, hal::PixelFormat yfmt, hal::PixelFormat pfmt,
                       hal::ColorInfo ec, std::uint32_t tw, std::uint32_t th, core::FillMode fm,
                       std::uint8_t idx, std::chrono::nanoseconds in_ts,
                       std::chrono::nanoseconds dur, hal::ExportVideoTimeBase tb,
                       std::uint64_t total, std::uint64_t& cframes)
            : owner(o),
              gpu_ctx(ctx),
              encoder(enc),
              mux(m),
              mux_mtx(mtx),
              resample_pool(rp),
              yuv_pool(yp),
              yuv_readback_fmt(yfmt),
              platform_export_fmt(pfmt),
              export_color(ec),
              target_w(tw),
              target_h(th),
              fill_mode(fm),
              stream_idx(idx),
              export_in(in_ts),
              export_duration(dur),
              video_tb(tb),
              total_frames(total),
              committed_frames(cframes),
              prefer_platform_export(enc.accepts_platform_buffer()) {}

        core::Status commit(const core::VideoToken& token, const core::FrameRef& frame) override {
          if (owner.cancel_requested_.load(std::memory_order_acquire)) {
            return core::ErrorCode::cancelled;
          }
          const auto* src_tex = frame.as<hal::GpuTexture>();
          if (src_tex == nullptr || src_tex->native_texture == nullptr) {
            return core::ErrorCode::invalid_argument;
          }

          core::FrameRef to_encode = frame;
          const bool need_readback = (src_tex->kind != hal::TextureKind::cpu_buffer);
          const bool same_size = (src_tex->width == target_w && src_tex->height == target_h);
          bool tried_platform_export = false;

          if (need_readback && same_size) {
            bool prepared = false;
            if (prefer_platform_export) {
              auto exported =
                  gpu_ctx.export_platform_buffer(frame, platform_export_fmt, export_color);
              if (exported) {
                to_encode = std::move(exported.value());
                prepared = true;
                tried_platform_export = true;
              } else if (exported.error() == core::ErrorCode::unsupported_format) {
                prefer_platform_export = false;
              } else {
                return exported.error();
              }
            }
            if (!prepared && prefer_yuv_readback) {
              core::BufferHandle yuv_handle = yuv_pool.acquire();
              if (!yuv_handle.valid()) {
                return core::ErrorCode::encode_failed;
              }
              auto* yuv_tex = hal::texture_storage_cast<ExportCpuTexture>(yuv_handle.data());
              yuv_tex->format = yuv_readback_fmt;
              const bool is_p010 = (yuv_readback_fmt == hal::PixelFormat::p010);
              const std::size_t sample_bytes = is_p010 ? 2U : 1U;
              const std::size_t y_stride = static_cast<std::size_t>(target_w) * sample_bytes;
              const std::size_t uv_stride =
                  static_cast<std::size_t>((target_w + 1U) / 2U) * 2U * sample_bytes;
              std::uint8_t* y_ptr = yuv_tex->pixels.data();
              std::uint8_t* uv_ptr = y_ptr + y_stride * target_h;
              const hal::ReadbackTarget rb{y_ptr, y_stride, target_w, target_h, yuv_readback_fmt,
                                           uv_ptr, uv_stride, export_color};
              const core::Status st = gpu_ctx.readback(frame, rb);
              if (st.ok()) {
                to_encode = core::FrameRef(std::move(yuv_handle));
                prepared = true;
              } else if (st.error() == core::ErrorCode::unsupported_format) {
                prefer_yuv_readback = false;
              } else {
                return st;
              }
            }
            if (!prepared) {
              core::BufferHandle handle = resample_pool.acquire();
              if (!handle.valid()) {
                return core::ErrorCode::encode_failed;
              }
              auto* dst_tex = hal::texture_storage_cast<ExportCpuTexture>(handle.data());
              dst_tex->format = hal::PixelFormat::bgra8;
              const hal::ReadbackTarget rb{dst_tex->pixels.data(), 0, target_w, target_h,
                                           hal::PixelFormat::bgra8, nullptr, 0, export_color};
              if (const core::Status st = gpu_ctx.readback(frame, rb); !st.ok()) {
                return st;
              }
              to_encode = core::FrameRef(std::move(handle));
            }
          } else if (!same_size) {
            core::BufferHandle handle = resample_pool.acquire();
            if (!handle.valid()) {
              return core::ErrorCode::encode_failed;
            }
            auto* dst_tex = hal::texture_storage_cast<ExportCpuTexture>(handle.data());
            if (need_readback) {
              readback_scratch.resize(static_cast<std::size_t>(src_tex->width) * src_tex->height *
                                      4U);
              const hal::ReadbackTarget rb{readback_scratch.data(), 0, src_tex->width,
                                           src_tex->height, hal::PixelFormat::bgra8, nullptr, 0,
                                           export_color};
              if (const core::Status st = gpu_ctx.readback(frame, rb); !st.ok()) {
                return st;
              }
              dst_tex->format = hal::PixelFormat::bgra8;
              resample_bgra_frame(readback_scratch.data(), src_tex->width, src_tex->height,
                                  dst_tex->pixels.data(), target_w, target_h, fill_mode);
            } else {
              dst_tex->format = src_tex->format;
              resample_bgra_frame(static_cast<const std::uint8_t*>(src_tex->native_texture),
                                  src_tex->width, src_tex->height, dst_tex->pixels.data(), target_w,
                                  target_h, fill_mode);
            }
            to_encode = core::FrameRef(std::move(handle));
          }

          const std::chrono::nanoseconds rel_pts =
              std::max(std::chrono::nanoseconds::zero(), token.timeline_ts - export_in);
          const std::int64_t pts_ticks =
              static_cast<std::int64_t>(token.context.id) * video_tb.ticks_per_frame;
          core::Status sub =
              encoder.submit_frame_ticks(to_encode, pts_ticks, 1U, video_tb.timescale);
          if (!sub.ok() && tried_platform_export &&
              sub.error() == core::ErrorCode::unsupported_format) {
            // 若编码器在运行期拒绝该 platform_buffer 格式（如软件降级），自动关闭直通并回落读回。
            prefer_platform_export = false;
            return commit(token, frame);
          }
          if (!sub.ok()) {
            return sub;
          }
          for (;;) {
            core::Expected<hal::EncodedPacket> pkt = core::sync_wait(encoder.retrieve_packet());
            if (!pkt) {
              if (pkt.error() == core::ErrorCode::not_ready) {
                break;
              }
              return pkt.error();
            }
            pkt.value().stream_index = stream_idx;
            std::lock_guard<std::mutex> lock(mux_mtx);
            if (const core::Status written = mux.submit_packet(pkt.value()); !written.ok()) {
              return written;
            }
          }

          const std::uint64_t done_frames = ++committed_frames;

          ExportSnapshot snap = owner.snapshot();
          snap.committed_frames = done_frames;
          snap.exported_pts = token.timeline_ts;
          if (export_duration.count() > 0) {
            const double ratio = static_cast<double>(rel_pts.count()) /
                                 static_cast<double>(export_duration.count());
            // 编码期间封顶 0.99，确保 1.0 仅在 flush + write_trailer + 原子重命名成功后发出。
            snap.progress = std::clamp(ratio, 0.0, 0.99);
          }
          owner.notify_progress(snap);
          return {};
        }
      };

      const hal::ExportVideoTimeBase video_tb =
          hal::compute_export_video_time_base(export_fps.num, export_fps.den);
      VideoCommitter video_committer(*this, graph->renderer().context(), *video_encoder, muxer,
                                     mux_mutex, resample_pool, yuv_pool, yuv_readback_fmt,
                                     platform_export_fmt, config.video.color, target_w, target_h,
                                     config.video.fill_mode, video_stream_idx, export_in,
                                     export_duration, video_tb, total_frames,
                                     committed_video_frames);

      auto transparent_factory = [&black_pool]() -> core::FrameRef {
        core::BufferHandle handle = black_pool.acquire();
        return handle.valid() ? core::FrameRef(std::move(handle)) : core::FrameRef{};
      };

      if (const core::Status attached =
              graph->video().attach_export_sink(video_committer, transparent_factory);
          !attached.ok()) {
        muxer.close();
        std::error_code ec;
        std::filesystem::remove(staged_path, ec);
        finish_with(ExportState::failed, attached);
        return;
      }
      // 声明在 video_committer / black_pool / resample_pool 之后：无论正常离开或提前返回，
      // 均严格先 detach_sink() 再析构局部 committer 与缓冲池。
      struct VideoSinkDetachGuard {
        PlayerGraph* graph = nullptr;
        ~VideoSinkDetachGuard() {
          if (graph != nullptr) {
            graph->video().detach_sink();
          }
        }
      } video_sink_guard{graph.get()};

      // 空槽全速背压驱动：4 槽并发流水解码/合成，ExportSink 按 TokenId 保序送编码器。
      core::TokenAdmission admission(kExportAdmissionCapacity);
      auto signal = std::make_shared<ExportTokenSignal>();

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
        const auto cur_vpts = std::max(export_in, snapshot().exported_pts);
        if (const core::Status a_st =
                pump_audio_until(std::min(export_out, cur_vpts + kAudioInterleaveLead));
            !a_st.ok()) {
          run_error = a_st;
          break;
        }

        core::VideoToken token;
        token.context.id = issued;
        token.context.epoch = run_epoch;
        token.context.speed = 1.0;
        token.context.output_kind = core::OutputKind::export_;
        token.context.cancel = epochs_.view();
        token.context.clock = nullptr;
        token.context.late_drop_threshold = std::chrono::nanoseconds::zero();
        token.timeline_ts = export_in + export_clock.timestamp(issued);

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
            runtime->token,
            run_export_video_token(graph, signal, std::move(token), std::move(acquired).value()));
      }

      // 等待全部在途视频 Token 彻底排空（安全释放对 committer / encoder / pool 的引用）。
      if (!run_error.ok()) {
        epochs_.advance();
        graph->abort_in_flight(/*permanent=*/false);
      }
      {
        std::unique_lock<std::mutex> lock(signal->mutex);
        signal->cv.wait(lock, [&] { return signal->in_flight == 0; });
        if (run_error.ok() && signal->failed) {
          run_error = signal->failure_status;
        }
      }
    } else if (has_audio) {
      // 纯音频导出路径：顺序拉取整段音频并持续上报进度。
      const core::AudioFormat afmt = graph->audio()->format();
      while (audio_next_sample < audio_end_sample) {
        if (cancel_requested_.load(std::memory_order_acquire)) {
          run_error = core::ErrorCode::cancelled;
          break;
        }
        const std::int64_t count =
            std::min<std::int64_t>(kAudioBlockFrames, audio_end_sample - audio_next_sample);
        core::AudioRequest req = graph->audio()->make_request(
            core::SampleRange{audio_next_sample, count}, run_epoch, epochs_.view(), 1.0, 1.0F,
            false);
        const core::AudioResult res = core::sync_wait(graph->audio()->execute(req));
        if (res.status == core::ExecStatus::cancelled) {
          run_error = core::ErrorCode::cancelled;
          break;
        }
        if (res.status == core::ExecStatus::failed) {
          run_error = core::ErrorCode::audio_encode_failed;
          break;
        }
        audio_next_sample += count;
        const std::chrono::nanoseconds cur_ts =
            core::sample_to_time(audio_next_sample, afmt.sample_rate);
        ExportSnapshot snap = snapshot();
        snap.exported_pts = std::min(cur_ts, export_out);
        if (export_duration.count() > 0) {
          snap.progress = std::clamp(static_cast<double>((snap.exported_pts - export_in).count()) /
                                         static_cast<double>(export_duration.count()),
                                     0.0, 0.99);
        }
        notify_progress(snap);
      }
    }

    // 6. 尾部排空：补齐剩余音频 -> 视频/音频编码器 flush -> write_trailer -> close -> 原子重命名。
    if (run_error.ok() && has_audio) {
      run_error = pump_audio_until(export_out, /*flush_tail=*/true);
    }

    if (run_error.ok() && has_video) {
      if (const core::Status fl = video_encoder->flush(); !fl.ok()) {
        run_error = fl;
      } else {
        for (;;) {
          core::Expected<hal::EncodedPacket> pkt =
              core::sync_wait(video_encoder->retrieve_packet());
          if (!pkt) {
            if (pkt.error() == core::ErrorCode::container_eof ||
                pkt.error() == core::ErrorCode::not_ready) {
              break;
            }
            run_error = pkt.error();
            break;
          }
          pkt.value().stream_index = video_stream_idx;
          if (const core::Status written = muxer.submit_packet(pkt.value()); !written.ok()) {
            run_error = written;
            break;
          }
        }
      }
    }

    if (run_error.ok() && has_audio) {
      if (const core::Status fl = audio_encoder->flush(); !fl.ok()) {
        run_error = fl;
      } else {
        for (;;) {
          core::Expected<ffmpeg::EncodedPacket> pkt = audio_encoder->next_packet();
          if (!pkt) {
            if (pkt.error() == core::ErrorCode::container_eof ||
                pkt.error() == core::ErrorCode::not_ready) {
              break;
            }
            run_error = pkt.error();
            break;
          }
          pkt.value().stream_index = audio_stream_idx;
          if (const core::Status written = muxer.submit_packet(pkt.value()); !written.ok()) {
            run_error = written;
            break;
          }
        }
      }
    }

    // 卸下导出 Sink（保留底层热解码器与 Reader），销毁编码器前先完成封装收尾。
    audio_sink_guard.detach();
    graph->video().detach_sink();

    if (run_error.ok()) {
      run_error = muxer.write_trailer();
    }
    // 严格先 close 释放文件句柄再重命名/清理，防止 Windows ERROR_SHARING_VIOLATION。
    muxer.close();
    video_encoder.reset();
    audio_encoder.reset();

    if (run_error.ok() && !cancel_requested_.load(std::memory_order_acquire)) {
      const core::Status replaced = atomic_replace_file(staged_path, output_path);
      if (replaced.ok()) {
        std::error_code ec;
        const std::uint64_t final_bytes =
            static_cast<std::uint64_t>(std::filesystem::file_size(output_path, ec));
        finish_with(ExportState::completed, {}, final_bytes, /*force_complete_progress=*/true);
        return;
      }
      run_error = replaced;
    }

    // 取消或失败回滚：彻底删除 .part 临时文件，绝不污染原目标路径。
    std::error_code ec;
    std::filesystem::remove(staged_path, ec);
    const ExportState final_state =
        (run_error.error() == core::ErrorCode::cancelled ||
         cancel_requested_.load(std::memory_order_acquire))
            ? ExportState::cancelled
            : ExportState::failed;
    finish_with(final_state, final_state == ExportState::cancelled ? core::ErrorCode::cancelled
                                                                   : run_error);
  }

  mutable std::mutex mutex_;
  std::shared_ptr<EditorRuntime> runtime_;
  std::shared_ptr<PlayerGraph> graph_;
  PlayerContent content_;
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
                                         std::shared_ptr<PlayerGraph> graph, PlayerContent content,
                                         ExportConfig config, std::uint64_t epoch) {
  return impl_->activate(std::move(runtime), std::move(graph), std::move(content),
                         std::move(config), epoch);
}

core::Status YACutExporter::deactivate() { return impl_->deactivate(); }

}  // namespace yacut::editor
