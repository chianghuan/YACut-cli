// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// RenderPlan 算子执行上下文与共享帧类型。
//
// 每个 RenderOp 都实现为独立算子函数：
//   eval_xxx(OpContext&, const XxxOp&, std::span<const EvaluatedInput>, const VideoToken&)
// 算子只依赖 OpContext 暴露的服务（解码会话 / 缓冲池 / 渲染器 / 素材表），
// 不感知 RenderNodeEvaluator::Impl 的其它成员，因此新增 op 只需新增一个 .cpp。

#include <array>
#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "yacut/core/cube_lut.hpp"
#include "yacut/core/runtime/bounded_lru_cache.hpp"
#include "yacut/core/runtime/buffer_pool.hpp"
#include "yacut/core/runtime/render_plan_executor.hpp"
#include "yacut/core/runtime/render_plan.hpp"
#include "yacut/editor/editor_content.hpp"
#include "yacut/editor/editor_runtime.hpp"
#include "yacut/editor/effect_gpu_cache.hpp"
#include "yacut/editor/subtitle_overlay_renderer.hpp"
#include "yacut/effect/effect_evaluator.hpp"
#include "yacut/effect/effect_package.hpp"
#include "yacut/hal/image_decoder.hpp"
#include "yacut/hal/renderer.hpp"
#include "yacut/pipeline/clip_session_manager.hpp"
#include "yacut/core/simd/pixel_kernels.hpp"
#include "yacut/pipeline/video_frame.hpp"

namespace yacut::editor {

struct SourceProbeCache;

// 8-bit 工作色彩空间：BT.709 / SDR / full range / 8bit / Premultiplied Alpha。
inline constexpr hal::ColorInfo kWorkingColor{hal::ColorPrimaries::bt709,
                                              hal::TransferFunction::sdr,
                                              hal::MatrixCoefficients::identity,
                                              hal::ColorRange::full, hal::BitDepth::bit8,
                                              hal::AlphaMode::premultiplied};

// 16-bit 浮点线性工作色彩空间：BT.709 / Linear / full range / float16 / Premultiplied Alpha。
inline constexpr hal::ColorInfo kWorkingColorLinearF16{
    hal::ColorPrimaries::bt709, hal::TransferFunction::linear, hal::MatrixCoefficients::identity,
    hal::ColorRange::full, hal::BitDepth::float16, hal::AlphaMode::premultiplied};

// 每帧动态携带的解码元数据包裹：消除下游归一化/合成对建图期固定分辨率与格式的耦合。
struct DynamicDecodedPacket {
  core::FrameRef raw_frame;
  hal::TextureKind kind = hal::TextureKind::cpu_buffer;
  hal::PixelFormat layout = hal::PixelFormat::yuv420p;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  hal::ColorInfo color{};
  std::optional<hal::HdrStaticMetadata> hdr_metadata;
  int rotation_cw = 0;
  bool flip_horizontal = false;
  double sar_scale_x = 1.0;
  double sar_scale_y = 1.0;
};

// CPU 侧 BGRA8 纹理载荷：公有继承 hal::GpuTexture，像素存储与视图同生命周期且无强转 UB。
struct CpuTextureStorage : hal::GpuTexture {
  std::vector<std::uint8_t> pixels;
};

core::BufferTraits dynamic_packet_traits();
core::BufferTraits cpu_texture_traits(std::uint32_t width, std::uint32_t height);

// 计算应用 SAR 缩放与顺时针旋转后的目标显示宽高，及是否需要几何变换。
struct NormalizedDimensions {
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  bool needs_transform = false;
};

NormalizedDimensions compute_normalized_dimensions(const DynamicDecodedPacket& pkt) noexcept;

// 将 CPU 载荷的解码帧（YUV420P / NV12 / YUV422P / YUV444P / BGRA8 / RGBA8）
// 转为紧密 BGRA8 并执行色彩空间与 Premultiplied Alpha 归一化（不含 SAR / 旋转）。
// 调用方保证 dst_bgra 至少可写 pkt.width * pkt.height * 4 字节。
core::Status convert_cpu_packet_to_bgra(
    const DynamicDecodedPacket& pkt, const hal::ColorInfo& target_color, std::uint8_t* dst_bgra,
    const hal::ColorInfo* src_color_override = nullptr,
    const core::BakedColorLut3D* active_lut = nullptr) noexcept;

// SAR 缩放 + 水平翻转 + 顺时针旋转，使用 Premultiplied 双线性采样输出到目标 BGRA8 缓冲。
void transform_bgra_cpu(const std::uint8_t* src, std::uint32_t src_w, std::uint32_t src_h,
                        double scale_x, double scale_y, bool flip_h, int rotation_cw,
                        std::uint8_t* dst, std::uint32_t dst_w, std::uint32_t dst_h) noexcept;

// 一步式 CPU 色彩 + SAR + 朝向归一化（供 MediaGrabber 等轻量路径复用，与 ColorNormalizeOp 保持 SSOT）。
core::Status normalize_cpu_packet_to_bgra(const DynamicDecodedPacket& pkt,
                                          const hal::ColorInfo& target_color,
                                          std::vector<std::uint8_t>& dst_bgra,
                                          std::uint32_t& out_width, std::uint32_t& out_height,
                                          std::vector<std::uint8_t>* scratch = nullptr);
std::array<float, 16> transform_matrix(const core::LayerTransform& transform) noexcept;
// 先将源纹理按 aspect_fit（等比完整容纳并居中）适配到画布尺寸，再叠加图层用户变换。
std::array<float, 16> fit_transform_matrix(const core::LayerTransform& transform,
                                           std::uint32_t src_width, std::uint32_t src_height,
                                           std::uint32_t canvas_width,
                                           std::uint32_t canvas_height) noexcept;

// 算子共享辅助：帧步长、欧几里得取模与越界采样时刻归一化（供 ClipDecodeOp 与 RenderNodeEvaluator 共用）。
std::chrono::nanoseconds nominal_frame_step(const core::RationalFps& fps) noexcept;
std::chrono::nanoseconds wrap_euclidean_ns(std::chrono::nanoseconds ts,
                                           std::chrono::nanoseconds period) noexcept;
std::chrono::nanoseconds normalize_overflow_source_ts(
    std::chrono::nanoseconds source_ts, core::EdgeOverflowPolicy policy,
    std::chrono::nanoseconds media_dur, const core::RationalFps& fps) noexcept;

// 算子共享上下文：所有 op 实现的服务入口，内部持有解码会话表、缓冲池与渲染器配置状态。
class OpContext {
 public:
  OpContext(EditorRuntime& runtime, hal::IRenderer& renderer,
            const pipeline::ClipSessionManagerConfig& session_config);
  ~OpContext();

  OpContext(const OpContext&) = delete;
  OpContext& operator=(const OpContext&) = delete;

  // 按 ClipId 隔离的串行执行器：解码与 IO 各自独立，避免跨片段互相阻塞。
  core::SerialExecutor& clip_decode_exec(core::ClipId clip_id);
  core::SerialExecutor& clip_io_exec(core::ClipId clip_id);

  // GPU 算子走渲染上下文执行器，纯 CPU 路径退回通用渲染执行器。
  core::Executor& gpu_or_render_exec() noexcept;

  // 按输出分辨率分桶的 CPU BGRA8 缓冲池。
  core::FrameBufferPool& cpu_bgra_pool(std::uint32_t width, std::uint32_t height);

  // 当前工作空间像素格式与色彩空间（GPU 支持且开启 float16 时返回 rgba16f 线性，否则 bgra8 SDR）。
  hal::PixelFormat working_format() const noexcept;
  hal::ColorInfo working_color() const noexcept;

  // 当前后端的输出描述：纹理形态随 GPU/CPU 切换，格式随 working_format() 切换。
  // 合成类算子用它填充 RenderRequest.output，避免依赖会话级单槽配置。
  hal::TextureDescriptor output_descriptor(std::uint32_t width, std::uint32_t height) noexcept;

  pipeline::ClipSessionManager& sessions() noexcept { return *session_manager_; }
  SourceProbeCache* probe_cache() noexcept { return probe_cache_.get(); }

  // 解析 AssetId 对应的素材文件路径（未登记返回 std::nullopt）。
  std::optional<std::string> asset_path(core::AssetId asset_id);

  // AssetId → .yafx 特效包引用绑定（直接复用 EffectPackageAssetBinding，零重复结构体）。
  void bind_effect_package(core::AssetId asset_id, std::string package_ref,
                           bool is_logical_id = false);
  void set_effect_package_bindings(EffectPackageBindingTable bindings);
  void unbind_effect_package(core::AssetId asset_id);
  void clear_effect_package_bindings();

  // 按 AssetId 解析不可变 EffectPackage 快照：
  // 1. 优先查显式绑定（is_logical_id 为真时仅查 effect_packages->find_by_id，否则先 find_by_id 再 load_from_path）；
  // 2. 未显式绑定时回退查 assets[asset_id].path（兼容 L3 assets{} 声明的 .yafx 路径）。
  // 未找到或加载失败返回 nullptr。
  std::shared_ptr<const effect::EffectPackage> resolve_effect_package(core::AssetId asset_id);

  // 素材级 IDT .cube 3D LUT 表、纯元数据色彩覆盖与按 (asset_id, working_primaries) 烘焙缓存。
  void set_asset_idts(AssetIdtTable idts);
  std::shared_ptr<const core::BakedColorLut3D> resolve_asset_idt_lut(
      core::AssetId asset_id, core::ColorPrimaries working_primaries);
  hal::ColorInfo resolve_asset_source_color(core::AssetId asset_id,
                                            const hal::ColorInfo& decoded_color) const noexcept;

  // 解析并缓存 Look .cube 3D LUT（按 (lut_path, lut_space, working_primaries) 键缓存）。
  std::shared_ptr<const core::BakedColorLut3D> resolve_look_lut(
      core::AssetId lut_asset_id, core::LookLutSpace lut_space,
      core::ColorPrimaries working_primaries);

  // 静态图片有界 LRU 缓存（按条目数与近似字节数双上限淘汰，避免多图草稿内存无限膨胀）。
  static constexpr std::size_t kDefaultImageCacheMaxEntries = 32;
  static constexpr std::size_t kDefaultImageCacheMaxBytes = 128ULL * 1024ULL * 1024ULL;
  std::optional<core::FrameRef> find_cached_image(core::AssetId asset_id);
  void put_cached_image(core::AssetId asset_id, core::FrameRef frame, std::size_t approx_bytes);
  void clear_image_cache() noexcept;
  void set_image_cache_budget(std::size_t max_entries, std::size_t max_bytes) noexcept;
  std::size_t image_cache_size() const noexcept;
  std::size_t image_cache_bytes() const noexcept;

  // .yafx 特效包 GPU 管线与包内静态纹理缓存（由 OpContext 持有，shutdown 时早于渲染器清空）。
  EffectGpuCache& effect_gpu_cache() noexcept { return effect_gpu_cache_; }
  const EffectGpuCache& effect_gpu_cache() const noexcept { return effect_gpu_cache_; }

  // 文本排版/单字形/整句光栅化隔离缓存（按 OpContext 实例隔离，零跨会话锁竞争）。
  TextLayoutCache& text_layout_cache() noexcept { return text_layout_cache_; }
  text::GlyphBitmapCache& glyph_bitmap_cache() noexcept { return glyph_bitmap_cache_; }
  text::TextRasterCache& text_raster_cache() noexcept { return text_raster_cache_; }
  text::FontRegistrySnapshot font_snapshot() const;

  // 记录/查询文本/生成器片段最近一次光栅化的紧凑内容区 content_rect 与过采样修正因子（供 CompositorOp / MaskApplyOp 锚点与尺寸补偿）。
  void set_text_content_rect(core::ClipId clip_id, const core::LayerCrop& content_rect);
  std::optional<core::LayerCrop> find_text_content_rect(core::ClipId clip_id) const;
  void clear_text_content_rect(core::ClipId clip_id);
  void set_clip_tex_scale_factor(core::ClipId clip_id, double factor);
  double find_clip_tex_scale_factor(core::ClipId clip_id) const noexcept;

  // 静态矢量贴纸有界 GPU/CPU 纹理 LRU 缓存（按条目数与近似字节数双上限淘汰）。
  static constexpr std::size_t kDefaultVectorCacheMaxEntries = 32;
  static constexpr std::size_t kDefaultVectorCacheMaxBytes = 128ULL * 1024ULL * 1024ULL;
  std::optional<core::FrameRef> find_cached_vector_texture(const std::string& key);
  void put_cached_vector_texture(std::string key, core::FrameRef frame, std::size_t approx_bytes);
  void clear_vector_texture_cache() noexcept;
  std::size_t vector_texture_cache_size() const noexcept;

  // 将当前最新工程字体快照按需同步至 LuaEffectParamEvaluator（仅在 generation 变化时刷新，保护 Lua 文本 LRU）。
  void sync_evaluator_fonts();

  // 生成 1x1 全透明兜底帧（供多输出节点降级/旁路时填充非主端口，避免下游 MaskApplyOp 越界）。
  core::FrameRef make_transparent_fallback_frame();

  void shutdown() noexcept;

  EditorRuntime& runtime;
  hal::IRenderer& renderer;
  core::FrameBufferPool packet_pool;
  std::vector<std::unique_ptr<hal::IImageDecoder>> image_decoders;
  std::shared_ptr<effect::EffectPackageRegistry> effect_packages;
  std::shared_ptr<effect::IEffectParamEvaluator> effect_evaluator;

  mutable std::mutex mutex;
  std::unordered_map<core::AssetId, AssetEntry> assets;

 private:
  EffectGpuCache effect_gpu_cache_;
  EffectPackageBindingTable effect_package_bindings_;
  std::unordered_set<core::AssetId> failed_effect_packages_;
  AssetIdtTable asset_idts_;
  std::unordered_map<std::uint64_t, std::shared_ptr<const core::BakedColorLut3D>> idt_lut_cache_;
  std::unordered_set<core::AssetId> failed_idt_luts_;
  std::unordered_map<std::string, std::shared_ptr<const core::BakedColorLut3D>> look_lut_cache_;
  std::unordered_set<std::string> failed_look_lut_paths_;
  core::BoundedLruCache<core::AssetId, core::FrameRef> image_cache_{
      kDefaultImageCacheMaxEntries, kDefaultImageCacheMaxBytes};
  core::BoundedLruCache<std::string, core::FrameRef> vector_texture_cache_{
      kDefaultVectorCacheMaxEntries, kDefaultVectorCacheMaxBytes};
  TextLayoutCache text_layout_cache_;
  text::GlyphBitmapCache glyph_bitmap_cache_;
  text::TextRasterCache text_raster_cache_;
  std::unordered_map<core::ClipId, core::LayerCrop> text_content_rects_;
  std::unordered_map<core::ClipId, double> clip_tex_scale_factors_;
  std::uint64_t synced_font_generation_ = 0;
  bool synced_initial_fonts_ = false;
  std::unordered_map<core::ClipId, std::unique_ptr<core::SerialExecutor>> clip_decode_execs_;
  std::unordered_map<core::ClipId, std::unique_ptr<core::SerialExecutor>> clip_io_execs_;

  std::unordered_map<std::uint64_t, std::unique_ptr<core::FrameBufferPool>> cpu_pools_;

  // 声明顺序：会话管理器与探测缓存排在执行器表之后，
  // 析构时会话先于其引用的 IO / 解码执行器销毁。
  std::unique_ptr<SourceProbeCache> probe_cache_;
  std::unique_ptr<pipeline::ClipSessionManager> session_manager_;
};

// ---- 共享 .yafx 多 Pass 执行器（TransitionOp / EffectOp 共用） ----------------

struct YafxExecRequest {
  core::AssetId package_asset_id = 0;
  std::uint32_t output_width = 0;
  std::uint32_t output_height = 0;
  float progress = 0.0F;
  double duration_sec = 0.0;
  std::span<const core::NamedEvaluatedParam> evaluated_args;
  core::FrameRef input_a;
  core::FrameRef input_b;
  const char* log_tag = "effect";
  const char* fallback_desc = "pass-through";
};

core::Task<core::Expected<std::vector<core::FrameRef>>> execute_yafx_package_multi(
    OpContext& ctx, const YafxExecRequest& request, const core::VideoToken& token);

core::Task<core::Expected<core::FrameRef>> execute_yafx_package(
    OpContext& ctx, const YafxExecRequest& request, const core::VideoToken& token);

// ---- 算子实现（每个 op 一个 .cpp） ------------------------------------

core::Task<core::NodeOutputs> eval_clip_decode(OpContext& ctx, const core::ClipDecodeOp& op,
                                               std::span<const core::EvaluatedInput> inputs,
                                               const core::VideoToken& token);

core::Task<core::NodeOutputs> eval_image_load(OpContext& ctx, const core::ImageLoadOp& op,
                                              std::span<const core::EvaluatedInput> inputs,
                                              const core::VideoToken& token);

core::Task<core::NodeOutputs> eval_text_render(OpContext& ctx, const core::TextRenderOp& op,
                                               std::span<const core::EvaluatedInput> inputs,
                                               const core::VideoToken& token);

core::Task<core::NodeOutputs> eval_color_normalize(
    OpContext& ctx, const core::ColorNormalizeOp& op,
    std::span<const core::EvaluatedInput> inputs, const core::VideoToken& token);

core::Task<core::NodeOutputs> eval_transition(OpContext& ctx, const core::TransitionOp& op,
                                              std::span<const core::EvaluatedInput> inputs,
                                              const core::VideoToken& token);

core::Task<core::NodeOutputs> eval_compositor(OpContext& ctx, const core::CompositorOp& op,
                                              std::span<const core::EvaluatedInput> inputs,
                                              const core::VideoToken& token);

core::Task<core::NodeOutputs> eval_effect(OpContext& ctx, const core::EffectOp& op,
                                          std::span<const core::EvaluatedInput> inputs,
                                          const core::VideoToken& token,
                                          core::PortIndex expected_outputs = 1);

core::Task<core::NodeOutputs> eval_generator(OpContext& ctx, const core::GeneratorOp& op,
                                             std::span<const core::EvaluatedInput> inputs,
                                             const core::VideoToken& token);

core::Task<core::NodeOutputs> eval_mask_apply(OpContext& ctx, const core::MaskApplyOp& op,
                                              std::span<const core::EvaluatedInput> inputs,
                                              const core::VideoToken& token);

}  // namespace yacut::editor
