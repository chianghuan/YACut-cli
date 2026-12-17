// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/pipeline/lottie_decoder.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

#include <thorvg.h>

#include "yacut/core/runtime/buffer_pool.hpp"

namespace yacut::pipeline {
namespace {

constexpr std::uintmax_t kMaxLottieFileBytes = 32ULL * 1024ULL * 1024ULL;
constexpr std::uint32_t kDefaultMaxDimension = 4096U;
constexpr std::size_t kLottieFramePoolSize = 8U;

// 进程级单次初始化 ThorVG 引擎（使用 0 后台工作线程，渲染在调用方 decode 执行器同步执行）。
void ensure_thorvg_initialized() noexcept {
  struct Guard {
    Guard() { static_cast<void>(tvg::Initializer::init(0)); }
    ~Guard() { static_cast<void>(tvg::Initializer::term()); }
  };
  static const Guard kGuard;
  (void)kGuard;
}

std::string lower_extension(std::string_view path) {
  const std::filesystem::path p(path);
  std::string ext = p.extension().string();
  for (char& ch : ext) {
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  }
  return ext;
}

bool has_lottie_extension(std::string_view path) {
  const std::string ext = lower_extension(path);
  return ext == ".json" || ext == ".lot";
}

// 快速预检文件字节：必须为 JSON 对象且包含 Lottie 特征字段（"layers" 与 "ip"/"op"/"fr"），
// 避免将普通项目草稿 JSON（如 timeline/tracks）误判为 Lottie 动画。
bool read_lottie_json_bytes(std::string_view path, std::string& out_bytes,
                            std::uint64_t& out_file_size) {
  if (!has_lottie_extension(path)) {
    return false;
  }
  std::error_code ec;
  const std::filesystem::path fs_path(path);
  if (!std::filesystem::is_regular_file(fs_path, ec) || ec) {
    return false;
  }
  const std::uintmax_t sz = std::filesystem::file_size(fs_path, ec);
  if (ec || sz < 16U || sz > kMaxLottieFileBytes) {
    return false;
  }
  std::ifstream in(fs_path, std::ios::binary);
  if (!in.is_open()) {
    return false;
  }
  std::string bytes(static_cast<std::size_t>(sz), '\0');
  in.read(bytes.data(), static_cast<std::streamsize>(sz));
  if (!in) {
    return false;
  }

  // 跳过 UTF-8 BOM 与前导空白
  std::size_t pos = 0;
  if (bytes.size() >= 3U && static_cast<unsigned char>(bytes[0]) == 0xEFU &&
      static_cast<unsigned char>(bytes[1]) == 0xBBU &&
      static_cast<unsigned char>(bytes[2]) == 0xBFU) {
    pos = 3U;
  }
  while (pos < bytes.size() && std::isspace(static_cast<unsigned char>(bytes[pos])) != 0) {
    ++pos;
  }
  if (pos >= bytes.size() || bytes[pos] != '{') {
    return false;
  }
  // Lottie 规范必备顶层字段：layers + fr + ip + op
  if (bytes.find("\"layers\"") == std::string::npos ||
      bytes.find("\"fr\"") == std::string::npos ||
      bytes.find("\"ip\"") == std::string::npos ||
      bytes.find("\"op\"") == std::string::npos) {
    return false;
  }
  out_bytes = std::move(bytes);
  out_file_size = static_cast<std::uint64_t>(sz);
  return true;
}

void compute_target_size(float raw_w, float raw_h, std::uint32_t max_w, std::uint32_t max_h,
                         std::uint32_t& out_w, std::uint32_t& out_h) noexcept {
  double w = (raw_w > 0.0F) ? static_cast<double>(raw_w) : 512.0;
  double h = (raw_h > 0.0F) ? static_cast<double>(raw_h) : 512.0;
  double scale = 1.0;
  if (max_w > 0U && w > static_cast<double>(max_w)) {
    scale = std::min(scale, static_cast<double>(max_w) / w);
  }
  if (max_h > 0U && h > static_cast<double>(max_h)) {
    scale = std::min(scale, static_cast<double>(max_h) / h);
  }
  out_w = static_cast<std::uint32_t>(std::max<long long>(1, std::llround(w * scale)));
  out_h = static_cast<std::uint32_t>(std::max<long long>(1, std::llround(h * scale)));
}

struct SwCanvasDeleter {
  void operator()(tvg::SwCanvas* canvas) const noexcept {
    if (canvas != nullptr) {
      static_cast<void>(canvas->sync());
      delete canvas;
    }
  }
};
using SwCanvasPtr = std::unique_ptr<tvg::SwCanvas, SwCanvasDeleter>;

}  // namespace

std::optional<LottieProbeInfo> probe_lottie_file(std::string_view path) {
  std::string bytes;
  std::uint64_t file_size = 0;
  if (!read_lottie_json_bytes(path, bytes, file_size)) {
    return std::nullopt;
  }
  ensure_thorvg_initialized();

  std::unique_ptr<tvg::Animation> anim(tvg::Animation::gen());
  if (!anim || anim->picture() == nullptr) {
    return std::nullopt;
  }
  const std::string rpath = std::filesystem::path(path).parent_path().string();
  const tvg::Result loaded = anim->picture()->load(
      bytes.data(), static_cast<std::uint32_t>(bytes.size()), "lottie",
      rpath.empty() ? nullptr : rpath.c_str(), true);
  if (loaded != tvg::Result::Success) {
    return std::nullopt;
  }

  float raw_w = 0.0F;
  float raw_h = 0.0F;
  static_cast<void>(anim->picture()->size(&raw_w, &raw_h));
  const float total_frames = anim->totalFrame();
  const float dur_sec = anim->duration();
  if (raw_w <= 0.0F || raw_h <= 0.0F || total_frames <= 0.0F || dur_sec <= 0.0F) {
    return std::nullopt;
  }

  LottieProbeInfo info;
  compute_target_size(raw_w, raw_h, kDefaultMaxDimension, kDefaultMaxDimension, info.width,
                      info.height);
  info.total_frames = total_frames;
  info.duration = std::chrono::nanoseconds(
      std::max<std::int64_t>(1, static_cast<std::int64_t>(std::llround(dur_sec * 1e9))));
  info.fps = static_cast<double>(total_frames) / static_cast<double>(dur_sec);
  info.file_size_bytes = file_size;
  return info;
}

struct LottieAnimationDecoder::Impl {
  std::mutex mutex;
  bool opened = false;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  double fps = 30.0;
  float total_frames = 0.0F;
  float duration_sec = 0.0F;
  std::chrono::nanoseconds duration{0};
  // 声明顺序保证析构时先销毁 canvas（其引用 animation->picture()），再销毁 animation。
  std::unique_ptr<tvg::Animation> animation;
  SwCanvasPtr canvas;
  std::unique_ptr<core::FrameBufferPool> pool;

  ~Impl() { close_locked(); }

  void close_locked() noexcept {
    canvas.reset();
    animation.reset();
    pool.reset();
    opened = false;
    width = 0;
    height = 0;
    fps = 30.0;
    total_frames = 0.0F;
    duration_sec = 0.0F;
    duration = std::chrono::nanoseconds::zero();
  }
};

LottieAnimationDecoder::LottieAnimationDecoder() : impl_(std::make_unique<Impl>()) {}
LottieAnimationDecoder::~LottieAnimationDecoder() = default;

core::Status LottieAnimationDecoder::open(std::string_view path, std::uint32_t max_dimension) {
  std::string bytes;
  std::uint64_t file_size = 0;
  if (!read_lottie_json_bytes(path, bytes, file_size)) {
    return core::ErrorCode::unsupported_format;
  }
  ensure_thorvg_initialized();

  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->close_locked();

  std::unique_ptr<tvg::Animation> anim(tvg::Animation::gen());
  if (!anim || anim->picture() == nullptr) {
    return core::ErrorCode::decode_failed;
  }
  const std::string rpath = std::filesystem::path(path).parent_path().string();
  const tvg::Result loaded = anim->picture()->load(
      bytes.data(), static_cast<std::uint32_t>(bytes.size()), "lottie",
      rpath.empty() ? nullptr : rpath.c_str(), true);
  if (loaded != tvg::Result::Success) {
    return core::ErrorCode::unsupported_format;
  }

  float raw_w = 0.0F;
  float raw_h = 0.0F;
  static_cast<void>(anim->picture()->size(&raw_w, &raw_h));
  const float total_frames = anim->totalFrame();
  const float dur_sec = anim->duration();
  if (raw_w <= 0.0F || raw_h <= 0.0F || total_frames <= 0.0F || dur_sec <= 0.0F) {
    return core::ErrorCode::unsupported_format;
  }

  std::uint32_t dst_w = 0;
  std::uint32_t dst_h = 0;
  const std::uint32_t limit = max_dimension > 0U ? max_dimension : kDefaultMaxDimension;
  compute_target_size(raw_w, raw_h, limit, limit, dst_w, dst_h);
  static_cast<void>(anim->picture()->size(static_cast<float>(dst_w), static_cast<float>(dst_h)));

  SwCanvasPtr canvas(tvg::SwCanvas::gen());
  if (!canvas) {
    return core::ErrorCode::decode_failed;
  }
  if (canvas->add(anim->picture()) != tvg::Result::Success) {
    return core::ErrorCode::decode_failed;
  }

  const std::size_t frame_bytes = static_cast<std::size_t>(dst_w) * dst_h * 4U;
  impl_->animation = std::move(anim);
  impl_->canvas = std::move(canvas);
  impl_->width = dst_w;
  impl_->height = dst_h;
  impl_->total_frames = total_frames;
  impl_->duration_sec = dur_sec;
  impl_->duration = std::chrono::nanoseconds(
      std::max<std::int64_t>(1, static_cast<std::int64_t>(std::llround(dur_sec * 1e9))));
  impl_->fps = static_cast<double>(total_frames) / static_cast<double>(dur_sec);
  impl_->pool = std::make_unique<core::FrameBufferPool>(core::byte_buffer_traits(frame_bytes),
                                                        kLottieFramePoolSize);
  impl_->opened = true;
  return {};
}

void LottieAnimationDecoder::close() noexcept {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->close_locked();
}

bool LottieAnimationDecoder::opened() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->opened;
}

std::uint32_t LottieAnimationDecoder::width() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->width;
}

std::uint32_t LottieAnimationDecoder::height() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->height;
}

double LottieAnimationDecoder::fps() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->fps;
}

float LottieAnimationDecoder::total_frames() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->total_frames;
}

std::chrono::nanoseconds LottieAnimationDecoder::duration() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->duration;
}

core::Expected<core::FrameRef> LottieAnimationDecoder::render_at(
    std::chrono::nanoseconds source_ts) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  if (!impl_->opened || impl_->animation == nullptr || impl_->canvas == nullptr || !impl_->pool) {
    return core::ErrorCode::not_ready;
  }

  const double sec = std::max(0.0, static_cast<double>(source_ts.count()) * 1e-9);
  const float max_frame = std::max(0.0F, impl_->total_frames - 1e-3F);
  const float frame_no = std::clamp(
      static_cast<float>(sec * impl_->fps), 0.0F, max_frame);

  // 注意：frame() 与当前帧差值 < 0.001 时返回 InsufficientCondition，属正常无变更。
  const tvg::Result fr_res = impl_->animation->frame(frame_no);
  if (fr_res != tvg::Result::Success && fr_res != tvg::Result::InsufficientCondition) {
    return core::ErrorCode::decode_failed;
  }

  core::BufferHandle handle = impl_->pool->acquire();
  if (!handle.valid()) {
    return core::ErrorCode::decode_failed;
  }
  auto* pixels = static_cast<std::uint32_t*>(handle.data());
  // 小端 ARGB8888S 内存字节序为 [B, G, R, A] + Straight Alpha，零字节重排直出 BGRA8。
  if (impl_->canvas->target(pixels, impl_->width, impl_->width, impl_->height,
                            tvg::ColorSpace::ARGB8888S) != tvg::Result::Success) {
    return core::ErrorCode::decode_failed;
  }
  const tvg::Result upd = impl_->canvas->update();
  if (upd != tvg::Result::Success && upd != tvg::Result::InsufficientCondition) {
    return core::ErrorCode::decode_failed;
  }
  if (impl_->canvas->draw(/*clear=*/true) != tvg::Result::Success ||
      impl_->canvas->sync() != tvg::Result::Success) {
    return core::ErrorCode::decode_failed;
  }
  return core::FrameRef(std::move(handle));
}

core::Expected<hal::DecodedImage> LottieImageDecoder::decode_file(
    std::string_view path, const hal::ImageDecodeOptions& options) {
  const std::uint32_t max_dim =
      (options.max_width > 0U && options.max_height > 0U)
          ? std::max(options.max_width, options.max_height)
          : (options.max_width > 0U ? options.max_width
                                    : (options.max_height > 0U ? options.max_height
                                                               : kDefaultMaxDimension));
  LottieAnimationDecoder dec;
  if (const core::Status st = dec.open(path, max_dim); !st.ok()) {
    return st.error();
  }
  auto frame = dec.render_at(std::chrono::nanoseconds::zero());
  if (!frame) {
    return frame.error();
  }
  hal::DecodedImage out;
  out.frame = std::move(frame.value());
  out.width = dec.width();
  out.height = dec.height();
  out.stride = dec.width() * 4U;
  out.format = hal::PixelFormat::bgra8;
  out.color = hal::ColorInfo{hal::ColorPrimaries::bt709, hal::TransferFunction::srgb,
                             hal::MatrixCoefficients::identity, hal::ColorRange::full,
                             hal::BitDepth::bit8, hal::AlphaMode::straight};
  return out;
}

}  // namespace yacut::pipeline
