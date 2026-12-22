// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 片段解码会话：按 ClipId 独立持有 Reader + ClipDemuxer + ClipDecoder。
//
// 每个会话独占一条 IO 执行器与一条解码执行器，彻底隔离同源交叠片段的 seek 抖动；
// 复用 ClipDecoder 的 B 帧重排、倒放、长 GOP 预算与 Scrub 优化能力。

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "yacut/core/coroutine/task.hpp"
#include "yacut/core/executor/executor.hpp"
#include "yacut/hal/renderer.hpp"
#include "yacut/hal/video_decoder.hpp"
#include "yacut/pipeline/clip_decoder.hpp"
#include "yacut/pipeline/clip_session_manager.hpp"
#include "yacut/pipeline/packet_source.hpp"
#include "yacut/pipeline/scrub_planner.hpp"
#include "yacut/pipeline/video_frame.hpp"

namespace yacut::core {
class BackendRegistry;
class SerialExecutor;
struct ClipDecodeOp;
}  // namespace yacut::core

namespace yacut::ffmpeg {
class MediaStreamReader;
}  // namespace yacut::ffmpeg

namespace yacut::pipeline {
class LottieAnimationDecoder;
}  // namespace yacut::pipeline

namespace yacut::editor {

struct DynamicDecodedPacket;

hal::ColorInfo resolve_source_color(const hal::ColorInfo& container, const hal::ColorInfo& decoded,
                                    std::uint32_t width, std::uint32_t height) noexcept;

std::unique_ptr<hal::IVideoDecoder> create_video_decoder(const core::BackendRegistry& backends,
                                                         const std::string& name,
                                                         bool single_thread);

// 让出目标执行器，用于等待已提交的在途 IO 任务收敛。
core::Task<void> yield_executor(core::Executor& exec);

// 单会话独占包源（直接操作本会话私有的 MediaStreamReader）。
class SessionPacketSource final : public pipeline::IEncodedPacketSource {
 public:
  explicit SessionPacketSource(ffmpeg::MediaStreamReader& reader);
  ~SessionPacketSource() override;

  core::Expected<pipeline::SourcePacket> next(const pipeline::SourceReadContext& context,
                                              hal::StreamKind kind) override;
  core::Status seek(const pipeline::SourceReadContext& context,
                    std::chrono::nanoseconds timeline_ts) override;
  core::Status flush(const pipeline::SourceReadContext& context) override;

  void abort_in_flight() noexcept;
  void clear_abort() noexcept;
  void adopt_epoch(std::uint64_t epoch) noexcept;
  core::Status reposition(std::uint64_t epoch, std::chrono::nanoseconds target);

 private:
  ffmpeg::MediaStreamReader& reader_;
  std::mutex mutex_;
  std::uint64_t epoch_ = 0;
};

// 同源探测元数据：同一路径文件的解码像素格式 / 分辨率 / VUI 色彩 / 首选后端只探测一次，
// 同源后续片段或冷却重开时免去重复创建单线程探测解码器与首帧解码开销。
struct SourceProbeMeta {
  std::string decoder_backend;
  std::uint32_t decoded_width = 0;
  std::uint32_t decoded_height = 0;
  hal::PixelFormat layout = hal::PixelFormat::yuv420p;
  hal::TextureKind texture_kind = hal::TextureKind::cpu_buffer;
  hal::ColorInfo source_color{};
  std::optional<hal::HdrStaticMetadata> hdr_metadata;
};

struct SourceProbeCache {
  std::mutex mutex;
  std::unordered_map<std::string, SourceProbeMeta> entries;

  std::optional<SourceProbeMeta> find(const std::string& path);
  void store(const std::string& path, SourceProbeMeta meta);
  void clear();
};

// 真实片段解码会话：按 ClipId 独立持有 Reader + ClipDemuxer + ClipDecoder。
class RealClipDecodeSession final : public pipeline::IClipDecodeSession {
 public:
  RealClipDecodeSession(std::string path, const core::BackendRegistry& backends,
                        core::SerialExecutor& io_exec, core::SerialExecutor& decode_exec,
                        std::uint32_t fps_numerator, bool prefer_platform_buffer,
                        SourceProbeCache* probe_cache);
  ~RealClipDecodeSession() override;

  core::Status open_container() override;
  core::Status configure_decoder() override;
  void on_handoff_to_clip(core::ClipId new_clip_id) noexcept override;
  void close() noexcept override;

  core::Task<core::VideoResult> decode(const core::ClipDecodeOp& op,
                                       const core::VideoToken& parent_token,
                                       const core::Metrics* metrics);
  void fill_meta(DynamicDecodedPacket& dst) const noexcept;
  void abort_in_flight(bool permanent) noexcept;
  void quiesce() noexcept;
  void resume() noexcept;

  static bool buffer_covers(const pipeline::DecodeCursorSnapshot& cur,
                            std::chrono::nanoseconds target) noexcept;

  bool can_continue_sequentially(const core::ClipRequest& request,
                                 const core::ScrubHint& scrub_hint,
                                 pipeline::ClipDecoder* clip_decoder,
                                 ffmpeg::MediaStreamReader* reader,
                                 pipeline::ClipDemuxer* demux) noexcept;

  core::Status position_for_epoch(std::uint64_t epoch, const core::ClipRequest& request,
                                  const core::ScrubHint& hint, bool force_reposition);
  void set_inactive_epoch(std::uint64_t epoch);
  void reset_local_for_epoch(std::uint64_t epoch, std::chrono::nanoseconds source_ts);

  std::uint64_t reader_seeks() const noexcept;
  std::uint64_t decoder_flushes() const noexcept;
  pipeline::DecodeCursorSnapshot cursor_snapshot() const noexcept;
  const core::KeyframeIndex* video_keyframes() const noexcept;

  std::chrono::nanoseconds duration() const noexcept { return duration_; }
  hal::PixelFormat layout() const noexcept { return layout_; }
  std::string_view active_decoder_backend() const noexcept { return decoder_backend_; }
  std::uint64_t session_recovery_count() const noexcept {
    return session_recovery_count_.load(std::memory_order_relaxed);
  }

 private:
  struct SessionDecodeObserver;
  class SessionObservingDecoder;

  core::Status probe_first_frame(ffmpeg::MediaStreamReader& reader,
                                 const hal::ColorInfo& container_color);
  hal::DecoderConfig build_decoder_config() const;
  std::unique_ptr<pipeline::ClipDecoder> make_clip_decoder(
      std::shared_ptr<hal::IVideoDecoder> decoder, pipeline::ClipDemuxer& demux_ref,
      const core::KeyframeIndex* keyframes_ptr, bool already_configured) const;
  core::Task<core::VideoResult> recover_after_session_invalidated(
      const core::ClipDecodeOp& op, const core::ClipRequest& req,
      const core::VideoToken& parent_token, const core::Metrics* metrics);

  std::string path_;
  const core::BackendRegistry& backends_;
  core::SerialExecutor& io_exec_;
  core::SerialExecutor& decode_exec_;
  std::uint32_t fps_numerator_ = 30;
  std::uint32_t fps_denominator_ = 1;
  bool prefer_platform_buffer_ = false;
  SourceProbeCache* probe_cache_ = nullptr;
  // 保护 reader_/packets_/demux_/clip_decoder_ 指针在并发 abort_in_flight()/统计读取与
  // close()/configure_decoder() 之间的生命周期同步（per-clip configure 已由 ClipSessionManager 串行化）。
  mutable std::mutex lifecycle_mutex_;
  std::condition_variable lifecycle_cv_;
  bool closing_ = false;
  std::size_t active_epoch_ops_ = 0;

  std::unique_ptr<ffmpeg::MediaStreamReader> reader_;
  std::unique_ptr<SessionPacketSource> packets_;
  std::unique_ptr<pipeline::ClipDemuxer> demux_;
  std::shared_ptr<SessionDecodeObserver> decode_observer_;
  std::shared_ptr<hal::IVideoDecoder> active_decoder_;
  std::unique_ptr<pipeline::ClipDecoder> clip_decoder_;
  std::shared_ptr<pipeline::LottieAnimationDecoder> lottie_;
  std::atomic<std::uint64_t> session_recovery_count_{0U};
  hal::ColorInfo container_color_{};

  std::vector<std::vector<std::uint8_t>> parameter_sets_;
  std::vector<std::uint8_t> extradata_;
  hal::BitstreamFormat bitstream_format_ = hal::BitstreamFormat::annexb;
  bool has_alpha_ = false;
  std::string codec_name_;
  std::string pixel_format_name_;
  std::uint32_t codec_tag_ = 0;
  std::string decoder_backend_;
  std::uint32_t width_ = 0;
  std::uint32_t height_ = 0;
  std::uint32_t decoded_width_ = 0;
  std::uint32_t decoded_height_ = 0;
  hal::PixelFormat layout_ = hal::PixelFormat::yuv420p;
  hal::TextureKind texture_kind_ = hal::TextureKind::cpu_buffer;
  hal::ColorInfo source_color_{};
  std::optional<hal::HdrStaticMetadata> hdr_metadata_;
  int rotation_cw_ = 0;
  bool flip_horizontal_ = false;
  std::uint32_t sar_num_ = 1;
  std::uint32_t sar_den_ = 1;
  std::chrono::nanoseconds duration_{0};
  std::uint64_t continued_epoch_ = 0;
  pipeline::ScrubPlanner scrub_planner_;
};

}  // namespace yacut::editor
