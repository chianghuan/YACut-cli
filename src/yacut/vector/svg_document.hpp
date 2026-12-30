// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Pimpl 封装的 SVG 矢量文档（底层基于 SkSVGDOM + svg_style_inliner，零 Skia 头文件暴露）。

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>

#include "yacut/core/error.hpp"
#include "yacut/export.hpp"
#include "yacut/vector/svg_style_inliner.hpp"

namespace yacut::vector {

struct SvgParseOptions {
  // 资源根目录（用于解析相对外部引用；为空时禁用外部文件加载）。
  std::string_view resource_dir{};
  // 是否在喂给底层 DOM 前执行 <style> CSS 属性内联预展开（默认开启）。
  bool inline_css_styles = true;
  // 可选声明式全局 / #id 属性与 Trim Paths 覆写（非空且非恒等时自动执行 apply_svg_style_overrides）。
  const SvgStyleOverrides* style_overrides = nullptr;
};

class YACUT_API SvgDocument {
 public:
  SvgDocument() = default;
  ~SvgDocument() = default;

  SvgDocument(const SvgDocument&) = default;
  SvgDocument& operator=(const SvgDocument&) = default;
  SvgDocument(SvgDocument&&) noexcept = default;
  SvgDocument& operator=(SvgDocument&&) noexcept = default;

  static core::Expected<SvgDocument> parse(std::string_view svg_xml,
                                           const SvgParseOptions& options = {});
  static core::Expected<SvgDocument> load_file(std::string_view path,
                                               const SvgParseOptions& options = {});

  bool valid() const noexcept;
  float intrinsic_width() const noexcept;
  float intrinsic_height() const noexcept;

  // CPU 软光栅输出直通 Alpha（AlphaMode::straight, TransferFunction::srgb）的紧密或自定义步长 BGRA8。
  bool rasterize_bgra8_straight(std::uint8_t* dst, std::uint32_t dst_width,
                                std::uint32_t dst_height, std::size_t dst_stride) const;

  struct Impl;
  const std::shared_ptr<const Impl>& impl() const noexcept { return impl_; }

 private:
  explicit SvgDocument(std::shared_ptr<const Impl> impl) noexcept;
  std::shared_ptr<const Impl> impl_;
};

}  // namespace yacut::vector
