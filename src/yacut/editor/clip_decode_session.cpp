// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/clip_decode_session.hpp"

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <span>
#include <utility>

#include "yacut/core/backend/backend_registry.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/executor/serial_executor.hpp"
#include "yacut/core/runtime/render_plan.hpp"
#include "yacut/editor/ops/ops.hpp"
#include "yacut/ffmpeg/display_orientation.hpp"
#include "yacut/ffmpeg/media_stream_reader.hpp"
#include "yacut/ffmpeg/soft_video_decoder.hpp"
#include "yacut/pipeline/clip_demuxer.hpp"
#include "yacut/pipeline/lottie_decoder.hpp"

namespace yacut::editor {
namespace {

bool yacut_dbg_enabled() noexcept {
  static const bool enabled = [] {
    const char* env = std::getenv("YACUT_DBG");
    return env != nullptr && env[0] != '\0' && env[0] != '0';
  }();
  return enabled;
}

}  // namespace

hal::ColorInfo resolve_source_color(const hal::ColorInfo& container, const hal::ColorInfo& decoded,
                                    std::uint32_t width, std::uint32_t height) noexcept {
  hal::ColorInfo out = container;
  if (out.primaries == hal::ColorPrimaries::unspecified &&
      decoded.primaries != hal::ColorPrimaries::unspecified) {
    out.primaries = decoded.primaries;
  }
  if (out.transfer == hal::TransferFunction::unspecified &&
      decoded.transfer != hal::TransferFunction::unspecified) {
    out.transfer = decoded.transfer;
  }
  if ((out.matrix == hal::MatrixCoefficients::unspecified ||
       out.matrix == hal::MatrixCoefficients::identity) &&
      decoded.matrix != hal::MatrixCoefficients::unspecified &&
      decoded.matrix != hal::MatrixCoefficients::identity) {
    out.matrix = decoded.matrix;
  }
  if (out.range == hal::ColorRange::unspecified && decoded.range != hal::ColorRange::unspecified) {
    out.range = decoded.range;
  }
  if (out.bit_depth == hal::BitDepth::unknown && decoded.bit_depth != hal::BitDepth::unknown) {
    out.bit_depth = decoded.bit_depth;
  }
  if (out.range == hal::ColorRange::unspecified) {
    out.range = hal::ColorRange::limited;
  }
  if (out.matrix == hal::MatrixCoefficients::unspecified ||
      out.matrix == hal::MatrixCoefficients::identity) {
    out.matrix = (width >= 1280U || height >= 720U) ? hal::MatrixCoefficients::bt709
                                                    : hal::MatrixCoefficients::bt601;
  }
  if (out.primaries == hal::ColorPrimaries::unspecified) {
    switch (out.matrix) {
      case hal::MatrixCoefficients::bt601:
        out.primaries = hal::ColorPrimaries::bt601;
        break;
      case hal::MatrixCoefficients::bt2020_ncl:
        out.primaries = hal::ColorPrimaries::bt2020;
        break;
      default:
        out.primaries = hal::ColorPrimaries::bt709;
        break;
    }
  }
  if (out.transfer == hal::TransferFunction::unspecified) {
    out.transfer = hal::TransferFunction::sdr;
  }
  if (out.bit_depth == hal::BitDepth::unknown) {
    out.bit_depth = hal::BitDepth::bit8;
  }
  return out;
}

std::unique_ptr<hal::IVideoDecoder> create_video_decoder(const core::BackendRegistry& backends,
                                                         const std::string& name,
                                                         bool single_thread) {
  if (!name.empty()) {
    auto created = backends.create(core::BackendKind::decoder, name);
    if (created && created.value() != nullptr) {
      if (auto* adapter = dynamic_cast<hal::VideoDecoderBackend*>(created.value().get());
          adapter != nullptr) {
        if (auto dec = adapter->take_decoder()) {
          return dec;
        }
      }
    }
    return nullptr;
  }
  ffmpeg::SoftDecoderOptions opts;
  if (single_thread) {
    opts.thread_count = 1;
  }
  return std::make_unique<ffmpeg::FFmpegSoftVideoDecoder>(opts);
}

core::Task<void> yield_executor(core::Executor& exec) {
  co_await core::schedule_on(exec);
  co_return;
}

// ---------- SessionPacketSource ----------

SessionPacketSource::SessionPacketSource(ffmpeg::MediaStreamReader& reader) : reader_(reader) {}

SessionPacketSource::~SessionPacketSource() = default;

core::Expected<pipeline::SourcePacket> SessionPacketSource::next(
    const pipeline::SourceReadContext& context, hal::StreamKind kind) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (context.epoch < epoch_) {
    return core::ErrorCode::cancelled;
  }
  core::Expected<ffmpeg::EncodedPacket> pkt = core::sync_wait(reader_.next_packet(kind));
  if (!pkt) {
    return pkt.error();
  }
  return pipeline::SourcePacket{std::move(pkt).value(), false};
}

core::Status SessionPacketSource::seek(const pipeline::SourceReadContext& context,
                                       std::chrono::nanoseconds timeline_ts) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (context.epoch < epoch_) {
    return core::ErrorCode::cancelled;
  }
  reader_.set_abort(false);
  return reader_.seek(timeline_ts);
}

core::Status SessionPacketSource::flush(const pipeline::SourceReadContext& context) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (context.epoch < epoch_) {
    return core::ErrorCode::cancelled;
  }
  reader_.set_abort(false);
  return reader_.flush();
}

void SessionPacketSource::abort_in_flight() noexcept { reader_.set_abort(true); }

void SessionPacketSource::clear_abort() noexcept { reader_.set_abort(false); }

void SessionPacketSource::adopt_epoch(std::uint64_t epoch) noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  reader_.set_abort(false);
  epoch_ = epoch;
}

core::Status SessionPacketSource::reposition(std::uint64_t epoch,
                                             std::chrono::nanoseconds target) {
  std::lock_guard<std::mutex> lock(mutex_);
  reader_.set_abort(false);
  if (const core::Status sought = reader_.seek(target); !sought.ok()) {
    return sought;
  }
  epoch_ = epoch;
  return {};
}

// ---------- SourceProbeCache ----------

std::optional<SourceProbeMeta> SourceProbeCache::find(const std::string& path) {
  std::lock_guard<std::mutex> lock(mutex);
  const auto it = entries.find(path);
  if (it == entries.end()) {
    return std::nullopt;
  }
  return it->second;
}

void SourceProbeCache::store(const std::string& path, SourceProbeMeta meta) {
  std::lock_guard<std::mutex> lock(mutex);
  entries.insert_or_assign(path, std::move(meta));
}

void SourceProbeCache::clear() {
  std::lock_guard<std::mutex> lock(mutex);
  entries.clear();
}

// ---------- RealClipDecodeSession ----------

struct RealClipDecodeSession::SessionDecodeObserver {
  struct ObservedFrameMeta {
    bool valid = false;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    hal::PixelFormat pixel_format = hal::PixelFormat::unknown;
    hal::TextureKind texture_kind = hal::TextureKind::cpu_buffer;
    hal::ColorInfo color{};
  };

  std::atomic<bool> session_invalidated{false};
  mutable std::mutex meta_mutex;
  ObservedFrameMeta last_meta{};

  void note_error(core::ErrorCode code) noexcept {
    if (code == core::ErrorCode::session_invalidated) {
      session_invalidated.store(true, std::memory_order_release);
    }
  }

  void record_frame_meta(const hal::DecodedFrame& frame) noexcept {
    if (frame.width == 0U || frame.height == 0U || frame.pixel_format == hal::PixelFormat::unknown) {
      return;
    }
    std::lock_guard<std::mutex> lock(meta_mutex);
    last_meta.valid = true;
    last_meta.width = frame.width;
    last_meta.height = frame.height;
    last_meta.pixel_format = frame.pixel_format;
    last_meta.texture_kind = frame.texture_kind;
    last_meta.color = frame.color;
  }

  void clear_frame_meta() noexcept {
    std::lock_guard<std::mutex> lock(meta_mutex);
    last_meta = ObservedFrameMeta{};
  }

  ObservedFrameMeta snapshot_frame_meta() const noexcept {
    std::lock_guard<std::mutex> lock(meta_mutex);
    return last_meta;
  }
};

class RealClipDecodeSession::SessionObservingDecoder final : public hal::IVideoDecoder {
 public:
  SessionObservingDecoder(std::shared_ptr<hal::IVideoDecoder> inner,
                          std::shared_ptr<RealClipDecodeSession::SessionDecodeObserver> observer,
                          bool skip_first_configure)
      : inner_(std::move(inner)),
        observer_(std::move(observer)),
        skip_first_configure_(skip_first_configure) {}

  hal::DecoderCapabilities query_capabilities() const noexcept override {
    return inner_->query_capabilities();
  }

  bool supports_codec(std::string_view codec) const noexcept override {
    return inner_->supports_codec(codec);
  }

  core::Status configure(const hal::DecoderConfig& config) override {
    if (skip_first_configure_) {
      skip_first_configure_ = false;
      return {};
    }
    const core::Status st = inner_->configure(config);
    if (!st.ok() && observer_ != nullptr) {
      observer_->note_error(st.error());
    }
    return st;
  }

  core::Status submit_packet(const hal::EncodedPacket& packet) override {
    const core::Status st = inner_->submit_packet(packet);
    if (!st.ok() && observer_ != nullptr) {
      observer_->note_error(st.error());
    }
    return st;
  }

  core::Task<core::Expected<hal::DecodedFrame>> retrieve(const core::VideoToken& token) override {
    core::Expected<hal::DecodedFrame> res = co_await inner_->retrieve(token);
    if (!res) {
      if (observer_ != nullptr) {
        observer_->note_error(res.error());
      }
    } else if (observer_ != nullptr) {
      observer_->record_frame_meta(res.value());
    }
    co_return res;
  }

  core::Status signal_end_of_stream() override {
    const core::Status st = inner_->signal_end_of_stream();
    if (!st.ok() && observer_ != nullptr) {
      observer_->note_error(st.error());
    }
    return st;
  }

  core::Status flush() override {
    const core::Status st = inner_->flush();
    if (!st.ok() && observer_ != nullptr) {
      observer_->note_error(st.error());
    }
    return st;
  }

  void set_discard_before_pts(std::optional<std::chrono::nanoseconds> min_pts) noexcept override {
    inner_->set_discard_before_pts(min_pts);
  }

  void set_defer_export_flush(bool defer) noexcept override {
    inner_->set_defer_export_flush(defer);
  }

  void commit_pending_exports() noexcept override { inner_->commit_pending_exports(); }

  std::chrono::nanoseconds latency() const noexcept override { return inner_->latency(); }

 private:
  std::shared_ptr<hal::IVideoDecoder> inner_;
  std::shared_ptr<RealClipDecodeSession::SessionDecodeObserver> observer_;
  bool skip_first_configure_ = false;
};

RealClipDecodeSession::RealClipDecodeSession(std::string path,
                                             const core::BackendRegistry& backends,
                                             core::SerialExecutor& io_exec,
                                             core::SerialExecutor& decode_exec,
                                             std::uint32_t fps_numerator,
                                             bool prefer_platform_buffer,
                                             SourceProbeCache* probe_cache)
    : path_(std::move(path)),
      backends_(backends),
      io_exec_(io_exec),
      decode_exec_(decode_exec),
      fps_numerator_(fps_numerator),
      prefer_platform_buffer_(prefer_platform_buffer),
      probe_cache_(probe_cache),
      decode_observer_(std::make_shared<SessionDecodeObserver>()) {}

RealClipDecodeSession::~RealClipDecodeSession() { close(); }

core::Status RealClipDecodeSession::probe_first_frame(ffmpeg::MediaStreamReader& reader,
                                                      const hal::ColorInfo& container_color) {
  std::vector<std::string> candidates;
  for (const core::BackendInfo& info : backends_.available(core::BackendKind::decoder)) {
    candidates.push_back(info.name);
  }
  candidates.emplace_back();

  core::Status last_err = core::ErrorCode::decode_failed;
  const std::string_view target_codec =
      codec_name_.empty() ? std::string_view("h264") : std::string_view(codec_name_);
  for (const std::string& candidate : candidates) {
    auto dec = create_video_decoder(backends_, candidate, /*single_thread=*/true);
    if (!dec) {
      continue;
    }
    // 平台能力预检：不支持该编解码器或带 Alpha 的硬解后端直接跳过，避免无谓建会话。
    if (!dec->supports_codec(target_codec)) {
      last_err = core::ErrorCode::unsupported_format;
      continue;
    }
    if (has_alpha_ && dec->query_capabilities().hardware_accelerated) {
      last_err = core::ErrorCode::unsupported_format;
      continue;
    }
    if (const core::Status st = dec->configure(build_decoder_config()); !st.ok()) {
      last_err = st;
      continue;
    }
    if (const core::Status rw = reader.seek(std::chrono::nanoseconds::zero()); !rw.ok()) {
      return rw;
    }
    core::VideoToken probe_token;
    std::optional<hal::DecodedFrame> first;
    for (std::size_t i = 0; i < 1024 && !first.has_value(); ++i) {
      auto pkt = core::sync_wait(reader.next_packet(hal::StreamKind::video));
      if (!pkt) {
        if (pkt.error() == core::ErrorCode::container_eof) {
          static_cast<void>(dec->signal_end_of_stream());
          auto drained = core::sync_wait(dec->retrieve(probe_token));
          if (drained && drained.value().frame.valid()) {
            first = std::move(drained.value());
          }
        }
        break;
      }
      if (!dec->submit_packet(pkt.value()).ok()) {
        break;
      }
      auto frame = core::sync_wait(dec->retrieve(probe_token));
      if (frame && frame.value().frame.valid()) {
        first = std::move(frame.value());
      } else if (!frame && frame.error() != core::ErrorCode::not_ready) {
        break;
      }
    }
    if (first.has_value() && first->width > 0 && first->height > 0) {
      if (first->pixel_format == hal::PixelFormat::unknown) {
        last_err = core::ErrorCode::unsupported_format;
        continue;
      }
      decoder_backend_ = candidate;
      decoded_width_ = first->width;
      decoded_height_ = first->height;
      layout_ = first->pixel_format;
      texture_kind_ = first->texture_kind;
      source_color_ = resolve_source_color(container_color, first->color, first->width,
                                           first->height);
      if (probe_cache_ != nullptr) {
        probe_cache_->store(path_, SourceProbeMeta{decoder_backend_, decoded_width_,
                                                   decoded_height_, layout_, texture_kind_,
                                                   source_color_, hdr_metadata_});
      }
      return reader.seek(std::chrono::nanoseconds::zero());
    }
  }
  return last_err;
}

core::Status RealClipDecodeSession::open_container() {
  if (reader_ != nullptr || lottie_ != nullptr) {
    return {};
  }
  // 优先识别 Lottie 矢量动画 JSON（微秒级非 JSON/非 Lottie 短路，不影响普通视频打开）。
  if (pipeline::probe_lottie_file(path_).has_value()) {
    auto lottie = std::make_shared<pipeline::LottieAnimationDecoder>();
    if (const core::Status st = lottie->open(path_); !st.ok()) {
      return st;
    }
    duration_ = lottie->duration();
    width_ = lottie->width();
    height_ = lottie->height();
    decoded_width_ = lottie->width();
    decoded_height_ = lottie->height();
    rotation_cw_ = 0;
    flip_horizontal_ = false;
    sar_num_ = 1;
    sar_den_ = 1;
    codec_name_ = "lottie";
    pixel_format_name_ = "bgra";
    codec_tag_ = 0;
    has_alpha_ = true;
    layout_ = hal::PixelFormat::bgra8;
    texture_kind_ = hal::TextureKind::cpu_buffer;
    source_color_ = hal::ColorInfo{hal::ColorPrimaries::bt709, hal::TransferFunction::srgb,
                                   hal::MatrixCoefficients::identity, hal::ColorRange::full,
                                   hal::BitDepth::bit8, hal::AlphaMode::straight};
    hdr_metadata_.reset();
    decoder_backend_ = std::string(pipeline::kLottieClipBackendName);
    {
      std::lock_guard<std::mutex> lock(lifecycle_mutex_);
      if (closing_) {
        return core::ErrorCode::cancelled;
      }
      lottie_ = std::move(lottie);
    }
    return {};
  }
  ffmpeg::ReaderOptions opts;
  opts.subscribed_kinds = 1U << static_cast<unsigned>(hal::StreamKind::video);
  auto reader = std::make_unique<ffmpeg::MediaStreamReader>(opts);
  core::Expected<ffmpeg::ContainerInfo> opened = reader->open(path_);
  if (!opened) {
    return opened.error();
  }
  const ffmpeg::StreamInfo* video = nullptr;
  for (const ffmpeg::StreamInfo& s : opened.value().streams) {
    if (s.kind == hal::StreamKind::video) {
      video = &s;
      break;
    }
  }
  if (video == nullptr) {
    return core::ErrorCode::container_open_failed;
  }
  // Dolby Vision Profile 5 使用专有 IPTPQc2 空间，无兼容基底层：显式返回 unsupported_format 避免紫绿花屏。
  if (video->video.dolby_vision.has_value() &&
      video->video.dolby_vision->is_proprietary_profile5()) {
    return core::ErrorCode::unsupported_format;
  }
  duration_ = opened.value().duration;
  width_ = video->video.width;
  height_ = video->video.height;
  rotation_cw_ = video->video.rotation_cw;
  flip_horizontal_ = video->video.flip_horizontal;
  sar_num_ = video->video.sar_num;
  sar_den_ = video->video.sar_den;
  if (video->video.fps_num > 0 && video->video.fps_den > 0) {
    fps_numerator_ = video->video.fps_num;
    fps_denominator_ = video->video.fps_den;
  }
  codec_name_ = video->video.codec_name;
  pixel_format_name_ = video->video.pixel_format_name;
  codec_tag_ = video->video.codec_tag;
  bitstream_format_ = video->video.bitstream_format;
  has_alpha_ = video->video.has_alpha;
  container_color_ = video->video.color;
  source_color_ = video->video.color;
  hdr_metadata_ = video->video.hdr_metadata;
  parameter_sets_.clear();
  parameter_sets_.reserve(video->video.parameter_sets.size());
  for (const std::span<const std::uint8_t> set : video->video.parameter_sets) {
    parameter_sets_.emplace_back(set.begin(), set.end());
  }
  extradata_.assign(video->video.extradata.begin(), video->video.extradata.end());

  // 优先命中同源路径探测缓存：跳过单线程探测解码器创建与首帧试解（1080p 可省 50~100ms）。
  bool probed = false;
  if (probe_cache_ != nullptr) {
    if (const std::optional<SourceProbeMeta> cached = probe_cache_->find(path_);
        cached.has_value()) {
      decoder_backend_ = cached->decoder_backend;
      decoded_width_ = cached->decoded_width;
      decoded_height_ = cached->decoded_height;
      layout_ = cached->layout;
      texture_kind_ = cached->texture_kind;
      source_color_ = cached->source_color;
      hdr_metadata_ = cached->hdr_metadata;
      probed = true;
    }
  }

  // 探测首帧像素格式与 VUI 色彩（单线程轻量探测，完即销毁临时探测解码器）。
  if (!probed) {
    if (const core::Status st = probe_first_frame(*reader, video->video.color); !st.ok()) {
      return st;
    }
  }
  auto packets = std::make_unique<SessionPacketSource>(*reader);
  {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (closing_) {
      return core::ErrorCode::cancelled;
    }
    reader_ = std::move(reader);
    packets_ = std::move(packets);
  }
  return {};
}

std::unique_ptr<pipeline::ClipDecoder> RealClipDecodeSession::make_clip_decoder(
    std::shared_ptr<hal::IVideoDecoder> decoder, pipeline::ClipDemuxer& demux_ref,
    const core::KeyframeIndex* keyframes_ptr, bool already_configured) const {
  auto observing = std::make_unique<SessionObservingDecoder>(
      std::move(decoder), decode_observer_, already_configured);
  pipeline::ClipDecoderConfig decode_cfg;
  decode_cfg.decoder = build_decoder_config();
  // 真实解码器有帧间依赖：flush 后必须从关键帧起解，否则会缺参考帧。
  decode_cfg.require_keyframe_after_flush = true;
  // 重排/倒放窗口的内存预算按分辨率分级：高分辨率单帧更大，固定上限会让窗口只剩几帧。
  decode_cfg.reorder_budget = pipeline::reorder_budget_for_resolution(width_, height_);
  // 关键帧索引用于正向追帧前跳；reader 生命周期覆盖解码器。
  decode_cfg.keyframes = keyframes_ptr;
  return std::make_unique<pipeline::ClipDecoder>(
      "render.decoder", decode_exec_, std::move(observing), demux_ref, std::move(decode_cfg));
}

core::Status RealClipDecodeSession::configure_decoder() {
  SessionPacketSource* packets_ptr = nullptr;
  const core::KeyframeIndex* keyframes_ptr = nullptr;
  pipeline::ClipDemuxer* existing_demux = nullptr;
  {
    std::lock_guard<std::mutex> llock(lifecycle_mutex_);
    if (closing_) {
      return core::ErrorCode::cancelled;
    }
    if (clip_decoder_ != nullptr || lottie_ != nullptr) {
      return {};
    }
    if (reader_ == nullptr || packets_ == nullptr) {
      return core::ErrorCode::not_ready;
    }
    packets_ptr = packets_.get();
    keyframes_ptr = &reader_->video_keyframes();
    existing_demux = demux_.get();
  }

  std::unique_ptr<pipeline::ClipDemuxer> new_demux;
  if (existing_demux == nullptr) {
    pipeline::ClipDemuxer::Config cfg;
    cfg.consumer = 1;
    // 片段裁剪由 ClipDecoder::outside_clip 统一控制；解复用层不设下界，避免截断
    // Edit List / B 帧预滚产生的负 PTS 关键帧（如 pts = -466ms, AV_PKT_FLAG_DISCARD）导致片头黑屏。
    cfg.range.start = std::chrono::nanoseconds::min();
    cfg.range.end = std::chrono::nanoseconds::min();
    new_demux = std::make_unique<pipeline::ClipDemuxer>(*packets_ptr, io_exec_, decode_exec_, cfg);
  }
  pipeline::ClipDemuxer& demux_ref = new_demux != nullptr ? *new_demux : *existing_demux;
  std::shared_ptr<hal::IVideoDecoder> decoder =
      create_video_decoder(backends_, decoder_backend_, /*single_thread=*/false);
  if (!decoder) {
    decoder = std::make_shared<ffmpeg::FFmpegSoftVideoDecoder>();
  }
  auto new_decoder = make_clip_decoder(decoder, demux_ref, keyframes_ptr,
                                       /*already_configured=*/false);

  bool closed = false;
  {
    std::lock_guard<std::mutex> llock(lifecycle_mutex_);
    if (closing_) {
      closed = true;
    } else {
      if (demux_ == nullptr && new_demux != nullptr) {
        demux_ = std::move(new_demux);
      }
      active_decoder_ = std::move(decoder);
      clip_decoder_ = std::move(new_decoder);
    }
  }
  if (closed) {
    // 锁外按依赖逆序释放局部对象（ClipDecoder 引用 ClipDemuxer），绝不发布到已关闭会话。
    new_decoder.reset();
    decoder.reset();
    new_demux.reset();
    return core::ErrorCode::cancelled;
  }
  return {};
}

void RealClipDecodeSession::on_handoff_to_clip(core::ClipId /*new_clip_id*/) noexcept {
  // ClipDecoder::decode 检测到 request.clip_id 变化时会自动 flush + seek 新区间。
}

void RealClipDecodeSession::close() noexcept {
  // 三段式关闭：
  // 1. 持 lifecycle_mutex_ 置 closing_ 并打断在途 IO/预读，阻止后续并发 abort_in_flight() 访问成员；
  // 2. 锁外等待串行 io_exec_ 排空（绝不持锁等 IO，杜绝死锁）；
  // 3. 持 lifecycle_mutex_ 摘空全部成员指针，再于锁外按依赖逆序析构。
  bool need_yield = false;
  {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (closing_) {
      return;
    }
    closing_ = true;
    if (packets_ != nullptr) {
      packets_->abort_in_flight();
    }
    if (demux_ != nullptr) {
      demux_->abort(/*preserve_cache=*/false);
      need_yield = demux_->in_flight() > 0;
    }
  }
  if (need_yield) {
    core::sync_wait(yield_executor(io_exec_));
  }
  std::unique_ptr<pipeline::ClipDecoder> dec;
  std::shared_ptr<hal::IVideoDecoder> active_dec;
  std::unique_ptr<pipeline::ClipDemuxer> demux;
  std::unique_ptr<SessionPacketSource> packets;
  std::unique_ptr<ffmpeg::MediaStreamReader> reader;
  std::shared_ptr<pipeline::LottieAnimationDecoder> lottie;
  {
    std::unique_lock<std::mutex> lock(lifecycle_mutex_);
    lifecycle_cv_.wait(lock, [this] { return active_epoch_ops_ == 0; });
    dec = std::move(clip_decoder_);
    active_dec = std::move(active_decoder_);
    demux = std::move(demux_);
    packets = std::move(packets_);
    reader = std::move(reader_);
    lottie = std::move(lottie_);
  }
  // LA-05 止损断言：本函数是唯一被要求「先排空 io_executor 再析构预读器与 source」的装配点。
  // 若排空后预读器仍有在途读，析构就会与 read_once 并发解引用已销毁的 source；
  // 这里把装配契约被破坏变成可诊断的断言失败，而不是静默的 UAF。
  if (demux != nullptr && demux->in_flight() != 0) {
    assert(false && "RealClipDecodeSession::close 排空后预读器仍有在途 IO");
  }
  dec.reset();
  active_dec.reset();
  demux.reset();
  packets.reset();
  reader.reset();
  lottie.reset();
}

core::Task<core::VideoResult> RealClipDecodeSession::decode(const core::ClipDecodeOp& op,
                                                            const core::VideoToken& parent_token,
                                                            const core::Metrics* metrics) {
  // 前置越界短路（负源时刻）：不触碰 demux_ / clip_decoder_，避免污染 Scrub 缓存与解码状态。
  if (op.source_ts < std::chrono::nanoseconds::zero()) {
    co_return core::VideoResult::end_of_stream();
  }
  std::shared_ptr<pipeline::LottieAnimationDecoder> lottie;
  {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    lottie = lottie_;
  }
  if (lottie != nullptr) {
    if (parent_token.cancelled() || parent_token.stale()) {
      co_return core::VideoResult::cancelled();
    }
    const std::chrono::nanoseconds lottie_dur = lottie->duration();
    if (lottie_dur > std::chrono::nanoseconds::zero() && op.source_ts >= lottie_dur) {
      co_return core::VideoResult::end_of_stream();
    }
    co_await yield_executor(decode_exec_);
    if (parent_token.cancelled() || parent_token.stale()) {
      co_return core::VideoResult::cancelled();
    }
    core::Expected<core::FrameRef> rendered = lottie->render_at(op.source_ts);
    if (!rendered) {
      co_return core::VideoResult::failed(core::ExecError::execution_failed);
    }
    co_return core::VideoResult::success(std::move(rendered.value()), op.source_ts);
  }
  if (clip_decoder_ == nullptr) {
    co_return core::VideoResult::failed(core::ExecError::execution_failed);
  }
  // 已知容器时长时做前置尾部越界短路：半开区间 [0, effective_end) 内走正常解码，
  // 越过上界直接返回确定性 EOS（透明），避免 Scrub 拖出素材范围时把 demux 推到 EOF 冲掉热缓存。
  if (duration_ > std::chrono::nanoseconds::zero()) {
    std::chrono::nanoseconds effective_end = duration_;
    const pipeline::DecodeCursorSnapshot cur = clip_decoder_->cursor_snapshot();
    if (cur.last_decoded_pts.has_value()) {
      const std::chrono::nanoseconds nominal_frame_dur(
          1'000'000'000LL * static_cast<std::int64_t>(std::max<std::uint32_t>(fps_denominator_, 1U)) /
          static_cast<std::int64_t>(std::max<std::uint32_t>(fps_numerator_, 1U)));
      effective_end = std::max(effective_end, *cur.last_decoded_pts + nominal_frame_dur);
    }
    if (op.source_ts >= effective_end) {
      co_return core::VideoResult::end_of_stream();
    }
  }
  clip_decoder_->set_metrics(metrics);
  core::ClipRequest req;
  req.track = op.track_id;
  req.clip_id = op.clip_id;
  req.asset_id = op.asset_id;
  req.layer = op.layer;
  req.source_ts = op.source_ts;
  req.source_in = op.source_in;
  req.source_out = op.source_out;
  req.speed = op.speed;
  req.reversed = op.reversed;

  decode_observer_->session_invalidated.store(false, std::memory_order_release);
  core::VideoResult result = co_await clip_decoder_->decode(parent_token, req);
  if (result.status == core::ExecStatus::failed &&
      decode_observer_->session_invalidated.exchange(false, std::memory_order_acq_rel)) {
    co_return co_await recover_after_session_invalidated(op, req, parent_token, metrics);
  }
  co_return result;
}

core::Task<core::VideoResult> RealClipDecodeSession::recover_after_session_invalidated(
    const core::ClipDecodeOp& /*op*/, const core::ClipRequest& req,
    const core::VideoToken& parent_token, const core::Metrics* metrics) {
  if (parent_token.cancelled() || parent_token.stale()) {
    co_return core::VideoResult::cancelled();
  }
  co_await core::schedule_on(decode_exec_);
  if (parent_token.cancelled() || parent_token.stale()) {
    co_return core::VideoResult::cancelled();
  }

  SessionPacketSource* packets_ptr = nullptr;
  pipeline::ClipDemuxer* demux_ptr = nullptr;
  const core::KeyframeIndex* keyframes_ptr = nullptr;
  std::shared_ptr<hal::IVideoDecoder> current_hw_decoder;
  std::string current_backend;
  {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (closing_ || reader_ == nullptr || packets_ == nullptr || demux_ == nullptr) {
      co_return core::VideoResult::failed(core::ExecError::execution_failed);
    }
    packets_ptr = packets_.get();
    demux_ptr = demux_.get();
    keyframes_ptr = &reader_->video_keyframes();
    current_hw_decoder = active_decoder_;
    current_backend = decoder_backend_;
    ++active_epoch_ops_;
  }
  struct RecoveryOpGuard {
    RealClipDecodeSession* self;
    ~RecoveryOpGuard() {
      std::lock_guard<std::mutex> lock(self->lifecycle_mutex_);
      if (--self->active_epoch_ops_ == 0) {
        self->lifecycle_cv_.notify_all();
      }
    }
  } op_guard{this};

  auto install_decoder = [&](std::shared_ptr<hal::IVideoDecoder> dec,
                             bool already_configured) -> bool {
    auto next_cd = make_clip_decoder(dec, *demux_ptr, keyframes_ptr, already_configured);
    next_cd->set_metrics(metrics);
    std::unique_ptr<pipeline::ClipDecoder> old_cd;
    {
      std::lock_guard<std::mutex> lock(lifecycle_mutex_);
      if (closing_) {
        return false;
      }
      active_decoder_ = std::move(dec);
      old_cd = std::move(clip_decoder_);
      clip_decoder_ = std::move(next_cd);
    }
    old_cd.reset();
    return true;
  };

  // 清空旧预读并打断可能卡住的在途 IO，使新 ClipDecoder 必然从目标之前最近关键帧重定位并静默追帧至 target PTS。
  auto reset_demux = [&]() -> core::Task<bool> {
    demux_ptr->abort(/*preserve_cache=*/false);
    if (demux_ptr->in_flight() > 0) {
      co_await core::await_on(decode_exec_, yield_executor(io_exec_));
    }
    {
      std::lock_guard<std::mutex> lock(lifecycle_mutex_);
      if (closing_) {
        co_return false;
      }
      packets_ptr->clear_abort();
      demux_ptr->clear_abort();
    }
    packets_ptr->adopt_epoch(parent_token.context.epoch);
    co_return !parent_token.cancelled() && !parent_token.stale();
  };

  // L1 恢复第 1 步（单次有界）：原地重新 configure 硬件解码器，回溯至最近关键帧补解对齐目标 PTS。
  if (!current_backend.empty() && current_hw_decoder != nullptr) {
    decode_observer_->session_invalidated.store(false, std::memory_order_release);
    if (current_hw_decoder->configure(build_decoder_config()).ok()) {
      if (!(co_await reset_demux())) {
        co_return core::VideoResult::cancelled();
      }
      if (!install_decoder(current_hw_decoder, /*already_configured=*/true)) {
        co_return core::VideoResult::cancelled();
      }
      decode_observer_->session_invalidated.store(false, std::memory_order_release);
      core::VideoResult hw_retry = co_await clip_decoder_->decode(parent_token, req);
      if (hw_retry.status == core::ExecStatus::ok) {
        session_recovery_count_.fetch_add(1U, std::memory_order_relaxed);
        co_return hw_retry;
      }
      if (hw_retry.status == core::ExecStatus::cancelled ||
          hw_retry.status == core::ExecStatus::end_of_stream ||
          hw_retry.status == core::ExecStatus::no_material) {
        co_return hw_retry;
      }
    }
  }

  // L1 恢复第 2 步（保底降级）：硬件重建或二次解码失败时，切换至 FFmpeg 软解并从最近关键帧对齐目标 PTS。
  if (parent_token.cancelled() || parent_token.stale()) {
    co_return core::VideoResult::cancelled();
  }
  auto soft_decoder = std::make_shared<ffmpeg::FFmpegSoftVideoDecoder>();
  if (!soft_decoder->configure(build_decoder_config()).ok()) {
    co_return core::VideoResult::failed(core::ExecError::execution_failed);
  }
  decode_observer_->clear_frame_meta();
  if (!(co_await reset_demux())) {
    co_return core::VideoResult::cancelled();
  }
  {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (closing_) {
      co_return core::VideoResult::cancelled();
    }
    decoder_backend_.clear();
  }
  if (!install_decoder(soft_decoder, /*already_configured=*/true)) {
    co_return core::VideoResult::cancelled();
  }
  decode_observer_->session_invalidated.store(false, std::memory_order_release);
  core::VideoResult soft_res = co_await clip_decoder_->decode(parent_token, req);
  if (soft_res.status == core::ExecStatus::ok) {
    const auto meta = decode_observer_->snapshot_frame_meta();
    if (meta.valid) {
      decoded_width_ = meta.width;
      decoded_height_ = meta.height;
      layout_ = meta.pixel_format;
      texture_kind_ = meta.texture_kind;
      source_color_ = resolve_source_color(container_color_, meta.color, meta.width, meta.height);
    } else {
      texture_kind_ = hal::TextureKind::cpu_buffer;
    }
    if (probe_cache_ != nullptr) {
      probe_cache_->store(path_, SourceProbeMeta{decoder_backend_, decoded_width_, decoded_height_,
                                                 layout_, texture_kind_, source_color_,
                                                 hdr_metadata_});
    }
    session_recovery_count_.fetch_add(1U, std::memory_order_relaxed);
  }
  co_return soft_res;
}

void RealClipDecodeSession::fill_meta(DynamicDecodedPacket& dst) const noexcept {
  const ffmpeg::DisplayGeometry geo = ffmpeg::compute_display_geometry(
      decoded_width_, decoded_height_, sar_num_, sar_den_,
      ffmpeg::DisplayOrientation{rotation_cw_, flip_horizontal_});
  dst.kind = texture_kind_;
  dst.layout = layout_;
  dst.width = decoded_width_;
  dst.height = decoded_height_;
  dst.color = source_color_;
  dst.hdr_metadata = hdr_metadata_;
  dst.rotation_cw = geo.orientation.rotation_cw;
  dst.flip_horizontal = geo.orientation.flip_horizontal;
  dst.sar_scale_x = geo.sar_scale_x;
  dst.sar_scale_y = geo.sar_scale_y;
}

void RealClipDecodeSession::abort_in_flight(bool permanent) noexcept {
  std::lock_guard<std::mutex> lock(lifecycle_mutex_);
  if (closing_) {
    return;
  }
  if (packets_ != nullptr) {
    packets_->abort_in_flight();
  }
  if (demux_ != nullptr) {
    demux_->abort(/*preserve_cache=*/!permanent);
  }
}

void RealClipDecodeSession::quiesce() noexcept {
  std::lock_guard<std::mutex> lock(lifecycle_mutex_);
  continued_epoch_ = 0;
  if (closing_) {
    return;
  }
  if (demux_ != nullptr) {
    demux_->abort(/*preserve_cache=*/true);
  }
}

void RealClipDecodeSession::resume() noexcept {
  std::lock_guard<std::mutex> lock(lifecycle_mutex_);
  if (closing_) {
    return;
  }
  if (packets_ != nullptr) {
    packets_->clear_abort();
  }
  if (demux_ != nullptr) {
    demux_->clear_abort();
  }
}

bool RealClipDecodeSession::buffer_covers(const pipeline::DecodeCursorSnapshot& cur,
                                          std::chrono::nanoseconds target) noexcept {
  if (!cur.earliest_cached_pts.has_value() || !cur.last_decoded_pts.has_value()) {
    return false;
  }
  constexpr std::chrono::nanoseconds kTolerance = std::chrono::microseconds(1);
  return *cur.earliest_cached_pts <= target + kTolerance &&
         target <= *cur.last_decoded_pts + kTolerance;
}

bool RealClipDecodeSession::can_continue_sequentially(const core::ClipRequest& request,
                                                      const core::ScrubHint& scrub_hint,
                                                      pipeline::ClipDecoder* clip_decoder,
                                                      ffmpeg::MediaStreamReader* reader,
                                                      pipeline::ClipDemuxer* demux) noexcept {
  const auto dbg = [&request](const char* reason) {
    if (yacut_dbg_enabled()) {
      std::fprintf(stderr, "[dbg] seq %s req_src=%.3f clip=%llu rev=%d\n", reason,
                   static_cast<double>(request.source_ts.count()) / 1e9,
                   static_cast<unsigned long long>(request.clip_id), request.reversed ? 1 : 0);
    }
  };
  if (clip_decoder == nullptr || reader == nullptr || demux == nullptr) {
    scrub_planner_.reset();
    dbg("no-session");
    return false;
  }
  const pipeline::DecodeCursorSnapshot cur = clip_decoder->cursor_snapshot();
  if (!cur.active || !cur.has_clip || cur.clip_id != request.clip_id ||
      cur.asset_id != request.asset_id || cur.reversed != request.reversed ||
      !cur.last_decoded_pts.has_value()) {
    scrub_planner_.reset();
    dbg("cursor-mismatch");
    return false;
  }
  // 第 0 层：目标已在已解缓冲内。解码器可纯查表返回，不 flush / 不 seek / 不推进 demux，
  // 因此 IO 中断、demux 耗尽、预算淘汰过都不影响命中——它们只约束“能否继续解码”。
  if (buffer_covers(cur, request.source_ts) && !reader->io_interrupted() &&
      !demux->stream_dropped()) {
    dbg("buffer-cover");
    return true;
  }
  // 第 1 层：需要继续向前解码，此时才关心 IO、demux 与片段方向。
  if (request.reversed || !cur.can_continue_forward || cur.exhausted || reader->io_interrupted() ||
      !demux->can_continue()) {
    scrub_planner_.reset();
    dbg(request.reversed
            ? "reversed"
            : (!cur.can_continue_forward ? "cannot-forward"
                                         : (cur.exhausted ? "demux-exhausted" : "io-interrupted")));
    return false;
  }
  // 目标低于可用窗口：需要的帧已被释放（方向切换或预算淘汰），只能重新定位。
  if (request.source_ts + std::chrono::microseconds(1) <
      cur.earliest_cached_pts.value_or(*cur.last_decoded_pts)) {
    scrub_planner_.reset();
    dbg("below-window");
    return false;
  }
  scrub_planner_.mark_decoded(*cur.last_decoded_pts);
  core::VideoToken plan_token;
  plan_token.scrub = scrub_hint;
  const core::KeyframeIndex& kf = reader->video_keyframes();
  const pipeline::ScrubPlan plan = scrub_planner_.plan(plan_token, request.source_ts, kf);
  if (plan.mode != pipeline::ScrubSeekMode::sequential || plan.flush) {
    dbg(plan.flush ? "plan-flush" : "plan-seek");
    return false;
  }
  dbg("plan-sequential");
  return true;
}

core::Status RealClipDecodeSession::position_for_epoch(std::uint64_t epoch,
                                                       const core::ClipRequest& request,
                                                       const core::ScrubHint& hint,
                                                       bool force_reposition) {
  SessionPacketSource* packets = nullptr;
  pipeline::ClipDemuxer* demux = nullptr;
  ffmpeg::MediaStreamReader* reader = nullptr;
  pipeline::ClipDecoder* decoder = nullptr;
  {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (closing_ || packets_ == nullptr || demux_ == nullptr) {
      return {};
    }
    packets = packets_.get();
    demux = demux_.get();
    reader = reader_.get();
    decoder = clip_decoder_.get();
    ++active_epoch_ops_;
  }
  struct EpochOpGuard {
    RealClipDecodeSession* self;
    ~EpochOpGuard() {
      std::lock_guard<std::mutex> lock(self->lifecycle_mutex_);
      if (--self->active_epoch_ops_ == 0) {
        self->lifecycle_cv_.notify_all();
      }
    }
  } guard{this};

  demux->abort(/*preserve_cache=*/true);
  if (demux->in_flight() > 0) {
    core::sync_wait(yield_executor(io_exec_));
  }
  if (!force_reposition && can_continue_sequentially(request, hint, decoder, reader, demux)) {
    {
      std::lock_guard<std::mutex> lock(lifecycle_mutex_);
      if (closing_) {
        return {};
      }
      continued_epoch_ = epoch;
    }
    packets->adopt_epoch(epoch);
    return {};
  }
  scrub_planner_.reset();
  {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    continued_epoch_ = 0;
    if (closing_) {
      return {};
    }
  }
  packets->abort_in_flight();
  demux->set_epoch(epoch);
  if (demux->in_flight() > 0) {
    core::sync_wait(yield_executor(io_exec_));
  }
  // 发生了真实重定位（seek）时打印目标与强制原因。
  if (yacut_dbg_enabled()) {
    std::fprintf(stderr, "[dbg] reposition target=%.3f force=%d clip=%llu rev=%d\n",
                 static_cast<double>(request.source_ts.count()) / 1e9, force_reposition ? 1 : 0,
                 static_cast<unsigned long long>(request.clip_id), request.reversed ? 1 : 0);
  }
  {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (closing_) {
      return {};
    }
  }
  return packets->reposition(epoch, request.source_ts);
}

void RealClipDecodeSession::set_inactive_epoch(std::uint64_t epoch) {
  std::lock_guard<std::mutex> lock(lifecycle_mutex_);
  continued_epoch_ = 0;
  if (closing_) {
    return;
  }
  if (demux_ != nullptr) {
    demux_->set_epoch(epoch);
  }
}

void RealClipDecodeSession::reset_local_for_epoch(std::uint64_t epoch,
                                                  std::chrono::nanoseconds source_ts) {
  std::lock_guard<std::mutex> lock(lifecycle_mutex_);
  if (closing_ || demux_ == nullptr) {
    return;
  }
  if (continued_epoch_ == epoch) {
    demux_->continue_after_epoch(epoch, source_ts);
  } else {
    demux_->reset_after_reposition(epoch, source_ts);
  }
}

std::uint64_t RealClipDecodeSession::reader_seeks() const noexcept {
  std::lock_guard<std::mutex> lock(lifecycle_mutex_);
  return reader_ != nullptr ? reader_->stats().seek_count : 0;
}

std::uint64_t RealClipDecodeSession::decoder_flushes() const noexcept {
  std::lock_guard<std::mutex> lock(lifecycle_mutex_);
  return clip_decoder_ != nullptr ? clip_decoder_->flush_count() : 0;
}

pipeline::DecodeCursorSnapshot RealClipDecodeSession::cursor_snapshot() const noexcept {
  std::lock_guard<std::mutex> lock(lifecycle_mutex_);
  return clip_decoder_ != nullptr ? clip_decoder_->cursor_snapshot()
                                  : pipeline::DecodeCursorSnapshot{};
}

const core::KeyframeIndex* RealClipDecodeSession::video_keyframes() const noexcept {
  std::lock_guard<std::mutex> lock(lifecycle_mutex_);
  return reader_ != nullptr ? &reader_->video_keyframes() : nullptr;
}

hal::DecoderConfig RealClipDecodeSession::build_decoder_config() const {
  hal::DecoderConfig cfg;
  cfg.selected_capabilities.codec =
      codec_name_.empty() ? std::string_view("h264") : std::string_view(codec_name_);
  cfg.selected_capabilities.max_width = 8192;
  cfg.selected_capabilities.max_height = 8192;
  cfg.selected_capabilities.max_session_count = 1;
  cfg.selected_capabilities.supports_adaptive_resolution = true;
  cfg.width = width_;
  cfg.height = height_;
  cfg.fps_numerator = fps_numerator_;
  cfg.fps_denominator = std::max<std::uint32_t>(fps_denominator_, 1U);
  cfg.bitstream_format = bitstream_format_;
  cfg.has_alpha = has_alpha_;
  cfg.codec_tag = codec_tag_;
  cfg.source_pixel_format = pixel_format_name_;
  cfg.output_color = source_color_;
  cfg.prefer_platform_buffer = prefer_platform_buffer_;
  cfg.parameter_sets.reserve(parameter_sets_.size());
  for (const auto& ps : parameter_sets_) {
    cfg.parameter_sets.emplace_back(ps);
  }
  if (!extradata_.empty()) {
    cfg.extradata = std::span<const std::uint8_t>(extradata_.data(), extradata_.size());
  }
  return cfg;
}

}  // namespace yacut::editor
