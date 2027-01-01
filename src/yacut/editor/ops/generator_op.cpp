// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "yacut/core/platform_profile.hpp"
#include "yacut/editor/ops/ops.hpp"
#include "yacut/vector/lottie_animation.hpp"
#include "yacut/vector/svg_document.hpp"
#include "yacut/vector/svg_style_inliner.hpp"
#include "yacut/vector/vector_scene.hpp"

namespace yacut::editor {
namespace {

std::string to_lower_ascii(std::string_view text) {
  std::string out(text);
  for (char& c : out) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return out;
}

std::string lowercase_extension(const std::filesystem::path& path) {
  return to_lower_ascii(path.extension().string());
}

bool is_svg_extension(std::string_view ext) noexcept { return ext == ".svg"; }

bool is_lottie_extension(std::string_view ext) noexcept {
  return ext == ".lot" || ext == ".lottie" || ext == ".json";
}

struct FileStatStamp {
  std::uint64_t size = 0;
  std::int64_t mtime_ns = 0;
  bool operator==(const FileStatStamp&) const noexcept = default;
};

std::optional<FileStatStamp> stat_file_stamp(const std::filesystem::path& path) noexcept {
  std::error_code ec;
  if (!std::filesystem::is_regular_file(path, ec) || ec) {
    return std::nullopt;
  }
  const auto sz = std::filesystem::file_size(path, ec);
  if (ec) {
    return std::nullopt;
  }
  const auto ftime = std::filesystem::last_write_time(path, ec);
  if (ec) {
    return std::nullopt;
  }
  const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(ftime.time_since_epoch());
  return FileStatStamp{static_cast<std::uint64_t>(sz), ns.count()};
}

std::optional<std::string> read_text_file(const std::filesystem::path& path) {
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs) {
    return std::nullopt;
  }
  std::ostringstream oss;
  oss << ifs.rdbuf();
  return oss.str();
}

struct CachedSvgFile {
  FileStatStamp stamp{};
  std::string raw_xml;
  std::string resource_dir;
  vector::SvgDocument default_doc;
};

std::shared_ptr<const CachedSvgFile> load_cached_svg_file(const std::filesystem::path& path) {
  const std::optional<FileStatStamp> stamp = stat_file_stamp(path);
  if (!stamp.has_value()) {
    return nullptr;
  }
  const std::string key = path.string();
  static std::mutex cache_mutex;
  static std::unordered_map<std::string, std::shared_ptr<const CachedSvgFile>> cache;
  {
    std::lock_guard<std::mutex> lock(cache_mutex);
    if (const auto it = cache.find(key); it != cache.end() && it->second->stamp == *stamp) {
      return it->second;
    }
  }
  const std::optional<std::string> xml = read_text_file(path);
  if (!xml.has_value() || xml->empty()) {
    return nullptr;
  }
  const std::string res_dir = path.parent_path().string();
  auto parsed = vector::SvgDocument::parse(
      *xml, vector::SvgParseOptions{.resource_dir = res_dir, .inline_css_styles = true});
  if (!parsed || !parsed.value().valid()) {
    return nullptr;
  }
  auto entry = std::make_shared<CachedSvgFile>(
      CachedSvgFile{*stamp, *xml, res_dir, std::move(parsed.value())});
  {
    std::lock_guard<std::mutex> lock(cache_mutex);
    if (cache.size() >= 64U) {
      cache.clear();
    }
    cache.insert_or_assign(key, entry);
  }
  return entry;
}

struct CachedLottieEntry {
  FileStatStamp stamp{};
  std::mutex anim_mutex;
  vector::LottieAnimation anim;
};

std::shared_ptr<CachedLottieEntry> load_cached_lottie_file(const std::filesystem::path& path) {
  const std::optional<FileStatStamp> stamp = stat_file_stamp(path);
  if (!stamp.has_value()) {
    return nullptr;
  }
  const std::string key = path.string();
  static std::mutex cache_mutex;
  static std::unordered_map<std::string, std::shared_ptr<CachedLottieEntry>> cache;
  {
    std::lock_guard<std::mutex> lock(cache_mutex);
    if (const auto it = cache.find(key); it != cache.end() && it->second->stamp == *stamp) {
      return it->second;
    }
  }
  auto loaded = vector::LottieAnimation::load_file(key);
  if (!loaded || !loaded.value().valid()) {
    return nullptr;
  }
  auto entry = std::make_shared<CachedLottieEntry>();
  entry->stamp = *stamp;
  entry->anim = std::move(loaded.value());
  {
    std::lock_guard<std::mutex> lock(cache_mutex);
    if (cache.size() >= 32U) {
      cache.clear();
    }
    cache.insert_or_assign(key, entry);
  }
  return entry;
}

std::string format_svg_color(const core::ColorRGBA& c) {
  const auto to_byte = [](float v) noexcept -> unsigned int {
    return static_cast<unsigned int>(std::lround(std::clamp(v, 0.0F, 1.0F) * 255.0F));
  };
  char buf[64];
  const float a = std::clamp(c.a, 0.0F, 1.0F);
  if (a >= 0.999F) {
    std::snprintf(buf, sizeof(buf), "#%02x%02x%02x", to_byte(c.r), to_byte(c.g), to_byte(c.b));
  } else {
    std::snprintf(buf, sizeof(buf), "rgba(%u,%u,%u,%.4g)", to_byte(c.r), to_byte(c.g),
                  to_byte(c.b), static_cast<double>(a));
  }
  return std::string(buf);
}

vector::SvgNodeOverride to_svg_node_override(const core::EvaluatedVectorNodeStyle& src) {
  vector::SvgNodeOverride out;
  if (src.fill.has_value()) {
    out.fill = format_svg_color(*src.fill);
  }
  if (src.stroke.has_value()) {
    out.stroke = format_svg_color(*src.stroke);
  }
  if (src.stroke_width.has_value()) {
    out.stroke_width = static_cast<float>(std::max(0.0, *src.stroke_width));
  }
  if (src.opacity.has_value()) {
    out.opacity = static_cast<float>(std::clamp(*src.opacity, 0.0, 1.0));
  }
  out.visible = src.visible;
  return out;
}

vector::SvgStyleOverrides to_svg_style_overrides(const core::EvaluatedVectorStyle& src) {
  vector::SvgStyleOverrides out;
  out.trim_start = static_cast<float>(std::clamp(src.trim_start, 0.0, 1.0));
  out.trim_end = static_cast<float>(std::clamp(src.trim_end, 0.0, 1.0));
  out.trim_offset = static_cast<float>(src.trim_offset);
  out.global = to_svg_node_override(src.global);
  for (const auto& [id, node_style] : src.overrides) {
    out.by_id.insert_or_assign(id, to_svg_node_override(node_style));
  }
  return out;
}

std::uint32_t max_generator_texture_dim(OpContext& ctx) noexcept {
  std::uint32_t limit = core::memory_profile() == core::MemoryProfile::desktop ? 8192U : 4096U;
  if (auto* comp = ctx.renderer.compositor_renderer(); comp != nullptr) {
    const hal::RendererCapabilities caps = comp->query_capabilities();
    if (caps.max_texture_width > 0U && caps.max_texture_height > 0U) {
      limit = std::min(limit, std::min(caps.max_texture_width, caps.max_texture_height));
    }
  }
  return std::max<std::uint32_t>(64U, limit);
}

struct GeneratorTargetSize {
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  double tex_scale_factor = 1.0;
};

GeneratorTargetSize compute_generator_target_size(OpContext& ctx, const core::GeneratorOp& op,
                                                  double logical_w, double logical_h,
                                                  bool quantize_scale) noexcept {
  if (logical_w <= 0.0 || logical_h <= 0.0) {
    return GeneratorTargetSize{op.canvas_width, op.canvas_height, 1.0};
  }
  const double requested_scale =
      (std::isfinite(op.raster_scale) && op.raster_scale > 1e-4) ? op.raster_scale : 1.0;

  if (op.sizing_mode != core::LayerSizingMode::native_size) {
    const double canvas_w = static_cast<double>(op.canvas_width);
    const double canvas_h = static_cast<double>(op.canvas_height);
    if (canvas_w <= 0.0 || canvas_h <= 0.0) {
      return GeneratorTargetSize{op.canvas_width, op.canvas_height, 1.0};
    }
    const double fit_scale = std::min(canvas_w / logical_w, canvas_h / logical_h);
    double eff_scale = fit_scale * requested_scale;
    const double max_dim = static_cast<double>(max_generator_texture_dim(ctx));
    const double raw_w = logical_w * eff_scale;
    const double raw_h = logical_h * eff_scale;
    const double max_side = std::max(raw_w, raw_h);
    if (max_side > max_dim && max_side > 0.0) {
      eff_scale *= (max_dim / max_side);
    }
    const auto target_w =
        static_cast<std::uint32_t>(std::max<long>(1L, std::lround(logical_w * eff_scale)));
    const auto target_h =
        static_cast<std::uint32_t>(std::max<long>(1L, std::lround(logical_h * eff_scale)));
    return GeneratorTargetSize{target_w, target_h, 1.0};
  }

  double eff_scale = requested_scale;
  if (quantize_scale) {
    // 静态贴纸按 0.25x 档位向上量化，避免平滑缩放动画抖动 D17 纹理池。
    eff_scale = std::max(0.25, std::ceil(requested_scale * 4.0 - 1e-6) / 4.0);
  }
  const double max_dim = static_cast<double>(max_generator_texture_dim(ctx));
  const double raw_w = logical_w * eff_scale;
  const double raw_h = logical_h * eff_scale;
  const double max_side = std::max(raw_w, raw_h);
  if (max_side > max_dim && max_side > 0.0) {
    eff_scale *= (max_dim / max_side);
  }
  const auto target_w =
      static_cast<std::uint32_t>(std::max<long>(1L, std::lround(logical_w * eff_scale)));
  const auto target_h =
      static_cast<std::uint32_t>(std::max<long>(1L, std::lround(logical_h * eff_scale)));
  const double tex_scale_factor = eff_scale / requested_scale;
  return GeneratorTargetSize{target_w, target_h, tex_scale_factor};
}

core::Task<core::Expected<core::FrameRef>> render_vector_scene(
    OpContext& ctx, const vector::VectorScene& scene, std::uint32_t target_w,
    std::uint32_t target_h, const core::VideoToken& token) {
  if (!scene.valid() || target_w == 0U || target_h == 0U) {
    co_return core::ErrorCode::invalid_argument;
  }
  const hal::ColorInfo working_color = ctx.working_color();
  if (hal::IVectorRenderer* vec = ctx.renderer.vector_renderer(); vec != nullptr) {
    const hal::VectorRenderRequest req{
        .scene = scene.opaque_payload(),
        .source_width = scene.width(),
        .source_height = scene.height(),
        .output = ctx.output_descriptor(target_w, target_h),
        .output_color = working_color,
        .clear_transparent = true,
        .pts = token.timeline_ts,
        .epoch = token.context.epoch,
    };
    auto rendered = co_await vec->render(req, token);
    if (!rendered) {
      co_return rendered.error();
    }
    if (!rendered.value().frame.valid()) {
      co_return core::ErrorCode::render_failed;
    }
    co_return std::move(rendered.value().frame);
  }

  core::FrameBufferPool& pool = ctx.cpu_bgra_pool(target_w, target_h);
  core::BufferHandle handle = pool.acquire();
  auto* storage = hal::texture_storage_cast<CpuTextureStorage>(handle.data());
  if (storage == nullptr) {
    co_return core::ErrorCode::render_failed;
  }
  const bool ok = scene.rasterize_cpu(storage->pixels.data(), target_w, target_h,
                                      static_cast<std::size_t>(target_w) * 4U,
                                      core::PixelFormat::bgra8, hal::AlphaMode::premultiplied,
                                      true);
  if (!ok) {
    co_return core::ErrorCode::render_failed;
  }
  co_return core::FrameRef(std::move(handle));
}

core::NodeOutputs pad_generator_outputs(OpContext& ctx, std::vector<core::FrameRef> ports,
                                        core::PortIndex expected_outputs) {
  const core::PortIndex min_outputs = std::max<core::PortIndex>(1U, expected_outputs);
  if (ports.empty()) {
    return core::NodeOutputs::no_material();
  }
  if (ports.size() < min_outputs) {
    const core::FrameRef transparent = ctx.make_transparent_fallback_frame();
    while (ports.size() < min_outputs) {
      ports.push_back(transparent);
    }
  }
  if (ports.size() == 1U) {
    return core::NodeOutputs::single(std::move(ports[0]));
  }
  return core::NodeOutputs::multi(std::move(ports));
}

core::Task<core::NodeOutputs> eval_svg_generator(OpContext& ctx, const core::GeneratorOp& op,
                                                 const std::filesystem::path& path,
                                                 const core::VideoToken& token) {
  const std::shared_ptr<const CachedSvgFile> cached = load_cached_svg_file(path);
  if (!cached || !cached->default_doc.valid()) {
    co_return core::NodeOutputs::no_material();
  }

  const double intrinsic_w =
      cached->default_doc.intrinsic_width() > 0.0F
          ? static_cast<double>(cached->default_doc.intrinsic_width())
          : static_cast<double>(op.canvas_width);
  const double intrinsic_h =
      cached->default_doc.intrinsic_height() > 0.0F
          ? static_cast<double>(cached->default_doc.intrinsic_height())
          : static_cast<double>(op.canvas_height);
  const bool is_static_style = op.vector_style.is_identity();
  const GeneratorTargetSize sz =
      compute_generator_target_size(ctx, op, intrinsic_w, intrinsic_h, is_static_style);
  if (sz.width == 0U || sz.height == 0U) {
    co_return core::NodeOutputs::no_material();
  }

  ctx.clear_text_content_rect(op.clip_id);
  ctx.set_clip_tex_scale_factor(op.clip_id, sz.tex_scale_factor);

  std::string cache_key;
  if (is_static_style) {
    const hal::ColorInfo working = ctx.working_color();
    char buf[160];
    std::snprintf(buf, sizeof(buf), ":%llu:%lld:%ux%u:%u:%u",
                  static_cast<unsigned long long>(cached->stamp.size),
                  static_cast<long long>(cached->stamp.mtime_ns), sz.width, sz.height,
                  static_cast<unsigned int>(ctx.working_format()),
                  static_cast<unsigned int>(working.primaries));
    cache_key = "svg:" + path.string() + buf;
    if (auto hit = ctx.find_cached_vector_texture(cache_key); hit.has_value() && hit->valid()) {
      std::vector<core::FrameRef> ports;
      ports.push_back(std::move(*hit));
      co_return pad_generator_outputs(ctx, std::move(ports), op.output_count);
    }
  }

  vector::SvgDocument doc = cached->default_doc;
  if (!is_static_style) {
    const vector::SvgStyleOverrides overrides = to_svg_style_overrides(op.vector_style);
    auto styled = vector::SvgDocument::parse(
        cached->raw_xml, vector::SvgParseOptions{.resource_dir = cached->resource_dir,
                                                 .inline_css_styles = true,
                                                 .style_overrides = &overrides});
    if (!styled || !styled.value().valid()) {
      co_return core::NodeOutputs::no_material();
    }
    doc = std::move(styled.value());
  }

  const vector::VectorScene scene = vector::VectorScene::from_svg(doc);
  auto rendered = co_await render_vector_scene(ctx, scene, sz.width, sz.height, token);
  if (!rendered) {
    if (rendered.error() == core::ErrorCode::cancelled || token.cancelled()) {
      co_return core::NodeOutputs::cancelled();
    }
    co_return core::NodeOutputs::no_material();
  }

  core::FrameRef frame = std::move(rendered.value());
  if (is_static_style && !cache_key.empty()) {
    const std::size_t bpp = (ctx.working_format() == hal::PixelFormat::rgba16f) ? 8U : 4U;
    const std::size_t approx_bytes =
        static_cast<std::size_t>(sz.width) * static_cast<std::size_t>(sz.height) * bpp;
    ctx.put_cached_vector_texture(std::move(cache_key), frame, approx_bytes);
  }

  std::vector<core::FrameRef> ports;
  ports.push_back(std::move(frame));
  co_return pad_generator_outputs(ctx, std::move(ports), op.output_count);
}

core::Task<core::NodeOutputs> eval_lottie_generator(OpContext& ctx, const core::GeneratorOp& op,
                                                    const std::filesystem::path& path,
                                                    const core::VideoToken& token) {
  const std::shared_ptr<CachedLottieEntry> entry = load_cached_lottie_file(path);
  if (!entry) {
    co_return core::NodeOutputs::no_material();
  }

  double intrinsic_w = 0.0;
  double intrinsic_h = 0.0;
  double fps = 30.0;
  double duration_sec = 0.0;
  double total_frames = 0.0;
  {
    std::lock_guard<std::mutex> lock(entry->anim_mutex);
    if (!entry->anim.valid()) {
      co_return core::NodeOutputs::no_material();
    }
    intrinsic_w = entry->anim.width();
    intrinsic_h = entry->anim.height();
    fps = entry->anim.fps() > 0.0 ? entry->anim.fps() : 30.0;
    duration_sec = entry->anim.duration_sec();
    total_frames = static_cast<double>(entry->anim.total_frames());
  }

  double local_sec = static_cast<double>(op.local_ts.count()) / 1'000'000'000.0;
  if (duration_sec > 0.0) {
    if (op.overflow_policy == core::EdgeOverflowPolicy::loop) {
      local_sec = std::fmod(local_sec, duration_sec);
      if (local_sec < 0.0) {
        local_sec += duration_sec;
      }
    } else if (op.overflow_policy == core::EdgeOverflowPolicy::freeze_edge) {
      local_sec = std::clamp(local_sec, 0.0, std::max(0.0, duration_sec - 1e-6));
    } else if (local_sec < 0.0 || local_sec >= duration_sec) {
      co_return core::NodeOutputs::no_material();
    }
  }
  const double max_frame = std::max(0.0, total_frames - 1e-3);
  const double frame_index = std::clamp(local_sec * fps, 0.0, max_frame);

  const GeneratorTargetSize sz =
      compute_generator_target_size(ctx, op, intrinsic_w, intrinsic_h, /*quantize_scale=*/false);
  if (sz.width == 0U || sz.height == 0U) {
    co_return core::NodeOutputs::no_material();
  }

  ctx.clear_text_content_rect(op.clip_id);
  ctx.set_clip_tex_scale_factor(op.clip_id, sz.tex_scale_factor);

  vector::VectorScene scene;
  {
    std::lock_guard<std::mutex> lock(entry->anim_mutex);
    scene = entry->anim.record_frame_scene(frame_index);
  }
  auto rendered = co_await render_vector_scene(ctx, scene, sz.width, sz.height, token);
  if (!rendered) {
    if (rendered.error() == core::ErrorCode::cancelled || token.cancelled()) {
      co_return core::NodeOutputs::cancelled();
    }
    co_return core::NodeOutputs::no_material();
  }

  std::vector<core::FrameRef> ports;
  ports.push_back(std::move(rendered.value()));
  co_return pad_generator_outputs(ctx, std::move(ports), op.output_count);
}

core::Task<core::NodeOutputs> eval_package_generator(
    OpContext& ctx, const core::GeneratorOp& op,
    const std::shared_ptr<const effect::EffectPackage>& pkg, const core::VideoToken& token) {
  std::uint32_t out_w = op.canvas_width;
  std::uint32_t out_h = op.canvas_height;
  double tex_scale_factor = 1.0;

  if (pkg->manifest.view_box.has_value() && pkg->manifest.view_box->valid()) {
    const double base_w = static_cast<double>(pkg->manifest.view_box->width);
    const double base_h = static_cast<double>(pkg->manifest.view_box->height);
    const effect::BoundsPadding& pad = pkg->manifest.bounds_padding;
    const double padded_w = base_w + pad.left + pad.right;
    const double padded_h = base_h + pad.top + pad.bottom;

    const GeneratorTargetSize sz =
        compute_generator_target_size(ctx, op, padded_w, padded_h, /*quantize_scale=*/false);
    out_w = sz.width;
    out_h = sz.height;
    tex_scale_factor = sz.tex_scale_factor;

    if (!pad.is_zero() && padded_w > 0.0 && padded_h > 0.0) {
      core::LayerCrop content_rect;
      content_rect.left = std::clamp(pad.left / padded_w, 0.0, 0.99);
      content_rect.top = std::clamp(pad.top / padded_h, 0.0, 0.99);
      content_rect.right = std::clamp(pad.right / padded_w, 0.0, 0.99);
      content_rect.bottom = std::clamp(pad.bottom / padded_h, 0.0, 0.99);
      if (!content_rect.empty_area()) {
        ctx.set_text_content_rect(op.clip_id, content_rect);
      } else {
        ctx.clear_text_content_rect(op.clip_id);
      }
    } else {
      ctx.clear_text_content_rect(op.clip_id);
    }
  } else {
    ctx.clear_text_content_rect(op.clip_id);
  }
  ctx.set_clip_tex_scale_factor(op.clip_id, tex_scale_factor);

  if (out_w == 0U || out_h == 0U) {
    co_return core::NodeOutputs::no_material();
  }

  const YafxExecRequest exec_req{
      .package_asset_id = op.asset_id,
      .output_width = out_w,
      .output_height = out_h,
      .progress = op.progress,
      .duration_sec = op.duration_sec,
      .evaluated_args = op.evaluated_args,
      .input_a = {},
      .input_b = {},
      .log_tag = "generator",
      .fallback_desc = "no-material",
  };
  auto rendered = co_await execute_yafx_package_multi(ctx, exec_req, token);
  if (!rendered) {
    if (rendered.error() == core::ErrorCode::cancelled || token.cancelled()) {
      co_return core::NodeOutputs::cancelled();
    }
    co_return core::NodeOutputs::no_material();
  }
  co_return pad_generator_outputs(ctx, std::move(rendered.value()), op.output_count);
}

}  // namespace

core::Task<core::NodeOutputs> eval_generator(OpContext& ctx, const core::GeneratorOp& op,
                                             std::span<const core::EvaluatedInput>,
                                             const core::VideoToken& token) {
  if (token.cancelled()) {
    co_return core::NodeOutputs::cancelled();
  }
  if (op.asset_id == 0U) {
    co_return core::NodeOutputs::no_material();
  }

  // 1. 若 asset_id 指向 .svg / .lot 裸矢量文件，直接走原生 SkSVGDOM / Skottie GPU 矢量路径。
  if (const std::optional<std::string> path_str = ctx.asset_path(op.asset_id);
      path_str.has_value() && !path_str->empty()) {
    const std::filesystem::path fs_path(*path_str);
    std::error_code ec;
    if (std::filesystem::is_regular_file(fs_path, ec) && !ec) {
      const std::string ext = lowercase_extension(fs_path);
      if (is_svg_extension(ext)) {
        co_return co_await eval_svg_generator(ctx, op, fs_path, token);
      }
      if (is_lottie_extension(ext)) {
        co_return co_await eval_lottie_generator(ctx, op, fs_path, token);
      }
    }
  }

  // 2. 否则按 .yafx 归档或裸特效目录（EffectKind::generator）求值执行。
  if (const std::shared_ptr<const effect::EffectPackage> pkg =
          ctx.resolve_effect_package(op.asset_id)) {
    co_return co_await eval_package_generator(ctx, op, pkg, token);
  }

  co_return core::NodeOutputs::no_material();
}

}  // namespace yacut::editor
