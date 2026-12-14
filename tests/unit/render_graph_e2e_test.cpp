// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>
#include <unordered_map>

#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/runtime/frame_graph_executor.hpp"
#include "yacut/core/runtime/render_plan.hpp"
#include "yacut/editor/editor_runtime.hpp"
#include "yacut/editor/ops/ops.hpp"
#include "yacut/editor/render_graph_evaluator.hpp"
#include "yacut/platform/common/cpu_renderer.hpp"
#if defined(YACUT_HAS_VULKAN)
#include "yacut/platform/vulkan/vulkan_renderer.hpp"
#endif
#include "support/test_framework.hpp"

namespace {

using namespace yacut::core;
using yacut::editor::EditorRuntime;
using yacut::editor::RenderGraphConfig;
using yacut::editor::RenderGraphEvaluator;
using yacut::editor::SourceEntry;
using yacut::pipeline::ClipSessionState;

Timestamp ms(std::int64_t v) { return std::chrono::milliseconds(v); }

Clip make_video_clip(ClipId id, TrackId track, SourceId src, std::int64_t tl_start_ms,
                     std::int64_t src_in_ms, std::int64_t src_out_ms) {
  Clip c;
  c.id = id;
  c.track = track;
  c.source = src;
  c.timeline_start = ms(tl_start_ms);
  c.source_in = ms(src_in_ms);
  c.source_out = ms(src_out_ms);
  c.speed = 1.0;
  return c;
}

}  // namespace

TEST(RenderGraphE2E, TwentyNonOverlappingTracksOnlyActivateCurrentClip) {
  const std::filesystem::path bbb =
      std::filesystem::path(YACUT_SOURCE_DIR) / "tests/data/media-720p/BigBuckBunny-720p-av.mp4";
  if (!std::filesystem::exists(bbb)) {
    return;
  }

  Timeline tl;
  std::unordered_map<SourceId, SourceEntry> sources;
  for (std::uint64_t i = 0; i < 20; ++i) {
    const SourceId src = i + 1;
    sources.emplace(src, SourceEntry{bbb.string()});
    ASSERT_TRUE(tl.add_clip(make_video_clip(i + 1, i, src, static_cast<std::int64_t>(i * 2000),
                                            0, 1500))
                    .ok());
  }

  EditorRuntime runtime;
  yacut::platform::common::DesktopCpuRenderer renderer;
  RenderGraphConfig cfg;
  cfg.session_config.soft_max_decoders = 12;
  RenderGraphEvaluator eval(runtime, renderer, cfg);
  eval.set_sources(sources);

  SequenceSpec spec;
  spec.timeline = &tl;
  spec.canvas_width = 1280;
  spec.canvas_height = 720;

  // 在 t = 500ms 渲染 1 帧：20 条轨里只有 Track 0 (Clip 1) 真正打开解码器，其余 19 条全部保持 cold！
  const RenderPlan plan = build_render_plan(spec, ms(500));
  ASSERT_TRUE(validate_render_plan(plan));
  VideoToken tok;
  tok.timeline_ts = ms(500);
  const VideoResult res =
      sync_wait(execute_render_plan(plan, tok, eval, runtime.render));
  ASSERT_EQ(res.status, ExecStatus::ok);
  ASSERT_TRUE(res.frame.valid());

  EXPECT_EQ(eval.session_stats().total_open_decoders(), std::size_t{1});
  EXPECT_EQ(eval.session_state(ClipId{1}), ClipSessionState::cooldown);
  for (ClipId id = 2; id <= 20; ++id) {
    EXPECT_EQ(eval.session_state(id), ClipSessionState::cold);
  }
  eval.shutdown();
}

TEST(RenderGraphE2E, SameSourceOverlapAndDiffSourceDryRunPrewarmOnRealMp4s) {
  const std::filesystem::path bbb =
      std::filesystem::path(YACUT_SOURCE_DIR) / "tests/data/media-720p/BigBuckBunny-720p-av.mp4";
  const std::filesystem::path sintel =
      std::filesystem::path(YACUT_SOURCE_DIR) / "tests/data/media-720p/Sintel-720p.mp4";
  if (!std::filesystem::exists(bbb) || !std::filesystem::exists(sintel)) {
    return;
  }

  // 单轨 3 个片段：
  // - Clip 1 (bbb):    [0s, 3s)  source [0s, 3s)
  // - Clip 2 (bbb):    [2s, 5s)  source [5s, 8s)  <-- 与 Clip 1 同源交叠转场 [2s, 3s)！
  // - Clip 3 (sintel): [5s, 8s)  source [0s, 3s)  <-- 与 Clip 2 异源硬切于 5s！
  Timeline tl;
  ASSERT_TRUE(tl.add_clip(make_video_clip(1, 0, 1, 0, 0, 3000)).ok());
  ASSERT_TRUE(tl.add_clip(make_video_clip(2, 0, 1, 2000, 5000, 8000)).ok());
  ASSERT_TRUE(tl.add_clip(make_video_clip(3, 0, 2, 5000, 0, 3000)).ok());

  EditorRuntime runtime;
  yacut::platform::common::DesktopCpuRenderer renderer;
  RenderGraphConfig cfg;
  cfg.prewarm_lookahead = std::chrono::milliseconds(2000);
  RenderGraphEvaluator eval(runtime, renderer, cfg);
  eval.set_sources({{1, SourceEntry{bbb.string()}}, {2, SourceEntry{sintel.string()}}});

  SequenceSpec spec;
  spec.timeline = &tl;
  spec.canvas_width = 1280;
  spec.canvas_height = 720;

  // 1. t = 2.5s：同源交叠转场，两路独立解码 + 各自 ColorNorm + Transition(progress=0.5) 成功出图！
  const RenderPlan overlap_plan = build_render_plan(spec, ms(2500));
  ASSERT_TRUE(validate_render_plan(overlap_plan));
  VideoToken tok1;
  tok1.timeline_ts = ms(2500);
  const VideoResult res1 =
      sync_wait(execute_render_plan(overlap_plan, tok1, eval, runtime.render));
  ASSERT_EQ(res1.status, ExecStatus::ok);
  ASSERT_TRUE(res1.frame.valid());
  // 同源交叠必须持有 2 个独立会话（Clip 1 和 Clip 2），绝不共享导致 seek 抖动！
  EXPECT_EQ(eval.session_stats().total_open_decoders(), std::size_t{2});
  EXPECT_EQ(eval.session_state(ClipId{1}), ClipSessionState::cooldown);
  EXPECT_EQ(eval.session_state(ClipId{2}), ClipSessionState::cooldown);
  EXPECT_EQ(eval.session_state(ClipId{3}), ClipSessionState::cold);

  // 2. t = 3.5s 触发 Dry-Run 预热（lookahead=2s -> 探测 5.5s）：自动把 Clip 3 (Sintel) 推入 warm_l1！
  eval.prewarm_dry_run(spec, ms(3500), +1, /*keyframe_scrub_mode=*/false);
  EXPECT_EQ(eval.session_state(ClipId{3}), ClipSessionState::warm_l1);

  // 3. t = 5.5s 跨入 Clip 3 (Sintel)：命中预热零重开零重配，成功出图！
  const RenderPlan sintel_plan = build_render_plan(spec, ms(5500));
  ASSERT_TRUE(validate_render_plan(sintel_plan));
  VideoToken tok2;
  tok2.timeline_ts = ms(5500);
  const VideoResult res2 =
      sync_wait(execute_render_plan(sintel_plan, tok2, eval, runtime.render));
  ASSERT_EQ(res2.status, ExecStatus::ok);
  ASSERT_TRUE(res2.frame.valid());
  EXPECT_EQ(eval.session_stats().prewarm_hits, std::uint64_t{1});
  eval.shutdown();
}

TEST(RenderGraphE2E, PrewarmWindowFindsShortClipInsideLookaheadAndShortCircuitsWhenSelfOnly) {
  const std::filesystem::path bbb =
      std::filesystem::path(YACUT_SOURCE_DIR) / "tests/data/media-720p/BigBuckBunny-720p-av.mp4";
  const std::filesystem::path sintel =
      std::filesystem::path(YACUT_SOURCE_DIR) / "tests/data/media-720p/Sintel-720p.mp4";
  if (!std::filesystem::exists(bbb) || !std::filesystem::exists(sintel)) {
    return;
  }

  // 构造一条含 500ms 短片段的时间线：
  //   Clip 1 (BBB):    [0, 500ms)
  //   Clip 2 (Sintel): [500ms, 1000ms)  <-- 严格落在 (0, 2000ms) 内部，单点采样 t+2s 会漏掉！
  //   Clip 3 (BBB):    [1000ms, 8000ms)
  Timeline tl;
  ASSERT_TRUE(tl.add_clip(make_video_clip(1, 0, 1, 0, 0, 500)).ok());
  ASSERT_TRUE(tl.add_clip(make_video_clip(2, 0, 2, 500, 0, 500)).ok());
  ASSERT_TRUE(tl.add_clip(make_video_clip(3, 0, 1, 1000, 0, 7000)).ok());

  EditorRuntime runtime;
  yacut::platform::common::DesktopCpuRenderer renderer;
  RenderGraphEvaluator eval(runtime, renderer);
  eval.set_sources({{1, SourceEntry{bbb.string()}}, {2, SourceEntry{sintel.string()}}});

  // 1. t=0 前瞻 2s：区间扫描必须发现并预热 [500ms, 1000ms) 的短片段 Clip 2！
  EXPECT_TRUE(eval.needs_prewarm_work(tl, ms(0), +1, false, false));
  eval.prewarm_window(tl, ms(0), +1, false, false);
  EXPECT_EQ(eval.session_state(ClipId{2}), ClipSessionState::warm_l1);

  // 2. 清空空闲会话后，在长片段 Clip 3 内部 t=2000ms（未来 1s 全是 Clip 3 自己）：
  //    needs_prewarm_work 必须返回 false（零开销短路）。
  eval.clear_idle();
  EXPECT_FALSE(eval.needs_prewarm_work(tl, ms(2000), +1, false, false));
  eval.shutdown();
}

TEST(RenderGraphE2E, PrewarmWindowCapsOnePerTrackAndScalesWithSpeed) {
  const std::filesystem::path bbb =
      std::filesystem::path(YACUT_SOURCE_DIR) / "tests/data/media-720p/BigBuckBunny-720p-av.mp4";
  const std::filesystem::path sintel =
      std::filesystem::path(YACUT_SOURCE_DIR) / "tests/data/media-720p/Sintel-720p.mp4";
  if (!std::filesystem::exists(bbb) || !std::filesystem::exists(sintel)) {
    return;
  }

  // Track 0：Clip 1 [0, 300ms) (BBB) -> Clip 2 [300ms, 600ms) (Sintel) -> Clip 3 [600ms, 900ms) (Sintel)
  // Track 1：Clip 4 [1500ms, 2500ms) (Sintel)  <-- 1x(1s) 窗口外，2x(2s) 窗口内
  Timeline tl;
  ASSERT_TRUE(tl.add_clip(make_video_clip(1, 0, 1, 0, 0, 300)).ok());
  ASSERT_TRUE(tl.add_clip(make_video_clip(2, 0, 2, 300, 0, 300)).ok());
  ASSERT_TRUE(tl.add_clip(make_video_clip(3, 0, 2, 600, 300, 600)).ok());
  ASSERT_TRUE(tl.add_clip(make_video_clip(4, 1, 2, 1500, 0, 1000)).ok());

  EditorRuntime runtime;
  yacut::platform::common::DesktopCpuRenderer renderer;
  RenderGraphEvaluator eval(runtime, renderer);  // 默认 1x 窗口 = 1000ms
  eval.set_sources({{1, SourceEntry{bbb.string()}}, {2, SourceEntry{sintel.string()}}});

  // 1x 播放：Track 0 只预热最近的 Clip 2，不预热 Clip 3；Track 1 的 Clip 4 在 1s 窗口外保持 cold。
  eval.prewarm_window(tl, ms(0), +1, false, false, {}, 0, /*speed=*/1.0);
  EXPECT_EQ(eval.session_state(ClipId{2}), ClipSessionState::warm_l1);
  EXPECT_EQ(eval.session_state(ClipId{3}), ClipSessionState::cold);
  EXPECT_EQ(eval.session_state(ClipId{4}), ClipSessionState::cold);

  // 2x 倍速：窗口自动放大至 2000ms，Track 1 的 Clip 4 进入窗口被预热；Track 0 仍只保留 Clip 2。
  eval.prewarm_window(tl, ms(0), +1, false, false, {}, 0, /*speed=*/2.0);
  EXPECT_EQ(eval.session_state(ClipId{2}), ClipSessionState::warm_l1);
  EXPECT_EQ(eval.session_state(ClipId{3}), ClipSessionState::cold);
  EXPECT_EQ(eval.session_state(ClipId{4}), ClipSessionState::warm_l1);

  eval.shutdown();
}

#if defined(YACUT_HAS_VULKAN)
TEST(RenderGraphE2E, VulkanGpuZeroReadbackOverlapTransitionAndDiffSourceSwitch) {
  const std::filesystem::path bbb =
      std::filesystem::path(YACUT_SOURCE_DIR) / "tests/data/media-720p/BigBuckBunny-720p-av.mp4";
  const std::filesystem::path sintel =
      std::filesystem::path(YACUT_SOURCE_DIR) / "tests/data/media-720p/Sintel-720p.mp4";
  if (!std::filesystem::exists(bbb) || !std::filesystem::exists(sintel)) {
    return;
  }

  yacut::platform::vulkan::VulkanRenderer vk_renderer;
  if (!vk_renderer.valid()) {
    return;
  }

  Timeline tl;
  ASSERT_TRUE(tl.add_clip(make_video_clip(1, 0, 1, 0, 0, 3000)).ok());
  ASSERT_TRUE(tl.add_clip(make_video_clip(2, 0, 2, 2000, 0, 3000)).ok());  // BBB + Sintel 交叠转场

  EditorRuntime runtime;
  RenderGraphConfig cfg;
  cfg.prefer_gpu_native_output = true;  // 全程 GPU native_texture 零回读！
  RenderGraphEvaluator eval(runtime, vk_renderer, cfg);
  eval.set_sources({{1, SourceEntry{bbb.string()}}, {2, SourceEntry{sintel.string()}}});

  SequenceSpec spec;
  spec.timeline = &tl;
  spec.canvas_width = 1280;
  spec.canvas_height = 720;

  const RenderPlan plan = build_render_plan(spec, ms(2500));
  ASSERT_TRUE(validate_render_plan(plan));
  VideoToken tok;
  tok.timeline_ts = ms(2500);
  const VideoResult res =
      sync_wait(execute_render_plan(plan, tok, eval, vk_renderer.context().executor()));
  ASSERT_EQ(res.status, ExecStatus::ok);
  ASSERT_TRUE(res.frame.valid());

  const auto* out_tex = res.frame.as<yacut::hal::GpuTexture>();
  ASSERT_TRUE(out_tex != nullptr);
  EXPECT_EQ(out_tex->kind, yacut::hal::TextureKind::native_texture);
  EXPECT_EQ(out_tex->width, std::uint32_t{1280});
  EXPECT_EQ(out_tex->height, std::uint32_t{720});

  eval.shutdown();
  vk_renderer.reset_pools();
}
#endif

TEST(RenderGraphE2E, ImageLoadOpDispatchesOffRenderExecutor) {
  EditorRuntime runtime;
  yacut::platform::common::DesktopCpuRenderer renderer;
  RenderGraphEvaluator eval(runtime, renderer);

  RenderNode img_a;
  img_a.op = ImageLoadOp{7, 1, 101, 0};
  RenderNode img_b;
  img_b.op = ImageLoadOp{8, 1, 102, 0};
  RenderNode comp;
  comp.op = CompositorOp{};

  Executor& exec_img_a = eval.executor_for(img_a);
  Executor& exec_img_b = eval.executor_for(img_b);
  Executor& exec_comp = eval.executor_for(comp);

  EXPECT_TRUE(&exec_img_a != &exec_comp);
  EXPECT_TRUE(&exec_img_b != &exec_comp);
  EXPECT_TRUE(&exec_img_a != &exec_img_b);
  eval.shutdown();
}

TEST(RenderGraphE2E, OpContextImageCacheEnforcesLruEntryAndByteBudgets) {
  EditorRuntime runtime;
  yacut::platform::common::DesktopCpuRenderer renderer;
  yacut::editor::OpContext ctx(runtime, renderer, {});
  ctx.set_image_cache_budget(/*max_entries=*/2, /*max_bytes=*/100);

  FrameBufferPool pool(byte_buffer_traits(16), 4);
  auto make_frame = [&pool]() { return FrameRef(pool.acquire()); };

  ctx.put_cached_image(1, make_frame(), 40);
  ctx.put_cached_image(2, make_frame(), 40);
  EXPECT_EQ(ctx.image_cache_size(), std::size_t{2});
  EXPECT_EQ(ctx.image_cache_bytes(), std::size_t{80});

  // 访问 source 1 将其提升为最近使用；再插入 source 3 时应淘汰最久未用的 source 2。
  ASSERT_TRUE(ctx.find_cached_image(1).has_value());
  ctx.put_cached_image(3, make_frame(), 40);
  EXPECT_EQ(ctx.image_cache_size(), std::size_t{2});
  EXPECT_EQ(ctx.image_cache_bytes(), std::size_t{80});
  EXPECT_TRUE(ctx.find_cached_image(1).has_value());
  EXPECT_FALSE(ctx.find_cached_image(2).has_value());
  EXPECT_TRUE(ctx.find_cached_image(3).has_value());

  // 插入 80B 的 source 4 超过 100B 字节上限，应按 LRU 顺序淘汰旧条目直至满足预算。
  ctx.put_cached_image(4, make_frame(), 80);
  EXPECT_EQ(ctx.image_cache_size(), std::size_t{1});
  EXPECT_EQ(ctx.image_cache_bytes(), std::size_t{80});
  EXPECT_TRUE(ctx.find_cached_image(4).has_value());
  EXPECT_FALSE(ctx.find_cached_image(1).has_value());
  EXPECT_FALSE(ctx.find_cached_image(3).has_value());

  ctx.clear_image_cache();
  EXPECT_EQ(ctx.image_cache_size(), std::size_t{0});
  EXPECT_EQ(ctx.image_cache_bytes(), std::size_t{0});
}

TEST(RenderGraphE2E, ColorNormalizeFallsBackToCpuOnGpuImportFailureAndRejectsNonCpuPayload) {
  class FailingImportGpuContext final : public yacut::hal::IGpuContext {
   public:
    explicit FailingImportGpuContext(yacut::hal::IGpuContext& base) : base_(base) {}
    SerialExecutor& executor() noexcept override { return base_.executor(); }
    FrameBufferPool& texture_pool(const yacut::hal::TextureDescriptor& d) override {
      return base_.texture_pool(d);
    }
    Expected<yacut::hal::ImportedTexture> import_texture(
        const yacut::hal::ExternalTexture&) override {
      return ErrorCode::render_failed;
    }

   private:
    yacut::hal::IGpuContext& base_;
  };

  class StubColorConvert final : public yacut::hal::IColorConvertRenderer {
   public:
    bool supports_input(yacut::hal::PixelFormat fmt) const noexcept override {
      return fmt == yacut::hal::PixelFormat::bgra8 || fmt == yacut::hal::PixelFormat::nv12;
    }
    Task<Expected<yacut::hal::RenderResult>> render(const yacut::hal::ColorConvertRequest&,
                                                    const VideoToken&) override {
      co_return ErrorCode::render_failed;
    }
  };

  class FailingImportRenderer final : public yacut::hal::IRenderer {
   public:
    FailingImportRenderer() : ctx_(cpu_.context()) {}
    yacut::hal::IGpuContext& context() noexcept override { return ctx_; }
    yacut::hal::IColorConvertRenderer* color_convert_renderer() noexcept override { return &cc_; }
    yacut::hal::ICompositorRenderer* compositor_renderer() noexcept override {
      return cpu_.compositor_renderer();
    }

   private:
    yacut::platform::common::DesktopCpuRenderer cpu_;
    FailingImportGpuContext ctx_;
    StubColorConvert cc_;
  };

  EditorRuntime runtime;
  FailingImportRenderer failing_renderer;
  yacut::editor::OpContext ctx(runtime, failing_renderer, {});

  // 1) GPU 导入失败 + cpu_buffer 载荷：应优雅回退 CPU SIMD/拷贝路径并成功产出 BGRA8。
  FrameBufferPool raw_pool(byte_buffer_traits(4U * 4U * 4U), 2);
  BufferHandle raw_h = raw_pool.acquire();
  ASSERT_TRUE(raw_h.valid());
  auto* pixels = static_cast<std::uint8_t*>(raw_h.data());
  for (std::size_t i = 0; i < 4U * 4U * 4U; ++i) {
    pixels[i] = static_cast<std::uint8_t>(i);
  }

  BufferHandle pkt_h = ctx.packet_pool.acquire();
  auto* pkt = pkt_h.as<yacut::editor::DynamicDecodedPacket>();
  pkt->raw_frame = FrameRef(std::move(raw_h));
  pkt->kind = yacut::hal::TextureKind::cpu_buffer;
  pkt->layout = yacut::pipeline::PixelLayout::bgra8;
  pkt->width = 4;
  pkt->height = 4;
  EvaluatedInput in_cpu;
  in_cpu.status = ExecStatus::ok;
  in_cpu.frame = FrameRef(std::move(pkt_h));

  VideoToken tok;
  ColorNormalizeOp norm_op{1, 10};
  const NodeOutputs ok_out =
      sync_wait(yacut::editor::eval_color_normalize(ctx, norm_op, {&in_cpu, 1}, tok));
  EXPECT_EQ(ok_out.status, ExecStatus::ok);
  ASSERT_FALSE(ok_out.ports.empty());
  ASSERT_TRUE(ok_out.ports[0].valid());
  const auto* out_tex = ok_out.ports[0].as<yacut::hal::GpuTexture>();
  ASSERT_TRUE(out_tex != nullptr);
  EXPECT_EQ(out_tex->kind, yacut::hal::TextureKind::cpu_buffer);
  EXPECT_EQ(out_tex->width, std::uint32_t{4});
  EXPECT_EQ(out_tex->height, std::uint32_t{4});

  // 2) GPU 导入失败 + platform_buffer 句柄：禁止强转按字节读取，必须安全返回 failed。
  BufferHandle plat_pkt_h = ctx.packet_pool.acquire();
  auto* plat_pkt = plat_pkt_h.as<yacut::editor::DynamicDecodedPacket>();
  plat_pkt->raw_frame = FrameRef(raw_pool.acquire());
  plat_pkt->kind = yacut::hal::TextureKind::platform_buffer;
  plat_pkt->layout = yacut::pipeline::PixelLayout::nv12;
  plat_pkt->width = 4;
  plat_pkt->height = 4;
  EvaluatedInput in_plat;
  in_plat.status = ExecStatus::ok;
  in_plat.frame = FrameRef(std::move(plat_pkt_h));

  const NodeOutputs fail_out_gpu =
      sync_wait(yacut::editor::eval_color_normalize(ctx, norm_op, {&in_plat, 1}, tok));
  EXPECT_EQ(fail_out_gpu.status, ExecStatus::failed);

  // 3) 纯 CPU 渲染器收到 platform_buffer 句柄：同样显式校验并安全返回 failed。
  yacut::platform::common::DesktopCpuRenderer pure_cpu;
  yacut::editor::OpContext cpu_ctx(runtime, pure_cpu, {});
  const NodeOutputs fail_out_cpu =
      sync_wait(yacut::editor::eval_color_normalize(cpu_ctx, norm_op, {&in_plat, 1}, tok));
  EXPECT_EQ(fail_out_cpu.status, ExecStatus::failed);
}
