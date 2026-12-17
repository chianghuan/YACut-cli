// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/ffmpeg/media_stream_reader.hpp"
#include "yacut/ffmpeg/animated_webp.hpp"
#include "yacut/ffmpeg/color_mapping.hpp"
#include "yacut/ffmpeg/display_orientation.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <deque>
#include <limits>
#include <utility>

#include "yacut/ffmpeg/parameter_sets.hpp"
#include "yacut/ffmpeg/time_base.hpp"
#include "yacut/ffmpeg/timestamp_unwrapper.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/mathematics.h>
}

namespace yacut::ffmpeg {
namespace {

constexpr std::size_t kKindCount = 4;

std::string error_text(int error) {
  char buffer[AV_ERROR_MAX_STRING_SIZE] = {};
  av_strerror(error, buffer, sizeof(buffer));
  return std::string(buffer);
}

std::chrono::nanoseconds rational_to_nanoseconds(AVRational rate) noexcept {
  if (rate.num <= 0 || rate.den <= 0) {
    return std::chrono::nanoseconds{0};
  }
  return std::chrono::nanoseconds{std::int64_t{1'000'000'000} * rate.den / rate.num};
}

std::size_t packet_footprint(const EncodedPacket& packet) noexcept {
  return packet.data.size() + packet.side_data.size() * sizeof(SideDataEntry) +
         sizeof(EncodedPacket);
}

core::ChannelLayout extract_channel_layout(const AVChannelLayout& av_layout) noexcept {
  const std::uint32_t nb_channels =
      av_layout.nb_channels > 0 ? static_cast<std::uint32_t>(av_layout.nb_channels) : 0U;
  if (nb_channels == 0) {
    return core::ChannelLayout{};
  }
  if (av_layout.order == AV_CHANNEL_ORDER_NATIVE && av_layout.u.mask != 0) {
    return core::ChannelLayout{nb_channels, av_layout.u.mask};
  }
  return core::ChannelLayout::default_for_channels(nb_channels);
}

std::string dict_value(const AVDictionary* dict, const char* key) {
  if (dict == nullptr || key == nullptr) {
    return {};
  }
  const AVDictionaryEntry* entry = av_dict_get(dict, key, nullptr, 0);
  return (entry != nullptr && entry->value != nullptr) ? std::string(entry->value) : std::string{};
}

bool stream_has_alpha(const AVStream* stream) noexcept {
  if (stream == nullptr || stream->codecpar == nullptr) {
    return false;
  }
  if (av_pix_fmt_has_alpha(static_cast<AVPixelFormat>(stream->codecpar->format))) {
    return true;
  }
  const AVDictionaryEntry* alpha_mode = av_dict_get(stream->metadata, "alpha_mode", nullptr, 0);
  return alpha_mode != nullptr && alpha_mode->value != nullptr &&
         std::string_view(alpha_mode->value) == "1";
}

}  // namespace

class MediaStreamReader::Impl {
 public:
  explicit Impl(ReaderOptions options) : options_(std::move(options)) {}
  ~Impl() { close(); }

  core::Expected<ContainerInfo> open(const std::string& path) {
    close();

    // Animated WebP（VP8X ANIM + ANMF）由内置 RIFF 合成器承载，逐帧产出完整 RGBA8 关键帧包。
    if (is_animated_webp_file(path)) {
      auto webp = std::make_unique<AnimatedWebPReader>();
      auto wp_info = webp->open(path);
      if (wp_info.has_value()) {
        const AnimatedWebPInfo& wpi = wp_info.value();
        webp_reader_ = std::move(webp);
        opened_path_ = path;
        info_.duration = wpi.duration;

        StreamInfo s;
        s.stream_index = 0;
        s.kind = StreamKind::video;
        s.video.width = wpi.width;
        s.video.height = wpi.height;
        s.video.codec_name = "webp_anim";
        s.video.pixel_format_name = "rgba";
        s.video.is_default = true;
        s.video.has_alpha = wpi.has_alpha;
        s.video.bitstream_format = BitstreamFormat::raw_packet;
        s.video.color = hal::ColorInfo{hal::ColorPrimaries::bt709, hal::TransferFunction::srgb,
                                       hal::MatrixCoefficients::identity, hal::ColorRange::full,
                                       hal::BitDepth::bit8, hal::AlphaMode::straight};
        info_.streams.push_back(std::move(s));
        info_.video_stream_index = 0;
        video_keyframes_.assign(webp_reader_->keyframes());
        io_interrupted_.store(false, std::memory_order_relaxed);
        std::fill(std::begin(has_kind_), std::end(has_kind_), false);
        if ((options_.subscribed_kinds & (1U << static_cast<unsigned>(StreamKind::video))) != 0) {
          has_kind_[static_cast<std::size_t>(StreamKind::video)] = true;
        }
        return info_;
      }
    }

    AVFormatContext* format = nullptr;
    int result = avformat_open_input(&format, path.c_str(), nullptr, nullptr);
    if (result < 0) {
      log_error("avformat_open_input", result);
      return core::ErrorCode::container_open_failed;
    }
    format_ = format;
    // 安装打断回调：barrier 定位前可打断阻塞在 IO 上的 av_read_frame。
    format_->interrupt_callback.callback = &Impl::interrupt_callback;
    format_->interrupt_callback.opaque = &abort_;

    result = avformat_find_stream_info(format_, nullptr);
    if (result < 0) {
      log_error("avformat_find_stream_info", result);
      close();
      return core::ErrorCode::container_open_failed;
    }

    const std::string format_name =
        format_->iformat != nullptr && format_->iformat->name != nullptr
            ? std::string(format_->iformat->name)
            : std::string{};
    opened_path_ = path;
    is_apng_ = (format_name == "apng");
    // 容器名只作为兜底：MKV 同样可能存 avcC，真实布局以流级 extradata 为准。
    container_format_ = format_name.find("mp4") != std::string::npos ||
                                format_name.find("mov") != std::string::npos
                            ? BitstreamFormat::avcc
                            : BitstreamFormat::annexb;

    if (format_->duration != AV_NOPTS_VALUE && format_->duration > 0) {
      info_.duration = std::chrono::nanoseconds{
          av_rescale(format_->duration, 1'000'000'000, AV_TIME_BASE)};
    }

    streams_.reserve(format_->nb_streams);
    info_.streams.clear();
    fill_streams();
    // 素材时间轴零点 = 容器呈现起点：编辑列表可裁掉开头（start_time > 0），
    // B 帧预滚与编码器 priming 也可能让首帧 pts 为负。
    origin_ = resolve_origin();
    fill_video_keyframes();
    io_interrupted_.store(false, std::memory_order_relaxed);

    std::fill(std::begin(has_kind_), std::end(has_kind_), false);
    for (auto& state : streams_) {
      const bool subscribed =
          (options_.subscribed_kinds & (1U << static_cast<unsigned>(state.kind))) != 0;
      std::optional<std::uint8_t> selected_index;
      if (state.kind == StreamKind::video) {
        selected_index = info_.video_stream_index;
      } else if (state.kind == StreamKind::audio) {
        selected_index = info_.audio_stream_index;
      } else if (state.kind == StreamKind::subtitle) {
        selected_index = info_.subtitle_stream_index;
      }
      const bool is_selected =
          !selected_index.has_value() || static_cast<int>(*selected_index) == state.index;
      state.active = subscribed && is_selected;
      if (!state.active) {
        // 未订阅或未被选中的同类别辅流不产生包：既避免无界积压，也防止多音轨/多字幕包混入同一队列。
        if (format_->streams != nullptr &&
            static_cast<unsigned>(state.index) < format_->nb_streams) {
          format_->streams[state.index]->discard = AVDISCARD_ALL;
        }
        continue;
      }
      has_kind_[static_cast<std::size_t>(state.kind)] = true;
    }
    return info_;
  }

  core::Status seek(std::chrono::nanoseconds timeline_ts) {
    return reposition(timeline_ts);
  }

  core::Expected<SeekOutcome> seek(std::chrono::nanoseconds timeline_ts, SeekOptions options) {
    if (format_ == nullptr && webp_reader_ == nullptr) {
      return core::ErrorCode::container_seek_failed;
    }
    // 前向续读：所有已交付位置都必须不晚于目标，否则会漏掉已消费点与目标之间的包。
    // 跨度以最落后的已交付位置为基准，交给调用方按 GOP 预算约束。
    if (options.mode == SeekMode::forward_ok && !eof_) {
      bool ahead = true;
      std::optional<std::chrono::nanoseconds> earliest;
      for (std::size_t i = 0; i < kKindCount; ++i) {
        if (!has_kind_[i] || !last_delivered_[i].has_value()) {
          continue;
        }
        const std::chrono::nanoseconds position = *last_delivered_[i];
        if (timeline_ts < position) {
          ahead = false;
          break;
        }
        if (!earliest.has_value() || position < *earliest) {
          earliest = position;
        }
      }
      const bool within_span =
          !earliest.has_value() || options.max_forward_span.count() <= 0 ||
          timeline_ts - *earliest <= options.max_forward_span;
      if (ahead && within_span) {
        return SeekOutcome::continued;
      }
    }

    const core::Status status = reposition(timeline_ts);
    if (!status.ok()) {
      return status.error();
    }
    return SeekOutcome::repositioned;
  }

  core::Status flush() {
    if (format_ == nullptr && webp_reader_ == nullptr) {
      return {};
    }
    if (format_ != nullptr) {
      avformat_flush(format_);
    }
    clear_queues();
    eof_ = false;
    io_interrupted_.store(false, std::memory_order_relaxed);
    ++stats_.seek_count;
    ++epoch_;
    reset_delivered_positions();
    for (auto& state : streams_) {
      state.reanchor_pending = true;
    }
    return {};
  }

  core::Expected<EncodedPacket> next_packet(StreamKind kind) {
    const auto index = static_cast<std::size_t>(kind);
    if (webp_reader_ != nullptr) {
      if (!has_kind_[index]) {
        return core::ErrorCode::container_eof;
      }
      if (!queues_[index].empty()) {
        return pop(kind);
      }
      if (eof_) {
        return core::ErrorCode::container_eof;
      }
      if (abort_.load(std::memory_order_relaxed)) {
        io_interrupted_.store(true, std::memory_order_relaxed);
        return core::ErrorCode::cancelled;
      }
      auto frame = webp_reader_->next_frame();
      if (!frame) {
        if (frame.error() == core::ErrorCode::container_eof) {
          eof_ = true;
        }
        return frame.error();
      }
      auto owner = std::make_shared<std::vector<std::uint8_t>>(std::move(frame.value().rgba));
      EncodedPacket pkt;
      pkt.data = std::span<const std::uint8_t>(owner->data(), owner->size());
      pkt.owner = std::move(owner);
      pkt.pts = frame.value().pts;
      pkt.dts = frame.value().pts;
      pkt.raw_pts = frame.value().pts.count();
      pkt.raw_dts = frame.value().pts.count();
      pkt.raw_duration = frame.value().duration.count();
      pkt.time_base_num = 1;
      pkt.time_base_den = 1'000'000'000;
      pkt.stream_index = 0;
      pkt.kind = StreamKind::video;
      pkt.is_key_frame = true;
      pkt.is_discard = false;
      pkt.bitstream_format = BitstreamFormat::raw_packet;
      ++stats_.packets_read;
      last_delivered_[index] = pkt.pts;
      return pkt;
    }

    if (format_ == nullptr) {
      return core::ErrorCode::container_read_failed;
    }
    if (!has_kind_[index]) {
      return core::ErrorCode::container_eof;
    }
    if (!queues_[index].empty()) {
      return pop(kind);
    }
    if (eof_) {
      return core::ErrorCode::container_eof;
    }

    while (true) {
      if (!queues_[index].empty()) {
        return pop(kind);
      }
      if (eof_) {
        return core::ErrorCode::container_eof;
      }
      // 硬预算：本类别已空但其它已订阅类别的积压达到上限，停止读取并让上游
      // 背压等待（消费掉积压后才能继续），不再「告警后继续」造成无界内存。
      if (queued_bytes() >= options_.memory_budget) {
        ++stats_.budget_overruns;
        return core::ErrorCode::not_ready;
      }

      AVPacket* native = av_packet_alloc();
      if (native == nullptr) {
        return core::ErrorCode::container_read_failed;
      }
      const int result = av_read_frame(format_, native);
      if (result < 0) {
        av_packet_free(&native);
        if (result == AVERROR_EOF) {
          eof_ = true;
          return core::ErrorCode::container_eof;
        }
        if (result == AVERROR_EXIT) {
          // barrier 主动打断：不是 EOF，也不是硬错误，交给上游按取消收束；
          // 标记 IO 已中断，确保后续定位走硬 seek 重新同步解复用器内部状态。
          io_interrupted_.store(true, std::memory_order_relaxed);
          return core::ErrorCode::cancelled;
        }
        log_error("av_read_frame", result);
        return core::ErrorCode::container_read_failed;
      }

      ++stats_.packets_read;
      enqueue(native);
      av_packet_unref(native);
      av_packet_free(&native);
    }
  }

  void close() noexcept {
    webp_reader_.reset();
    opened_path_.clear();
    is_apng_ = false;
    if (format_ != nullptr) {
      avformat_close_input(&format_);
      format_ = nullptr;
    }
    clear_queues();
    reset_delivered_positions();
    streams_.clear();
    info_ = ContainerInfo{};
    eof_ = false;
    epoch_ = 0;
    origin_ = std::chrono::nanoseconds{0};
    video_keyframes_.clear();
    io_interrupted_.store(false, std::memory_order_relaxed);
    std::fill(std::begin(has_kind_), std::end(has_kind_), false);
  }

  const ContainerInfo& info() const noexcept { return info_; }
  const ReaderStats& stats() const noexcept { return stats_; }
  const core::KeyframeIndex& video_keyframes() const noexcept { return video_keyframes_; }
  std::uint64_t epoch() const noexcept { return epoch_; }

  void set_abort(bool abort) noexcept { abort_.store(abort, std::memory_order_relaxed); }
  bool aborting() const noexcept { return abort_.load(std::memory_order_relaxed); }
  bool io_interrupted() const noexcept { return io_interrupted_.load(std::memory_order_relaxed); }

 private:
  // libav 的打断回调：返回非 0 让阻塞中的容器 IO 立即返回 AVERROR_EXIT。
  static int interrupt_callback(void* opaque) noexcept {
    const auto* flag = static_cast<std::atomic<bool>*>(opaque);
    return flag->load(std::memory_order_relaxed) ? 1 : 0;
  }

  struct StreamState {
    int index = -1;
    StreamKind kind = StreamKind::video;
    bool active = true;
    Rational time_base{1, 1000};
    VideoCodec video_codec = VideoCodec::h264;
    bool has_video_codec = false;
    BitstreamFormat bitstream_format = BitstreamFormat::annexb;
    bool reanchor_pending = false;
    bool warned_dts_exceeds_pts = false;
    // 容器给出的流起点（流级 time_base 精确转 ns；可能为负或大于 0）。
    std::optional<std::chrono::nanoseconds> start_time;
    std::unique_ptr<TimestampUnwrapper> unwrapper;
    ParameterSetStore parameter_sets;
    std::vector<std::uint8_t> extradata;
  };

  void fill_streams() {
    for (unsigned i = 0; i < format_->nb_streams; ++i) {
      AVStream* stream = format_->streams[i];
      if (stream == nullptr || stream->codecpar == nullptr) {
        continue;
      }
      const AVCodecParameters* parameters = stream->codecpar;
      StreamKind kind;
      if (parameters->codec_type == AVMEDIA_TYPE_VIDEO) {
        // 音频文件内嵌专辑封面（attached_pic）不是有效视频流，不得占据视频轨或污染 origin_。
        if ((stream->disposition & AV_DISPOSITION_ATTACHED_PIC) != 0) {
          continue;
        }
        kind = StreamKind::video;
      } else if (parameters->codec_type == AVMEDIA_TYPE_AUDIO) {
        kind = StreamKind::audio;
      } else if (parameters->codec_type == AVMEDIA_TYPE_SUBTITLE) {
        kind = StreamKind::subtitle;
      } else {
        continue;
      }

      StreamState state;
      state.index = static_cast<int>(i);
      state.kind = kind;
      state.time_base = Rational{stream->time_base.num, stream->time_base.den};
      if (stream->start_time != AV_NOPTS_VALUE) {
        const auto start = to_nanoseconds(stream->start_time, state.time_base);
        if (start.has_value()) {
          state.start_time = start->value;
        }
      }

      StreamInfo info;
      info.stream_index = static_cast<std::uint8_t>(i);
      info.kind = kind;

      const std::string language = dict_value(stream->metadata, "language");
      const std::string title = dict_value(stream->metadata, "title");
      const bool is_default = (stream->disposition & AV_DISPOSITION_DEFAULT) != 0;

      std::chrono::nanoseconds nominal = options_.nominal_interval;
      if (kind == StreamKind::video) {
        info.video.width = static_cast<std::uint32_t>(std::max(parameters->width, 0));
        info.video.height = static_cast<std::uint32_t>(std::max(parameters->height, 0));
        const DisplayOrientation orientation = resolve_stream_orientation(stream);
        info.video.rotation_cw = orientation.rotation_cw;
        info.video.flip_horizontal = orientation.flip_horizontal;
        const auto [sar_num, sar_den] = resolve_stream_sar(format_, stream);
        info.video.sar_num = sar_num;
        info.video.sar_den = sar_den;
        info.video.codec_name = codec_name(parameters->codec_id);
        if (const char* pix_name =
                av_get_pix_fmt_name(static_cast<AVPixelFormat>(parameters->format));
            pix_name != nullptr) {
          info.video.pixel_format_name = pix_name;
        }
        info.video.codec_tag = parameters->codec_tag;
        info.video.language = language;
        info.video.title = title;
        info.video.is_default = is_default;
        info.video.has_alpha = stream_has_alpha(stream);
        info.video.color = extract_av_color_info(
            parameters->color_primaries, parameters->color_trc, parameters->color_space,
            parameters->color_range, static_cast<AVPixelFormat>(parameters->format));
        ExtractedStreamSideData stream_sd =
            extract_coded_side_data(parameters->coded_side_data, parameters->nb_coded_side_data);
        info.video.hdr_metadata = stream_sd.hdr_metadata;
        info.video.dolby_vision = stream_sd.dolby_vision;
        info.video.side_data = std::move(stream_sd.raw_entries);

        state.has_video_codec = parameters->codec_id == AV_CODEC_ID_H264 ||
                                parameters->codec_id == AV_CODEC_ID_HEVC;
        state.video_codec = parameters->codec_id == AV_CODEC_ID_HEVC ? VideoCodec::hevc
                                                                     : VideoCodec::h264;
        if (state.has_video_codec) {
          state.bitstream_format = detect_bitstream_format(parameters, container_format_);
          if (parameters->extradata != nullptr && parameters->extradata_size > 0) {
            state.parameter_sets.parse_extradata(
                std::span<const std::uint8_t>(
                    parameters->extradata,
                    static_cast<std::size_t>(parameters->extradata_size)),
                state.video_codec);
          }
        } else {
          // 非 H.264/HEVC 视频码流（AV1/VP9/VP8/MJPEG/MPEG-4/MPEG-2/WMV/VVC/GIF 等）按完整包透传。
          state.bitstream_format = BitstreamFormat::raw_packet;
        }
        info.video.bitstream_format = state.bitstream_format;
        if (parameters->extradata != nullptr && parameters->extradata_size > 0) {
          state.extradata.assign(parameters->extradata,
                                 parameters->extradata + parameters->extradata_size);
        }
        if (nominal.count() == 0) {
          nominal = rational_to_nanoseconds(stream->avg_frame_rate);
        }
        const AVRational rate = (stream->avg_frame_rate.num > 0 && stream->avg_frame_rate.den > 0)
                                    ? stream->avg_frame_rate
                                    : stream->r_frame_rate;
        if (rate.num > 0 && rate.den > 0) {
          info.video.fps_num = static_cast<std::uint32_t>(rate.num);
          info.video.fps_den = static_cast<std::uint32_t>(rate.den);
        }
      } else if (kind == StreamKind::audio) {
        info.audio.sample_rate =
            static_cast<std::uint32_t>(std::max(parameters->sample_rate, 0));
        info.audio.channel_count =
            static_cast<std::uint32_t>(std::max(parameters->ch_layout.nb_channels, 0));
        info.audio.channel_layout = extract_channel_layout(parameters->ch_layout);
        info.audio.bit_rate =
            parameters->bit_rate > 0
                ? static_cast<std::uint32_t>(std::min<std::int64_t>(
                      parameters->bit_rate, std::numeric_limits<std::uint32_t>::max()))
                : 0U;
        info.audio.block_align =
            parameters->block_align > 0 ? static_cast<std::uint32_t>(parameters->block_align) : 0U;
        info.audio.bits_per_coded_sample =
            parameters->bits_per_coded_sample > 0
                ? static_cast<std::uint32_t>(parameters->bits_per_coded_sample)
                : 0U;
        info.audio.codec_name = codec_name(parameters->codec_id);
        info.audio.language = language;
        info.audio.title = title;
        info.audio.is_default = is_default;
        if (parameters->extradata != nullptr && parameters->extradata_size > 0) {
          state.extradata.assign(parameters->extradata,
                                 parameters->extradata + parameters->extradata_size);
        }
        info.audio.frame_duration = audio_frame_duration(parameters);
        info.audio.initial_padding = std::max(parameters->initial_padding, 0);
        info.audio.trailing_padding = std::max(parameters->trailing_padding, 0);
        info.audio.seek_preroll = std::max(parameters->seek_preroll, 0);
        if (nominal.count() == 0) {
          nominal = info.audio.frame_duration;
        }
      } else {
        info.subtitle.codec_name = codec_name(parameters->codec_id);
        info.subtitle.language = language;
        info.subtitle.title = title;
        info.subtitle.is_default = is_default;
        state.bitstream_format = BitstreamFormat::raw_packet;
        if (parameters->extradata != nullptr && parameters->extradata_size > 0) {
          state.extradata.assign(parameters->extradata,
                                 parameters->extradata + parameters->extradata_size);
        }
      }

      TimestampUnwrapperConfig config;
      config.time_base = state.time_base;
      config.wrap_bits = options_.wrap_bits;
      config.nominal_interval = nominal;
      // 64 位文件容器（MP4/MKV/MOV 等）可能包含数秒级 VFR 静止帧或音频静音空洞，
      // 不应按 1s 阈值误判不连续而压扁 PTS/DTS；回退（raw_delta < 0）仍会触发重基。
      if (config.wrap_bits == 0 || config.wrap_bits >= 64) {
        config.discontinuity_threshold = std::chrono::hours{24};
      }
      state.unwrapper = std::make_unique<TimestampUnwrapper>(config);

      streams_.push_back(std::move(state));
      info_.streams.push_back(std::move(info));

      const auto public_index = static_cast<std::uint8_t>(i);
      if (kind == StreamKind::video) {
        if (options_.selected_video_stream.has_value() &&
            *options_.selected_video_stream == public_index) {
          info_.video_stream_index = public_index;
        } else if (!info_.video_stream_index.has_value()) {
          info_.video_stream_index = public_index;
        }
      } else if (kind == StreamKind::audio) {
        info_.audio_stream_indices.push_back(public_index);
        if (options_.selected_audio_stream.has_value() &&
            *options_.selected_audio_stream == public_index) {
          info_.audio_stream_index = public_index;
        } else if (!info_.audio_stream_index.has_value()) {
          info_.audio_stream_index = public_index;
        }
      } else if (kind == StreamKind::subtitle) {
        info_.subtitle_stream_indices.push_back(public_index);
        if (options_.selected_subtitle_stream.has_value() &&
            *options_.selected_subtitle_stream == public_index) {
          info_.subtitle_stream_index = public_index;
        } else if (!info_.subtitle_stream_index.has_value()) {
          info_.subtitle_stream_index = public_index;
        }
      }
    }

    // 全部流写入 streams_ 后再绑定指向 state.extradata / state.parameter_sets 的 span 视图，
    // 防止 vector 扩容重分配导致 span 悬空。
    for (std::size_t idx = 0; idx < streams_.size(); ++idx) {
      const StreamState& state = streams_[idx];
      StreamInfo& info = info_.streams[idx];
      if (state.kind == StreamKind::video) {
        info.video.parameter_sets = state.parameter_sets.sets();
        if (!state.extradata.empty()) {
          info.video.extradata =
              std::span<const std::uint8_t>(state.extradata.data(), state.extradata.size());
        }
      } else if (state.kind == StreamKind::audio) {
        if (!state.extradata.empty()) {
          info.audio.parameter_sets.emplace_back(state.extradata.data(), state.extradata.size());
        }
      } else if (state.kind == StreamKind::subtitle) {
        if (!state.extradata.empty()) {
          info.subtitle.extradata =
              std::span<const std::uint8_t>(state.extradata.data(), state.extradata.size());
        }
      }
    }
  }

  // 从容器内存索引表（如 MP4 stss）零 IO 提取主视频流关键帧时间戳，供同 GOP 前向续解判定。
  void fill_video_keyframes() {
    video_keyframes_.clear();
    if (format_ == nullptr || !info_.video_stream_index.has_value()) {
      return;
    }
    const unsigned stream_idx = info_.video_stream_index.value();
    if (stream_idx >= format_->nb_streams || format_->streams[stream_idx] == nullptr) {
      return;
    }
    AVStream* stream = format_->streams[stream_idx];
    const Rational tb{stream->time_base.num, stream->time_base.den};
    if (tb.num <= 0 || tb.den <= 0) {
      return;
    }
    const int count = avformat_index_get_entries_count(stream);
    if (count <= 0) {
      return;
    }
    std::vector<core::Keyframe> keyframes;
    keyframes.reserve(static_cast<std::size_t>(std::min(count, 4096)));
    for (int i = 0; i < count; ++i) {
      const AVIndexEntry* entry = avformat_index_get_entry(stream, i);
      if (entry == nullptr || (entry->flags & AVINDEX_KEYFRAME) == 0 ||
          entry->timestamp == AV_NOPTS_VALUE) {
        continue;
      }
      const auto ts = to_nanoseconds(entry->timestamp, tb);
      if (!ts.has_value()) {
        continue;
      }
      keyframes.push_back(core::Keyframe{ts->value - origin_,
                                         entry->pos >= 0 ? static_cast<std::uint64_t>(entry->pos)
                                                         : 0ULL});
    }
    video_keyframes_.assign(std::move(keyframes));
  }

  // 素材时间轴零点：容器真实呈现起点（流级 time_base 精确纳秒）。
  // - 存在非负流起点时取最早非负值：正起点容器（如 MPEG-TS）归一化到 0，同时避免音频 AAC priming
  //   的负 start_time 把 origin_ 拉成负数导致视频首帧被顶成正偏移；
  // - 所有有效流起点均为负（纯 priming 音频等）时保持 0，交由 skip_samples / DISCARD 裁剪负预滚；
  // - 仅当所有流起点均缺失时，退回 format->start_time（仅采纳正值）。
  std::chrono::nanoseconds resolve_origin() const noexcept {
    bool any_stream_start = false;
    std::optional<std::chrono::nanoseconds> earliest_non_neg;
    for (const StreamState& state : streams_) {
      if (!state.start_time.has_value()) {
        continue;
      }
      any_stream_start = true;
      if (state.start_time->count() >= 0 &&
          (!earliest_non_neg.has_value() || *state.start_time < *earliest_non_neg)) {
        earliest_non_neg = state.start_time;
      }
    }
    if (earliest_non_neg.has_value()) {
      return *earliest_non_neg;
    }
    if (any_stream_start) {
      return std::chrono::nanoseconds{0};
    }
    if (format_ != nullptr && format_->start_time != AV_NOPTS_VALUE && format_->start_time > 0) {
      return std::chrono::nanoseconds{
          av_rescale(format_->start_time, 1'000'000'000, AV_TIME_BASE)};
    }
    return std::chrono::nanoseconds{0};
  }

  // 比特流布局以流级 extradata 为准：avcC/hvcC 以版本号 1 开头，
  // 带内参数集则以起始码开头。两者都不是时退回容器名推断。
  static BitstreamFormat detect_bitstream_format(const AVCodecParameters* parameters,
                                                 BitstreamFormat fallback) noexcept {
    const std::uint8_t* extradata = parameters->extradata;
    const int size = parameters->extradata_size;
    if (extradata == nullptr || size <= 0) {
      return fallback;
    }
    if (extradata[0] == 1) {
      return BitstreamFormat::avcc;
    }
    if (size >= 3 && extradata[0] == 0 && extradata[1] == 0 &&
        (extradata[2] == 1 || (extradata[2] == 0 && size >= 4 && extradata[3] == 1))) {
      return BitstreamFormat::annexb;
    }
    return fallback;
  }

  static std::string codec_name(AVCodecID codec) {
    const char* name = avcodec_get_name(codec);
    return name != nullptr ? std::string(name) : std::string{};
  }

  static std::chrono::nanoseconds audio_frame_duration(
      const AVCodecParameters* parameters) noexcept {
    int samples = parameters->frame_size;
    if (samples <= 0 && parameters->codec_id == AV_CODEC_ID_AAC) {
      samples = 1024;
    }
    if (samples <= 0 || parameters->sample_rate <= 0) {
      return std::chrono::nanoseconds{0};
    }
    return std::chrono::nanoseconds{std::int64_t{samples} * 1'000'000'000 /
                                    parameters->sample_rate};
  }

  StreamState* find_state(int stream_index) noexcept {
    for (auto& state : streams_) {
      if (state.index == stream_index) {
        return &state;
      }
    }
    return nullptr;
  }

  void enqueue(AVPacket* native) {
    StreamState* state = find_state(native->stream_index);
    if (state == nullptr || !state->active) {
      ++stats_.packets_skipped;
      return;
    }
    auto adopted = adopt_native_packet(native);
    if (!adopted) {
      return;  // flush 占位包等空负载：不进入数据面
    }

    EncodedPacket packet = std::move(adopted.value());
    packet.stream_index = static_cast<std::uint8_t>(state->index);
    packet.kind = state->kind;
    packet.is_key_frame = (native->flags & AV_PKT_FLAG_KEY) != 0;
    packet.is_discard = (native->flags & AV_PKT_FLAG_DISCARD) != 0;
    packet.bitstream_format = state->bitstream_format;

    std::int64_t raw_dts = native->dts != AV_NOPTS_VALUE ? native->dts : native->pts;
    if (raw_dts == AV_NOPTS_VALUE) {
      raw_dts = 0;
    }

    // 首包及 seek/flush 后首包均按同一 origin_ 锚定 DTS，保证 packet.dts 与 packet.pts 同坐标系：
    // 无 B 帧时逐纳秒相等，B 帧预滚保留负 DTS（不人为制造 dts > pts），
    // 且先 seek 后首读不会残留 reanchor_pending。
    if (!state->unwrapper->started() || state->reanchor_pending) {
      state->reanchor_pending = false;
      state->unwrapper->anchor(raw_dts, origin_);
      packet.dts = state->unwrapper->last_output();
    } else {
      const UnwrappedTimestamp unwrapped = state->unwrapper->unwrap(raw_dts);
      packet.dts = unwrapped.value;
      if (unwrapped.discontinuity) {
        ++stats_.discontinuities;
        options_.tracer.logf(core::LogLevel::warn, core::TraceContext{},
                             "stream %d: timestamp discontinuity at raw dts %lld",
                             state->index, static_cast<long long>(raw_dts));
      }
    }

    if (native->pts != AV_NOPTS_VALUE) {
      // 在与 DTS 相同的展开坐标系内换算 PTS，避免重复 DTS、回绕或不连续重基时人为制造 dts > pts，
      // 同时如实保留源流自带的负 composition offset（native->pts < native->dts）。
      const auto pts = state->unwrapper->unwrap_pts(native->pts);
      packet.pts = pts.has_value() ? *pts : packet.dts;
    } else {
      packet.pts = packet.dts;
    }
    if (packet.dts > packet.pts) {
      ++stats_.dts_exceeds_pts;
      if (!state->warned_dts_exceeds_pts) {
        state->warned_dts_exceeds_pts = true;
        options_.tracer.logf(core::LogLevel::warn, core::TraceContext{},
                             "stream %d: packet dts (%lld ns) exceeds pts (%lld ns); "
                             "downstream decoders will ignore invalid dts",
                             state->index, static_cast<long long>(packet.dts.count()),
                             static_cast<long long>(packet.pts.count()));
      }
    }
    // 负 pts 合法：B 帧的解码顺序可早于呈现起点，编辑列表也允许素材在时间轴
    // 零点之前保留预滚样本；截断为 0 会改变帧的真实位置。

    // 无 extradata 的流：首个关键帧内提取参数集，并标记偏移供解码器使用。
    if (state->kind == StreamKind::video && state->has_video_codec &&
        state->parameter_sets.empty() && state->bitstream_format == BitstreamFormat::annexb &&
        packet.is_key_frame) {
      const auto scan = state->parameter_sets.scan_annexb(packet.data, state->video_codec);
      if (scan.found) {
        packet.contains_parameter_sets = true;
        packet.parameter_sets_offset = scan.offset;
      }
    }

    const auto index = static_cast<std::size_t>(state->kind);
    queue_bytes_[index] += packet_footprint(packet);
    queues_[index].push_back(std::move(packet));
  }

  EncodedPacket pop(StreamKind kind) {
    const auto index = static_cast<std::size_t>(kind);
    EncodedPacket packet = std::move(queues_[index].front());
    queues_[index].pop_front();
    queue_bytes_[index] -= packet_footprint(packet);
    last_delivered_[index] = packet.pts;
    return packet;
  }

  // 真实容器跳转：清空全部缓冲并递增 epoch，下游必须重置解码器。
  core::Status reposition(std::chrono::nanoseconds timeline_ts) {
    if (webp_reader_ != nullptr) {
      const core::Status st = webp_reader_->seek(timeline_ts);
      if (!st.ok()) {
        return st;
      }
      clear_queues();
      eof_ = false;
      io_interrupted_.store(false, std::memory_order_relaxed);
      ++stats_.seek_count;
      ++epoch_;
      reset_delivered_positions();
      return {};
    }
    if (format_ == nullptr) {
      return core::ErrorCode::container_seek_failed;
    }
    // FFmpeg apng 解复用器不支持按时间安全跳转（且后续帧依赖第 0 帧画布状态）：
    // 通过重新打开文件精确复位到第 0 帧关键帧，保留已绑定的 streams_ 与 extradata 视图。
    if (is_apng_ && !opened_path_.empty()) {
      AVFormatContext* reopened = nullptr;
      int res = avformat_open_input(&reopened, opened_path_.c_str(), nullptr, nullptr);
      if (res < 0) {
        log_error("avformat_open_input(apng_seek)", res);
        return core::ErrorCode::container_seek_failed;
      }
      reopened->interrupt_callback.callback = &Impl::interrupt_callback;
      reopened->interrupt_callback.opaque = &abort_;
      res = avformat_find_stream_info(reopened, nullptr);
      if (res < 0) {
        avformat_close_input(&reopened);
        log_error("avformat_find_stream_info(apng_seek)", res);
        return core::ErrorCode::container_seek_failed;
      }
      for (const StreamState& state : streams_) {
        if (!state.active && reopened->streams != nullptr &&
            static_cast<unsigned>(state.index) < reopened->nb_streams) {
          reopened->streams[state.index]->discard = AVDISCARD_ALL;
        }
      }
      avformat_close_input(&format_);
      format_ = reopened;
      clear_queues();
      eof_ = false;
      io_interrupted_.store(false, std::memory_order_relaxed);
      ++stats_.seek_count;
      ++epoch_;
      reset_delivered_positions();
      for (auto& state : streams_) {
        state.reanchor_pending = true;
      }
      return {};
    }
    // timeline_ts 是素材时间轴时刻（0 = 素材呈现起点），容器定位要叠加起点偏移。
    // 叠加 +1ms 容差抵消 ns ↔ AV_TIME_BASE(1e6) 换算截断（避免精准 seek 到关键帧
    // 边界时因不足 1us 的舍入误差被 AVSEEK_FLAG_BACKWARD 错退回上一个 GOP）；
    // 若因此或因 DTS < PTS 落到下一 GOP 开头，由 ClipDecoder 的单次前关键帧回退兜底。
    const std::chrono::nanoseconds container_ts =
        timeline_ts + origin_ + std::chrono::milliseconds(1);
    const std::int64_t target = av_rescale_q(container_ts.count(),
                                             AVRational{1, 1'000'000'000},
                                             AV_TIME_BASE_Q);
    int result = -1;
    // 定位到素材起点（timeline_ts <= 0）时，优先用 avformat_seek_file 落回流首包：
    // 1) 含负 PTS Edit List 预滚关键帧（AV_PKT_FLAG_DISCARD）的 MP4，常规 av_seek_frame(0) 会跳过
    //    DISCARD 索引项直接跳到下一关键帧导致片头黑屏；
    // 2) 首包非关键帧的脏 MP4（stss 在片头无索引），av_seek_frame(0) 会报找不到索引失败；
    // 3) 非零起点 MPEG-TS（如 h265.ts，首包 DTS < PTS == origin_），av_seek_frame(origin_+1ms)
    //    的二分搜索可能越过首个 IDR 落到后续非关键帧导致全片黑屏。
    if (timeline_ts <= std::chrono::nanoseconds::zero()) {
      // 注意：不可传入 INT64_MIN 作为 target ts（INT64_MIN == AV_NOPTS_VALUE，会导致 mpegts 等
      // 无 read_seek2 的 demuxer 拒绝 seek）。用早于 0 的有限值（如 -10s）配合 min_ts=INT64_MIN
      // 可确保 MP4 负 PTS Edit List 预滚帧与非零起点 MPEG-TS 首包 IDR 均准确落回流首包。
      const std::int64_t start_ts = std::min<std::int64_t>(0, target) - 10LL * AV_TIME_BASE;
      result = avformat_seek_file(format_, -1, std::numeric_limits<std::int64_t>::min(),
                                  start_ts, target,
                                  AVSEEK_FLAG_BACKWARD | AVSEEK_FLAG_ANY);
    }
    if (result < 0) {
      result = av_seek_frame(format_, -1, target, AVSEEK_FLAG_BACKWARD);
    }
    if (result < 0 && timeline_ts <= std::chrono::nanoseconds::zero()) {
      result = av_seek_frame(format_, -1, target, AVSEEK_FLAG_BACKWARD | AVSEEK_FLAG_ANY);
    }
    if (result < 0) {
      if (result == AVERROR_EXIT) {
        return core::ErrorCode::cancelled;
      }
      log_error("av_seek_frame", result);
      return core::ErrorCode::container_seek_failed;
    }
    clear_queues();
    eof_ = false;
    io_interrupted_.store(false, std::memory_order_relaxed);
    ++stats_.seek_count;
    ++epoch_;
    reset_delivered_positions();
    for (auto& state : streams_) {
      state.reanchor_pending = true;
    }
    return {};
  }

  void reset_delivered_positions() noexcept { last_delivered_.fill(std::nullopt); }

  std::size_t queued_bytes() const noexcept {
    return queue_bytes_[0] + queue_bytes_[1] + queue_bytes_[2] + queue_bytes_[3];
  }

  void clear_queues() noexcept {
    for (auto& queue : queues_) {
      queue.clear();
    }
    queue_bytes_.fill(0);
  }

  void log_error(const char* operation, int error) const {
    options_.tracer.logf(core::LogLevel::error, core::TraceContext{}, "container: %s failed: %s",
                         operation, error_text(error).c_str());
  }

  ReaderOptions options_;
  AVFormatContext* format_ = nullptr;
  std::unique_ptr<AnimatedWebPReader> webp_reader_;
  std::string opened_path_;
  bool is_apng_ = false;
  ContainerInfo info_;
  std::vector<StreamState> streams_;
  std::array<std::deque<EncodedPacket>, kKindCount> queues_;
  std::array<std::size_t, kKindCount> queue_bytes_{};
  // 每类最近一次交付包的呈现时间；用于判断前向定位能否直接续读。
  std::array<std::optional<std::chrono::nanoseconds>, kKindCount> last_delivered_{};
  std::array<bool, kKindCount> has_kind_{};
  // 由容器名推断的兜底格式；视频流会再按 extradata 实际内容覆盖。
  BitstreamFormat container_format_ = BitstreamFormat::annexb;
  bool eof_ = false;
  ReaderStats stats_;
  std::uint64_t epoch_ = 0;
  // 素材时间轴零点在容器时间轴上的位置（ns）；对外包时间戳统一减去该值。
  std::chrono::nanoseconds origin_{0};
  core::KeyframeIndex video_keyframes_;
  // 打断标志：由 EpochBarrier 在定位前置位，可跨线程读写。
  std::atomic<bool> abort_{false};
  std::atomic<bool> io_interrupted_{false};
};

MediaStreamReader::MediaStreamReader(ReaderOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

MediaStreamReader::~MediaStreamReader() = default;

core::Expected<ContainerInfo> MediaStreamReader::open(const std::string& path) {
  return impl_->open(path);
}

core::Status MediaStreamReader::seek(std::chrono::nanoseconds timeline_ts) {
  return impl_->seek(timeline_ts);
}

core::Expected<SeekOutcome> MediaStreamReader::seek(std::chrono::nanoseconds timeline_ts,
                                                    SeekOptions options) {
  return impl_->seek(timeline_ts, options);
}

core::Task<core::Expected<EncodedPacket>> MediaStreamReader::next_packet(StreamKind kind) {
  co_return impl_->next_packet(kind);
}

core::Status MediaStreamReader::flush() { return impl_->flush(); }

void MediaStreamReader::set_abort(bool abort) noexcept { impl_->set_abort(abort); }

bool MediaStreamReader::aborting() const noexcept { return impl_->aborting(); }

void MediaStreamReader::close() noexcept { impl_->close(); }

const ContainerInfo& MediaStreamReader::info() const noexcept { return impl_->info(); }

const ReaderStats& MediaStreamReader::stats() const noexcept { return impl_->stats(); }

const core::KeyframeIndex& MediaStreamReader::video_keyframes() const noexcept {
  return impl_->video_keyframes();
}

std::uint64_t MediaStreamReader::epoch() const noexcept { return impl_->epoch(); }

bool MediaStreamReader::io_interrupted() const noexcept { return impl_->io_interrupted(); }

}  // namespace yacut::ffmpeg
