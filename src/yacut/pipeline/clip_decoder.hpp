// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// ClipDecoder：视频片段解码器（RenderPlan + run_on 架构下的核心解码单元）。
//
// 契约：
// 1. 通过 core::run_on() 独立获得三道硬取消门、执行器切换与 PhaseTimer 耗时埋点；
//    与上游 ClipDemuxer 直接组合。
// 2. 解码器实例由构造注入并持久持有，跨 token 复用；configure 只做一次。
// 3. 压缩包按解码顺序从 ClipDemuxer 取，解码产物经 FrameReorderBuffer
//    按呈现顺序（pts）释放；每个 token 至多产出一帧。
// 4. epoch 变更（seek）、换片段/素材/方向都走 decoder.flush() + 重排缓冲清空；
//    失败映射为 ExecStatus::failed，不销毁解码器、不中断其它片段。
// 5. 解码目标由显式传入的 ClipRequest::source_ts 给出（未传时退回 token.timeline_ts）；
//    片段已越过 source_out 时返回 no_material，素材物理耗尽时返回 end_of_stream。
// 6. 倒放复用正放的选择规则（pts <= source_ts 最近一帧），数据获取按 GOP 回退；
//    重排缓冲始终保留当前帧：倒放、变速 < 1 与源帧率低于输出帧率都会重复请求同一帧。

#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "yacut/core/coroutine/task.hpp"
#include "yacut/core/executor/executor.hpp"
#include "yacut/core/runtime/keyframe_index.hpp"
#include "yacut/core/runtime/video_result.hpp"
#include "yacut/core/runtime/video_token.hpp"
#include "yacut/core/trace/metrics.hpp"
#include "yacut/hal/video_decoder.hpp"
#include "yacut/pipeline/clip_demuxer.hpp"
#include "yacut/pipeline/frame_reorder.hpp"
#include "yacut/pipeline/scrub_planner.hpp"

namespace yacut::pipeline {

struct ClipDecoderConfig {
  // configure 参数（尺寸 / 帧率 / 参数集 / 输出色彩）。
  hal::DecoderConfig decoder;
  // 单个 token 最多向解码器提交的包数，防止坏流导致无限推进。
  std::size_t max_packets_per_token = 4096;
  // 重排与倒放帧缓存预算：限制内存与帧数上界，防止长 GOP 倒放 OOM。
  FrameReorderBuffer::Budget reorder_budget{};
  // Scrub 拖动解码策略预算（最大前向续解帧数与单 token 解码上限）。
  ScrubDecodeConfig scrub{};
  // flush 后强制从关键帧起解。真实解码器（h264 等有帧间依赖）应开启；
  // 假解码器 / 不做帧间预测的测试流保持关闭。
  bool require_keyframe_after_flush = false;
  // 正向追赶时丢弃「非参考帧且 pts 已明显落后于目标」的包，不提交解码器。
  // 非参考帧不参与参考链，且已落在目标前一个帧间隔之外，不可能成为落点。
  bool skip_non_reference_when_behind = true;
  // 关键帧索引（由会话注入，生命周期覆盖解码器）：正放/正向 scrub 时目标已越过远方
  // 关键帧就直接 seek 过去，而不是顺序解过中间那些注定被裁掉的帧。为空时不做前跳。
  const core::KeyframeIndex* keyframes = nullptr;
  // 正放/正向 scrub 前跳到远方关键帧的最小盈亏平衡距离（帧数）：
  // 只有目标所在 GOP 的关键帧距当前已解位置超过该帧数时，才用 flush+seek 跳过中间废帧；
  // 正常顺播靠近 GOP 边界时直接顺序读过关键帧，避免边界误 seek 卡顿。
  std::size_t forward_keyframe_jump_frames = 6;
};

// 解码器游标快照（线程安全只读）：供控制面判断新代次是否与当前解码流处于同一 GOP 内。
struct DecodeCursorSnapshot {
  bool active = false;
  bool can_continue_forward = false;
  bool has_clip = false;
  core::ClipId clip_id = 0;
  core::AssetId asset_id = 0;
  bool reversed = false;
  bool exhausted = false;
  // 缓冲区内的最早可用帧（含 hold 保留帧）：与 last_decoded_pts 一起界定可纯查表的窗口。
  std::optional<std::chrono::nanoseconds> earliest_cached_pts;
  std::optional<std::chrono::nanoseconds> last_decoded_pts;
};

class ClipDecoder final {
 public:
  ClipDecoder(std::string_view name, core::Executor& executor,
              std::unique_ptr<hal::IVideoDecoder> decoder, ClipDemuxer& demux,
              ClipDecoderConfig config);
  ~ClipDecoder() = default;

  ClipDecoder(const ClipDecoder&) = delete;
  ClipDecoder& operator=(const ClipDecoder&) = delete;

  // 在专属解码执行器上受 run_on 治理（三道硬取消门 + PhaseTimer）解码一帧。
  // 生产路径显式传入本片段的 ClipRequest；未传时按 token.timeline_ts 直接解码。
  // token 按值持有：run_on 的转发 lambda 会活过调用语句，引用捕获会在协程挂起期悬垂。
  core::Task<core::VideoResult> decode(
      core::VideoToken token,
      std::optional<core::ClipRequest> request = std::nullopt);

  std::string_view name() const noexcept { return name_; }
  core::Executor& executor() noexcept { return executor_; }
  void set_metrics(const core::Metrics* metrics) noexcept {
    std::lock_guard<std::mutex> lock(cursor_mutex_);
    metrics_ = metrics;
  }

  const ClipDecoderConfig& config() const noexcept { return config_; }
  hal::IVideoDecoder& decoder() noexcept { return *decoder_; }
  std::size_t reorder_cached_frames() const noexcept { return reorder_.size(); }
  std::size_t reorder_cached_bytes() const noexcept { return reorder_.cached_bytes(); }
  DecodeCursorSnapshot cursor_snapshot() const noexcept;
  std::uint64_t flush_count() const noexcept {
    std::lock_guard<std::mutex> lock(cursor_mutex_);
    return flush_count_;
  }

 private:
  struct DecodeStepContext;

  enum class LoopStepAction : std::uint8_t {
    proceed = 0,
    retry_loop,
    finished,
  };

  struct LoopStepResult {
    LoopStepAction action = LoopStepAction::proceed;
    std::optional<core::VideoResult> result;

    static LoopStepResult proceed() noexcept { return LoopStepResult{LoopStepAction::proceed, {}}; }
    static LoopStepResult retry() noexcept {
      return LoopStepResult{LoopStepAction::retry_loop, {}};
    }
    static LoopStepResult finish(core::VideoResult res) {
      return LoopStepResult{LoopStepAction::finished, std::move(res)};
    }
  };

  void increment_flush_count() noexcept {
    std::lock_guard<std::mutex> lock(cursor_mutex_);
    ++flush_count_;
  }
  core::Task<core::VideoResult> decode_on_executor(const core::VideoToken& token,
                                                   std::optional<core::ClipRequest> request);
  DecodeStepContext build_step_context(const core::VideoToken& token,
                                       const std::optional<core::ClipRequest>& request,
                                       std::chrono::nanoseconds source_ts) const noexcept;
  std::optional<core::VideoResult> try_select_cached_frame(
      const core::VideoToken& token, const std::optional<core::ClipRequest>& request,
      const DecodeStepContext& ctx);
  core::Task<std::optional<core::VideoResult>> prepare_decode_position(
      const core::VideoToken& token, const std::optional<core::ClipRequest>& request,
      const DecodeStepContext& ctx);
  core::Task<core::VideoResult> decode_keyframe_only(const core::VideoToken& token,
                                                     const DecodeStepContext& ctx);
  core::Task<core::VideoResult> decode_loop(const core::VideoToken& token, DecodeStepContext& ctx);
  core::Task<std::optional<core::VideoResult>> flush_and_reseek(
      const core::VideoToken& token, DecodeStepContext& ctx, std::chrono::nanoseconds seek_target);
  std::optional<core::VideoResult> try_select_buffered_frame(const core::VideoToken& token,
                                                             const DecodeStepContext& ctx);
  core::Task<LoopStepResult> handle_below_segment_fallback(const core::VideoToken& token,
                                                           DecodeStepContext& ctx,
                                                           bool below_segment_start,
                                                           bool evicted_before_target);
  core::Task<std::optional<core::VideoResult>> drain_at_eos(const core::VideoToken& token,
                                                            const DecodeStepContext& ctx);
  core::Task<LoopStepResult> handle_keyframe_gate(const core::VideoToken& token,
                                                  DecodeStepContext& ctx,
                                                  const hal::EncodedPacket& packet);
  bool should_skip_and_update_discard_hint(const core::VideoToken& token, DecodeStepContext& ctx,
                                           const hal::EncodedPacket& packet) noexcept;
  void record_decoded_frame(hal::DecodedFrame frame, const core::VideoToken& token,
                            const DecodeStepContext& ctx);
  void publish_cursor() noexcept;

  std::string name_;
  core::Executor& executor_;
  const core::Metrics* metrics_ = nullptr;

  std::unique_ptr<hal::IVideoDecoder> decoder_;
  ClipDemuxer& demux_;
  ClipDecoderConfig config_;
  FrameReorderBuffer reorder_;

  bool configured_ = false;
  bool have_epoch_ = false;
  std::uint64_t epoch_ = 0;
  bool demux_exhausted_ = false;
  // 流连续性是否已被破坏（已取包但取消丢弃、已进入 EOS drain、解码提交/取帧中途失败等）；
  // 为 true 时禁止同 GOP 免 flush 续解，下一次代次变更强制硬复位。
  bool stream_continuity_broken_ = false;
  // 解码器已被 flush（或刚创建）：DPB 里没有任何参考帧，必须从关键帧重新起解。
  // 否则会把中途包直接喂进去，h264 会报 Missing reference picture / mmco: unref short failure。
  bool needs_keyframe_ = true;
  // flush 后为避免死等，最多跳过这么多个包寻找关键帧；超过则判定标记异常并退回原行为。
  std::uint32_t keyframe_scan_ = 0;
  std::uint64_t flush_count_ = 0;
  mutable std::mutex cursor_mutex_;
  DecodeCursorSnapshot cursor_snapshot_{};
  // 当前素材请求：换片段 / 换素材 / 换方向时重置解码会话。
  std::optional<core::ClipRequest> request_;
  // 当前段（seek 或换段后）解码器实际产出的最小呈现时刻；用于判定目标时刻早于本段，
  // 兼容 Closed-GOP、Open-GOP（RADL/RASL）与 Edit List。
  std::optional<std::chrono::nanoseconds> segment_start_pts_;
  // 当前段已经解出的最大呈现时刻；倒放据此判断需要回退到前一 GOP。
  std::optional<std::chrono::nanoseconds> last_decoded_pts_;
  // 倒放 GOP 回退的 seek 许可：每次成功产出帧后重新允许，防止落点异常时
  // （seek 后段起点仍晚于目标）无限重试。
  bool gop_seek_armed_ = true;

  // 同一时刻只允许一个 token 在解码器内推进：解码器的 epoch/重排缓冲/取包都不
  // 支持重入，而 strand 在协程挂起时会让出，其它 token 会落在同一段代码上。
  // 分属其它 strand 的片段或渲染算子不受此锁影响，仍可与解码并行（流水线重叠）。
  class ExecutionLock {
   public:
    explicit ExecutionLock(core::Executor& executor) : executor_(executor) {}

    class Waiter {
     public:
      explicit Waiter(ExecutionLock& lock) : lock_(lock) {}
      bool await_ready() const noexcept { return false; }
      bool await_suspend(std::coroutine_handle<> handle) { return lock_.try_acquire_or_enqueue(handle); }
      void await_resume() const noexcept {}

     private:
      ExecutionLock& lock_;
    };

    // RAII：持有者协程结束（含取消）时把锁交给队首等待者。
    class Guard {
     public:
      explicit Guard(ExecutionLock& lock) : lock_(lock) {}
      ~Guard() { lock_.release(); }
      Guard(const Guard&) = delete;
      Guard& operator=(const Guard&) = delete;

     private:
      ExecutionLock& lock_;
    };

    Waiter acquire() noexcept { return Waiter{*this}; }

   private:
    // 返回 false 表示直接拿到锁无需挂起；返回 true 表示已入队需挂起。
    bool try_acquire_or_enqueue(std::coroutine_handle<> handle) {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!held_) {
        held_ = true;
        return false;
      }
      waiters_.push_back(handle);
      return true;
    }

    void release() {
      std::coroutine_handle<> next{};
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (waiters_.empty()) {
          held_ = false;
          return;
        }
        // 直接交接：保持 held_，锁外恢复下一位持有者后由它结束释放。
        next = waiters_.front();
        waiters_.pop_front();
      }
      executor_.post(next);
    }

    core::Executor& executor_;
    std::mutex mutex_;
    bool held_ = false;
    std::deque<std::coroutine_handle<>> waiters_;
  };

  ExecutionLock execution_lock_{executor_};
};

}  // namespace yacut::pipeline
