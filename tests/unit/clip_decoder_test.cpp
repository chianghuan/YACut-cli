// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <algorithm>
#include <chrono>
#include <coroutine>
#include <cstdint>
#include <deque>
#include <memory>
#include <utility>
#include <vector>

#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/error.hpp"
#include "yacut/core/executor/inline_executor.hpp"
#include "yacut/core/executor/serial_executor.hpp"
#include "yacut/core/runtime/buffer_pool.hpp"
#include "yacut/core/runtime/video_token.hpp"
#include "yacut/pipeline/clip_demuxer.hpp"
#include "yacut/pipeline/clip_decoder.hpp"
#include "support/test_framework.hpp"

namespace {

namespace core = yacut::core;
namespace hal = yacut::hal;

using yacut::core::ErrorCode;
using yacut::hal::EncodedPacket;
using yacut::hal::StreamKind;
using yacut::pipeline::DemuxRange;
using yacut::pipeline::ClipDemuxer;
using yacut::pipeline::IEncodedPacketSource;
using yacut::pipeline::SourcePacket;
using yacut::pipeline::SourceReadContext;
using yacut::pipeline::ClipDecoderConfig;
using yacut::pipeline::ClipDecoder;

std::chrono::nanoseconds ms(std::int64_t value) {
  return std::chrono::milliseconds(value);
}

SourcePacket make_packet(std::int64_t pts_ms, bool discontinuity = false) {
  EncodedPacket encoded;
  encoded.pts = ms(pts_ms);
  encoded.dts = encoded.pts;
  encoded.kind = StreamKind::video;
  return SourcePacket{encoded, discontinuity};
}

class FakeSource final : public IEncodedPacketSource {
 public:
  std::vector<SourcePacket> packets;
  int seek_calls = 0;
  int flush_calls = 0;
  // 模拟真实容器的关键帧定位：seek 只保证落在目标之前，读取仍要顺序补齐。
  bool seek_to_start = false;
  // 可选关键帧位置；非空时 seek 落到目标前最近关键帧（模拟 BACKWARD seek）。
  std::vector<std::chrono::nanoseconds> keyframes;

  core::Expected<SourcePacket> next(const SourceReadContext& /*context*/,
                                    StreamKind /*kind*/) override {
    if (index_ >= packets.size()) {
      return ErrorCode::container_eof;
    }
    return packets[index_++];
  }

  core::Status seek(const SourceReadContext& /*context*/,
                    std::chrono::nanoseconds timeline_ts) override {
    ++seek_calls;
    index_ = 0;
    if (seek_to_start) {
      return {};
    }
    if (!keyframes.empty()) {
      bool found = false;
      std::chrono::nanoseconds keyframe{0};
      for (const auto candidate : keyframes) {
        if (candidate <= timeline_ts && (!found || candidate > keyframe)) {
          keyframe = candidate;
          found = true;
        }
      }
      if (found) {
        while (index_ < packets.size() && packets[index_].packet.pts < keyframe) {
          ++index_;
        }
      }
      return {};
    }
    while (index_ < packets.size() && packets[index_].packet.pts < timeline_ts) {
      ++index_;
    }
    return {};
  }

  core::Status flush(const SourceReadContext& /*context*/) override {
    ++flush_calls;
    return {};
  }

 private:
  std::size_t index_ = 0;
};

// 记录调用次数、按提交顺序产帧的假解码器：实例由阶段持有，不能逐帧重建。
class FakeDecoder final : public hal::IVideoDecoder {
 public:
  int configure_calls = 0;
  int flush_calls = 0;
  int submit_calls = 0;
  bool fail_retrieve = false;

  hal::DecoderCapabilities query_capabilities() const noexcept override { return {}; }

  core::Status configure(const hal::DecoderConfig& /*config*/) override {
    ++configure_calls;
    return {};
  }

  core::Status submit_packet(const EncodedPacket& packet) override {
    ++submit_calls;
    pending_.push_back(packet);
    return {};
  }

  core::Task<core::Expected<hal::DecodedFrame>> retrieve(
      const core::VideoToken& /*token*/) override {
    if (fail_retrieve) {
      // 失败的解码会消费掉在途包，避免留下脏状态。
      if (!pending_.empty()) {
        pending_.pop_front();
      }
      co_return ErrorCode::decode_failed;
    }
    if (pending_.empty()) {
      co_return ErrorCode::not_ready;
    }

    const EncodedPacket packet = pending_.front();
    pending_.pop_front();

    core::BufferHandle handle = pool_.acquire();
    if (!handle.valid()) {
      co_return ErrorCode::decode_failed;
    }
    auto* stamp = handle.as<std::int64_t>();
    if (stamp == nullptr) {
      co_return ErrorCode::decode_failed;
    }
    *stamp = packet.pts.count();

    hal::DecodedFrame decoded;
    decoded.frame = core::FrameRef(std::move(handle));
    decoded.pts = packet.pts;
    co_return decoded;
  }

  core::Status flush() override {
    ++flush_calls;
    pending_.clear();
    return {};
  }

  std::chrono::nanoseconds latency() const noexcept override { return ms(1); }

 private:
  std::deque<EncodedPacket> pending_;
  core::FrameBufferPool pool_{core::byte_buffer_traits(sizeof(std::int64_t))};
};

core::VideoToken make_token(std::uint64_t epoch, std::int64_t pts_ms, core::TokenId id = 1) {
  core::VideoToken token;
  token.context.id = id;
  token.context.epoch = epoch;
  token.timeline_ts = ms(pts_ms);
  return token;
}

std::int64_t stamp_of(const core::VideoResult& result) {
  const auto* stamp = result.frame.as<std::int64_t>();
  return stamp == nullptr ? -1 : *stamp;
}

}  // namespace

TEST(ClipDecoder, ReusesDecoderAcross300Frames) {
  FakeSource source;
  for (int index = 0; index < 300; ++index) {
    source.packets.push_back(make_packet(index * 33));
  }

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  ClipDemuxer demux(source, io, consumer,
                   ClipDemuxer::Config{StreamKind::video, 0, DemuxRange{}, 4});
  auto owned = std::make_unique<FakeDecoder>();
  FakeDecoder* decoder = owned.get();

  core::InlineExecutor executor;
  ClipDecoderConfig config;
  config.decoder.width = 64;
  config.decoder.height = 48;

  ClipDecoder stage("decode", executor, std::move(owned), demux, config);

  for (int index = 0; index < 300; ++index) {
    const core::VideoResult result =
        core::sync_wait(stage.decode(make_token(1, index * 33, static_cast<core::TokenId>(index + 1))));
    ASSERT_EQ(result.status, core::ExecStatus::ok);
    ASSERT_TRUE(result.frame.valid());
    EXPECT_EQ(stamp_of(result), ms(index * 33).count());
  }

  EXPECT_EQ(decoder->configure_calls, 1);
  EXPECT_EQ(decoder->flush_calls, 0);
  EXPECT_EQ(decoder->submit_calls, 300);
  EXPECT_TRUE(&stage.decoder() == decoder);
}

TEST(ClipDecoder, EpochChangeFlushesAndContinuesFromSeek) {
  FakeSource source;
  source.packets = {make_packet(0), make_packet(33), make_packet(66)};

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  ClipDemuxer demux(source, io, consumer,
                   ClipDemuxer::Config{StreamKind::video, 0, DemuxRange{}, 4});
  auto owned = std::make_unique<FakeDecoder>();
  FakeDecoder* decoder = owned.get();

  core::InlineExecutor executor;
  ClipDecoderConfig config;
  ClipDecoder stage("decode", executor, std::move(owned), demux, config);

  const core::VideoResult first = core::sync_wait(stage.decode(make_token(1, 0)));
  ASSERT_EQ(first.status, core::ExecStatus::ok);
  EXPECT_EQ(stamp_of(first), ms(0).count());

  const core::VideoResult second = core::sync_wait(stage.decode(make_token(1, 33, 2)));
  ASSERT_EQ(second.status, core::ExecStatus::ok);
  EXPECT_EQ(stamp_of(second), ms(33).count());
  EXPECT_EQ(decoder->flush_calls, 0);

  // 代次变化：先 flush，再按新目标重新定位。
  const core::VideoResult third = core::sync_wait(stage.decode(make_token(2, 66, 3)));
  ASSERT_EQ(third.status, core::ExecStatus::ok);
  EXPECT_EQ(stamp_of(third), ms(66).count());
  EXPECT_EQ(decoder->flush_calls, 1);
  EXPECT_EQ(decoder->configure_calls, 1);
  EXPECT_EQ(source.seek_calls, 2);
}

TEST(ClipDecoder, EpochChangeAfterBarrierPositioningSkipsSourceSeek) {
  FakeSource source;
  source.packets = {make_packet(0), make_packet(33), make_packet(66), make_packet(99)};

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  ClipDemuxer demux(source, io, consumer,
                   ClipDemuxer::Config{StreamKind::video, 0, DemuxRange{}, 4});
  auto owned = std::make_unique<FakeDecoder>();
  FakeDecoder* decoder = owned.get();

  core::InlineExecutor executor;
  ClipDecoderConfig config;
  ClipDecoder stage("decode", executor, std::move(owned), demux, config);

  const core::VideoResult first = core::sync_wait(stage.decode(make_token(1, 0)));
  ASSERT_EQ(first.status, core::ExecStatus::ok);
  EXPECT_EQ(source.seek_calls, 1);

  // 模拟 barrier：Source 只定位一次，随后各消费者只做本地 reset。
  ASSERT_TRUE(source.seek(SourceReadContext{1, 2}, ms(66)).ok());
  const int seeks_after_position = source.seek_calls;
  demux.reset_after_reposition(2, ms(66));

  const core::VideoResult second = core::sync_wait(stage.decode(make_token(2, 66, 2)));
  ASSERT_EQ(second.status, core::ExecStatus::ok);
  EXPECT_EQ(stamp_of(second), ms(66).count());
  EXPECT_EQ(decoder->flush_calls, 1);
  // 代次切换不再重复操作 reader。
  EXPECT_EQ(source.seek_calls, seeks_after_position);
}

TEST(ClipDecoder, ConsecutiveEpochChangesLeaveNoResidue) {
  FakeSource source;
  source.packets = {make_packet(0), make_packet(33), make_packet(66), make_packet(99)};

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  ClipDemuxer demux(source, io, consumer,
                   ClipDemuxer::Config{StreamKind::video, 0, DemuxRange{}, 4});
  auto owned = std::make_unique<FakeDecoder>();
  FakeDecoder* decoder = owned.get();

  core::InlineExecutor executor;
  ClipDecoderConfig config;
  ClipDecoder stage("decode", executor, std::move(owned), demux, config);

  ASSERT_EQ(core::sync_wait(stage.decode(make_token(1, 0))).status, core::ExecStatus::ok);
  const core::VideoResult forward = core::sync_wait(stage.decode(make_token(2, 66, 2)));
  ASSERT_EQ(forward.status, core::ExecStatus::ok);
  EXPECT_EQ(stamp_of(forward), ms(66).count());

  // 连续反向 seek：必须清掉上一代次的重排缓冲，重新从 33ms 解起。
  const core::VideoResult backward = core::sync_wait(stage.decode(make_token(3, 33, 3)));
  ASSERT_EQ(backward.status, core::ExecStatus::ok);
  EXPECT_EQ(stamp_of(backward), ms(33).count());
  EXPECT_EQ(decoder->flush_calls, 2);
  EXPECT_EQ(source.seek_calls, 3);
}

TEST(ClipDecoder, DiscontinuityFlushesDecoder) {
  FakeSource source;
  source.packets = {make_packet(0), make_packet(33, true), make_packet(66)};

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  ClipDemuxer demux(source, io, consumer,
                   ClipDemuxer::Config{StreamKind::video, 0, DemuxRange{}, 4});
  auto owned = std::make_unique<FakeDecoder>();
  FakeDecoder* decoder = owned.get();

  core::InlineExecutor executor;
  ClipDecoderConfig config;
  ClipDecoder stage("decode", executor, std::move(owned), demux, config);

  const core::VideoResult first = core::sync_wait(stage.decode(make_token(1, 0)));
  ASSERT_EQ(first.status, core::ExecStatus::ok);

  const core::VideoResult second = core::sync_wait(stage.decode(make_token(1, 33, 2)));
  ASSERT_EQ(second.status, core::ExecStatus::ok);
  EXPECT_EQ(stamp_of(second), ms(33).count());
  EXPECT_EQ(decoder->flush_calls, 1);
  EXPECT_EQ(decoder->configure_calls, 1);
}

TEST(ClipDecoder, DecodeFailureMapsToFailedAndKeepsDecoder) {
  FakeSource source;
  source.packets = {make_packet(0), make_packet(33), make_packet(66)};

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  ClipDemuxer demux(source, io, consumer,
                   ClipDemuxer::Config{StreamKind::video, 0, DemuxRange{}, 4});
  auto owned = std::make_unique<FakeDecoder>();
  FakeDecoder* decoder = owned.get();
  decoder->fail_retrieve = true;

  core::InlineExecutor executor;
  ClipDecoderConfig config;
  ClipDecoder stage("decode", executor, std::move(owned), demux, config);

  const core::VideoResult failed = core::sync_wait(stage.decode(make_token(1, 0)));
  EXPECT_EQ(failed.status, core::ExecStatus::failed);
  EXPECT_EQ(failed.error, core::ExecError::execution_failed);
  EXPECT_TRUE(&stage.decoder() == decoder);

  // 失败不销毁解码器：下一次代次切换后仍可继续出帧。
  decoder->fail_retrieve = false;
  const core::VideoResult recovered = core::sync_wait(stage.decode(make_token(2, 33, 2)));
  ASSERT_EQ(recovered.status, core::ExecStatus::ok);
  EXPECT_EQ(stamp_of(recovered), ms(33).count());
  EXPECT_EQ(decoder->configure_calls, 1);
  EXPECT_EQ(decoder->flush_calls, 1);
}

TEST(ClipDecoder, MissingWhenNoFrameAtOrBeforeTarget) {
  FakeSource source;
  source.packets = {make_packet(1000)};

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  ClipDemuxer demux(source, io, consumer,
                   ClipDemuxer::Config{StreamKind::video, 0, DemuxRange{}, 4});
  auto owned = std::make_unique<FakeDecoder>();

  core::InlineExecutor executor;
  ClipDecoderConfig config;
  ClipDecoder stage("decode", executor, std::move(owned), demux, config);

  const core::VideoResult result = core::sync_wait(stage.decode(make_token(1, 0)));
  EXPECT_EQ(result.status, core::ExecStatus::missing);
}

namespace {

core::ClipRequest make_request(std::int64_t source_ts_ms, std::int64_t source_in_ms,
                               std::int64_t source_out_ms, bool reversed = false) {
  core::ClipRequest request;
  request.track = 1;
  request.clip_id = 1;
  request.asset_id = 1;
  request.source_ts = ms(source_ts_ms);
  request.source_in = ms(source_in_ms);
  request.source_out = ms(source_out_ms);
  request.reversed = reversed;
  return request;
}

core::VideoResult decode_clip(ClipDecoder& decoder, std::uint64_t epoch, core::ClipRequest request,
                              core::TokenId id = 1) {
  core::VideoToken token;
  token.context.id = id;
  token.context.epoch = epoch;
  token.timeline_ts = request.source_ts;
  return core::sync_wait(decoder.decode(token, request));
}

}  // namespace

TEST(ClipDecoder, ClipEndReturnsNoMaterialWithoutDecoding) {
  FakeSource source;
  source.packets = {make_packet(0), make_packet(33), make_packet(66)};

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  ClipDemuxer demux(source, io, consumer,
                   ClipDemuxer::Config{StreamKind::video, 0, DemuxRange{}, 4});
  auto owned = std::make_unique<FakeDecoder>();
  FakeDecoder* decoder = owned.get();

  core::InlineExecutor executor;
  ClipDecoderConfig config;
  ClipDecoder stage("decode", executor, std::move(owned), demux, config);

  // 片段终点不含：source_ts == source_out 属于编辑语义无素材，不应触发解码。
  const core::VideoResult ended = decode_clip(stage, 1, make_request(66, 0, 66));
  EXPECT_EQ(ended.status, core::ExecStatus::no_material);
  EXPECT_EQ(decoder->configure_calls, 0);
  EXPECT_EQ(source.seek_calls, 0);

  // 片段内正常出帧。
  const core::VideoResult inside = decode_clip(stage, 1, make_request(33, 0, 66), 2);
  ASSERT_EQ(inside.status, core::ExecStatus::ok);
  EXPECT_EQ(stamp_of(inside), ms(33).count());
}

TEST(ClipDecoder, ReverseClipWalksFramesBackwards) {
  FakeSource source;
  source.packets = {make_packet(0), make_packet(33), make_packet(66), make_packet(99)};
  // 两个 GOP：0ms 与 99ms 是关键帧。倒放首帧只解 [99, 99]，
  // 越过 99ms 关键帧后回退到前一 GOP（0ms 起）继续解。
  source.keyframes = {ms(0), ms(99)};

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  ClipDemuxer demux(source, io, consumer,
                   ClipDemuxer::Config{StreamKind::video, 0, DemuxRange{}, 8});
  auto owned = std::make_unique<FakeDecoder>();
  FakeDecoder* decoder = owned.get();

  core::InlineExecutor executor;
  ClipDecoderConfig config;
  ClipDecoder stage("decode", executor, std::move(owned), demux, config);

  // 倒放：源时刻从 source_in(99ms) 降到 source_out(-1ms，不含)。
  const std::vector<std::int64_t> targets{99, 66, 33, 0};
  for (std::size_t index = 0; index < targets.size(); ++index) {
    const core::VideoResult result =
        decode_clip(stage, 1, make_request(targets[index], 99, -1, true),
                    static_cast<core::TokenId>(index + 1));
    ASSERT_EQ(result.status, core::ExecStatus::ok);
    EXPECT_EQ(stamp_of(result), ms(targets[index]).count());
  }
  // 目标递减跨过 GOP 起点时回退到前一关键帧：共两次定位、一次 flush。
  // 每个 GOP 内的帧从 reorder buffer 复用，不再逐帧 seek。
  EXPECT_EQ(source.seek_calls, 2);
  EXPECT_EQ(decoder->flush_calls, 1);
}

TEST(ClipDecoder, ReducedSpeedReusesHeldFrame) {
  FakeSource source;
  source.packets = {make_packet(0), make_packet(33)};

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  ClipDemuxer demux(source, io, consumer,
                   ClipDemuxer::Config{StreamKind::video, 0, DemuxRange{}, 4});
  auto owned = std::make_unique<FakeDecoder>();

  core::InlineExecutor executor;
  ClipDecoderConfig config;
  ClipDecoder stage("decode", executor, std::move(owned), demux, config);

  // speed < 1：同一目标时刻会连续请求两拍，第二拍必须复用当前帧而不是报告缺失。
  core::VideoToken first = make_token(1, 0, 1);
  first.context.speed = 0.5;
  const core::VideoResult first_result = core::sync_wait(stage.decode(first));
  ASSERT_EQ(first_result.status, core::ExecStatus::ok);
  EXPECT_EQ(stamp_of(first_result), ms(0).count());

  core::VideoToken second = make_token(1, 0, 2);
  second.context.speed = 0.5;
  const core::VideoResult second_result = core::sync_wait(stage.decode(second));
  ASSERT_EQ(second_result.status, core::ExecStatus::ok);
  EXPECT_EQ(stamp_of(second_result), ms(0).count());
}

namespace {

// 统计投递次数：验证长解码 token 会周期性真实让出执行器（而不是一路同步恢复）。
class CountingExecutor final : public core::Executor {
 public:
  explicit CountingExecutor(core::Executor& inner) noexcept : inner_(inner) {}

  void post(std::coroutine_handle<> handle) override {
    ++posts;
    inner_.post(handle);
  }

  bool is_current() const override { return inner_.is_current(); }

  int posts = 0;

 private:
  core::Executor& inner_;
};

}  // namespace

TEST(ClipDecoder, LongSingleTokenDecodePeriodicallyYieldsExecutor) {
  // 单个 token 解码千级包：模拟倒放首帧 / seek 后补帧的长解码链。
  constexpr int kPackets = 1024;
  FakeSource source;
  source.seek_to_start = true;
  source.packets.reserve(kPackets);
  for (int index = 0; index < kPackets; ++index) {
    source.packets.push_back(make_packet(index));
  }

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  ClipDemuxer demux(source, io, consumer,
                   ClipDemuxer::Config{StreamKind::video, 0, DemuxRange{}, 4});
  auto owned = std::make_unique<FakeDecoder>();
  FakeDecoder* decoder = owned.get();

  // 真实 strand：让出时恢复被排到 drain 的下一轮，协程栈先返回再重新进入。
  core::InlineExecutor base;
  core::SerialExecutor strand(base);
  CountingExecutor executor(strand);

  ClipDecoderConfig config;
  config.max_packets_per_token = 4096;
  ClipDecoder stage("decode", executor, std::move(owned), demux, config);

  // 目标指向最后一个包：单次 execute 必须连续解码全部包才能出帧。
  const core::VideoResult result = core::sync_wait(stage.decode(make_token(1, kPackets - 1)));
  ASSERT_EQ(result.status, core::ExecStatus::ok);
  EXPECT_EQ(stamp_of(result), ms(kPackets - 1).count());
  // 每 32 包让出一次；未修复时只有 execute 起点的那一次投递。
  EXPECT_EQ(executor.posts, kPackets / 32 + 1);
  EXPECT_EQ(decoder->submit_calls, kPackets);
}

TEST(ClipDecoder, HoldsLastFrameWhenTargetFallsPastItsPts) {
  // 正放素材读完后，目标时刻落在最后一帧的呈现区间内（下一帧起点之前）：
  // 必须复用最后一帧，而不是报 end_of_stream —— 否则 clip 交界会丢一层。
  FakeSource source;
  source.packets = {make_packet(0), make_packet(33), make_packet(66)};

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  ClipDemuxer demux(source, io, consumer,
                   ClipDemuxer::Config{StreamKind::video, 0, DemuxRange{}, 4});
  auto owned = std::make_unique<FakeDecoder>();

  core::InlineExecutor executor;
  ClipDecoder stage("decode", executor, std::move(owned), demux, ClipDecoderConfig{});

  for (const std::int64_t ts : {std::int64_t{0}, std::int64_t{33}, std::int64_t{66}}) {
    const core::VideoResult result = core::sync_wait(stage.decode(make_token(1, ts)));
    ASSERT_EQ(result.status, core::ExecStatus::ok);
    EXPECT_EQ(stamp_of(result), ms(ts).count());
  }

  // 66ms 帧覆盖到下一帧起点（99ms）之前，91ms 仍应命中它。
  const core::VideoResult covered = core::sync_wait(stage.decode(make_token(1, 91)));
  ASSERT_EQ(covered.status, core::ExecStatus::ok);
  EXPECT_EQ(stamp_of(covered), ms(66).count());
}

namespace {

// 可指定单帧载荷字节数的假解码器：用于验证 FrameReorderBuffer 按字节预算淘汰。
class SizedFakeDecoder final : public hal::IVideoDecoder {
 public:
  explicit SizedFakeDecoder(std::size_t frame_bytes)
      : pool_(core::byte_buffer_traits(frame_bytes)) {}

  int flush_calls = 0;

  hal::DecoderCapabilities query_capabilities() const noexcept override { return {}; }
  core::Status configure(const hal::DecoderConfig& /*config*/) override { return {}; }

  core::Status submit_packet(const EncodedPacket& packet) override {
    pending_.push_back(packet);
    return {};
  }

  core::Task<core::Expected<hal::DecodedFrame>> retrieve(
      const core::VideoToken& /*token*/) override {
    if (pending_.empty()) {
      co_return ErrorCode::not_ready;
    }
    const EncodedPacket packet = pending_.front();
    pending_.pop_front();

    core::BufferHandle handle = pool_.acquire();
    if (!handle.valid()) {
      co_return ErrorCode::decode_failed;
    }
    *handle.as<std::int64_t>() = packet.pts.count();
    hal::DecodedFrame decoded;
    decoded.frame = core::FrameRef(std::move(handle));
    decoded.pts = packet.pts;
    co_return decoded;
  }

  core::Status flush() override {
    ++flush_calls;
    pending_.clear();
    return {};
  }

  std::chrono::nanoseconds latency() const noexcept override { return ms(1); }

 private:
  std::deque<EncodedPacket> pending_;
  core::FrameBufferPool pool_;
};

// 模拟真实 H.264/HEVC 分层 B 帧解码器（按呈现顺序输出）：
// 收到 P(120ms) 之前拒绝解出依赖它的 B(60ms)；一旦 P(120ms) 被误跳，B(60ms) 解码失败。
class HierarchicalBFrameDecoder final : public hal::IVideoDecoder {
 public:
  hal::DecoderCapabilities query_capabilities() const noexcept override { return {}; }
  core::Status configure(const hal::DecoderConfig& /*config*/) override { return {}; }

  core::Status submit_packet(const EncodedPacket& packet) override {
    if (packet.pts == ms(120)) {
      saw_ref_120_ = true;
    }
    if (packet.pts == ms(60) && !saw_ref_120_) {
      missing_ref_ = true;
      return ErrorCode::decode_failed;
    }
    dpb_.push_back(packet.pts);
    std::sort(dpb_.begin(), dpb_.end());
    // 模拟 3 帧重排深度的 DPB：按呈现顺序吐出最早帧。
    if (dpb_.size() >= 4) {
      ready_.push_back(dpb_.front());
      dpb_.erase(dpb_.begin());
    }
    return {};
  }

  core::Task<core::Expected<hal::DecodedFrame>> retrieve(
      const core::VideoToken& /*token*/) override {
    if (missing_ref_) {
      co_return ErrorCode::decode_failed;
    }
    if (ready_.empty()) {
      co_return ErrorCode::not_ready;
    }
    const std::chrono::nanoseconds pts = ready_.front();
    ready_.pop_front();
    core::BufferHandle handle = pool_.acquire();
    if (!handle.valid()) {
      co_return ErrorCode::decode_failed;
    }
    *handle.as<std::int64_t>() = pts.count();
    hal::DecodedFrame decoded;
    decoded.frame = core::FrameRef(std::move(handle));
    decoded.pts = pts;
    co_return decoded;
  }

  core::Status flush() override {
    dpb_.clear();
    ready_.clear();
    saw_ref_120_ = false;
    missing_ref_ = false;
    return {};
  }

  std::chrono::nanoseconds latency() const noexcept override { return ms(1); }

 private:
  bool saw_ref_120_ = false;
  bool missing_ref_ = false;
  std::vector<std::chrono::nanoseconds> dpb_;
  std::deque<std::chrono::nanoseconds> ready_;
  core::FrameBufferPool pool_{core::byte_buffer_traits(sizeof(std::int64_t))};
};

// 模拟 Open-GOP（CRA + RADL）：解码顺序先收 CRA(100ms)，后收早于 CRA 的 RADL(33ms, 66ms)，
// 解码器缓存 2 帧后按呈现顺序吐出（33ms, 66ms, 100ms, 133ms）。
class OpenGopRadlDecoder final : public hal::IVideoDecoder {
 public:
  hal::DecoderCapabilities query_capabilities() const noexcept override { return {}; }
  core::Status configure(const hal::DecoderConfig& /*config*/) override { return {}; }

  core::Status submit_packet(const EncodedPacket& packet) override {
    dpb_.push_back(packet.pts);
    std::sort(dpb_.begin(), dpb_.end());
    if (dpb_.size() >= 3) {
      ready_.push_back(dpb_.front());
      dpb_.erase(dpb_.begin());
    }
    return {};
  }

  core::Task<core::Expected<hal::DecodedFrame>> retrieve(
      const core::VideoToken& /*token*/) override {
    if (ready_.empty()) {
      co_return ErrorCode::not_ready;
    }
    const std::chrono::nanoseconds pts = ready_.front();
    ready_.pop_front();
    core::BufferHandle handle = pool_.acquire();
    if (!handle.valid()) {
      co_return ErrorCode::decode_failed;
    }
    *handle.as<std::int64_t>() = pts.count();
    hal::DecodedFrame decoded;
    decoded.frame = core::FrameRef(std::move(handle));
    decoded.pts = pts;
    co_return decoded;
  }

  core::Status signal_end_of_stream() override {
    ++eos_calls;
    while (!dpb_.empty()) {
      ready_.push_back(dpb_.front());
      dpb_.erase(dpb_.begin());
    }
    return {};
  }

  core::Status flush() override {
    dpb_.clear();
    ready_.clear();
    return {};
  }

  int eos_calls = 0;

  std::chrono::nanoseconds latency() const noexcept override { return ms(1); }

 private:
  std::vector<std::chrono::nanoseconds> dpb_;
  std::deque<std::chrono::nanoseconds> ready_;
  core::FrameBufferPool pool_{core::byte_buffer_traits(sizeof(std::int64_t))};
};

}  // namespace

TEST(ClipDecoder, LongGopReverseRespectsFrameBudgetAndSubGopRollbacks) {
  // 单一超长 GOP：仅 0ms 是关键帧，共 30 帧（0..290ms），帧预算上限设为 6 帧。
  FakeSource source;
  source.keyframes = {ms(0)};
  for (int i = 0; i < 30; ++i) {
    source.packets.push_back(make_packet(i * 10));
  }

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  ClipDemuxer demux(source, io, consumer,
                   ClipDemuxer::Config{StreamKind::video, 0, DemuxRange{}, 8});
  auto owned = std::make_unique<FakeDecoder>();
  FakeDecoder* decoder = owned.get();

  core::InlineExecutor executor;
  ClipDecoderConfig config;
  config.reorder_budget.max_frames = 6;
  config.reorder_budget.max_bytes = 0;
  ClipDecoder stage("decode", executor, std::move(owned), demux, config);

  core::TokenId id = 1;
  // 包含一个落在两帧间隙的目标 235ms（应落回 230ms，验证淘汰边界的间隙目标）。
  for (int i = 29; i >= 0; --i) {
    if (i == 23) {
      const core::VideoResult gap = decode_clip(stage, 1, make_request(235, 290, -1, true), id++);
      ASSERT_EQ(gap.status, core::ExecStatus::ok);
      EXPECT_EQ(stamp_of(gap), ms(230).count());
      EXPECT_TRUE(stage.reorder_cached_frames() <= std::size_t{6});
    }
    const core::VideoResult result =
        decode_clip(stage, 1, make_request(i * 10, 290, -1, true), id++);
    ASSERT_EQ(result.status, core::ExecStatus::ok);
    EXPECT_EQ(stamp_of(result), ms(i * 10).count());
    EXPECT_TRUE(stage.reorder_cached_frames() <= std::size_t{6});
  }

  // 单个超长 GOP 被自动切成多段子窗口回退解码，内存严格不超过 6 帧。
  EXPECT_TRUE(source.seek_calls > 1);
  EXPECT_TRUE(decoder->flush_calls > 0);
}

TEST(ClipDecoder, LongGopReverseRespectsByteBudget) {
  constexpr std::size_t kFrameBytes = 1024;
  constexpr std::size_t kBudgetBytes = 4 * kFrameBytes;
  FakeSource source;
  source.keyframes = {ms(0)};
  for (int i = 0; i < 20; ++i) {
    source.packets.push_back(make_packet(i * 10));
  }

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  ClipDemuxer demux(source, io, consumer,
                   ClipDemuxer::Config{StreamKind::video, 0, DemuxRange{}, 8});
  auto owned = std::make_unique<SizedFakeDecoder>(kFrameBytes);
  SizedFakeDecoder* decoder = owned.get();

  core::InlineExecutor executor;
  ClipDecoderConfig config;
  config.reorder_budget.max_frames = 0;
  config.reorder_budget.max_bytes = kBudgetBytes;
  ClipDecoder stage("decode", executor, std::move(owned), demux, config);

  for (int i = 19; i >= 0; --i) {
    const core::VideoResult result =
        decode_clip(stage, 1, make_request(i * 10, 190, -1, true),
                    static_cast<core::TokenId>(20 - i));
    ASSERT_EQ(result.status, core::ExecStatus::ok);
    EXPECT_EQ(stamp_of(result), ms(i * 10).count());
    EXPECT_TRUE(stage.reorder_cached_bytes() <= kBudgetBytes);
  }
  EXPECT_TRUE(decoder->flush_calls > 0);
}

TEST(ClipDecoder, ReverseHierarchicalBFramesDoNotSkipReferencePackets) {
  // 分层 B 帧解码顺序：I(0), P(80), B(40), P(120, ref for 60), B(60), P(160), P(200), P(240)。
  // 倒放目标 60ms 时，必须正常提交 PTS 大于目标的参考包 P(120ms)，使 B(60ms) 完整解码。
  FakeSource source;
  source.keyframes = {ms(0)};
  source.packets = {make_packet(0),   make_packet(80),  make_packet(40),  make_packet(120),
                    make_packet(60),  make_packet(160), make_packet(200), make_packet(240)};

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  ClipDemuxer demux(source, io, consumer,
                   ClipDemuxer::Config{StreamKind::video, 0, DemuxRange{}, 8});
  auto owned = std::make_unique<HierarchicalBFrameDecoder>();

  core::InlineExecutor executor;
  ClipDecoder stage("decode", executor, std::move(owned), demux, ClipDecoderConfig{});

  const std::vector<std::int64_t> targets{80, 60, 40, 0};
  for (std::size_t i = 0; i < targets.size(); ++i) {
    const core::VideoResult result =
        decode_clip(stage, 1, make_request(targets[i], 80, -1, true),
                    static_cast<core::TokenId>(i + 1));
    ASSERT_EQ(result.status, core::ExecStatus::ok);
    EXPECT_EQ(stamp_of(result), ms(targets[i]).count());
  }
}

TEST(ClipDecoder, OpenGopLeadingRadlFramesBeforeKeyframePtsAreNotDropped) {
  // Open-GOP 解码顺序：首包是 CRA(100ms)，随后两包 RADL 引导帧 pts=33ms, 66ms 早于 CRA。
  FakeSource source;
  source.keyframes = {ms(100)};
  source.seek_to_start = true;
  source.packets = {make_packet(100), make_packet(33), make_packet(66), make_packet(133),
                    make_packet(166), make_packet(200)};

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  ClipDemuxer demux(source, io, consumer,
                   ClipDemuxer::Config{StreamKind::video, 0, DemuxRange{}, 8});
  auto owned = std::make_unique<OpenGopRadlDecoder>();

  core::InlineExecutor executor;
  ClipDecoder stage("decode", executor, std::move(owned), demux, ClipDecoderConfig{});

  // 正放请求早于首包 CRA(100ms) 的引导帧 33ms 与 66ms：必须成功出帧，不得误判 missing。
  const core::VideoResult f1 = core::sync_wait(stage.decode(make_token(1, 33, 1)));
  ASSERT_EQ(f1.status, core::ExecStatus::ok);
  EXPECT_EQ(stamp_of(f1), ms(33).count());

  const core::VideoResult f2 = core::sync_wait(stage.decode(make_token(1, 66, 2)));
  ASSERT_EQ(f2.status, core::ExecStatus::ok);
  EXPECT_EQ(stamp_of(f2), ms(66).count());

  const core::VideoResult f3 = core::sync_wait(stage.decode(make_token(1, 100, 3)));
  ASSERT_EQ(f3.status, core::ExecStatus::ok);
  EXPECT_EQ(stamp_of(f3), ms(100).count());

  // 倒放跨过 CRA(100ms) 继续回到 66ms / 33ms：不得因首包 100ms 提前误判 EOS。
  const std::vector<std::int64_t> rev_targets{133, 100, 66, 33};
  for (std::size_t i = 0; i < rev_targets.size(); ++i) {
    const core::VideoResult rev =
        decode_clip(stage, 2, make_request(rev_targets[i], 133, 0, true),
                    static_cast<core::TokenId>(10 + i));
    ASSERT_EQ(rev.status, core::ExecStatus::ok);
    EXPECT_EQ(stamp_of(rev), ms(rev_targets[i]).count());
  }
}

TEST(ClipDecoder, DrainsBufferedTailFramesOnContainerEof) {
  // OpenGopRadlDecoder 内部 DPB 会保留最后 2 帧直到收到 signal_end_of_stream()。
  // 验证容器到达 EOF 时，ClipDecoder 必须排空解码器尾帧，正放/倒放片尾均不丢帧。
  FakeSource source;
  source.keyframes = {ms(0)};
  source.seek_to_start = true;
  source.packets = {make_packet(0), make_packet(33), make_packet(66), make_packet(99),
                    make_packet(132)};

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  ClipDemuxer demux(source, io, consumer,
                   ClipDemuxer::Config{StreamKind::video, 0, DemuxRange{}, 8});
  auto owned = std::make_unique<OpenGopRadlDecoder>();
  OpenGopRadlDecoder* decoder = owned.get();

  core::InlineExecutor executor;
  ClipDecoder stage("decode", executor, std::move(owned), demux, ClipDecoderConfig{});

  // 正放取最尾两帧 99ms 与 132ms：若未 signal_end_of_stream 则会永远卡在 DPB 里取不到。
  for (const std::int64_t ts : {std::int64_t{0}, std::int64_t{33}, std::int64_t{66},
                                std::int64_t{99}, std::int64_t{132}}) {
    const core::VideoResult res = core::sync_wait(stage.decode(make_token(1, ts)));
    ASSERT_EQ(res.status, core::ExecStatus::ok);
    EXPECT_EQ(stamp_of(res), ms(ts).count());
  }
  EXPECT_EQ(decoder->eos_calls, 1);

  // 倒放直接从最后一帧 132ms 起播：也必须排空尾帧并完整回退到 0ms。
  const std::vector<std::int64_t> rev_targets{132, 99, 66, 33, 0};
  for (std::size_t i = 0; i < rev_targets.size(); ++i) {
    const core::VideoResult res =
        decode_clip(stage, 2, make_request(rev_targets[i], 132, -1, true),
                    static_cast<core::TokenId>(20 + i));
    ASSERT_EQ(res.status, core::ExecStatus::ok);
    EXPECT_EQ(stamp_of(res), ms(rev_targets[i]).count());
  }
  EXPECT_EQ(decoder->eos_calls, 2);
}

TEST(ClipDecoder, ForwardLongGopSeekPrunesDeadFramesToConstantPoolFootprint) {
  // 正放 Seek 到 120 帧超长 GOP 尾部（1190ms）：即使预算设得很大（max_frames=1000），
  // 正放追帧期间也必须实时释放 <= target 的旧废帧，解码器帧池峰值仅占 1~2 帧而非 120 帧。
  class PoolPeakDecoder final : public hal::IVideoDecoder {
   public:
    hal::DecoderCapabilities query_capabilities() const noexcept override { return {}; }
    core::Status configure(const hal::DecoderConfig& /*config*/) override { return {}; }

    core::Status submit_packet(const EncodedPacket& packet) override {
      pending_.push_back(packet);
      return {};
    }

    core::Task<core::Expected<hal::DecodedFrame>> retrieve(
        const core::VideoToken& /*token*/) override {
      if (pending_.empty()) {
        co_return ErrorCode::not_ready;
      }
      const EncodedPacket packet = pending_.front();
      pending_.pop_front();
      core::BufferHandle handle = pool_.acquire();
      *handle.as<std::int64_t>() = packet.pts.count();
      if (pool_.live_count() > peak_in_use) {
        peak_in_use = pool_.live_count();
      }
      hal::DecodedFrame decoded;
      decoded.frame = core::FrameRef(std::move(handle));
      decoded.pts = packet.pts;
      co_return decoded;
    }

    core::Status flush() override {
      pending_.clear();
      return {};
    }

    std::chrono::nanoseconds latency() const noexcept override { return ms(1); }
    std::size_t fabricated_count() const noexcept { return pool_.fabricated_count(); }

    std::size_t peak_in_use = 0;

   private:
    std::deque<EncodedPacket> pending_;
    core::FrameBufferPool pool_{core::byte_buffer_traits(sizeof(std::int64_t))};
  };

  FakeSource source;
  source.seek_to_start = true;
  for (int i = 0; i < 120; ++i) {
    source.packets.push_back(make_packet(i * 10));
  }

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  ClipDemuxer demux(source, io, consumer,
                   ClipDemuxer::Config{StreamKind::video, 0, DemuxRange{}, 4});
  auto owned = std::make_unique<PoolPeakDecoder>();
  PoolPeakDecoder* decoder = owned.get();

  core::InlineExecutor executor;
  ClipDecoderConfig config;
  config.reorder_budget.max_frames = 1000;
  config.reorder_budget.max_bytes = 0;
  ClipDecoder stage("decode", executor, std::move(owned), demux, config);

  const core::VideoResult res = core::sync_wait(stage.decode(make_token(1, 1185, 1)));
  ASSERT_EQ(res.status, core::ExecStatus::ok);
  EXPECT_EQ(stamp_of(res), ms(1180).count());
  // 追赶 119 帧过程中帧池并发占用与真实分配数均恒定 <= 2，绝不囤积整段 GOP。
  EXPECT_TRUE(decoder->peak_in_use <= std::size_t{2});
  EXPECT_TRUE(decoder->fabricated_count() <= std::size_t{2});
}

TEST(ClipDecoder, LongGopReverseSubMicrosecondOffsetAfterRollbackDoesNotReturnEos) {
  // 复现 60fps 长 GOP（250 帧）倒放跨 GOP / 子窗口回退时，时间线 30fps 有理数取整与源帧 PTS
  // 存在亚微秒差（如 333ns）导致的黑帧 bug：
  // 回退后刚解出比 target 仅小 333ns 的帧时，安全点尚未满足（frames_.back().pts < target），
  // 但 last_decoded_pts_ + 1us >= target；若 evicted_before_target 未校验目标确实早于当前
  // 保留窗口，会在 gop_seek_armed_==false 时误判 end_of_stream 造成每 1 秒丢 1 帧黑屏。
  FakeSource source;
  source.keyframes = {ms(0), ms(300)};
  for (int i = 0; i < 40; ++i) {
    source.packets.push_back(make_packet(i * 10));
  }

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  ClipDemuxer demux(source, io, consumer,
                   ClipDemuxer::Config{StreamKind::video, 0, DemuxRange{}, 8});
  auto owned = std::make_unique<FakeDecoder>();

  core::InlineExecutor executor;
  ClipDecoderConfig config;
  config.reorder_budget.max_frames = 6;
  config.reorder_budget.max_bytes = 0;
  ClipDecoder stage("decode", executor, std::move(owned), demux, config);

  auto make_ns_request = [](std::chrono::nanoseconds ts) {
    core::ClipRequest req;
    req.clip_id = 1;
    req.asset_id = 1;
    req.source_ts = ts;
    req.source_in = ms(350);
    req.source_out = ms(-1);
    req.reversed = true;
    return req;
  };

  core::TokenId id = 1;
  // 先从第二个 GOP（300ms）进入倒放。
  const core::VideoResult first = decode_clip(stage, 1, make_ns_request(ms(300)), id++);
  ASSERT_EQ(first.status, core::ExecStatus::ok);
  EXPECT_EQ(stamp_of(first), ms(300).count());

  // 跨入第一个长 GOP（0..290ms），目标比帧 280ms 大 333ns（落在 1us 容差内但未达安全点），
  // 随后继续跨多个 6 帧淘汰边界倒放：每一帧都必须命中而非误判 EOS。
  const std::vector<std::int64_t> ms_targets{280, 270, 220, 210, 160, 150, 100, 90, 40, 0};
  for (std::int64_t target_ms : ms_targets) {
    const std::chrono::nanoseconds target_ns = ms(target_ms) + std::chrono::nanoseconds(333);
    const core::VideoResult res = decode_clip(stage, 1, make_ns_request(target_ns), id++);
    ASSERT_EQ(res.status, core::ExecStatus::ok);
    EXPECT_EQ(stamp_of(res), ms(target_ms).count());
  }
}

TEST(ClipDecoder, SameGopForwardContinuationSkipsFlushAndSeek) {
  FakeSource source;
  source.keyframes = {ms(0), ms(100)};
  for (int i = 0; i < 20; ++i) {
    source.packets.push_back(make_packet(i * 10));
  }

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  ClipDemuxer demux(source, io, consumer,
                   ClipDemuxer::Config{StreamKind::video, 0, DemuxRange{}, 4, 8});
  auto owned = std::make_unique<FakeDecoder>();
  FakeDecoder* decoder = owned.get();

  core::InlineExecutor executor;
  ClipDecoder stage("decode", executor, std::move(owned), demux, ClipDecoderConfig{});

  auto make_fwd_request = [](std::int64_t ts_ms) {
    core::ClipRequest req;
    req.clip_id = 1;
    req.asset_id = 1;
    req.source_ts = ms(ts_ms);
    req.source_in = ms(0);
    req.source_out = ms(200);
    req.reversed = false;
    return req;
  };

  // 代次 1：解码至 30ms（位于第 1 个 GOP 0..90ms 内）。
  const core::VideoResult r1 = decode_clip(stage, 1, make_fwd_request(30), 1);
  ASSERT_EQ(r1.status, core::ExecStatus::ok);
  EXPECT_EQ(stamp_of(r1), ms(30).count());
  EXPECT_EQ(source.seek_calls, 1);
  EXPECT_EQ(decoder->flush_calls, 0);
  EXPECT_EQ(stage.flush_count(), std::uint64_t{0});

  const auto snap1 = stage.cursor_snapshot();
  EXPECT_TRUE(snap1.active);
  EXPECT_TRUE(snap1.can_continue_forward);
  ASSERT_TRUE(snap1.last_decoded_pts.has_value());
  EXPECT_TRUE(*snap1.last_decoded_pts >= ms(30));

  // 代次 2：软打断保留缓存后走同 GOP 前向续解到 70ms -> 0 次额外 seek，0 次 flush。
  demux.abort(/*preserve_cache=*/true);
  EXPECT_TRUE(demux.can_continue());
  demux.continue_after_epoch(2, ms(70));
  demux.clear_abort();

  const core::VideoResult r2 = decode_clip(stage, 2, make_fwd_request(70), 2);
  ASSERT_EQ(r2.status, core::ExecStatus::ok);
  EXPECT_EQ(stamp_of(r2), ms(70).count());
  EXPECT_EQ(source.seek_calls, 1);
  EXPECT_EQ(decoder->flush_calls, 0);
  EXPECT_EQ(stage.flush_count(), std::uint64_t{0});

  // 代次 3：跨 GOP 硬定位到 140ms -> 正常执行 1 次 flush 并准确出帧。
  ASSERT_TRUE(source.seek(SourceReadContext{0, 3}, ms(140)).ok());
  demux.reset_after_reposition(3, ms(140));
  const core::VideoResult r3 = decode_clip(stage, 3, make_fwd_request(140), 3);
  ASSERT_EQ(r3.status, core::ExecStatus::ok);
  EXPECT_EQ(stamp_of(r3), ms(140).count());
  EXPECT_EQ(source.seek_calls, 2);
  EXPECT_EQ(decoder->flush_calls, 1);
  EXPECT_EQ(stage.flush_count(), std::uint64_t{1});
}

TEST(ClipDecoder, DroppedCachePreventsContinuationAndForcesSafeReset) {
  FakeSource source;
  source.keyframes = {ms(0), ms(100)};
  for (int i = 0; i < 20; ++i) {
    source.packets.push_back(make_packet(i * 10));
  }

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  ClipDemuxer demux(source, io, consumer,
                   ClipDemuxer::Config{StreamKind::video, 0, DemuxRange{}, 4, 8});
  auto owned = std::make_unique<FakeDecoder>();
  FakeDecoder* decoder = owned.get();

  core::InlineExecutor executor;
  ClipDecoder stage("decode", executor, std::move(owned), demux, ClipDecoderConfig{});

  auto make_fwd_request = [](std::int64_t ts_ms) {
    core::ClipRequest req;
    req.clip_id = 1;
    req.asset_id = 1;
    req.source_ts = ms(ts_ms);
    req.source_in = ms(0);
    req.source_out = ms(200);
    req.reversed = false;
    return req;
  };

  const core::VideoResult r1 = decode_clip(stage, 1, make_fwd_request(30), 1);
  ASSERT_EQ(r1.status, core::ExecStatus::ok);
  EXPECT_TRUE(demux.can_continue());

  // 硬打断清空预读缓存后，can_continue 必须变 false，防止丢包续解。
  demux.abort(/*preserve_cache=*/false);
  EXPECT_FALSE(demux.can_continue());

  // 走硬定位恢复后，can_continue 恢复 true 且帧精确。
  ASSERT_TRUE(source.seek(SourceReadContext{0, 2}, ms(70)).ok());
  demux.reset_after_reposition(2, ms(70));
  demux.clear_abort();
  EXPECT_TRUE(demux.can_continue());

  const core::VideoResult r2 = decode_clip(stage, 2, make_fwd_request(70), 2);
  ASSERT_EQ(r2.status, core::ExecStatus::ok);
  EXPECT_EQ(stamp_of(r2), ms(70).count());
  EXPECT_EQ(decoder->flush_calls, 1);
}

TEST(ClipDecoder, BackwardScrubNudgeIsServedFromBuffer) {
  FakeSource source;
  source.keyframes = {ms(0)};
  for (int i = 0; i < 20; ++i) {
    source.packets.push_back(make_packet(i * 10));
  }

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  ClipDemuxer demux(source, io, consumer,
                   ClipDemuxer::Config{StreamKind::video, 0, DemuxRange{}, 4, 8});
  auto owned = std::make_unique<FakeDecoder>();
  FakeDecoder* decoder = owned.get();

  core::InlineExecutor executor;
  ClipDecoder stage("decode", executor, std::move(owned), demux, ClipDecoderConfig{});

  auto make_fwd_request = [](std::int64_t ts_ms) {
    core::ClipRequest req;
    req.clip_id = 1;
    req.asset_id = 1;
    req.source_ts = ms(ts_ms);
    req.source_in = ms(0);
    req.source_out = ms(200);
    req.reversed = false;
    return req;
  };
  // 反向 scrub：时间线轴方向 -1，源时刻递减。
  auto decode_backward = [&](std::uint64_t epoch, std::int64_t ts_ms) {
    core::VideoToken token;
    token.context.id = 1;
    token.context.epoch = epoch;
    token.timeline_ts = ms(ts_ms);
    token.scrub.active = true;
    token.scrub.accuracy = core::SeekAccuracy::exact;
    token.scrub.timeline_direction = -1;
    return core::sync_wait(stage.decode(token, make_fwd_request(ts_ms)));
  };

  // 第一步反向落点：一次定位后解到 70ms，反向消费保留 [0, 60]。
  const core::VideoResult first = decode_backward(1, 70);
  ASSERT_EQ(first.status, core::ExecStatus::ok);
  EXPECT_EQ(stamp_of(first), ms(70).count());
  EXPECT_EQ(source.seek_calls, 1);

  // 往回挪一帧：目标已在已解缓冲窗口内，必须纯查表返回。
  for (const std::int64_t target_ms : {60, 50}) {
    const core::VideoResult nudged =
        decode_backward(static_cast<std::uint64_t>(target_ms), target_ms);
    ASSERT_EQ(nudged.status, core::ExecStatus::ok);
    EXPECT_EQ(stamp_of(nudged), ms(target_ms).count());
  }

  // 零额外定位、零额外 flush：不再重解整个 GOP。
  EXPECT_EQ(source.seek_calls, 1);
  EXPECT_EQ(stage.flush_count(), std::uint64_t{0});
  EXPECT_EQ(decoder->flush_calls, 0);
}

TEST(ClipDecoder, StreamBreakBeforeLayer0CacheHitForcesFlushAndSeekOnAdvance) {
  FakeSource source;
  source.keyframes = {ms(0), ms(100)};
  for (int i = 0; i < 20; ++i) {
    source.packets.push_back(make_packet(i * 10));
  }

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  ClipDemuxer demux(source, io, consumer,
                   ClipDemuxer::Config{StreamKind::video, 0, DemuxRange{}, 4, 8});
  auto owned = std::make_unique<FakeDecoder>();
  FakeDecoder* decoder = owned.get();

  core::InlineExecutor executor;
  ClipDecoder stage("decode", executor, std::move(owned), demux, ClipDecoderConfig{});

  auto make_fwd_request = [](std::int64_t ts_ms) {
    core::ClipRequest req;
    req.clip_id = 1;
    req.asset_id = 1;
    req.source_ts = ms(ts_ms);
    req.source_in = ms(0);
    req.source_out = ms(200);
    req.reversed = false;
    return req;
  };

  // 代次 1 正常解码到 30ms。
  const core::VideoResult r1 = decode_clip(stage, 1, make_fwd_request(30), 1);
  ASSERT_EQ(r1.status, core::ExecStatus::ok);
  EXPECT_EQ(stamp_of(r1), ms(30).count());
  const int seeks_after_r1 = source.seek_calls;

  // 模拟预读被硬打断丢包（stream_dropped=true）。
  demux.abort(/*preserve_cache=*/false);
  EXPECT_TRUE(demux.stream_dropped());

  // 代次 2 在 30ms 命中第 0 层缓存：可直接返回缓存帧，但绝不能把 epoch_ 刷成干净态。
  demux.continue_after_epoch(2, ms(30));
  const core::VideoResult r2 = decode_clip(stage, 2, make_fwd_request(30), 2);
  ASSERT_EQ(r2.status, core::ExecStatus::ok);
  EXPECT_EQ(stamp_of(r2), ms(30).count());

  // 同代次 2 继续向前推进到 50ms（超出缓存）：必须强制 flush + seek 重建参考链，绝不跨缺口喂包。
  const core::VideoResult r3 = decode_clip(stage, 2, make_fwd_request(50), 3);
  ASSERT_EQ(r3.status, core::ExecStatus::ok);
  EXPECT_EQ(stamp_of(r3), ms(50).count());
  EXPECT_TRUE(decoder->flush_calls >= 1);
  EXPECT_TRUE(source.seek_calls > seeks_after_r1);
}

TEST(ClipDecoder, NormalSequentialAdvanceAcrossKeyframeDoesNotSpuriouslyFlushOrSeek) {
  FakeSource source;
  source.keyframes = {ms(0), ms(100)};
  for (int i = 0; i < 20; ++i) {
    source.packets.push_back(make_packet(i * 33));
  }

  core::KeyframeIndex kf_index;
  // 模拟 MP4 AVIndexEntry 的 DTS 偏移：实际关键帧在 132ms，但索引时间戳记录在 99ms。
  kf_index.assign({core::Keyframe{ms(0), 0}, core::Keyframe{ms(99), 100}});

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  ClipDemuxer demux(source, io, consumer,
                   ClipDemuxer::Config{StreamKind::video, 0, DemuxRange{}, 4, 8});
  auto owned = std::make_unique<FakeDecoder>();
  FakeDecoder* decoder = owned.get();

  core::InlineExecutor executor;
  ClipDecoderConfig config;
  config.decoder.fps_numerator = 30;
  config.decoder.fps_denominator = 1;
  config.keyframes = &kf_index;
  ClipDecoder stage("decode", executor, std::move(owned), demux, config);

  auto make_fwd_request = [](std::int64_t ts_ms) {
    core::ClipRequest req;
    req.clip_id = 1;
    req.asset_id = 1;
    req.source_ts = ms(ts_ms);
    req.source_in = ms(0);
    req.source_out = ms(700);
    req.reversed = false;
    return req;
  };

  for (int i = 0; i < 8; ++i) {
    const core::VideoResult res =
        decode_clip(stage, 1, make_fwd_request(i * 33), static_cast<core::TokenId>(i + 1));
    ASSERT_EQ(res.status, core::ExecStatus::ok);
    EXPECT_EQ(stamp_of(res), ms(i * 33).count());
  }
  // 正常顺播跨过 99ms/132ms 关键帧边界：仅首帧 1 次定位，0 次无谓 flush 或倒退 seek。
  EXPECT_EQ(source.seek_calls, 1);
  EXPECT_EQ(decoder->flush_calls, 0);
  EXPECT_EQ(stage.flush_count(), std::uint64_t{0});
}

TEST(ClipDecoder, ForwardSeekOvershootingGopTailFallsBackToPreviousKeyframe) {
  // 模拟 MP4 AVIndexEntry 存 DTS（DTS < PTS）导致 seek 到上一 GOP 末尾 B 帧重排区时，
  // 容器误落到下一个 GOP 开头（首帧 PTS > source_ts）的真实场景：
  // GOP 0: 0..200ms（索引 0ms）；GOP 1: 索引 DTS=160ms，但真实 IDR PTS=240ms。
  class DtsShiftSource final : public IEncodedPacketSource {
   public:
    std::vector<SourcePacket> packets;
    std::size_t index = 0;
    int seek_calls = 0;
    std::vector<std::chrono::nanoseconds> seek_targets;

    core::Expected<SourcePacket> next(const SourceReadContext& /*context*/,
                                      StreamKind /*kind*/) override {
      if (index >= packets.size()) {
        return ErrorCode::container_eof;
      }
      return packets[index++];
    }

    core::Status seek(const SourceReadContext& /*context*/,
                      std::chrono::nanoseconds timeline_ts) override {
      ++seek_calls;
      seek_targets.push_back(timeline_ts);
      // 模拟 av_seek_frame 按 DTS 索引定位：target >= 160ms 落到 GOP 1（PTS=240ms），
      // target < 160ms 落到 GOP 0（PTS=0ms）。
      const std::chrono::nanoseconds landing_pts = timeline_ts >= ms(160) ? ms(240) : ms(0);
      index = 0;
      while (index < packets.size() && packets[index].packet.pts < landing_pts) {
        ++index;
      }
      return {};
    }

    core::Status flush(const SourceReadContext& /*context*/) override { return {}; }
  };

  DtsShiftSource source;
  for (const std::int64_t t : {0, 40, 80, 120, 160, 200, 240, 280, 320}) {
    source.packets.push_back(make_packet(t));
  }

  core::KeyframeIndex kf_index;
  kf_index.assign({core::Keyframe{ms(0), 0}, core::Keyframe{ms(160), 100}});

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  ClipDemuxer demux(source, io, consumer,
                   ClipDemuxer::Config{StreamKind::video, 0, DemuxRange{}, 4, 8});
  auto owned = std::make_unique<FakeDecoder>();

  core::InlineExecutor executor;
  ClipDecoderConfig config;
  config.decoder.fps_numerator = 25;
  config.decoder.fps_denominator = 1;
  config.keyframes = &kf_index;
  ClipDecoder stage("decode", executor, std::move(owned), demux, config);

  core::ClipRequest req;
  req.clip_id = 1;
  req.asset_id = 1;
  req.source_ts = ms(200);
  req.source_in = ms(0);
  req.source_out = ms(360);
  req.reversed = false;

  const core::VideoResult res = decode_clip(stage, 1, req, 1);
  ASSERT_EQ(res.status, core::ExecStatus::ok);
  EXPECT_EQ(stamp_of(res), ms(200).count());
  // 首 seek(200ms) 因 DTS 偏移落到 240ms > 200ms，触发 1 次回退到前一个关键帧 0ms 并精准解出 200ms。
  ASSERT_EQ(source.seek_calls, 2);
  EXPECT_EQ(source.seek_targets[0], ms(200));
  EXPECT_EQ(source.seek_targets[1], ms(0));
  EXPECT_EQ(stage.flush_count(), std::uint64_t{1});
}

TEST(ClipDecoder, SkipsHevcNonReferenceSlicesWhenBehindInPlayback) {
  // 构造带 HEVC NAL 头的压缩包（HVCC 4 字节长度前缀与 Annex-B 起始码），验证：
  // 1) 落后追帧时 SLNR 偶数非参考类型（TRAIL_N=0, TSA_N=2, STSA_N=4, RADL_N=6, RASL_N=8）被安全跳过；
  // 2) 参考帧（IDR=19, TRAIL_R=1, TSA_R=3, CRA=21）及非参考+参考混装包绝不误丢。
  auto make_hevc_nal = [](std::uint8_t nal_type, std::uint8_t tid_plus1 = 1) {
    return std::vector<std::uint8_t>{static_cast<std::uint8_t>((nal_type & 0x3FU) << 1),
                                     static_cast<std::uint8_t>(tid_plus1 & 0x07U), 0xAA, 0xBB};
  };
  auto make_hvcc_packet = [&](std::int64_t pts_ms, std::initializer_list<std::uint8_t> nal_types,
                              bool key_frame) {
    auto bytes = std::make_shared<std::vector<std::uint8_t>>();
    for (const std::uint8_t t : nal_types) {
      const auto nal = make_hevc_nal(t);
      const std::uint32_t len = static_cast<std::uint32_t>(nal.size());
      bytes->push_back(static_cast<std::uint8_t>((len >> 24) & 0xFFU));
      bytes->push_back(static_cast<std::uint8_t>((len >> 16) & 0xFFU));
      bytes->push_back(static_cast<std::uint8_t>((len >> 8) & 0xFFU));
      bytes->push_back(static_cast<std::uint8_t>(len & 0xFFU));
      bytes->insert(bytes->end(), nal.begin(), nal.end());
    }
    SourcePacket sp;
    sp.packet.kind = StreamKind::video;
    sp.packet.pts = ms(pts_ms);
    sp.packet.dts = ms(pts_ms);
    sp.packet.is_key_frame = key_frame;
    sp.packet.bitstream_format = hal::BitstreamFormat::avcc;
    sp.packet.data = std::span<const std::uint8_t>(bytes->data(), bytes->size());
    sp.packet.owner = std::move(bytes);
    return sp;
  };
  auto make_annexb_packet = [&](std::int64_t pts_ms, std::initializer_list<std::uint8_t> nal_types,
                                bool key_frame) {
    auto bytes = std::make_shared<std::vector<std::uint8_t>>();
    for (const std::uint8_t t : nal_types) {
      const auto nal = make_hevc_nal(t);
      bytes->push_back(0x00);
      bytes->push_back(0x00);
      bytes->push_back(0x00);
      bytes->push_back(0x01);
      bytes->insert(bytes->end(), nal.begin(), nal.end());
    }
    SourcePacket sp;
    sp.packet.kind = StreamKind::video;
    sp.packet.pts = ms(pts_ms);
    sp.packet.dts = ms(pts_ms);
    sp.packet.is_key_frame = key_frame;
    sp.packet.bitstream_format = hal::BitstreamFormat::annexb;
    sp.packet.data = std::span<const std::uint8_t>(bytes->data(), bytes->size());
    sp.packet.owner = std::move(bytes);
    return sp;
  };

  class RecordingDecoder final : public hal::IVideoDecoder {
   public:
    hal::DecoderCapabilities query_capabilities() const noexcept override { return {}; }
    core::Status configure(const hal::DecoderConfig&) override { return {}; }
    core::Status submit_packet(const EncodedPacket& packet) override {
      submitted_pts_ms.push_back(
          std::chrono::duration_cast<std::chrono::milliseconds>(packet.pts).count());
      pending_.push_back(packet);
      return {};
    }
    core::Task<core::Expected<hal::DecodedFrame>> retrieve(const core::VideoToken&) override {
      if (pending_.empty()) {
        co_return ErrorCode::not_ready;
      }
      const EncodedPacket pkt = pending_.front();
      pending_.pop_front();
      auto handle = pool_.acquire();
      if (!handle) {
        co_return ErrorCode::decode_failed;
      }
      *static_cast<std::int64_t*>(handle.data()) = pkt.pts.count();
      hal::DecodedFrame out;
      out.frame = core::FrameRef(std::move(handle));
      out.pts = pkt.pts;
      co_return out;
    }
    core::Status flush() override {
      pending_.clear();
      return {};
    }
    std::chrono::nanoseconds latency() const noexcept override { return ms(1); }

    std::vector<std::int64_t> submitted_pts_ms;

   private:
    std::deque<EncodedPacket> pending_;
    core::FrameBufferPool pool_{core::byte_buffer_traits(sizeof(std::int64_t))};
  };

  FakeSource source;
  source.seek_to_start = true;
  // 0ms: IDR(19) 必提交
  source.packets.push_back(make_hvcc_packet(0, {32, 33, 34, 19}, true));
  // 40ms: AUD(35) + TRAIL_N(0) 非参考 -> 落后时应跳过
  source.packets.push_back(make_hvcc_packet(40, {35, 0}, false));
  // 80ms: TRAIL_R(1) 参考 -> 必提交
  source.packets.push_back(make_hvcc_packet(80, {1}, false));
  // 120ms: TSA_N(2) 非参考 (Annex-B) -> 落后时应跳过
  source.packets.push_back(make_annexb_packet(120, {39, 2}, false));
  // 160ms: RASL_N(8) + TRAIL_R(1) 混装 -> 含参考 slice，必提交
  source.packets.push_back(make_hvcc_packet(160, {8, 1}, false));
  // 200ms: RADL_N(6) 非参考 -> 落后时应跳过
  source.packets.push_back(make_hvcc_packet(200, {6}, false));
  // 240ms: STSA_N(4) 非参考 -> 落后时应跳过
  source.packets.push_back(make_annexb_packet(240, {4}, false));
  // 280ms: 目标前 2 帧内（处于 1.7Δ 保护边距或目标附近）：TRAIL_N(0) 不跳过
  source.packets.push_back(make_hvcc_packet(280, {0}, false));
  // 320ms: TRAIL_N(0) 目标帧，必提交
  source.packets.push_back(make_hvcc_packet(320, {0}, false));
  // 360ms: 安全点帧
  source.packets.push_back(make_hvcc_packet(360, {1}, false));

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  ClipDemuxer demux(source, io, consumer,
                   ClipDemuxer::Config{StreamKind::video, 0, DemuxRange{}, 4, 16});
  auto owned = std::make_unique<RecordingDecoder>();
  RecordingDecoder* rec = owned.get();

  core::InlineExecutor executor;
  ClipDecoderConfig config;
  config.decoder.fps_numerator = 25;  // 1 帧 = 40ms, forward_margin = 68ms
  config.decoder.fps_denominator = 1;
  config.decoder.selected_capabilities.codec = "hevc";
  config.skip_non_reference_when_behind = true;
  ClipDecoder stage("decode", executor, std::move(owned), demux, config);

  const core::VideoResult res = core::sync_wait(stage.decode(make_token(1, 320, 1)));
  ASSERT_EQ(res.status, core::ExecStatus::ok);
  EXPECT_EQ(stamp_of(res), ms(320).count());

  // 40 / 120 / 200 / 240ms 均为安全边距（320 - 68 = 252ms）之前的纯 SLNR 非参考包，应全部被拦截跳过；
  // 0(IDR)、80(TRAIL_R)、160(混装)、280(保护边距内)、320(目标精确命中即返回) 应全部提交。
  const std::vector<std::int64_t> expected = {0, 80, 160, 280, 320};
  ASSERT_EQ(rec->submitted_pts_ms.size(), expected.size());
  for (std::size_t i = 0; i < expected.size(); ++i) {
    EXPECT_EQ(rec->submitted_pts_ms[i], expected[i]);
  }
}

TEST(ClipDecoder, ForwardThenBackwardScrubRetainsWindowWithoutFlushOrSeek) {
  // scrub 期间不执行 prune_forward 与 take_for 方向裁剪（仍受 reorder_budget 约束）：
  // 正向拖动解出一组帧后立刻反向回拖，应全部由第 0 层缓存 O(1) 命中，零 flush、零额外 seek。
  FakeSource source;
  source.seek_to_start = true;
  for (int i = 0; i < 20; ++i) {
    source.packets.push_back(make_packet(i * 40));
  }

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  ClipDemuxer demux(source, io, consumer,
                   ClipDemuxer::Config{StreamKind::video, 0, DemuxRange{}, 4, 32});
  auto owned = std::make_unique<FakeDecoder>();
  FakeDecoder* decoder = owned.get();

  core::InlineExecutor executor;
  ClipDecoderConfig config;
  config.reorder_budget.max_frames = 30;
  config.reorder_budget.max_bytes = 0;
  ClipDecoder stage("decode", executor, std::move(owned), demux, config);

  auto scrub_at = [&](std::uint64_t epoch, std::int64_t ts_ms, std::int64_t dir,
                      core::TokenId id) {
    core::VideoToken tok = make_token(epoch, ts_ms, id);
    tok.scrub.active = true;
    tok.scrub.accuracy = core::SeekAccuracy::exact;
    tok.scrub.timeline_direction = dir;
    core::ClipRequest req;
    req.clip_id = 1;
    req.asset_id = 1;
    req.source_ts = ms(ts_ms);
    req.source_in = ms(0);
    req.source_out = ms(800);
    req.reversed = false;
    return core::sync_wait(stage.decode(tok, req));
  };

  // 正向 scrub 推进到 400ms
  ASSERT_EQ(scrub_at(1, 0, +1, 1).status, core::ExecStatus::ok);
  ASSERT_EQ(scrub_at(1, 200, +1, 2).status, core::ExecStatus::ok);
  const core::VideoResult fwd = scrub_at(1, 400, +1, 3);
  ASSERT_EQ(fwd.status, core::ExecStatus::ok);
  EXPECT_EQ(stamp_of(fwd), ms(400).count());

  const int seeks_after_fwd = source.seek_calls;
  const int submits_after_fwd = decoder->submit_calls;
  const int flushes_after_fwd = decoder->flush_calls;

  // 在已解窗口 [0ms, 400ms] 内来回反向/正向微调（新代次），应全部零 flush、零 seek、零提交。
  for (const auto& [ep, ts, dir, id] : std::initializer_list<std::tuple<std::uint64_t, std::int64_t, std::int64_t, core::TokenId>>{
           {2, 320, -1, 4}, {3, 160, -1, 5}, {4, 80, -1, 6}, {5, 240, +1, 7}, {6, 400, +1, 8}}) {
    const core::VideoResult res = scrub_at(ep, ts, dir, id);
    ASSERT_EQ(res.status, core::ExecStatus::ok);
    EXPECT_EQ(stamp_of(res), ms(ts).count());
  }
  EXPECT_EQ(source.seek_calls, seeks_after_fwd);
  EXPECT_EQ(decoder->submit_calls, submits_after_fwd);
  EXPECT_EQ(decoder->flush_calls, flushes_after_fwd);
}

// 无容器关键帧索引的流（如 MPEG-TS）：seek(target>0) 若靠字节二分落到 GOP 中途非关键帧，
// ClipDecoder 应自动向前回退重定位以命中前序关键帧，避免一路丢包至 EOF 黑屏。
TEST(ClipDecoder, IndexlessSeekLandingOnNonKeyframeRollsBackToPrecedingKeyframe) {
  FakeSource source;
  source.seek_to_start = false;  // 模拟无索引字节二分：seek(500ms) 直接落在 500ms（非关键帧）
  for (std::int64_t t = 0; t <= 600; t += 100) {
    auto pkt = make_packet(t);
    pkt.packet.is_key_frame = (t == 0);
    source.packets.push_back(std::move(pkt));
  }

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  ClipDemuxer demux(source, io, consumer,
                    ClipDemuxer::Config{StreamKind::video, 0, DemuxRange{}, 4, 32});
  auto owned = std::make_unique<FakeDecoder>();
  FakeDecoder* decoder = owned.get();

  core::InlineExecutor executor;
  ClipDecoderConfig config;
  config.decoder.selected_capabilities.codec = "hevc";
  config.require_keyframe_after_flush = true;
  config.keyframes = nullptr;  // 无关键帧索引（模拟 MPEG-TS）
  ClipDecoder stage("decode", executor, std::move(owned), demux, config);

  core::VideoToken tok = make_token(1, 500, 1);
  core::ClipRequest req;
  req.clip_id = 1;
  req.asset_id = 1;
  req.source_ts = ms(500);
  req.source_in = ms(0);
  req.source_out = ms(700);
  req.reversed = false;

  const core::VideoResult res = core::sync_wait(stage.decode(tok, req));
  ASSERT_EQ(res.status, core::ExecStatus::ok);
  EXPECT_EQ(stamp_of(res), ms(500).count());
  EXPECT_TRUE(source.seek_calls >= 2);
  EXPECT_TRUE(decoder->submit_calls >= 6);
}

TEST(ClipDecoder, ReturnsEndOfStreamPastLastFrameDisplayIntervalAndNegativeSourceTs) {
  FakeSource source;
  source.packets = {make_packet(0), make_packet(33), make_packet(66)};

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  ClipDemuxer demux(source, io, consumer,
                    ClipDemuxer::Config{StreamKind::video, 0, DemuxRange{}, 4});
  auto owned = std::make_unique<FakeDecoder>();

  core::InlineExecutor executor;
  ClipDecoder stage("decode", executor, std::move(owned), demux, ClipDecoderConfig{});

  // 正常解完 3 帧并命中尾帧显示区间 [66ms, 99.33ms)。
  for (const std::int64_t ts : {std::int64_t{0}, std::int64_t{33}, std::int64_t{66}, std::int64_t{91}}) {
    const core::VideoResult r = core::sync_wait(stage.decode(make_token(1, ts)));
    ASSERT_EQ(r.status, core::ExecStatus::ok);
  }

  // 明确越过尾帧显示区间（66ms + 33.33ms）后返回确定性 end_of_stream。
  const core::VideoResult past_end = core::sync_wait(stage.decode(make_token(1, 110)));
  EXPECT_EQ(past_end.status, core::ExecStatus::end_of_stream);

  // 负源时刻无论是否倒放均直接返回确定性 end_of_stream。
  const core::VideoResult neg_ts = core::sync_wait(stage.decode(make_token(2, -10)));
  EXPECT_EQ(neg_ts.status, core::ExecStatus::end_of_stream);
}

TEST(ClipDecoder, KeyframeScrubContainerEofReturnsMissingNotEos) {
  FakeSource source;
  auto p0 = make_packet(0);
  p0.packet.is_key_frame = true;
  auto p1 = make_packet(100);
  p1.packet.is_key_frame = false;
  source.packets = {p0, p1};
  source.seek_to_start = false;  // seek(100ms) 落在非关键帧，之后就是 EOF

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  ClipDemuxer demux(source, io, consumer,
                    ClipDemuxer::Config{StreamKind::video, 0, DemuxRange{}, 4});
  auto owned = std::make_unique<FakeDecoder>();

  core::InlineExecutor executor;
  ClipDecoder stage("decode", executor, std::move(owned), demux, ClipDecoderConfig{});

  core::VideoToken tok = make_token(1, 100);
  tok.scrub.active = true;
  tok.scrub.accuracy = core::SeekAccuracy::keyframe;

  const core::VideoResult res = core::sync_wait(stage.decode(tok));
  // 合法时长内 keyframe scrub 扫到 EOF 必须返回 missing 而非 end_of_stream，防止预览误清屏闪黑。
  EXPECT_EQ(res.status, core::ExecStatus::missing);
}
