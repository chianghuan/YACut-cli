// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "support/test_framework.hpp"
#include "yacut/core/animation/anim_track.hpp"
#include "yacut/draft/draft_asset.hpp"
#include "yacut/draft/draft_loader.hpp"
#include "yacut/editor/editor.hpp"
#include "yacut/editor/grabber.hpp"

#if defined(__APPLE__)
#include "yacut/platform/apple/apple_backends.hpp"
#elif defined(_WIN32)
#include "yacut/platform/windows/windows_backends.hpp"
#elif defined(YACUT_TEST_HAS_LINUX_BACKENDS)
#include "yacut/platform/linux/linux_backends.hpp"
#endif

namespace {

using namespace std::chrono_literals;
using yacut::core::AnimTrack;
using yacut::core::ColorRGBA;
using yacut::core::EdgeOverflowPolicy;
using yacut::core::Expected;
using yacut::core::Status;
using yacut::draft::AssetOpener;
using yacut::draft::DraftChangeLevel;
using yacut::draft::DraftDocument;
using yacut::draft::DraftEffectParams;
using yacut::draft::DraftParams;
using yacut::draft::TransitionLayout;
using yacut::editor::ContactSheetOptions;
using yacut::editor::EditorConfig;
using yacut::editor::GrabOptions;
using yacut::editor::GrabbedFrame;
using yacut::editor::YACutEditor;

class FsAssetOpener final : public AssetOpener {
 public:
  Status open(std::string_view, std::string_view path) override {
    std::error_code ec;
    const std::filesystem::path p{std::string(path)};
    if ((!std::filesystem::is_regular_file(p, ec) && !std::filesystem::is_directory(p, ec)) || ec) {
      return yacut::core::ErrorCode::container_open_failed;
    }
    return {};
  }
};

std::filesystem::path drafts_dir() {
  return std::filesystem::path(YACUT_SOURCE_DIR) / "tests" / "data" / "drafts";
}

std::filesystem::path burn_wipe_yafx_path() {
  return std::filesystem::path(YACUT_SOURCE_DIR) / "tests" / "data" / "packages" /
         "burn_wipe.yafx";
}

std::filesystem::path cross_dissolve_yafx_path() {
  return std::filesystem::path(YACUT_SOURCE_DIR) / "tests" / "data" / "packages" /
         "cross_dissolve.yafx";
}

std::string read_text_file(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

std::unique_ptr<YACutEditor> make_editor(const std::filesystem::path& resource_root,
                                         bool prefer_gpu = true) {
  if (const char* force_cpu = std::getenv("YACUT_TEST_FORCE_CPU");
      force_cpu != nullptr && force_cpu[0] != '\0' && force_cpu[0] != '0') {
    prefer_gpu = false;
  }
  EditorConfig cfg;
  cfg.resource_root = resource_root.string();
  cfg.asset_opener = std::make_shared<FsAssetOpener>();
  cfg.fps = yacut::core::RationalFps{30, 1};
  cfg.prefer_gpu = prefer_gpu;
  auto created = YACutEditor::create(std::move(cfg));
  if (!created) {
    return nullptr;
  }
  if (prefer_gpu) {
#if defined(__APPLE__)
    static_cast<void>(
        yacut::platform::apple::register_apple_backends(created.value()->backends()));
#elif defined(_WIN32)
    static_cast<void>(
        yacut::platform::windows::register_windows_backends(created.value()->backends()));
#elif defined(YACUT_TEST_HAS_LINUX_BACKENDS)
    static_cast<void>(
        yacut::platform::linux_platform::register_linux_backends(created.value()->backends()));
#endif
  }
  return std::move(created.value());
}

struct FrameStats {
  double mean_luma = 0.0;
  double mean_alpha = 0.0;
  std::size_t warm_orange_pixels = 0;
};

FrameStats analyze_frame(const GrabbedFrame& frame) {
  FrameStats st;
  if (frame.width == 0 || frame.height == 0 || frame.pixels.empty()) {
    return st;
  }
  const std::size_t count = static_cast<std::size_t>(frame.width) * frame.height;
  double luma_sum = 0.0;
  double alpha_sum = 0.0;
  for (std::uint32_t y = 0; y < frame.height; ++y) {
    const std::uint8_t* row = frame.pixels.data() + static_cast<std::size_t>(y) * frame.stride;
    for (std::uint32_t x = 0; x < frame.width; ++x) {
      const std::uint8_t b = row[x * 4U + 0U];
      const std::uint8_t g = row[x * 4U + 1U];
      const std::uint8_t r = row[x * 4U + 2U];
      const std::uint8_t a = row[x * 4U + 3U];
      luma_sum += 0.2126 * r + 0.7152 * g + 0.0722 * b;
      alpha_sum += a;
      // 燃烧边缘橙色辉光像素（R 强、G 中高、B 明显低于 R 且有一定亮度）
      if (r >= 170U && static_cast<int>(r) - static_cast<int>(b) >= 75 &&
          static_cast<int>(r) >= static_cast<int>(g) + 20 && g >= 60U) {
        ++st.warm_orange_pixels;
      }
    }
  }
  st.mean_luma = luma_sum / static_cast<double>(count);
  st.mean_alpha = alpha_sum / static_cast<double>(count);
  return st;
}

double mean_abs_rgb_diff(const GrabbedFrame& a, const GrabbedFrame& b) {
  if (a.width != b.width || a.height != b.height || a.width == 0 || a.height == 0) {
    return 255.0;
  }
  double sum = 0.0;
  const std::size_t count = static_cast<std::size_t>(a.width) * a.height * 3U;
  for (std::uint32_t y = 0; y < a.height; ++y) {
    const std::uint8_t* ra = a.pixels.data() + static_cast<std::size_t>(y) * a.stride;
    const std::uint8_t* rb = b.pixels.data() + static_cast<std::size_t>(y) * b.stride;
    for (std::uint32_t x = 0; x < a.width; ++x) {
      sum += std::abs(static_cast<int>(ra[x * 4U + 0U]) - static_cast<int>(rb[x * 4U + 0U]));
      sum += std::abs(static_cast<int>(ra[x * 4U + 1U]) - static_cast<int>(rb[x * 4U + 1U]));
      sum += std::abs(static_cast<int>(ra[x * 4U + 2U]) - static_cast<int>(rb[x * 4U + 2U]));
    }
  }
  return sum / static_cast<double>(count);
}

}  // namespace

TEST(TransitionYafxE2E, Draft17RendersRealVideoBurnWipeAndOptionalContactSheet) {
  const std::filesystem::path draft_path = drafts_dir() / "17-preview-yafx-burn-wipe-720p.json";
  const std::string json = read_text_file(draft_path);
  ASSERT_FALSE(json.empty());

  auto editor = make_editor(drafts_dir(), /*prefer_gpu=*/true);
  ASSERT_TRUE(editor != nullptr);
  ASSERT_TRUE(editor->load(json).ok());
  EXPECT_EQ(editor->duration(), 9000ms);
  ASSERT_TRUE(editor->attach_grabber().ok());

  const GrabOptions grab_opts{.width = 320, .height = 180};
  // tr_burn 位于 [2400ms, 3600ms)：progress = 0.0 / 0.25 / 0.5 / 0.75 / 1.0
  const std::vector<std::chrono::nanoseconds> ts = {2400ms, 2700ms, 3000ms, 3300ms, 3600ms};
  std::vector<GrabbedFrame> frames;
  frames.reserve(ts.size());
  for (std::chrono::nanoseconds t : ts) {
    auto f = editor->grabber().grab(t, grab_opts);
    ASSERT_TRUE(f.has_value());
    EXPECT_EQ(f.value().width, 320U);
    EXPECT_EQ(f.value().height, 180U);
    const FrameStats st = analyze_frame(f.value());
    EXPECT_TRUE(st.mean_luma > 5.0);
    EXPECT_TRUE(st.mean_alpha > 250.0);
    frames.push_back(std::move(f.value()));
  }

  // 两端真实素材画面显著不同，中间各帧既不同于 A 也不同于 B。
  EXPECT_TRUE(mean_abs_rgb_diff(frames[0], frames[4]) > 10.0);
  EXPECT_TRUE(mean_abs_rgb_diff(frames[2], frames[0]) > 8.0);
  EXPECT_TRUE(mean_abs_rgb_diff(frames[2], frames[4]) > 8.0);

  // 在启用 GPU 自定义着色器（macOS Metal）时，中间帧应可见明显橙色燃烧辉光边缘。
  if (editor->using_gpu_renderer()) {
    const FrameStats mid_stats = analyze_frame(frames[2]);
    const FrameStats start_stats = analyze_frame(frames[0]);
    const FrameStats end_stats = analyze_frame(frames[4]);
    EXPECT_TRUE(mid_stats.warm_orange_pixels >
                std::max(start_stats.warm_orange_pixels, end_stats.warm_orange_pixels) + 50U);
  }

  // 可选导出 5 帧横向 Contact Sheet PNG，供人工/自动化视觉评审。
  if (const char* out_env = std::getenv("YACUT_YAFX_CONTACT_SHEET_OUT");
      out_env != nullptr && out_env[0] != '\0') {
    ContactSheetOptions sheet;
    sheet.timestamps = ts;
    sheet.columns = 5;
    sheet.rows = 1;
    sheet.cell_width = 320;
    sheet.cell_height = 180;
    sheet.padding = 6;
    sheet.draw_timecode = true;
    sheet.format = yacut::hal::ImageEncodeFormat::png;
    ASSERT_TRUE(editor->grabber().save_contact_sheet(out_env, sheet).ok());
    EXPECT_TRUE(std::filesystem::exists(out_env));
  }
}

TEST(TransitionYafxE2E, LogicalPackageRegistrationAndCloneSharing) {
  const std::string logical_draft = R"({
    "version": 1,
    "canvas": { "width": 640, "height": 360 },
    "assets": {
      "bbb": { "path": "../media-720p/BigBuckBunny-720p-av.mp4" },
      "sintel": { "path": "../media-720p/Sintel-720p.mp4" }
    },
    "tracks": [
      {
        "id": "v-main",
        "kind": "video",
        "clips": [
          { "id": "c1", "type": "video", "asset": "bbb", "timeline": { "start": 0, "end": 2000 }, "source": { "in": 2000 } },
          { "id": "c2", "type": "video", "asset": "sintel", "timeline": { "start": 2000, "end": 4000 }, "source": { "in": 2000 } }
        ],
        "transitions": [
          {
            "id": "tr_logical",
            "from_clip": "c1",
            "to_clip": "c2",
            "asset": "com.yacut.transition.burn_wipe",
            "duration": 1000,
            "alignment": 0.5,
            "layout": "handle",
            "overflow": "freeze_edge"
          }
        ]
      }
    ],
    "params": {
      "effects": {
        "tr_logical": {
          "bypass": false,
          "args": {
            "intensity": { "type": "f64", "value": 1.8 },
            "edge_width": { "type": "f64", "value": 0.14 },
            "edge_color": { "type": "rgba", "value": [1.0, 0.42, 0.08, 1.0] }
          }
        }
      }
    }
  })";

  auto editor = make_editor(drafts_dir(), /*prefer_gpu=*/true);
  ASSERT_TRUE(editor != nullptr);
  ASSERT_TRUE(
      editor->register_effect_package("com.yacut.transition.burn_wipe", burn_wipe_yafx_path())
          .ok());
  ASSERT_TRUE(editor->load(logical_draft).ok());
  ASSERT_TRUE(editor->attach_grabber().ok());

  const GrabOptions grab_opts{.width = 320, .height = 180};
  auto mid_registered = editor->grabber().grab(2000ms, grab_opts);
  ASSERT_TRUE(mid_registered.has_value());

  // clone() 必须共享同一 EffectPackageRegistry，无需重新注册即可渲染完全一致的像素。
  auto cloned = editor->clone();
  ASSERT_TRUE(cloned.has_value());
  ASSERT_TRUE(cloned.value()->attach_grabber().ok());
  auto mid_cloned = cloned.value()->grabber().grab(2000ms, grab_opts);
  ASSERT_TRUE(mid_cloned.has_value());
  EXPECT_TRUE(mean_abs_rgb_diff(mid_registered.value(), mid_cloned.value()) < 1.0);

  // 注销逻辑包后无有效包，应直接执行硬切兜底（progress < 0.5 输出 A，>= 0.5 输出 B），不报错不崩溃。
  editor->unregister_effect_package("com.yacut.transition.burn_wipe");
  auto mid_fallback = editor->grabber().grab(2000ms, grab_opts);
  auto pre_fallback = editor->grabber().grab(1750ms, grab_opts);
  ASSERT_TRUE(mid_fallback.has_value() && pre_fallback.has_value());
  EXPECT_TRUE(analyze_frame(mid_fallback.value()).warm_orange_pixels < 50U);
  EXPECT_TRUE(mean_abs_rgb_diff(pre_fallback.value(), mid_fallback.value()) > 10.0);
  if (editor->using_gpu_renderer()) {
    // 烧边 Shader 退回硬切后像素应与注册态明显不同（橙色辉光消失）。
    EXPECT_TRUE(mean_abs_rgb_diff(mid_registered.value(), mid_fallback.value()) > 3.0);
  }
}

TEST(TransitionYafxE2E, L1UpdateParamsZeroRebuildAndBypassHardCut) {
  const std::filesystem::path draft_path = drafts_dir() / "17-preview-yafx-burn-wipe-720p.json";
  const std::string json = read_text_file(draft_path);
  ASSERT_FALSE(json.empty());

  auto editor = make_editor(drafts_dir(), /*prefer_gpu=*/true);
  ASSERT_TRUE(editor != nullptr);
  ASSERT_TRUE(editor->load(json).ok());
  ASSERT_TRUE(editor->attach_grabber().ok());

  const std::uint64_t rebuilds_after_load = editor->rebuild_count();
  const GrabOptions grab_opts{.width = 320, .height = 180};

  auto mid_initial = editor->grabber().grab(3000ms, grab_opts);
  ASSERT_TRUE(mid_initial.has_value());

  // 1) L1 update_params 调低 intensity 到 0.0 -> 零 rebuild 且画面变化（GPU 辉光消失）。
  const Status low_st = editor->update_params(R"({
    "effects": {
      "tr_burn": {
        "args": {
          "intensity": { "type": "f64", "value": 0.0 }
        }
      }
    }
  })");
  ASSERT_TRUE(low_st.ok());
  EXPECT_EQ(editor->last_change_level(), DraftChangeLevel::l1_params);
  EXPECT_EQ(editor->rebuild_count(), rebuilds_after_load);

  auto mid_low = editor->grabber().grab(3000ms, grab_opts);
  ASSERT_TRUE(mid_low.has_value());
  if (editor->using_gpu_renderer()) {
    EXPECT_TRUE(mean_abs_rgb_diff(mid_initial.value(), mid_low.value()) > 2.0);
  }

  // 2) L1 update_params 开启 bypass = true -> 零 rebuild，且 progress < 0.5 硬切 A，>= 0.5 硬切 B。
  const Status bypass_st = editor->update_params([](DraftParams& p) {
    DraftEffectParams ep = p.effect_params("tr_burn");
    ep.bypass = true;
    p.set_effect_params("tr_burn", ep);
  });
  ASSERT_TRUE(bypass_st.ok());
  EXPECT_EQ(editor->last_change_level(), DraftChangeLevel::l1_params);
  EXPECT_EQ(editor->rebuild_count(), rebuilds_after_load);

  // tr_burn 窗口 [2400, 3600): 2700ms (p=0.25) 应为纯 A；3300ms (p=0.75) 应为纯 B。
  auto bypass_p25 = editor->grabber().grab(2700ms, grab_opts);
  auto bypass_p75 = editor->grabber().grab(3300ms, grab_opts);
  ASSERT_TRUE(bypass_p25.has_value());
  ASSERT_TRUE(bypass_p75.has_value());

  // 构造对照：关闭 bypass 时 2700ms 和 3300ms 均处于转场混合中，应与硬切结果不同。
  ASSERT_TRUE(editor->update_params([](DraftParams& p) {
    DraftEffectParams ep = p.effect_params("tr_burn");
    ep.bypass = false;
    ep.args["intensity"] = AnimTrack<double>{1.6};
    p.set_effect_params("tr_burn", ep);
  }).ok());
  EXPECT_EQ(editor->rebuild_count(), rebuilds_after_load);

  auto active_p25 = editor->grabber().grab(2700ms, grab_opts);
  auto active_p75 = editor->grabber().grab(3300ms, grab_opts);
  ASSERT_TRUE(active_p25.has_value());
  ASSERT_TRUE(active_p75.has_value());

  // bypass 状态下 2700ms 与 3300ms 分属两段完全不同的素材；
  // 启用 GPU 自定义着色器后端时 active_* 为烧边混合帧（与硬切显著不同），
  // 纯 CPU 后端无自定义着色器时按契约同样执行硬切兜底（绝不静默叠化，像素与 bypass 一致）。
  EXPECT_TRUE(mean_abs_rgb_diff(bypass_p25.value(), bypass_p75.value()) > 10.0);
  if (editor->using_gpu_renderer()) {
    EXPECT_TRUE(mean_abs_rgb_diff(bypass_p25.value(), active_p25.value()) > 2.0);
    EXPECT_TRUE(mean_abs_rgb_diff(bypass_p75.value(), active_p75.value()) > 2.0);

    // 在带 GPU 的开发机上同步验证纯 CPU 后端路径，防止硬切兜底契约仅在无 GPU Linux CI 上暴露。
    auto cpu_editor = make_editor(drafts_dir(), /*prefer_gpu=*/false);
    ASSERT_TRUE(cpu_editor != nullptr);
    ASSERT_TRUE(cpu_editor->load(json).ok());
    ASSERT_TRUE(cpu_editor->attach_grabber().ok());
    EXPECT_FALSE(cpu_editor->using_gpu_renderer());
    auto cpu_active_p25 = cpu_editor->grabber().grab(2700ms, grab_opts);
    auto cpu_active_p75 = cpu_editor->grabber().grab(3300ms, grab_opts);
    ASSERT_TRUE(cpu_active_p25.has_value());
    ASSERT_TRUE(cpu_active_p75.has_value());
    ASSERT_TRUE(cpu_editor->update_params(R"({"effects":{"tr_burn":{"bypass":true}}})").ok());
    auto cpu_bypass_p25 = cpu_editor->grabber().grab(2700ms, grab_opts);
    auto cpu_bypass_p75 = cpu_editor->grabber().grab(3300ms, grab_opts);
    ASSERT_TRUE(cpu_bypass_p25.has_value());
    ASSERT_TRUE(cpu_bypass_p75.has_value());
    EXPECT_TRUE(mean_abs_rgb_diff(cpu_bypass_p25.value(), cpu_active_p25.value()) < 1.0);
    EXPECT_TRUE(mean_abs_rgb_diff(cpu_bypass_p75.value(), cpu_active_p75.value()) < 1.0);
  } else {
    EXPECT_TRUE(mean_abs_rgb_diff(bypass_p25.value(), active_p25.value()) < 1.0);
    EXPECT_TRUE(mean_abs_rgb_diff(bypass_p75.value(), active_p75.value()) < 1.0);
  }
}

TEST(TransitionYafxE2E, L2TopologyEditRebuildsAndUpdatesRippleDuration) {
  const std::filesystem::path draft_path = drafts_dir() / "17-preview-yafx-burn-wipe-720p.json";
  const std::string json = read_text_file(draft_path);
  ASSERT_FALSE(json.empty());

  auto editor = make_editor(drafts_dir(), /*prefer_gpu=*/true);
  ASSERT_TRUE(editor != nullptr);
  ASSERT_TRUE(editor->load(json).ok());
  ASSERT_TRUE(editor->attach_grabber().ok());
  EXPECT_EQ(editor->duration(), 9000ms);
  const std::uint64_t r0 = editor->rebuild_count();

  // 修改 L2：将两个转场切换为 ripple 且调整 duration，观察 rebuild_count 递增与总时长精确缩短。
  DraftDocument next = editor->document();
  auto next_topo = std::make_shared<yacut::draft::DraftTopology>(*next.topology);
  ASSERT_FALSE(next_topo->tracks.empty());
  ASSERT_EQ(next_topo->tracks[0].transitions.size(), 2U);
  for (auto& tr : next_topo->tracks[0].transitions) {
    if (tr.id == "tr_burn") {
      tr.duration_ms = 1000;
      tr.alignment = 1.0;
      tr.layout = TransitionLayout::ripple;
    } else if (tr.id == "tr_burn_2") {
      tr.duration_ms = 800;
      tr.layout = TransitionLayout::ripple;
    }
  }
  next.topology = std::move(next_topo);

  ASSERT_TRUE(editor->load(next).ok());
  EXPECT_EQ(editor->last_change_level(), DraftChangeLevel::l2_topology);
  EXPECT_EQ(editor->rebuild_count(), r0 + 1U);
  // 原始 9000ms - 1000ms - 800ms = 7200ms
  EXPECT_EQ(editor->duration(), 7200ms);

  // 新 ripple 交叠窗口 [2000ms, 3000ms) 中点 2500ms 应可正常抓取转场帧。
  auto frame = editor->grabber().grab(2500ms, GrabOptions{.width = 320, .height = 180});
  ASSERT_TRUE(frame.has_value());
  EXPECT_TRUE(analyze_frame(frame.value()).mean_luma > 5.0);
}

TEST(TransitionYafxE2E, FreezeEdgeOverflowLongHandleIsDeterministicAcrossRandomScrub) {
  // Clip A: [0, 1000) source.in=9200 -> 源片长 10000ms，handle +800ms 外推至 11000ms（越过尾边界）
  // Clip B: [1000, 2000) source.in=0 -> handle -800ms 外推至 -800ms（越过头边界）
  // 两端均处于严重越界区，overflow="freeze_edge" 必须产出非透明、确定性一致的帧。
  const std::string overflow_draft = R"({
    "version": 1,
    "canvas": { "width": 640, "height": 360 },
    "assets": {
      "bbb": { "path": "../media-720p/BigBuckBunny-720p-av.mp4" },
      "sintel": { "path": "../media-720p/Sintel-720p.mp4" },
      "fx_burn": { "path": "../packages/burn_wipe.yafx" }
    },
    "tracks": [
      {
        "id": "v-main",
        "kind": "video",
        "clips": [
          { "id": "c1", "type": "video", "asset": "bbb", "timeline": { "start": 0, "end": 1000 }, "source": { "in": 9200 } },
          { "id": "c2", "type": "video", "asset": "sintel", "timeline": { "start": 1000, "end": 2000 }, "source": { "in": 0 } }
        ],
        "transitions": [
          {
            "id": "tr_long",
            "from_clip": "c1",
            "to_clip": "c2",
            "asset": "fx_burn",
            "duration": 1600,
            "alignment": 0.5,
            "layout": "handle",
            "overflow": "freeze_edge"
          }
        ]
      }
    ],
    "params": {
      "effects": {
        "tr_long": {
          "bypass": false,
          "args": {
            "intensity": { "type": "f64", "value": 1.2 },
            "edge_width": { "type": "f64", "value": 0.1 },
            "edge_color": { "type": "rgba", "value": [1.0, 0.45, 0.1, 1.0] }
          }
        }
      }
    }
  })";

  auto editor = make_editor(drafts_dir(), /*prefer_gpu=*/true);
  ASSERT_TRUE(editor != nullptr);
  ASSERT_TRUE(editor->load(overflow_draft).ok());
  ASSERT_TRUE(editor->attach_grabber().ok());

  const GrabOptions grab_opts{.width = 320, .height = 180};
  // 交叠窗口 [200ms, 1800ms):
  // - 400ms: B 源时刻 -600ms (负越界定格首帧)
  // - 1000ms: 剪辑点 (A 源 10200ms 尾越界定格末帧, B 源 0ms)
  // - 1600ms: A 源时刻 10800ms (尾越界定格末帧)
  const std::vector<std::chrono::nanoseconds> forward_ts = {400ms, 1000ms, 1600ms};
  std::vector<GrabbedFrame> forward_frames;
  for (std::chrono::nanoseconds t : forward_ts) {
    auto f = editor->grabber().grab(t, grab_opts);
    ASSERT_TRUE(f.has_value());
    const FrameStats st = analyze_frame(f.value());
    EXPECT_TRUE(st.mean_alpha > 250.0);
    EXPECT_TRUE(st.mean_luma > 3.0);
    forward_frames.push_back(std::move(f.value()));
  }

  // 倒序 / 随机跳帧抓取同一批越界时刻，必须与正向抓取完全一致（零依赖历史缓存帧）。
  auto rev_1600 = editor->grabber().grab(1600ms, grab_opts);
  auto rev_400 = editor->grabber().grab(400ms, grab_opts);
  auto rev_1000 = editor->grabber().grab(1000ms, grab_opts);
  ASSERT_TRUE(rev_1600.has_value());
  ASSERT_TRUE(rev_400.has_value());
  ASSERT_TRUE(rev_1000.has_value());

  EXPECT_TRUE(mean_abs_rgb_diff(forward_frames[0], rev_400.value()) < 1.0);
  EXPECT_TRUE(mean_abs_rgb_diff(forward_frames[1], rev_1000.value()) < 1.0);
  EXPECT_TRUE(mean_abs_rgb_diff(forward_frames[2], rev_1600.value()) < 1.0);
}

TEST(TransitionYafxE2E, CorruptYafxFailsOnceAtLoadAndDoesNotRetryDiskPerFrame) {
  std::error_code ec;
  const std::filesystem::path temp_root =
      std::filesystem::temp_directory_path(ec) /
      ("yacut_corrupt_yafx_test_" +
       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  ASSERT_FALSE(ec);
  ASSERT_TRUE(std::filesystem::create_directories(temp_root, ec));
  struct TempDirGuard {
    std::filesystem::path dir;
    ~TempDirGuard() {
      std::error_code cleanup_ec;
      std::filesystem::remove_all(dir, cleanup_ec);
    }
  } guard{temp_root};

  const std::filesystem::path media_dir =
      std::filesystem::path(YACUT_SOURCE_DIR) / "tests" / "data" / "media-720p";
  const auto stage_media_file = [](const std::filesystem::path& src,
                                   const std::filesystem::path& dst,
                                   std::error_code& stage_ec) {
    std::filesystem::create_symlink(src, dst, stage_ec);
    if (!stage_ec) {
      return;
    }
    stage_ec.clear();
    std::filesystem::create_hard_link(src, dst, stage_ec);
    if (!stage_ec) {
      return;
    }
    stage_ec.clear();
    std::filesystem::copy_file(src, dst, std::filesystem::copy_options::overwrite_existing,
                               stage_ec);
  };
  stage_media_file(media_dir / "BigBuckBunny-720p-av.mp4", temp_root / "bbb.mp4", ec);
  ASSERT_FALSE(ec);
  stage_media_file(media_dir / "Sintel-720p.mp4", temp_root / "sintel.mp4", ec);
  ASSERT_FALSE(ec);

  const std::filesystem::path broken_path = temp_root / "broken.yafx";
  {
    std::ofstream out(broken_path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(out.is_open());
    out << "NOT_A_VALID_YAFX_ZIP_ARCHIVE";
  }

  const std::string corrupt_draft = R"({
    "version": 1,
    "canvas": { "width": 640, "height": 360 },
    "assets": {
      "bbb": { "path": "bbb.mp4" },
      "sintel": { "path": "sintel.mp4" },
      "fx_broken": { "path": "broken.yafx" }
    },
    "tracks": [
      {
        "id": "v-main",
        "kind": "video",
        "clips": [
          { "id": "c1", "type": "video", "asset": "bbb", "timeline": { "start": 0, "end": 2000 }, "source": { "in": 2000 } },
          { "id": "c2", "type": "video", "asset": "sintel", "has_audio": false, "timeline": { "start": 2000, "end": 4000 }, "source": { "in": 2000 } }
        ],
        "transitions": [
          {
            "id": "tr_broken",
            "from_clip": "c1",
            "to_clip": "c2",
            "asset": "fx_broken",
            "duration": 1000,
            "alignment": 0.5,
            "layout": "handle",
            "overflow": "freeze_edge"
          }
        ]
      }
    ]
  })";

  auto editor = make_editor(temp_root, /*prefer_gpu=*/true);
  ASSERT_TRUE(editor != nullptr);
  ASSERT_TRUE(editor->load(corrupt_draft).ok());

  bool saw_failed_load_warning = false;
  for (const std::string& w : editor->warnings()) {
    if (w.find("fx_broken") != std::string::npos && w.find("failed to load") != std::string::npos) {
      saw_failed_load_warning = true;
      break;
    }
  }
  EXPECT_TRUE(saw_failed_load_warning);

  // 用合法 burn_wipe.yafx 覆盖磁盘上的 broken.yafx：若渲染期仍会每帧重试磁盘，则会突然出现橙色烧边；
  // 正确行为是 load() 期一次性降级为 hard_cut，后续各帧绝不再重读磁盘。
  std::filesystem::copy_file(burn_wipe_yafx_path(), broken_path,
                             std::filesystem::copy_options::overwrite_existing, ec);
  ASSERT_FALSE(ec);

  ASSERT_TRUE(editor->attach_grabber().ok());
  const GrabOptions grab_opts{.width = 320, .height = 180};
  auto mid_1 = editor->grabber().grab(2000ms, grab_opts);
  auto mid_2 = editor->grabber().grab(2000ms, grab_opts);
  ASSERT_TRUE(mid_1.has_value());
  ASSERT_TRUE(mid_2.has_value());
  EXPECT_TRUE(analyze_frame(mid_1.value()).mean_luma > 5.0);
  EXPECT_TRUE(mean_abs_rgb_diff(mid_1.value(), mid_2.value()) < 1.0);
  // 与硬切兜底语义一致：不应出现 burn_wipe 的橙色烧边像素。
  EXPECT_TRUE(analyze_frame(mid_1.value()).warm_orange_pixels < 50U);
}

TEST(TransitionYafxE2E, BypassHardCutWithTransparentOverflowUsesValidAlternateOnEos) {
  // Clip A: [0, 1000) source.in=9800 -> 1000ms 剪辑点时源时刻 10800ms 已超 10s 片尾（EOS）；
  // alignment=0.0 -> 交叠窗口 [1000ms, 2200ms)，overflow="transparent"，bypass=true。
  // 在 1300ms (progress=0.25 < 0.5) 处 A 为 EOS 而 B 有效，bypass 应回退输出有效 B 帧而非闪黑/透明。
  const std::string bypass_eos_draft = R"({
    "version": 1,
    "canvas": { "width": 640, "height": 360 },
    "assets": {
      "bbb": { "path": "../media-720p/BigBuckBunny-720p-av.mp4" },
      "sintel": { "path": "../media-720p/Sintel-720p.mp4" },
      "fx_burn": { "path": "../packages/burn_wipe.yafx" }
    },
    "tracks": [
      {
        "id": "v-main",
        "kind": "video",
        "clips": [
          { "id": "c1", "type": "video", "asset": "bbb", "timeline": { "start": 0, "end": 1000 }, "source": { "in": 9800 } },
          { "id": "c2", "type": "video", "asset": "sintel", "has_audio": false, "timeline": { "start": 1000, "end": 3000 }, "source": { "in": 2000 } }
        ],
        "transitions": [
          {
            "id": "tr_bypass_eos",
            "from_clip": "c1",
            "to_clip": "c2",
            "asset": "fx_burn",
            "duration": 1200,
            "alignment": 0.0,
            "layout": "handle",
            "overflow": "transparent"
          }
        ]
      }
    ],
    "params": {
      "effects": {
        "tr_bypass_eos": {
          "bypass": true
        }
      }
    }
  })";

  auto editor = make_editor(drafts_dir(), /*prefer_gpu=*/true);
  ASSERT_TRUE(editor != nullptr);
  ASSERT_TRUE(editor->load(bypass_eos_draft).ok());
  ASSERT_TRUE(editor->attach_grabber().ok());

  const GrabOptions grab_opts{.width = 320, .height = 180};
  auto frame = editor->grabber().grab(1300ms, grab_opts);
  ASSERT_TRUE(frame.has_value());
  const FrameStats st = analyze_frame(frame.value());
  EXPECT_TRUE(st.mean_alpha > 250.0);
  EXPECT_TRUE(st.mean_luma > 5.0);
}

TEST(TransitionYafxE2E, Draft18LuaBurnWipeRendersUpdatesL1AndScrubsDeterministically) {
  const std::filesystem::path draft_path = drafts_dir() / "18-preview-yafx-lua-burn-wipe-720p.json";
  const std::string json = read_text_file(draft_path);
  ASSERT_FALSE(json.empty());

  auto editor = make_editor(drafts_dir(), /*prefer_gpu=*/true);
  ASSERT_TRUE(editor != nullptr);
  ASSERT_TRUE(editor->load(json).ok());
  EXPECT_EQ(editor->duration(), 9000ms);
  ASSERT_TRUE(editor->attach_grabber().ok());

  const std::uint64_t rebuilds_after_load = editor->rebuild_count();
  const GrabOptions grab_opts{.width = 320, .height = 180};
  // tr_lua_burn 位于 [2400ms, 3600ms)：progress = 0.0 / 0.25 / 0.5 / 0.75 / 1.0
  const std::vector<std::chrono::nanoseconds> ts = {2400ms, 2700ms, 3000ms, 3300ms, 3600ms};
  std::vector<GrabbedFrame> forward_frames;
  forward_frames.reserve(ts.size());
  for (std::chrono::nanoseconds t : ts) {
    auto f = editor->grabber().grab(t, grab_opts);
    ASSERT_TRUE(f.has_value());
    EXPECT_EQ(f.value().width, 320U);
    EXPECT_EQ(f.value().height, 180U);
    const FrameStats st = analyze_frame(f.value());
    EXPECT_TRUE(st.mean_luma > 5.0);
    EXPECT_TRUE(st.mean_alpha > 250.0);
    forward_frames.push_back(std::move(f.value()));
  }

  // 两端素材显著不同，中间转场帧既不同于 A 也不同于 B。
  EXPECT_TRUE(mean_abs_rgb_diff(forward_frames[0], forward_frames[4]) > 10.0);
  EXPECT_TRUE(mean_abs_rgb_diff(forward_frames[2], forward_frames[0]) > 8.0);
  EXPECT_TRUE(mean_abs_rgb_diff(forward_frames[2], forward_frames[4]) > 8.0);

  const FrameStats mid_stats = analyze_frame(forward_frames[2]);
  if (editor->using_gpu_renderer()) {
    const FrameStats start_stats = analyze_frame(forward_frames[0]);
    const FrameStats end_stats = analyze_frame(forward_frames[4]);
    // Lua 派生 u_edge_width / u_glow_gain / warm-shifted u_edge_color 应在 progress=0.5 处产生明显橙色辉光边缘。
    EXPECT_TRUE(mid_stats.warm_orange_pixels >
                std::max(start_stats.warm_orange_pixels, end_stats.warm_orange_pixels) + 50U);
  }

  // 可选导出 5 帧横向 Contact Sheet PNG，供视觉审查。
  if (const char* out_env = std::getenv("YACUT_YAFX_LUA_CONTACT_SHEET_OUT");
      out_env != nullptr && out_env[0] != '\0') {
    ContactSheetOptions sheet;
    sheet.timestamps = ts;
    sheet.columns = 5;
    sheet.rows = 1;
    sheet.cell_width = 320;
    sheet.cell_height = 180;
    sheet.padding = 6;
    sheet.draw_timecode = true;
    sheet.format = yacut::hal::ImageEncodeFormat::png;
    ASSERT_TRUE(editor->grabber().save_contact_sheet(out_env, sheet).ok());
    EXPECT_TRUE(std::filesystem::exists(out_env));
  }

  // 倒序 Scrub 同一批时间戳：Lua 纯函数沙箱无帧间状态泄漏，像素必须与正序完全一致。
  for (std::size_t idx = ts.size(); idx > 0U; --idx) {
    const std::size_t i = idx - 1U;
    auto rev = editor->grabber().grab(ts[i], grab_opts);
    ASSERT_TRUE(rev.has_value());
    EXPECT_TRUE(mean_abs_rgb_diff(forward_frames[i], rev.value()) < 1.0);
  }

  // L1 零 rebuild 热更 intensity -> 0.0：Lua 派生出的 u_edge_width / u_glow_gain 同步归零，画面辉光消失。
  const Status low_st = editor->update_params(R"({
    "effects": {
      "tr_lua_burn": {
        "args": {
          "intensity": { "type": "f64", "value": 0.0 }
        }
      }
    }
  })");
  ASSERT_TRUE(low_st.ok());
  EXPECT_EQ(editor->last_change_level(), DraftChangeLevel::l1_params);
  EXPECT_EQ(editor->rebuild_count(), rebuilds_after_load);

  auto mid_zero = editor->grabber().grab(3000ms, grab_opts);
  ASSERT_TRUE(mid_zero.has_value());
  if (editor->using_gpu_renderer()) {
    EXPECT_TRUE(mean_abs_rgb_diff(forward_frames[2], mid_zero.value()) > 2.0);
    EXPECT_TRUE(analyze_frame(mid_zero.value()).warm_orange_pixels < mid_stats.warm_orange_pixels);
  }
}

TEST(TransitionYafxE2E, Draft19MultiPassGlowBurnWipeRendersShortCircuitsAndReusesPool) {
  const std::filesystem::path draft_path =
      drafts_dir() / "19-preview-yafx-multipass-glow-720p.json";
  const std::string json = read_text_file(draft_path);
  ASSERT_FALSE(json.empty());

  auto editor = make_editor(drafts_dir(), /*prefer_gpu=*/true);
  ASSERT_TRUE(editor != nullptr);
  ASSERT_TRUE(editor->load(json).ok());
  EXPECT_EQ(editor->duration(), 9000ms);
  ASSERT_TRUE(editor->attach_grabber().ok());

  const std::uint64_t rebuilds_after_load = editor->rebuild_count();
  const GrabOptions grab_opts{.width = 320, .height = 180};
  // tr_glow_burn 位于 [2400ms, 3600ms)：progress = 0.0 / 0.25 / 0.5 / 0.75 / 1.0
  const std::vector<std::chrono::nanoseconds> ts = {2400ms, 2700ms, 3000ms, 3300ms, 3600ms};
  std::vector<GrabbedFrame> forward_frames;
  forward_frames.reserve(ts.size());
  for (std::chrono::nanoseconds t : ts) {
    auto f = editor->grabber().grab(t, grab_opts);
    ASSERT_TRUE(f.has_value());
    EXPECT_EQ(f.value().width, 320U);
    EXPECT_EQ(f.value().height, 180U);
    const FrameStats st = analyze_frame(f.value());
    EXPECT_TRUE(st.mean_luma > 5.0);
    EXPECT_TRUE(st.mean_alpha > 250.0);
    forward_frames.push_back(std::move(f.value()));
  }

  // 两端素材显著不同，中间转场帧既不同于 A 也不同于 B。
  EXPECT_TRUE(mean_abs_rgb_diff(forward_frames[0], forward_frames[4]) > 10.0);
  EXPECT_TRUE(mean_abs_rgb_diff(forward_frames[2], forward_frames[0]) > 8.0);
  EXPECT_TRUE(mean_abs_rgb_diff(forward_frames[2], forward_frames[4]) > 8.0);

  const FrameStats mid_glow_stats = analyze_frame(forward_frames[2]);
  if (editor->using_gpu_renderer()) {
    const FrameStats start_stats = analyze_frame(forward_frames[0]);
    const FrameStats end_stats = analyze_frame(forward_frames[4]);
    EXPECT_TRUE(mid_glow_stats.warm_orange_pixels >
                std::max(start_stats.warm_orange_pixels, end_stats.warm_orange_pixels) + 50U);
  }

  // 同时覆盖第 2 段 7-pass (blur_passes=3, cyan edge) 转场窗口中点 6000ms。
  {
    auto tr2_mid = editor->grabber().grab(6000ms, grab_opts);
    ASSERT_TRUE(tr2_mid.has_value());
    const FrameStats tr2_st = analyze_frame(tr2_mid.value());
    EXPECT_TRUE(tr2_st.mean_luma > 5.0);
    EXPECT_TRUE(tr2_st.mean_alpha > 250.0);
  }

  // 可选导出 5 帧横向 Contact Sheet PNG，供 Phase 5 视觉审查。
  if (const char* out_env = std::getenv("YACUT_YAFX_MULTIPASS_CONTACT_SHEET_OUT");
      out_env != nullptr && out_env[0] != '\0') {
    ContactSheetOptions sheet;
    sheet.timestamps = ts;
    sheet.columns = 5;
    sheet.rows = 1;
    sheet.cell_width = 320;
    sheet.cell_height = 180;
    sheet.padding = 6;
    sheet.draw_timecode = true;
    sheet.format = yacut::hal::ImageEncodeFormat::png;
    ASSERT_TRUE(editor->grabber().save_contact_sheet(out_env, sheet).ok());
    EXPECT_TRUE(std::filesystem::exists(out_env));
  }

  // 倒序 Scrub 同一批时间戳：多 Pass 链路无帧间状态泄漏，像素必须与正序完全一致。
  for (std::size_t idx = ts.size(); idx > 0U; --idx) {
    const std::size_t i = idx - 1U;
    auto rev = editor->grabber().grab(ts[i], grab_opts);
    ASSERT_TRUE(rev.has_value());
    EXPECT_TRUE(mean_abs_rgb_diff(forward_frames[i], rev.value()) < 1.0);
  }

  // L1 零 rebuild 热更 glow -> 0.0 触发条件短路（5-pass -> 1-pass with builtin:black）：
  // 画面软辉光光晕消失（平均亮度降低且与开辉光帧存在明显 RGB 差异）。
  const Status short_circuit_st = editor->update_params(R"({
    "effects": {
      "tr_glow_burn": {
        "args": {
          "glow": { "type": "f64", "value": 0.0 }
        }
      }
    }
  })");
  ASSERT_TRUE(short_circuit_st.ok());
  EXPECT_EQ(editor->last_change_level(), DraftChangeLevel::l1_params);
  EXPECT_EQ(editor->rebuild_count(), rebuilds_after_load);

  auto mid_no_glow = editor->grabber().grab(3000ms, grab_opts);
  ASSERT_TRUE(mid_no_glow.has_value());
  if (editor->using_gpu_renderer()) {
    const FrameStats no_glow_stats = analyze_frame(mid_no_glow.value());
    EXPECT_TRUE(mean_abs_rgb_diff(forward_frames[2], mid_no_glow.value()) > 1.5);
    EXPECT_TRUE(mid_glow_stats.mean_luma > no_glow_stats.mean_luma + 1.0);
  }

  // 恢复 glow = 1.8，连续重复抓取 20 帧多 Pass 转场验证中间 RT 纹理池复用稳定（零泄漏、零退化）。
  ASSERT_TRUE(editor->update_params(R"({
    "effects": {
      "tr_glow_burn": {
        "args": {
          "glow": { "type": "f64", "value": 1.8 }
        }
      }
    }
  })").ok());
  EXPECT_EQ(editor->rebuild_count(), rebuilds_after_load);

  for (int iter = 0; iter < 20; ++iter) {
    const auto t = 2500ms + std::chrono::milliseconds((iter % 10) * 100);
    auto f = editor->grabber().grab(t, grab_opts);
    ASSERT_TRUE(f.has_value());
    EXPECT_TRUE(analyze_frame(f.value()).mean_alpha > 250.0);
  }
  auto mid_after_stress = editor->grabber().grab(3000ms, grab_opts);
  ASSERT_TRUE(mid_after_stress.has_value());
  EXPECT_TRUE(mean_abs_rgb_diff(forward_frames[2], mid_after_stress.value()) < 1.0);
}

TEST(ClipEffectYafxE2E, Draft20RetroPrismRendersAndHotUpdatesBypass) {
  const std::filesystem::path drafts_dir =
      std::filesystem::path(YACUT_SOURCE_DIR) / "tests" / "data" / "drafts";
  const std::filesystem::path draft_path = drafts_dir / "20-preview-yafx-clip-effect-720p.json";
  std::ifstream ifs(draft_path, std::ios::binary);
  ASSERT_TRUE(ifs.is_open());
  const std::string draft_json((std::istreambuf_iterator<char>(ifs)),
                               std::istreambuf_iterator<char>());

  auto editor = make_editor(drafts_dir, /*prefer_gpu=*/true);
  ASSERT_TRUE(editor != nullptr);
  ASSERT_TRUE(editor->load(draft_json).ok());
  EXPECT_TRUE(editor->warnings().empty());
  ASSERT_TRUE(editor->attach_grabber().ok());

  const std::uint64_t rebuilds_after_load = editor->rebuild_count();

  GrabOptions grab_opts{};
  grab_opts.width = 640;
  grab_opts.height = 360;

  auto filtered_1500 = editor->grabber().grab(1500ms, grab_opts);
  ASSERT_TRUE(filtered_1500.has_value());
  EXPECT_TRUE(analyze_frame(filtered_1500.value()).mean_alpha > 250.0);

  auto filtered_4000 = editor->grabber().grab(4000ms, grab_opts);
  ASSERT_TRUE(filtered_4000.has_value());
  EXPECT_TRUE(analyze_frame(filtered_4000.value()).mean_alpha > 250.0);

  // L1 热更 bypass=true（零 rebuild），应回退为未加滤镜的原画帧。
  ASSERT_TRUE(editor->update_params(R"({
    "effects": {
      "fx_prism": { "bypass": true }
    }
  })").ok());
  EXPECT_EQ(editor->rebuild_count(), rebuilds_after_load);

  auto bypassed_1500 = editor->grabber().grab(1500ms, grab_opts);
  ASSERT_TRUE(bypassed_1500.has_value());
  if (editor->using_gpu_renderer()) {
    EXPECT_TRUE(mean_abs_rgb_diff(filtered_1500.value(), bypassed_1500.value()) > 2.0);
  }

  // L1 热更恢复 bypass=false，应确定性还原回滤镜输出。
  ASSERT_TRUE(editor->update_params(R"({
    "effects": {
      "fx_prism": { "bypass": false }
    }
  })").ok());
  EXPECT_EQ(editor->rebuild_count(), rebuilds_after_load);

  auto restored_1500 = editor->grabber().grab(1500ms, grab_opts);
  ASSERT_TRUE(restored_1500.has_value());
  EXPECT_TRUE(mean_abs_rgb_diff(filtered_1500.value(), restored_1500.value()) < 1.0);

  // 验证 YACutEditor::dump_plan() 纯 CPU 拓扑与资源路径转储。
  const std::string dump = editor->dump_plan(1500ms);
  EXPECT_TRUE(dump.find("RenderPlan(ts=1.500s") != std::string::npos);
  EXPECT_TRUE(dump.find("v-main/c1") != std::string::npos);
  EXPECT_TRUE(dump.find("fx_prism") != std::string::npos);
  EXPECT_TRUE(dump.find("strength=1.5") != std::string::npos);
  EXPECT_TRUE(dump.find("BigBuckBunny-720p-av.mp4") != std::string::npos);
  EXPECT_TRUE(dump.find("com.yacut.filter.retro_prism") != std::string::npos);
  EXPECT_TRUE(dump.find("retro_prism.yafx") != std::string::npos);
}

TEST(TransitionYafxE2E, ExternalCrossDissolveYafxAndMissingPackageHardCutFallback) {
  const std::string draft_json = R"({
    "version": 1,
    "canvas": { "width": 640, "height": 360 },
    "assets": {
      "bbb": { "path": "../media-720p/BigBuckBunny-720p-av.mp4" },
      "sintel": { "path": "../media-720p/Sintel-720p.mp4" },
      "fx_dissolve_file": { "path": "../packages/cross_dissolve.yafx" }
    },
    "tracks": [
      {
        "id": "v-main",
        "kind": "video",
        "clips": [
          { "id": "c1", "type": "video", "asset": "bbb", "timeline": { "start": 0, "end": 2000 }, "source": { "in": 2000 } },
          { "id": "c2", "type": "video", "asset": "sintel", "has_audio": false, "timeline": { "start": 2000, "end": 4000 }, "source": { "in": 2000 } },
          { "id": "c3", "type": "video", "asset": "bbb", "has_audio": false, "timeline": { "start": 4000, "end": 6000 }, "source": { "in": 2000 } },
          { "id": "c4", "type": "video", "asset": "sintel", "has_audio": false, "timeline": { "start": 6000, "end": 8000 }, "source": { "in": 2000 } }
        ],
        "transitions": [
          {
            "id": "tr_file",
            "from_clip": "c1",
            "to_clip": "c2",
            "asset": "fx_dissolve_file",
            "duration": 1000,
            "alignment": 0.5,
            "layout": "handle",
            "overflow": "freeze_edge"
          },
          {
            "id": "tr_logical",
            "from_clip": "c2",
            "to_clip": "c3",
            "asset": "com.yacut.transition.cross_dissolve",
            "duration": 1000,
            "alignment": 0.5,
            "layout": "handle",
            "overflow": "freeze_edge"
          },
          {
            "id": "tr_no_asset",
            "from_clip": "c3",
            "to_clip": "c4",
            "duration": 1000,
            "alignment": 0.5,
            "layout": "handle",
            "overflow": "freeze_edge"
          }
        ]
      }
    ]
  })";

  auto editor = make_editor(drafts_dir(), /*prefer_gpu=*/true);
  ASSERT_TRUE(editor != nullptr);
  ASSERT_TRUE(editor->load(draft_json).ok());

  // 引擎无内置硬编码 .yafx：未注册逻辑 ID "com.yacut.transition.cross_dissolve" 必须产生未注册告警。
  bool saw_unregistered_warn = false;
  for (const std::string& w : editor->warnings()) {
    if (w.find("com.yacut.transition.cross_dissolve") != std::string::npos &&
        w.find("not registered") != std::string::npos) {
      saw_unregistered_warn = true;
      break;
    }
  }
  EXPECT_TRUE(saw_unregistered_warn);
  ASSERT_TRUE(editor->attach_grabber().ok());

  const GrabOptions grab_opts{.width = 320, .height = 180};
  const std::uint64_t rebuilds_after_load = editor->rebuild_count();

  // 1) 外部文件包 cross_dissolve.yafx ([1500, 2500))：p=0.25 (1750ms) 混合帧既不同于 A 也不同于 B，且支持 curve 热更。
  auto f_start = editor->grabber().grab(1500ms, grab_opts);
  auto f_p25_linear = editor->grabber().grab(1750ms, grab_opts);
  auto f_end = editor->grabber().grab(2500ms, grab_opts);
  ASSERT_TRUE(f_start.has_value() && f_p25_linear.has_value() && f_end.has_value());
  if (editor->using_gpu_renderer()) {
    EXPECT_TRUE(mean_abs_rgb_diff(f_p25_linear.value(), f_start.value()) > 2.0);
    EXPECT_TRUE(mean_abs_rgb_diff(f_p25_linear.value(), f_end.value()) > 2.0);

    ASSERT_TRUE(editor->update_params(R"({
      "effects": { "tr_file": { "args": { "curve": { "type": "f64", "value": 1.0 } } } }
    })").ok());
    EXPECT_EQ(editor->rebuild_count(), rebuilds_after_load);
    auto f_p25_smooth = editor->grabber().grab(1750ms, grab_opts);
    ASSERT_TRUE(f_p25_smooth.has_value());
    EXPECT_TRUE(mean_abs_rgb_diff(f_p25_linear.value(), f_p25_smooth.value()) > 0.5);
  }

  // 2) 未注册逻辑包 tr_logical ([3500, 4500)) 与空 asset tr_no_asset ([5500, 6500))：
  //    无有效包时直接硬切兜底，在 p=0.25 处与显式 bypass=true 硬切帧像素完全一致（绝不静默叠化）。
  auto unreg_p25 = editor->grabber().grab(3750ms, grab_opts);
  auto no_asset_p25 = editor->grabber().grab(5750ms, grab_opts);
  auto no_asset_p75 = editor->grabber().grab(6250ms, grab_opts);
  ASSERT_TRUE(unreg_p25.has_value() && no_asset_p25.has_value() && no_asset_p75.has_value());
  EXPECT_TRUE(mean_abs_rgb_diff(no_asset_p25.value(), no_asset_p75.value()) > 10.0);

  ASSERT_TRUE(editor->update_params(R"({
    "effects": {
      "tr_logical": { "bypass": true },
      "tr_no_asset": { "bypass": true }
    }
  })").ok());
  auto bypass_logical_p25 = editor->grabber().grab(3750ms, grab_opts);
  auto bypass_no_asset_p25 = editor->grabber().grab(5750ms, grab_opts);
  ASSERT_TRUE(bypass_logical_p25.has_value() && bypass_no_asset_p25.has_value());
  EXPECT_TRUE(mean_abs_rgb_diff(unreg_p25.value(), bypass_logical_p25.value()) < 1.0);
  EXPECT_TRUE(mean_abs_rgb_diff(no_asset_p25.value(), bypass_no_asset_p25.value()) < 1.0);

  // 3) 运行期热注册外部 cross_dissolve.yafx 后，tr_logical 立即恢复光学叠化混合。
  ASSERT_TRUE(editor->update_params(R"({
    "effects": { "tr_logical": { "bypass": false } }
  })").ok());
  ASSERT_TRUE(editor
                  ->register_effect_package("com.yacut.transition.cross_dissolve",
                                            cross_dissolve_yafx_path())
                  .ok());
  auto reg_p25 = editor->grabber().grab(3750ms, grab_opts);
  ASSERT_TRUE(reg_p25.has_value());
  if (editor->using_gpu_renderer()) {
    EXPECT_TRUE(mean_abs_rgb_diff(reg_p25.value(), unreg_p25.value()) > 2.0);
  }
}
