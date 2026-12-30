// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 时间线查询与时间映射（design: D12 时间映射为纯函数 / D3 动态解析）。
//
// 规则：
// 1. warp/unwarp 是纯函数，每帧可重算；seek / scrub / 变速共用同一实现。
// 2. 区间语义统一为下闭开 [start, end)：片段交界处只有后一个片段活动。
// 3. 转场按「同一轨道片段重叠」表达：重叠区间查询返回 A/B 两个 clip。
// 4. 映射层只给出源时刻，不做帧选择（帧选择见 frame_table.hpp）。
// 5. 本头属于平台无关核心层，不含任何平台 SDK 头文件。

#include <chrono>
#include <cstdint>
#include <vector>

#include "yacut/core/error.hpp"
#include "yacut/core/runtime/request.hpp"  // TrackId
#include "yacut/export.hpp"

namespace yacut::core {

using Timestamp = std::chrono::nanoseconds;

// 源素材越界采样策略（交叠转场 handle 模式借用余量超出源片边界 [0, media_duration) 时生效）：
// - transparent: 越界返回透明 EOS（默认，保持既有语义）；
// - freeze_edge: 越界时将采样时刻 clamp 至首/尾帧定格；
// - loop: 对源时长取模循环采样。
enum class EdgeOverflowPolicy : std::uint8_t {
  transparent = 0,
  freeze_edge,
  loop,
};

// 时间线上的一个片段。
//
// source_in / source_out 是「时间线起点 / 终点对应的源时刻」，终点不含。
// reversed 时 source_out < source_in，源时刻从 source_in 向 source_out 递减。
// 时间线时长由 |source_out - source_in| / speed 推导，片段不单独存 end。
struct Clip {
  ClipId id = 0;
  TrackId track = 0;
  // 素材标识：同一轨道的相邻片段可引用同一素材，由链内解码会话切换（design D3）。
  AssetId asset_id = 0;
  // 图层序号：合成按 (layer, track, clip_id) 升序确定全序（design D4）。
  std::uint32_t layer = 0;
  Timestamp timeline_start{0};
  Timestamp source_in{0};
  Timestamp source_out{0};
  double speed = 1.0;  // 播放速率，必须 > 0
  bool preserve_pitch = true;  // 变速时保持音频音高（默认开启 WSOLA 变速不变调）
  bool reversed = false;
  // 音频增益：默认 1.0（视频轨默认随视频变速/倒放产出伴随音频）；设为 0 表示静音且不构建音频轨。
  float volume = 1.0F;
  // 音频淡入/淡出时长（时间线时长，0 表示无淡入淡出）。
  Timestamp fade_in{0};
  Timestamp fade_out{0};
  // 素材在本机不可用（草稿加载期打开失败）。片段保留在时间线上以维持总时长与
  // 后续片段位置，但不产生素材请求、不参与轨道链装配，按「编辑语义无素材」处理。
  bool offline = false;
  // 静态图片片段：跳过 Demux/Decode/Reorder，走 ImageLoadOp 单次解码与纹理缓存。
  bool is_image = false;
  // 轨道文字片段（ClipKind::text）：跳过 Demux/Decode/Reorder，走 TextRenderOp 矢量排版与光栅化。
  bool is_text = false;
  // 0 输入生成源片段（ClipKind::generator）：跳过 Demux/Decode/Reorder，走 GeneratorOp 矢量/着色器生成。
  bool is_generator = false;
  // 源素材越界采样策略（handle 模式转场外推超出源片边界时由解码算子消费）。
  EdgeOverflowPolicy overflow_policy = EdgeOverflowPolicy::transparent;
};

// 有符号源速率：正向为 +speed，倒放为 -speed。
YACUT_API double source_rate(const Clip& clip) noexcept;

// 片段在时间线上的时长（源区间长度 / speed，四舍五入到 ns）。
YACUT_API Timestamp clip_duration(const Clip& clip) noexcept;

// 片段在时间线上的终点（不含）。
YACUT_API Timestamp clip_end(const Clip& clip) noexcept;

// 时间线时刻 -> 源时刻（纯函数，不做区间裁剪，允许外插）。
// 音频按 [warp(t0), warp(t1)) 取源样本区间，不得另建映射。
YACUT_API Timestamp warp(const Clip& clip, Timestamp timeline_ts) noexcept;

// 源时刻 -> 时间线时刻，warp 的逆；用于往返一致性判据。
YACUT_API Timestamp unwarp(const Clip& clip, Timestamp source_ts) noexcept;

// 单个活动片段：指向片段 + 该时刻的源时刻。
// 指针在下一次 add_clip 之前有效（片段容器可能重排）。
struct ActiveClip {
  const Clip* clip = nullptr;
  Timestamp source_ts{0};
};

// 单条轨道在某时刻的查询结果。clips 为空表示该轨道此刻无素材。
struct TrackQuery {
  TrackId track = 0;
  std::vector<ActiveClip> clips;  // 转场重叠时为两个（按时间线起点升序）
};

class YACUT_API Timeline {
 public:
  // 添加片段。speed <= 0、trim 方向与 reversed 矛盾、timeline_start < 0、
  // source_in == source_out 时返回 invalid_argument。
  Status add_clip(Clip clip);

  // 全部片段，按时间线起点升序。
  const std::vector<Clip>& clips() const noexcept { return clips_; }

  // 时间线总时长（所有片段终点的最大值）；无片段时为 0。
  Timestamp duration() const noexcept;

  // 某时刻的活动轨道：只返回至少有一个活动片段的轨道，按 TrackId 升序。
  std::vector<TrackQuery> query(Timestamp timeline_ts) const;

  // 指定轨道在某时刻的活动片段；无素材返回空 clips。
  TrackQuery query_track(TrackId track, Timestamp timeline_ts) const;

 private:
  std::vector<Clip> clips_;
};

// 控制面解析：把某时刻的活动片段展开为逐轨素材请求。
// 同一轨道在转场重叠时会得到两个请求（按时间线起点升序）；无片段的轨道不出现。
YACUT_API std::vector<ClipRequest> resolve_clip_requests(const Timeline& timeline,
                                                         Timestamp timeline_ts);

}  // namespace yacut::core
