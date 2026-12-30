// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 编辑器总对象（design D1/D8）。
//
// 编辑器是宿主的主要操作对象：持有环境（执行器绑定、帧率、参数版本）与已加载
// 内容，负责草稿的加载/更新以及播放器生命周期；播放器只是附着在编辑器上的薄
// 播控面板，经 `player()` 访问。
//
// 线程契约（Thread-Compatible / 外部串行同步）：
// YACutEditor 及其子面板（player / exporter / grabber）非线程安全，不支持多线程并发访问，
// 但允许在外部同步屏障或互斥锁保护下于不同线程间串行调用或移交所有权；
// 注意不得在呈现回调、ProgressCallback 或控制执行器内反调，避免自等待或与外部锁形成 ABBA 死锁。

#include <cassert>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "yacut/core/backend/backend_registry.hpp"
#include "yacut/core/color_management.hpp"
#include "yacut/core/error.hpp"
#include "yacut/core/layer_geometry.hpp"
#include "yacut/core/platform_profile.hpp"
#include "yacut/core/runtime/rational_fps.hpp"
#include "yacut/core/runtime/effect_params.hpp"
#include "yacut/core/runtime/request.hpp"
#include "yacut/core/trace/metrics.hpp"
#include "yacut/draft/draft_asset.hpp"
#include "yacut/draft/draft_loader.hpp"
#include "yacut/editor/editor_content.hpp"
#include "yacut/editor/exporter.hpp"
#include "yacut/editor/grabber.hpp"
#include "yacut/editor/player.hpp"
#include "yacut/export.hpp"
#include "yacut/text/font_registry.hpp"

namespace yacut::hal {
class IAudioOutput;
class IRenderer;
class VideoSurface;
}  // namespace yacut::hal

namespace yacut::editor {

struct EditorRuntime;
struct BoundsIndex;
class YACutExporter;
class YACutGrabber;
class YACutPlayer;
class EditorPipeline;

// 某时刻单个视频/图片片段在画布上的几何包围盒（供 UI 选框、拖拽与点击拾取使用）。
struct ClipBounds {
  std::string track_id;
  std::string clip_id;
  core::TrackId runtime_track_id = 0;
  core::ClipId runtime_clip_id = 0;
  std::uint32_t layer = 0;
  core::LayerBounds bounds{};
};

enum class EditorTarget : std::uint8_t {
  none = 0,
  player,
  exporter,
  grabber,
};

enum class SuspendLevel : std::uint8_t {
  // 轻挂起（短时锁屏 / 切后台 / 页面暂离）：
  // 停播放泵、停音频输出、解绑 Surface、清理瞬态 GPU 缓存池；保留热 Reader/Decoder，回前台毫秒级恢复。
  light = 0,
  // 深挂起（长时退后台 / MemoryWarning / TrimMemory）：
  // 记录 playhead 与播放意图，彻底释放全部 Reader/Decoder/GPU 渲染器与纹理池（复用 release_resources()），
  // 仅保留轻量的 DraftDocument、EffectParams 与恢复书签，内存降至最低防系统强杀。
  deep,
};

enum class WorkingPrecision : std::uint8_t {
  // 自动策略：桌面端默认 float16 线性工作空间，移动端默认 bit8。
  auto_detect = 0,
  // 8-bit 整数工作空间（BGRA8 Premultiplied）。
  bit8,
  // 16-bit 浮点线性工作空间（RGBA16F Linear Premultiplied）；GPU 不支持时自动回落 bit8。
  float16,
};

enum class WorkingColorSpace : std::uint8_t {
  // 默认：BT.709 SDR 工作空间（HDR 素材经 BT.2390 映射至 SDR 参考白 203 nits = 1.0）。
  bt709_sdr = 0,
  // 广色域 Display P3 工作空间（GPU float16 下在线性 Display P3 空间合成）。
  display_p3,
  // HDR 直通工作空间：Linear BT.2020（RGBA16F，1.0 = 203 nits），HDR 素材保留 >1.0 线性高光
  // 不做 BT.2390 压缩，SDR 素材按 203 nits 基准线性映射至 BT.2020；GPU 不支持 float16 时回落 bt709_sdr。
  bt2020_hdr,
  // 电影工业 ACEScg 场景线性工作空间（ACES AP1 D60 + RGBA16F）：
  // 桌面端默认接入 OpenColorIO v2（内置 ACES 2.0 配置，支持外部 .ocio）；移动端走内置 Bradford CAT 轻量路径。
  aces_cg,
};

struct EditorConfig {
  // 资源根目录：草稿里的相对路径一律拼接到它下面。
  std::string resource_root;
  // 宿主提供的素材打开能力（共享所有权）；必须非空，自动随 clone() 共享保活。
  std::shared_ptr<draft::AssetOpener> asset_opener;
  // 编辑器播放/时间基准帧率（默认 30/1，支持有理数帧率如 60/1、30000/1001）；
  // 须满足 num > 0 && den > 0；未在 PlayerConfig 中显式覆写时自动作为播放帧率，并随 clone() 继承。
  core::RationalFps fps{30, 1};
  // 停播、Seek、重建与析构时的在途排空超时上限；<= 0 时回落到默认值 2000ms。
  std::chrono::milliseconds drain_timeout{2000};
  // 暂停态单帧刷新的等待超时上限；<= 0 时回落到默认值 2000ms。
  std::chrono::milliseconds refresh_timeout{2000};
  // 解码会话软上限（传给 ClipSessionManager，0 表示不限制；桌面端默认不限制，移动端默认 12 路）。
  std::size_t decode_session_soft_limit =
      core::memory_profile() == core::MemoryProfile::desktop ? 0U : 12U;
  // 优先从 BackendRegistry 懒创建离屏 GPU 渲染器（如 Vulkan / Metal）；false 时强制使用 CPU 渲染器。
  bool prefer_gpu = true;
  // 可选：显式指定优先尝试的渲染后端名称（如 "vulkan" / "apple_metal" 或测试注入名）；
  // 为空时按 BackendRegistry 注册顺序选择首个可用渲染后端。
  std::string preferred_renderer{};
  // 渲染工作空间精度：桌面端默认 float16，移动端默认 bit8；可显式覆盖。
  WorkingPrecision working_precision = WorkingPrecision::auto_detect;
  // 渲染工作色彩空间：默认 bt709_sdr；设为 bt2020_hdr / aces_cg 可启用 HDR 直通或 ACES 2.0 色彩管理。
  WorkingColorSpace working_color_space = WorkingColorSpace::bt709_sdr;
  // 显式输入/输出色彩管理配置（桌面端 OpenColorIO v2 + ACES 2.0 / 外部 .ocio / .cube LUT）。
  core::ColorManagementConfig color_management{};
  // 字体发现与系统回落策略：默认启用 system_fallback（草稿字体 -> 随包 SIL OFL-1.1 默认英/中字体 -> OS 系统全语种字体兜底）；
  // 设为 bundled_only 时物理切断 OS 系统字体访问（适用于云端/商业严控或跨机像素级确定性回归测试）。
  text::FontDiscoveryMode font_discovery_mode = text::FontDiscoveryMode::system_fallback;
  // 是否自动登记随包内置的 SIL OFL-1.1 默认英/中兜底字体（Inter-Variable.ttf + NotoSansSC-Regular.otf）。
  bool enable_bundled_default_fonts = true;
  // 可选：显式指定随包内置默认字体目录（为空时自动按 YACUT_FONTS_DIR 环境变量或 ../share/yacut/fonts 发现）。
  std::string bundled_fonts_dir{};
};

class YACUT_API YACutEditor {
 public:
  // 建立环境；未加载草稿时时间线时长为零，不创建播放器。
  static core::Expected<std::unique_ptr<YACutEditor>> create(EditorConfig config);

  ~YACutEditor();

  YACutEditor(const YACutEditor&) = delete;
  YACutEditor& operator=(const YACutEditor&) = delete;

  // 加载或更新草稿：编辑器是草稿操作的主体。
  // 失败（含语法错误、已绑定播放器正在播放）时不改变已加载内容与参数。
  // 已加载草稿再次调用时自动按 DraftDocument 的 L1/L2/L3 差异降级：
  // - none：零 IO、零重建直接短路；
  // - l1_params（仅视频变换变化）：零素材重开、零管线重建，直接原子发布 EffectParamsVersion；
  // - l2_topology / l3_media：按新内容增量重建管线。
  core::Status load(std::string_view json);
  // 直接从内存结构化 DraftDocument 加载（零 JSON 解析，走同一套 L1/L2/L3 降级逻辑）。
  core::Status load(const draft::DraftDocument& document);

  // L1 参数热更入口：仅修改参数层；纯视频参数（如 x/y/scale）支持播放中 60Hz 零重建原子生效。
  core::Status update_params(const draft::DraftParams& next_params);
  core::Status update_params(const std::function<void(draft::DraftParams&)>& mutator);
  core::Status update_params(std::string_view params_patch_json);

  bool loaded() const noexcept { return loaded_; }
  // 当前生效的结构化草稿文档快照（L3 media / L2 topology / L1 params）。
  const draft::DraftDocument& document() const noexcept { return document_; }
  // 最近一次成功 load / update_params 实际触发的变更层级（供诊断与单测观测）。
  draft::DraftChangeLevel last_change_level() const noexcept { return last_change_level_; }
  // L2/L3 拓扑编译与管线重建累计次数（L1 update_params 热更不递增，供诊断与单测观测）。
  std::uint64_t rebuild_count() const noexcept { return rebuild_count_; }

  // 动态注册 / 注销逻辑 .yafx 特效资源包（按 package_id 解耦本地路径；跨 Player / Exporter / Grabber / clone 共享）。
  core::Status register_effect_package(std::string package_id,
                                       const std::filesystem::path& local_path);
  void unregister_effect_package(std::string_view package_id);
  // 当前生效帧率：初始为 EditorConfig::fps，切换 Player / Exporter 时按目标配置更新（Grabber 不改变）。
  core::RationalFps fps() const noexcept;
  std::uint32_t canvas_width() const noexcept { return content_.canvas_width; }
  std::uint32_t canvas_height() const noexcept { return content_.canvas_height; }
  std::chrono::nanoseconds duration() const noexcept { return content_.duration; }

  // 最近一次成功加载的非致命告警。
  const std::vector<std::string>& warnings() const noexcept { return warnings_; }
  // 当前生效的色彩管理后端（仅当启用 ACEScg / OCIO / 外部 .cube 时非空）。
  const core::IColorManagementBackend* color_management() const noexcept;
  // 轨道显示顺序（草稿 tracks[] 原顺序）。
  const std::vector<core::TrackId>& track_order() const noexcept { return track_order_; }
  // 持久草稿 ID 映射表（供宿主按草稿字符串 ID 查运行时 AssetId / TrackId / ClipId）。
  const draft::DraftIdRegistry& id_registry() const noexcept { return id_registry_; }

  // 渲染参数版本：合成阶段每拍取用一次，替换版本不重建管线。
  core::EffectParamsVersion& effect_params() noexcept;
  const core::EffectParamsVersion& effect_params() const noexcept;

  // ---- 几何包围盒与点击拾取（纯 CPU 计算，独立实现于 editor_bounds.cpp，全线程安全）----
  // 1) 高频单查（O(1) 定位 + 零多余分配）：刷新已选中图层的选框；
  //    clip 不存在、非视频轨、离线或 pts 不在其窗口内时返回 std::nullopt。
  std::optional<ClipBounds> query_clip_bounds(std::string_view track_id, std::string_view clip_id,
                                              core::Timestamp pts) const;
  //    便捷重载：全草稿 clip_id 唯一时可直接传 clip_id，也支持 "track_id/clip_id"。
  std::optional<ClipBounds> query_clip_bounds(std::string_view clip_id, core::Timestamp pts) const;
  // 2) 画布点击拾取（norm_x/norm_y ∈ [0, 1]，按 layer 从顶到底早停返回首个命中的层）。
  std::optional<ClipBounds> hit_test(core::Timestamp pts, double norm_x, double norm_y) const;
  // 3) 全层包围盒枚举（按 layer 从顶到底排序，供多选框选与对齐吸附线使用）。
  std::vector<ClipBounds> query_layer_bounds(core::Timestamp pts) const;

  // ---- 调试转储（纯 CPU 只读，不触发解码/GPU，不影响在播状态）----------------
  struct PlanDumpOptions {
    bool include_evaluated_args = true;
    bool include_all_draft_assets = false;
  };
  std::string dump_plan(core::Timestamp pts, PlanDumpOptions options) const;
  std::string dump_plan(core::Timestamp pts) const;
  std::string dump_plan(PlanDumpOptions options) const;
  std::string dump_plan() const;

  // 轻量克隆：仅复制草稿拓扑、当前 EffectParams 快照与 BackendRegistry，
  // 返回处于 EditorTarget::none 且零重资源的新实例（供桌面端边播边后台导出）。
  core::Expected<std::unique_ptr<YACutEditor>> clone() const;

  EditorTarget current_target() const noexcept { return target_; }

  // 绑定输出面（以及可选的音频输出设备与预览目标配置）并激活播控面板。
  // 采用 shared_ptr 共享所有权：支持移动端 Surface 生命周期解耦与极端排空超时后台回收保活，
  // 确保在途协程彻底退出后再安全解绑与析构。未加载草稿、surface 为空、已绑定或帧率非法时返回错误。
  core::Status attach_surface(const std::shared_ptr<hal::VideoSurface>& surface,
                              std::shared_ptr<hal::IAudioOutput> audio_output = nullptr,
                              PlayerConfig config = {});

  // 挂载导出目标并激活导出门面（要求当前处于 EditorTarget::none 且已加载草稿）。
  core::Status attach_exporter(ExportConfig config);

  // 挂载抽帧截图目标并激活 grabber() 门面（要求当前处于 EditorTarget::none 且已加载草稿）。
  core::Status attach_grabber(GrabberConfig config = {});

  // 卸下当前输出目标（Player 解绑外部 Surface/Audio；Exporter 立即释放 Encoder/Muxer；
  // Grabber 卸下抓取 Sink），保留底层已热的 Reader / Decoder / Compositor 管线供快速 retarget。
  core::Status detach_target();

  // 彻底卸载当前目标并销毁全部底层 Reader / Decoder / 帧缓冲池（如移动端退后台、关闭工程）。
  core::Status release_resources();

  // 兼容既有接口：若当前为预览态则执行彻底释放（排空、解绑渲染器并销毁管线）。
  core::Status detach_surface();

  // ---- 跨平台生命周期挂起、恢复、Surface 热替换与内存裁剪 ---------------------------------
  // 1. 轻/深挂起：自动记录当前形态、playhead 书签与 was_playing 意图；幂等可重入。
  core::Status suspend(SuspendLevel level = SuspendLevel::light);

  // 2. 恢复预览：可传入原 Surface 或重建后的新 Surface（与可选新 AudioOutput / PlayerConfig）；
  //    自动重建缺失管线/渲染器，seek 到挂起前书签刷新首帧，并按 resume_playback_if_was_playing 恢复播放。
  core::Status resume_player(const std::shared_ptr<hal::VideoSurface>& surface,
                             std::shared_ptr<hal::IAudioOutput> audio_output = nullptr,
                             PlayerConfig config = {},
                             bool resume_playback_if_was_playing = true);

  // 3. 热替换 Surface（适用于 surfaceDestroyed/surfaceCreated、视图树重建、VK_SURFACE_LOST 等）：
  //    若当前在播放中，自动停泵→解绑旧 Surface→绑定新 Surface→首帧同步刷新→无缝恢复播放；
  //    传 nullptr 表示仅安全摘除已失效的 Surface（进入轻挂起无 Surface 态），等待新 Surface 到来。
  core::Status replace_surface(const std::shared_ptr<hal::VideoSurface>& new_surface);

  // 4. 仅释放瞬态缓存（响应轻度内存告警，不中断当前附着态）。
  void trim_memory() noexcept;

  // 5. 注册运行时生命周期/故障事件回调（锁外触发；禁止在回调内同步反调 Editor/Player）。
  void set_runtime_event_callback(RuntimeEventCallback callback);

  // 原位形态切换（移动端主路径：复用热 Reader / Decoder / Compositor，不重复创建硬解会话；
  // 切回 player 时自动恢复离开 player 时记录的 playhead 书签）。
  core::Status retarget_to_exporter(ExportConfig config);
  core::Status retarget_to_grabber(GrabberConfig config = {});
  core::Status retarget_to_player(const std::shared_ptr<hal::VideoSurface>& surface,
                                  std::shared_ptr<hal::IAudioOutput> audio_output = nullptr,
                                  PlayerConfig config = {});

  bool surface_attached() const noexcept { return target_ == EditorTarget::player; }
  bool using_gpu_renderer() const noexcept;

  // 终身稳定控制门面（与 Editor 同寿，跨 retarget 引用永不悬空；非激活态操作返回 not_ready）。
  YACutPlayer& player() noexcept { return *player_; }
  const YACutPlayer& player() const noexcept { return *player_; }
  YACutExporter& exporter() noexcept { return *exporter_; }
  const YACutExporter& exporter() const noexcept { return *exporter_; }
  YACutGrabber& grabber() noexcept { return *grabber_; }
  const YACutGrabber& grabber() const noexcept { return *grabber_; }

  // 宿主注入可观测性采集器（共享所有权，自动随 clone() 与超时收尸线程保活）；
  // 非空时所有执行节点与汇点自动打点；必须在 attach_surface 之前设置（或 detach 后重建管线之前）。
  void set_metrics(std::shared_ptr<core::Metrics> metrics) noexcept;

  // 平台能力注册表：宿主在 attach_surface 前注册硬解/渲染等平台后端（如 Apple VideoToolbox）。
  core::BackendRegistry& backends() noexcept;
  const core::BackendRegistry& backends() const noexcept;

 private:
  struct RuntimeEventHub;

  explicit YACutEditor(EditorConfig config);
  static std::shared_ptr<BoundsIndex> make_bounds_index();
  void publish_bounds_snapshot();
  core::Status load_document_impl(const draft::DraftDocument& next_doc,
                                  std::vector<std::string> parse_warnings);
  void ensure_renderer();
  core::Status ensure_shared_pipeline(bool need_audio);
  core::Status attach_player_impl(const std::shared_ptr<hal::VideoSurface>& surface,
                                  std::shared_ptr<hal::IAudioOutput> audio_output,
                                  PlayerConfig config, bool restore_bookmark);
  std::string compute_draft_context_hash() const;
  std::vector<std::string> collect_extra_external_paths() const;

  EditorConfig config_;
  // 使用 shared_ptr：停机排空若遇到极端卡死转交后台回收，可保证线程池与执行器活到最后一个在途协程退出。
  std::shared_ptr<EditorRuntime> runtime_;
  // 编辑器独占持有的离屏渲染器（GPU 优先，失败或 prefer_gpu=false 时回落 DesktopCpuRenderer）。
  std::shared_ptr<hal::IRenderer> renderer_;
  std::shared_ptr<EditorPipeline> shared_pipeline_;
  bool shared_pipeline_has_audio_ = false;
  EditorContent content_;
  draft::DraftDocument document_;
  draft::DraftChangeLevel last_change_level_ = draft::DraftChangeLevel::none;
  std::uint64_t rebuild_count_ = 0;
  draft::DraftIdRegistry id_registry_;
  std::vector<std::string> warnings_;
  std::vector<core::TrackId> track_order_;
  bool loaded_ = false;
  EditorTarget target_ = EditorTarget::none;
  std::uint64_t retarget_epoch_ = 1;
  bool has_preview_bookmark_ = false;
  std::chrono::nanoseconds preview_bookmark_playhead_{0};
  std::optional<SuspendLevel> suspend_level_;
  bool was_playing_before_suspend_ = false;
  std::shared_ptr<hal::IAudioOutput> last_audio_output_;
  PlayerConfig last_player_config_{};
  bool has_last_player_config_ = false;
  std::shared_ptr<RuntimeEventHub> runtime_events_;
  std::unique_ptr<YACutPlayer> player_;
  std::unique_ptr<YACutExporter> exporter_;
  std::unique_ptr<YACutGrabber> grabber_;
  std::optional<ExportConfig> active_exporter_config_;
  std::map<std::string, std::string> registered_effect_packages_;
  struct FsEntryStamp {
    std::string rel_path;
    std::uint64_t size = 0;
    std::int64_t mtime_ns = 0;
    bool operator==(const FsEntryStamp&) const noexcept = default;
  };
  struct WatchedAssetState {
    std::vector<FsEntryStamp> stamp;
    std::string sha256;
    bool is_effect_package = false;
    std::uint8_t pkg_kind = 0;
    std::vector<std::string> pkg_outputs;
    std::uint32_t pkg_view_box_w = 0;
    std::uint32_t pkg_view_box_h = 0;
    bool pkg_has_view_box = false;
  };
  std::unordered_map<std::string, WatchedAssetState> watched_asset_stamps_;
  std::shared_ptr<BoundsIndex> bounds_index_;
};

}  // namespace yacut::editor
