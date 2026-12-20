// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/pipeline/clip_decoder.hpp"

#include <algorithm>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <optional>
#include <string_view>
#include <utility>

#include "yacut/core/debug_trace.hpp"
#include "yacut/core/runtime/run_on.hpp"
#include "yacut/hal/encoded_packet.hpp"

namespace yacut::pipeline {

namespace {

using core::ErrorCode;
using core::ExecError;
using core::VideoResult;

// 包内 slice 扫描结果：只有"看到过 slice 且没有任何参考 slice"才判定为非参考帧。
struct SliceScan {
  bool saw_slice = false;
  bool saw_reference = false;
  bool malformed = false;
};

enum class NalCodec : std::uint8_t {
  h264 = 0,
  hevc,
};

// H.264 NAL 头：forbidden_zero_bit(1) | nal_ref_idc(2) | nal_unit_type(5)。
// type 1 为非 IDR slice、5 为 IDR；2/3/4 为数据分区。其余（SEI/SPS/PPS/AUD）与参考性无关。
void inspect_nal_h264(std::span<const std::uint8_t> nal, SliceScan& scan) noexcept {
  if (nal.empty()) {
    return;
  }
  const std::uint8_t header = nal[0];
  const std::uint8_t type = static_cast<std::uint8_t>(header & 0x1F);
  const std::uint8_t ref_idc = static_cast<std::uint8_t>((header >> 5) & 0x03);
  if (type < 1 || type > 5) {
    return;
  }
  scan.saw_slice = true;
  if (type == 5 || ref_idc != 0) {
    scan.saw_reference = true;
  }
}

// HEVC (H.265) 2 字节 NAL 头：forbidden_zero_bit(1) | nal_unit_type(6) | nuh_layer_id(6) |
// nuh_temporal_id_plus1(3)。
// VCL 类型范围 [0, 31]，其中精确定义的子层非参考（SLNR）类型为偶数 {0:TRAIL_N, 2:TSA_N,
// 4:STSA_N, 6:RADL_N, 8:RASL_N}；其余 VCL（含参考帧、IRAP 与保留类型）保守一律视为参考帧。
// 非 VCL（>= 32，如 VPS/SPS/PPS/AUD/SEI）与参考性无关。
void inspect_nal_hevc(std::span<const std::uint8_t> nal, SliceScan& scan) noexcept {
  if (nal.size() < 2) {
    scan.malformed = true;
    return;
  }
  const std::uint8_t b0 = nal[0];
  const std::uint8_t b1 = nal[1];
  if ((b0 & 0x80U) != 0 || (b1 & 0x07U) == 0) {
    scan.malformed = true;
    return;
  }
  const std::uint8_t type = static_cast<std::uint8_t>((b0 >> 1) & 0x3FU);
  if (type >= 32) {
    return;
  }
  scan.saw_slice = true;
  const bool is_slnr = (type == 0 || type == 2 || type == 4 || type == 6 || type == 8);
  if (!is_slnr) {
    scan.saw_reference = true;
  }
}

void inspect_nal(std::span<const std::uint8_t> nal, NalCodec codec, SliceScan& scan) noexcept {
  if (codec == NalCodec::hevc) {
    inspect_nal_hevc(nal, scan);
  } else {
    inspect_nal_h264(nal, scan);
  }
}

void scan_avcc(std::span<const std::uint8_t> data, NalCodec codec, SliceScan& scan) noexcept {
  std::size_t position = 0;
  while (position < data.size()) {
    if (data.size() - position < 4) {
      scan.malformed = true;
      return;
    }
    const std::size_t length = (static_cast<std::size_t>(data[position]) << 24) |
                               (static_cast<std::size_t>(data[position + 1]) << 16) |
                               (static_cast<std::size_t>(data[position + 2]) << 8) |
                               static_cast<std::size_t>(data[position + 3]);
    position += 4;
    if (length == 0 || length > data.size() - position) {
      scan.malformed = true;
      return;
    }
    inspect_nal(data.subspan(position, length), codec, scan);
    if (scan.saw_reference || scan.malformed) {
      return;
    }
    position += length;
  }
}

void scan_annexb(std::span<const std::uint8_t> data, NalCodec codec, SliceScan& scan) noexcept {
  const auto find_start_code = [&data](std::size_t from) noexcept -> std::size_t {
    for (std::size_t i = from; i + 3 <= data.size(); ++i) {
      if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
        return i;
      }
    }
    return data.size();
  };

  std::size_t start = find_start_code(0);
  if (start == data.size()) {
    scan.malformed = true;
    return;
  }
  while (start < data.size()) {
    const std::size_t nal_begin = start + 3;
    const std::size_t next = find_start_code(nal_begin);
    inspect_nal(data.subspan(nal_begin, next - nal_begin), codec, scan);
    if (scan.saw_reference || scan.malformed) {
      return;
    }
    start = next;
  }
}

// 判定该压缩包是否可确认为「非参考帧」，覆盖 H.264（nal_ref_idc == 0）与 HEVC（SLNR 偶数 VCL 类型）。
bool is_non_reference_slice(const hal::EncodedPacket& packet, std::string_view codec) noexcept {
  if (packet.is_key_frame || packet.data.empty() ||
      packet.bitstream_format == hal::BitstreamFormat::raw_packet) {
    return false;
  }
  NalCodec nal_codec = NalCodec::h264;
  if (codec == "h264" || codec == "avc" || codec == "avc1") {
    nal_codec = NalCodec::h264;
  } else if (codec == "hevc" || codec == "h265" || codec == "hvc1" || codec == "hev1") {
    nal_codec = NalCodec::hevc;
  } else {
    return false;
  }
  SliceScan scan;
  if (packet.bitstream_format == hal::BitstreamFormat::annexb) {
    scan_annexb(packet.data, nal_codec, scan);
  } else {
    scan_avcc(packet.data, nal_codec, scan);
  }
  return scan.saw_slice && !scan.saw_reference && !scan.malformed;
}

// 单次 token 内允许连续同步恢复的包数上限。命中预读缓存时 demux/decoder 的
// co_await 都不会真正挂起，Task 的对称转移让父协程在子协程栈帧内继续执行；
// 倒放首个 token、seek 后补帧等长解码会连续提交数百个包，Debug 构建下这些
// 恢复链不再有尾调用优化，C 栈持续累积直至溢出（表现为访问违例与随机符号）。
constexpr std::size_t kMaxInlinePacketsBeforeYield = 32;

// 强制让出执行器：即使已经在本执行器上也真实挂起一次并重新排队。
// schedule_on 在 is_current() 时直接返回（不挂起），无法切断恢复链，因此这里
// 自己实现一个总是挂起的版本。SerialExecutor 会把恢复排到当前 drain 的下一轮，
// 当前协程栈先返回再重新进入，累积的 C 栈帧随之回收。
struct RescheduleAwaiter {
  core::Executor& executor;

  bool await_ready() const noexcept { return false; }
  void await_suspend(std::coroutine_handle<> handle) { executor.post(handle); }
  void await_resume() const noexcept {}
};

// 时间线时刻按 floor 取整，容器 pts 按最近取整；有理帧率（如 1/60s）下两者
// 可能差 1ns，恰好落在帧边界前会导致该帧永远选不到。用 1us 的容差吸收
// 表示误差，远小于任何真实帧间隔（240fps 也有 4ms）。
constexpr std::chrono::nanoseconds kSelectionTolerance = std::chrono::microseconds(1);

// flush 后寻找关键帧的最大跳包数（约 8.5s@60fps）。超过说明该流的关键帧标记不可信，
// 退回按原样提交，避免死等。
constexpr std::uint32_t kKeyframeScanLimit = 512;

// 重复/回访目标必须保留当前帧：倒放、变速 < 1，以及源帧率低于输出帧率时
// 同一源帧都会被多次请求。取走即删会让重复目标找不到不晚于目标的帧，进而
// 一路解码到素材末尾（单 token 提交上千个包，同步恢复链会耗尽调用栈）。
constexpr bool kHoldSelectedFrame = true;

// 饱和加减：避免极端容差值在 nanosecond 边界溢出。
std::chrono::nanoseconds sat_sub(std::chrono::nanoseconds a,
                                 std::chrono::nanoseconds b) noexcept {
  if (b <= std::chrono::nanoseconds::zero()) {
    return a;
  }
  const std::int64_t min_v = std::chrono::nanoseconds::min().count();
  if (a.count() <= min_v + b.count()) {
    return std::chrono::nanoseconds::min();
  }
  return a - b;
}

std::chrono::nanoseconds sat_add(std::chrono::nanoseconds a,
                                 std::chrono::nanoseconds b) noexcept {
  if (b <= std::chrono::nanoseconds::zero()) {
    return a;
  }
  const std::int64_t max_v = std::chrono::nanoseconds::max().count();
  if (a.count() >= max_v - b.count()) {
    return std::chrono::nanoseconds::max();
  }
  return a + b;
}

// 编辑语义边界：片段已结束（终点不含）。倒放时源时刻从 source_in 向 source_out 递减。
bool outside_clip(const core::ClipRequest& request, std::chrono::nanoseconds source_ts) {
  if (request.reversed) {
    return source_ts > request.source_in || source_ts <= request.source_out;
  }
  return source_ts < request.source_in || source_ts >= request.source_out;
}

}  // namespace

struct ClipDecoder::DecodeStepContext {
  bool reversed = false;
  std::chrono::nanoseconds source_ts{0};
  bool source_forward = true;
  FrameReorderBuffer::Direction direction = FrameReorderBuffer::Direction::forward;
  std::size_t reorder_probe_limit = 2;
  bool clip_changed = false;
  bool keyframe_mode = false;
  bool use_tolerance = false;
  std::chrono::nanoseconds tol_lo{0};
  std::chrono::nanoseconds tol_hi{0};
  std::chrono::nanoseconds frame_duration{0};
  std::chrono::nanoseconds forward_margin{0};
  std::chrono::nanoseconds reverse_margin{0};
  bool playback_mode = false;
  bool reverse_drop_enabled = false;

  // 解码主循环内的可变推进状态。
  std::size_t packets = 0;
  std::size_t probes = 0;
  std::size_t inline_packets = 0;
  std::size_t decoded_in_token = 0;
  bool allow_discard_hint = true;
  bool discard_hint_used = false;
  std::chrono::nanoseconds non_kf_rollback_cursor{0};
  int non_kf_rollbacks = 0;
};

ClipDecoder::ClipDecoder(std::string_view name, core::Executor& executor,
                         std::unique_ptr<hal::IVideoDecoder> decoder, ClipDemuxer& demux,
                         ClipDecoderConfig config)
    : name_(name),
      executor_(executor),
      decoder_(std::move(decoder)),
      demux_(demux),
      config_(std::move(config)),
      reorder_(config_.reorder_budget) {}

DecodeCursorSnapshot ClipDecoder::cursor_snapshot() const noexcept {
  std::lock_guard<std::mutex> lock(cursor_mutex_);
  return cursor_snapshot_;
}

void ClipDecoder::publish_cursor() noexcept {
  DecodeCursorSnapshot snap;
  snap.active = have_epoch_;
  snap.can_continue_forward = have_epoch_ && !stream_continuity_broken_ && !demux_exhausted_;
  if (request_.has_value()) {
    snap.has_clip = true;
    snap.clip_id = request_->clip_id;
    snap.asset_id = request_->asset_id;
    snap.reversed = request_->reversed;
  }
  snap.exhausted = demux_exhausted_;
  // 含 hold 保留帧：反向 scrub 时低处帧可能只存在于 held_ 中。
  snap.earliest_cached_pts = reorder_.min_available_pts();
  snap.last_decoded_pts = last_decoded_pts_;
  std::lock_guard<std::mutex> lock(cursor_mutex_);
  cursor_snapshot_ = snap;
}

core::Task<VideoResult> ClipDecoder::decode(core::VideoToken token,
                                            std::optional<core::ClipRequest> request) {
  const core::Metrics* metrics = nullptr;
  {
    std::lock_guard<std::mutex> lock(cursor_mutex_);
    metrics = metrics_;
  }
  // 先按值取出轻量 TokenContext 再移动 token，避免 run_on 实参求值顺序造成 use-after-move。
  const core::TokenContext context = token.context;
  return core::run_on<VideoResult>(
      executor_, context, name_, metrics,
      [this, token = std::move(token), req = std::move(request)]() mutable -> core::Task<VideoResult> {
        return decode_on_executor(token, std::move(req));
      });
}

ClipDecoder::DecodeStepContext ClipDecoder::build_step_context(
    const core::VideoToken& token, const std::optional<core::ClipRequest>& request,
    std::chrono::nanoseconds source_ts) const noexcept {
  DecodeStepContext ctx;
  ctx.reversed = request.has_value() && request->reversed;
  ctx.source_ts = source_ts;
  // 源时刻轴上的消费方向：时间线轴方向经片段倒放标志换算。
  // 播放 / 导出时时间线恒前进，方向只由 reversed 决定；scrub 时随拖动方向变化。
  ctx.source_forward = token.scrub.source_direction(ctx.reversed) > 0;
  ctx.direction = ctx.source_forward ? FrameReorderBuffer::Direction::forward
                                     : FrameReorderBuffer::Direction::reverse;
  // 安全点已到、缓冲里却没有不晚于目标的帧时，仍允许再探测的包数上限：
  // 乱序产出（B 帧）可能让目标帧晚于更大的 pts 到来。探测不到即复用当前帧，
  // 避免重复目标退化成「解码到素材末尾」。
  // 源时刻轴后退时（倒放或反向 scrub），解码器仍只往高 pts 推进：
  // safe 到了但帧还在越过 target，多一个探测窗口更稳地确认 target 真的没帧了。
  ctx.reorder_probe_limit = ctx.source_forward ? 2 : 3;
  // 代次切换（seek）、换片段/素材/方向时检查是否满足同 GOP 前向续解；
  // 若满足则保留热解码器 DPB 与重排缓冲免 flush 向前追帧，否则走完整 flush + 重定位。
  ctx.clip_changed =
      request.has_value() != request_.has_value() ||
      (request.has_value() && (request->clip_id != request_->clip_id ||
                               request->asset_id != request_->asset_id ||
                               request->reversed != request_->reversed));
  ctx.keyframe_mode =
      token.keyframe_only ||
      (token.scrub.active && token.scrub.accuracy == core::SeekAccuracy::keyframe);
  // 抓帧时间容差早停：仅非播放、非倒放、非 scrub、非 keyframe_mode 且显式设置正容差时启用。
  // 播放与常规导出路径 tolerance_before/after 恒为 0，本标志恒为 false，完全不改变既有窗口语义。
  ctx.use_tolerance = token.context.output_kind != core::OutputKind::playback &&
                      !token.scrub.active && !ctx.reversed && !ctx.keyframe_mode &&
                      token.has_tolerance();
  ctx.tol_lo = ctx.use_tolerance ? sat_sub(source_ts, token.tolerance_before) : source_ts;
  ctx.tol_hi = ctx.use_tolerance ? sat_add(source_ts, token.tolerance_after) : source_ts;

  // 一帧时长（配置缺省按 30fps 兜底）：用于「非参考帧丢弃窗口」等落后量估算。
  const std::uint32_t fps_num = std::max<std::uint32_t>(config_.decoder.fps_numerator, 1u);
  const std::uint32_t fps_den = std::max<std::uint32_t>(config_.decoder.fps_denominator, 1u);
  ctx.frame_duration = std::chrono::nanoseconds(
      1'000'000'000LL * static_cast<std::int64_t>(fps_den) / static_cast<std::int64_t>(fps_num));
  // 正向目标帧保护边距：选帧规则是「不晚于 target 的最近帧」，候选必然落在 (T-Δ, T]，
  // 1.7Δ 足够覆盖映射/取整误差与一格抖动；再放大只是白解，故不放大。
  ctx.forward_margin = ctx.frame_duration * 17 / 10;
  // 反向保护边距：目标持续下扫，保护区间内的帧都会被后续目标用上，留宽一点（5Δ）；
  // 真正的下界仍是保留窗口 retain_horizon，两者取大。
  ctx.reverse_margin = ctx.frame_duration * 5;
  // 播放态（非 scrub、非关键帧降级）：允许丢弃永远用不上的非参考帧包。
  ctx.playback_mode = token.context.output_kind == core::OutputKind::playback &&
                      !token.scrub.active && !ctx.keyframe_mode;
  // 反向丢弃的下界按「实际可保留帧数」计算，见循环内 retain_horizon：
  // 帧容量同时受帧数上限与字节上限约束，高分辨率单帧更大，字节先到、窗口更短。
  ctx.reverse_drop_enabled = config_.reorder_budget.max_frames != 0 ||
                             config_.reorder_budget.max_bytes != 0;
  ctx.non_kf_rollback_cursor = source_ts;
  return ctx;
}

std::optional<VideoResult> ClipDecoder::try_select_cached_frame(
    const core::VideoToken& token, const std::optional<core::ClipRequest>& request,
    const DecodeStepContext& ctx) {
  // 第 0 层（抓帧容差短路）：已解缓存已有帧落在 [tol_lo, tol_hi] 闭区间内 → 零解码直接返回。
  if (ctx.use_tolerance && have_epoch_ && request.has_value() && !ctx.clip_changed) {
    if (std::optional<hal::DecodedFrame> hit =
            reorder_.peek_nearest_in_window(ctx.tol_lo, ctx.tol_hi, ctx.source_ts)) {
      if (token.cancelled()) {
        return VideoResult::cancelled();
      }
      if (!stream_continuity_broken_ && !demux_.stream_dropped()) {
        epoch_ = token.context.epoch;
        request_ = request;
      }
      publish_cursor();
      return VideoResult::success(std::move(hit->frame), hit->pts);
    }
  }

  // 第 0 层：已解缓冲覆盖目标 → 纯查表返回，不 flush、不 seek、不推进 demux。
  // 这里刻意不看 IO / demux 状态：已解出的帧本身可用性与之无关，反向后挪一小步
  // 不该退化成「重解整个 GOP」。
  if (have_epoch_ && request.has_value() && !ctx.clip_changed && !ctx.keyframe_mode) {
    const std::optional<std::chrono::nanoseconds> available = reorder_.min_available_pts();
    if (available.has_value() && last_decoded_pts_.has_value() &&
        *available <= ctx.source_ts + kSelectionTolerance &&
        ctx.source_ts <= *last_decoded_pts_ + kSelectionTolerance) {
      if (token.cancelled()) {
        return VideoResult::cancelled();
      }
      // target 已不晚于最后解出帧，更优候选不会再来，允许直接退回保留帧。
      if (std::optional<hal::DecodedFrame> hit = reorder_.take_for(
              ctx.source_ts, kSelectionTolerance, ctx.direction, kHoldSelectedFrame,
              /*allow_held=*/true, /*prune_on_take=*/!token.scrub.active)) {
        // 若流已断连或预读曾丢包，仅返回当前缓存帧而不刷新 epoch_，
        // 确保后续离开缓存窗口需要继续读包时必然触发 flush + seek 重建 H.264 参考链。
        if (!stream_continuity_broken_ && !demux_.stream_dropped()) {
          epoch_ = token.context.epoch;
          request_ = request;
        }
        publish_cursor();
        return VideoResult::success(std::move(hit->frame), hit->pts);
      }
    }
  }

  return std::nullopt;
}

core::Task<std::optional<VideoResult>> ClipDecoder::prepare_decode_position(
    const core::VideoToken& token, const std::optional<core::ClipRequest>& request,
    const DecodeStepContext& ctx) {
  // 正放 / 正向 scrub / 批量抽帧大跨度前跳：目标已经越过远处的下一个关键帧（距上次解出超过 6 帧）时，
  // 直接 seek 到该关键帧起解，而不是顺序解过中间大量废帧；
  // 正常顺播与逐帧导出靠近 GOP 边界时步进小于阈值，直接顺序读过关键帧，避免 MP4 索引 DTS 小于 PTS 导致
  // AVSEEK_FLAG_BACKWARD 错退回上一个 GOP 起点产生重解卡顿。倒放不适用。
  bool jump_to_keyframe = false;
  if (!ctx.keyframe_mode && ctx.source_forward && have_epoch_ && last_decoded_pts_.has_value() &&
      config_.keyframes != nullptr && !config_.keyframes->empty()) {
    const std::chrono::nanoseconds jump_threshold =
        ctx.frame_duration * static_cast<std::int64_t>(std::max<std::size_t>(
                                 config_.forward_keyframe_jump_frames, 1));
    if (const auto kf = config_.keyframes->at_or_before(ctx.source_ts + kSelectionTolerance);
        kf.has_value() && kf->pts > *last_decoded_pts_ + jump_threshold) {
      jump_to_keyframe = true;
    }
  }

  // 容器正常到尾且已完整排空 DPB 时（demux_exhausted_ == true），同代次后续请求只会从
  // reorder_ 取已解尾帧而不再向解码器喂包；此时不因 EOF 阶段置位的 stream_continuity_broken_
  // 触发无效 flush + 重解。跨代次时 can_continue_same_gop 本身已拒绝 demux_exhausted_。
  const bool stream_broken =
      (!demux_exhausted_ && stream_continuity_broken_) || demux_.stream_dropped();
  if (!have_epoch_ || token.context.epoch != epoch_ || ctx.clip_changed || jump_to_keyframe ||
      stream_broken || ctx.keyframe_mode) {
    // 同源硬切无缝前向续解（如 c1[0..4s) -> c2[4s..8.5s)）：
    // 同一素材、均为正放、流未断连且目标不早于当前已解进度时，直接免 flush / 免 seek 顺着当前 GOP 续解，
    // 避免硬切到长 GOP 尾部时退回上一个关键帧重解整段 240 帧。
    const bool same_asset_forward_cut =
        have_epoch_ && token.context.epoch == epoch_ && ctx.clip_changed &&
        request.has_value() && request_.has_value() &&
        request->asset_id == request_->asset_id &&
        !request->reversed && !request_->reversed &&
        !demux_exhausted_ && !stream_broken && !ctx.keyframe_mode && !jump_to_keyframe &&
        last_decoded_pts_.has_value() &&
        ctx.source_ts + kSelectionTolerance >= *last_decoded_pts_;
    const bool can_continue_same_gop =
        same_asset_forward_cut ||
        (have_epoch_ && !ctx.clip_changed && !ctx.reversed && !demux_exhausted_ &&
         !stream_broken && !ctx.keyframe_mode && !jump_to_keyframe &&
         demux_.continued_for(token.context.epoch));
    if (can_continue_same_gop) {
      // 只在正放（非 scrub）时早丢：scrub 与反向目标需要保留低处帧，prune 会把刚解出的窗口削掉。
      const bool moving_forward =
          !last_decoded_pts_.has_value() ||
          ctx.source_ts + kSelectionTolerance >= *last_decoded_pts_;
      if (moving_forward && !token.scrub.active) {
        reorder_.prune_forward(ctx.source_ts + kSelectionTolerance);
      }
      epoch_ = token.context.epoch;
      request_ = request;
    } else {
      if (have_epoch_) {
        const core::Status flushed = decoder_->flush();
        if (!flushed.ok()) {
          stream_continuity_broken_ = true;
          co_return VideoResult::failed(ExecError::execution_failed);
        }
        increment_flush_count();
        needs_keyframe_ = true;
        keyframe_scan_ = 0;
      }
      reorder_.clear();
      demux_exhausted_ = false;
      segment_start_pts_.reset();
      last_decoded_pts_.reset();
      gop_seek_armed_ = true;
      // 始终以 source_ts 作为 seek 目标（配合 BACKWARD 必落到 <= source_ts 的真实关键帧），
      // 避免用 MP4 AVIndexEntry 的 DTS 定位时错退回前一 GOP 起点。
      const auto seek_target = ctx.source_ts;
      // 仅当 barrier 已在新代次上物理重定位且未发生断流丢包时跳过重复 seek（design D5）。
      const bool already_repositioned =
          !demux_.stream_dropped() && !demux_.continued_for(token.context.epoch) &&
          demux_.positioned_for(token.context.epoch, seek_target) &&
          (!have_epoch_ || token.context.epoch != epoch_);
      // 先发布本 token 的代次，旧代次的在途预读随之作废（design D4）。
      demux_.set_epoch(token.context.epoch);
      if (!already_repositioned) {
        // demux 取包/定位可能在 IO 执行器上推进；用 await_on 保证恢复后仍在解码 strand。
        const core::Status sought = co_await core::await_on(executor_, demux_.seek(seek_target));
        if (!sought.ok()) {
          stream_continuity_broken_ = true;
          if (sought.error() == ErrorCode::cancelled || token.cancelled()) {
            co_return VideoResult::cancelled();
          }
          co_return VideoResult::failed(ExecError::execution_failed);
        }
      }
      stream_continuity_broken_ = false;
      epoch_ = token.context.epoch;
      have_epoch_ = true;
      request_ = request;
    }
  }

  if (!configured_) {
    const core::Status configured = decoder_->configure(config_.decoder);
    if (!configured.ok()) {
      co_return VideoResult::failed(ExecError::execution_failed);
    }
    configured_ = true;
  }

  co_return std::nullopt;
}

core::Task<VideoResult> ClipDecoder::decode_keyframe_only(const core::VideoToken& token,
                                                          const DecodeStepContext& ctx) {
  // 极速关键帧模式：仅提交目标前最近 1 个关键帧包并必要时 drain 出帧即返回，跳过全部 P/B 帧。
  stream_continuity_broken_ = true;
  for (std::size_t scanned = 0; scanned < config_.max_packets_per_token; ++scanned) {
    if (token.cancelled()) {
      co_return VideoResult::cancelled();
    }
    core::Expected<SourcePacket> packet = co_await core::await_on(
        executor_, demux_.next(token.context.cancel, token.context.epoch));
    if (!packet) {
      if (packet.error() == ErrorCode::cancelled || token.cancelled()) {
        co_return VideoResult::cancelled();
      }
      if (packet.error() == ErrorCode::container_eof) {
        // Keyframe Scrub 位于素材合法时长内但之后无关键帧时返回 missing 而非 EOS，
        // 避免下游把快速拖动误判为确定性越界清屏闪黑。
        co_return VideoResult::missing();
      }
      co_return VideoResult::failed(ExecError::execution_failed);
    }
    if (!packet.value().packet.is_key_frame) {
      continue;
    }
    if (!decoder_->flush().ok()) {
      co_return VideoResult::failed(ExecError::execution_failed);
    }
    increment_flush_count();
    needs_keyframe_ = false;  // 紧接着提交的就是关键帧
    keyframe_scan_ = 0;
    if (!decoder_->submit_packet(packet.value().packet).ok()) {
      co_return VideoResult::failed(ExecError::execution_failed);
    }
    core::Expected<hal::DecodedFrame> decoded =
        co_await core::await_on(executor_, decoder_->retrieve(token));
    if (!decoded && decoded.error() == ErrorCode::not_ready) {
      static_cast<void>(decoder_->signal_end_of_stream());
      decoded = co_await core::await_on(executor_, decoder_->retrieve(token));
    }
    if (decoder_->flush().ok()) {
      increment_flush_count();
      needs_keyframe_ = true;
      keyframe_scan_ = 0;
    }
    // 后续若切换回精确播放/抽帧，强制重新建段避免残留状态。
    have_epoch_ = false;
    if (!decoded) {
      if (decoded.error() == ErrorCode::cancelled || token.cancelled()) {
        co_return VideoResult::cancelled();
      }
      co_return VideoResult::failed(ExecError::execution_failed);
    }
    if (core::trace_scrub_enabled() && token.scrub.active) {
      std::fprintf(stderr,
                   "[scrub-decode] epoch=%llu target_tl=%.3fs target_src=%.3fs mode=KEYFRAME "
                   "decoded_pts=%.3fs\n",
                   static_cast<unsigned long long>(token.context.epoch),
                   static_cast<double>(token.timeline_ts.count()) / 1e9,
                   static_cast<double>(ctx.source_ts.count()) / 1e9,
                   static_cast<double>(decoded.value().pts.count()) / 1e9);
    }
    co_return VideoResult::success(std::move(decoded.value().frame), decoded.value().pts);
  }
  co_return VideoResult::missing();
}

core::Task<std::optional<VideoResult>> ClipDecoder::flush_and_reseek(
    const core::VideoToken& token, DecodeStepContext& ctx, std::chrono::nanoseconds seek_target) {
  gop_seek_armed_ = false;
  const core::Status flushed = decoder_->flush();
  if (!flushed.ok()) {
    stream_continuity_broken_ = true;
    co_return VideoResult::failed(ExecError::execution_failed);
  }
  increment_flush_count();
  needs_keyframe_ = true;
  keyframe_scan_ = 0;
  reorder_.clear();
  demux_exhausted_ = false;
  segment_start_pts_.reset();
  last_decoded_pts_.reset();
  ctx.packets = 0;
  ctx.probes = 0;
  const core::Status sought = co_await core::await_on(executor_, demux_.seek(seek_target));
  if (!sought.ok()) {
    stream_continuity_broken_ = true;
    if (sought.error() == ErrorCode::cancelled || token.cancelled()) {
      co_return VideoResult::cancelled();
    }
    co_return VideoResult::failed(ExecError::execution_failed);
  }
  stream_continuity_broken_ = false;
  co_return std::nullopt;
}

std::optional<VideoResult> ClipDecoder::try_select_buffered_frame(const core::VideoToken& token,
                                                                  const DecodeStepContext& ctx) {
  // 抓帧容差早停：首个解出帧落入 [tol_lo, tol_hi] 闭区间即立刻返回，省去后续 P/B 帧解码。
  if (ctx.use_tolerance) {
    if (std::optional<hal::DecodedFrame> hit =
            reorder_.peek_nearest_in_window(ctx.tol_lo, ctx.tol_hi, ctx.source_ts)) {
      gop_seek_armed_ = true;
      return VideoResult::success(std::move(hit->frame), hit->pts);
    }
  }

  // 未知时长流（或容器已耗尽）：当目标已明确越过最后一帧的完整呈现区间
  // [last_decoded_pts, last_decoded_pts + frame_duration) 时，返回确定性 end_of_stream（透明）；
  // 落在最后一帧呈现区间内的目标仍由下方 take_for 复用尾帧，避免交界拍丢层闪黑。
  if (demux_exhausted_ && last_decoded_pts_.has_value() &&
      ctx.source_ts >= *last_decoded_pts_ + ctx.frame_duration + kSelectionTolerance) {
    return VideoResult::end_of_stream();
  }

  if (std::optional<hal::DecodedFrame> frame = reorder_.take_for(
          ctx.source_ts, kSelectionTolerance, ctx.direction, kHoldSelectedFrame,
          demux_exhausted_ || ctx.probes >= ctx.reorder_probe_limit,
          /*prune_on_take=*/!token.scrub.active)) {
    gop_seek_armed_ = true;
    if (core::trace_scrub_enabled() && token.scrub.active) {
      std::fprintf(stderr,
                   "[scrub-decode] epoch=%llu target_tl=%.3fs target_src=%.3fs mode=EXACT "
                   "decoded_pts=%.3fs decoded=%zu probes=%zu\n",
                   static_cast<unsigned long long>(token.context.epoch),
                   static_cast<double>(token.timeline_ts.count()) / 1e9,
                   static_cast<double>(ctx.source_ts.count()) / 1e9,
                   static_cast<double>(frame->pts.count()) / 1e9, ctx.decoded_in_token, ctx.probes);
    }
    return VideoResult::success(std::move(frame->frame), frame->pts);
  }

  return std::nullopt;
}

core::Task<ClipDecoder::LoopStepResult> ClipDecoder::handle_below_segment_fallback(
    const core::VideoToken& token, DecodeStepContext& ctx, bool below_segment_start,
    bool evicted_before_target) {
  if (ctx.reversed && (below_segment_start || evicted_before_target)) {
    // 同一次定位后仍拿不到更早的帧（此时 source_ts >= 0，多为片头 Edit List / B 帧偏移缺口），
    // 返回 missing 而非确定性 EOS，避免片头误清屏闪黑。
    if (!gop_seek_armed_) {
      co_return LoopStepResult::finish(VideoResult::missing());
    }
    if (below_segment_start && ctx.discard_hint_used) {
      // 仅当上一次确实启用了前置丢帧且触发 below_segment_start 时关闭前置丢帧保底；
      // 正常倒放跨 GOP 边界（如 4.167s -> 4.150s）仍保留前置丢帧加速。
      ctx.allow_discard_hint = false;
    }
    if (auto err = co_await flush_and_reseek(token, ctx, ctx.source_ts)) {
      co_return LoopStepResult::finish(std::move(*err));
    }
    co_return LoopStepResult::retry();
  }

  // 定位/换段后，本段最早产出帧仍晚于目标：
  // 正放/前向 seek 时，常见原因是容器索引存 DTS（DTS < PTS）或 seek 容差导致落到了
  // 下一个 GOP 的关键帧（如 seek 到上一 GOP 末尾 B 帧重排区）。允许借助关键帧索引
  // 向前回退 1 个关键帧（无索引时按退避步长回退）重 seek 一次，确保绝不越过目标 GOP。
  if (!ctx.reversed && below_segment_start && gop_seek_armed_) {
    std::optional<std::chrono::nanoseconds> fallback_target;
    if (config_.keyframes != nullptr && !config_.keyframes->empty()) {
      // 找到本次实际落点所属的关键帧，再取严格早于它的前一个关键帧。
      const auto landed_kf =
          config_.keyframes->at_or_before(*segment_start_pts_ + kSelectionTolerance);
      if (landed_kf.has_value()) {
        const auto prev_kf = config_.keyframes->at_or_before(
            landed_kf->pts - std::chrono::nanoseconds(1));
        if (prev_kf.has_value()) {
          fallback_target = prev_kf->pts;
        }
      }
    } else if (ctx.source_ts > std::chrono::nanoseconds::zero()) {
      const std::chrono::nanoseconds backoff = std::max(
          ctx.frame_duration * 8, std::chrono::nanoseconds(std::chrono::milliseconds(500)));
      fallback_target = ctx.source_ts > backoff ? (ctx.source_ts - backoff)
                                                : std::chrono::nanoseconds::zero();
    }
    if (fallback_target.has_value()) {
      if (ctx.discard_hint_used) {
        ctx.allow_discard_hint = false;
      }
      if (auto err = co_await flush_and_reseek(token, ctx, *fallback_target)) {
        co_return LoopStepResult::finish(std::move(*err));
      }
      co_return LoopStepResult::retry();
    }
  }

  // 回退后仍早于本段最早产出帧（或已无更早关键帧，即素材开头缺口，此时 source_ts >= 0）：
  // 返回 missing 而非确定性 EOS，防止片头缺口触发误清屏闪黑。
  if (below_segment_start) {
    co_return LoopStepResult::finish(VideoResult::missing());
  }

  co_return LoopStepResult::proceed();
}

void ClipDecoder::record_decoded_frame(hal::DecodedFrame frame, const core::VideoToken& token,
                                       const DecodeStepContext& ctx) {
  const std::chrono::nanoseconds decoded_pts = frame.pts;
  // 以解码器实际产出帧的最小 pts 作为本段起点：兼容 Closed-GOP、Open-GOP（RADL/RASL）与 Edit List。
  if (!segment_start_pts_.has_value() || decoded_pts < *segment_start_pts_) {
    segment_start_pts_ = decoded_pts;
  }
  if (!last_decoded_pts_.has_value() || decoded_pts > *last_decoded_pts_) {
    last_decoded_pts_ = decoded_pts;
  }
  reorder_.push(std::move(frame));
  // 正放追帧早丢；scrub 与反向（倒放或反向 scrub）保留低处帧，
  // 避免往复/回拖时重新定位并重解整个 GOP。
  if (ctx.source_forward && !token.scrub.active) {
    reorder_.prune_forward(ctx.source_ts + kSelectionTolerance);
  }
}

core::Task<std::optional<VideoResult>> ClipDecoder::drain_at_eos(const core::VideoToken& token,
                                                                 const DecodeStepContext& ctx) {
  // 容器到达末尾：通知解码器进入排空模式（如 avcodec_send_packet(nullptr)），
  // 把内部 DPB 缓冲的尾帧全部刷出送进 reorder_，再标记流结束。
  stream_continuity_broken_ = true;
  if (const core::Status signalled = decoder_->signal_end_of_stream(); !signalled.ok()) {
    co_return VideoResult::failed(ExecError::execution_failed);
  }
  for (;;) {
    core::Expected<hal::DecodedFrame> decoded =
        co_await core::await_on(executor_, decoder_->retrieve(token));
    if (!decoded) {
      const ErrorCode error = decoded.error();
      if (error == ErrorCode::not_ready || error == ErrorCode::invalid_argument ||
          error == ErrorCode::container_eof) {
        break;
      }
      if (error == ErrorCode::cancelled) {
        co_return VideoResult::cancelled();
      }
      co_return VideoResult::failed(ExecError::execution_failed);
    }
    record_decoded_frame(std::move(decoded.value()), token, ctx);
    if (token.cancelled()) {
      co_return VideoResult::cancelled();
    }
  }
  demux_exhausted_ = true;
  reorder_.mark_end();
  co_return std::nullopt;
}

core::Task<ClipDecoder::LoopStepResult> ClipDecoder::handle_keyframe_gate(
    const core::VideoToken& token, DecodeStepContext& ctx, const hal::EncodedPacket& packet) {
  // flush 后的解码器没有任何参考帧：必须从关键帧起解，否则会把中途包喂进去，
  // h264 报 Missing reference picture / mmco: unref short failure（画面靠隐藏凑，颜色发花）。
  // 例外：若目标时刻早于流内首个关键帧（首包非关键帧的脏 MP4，如 recovery-point / 非 IDR I-slice 起头），
  // 不应盲目丢弃片头所有包直到下一关键帧，直接放行给解码器尽最大努力解码。
  const bool before_first_keyframe =
      config_.keyframes != nullptr && !config_.keyframes->empty() &&
      !config_.keyframes->at_or_before(ctx.source_ts + kSelectionTolerance).has_value();
  if (packet.is_key_frame || before_first_keyframe) {
    needs_keyframe_ = false;
    keyframe_scan_ = 0;
    co_return LoopStepResult::proceed();
  }
  if (keyframe_scan_ == 0 && (config_.keyframes == nullptr || config_.keyframes->empty()) &&
      ctx.non_kf_rollback_cursor > std::chrono::nanoseconds::zero() && ctx.non_kf_rollbacks < 3) {
    // 无容器关键帧索引的流（如 MPEG-TS、缺 Cues 的 MKV、缺 stss 的 MP4）：
    // av_seek_frame(BACKWARD) 可能靠字节二分落入 GOP 中途的非关键帧；
    // 向前回退重定位（每次回退 2s，最多 3 次兜底到 0）以命中前序 IDR，避免一路丢包至 EOF 黑屏。
    ctx.non_kf_rollback_cursor =
        (ctx.non_kf_rollbacks == 2 || ctx.non_kf_rollback_cursor <= std::chrono::seconds(2))
            ? std::chrono::nanoseconds::zero()
            : (ctx.non_kf_rollback_cursor - std::chrono::seconds(2));
    ++ctx.non_kf_rollbacks;
    const core::Status sought =
        co_await core::await_on(executor_, demux_.seek(ctx.non_kf_rollback_cursor));
    if (!sought.ok()) {
      stream_continuity_broken_ = true;
      if (sought.error() == ErrorCode::cancelled || token.cancelled()) {
        co_return LoopStepResult::finish(VideoResult::cancelled());
      }
      co_return LoopStepResult::finish(VideoResult::failed(ExecError::execution_failed));
    }
    co_return LoopStepResult::retry();
  }
  if (keyframe_scan_ < kKeyframeScanLimit) {
    ++keyframe_scan_;
    co_return LoopStepResult::retry();
  }
  // 连续多个包都没有关键帧标记：判定索引/标记异常，退回原行为并标记流已断裂。
  needs_keyframe_ = false;
  keyframe_scan_ = 0;
  stream_continuity_broken_ = true;
  co_return LoopStepResult::proceed();
}

bool ClipDecoder::should_skip_and_update_discard_hint(const core::VideoToken& token,
                                                      DecodeStepContext& ctx,
                                                      const hal::EncodedPacket& packet) noexcept {
  // 丢弃永远用不上的非参考帧包：非参考帧不参与参考链，不提交不会让后续帧缺参考。
  // 判据按源轴方向区分（解码器始终向前推），两侧的保护边距各自独立：
  //   正向：1.7Δ（候选就在 T 下方一格，再宽是浪费）；
  //   反向：max(保留窗口, 5Δ)（窗口内的帧都会被后续目标用上）。
  const std::chrono::nanoseconds packet_pts = packet.pts;
  // 反向保留窗口：帧容量 = min(帧数上限, 字节上限 / 实测单帧字节)，再折算成时长。
  // 高分辨率单帧更大 → 字节上限先到 → 窗口更短、丢弃更早开始；低分辨率窗口更长。
  std::size_t retain_frames = std::numeric_limits<std::size_t>::max();
  if (config_.reorder_budget.max_frames != 0) {
    retain_frames = config_.reorder_budget.max_frames;
  }
  const std::size_t frame_bytes = reorder_.average_frame_bytes();
  if (config_.reorder_budget.max_bytes != 0 && frame_bytes != 0) {
    retain_frames = std::min(retain_frames, config_.reorder_budget.max_bytes / frame_bytes);
  }
  const std::chrono::nanoseconds retain_horizon =
      retain_frames == std::numeric_limits<std::size_t>::max()
          ? std::chrono::nanoseconds::zero()
          : ctx.frame_duration * static_cast<std::int64_t>(retain_frames);
  const std::chrono::nanoseconds safe_floor =
      sat_sub(ctx.source_ts,
              ctx.source_forward ? ctx.forward_margin
                                 : std::max(retain_horizon, ctx.reverse_margin));
  const bool useless_nonref =
      ctx.source_forward ? packet_pts < safe_floor
                         : (ctx.reverse_drop_enabled && packet_pts <= safe_floor);
  if (config_.skip_non_reference_when_behind && ctx.playback_mode && useless_nonref &&
      is_non_reference_slice(packet, config_.decoder.selected_capabilities.codec)) {
    return true;
  }

  // 长 GOP 追帧期间向硬解后端透传前置丢帧阈值：跳过马上会被淘汰的废帧导出（如 D3D11VA
  // CopySubresourceRegion），仅在非 Scrub/非容差抓帧且未触发 below_segment_start 回退时启用。
  if (ctx.playback_mode && !token.scrub.active && !ctx.use_tolerance && ctx.allow_discard_hint) {
    if (ctx.reversed && ctx.reverse_drop_enabled && safe_floor > std::chrono::nanoseconds::zero()) {
      decoder_->set_discard_before_pts(safe_floor);
      ctx.discard_hint_used = true;
    } else if (!ctx.reversed) {
      const std::chrono::nanoseconds fwd_floor =
          sat_sub(ctx.source_ts, std::max(ctx.forward_margin, ctx.frame_duration * 4));
      if (fwd_floor > std::chrono::nanoseconds::zero()) {
        decoder_->set_discard_before_pts(fwd_floor);
        ctx.discard_hint_used = true;
      } else {
        decoder_->set_discard_before_pts(std::nullopt);
      }
    } else {
      decoder_->set_discard_before_pts(std::nullopt);
    }
  } else {
    decoder_->set_discard_before_pts(std::nullopt);
  }
  return false;
}

core::Task<VideoResult> ClipDecoder::decode_loop(const core::VideoToken& token,
                                                 DecodeStepContext& ctx) {
  // 退出本次 decode 时始终清除前置丢帧提示并一次性提交所有延迟的共享纹理 Flush，
  // 避免追帧期间每解 1 帧就触发一次 GPU Flush，同时保证返回给渲染器及留在 reorder_ 里的帧全部可见。
  struct DecodeBatchGuard {
    hal::IVideoDecoder* dec = nullptr;
    explicit DecodeBatchGuard(hal::IVideoDecoder* d) noexcept : dec(d) {
      if (dec != nullptr) {
        dec->set_defer_export_flush(true);
      }
    }
    ~DecodeBatchGuard() {
      if (dec != nullptr) {
        dec->set_discard_before_pts(std::nullopt);
        dec->commit_pending_exports();
        dec->set_defer_export_flush(false);
      }
    }
  } batch_guard(decoder_.get());

  for (;;) {
    if (token.cancelled()) {
      co_return VideoResult::cancelled();
    }

    // 长解码 token 周期性真实让出一次，回收同步恢复链累积的 C 栈帧。
    if (ctx.inline_packets >= kMaxInlinePacketsBeforeYield) {
      ctx.inline_packets = 0;
      co_await RescheduleAwaiter{executor_};
      if (token.cancelled()) {
        co_return VideoResult::cancelled();
      }
    }

    // 素材耗尽后不再按「目标 > 最后一帧 pts」提前判 EOS：帧的呈现区间一直
    // 覆盖到下一帧起点，clip 末尾的目标仍应由最后一帧回答；提前 EOS 会让该轨
    // 在交界拍丢层（合成只剩其它轨与黑底）。确实没有可用帧时，take_for 返回
    // 空，由下方的 demux_exhausted_ 分支收尾。

    // 目标帧被裁剪跳过的识别：本段已经解过目标（last_decoded >= target），缓冲里却只剩
    // 远低于目标的候选（中间帧被 prune / 预算淘汰删除）。此时 take_for 的安全点判据成立
    // 会立刻返回旧帧，画面向后跳一段；正确做法是重新定位到目标前关键帧补解。
    // 用 gop_seek_armed_ 限一次，避免目标确实无帧时死循环。
    if (!demux_exhausted_ && gop_seek_armed_ && last_decoded_pts_.has_value() &&
        *last_decoded_pts_ > ctx.source_ts + kSelectionTolerance) {
      const auto candidate = reorder_.candidate_at_or_before(ctx.source_ts, kSelectionTolerance);
      if (candidate.has_value() && *candidate + ctx.frame_duration * 2 < ctx.source_ts) {
        if (core::trace_scrub_enabled() && token.scrub.active) {
          std::fprintf(stderr,
                       "[scrub-decode] epoch=%llu target_tl=%.3fs target_src=%.3fs mode=RESEEK "
                       "candidate=%.3fs last_decoded=%.3fs\n",
                       static_cast<unsigned long long>(token.context.epoch),
                       static_cast<double>(token.timeline_ts.count()) / 1e9,
                       static_cast<double>(ctx.source_ts.count()) / 1e9,
                       static_cast<double>(candidate->count()) / 1e9,
                       static_cast<double>(last_decoded_pts_->count()) / 1e9);
        }
        if (auto err = co_await flush_and_reseek(token, ctx, ctx.source_ts)) {
          co_return std::move(*err);
        }
        continue;
      }
    }

    if (auto selected = try_select_buffered_frame(token, ctx)) {
      co_return std::move(*selected);
    }

    // 倒放回退：
    // 1. 目标早于当前段实际最早产出帧（越出本 GOP）：回退到前一关键帧；
    // 2. 长 GOP 下缓冲因内存/帧数预算淘汰了头部早帧，且目标确实落在当前保留窗口之前
    //    （frames_ 为空或 source_ts + 容差 < earliest_pts），且本段已推进到/越过目标（或已耗尽）：
    //    触发子窗口回退，重新从当前关键帧解码到目标，只留靠近目标的有界窗口，彻底杜绝 OOM。
    //    注意：必须确认目标早于当前保留窗口，否则回退后重新解码到目标附近、仅差几百纳秒未达
    //    安全点时，会因 evicted_max_pts_ 非空且 gop_seek_armed_==false 误判 EOS 导致黑帧。
    const bool below_segment_start =
        segment_start_pts_.has_value() && ctx.source_ts + kSelectionTolerance < *segment_start_pts_;
    const std::optional<std::chrono::nanoseconds> earliest_cached = reorder_.earliest_pts();
    const bool target_below_cached =
        !earliest_cached.has_value() || ctx.source_ts + kSelectionTolerance < *earliest_cached;
    const bool evicted_before_target =
        reorder_.evicted_max_pts().has_value() && target_below_cached &&
        (demux_exhausted_ || (last_decoded_pts_.has_value() &&
                              *last_decoded_pts_ + kSelectionTolerance >= ctx.source_ts));
    if (below_segment_start || (ctx.reversed && evicted_before_target)) {
      LoopStepResult step = co_await handle_below_segment_fallback(
          token, ctx, below_segment_start, evicted_before_target);
      if (step.action == LoopStepAction::finished) {
        co_return std::move(*step.result);
      }
      if (step.action == LoopStepAction::retry_loop) {
        continue;
      }
    }

    // 正放同代次下，若重排缓冲（含保留帧）已整体越过目标且经探测确认不会再有更早 B 帧到达，
    // 说明更早帧已被前一个更高目标裁剪；继续读包只会一路扫到 EOF 破坏后续播放。
    const std::optional<std::chrono::nanoseconds> min_available = reorder_.min_available_pts();
    if (!ctx.reversed && min_available.has_value() &&
        ctx.source_ts + kSelectionTolerance < *min_available &&
        ctx.probes >= ctx.reorder_probe_limit) {
      co_return VideoResult::missing();
    }

    if (demux_exhausted_) {
      // 流已结束且没有不晚于目标的帧：该素材此后无帧。
      co_return VideoResult::end_of_stream();
    }

    if (ctx.packets >= config_.max_packets_per_token) {
      // 坏流保护：避免单个 token 无限推进；按缺失处理，交给失败隔离。
      co_return VideoResult::missing();
    }
    ++ctx.packets;
    ++ctx.inline_packets;

    // 取包是异步的：容器 IO 在独立执行器上预读，解码线程不因等 IO 而阻塞。
    core::Expected<SourcePacket> packet = co_await core::await_on(
        executor_, demux_.next(token.context.cancel, token.context.epoch));
    if (!packet) {
      if (packet.error() == ErrorCode::cancelled || token.cancelled()) {
        // 预读器已丢弃在途包，解码器手里出现缺口：下次必须 flush + 重新定位，
        // 否则会以缺参考帧的状态续解（h264 报 Missing reference picture）。
        stream_continuity_broken_ = true;
        co_return VideoResult::cancelled();
      }
      if (packet.error() == ErrorCode::container_eof) {
        if (auto err = co_await drain_at_eos(token, ctx)) {
          co_return std::move(*err);
        }
        continue;
      }
      co_return VideoResult::failed(ExecError::execution_failed);
    }

    if (token.cancelled()) {
      // 该包已从 demux 取出但未提交解码器：流出现缺口，禁止免 flush 续解。
      stream_continuity_broken_ = true;
      co_return VideoResult::cancelled();
    }

    if (packet.value().discontinuity) {
      // 不连续：旧参考帧不可再用，flush + 清空重排缓冲后从新段继续。
      const core::Status flushed = decoder_->flush();
      if (!flushed.ok()) {
        stream_continuity_broken_ = true;
        co_return VideoResult::failed(ExecError::execution_failed);
      }
      increment_flush_count();
      needs_keyframe_ = true;
      keyframe_scan_ = 0;
      reorder_.clear();
      stream_continuity_broken_ = false;
      segment_start_pts_.reset();
      last_decoded_pts_.reset();
    }

    if (config_.require_keyframe_after_flush && needs_keyframe_) {
      LoopStepResult gate = co_await handle_keyframe_gate(token, ctx, packet.value().packet);
      if (gate.action == LoopStepAction::finished) {
        co_return std::move(*gate.result);
      }
      if (gate.action == LoopStepAction::retry_loop) {
        continue;
      }
    }

    if (should_skip_and_update_discard_hint(token, ctx, packet.value().packet)) {
      continue;
    }

    const bool submitted = decoder_->submit_packet(packet.value().packet).ok();
    if (!submitted) {
      stream_continuity_broken_ = true;
      co_return VideoResult::failed(ExecError::execution_failed);
    }

    // 把解码器当前可产出的帧全部取出；not_ready 表示需要更多包。
    for (;;) {
      core::Expected<hal::DecodedFrame> decoded =
          co_await core::await_on(executor_, decoder_->retrieve(token));
      if (!decoded) {
        const ErrorCode error = decoded.error();
        if (error == ErrorCode::not_ready || error == ErrorCode::invalid_argument ||
            error == ErrorCode::container_eof) {
          break;
        }
        stream_continuity_broken_ = true;
        if (error == ErrorCode::cancelled) {
          co_return VideoResult::cancelled();
        }
        co_return VideoResult::failed(ExecError::execution_failed);
      }
      ++ctx.decoded_in_token;
      record_decoded_frame(std::move(decoded.value()), token, ctx);
      if (token.cancelled()) {
        stream_continuity_broken_ = true;
        co_return VideoResult::cancelled();
      }
    }
    // 本拍又前进了一个包：探测预算用于确认目标帧确实不会再来。
    ++ctx.probes;
  }
}

core::Task<VideoResult> ClipDecoder::decode_on_executor(const core::VideoToken& token,
                                                        std::optional<core::ClipRequest> request) {
  if (token.cancelled()) {
    co_return VideoResult::cancelled();
  }

  // 解码器、重排缓冲与 demux 游标都是按 token 串行推进的；并发 token 只排队，
  // 排在后面的 token 不会阻塞其它 strand 上的渲染/呈现。
  co_await execution_lock_.acquire();
  ExecutionLock::Guard lock_guard(execution_lock_);
  struct CursorPublisher {
    ClipDecoder* self;
    ~CursorPublisher() { self->publish_cursor(); }
  } cursor_publisher{this};
  if (token.cancelled()) {
    co_return VideoResult::cancelled();
  }

  // 解码目标一律是源时刻；没有时间线视图时退回时间线时刻（离线/测试直接驱动）。
  const std::chrono::nanoseconds source_ts =
      request.has_value() ? request->source_ts : token.timeline_ts;
  if (request.has_value() && outside_clip(*request, source_ts)) {
    co_return VideoResult::no_material();
  }
  // 倒放的低位 EOS：素材时间轴零点（origin）以下没有可呈现帧。
  if (source_ts < std::chrono::nanoseconds::zero()) {
    co_return VideoResult::end_of_stream();
  }

  DecodeStepContext ctx = build_step_context(token, request, source_ts);
  if (auto cached = try_select_cached_frame(token, request, ctx)) {
    co_return std::move(*cached);
  }
  if (auto prep_result = co_await prepare_decode_position(token, request, ctx)) {
    co_return std::move(*prep_result);
  }
  if (ctx.keyframe_mode) {
    co_return co_await decode_keyframe_only(token, ctx);
  }
  co_return co_await decode_loop(token, ctx);
}

}  // namespace yacut::pipeline
