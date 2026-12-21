// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/ffmpeg/muxer.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <optional>
#include <string>
#include <utility>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/codec_id.h>
#include <libavcodec/packet.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/mathematics.h>
#include <libavutil/pixfmt.h>
}

#include "yacut/core/color_math.hpp"
#include "yacut/ffmpeg/color_mapping.hpp"
#include "yacut/ffmpeg/ffmpeg_common.hpp"

namespace yacut::ffmpeg {
namespace {

constexpr std::int32_t kAacFrameSamples = 1024;
constexpr std::int32_t kMp3FrameSamples = 1152;

// AAC-LC 采样率索引表（ISO/IEC 14496-3）。
int aac_frequency_index(std::uint32_t sample_rate) noexcept {
  static constexpr std::array<std::uint32_t, 13> kRates{
      96000, 88200, 64000, 48000, 44100, 32000, 24000,
      22050, 16000, 12000, 11025, 8000,  7350};
  for (std::size_t i = 0; i < kRates.size(); ++i) {
    if (kRates[i] == sample_rate) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

// 缺少 AudioSpecificConfig 时按 AAC-LC 合成最小 ASC。
bool build_aac_asc(std::uint32_t sample_rate, std::uint32_t channel_count,
                   std::vector<std::uint8_t>& out) {
  const int index = aac_frequency_index(sample_rate);
  if (index < 0 || channel_count == 0 || channel_count == 7 || channel_count > 8) {
    return false;
  }
  const std::uint32_t channel_config = (channel_count == 8) ? 7U : channel_count;
  const std::uint16_t asc = static_cast<std::uint16_t>(
      (2U << 11) | (static_cast<std::uint16_t>(index) << 7) |
      (static_cast<std::uint16_t>(channel_config) << 3));
  out = {static_cast<std::uint8_t>(asc >> 8), static_cast<std::uint8_t>(asc & 0xFF)};
  return true;
}

int frame_samples_from_duration(std::chrono::nanoseconds frame_duration,
                                std::uint32_t sample_rate) noexcept {
  if (frame_duration.count() <= 0 || sample_rate == 0) {
    return 0;
  }
  const double samples =
      static_cast<double>(frame_duration.count()) * static_cast<double>(sample_rate) /
      static_cast<double>(kNanosecondsPerSecond);
  return static_cast<int>(std::llround(samples));
}

// 参数集按 AnnexB 拼接为 extradata；libavformat 在写头时按容器要求转成
// avcC / hvcC。空参数集返回空缓冲，由调用方决定是否允许。
std::vector<std::uint8_t> build_annexb_extradata(
    const std::vector<std::span<const std::uint8_t>>& parameter_sets) {
  std::size_t total = 0;
  for (const auto& set : parameter_sets) {
    total += 4 + set.size();
  }
  std::vector<std::uint8_t> bytes;
  bytes.reserve(total);
  for (const auto& set : parameter_sets) {
    bytes.insert(bytes.end(), {0x00, 0x00, 0x00, 0x01});
    bytes.insert(bytes.end(), set.begin(), set.end());
  }
  return bytes;
}

bool attach_extradata(AVCodecParameters* parameters, std::span<const std::uint8_t> bytes) {
  if (bytes.empty()) {
    return true;
  }
  auto* buffer = static_cast<std::uint8_t*>(
      av_mallocz(bytes.size() + AV_INPUT_BUFFER_PADDING_SIZE));
  if (buffer == nullptr) {
    return false;
  }
  std::memcpy(buffer, bytes.data(), bytes.size());
  parameters->extradata = buffer;
  parameters->extradata_size = static_cast<int>(bytes.size());
  return true;
}

AVCodecID video_codec_id(hal::VideoCodec codec) noexcept {
  switch (codec) {
    case hal::VideoCodec::h264:
      return AV_CODEC_ID_H264;
    case hal::VideoCodec::hevc:
      return AV_CODEC_ID_HEVC;
    case hal::VideoCodec::av1:
      return AV_CODEC_ID_AV1;
    case hal::VideoCodec::vp9:
      return AV_CODEC_ID_VP9;
    case hal::VideoCodec::prores:
      return AV_CODEC_ID_PRORES;
  }
  return AV_CODEC_ID_NONE;
}

std::uint32_t prores_codec_tag(hal::VideoProfile profile) noexcept {
  switch (profile) {
    case hal::VideoProfile::prores_proxy:
      return MKTAG('a', 'p', 'c', 'o');
    case hal::VideoProfile::prores_lt:
      return MKTAG('a', 'p', 'c', 's');
    case hal::VideoProfile::prores_422_hq:
      return MKTAG('a', 'p', 'c', 'h');
    case hal::VideoProfile::prores_4444:
      return MKTAG('a', 'p', '4', 'h');
    case hal::VideoProfile::prores_4444_xq:
      return MKTAG('a', 'p', '4', 'x');
    case hal::VideoProfile::prores_422:
    case hal::VideoProfile::auto_select:
    default:
      return MKTAG('a', 'p', 'c', 'n');
  }
}

AVPixelFormat pixel_format(hal::BitDepth depth) noexcept {
  return depth == hal::BitDepth::bit10 ? AV_PIX_FMT_YUV420P10LE : AV_PIX_FMT_YUV420P;
}

AVCodecID audio_codec_id(hal::AudioCodec codec) noexcept {
  switch (codec) {
    case hal::AudioCodec::aac:
      return AV_CODEC_ID_AAC;
    case hal::AudioCodec::mp3:
      return AV_CODEC_ID_MP3;
    case hal::AudioCodec::flac:
      return AV_CODEC_ID_FLAC;
    case hal::AudioCodec::opus:
      return AV_CODEC_ID_OPUS;
    case hal::AudioCodec::alac:
      return AV_CODEC_ID_ALAC;
    case hal::AudioCodec::pcm_s16le:
      return AV_CODEC_ID_PCM_S16LE;
    case hal::AudioCodec::pcm_f32le:
      return AV_CODEC_ID_PCM_F32LE;
  }
  return AV_CODEC_ID_NONE;
}

AVCodecID subtitle_codec_id(hal::SubtitleCodec codec) noexcept {
  switch (codec) {
    case hal::SubtitleCodec::mov_text:
      return AV_CODEC_ID_MOV_TEXT;
    case hal::SubtitleCodec::subrip:
      return AV_CODEC_ID_SUBRIP;
    case hal::SubtitleCodec::ass:
      return AV_CODEC_ID_ASS;
    case hal::SubtitleCodec::webvtt:
      return AV_CODEC_ID_WEBVTT;
  }
  return AV_CODEC_ID_NONE;
}

// 3GPP Timed Text (tx3g / mov_text) 最小默认样本描述盒（居中底部、18pt 白字 Serif）。
constexpr std::array<std::uint8_t, 48> kDefaultMovTextExtradata = {
    0x00, 0x00, 0x00, 0x00,  // displayFlags
    0x01, 0xFF,              // horizontalJustification (center), verticalJustification (bottom)
    0x00, 0x00, 0x00, 0x00,  // backgroundColorRgba
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,  // defaultTextBox
    0x00, 0x00, 0x00, 0x00,  // startChar, endChar
    0x00, 0x01,              // fontID = 1
    0x00, 0x12,              // faceStyleFlags = 0, fontSize = 18
    0xFF, 0xFF, 0xFF, 0xFF,  // textColorRgba (white)
    0x00, 0x00, 0x00, 0x12,  // ftab box size = 18
    'f',  't',  'a',  'b',   // ftab
    0x00, 0x01,              // entryCount = 1
    0x00, 0x01,              // fontID = 1
    0x05,                    // fontNameLength = 5
    'S',  'e',  'r',  'i',  'f',
};

std::string to_mux_language_tag(std::string_view tag) {
  if (tag.empty()) {
    return {};
  }
  const std::size_t sep = tag.find_first_of("-_");
  const std::string_view primary = (sep == std::string_view::npos) ? tag : tag.substr(0, sep);
  std::string lower(primary);
  for (char& ch : lower) {
    if (ch >= 'A' && ch <= 'Z') {
      ch = static_cast<char>(ch - 'A' + 'a');
    }
  }
  // 完整 ISO-639-1 → ISO-639-2/T 映射表（184 项，按 2 字母键升序排列以便二分查找）。
  using LangEntry = std::pair<std::string_view, std::string_view>;
  static constexpr std::array<LangEntry, 184> kIso639Map = {{
      {"aa", "aar"}, {"ab", "abk"}, {"ae", "ave"}, {"af", "afr"}, {"ak", "aka"}, {"am", "amh"},
      {"an", "arg"}, {"ar", "ara"}, {"as", "asm"}, {"av", "ava"}, {"ay", "aym"}, {"az", "aze"},
      {"ba", "bak"}, {"be", "bel"}, {"bg", "bul"}, {"bh", "bih"}, {"bi", "bis"}, {"bm", "bam"},
      {"bn", "ben"}, {"bo", "bod"}, {"br", "bre"}, {"bs", "bos"}, {"ca", "cat"}, {"ce", "che"},
      {"ch", "cha"}, {"co", "cos"}, {"cr", "cre"}, {"cs", "ces"}, {"cu", "chu"}, {"cv", "chv"},
      {"cy", "cym"}, {"da", "dan"}, {"de", "deu"}, {"dv", "div"}, {"dz", "dzo"}, {"ee", "ewe"},
      {"el", "ell"}, {"en", "eng"}, {"eo", "epo"}, {"es", "spa"}, {"et", "est"}, {"eu", "eus"},
      {"fa", "fas"}, {"ff", "ful"}, {"fi", "fin"}, {"fj", "fij"}, {"fo", "fao"}, {"fr", "fra"},
      {"fy", "fry"}, {"ga", "gle"}, {"gd", "gla"}, {"gl", "glg"}, {"gn", "grn"}, {"gu", "guj"},
      {"gv", "glv"}, {"ha", "hau"}, {"he", "heb"}, {"hi", "hin"}, {"ho", "hmo"}, {"hr", "hrv"},
      {"ht", "hat"}, {"hu", "hun"}, {"hy", "hye"}, {"hz", "her"}, {"ia", "ina"}, {"id", "ind"},
      {"ie", "ile"}, {"ig", "ibo"}, {"ii", "iii"}, {"ik", "ipk"}, {"io", "ido"}, {"is", "isl"},
      {"it", "ita"}, {"iu", "iku"}, {"ja", "jpn"}, {"jv", "jav"}, {"ka", "kat"}, {"kg", "kon"},
      {"ki", "kik"}, {"kj", "kua"}, {"kk", "kaz"}, {"kl", "kal"}, {"km", "khm"}, {"kn", "kan"},
      {"ko", "kor"}, {"kr", "kau"}, {"ks", "kas"}, {"ku", "kur"}, {"kv", "kom"}, {"kw", "cor"},
      {"ky", "kir"}, {"la", "lat"}, {"lb", "ltz"}, {"lg", "lug"}, {"li", "lim"}, {"ln", "lin"},
      {"lo", "lao"}, {"lt", "lit"}, {"lu", "lub"}, {"lv", "lav"}, {"mg", "mlg"}, {"mh", "mah"},
      {"mi", "mri"}, {"mk", "mkd"}, {"ml", "mal"}, {"mn", "mon"}, {"mr", "mar"}, {"ms", "msa"},
      {"mt", "mlt"}, {"my", "mya"}, {"na", "nau"}, {"nb", "nob"}, {"nd", "nde"}, {"ne", "nep"},
      {"ng", "ndo"}, {"nl", "nld"}, {"nn", "nno"}, {"no", "nor"}, {"nr", "nbl"}, {"nv", "nav"},
      {"ny", "nya"}, {"oc", "oci"}, {"oj", "oji"}, {"om", "orm"}, {"or", "ori"}, {"os", "oss"},
      {"pa", "pan"}, {"pi", "pli"}, {"pl", "pol"}, {"ps", "pus"}, {"pt", "por"}, {"qu", "que"},
      {"rm", "roh"}, {"rn", "run"}, {"ro", "ron"}, {"ru", "rus"}, {"rw", "kin"}, {"sa", "san"},
      {"sc", "srd"}, {"sd", "snd"}, {"se", "sme"}, {"sg", "sag"}, {"si", "sin"}, {"sk", "slk"},
      {"sl", "slv"}, {"sm", "smo"}, {"sn", "sna"}, {"so", "som"}, {"sq", "sqi"}, {"sr", "srp"},
      {"ss", "ssw"}, {"st", "sot"}, {"su", "sun"}, {"sv", "swe"}, {"sw", "swa"}, {"ta", "tam"},
      {"te", "tel"}, {"tg", "tgk"}, {"th", "tha"}, {"ti", "tir"}, {"tk", "tuk"}, {"tl", "tgl"},
      {"tn", "tsn"}, {"to", "ton"}, {"tr", "tur"}, {"ts", "tso"}, {"tt", "tat"}, {"tw", "twi"},
      {"ty", "tah"}, {"ug", "uig"}, {"uk", "ukr"}, {"ur", "urd"}, {"uz", "uzb"}, {"ve", "ven"},
      {"vi", "vie"}, {"vo", "vol"}, {"wa", "wln"}, {"wo", "wol"}, {"xh", "xho"}, {"yi", "yid"},
      {"yo", "yor"}, {"za", "zha"}, {"zh", "zho"}, {"zu", "zul"},
  }};
  if (lower.size() == 2U) {
    const auto it = std::lower_bound(
        kIso639Map.begin(), kIso639Map.end(), std::string_view(lower),
        [](const LangEntry& entry, std::string_view key) { return entry.first < key; });
    if (it != kIso639Map.end() && it->first == lower) {
      return std::string(it->second);
    }
  }
  return normalize_language_tag(lower);
}

std::string normalize_bcp47_tag(std::string_view tag) {
  std::string out(tag);
  std::replace(out.begin(), out.end(), '_', '-');
  return out;
}

// 视频时间基取 1/fps，由帧时长反推；无效帧时长退化为 1/30。
AVRational video_time_base(std::chrono::nanoseconds frame_duration) noexcept {
  if (frame_duration.count() <= 0) {
    return AVRational{1, 30};
  }
  const double fps = static_cast<double>(kNanosecondsPerSecond) /
                     static_cast<double>(frame_duration.count());
  const auto rounded = static_cast<int>(std::llround(fps));
  return AVRational{1, std::max(1, rounded)};
}

std::int64_t rescale_to(const AVRational& target, std::chrono::nanoseconds value) noexcept {
  return av_rescale_q(value.count(), kNanosecondsTimeBase, target);
}

// 把 4 字节长度前缀就地改写为起始码（00 00 00 01）。
// 两种布局的每个 NALU 位置完全一致，因此不需要搬移数据；
// 返回 false 表示数据并非合法的长度前缀序列，调用方不得写出该包。
bool length_prefixed_to_annexb(std::uint8_t* data, std::size_t size) noexcept {
  std::size_t position = 0;
  while (position < size) {
    if (size - position < 4) {
      return false;
    }
    const std::size_t length = (static_cast<std::size_t>(data[position]) << 24) |
                               (static_cast<std::size_t>(data[position + 1]) << 16) |
                               (static_cast<std::size_t>(data[position + 2]) << 8) |
                               static_cast<std::size_t>(data[position + 3]);
    position += 4;
    if (length == 0 || length > size - position) {
      return false;
    }
    data[position - 4] = 0;
    data[position - 3] = 0;
    data[position - 2] = 0;
    data[position - 1] = 1;
    position += length;
  }
  return position == size;
}

bool attach_hdr_static_metadata(AVStream* stream, const hal::VideoStreamParams& parameters) {
  if (!parameters.hdr_metadata.has_value() || !parameters.hdr_metadata->valid()) {
    return true;
  }
  const hal::HdrStaticMetadata& hdr = *parameters.hdr_metadata;
  AVCodecParameters* codecpar = stream->codecpar;

  if (hdr.mastering_max_luminance > 0.0F || hdr.mastering_min_luminance > 0.0F) {
    AVMasteringDisplayMetadata mdm{};
    const core::color_math::PrimaryXy xy =
        core::color_math::primary_xy(parameters.color.primaries);
    // SMPTE ST 2086 精度为 0.00002（分母 50000），亮度精度为 0.0001 cd/m^2（分母 10000）。
    constexpr int kChromaDen = 50000;
    constexpr int kLumaDen = 10000;
    mdm.display_primaries[0][0] = AVRational{static_cast<int>(std::llround(xy.rx * kChromaDen)), kChromaDen};
    mdm.display_primaries[0][1] = AVRational{static_cast<int>(std::llround(xy.ry * kChromaDen)), kChromaDen};
    mdm.display_primaries[1][0] = AVRational{static_cast<int>(std::llround(xy.gx * kChromaDen)), kChromaDen};
    mdm.display_primaries[1][1] = AVRational{static_cast<int>(std::llround(xy.gy * kChromaDen)), kChromaDen};
    mdm.display_primaries[2][0] = AVRational{static_cast<int>(std::llround(xy.bx * kChromaDen)), kChromaDen};
    mdm.display_primaries[2][1] = AVRational{static_cast<int>(std::llround(xy.by * kChromaDen)), kChromaDen};
    // D65 白点 (0.3127, 0.3290)
    mdm.white_point[0] = AVRational{15635, kChromaDen};
    mdm.white_point[1] = AVRational{16450, kChromaDen};
    mdm.has_primaries = 1;

    const double max_luma = std::clamp(static_cast<double>(hdr.mastering_max_luminance), 0.0, 10000.0);
    const double min_luma = std::clamp(static_cast<double>(hdr.mastering_min_luminance), 0.0, max_luma);
    mdm.max_luminance = AVRational{static_cast<int>(std::llround(max_luma * kLumaDen)), kLumaDen};
    mdm.min_luminance = AVRational{static_cast<int>(std::llround(min_luma * kLumaDen)), kLumaDen};
    mdm.has_luminance = 1;

#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(60, 31, 102)
    AVPacketSideData* sd = av_packet_side_data_new(
        &codecpar->coded_side_data, &codecpar->nb_coded_side_data,
        AV_PKT_DATA_MASTERING_DISPLAY_METADATA, sizeof(AVMasteringDisplayMetadata), 0);
    if (sd == nullptr || sd->data == nullptr) {
      return false;
    }
    std::memcpy(sd->data, &mdm, sizeof(mdm));
#else
    std::uint8_t* dst = av_stream_new_side_data(stream, AV_PKT_DATA_MASTERING_DISPLAY_METADATA,
                                                sizeof(AVMasteringDisplayMetadata));
    if (dst == nullptr) {
      return false;
    }
    std::memcpy(dst, &mdm, sizeof(mdm));
#endif
  }

  if (hdr.max_content_light_level > 0.0F || hdr.max_frame_average_light_level > 0.0F) {
    AVContentLightMetadata cll{};
    cll.MaxCLL = static_cast<unsigned>(
        std::clamp<long long>(std::llround(hdr.max_content_light_level), 0LL, 10000LL));
    cll.MaxFALL = static_cast<unsigned>(
        std::clamp<long long>(std::llround(hdr.max_frame_average_light_level), 0LL, 10000LL));
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(60, 31, 102)
    AVPacketSideData* sd = av_packet_side_data_new(
        &codecpar->coded_side_data, &codecpar->nb_coded_side_data,
        AV_PKT_DATA_CONTENT_LIGHT_LEVEL, sizeof(AVContentLightMetadata), 0);
    if (sd == nullptr || sd->data == nullptr) {
      return false;
    }
    std::memcpy(sd->data, &cll, sizeof(cll));
#else
    std::uint8_t* dst = av_stream_new_side_data(stream, AV_PKT_DATA_CONTENT_LIGHT_LEVEL,
                                                sizeof(AVContentLightMetadata));
    if (dst == nullptr) {
      return false;
    }
    std::memcpy(dst, &cll, sizeof(cll));
#endif
  }
  return true;
}

}  // namespace

class Muxer::Impl {
 public:
  explicit Impl(core::TokenTracer tracer) : tracer_(tracer) {}
  ~Impl() { close(); }

  core::Status open(const std::string& path, std::string_view format,
                    std::span<const hal::StreamParams> streams,
                    const hal::MuxOptions& options);
  core::Status write_header();
  core::Status submit_packet(const hal::EncodedPacket& packet);
  core::Status write_trailer();
  void close() noexcept;

  bool opened() const noexcept { return format_ != nullptr; }
  bool header_written() const noexcept { return header_written_; }
  bool trailer_written() const noexcept { return trailer_written_; }

 private:
  struct StreamState {
    hal::StreamKind kind = hal::StreamKind::video;
    bool needs_annexb = false;
    std::chrono::nanoseconds frame_duration{0};
    AVRational frame_duration_rational{0, 1};
    bool has_last_dts = false;
    std::chrono::nanoseconds last_dts{0};
    bool has_last_raw_dts = false;
    std::int64_t last_raw_dts = 0;
    AVRational last_raw_tb{0, 1};
    std::int64_t duration_ticks = 0;
  };

  core::Status fail(const char* operation, int error) {
    log_ffmpeg_error(tracer_, "mux", operation, error);
    return core::ErrorCode::container_write_failed;
  }

  core::Status reject(const char* reason) {
    tracer_.logf(core::LogLevel::warn, core::TraceContext{}, "mux: %s", reason);
    return core::ErrorCode::invalid_argument;
  }

  core::Status configure_video(AVStream* stream, const hal::VideoStreamParams& parameters);
  core::Status configure_audio(AVStream* stream, const hal::AudioStreamParams& parameters);
  core::Status configure_subtitle(AVStream* stream, const hal::SubtitleStreamParams& parameters);
  void refresh_durations() noexcept;

  core::TokenTracer tracer_;
  AVFormatContext* format_ = nullptr;
  std::vector<StreamState> streams_;
  std::optional<hal::BitstreamFormat> video_input_format_;
  bool header_written_ = false;
  bool trailer_written_ = false;
  bool interleave_ = true;
  bool fast_start_ = false;
  std::int64_t movie_timescale_ = 0;
};

core::Status Muxer::Impl::configure_video(AVStream* stream,
                                             const hal::VideoStreamParams& parameters) {
  AVCodecParameters* codecpar = stream->codecpar;
  codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
  codecpar->codec_id = video_codec_id(parameters.codec);
  codecpar->width = static_cast<int>(parameters.width);
  codecpar->height = static_cast<int>(parameters.height);
  if (parameters.codec == hal::VideoCodec::prores) {
    const bool prores_alpha = parameters.has_alpha ||
                              parameters.profile == hal::VideoProfile::prores_4444 ||
                              parameters.profile == hal::VideoProfile::prores_4444_xq;
    codecpar->format = prores_alpha ? AV_PIX_FMT_YUVA444P10LE : AV_PIX_FMT_YUV422P10LE;
    const hal::VideoProfile eff_prof =
        (prores_alpha && parameters.profile != hal::VideoProfile::prores_4444_xq)
            ? hal::VideoProfile::prores_4444
            : parameters.profile;
    codecpar->codec_tag = prores_codec_tag(eff_prof);
  } else {
    codecpar->format = pixel_format(parameters.color.bit_depth);
    if (parameters.has_alpha && parameters.codec == hal::VideoCodec::vp9) {
      // WebM / Matroska Alpha 规范：TrackEntry 写入 AlphaMode=1，配合每包 BlockAdditional(id=1)。
      av_dict_set(&stream->metadata, "alpha_mode", "1", 0);
    } else if (parameters.has_alpha && parameters.codec == hal::VideoCodec::hevc) {
      codecpar->codec_tag = MKTAG('h', 'v', 'c', '1');
    }
  }
  codecpar->color_primaries = to_av_color_primaries(parameters.color.primaries);
  codecpar->color_trc = to_av_color_transfer(parameters.color.transfer);
  // identity 表示 RGB 直通，但默认构造也是 identity；未显式声明色彩时标成 UNSPECIFIED，
  // 避免把普通 YUV 误标为 RGB。
  codecpar->color_space =
      to_av_color_space(parameters.color.matrix, /*identity_as_unspecified=*/true);
  codecpar->color_range = to_av_color_range(parameters.color.range);

  const bool is_nalu = (parameters.codec == hal::VideoCodec::h264 ||
                        parameters.codec == hal::VideoCodec::hevc);
  std::vector<std::uint8_t> extradata;
  if (!is_nalu || parameters.parameter_sets.empty()) {
    extradata = parameters.extradata;
  } else {
    extradata = build_annexb_extradata(parameters.parameter_sets);
  }
  if (!attach_extradata(codecpar, extradata)) {
    return core::ErrorCode::container_write_failed;
  }
  if (!attach_hdr_static_metadata(stream, parameters)) {
    return core::ErrorCode::container_write_failed;
  }

  if (parameters.fps_numerator > 0 && parameters.fps_denominator > 0) {
    const hal::ExportVideoTimeBase tb =
        hal::compute_export_video_time_base(parameters.fps_numerator, parameters.fps_denominator);
    const AVRational time_base =
        (parameters.time_base_num > 0 && parameters.time_base_den > 0)
            ? AVRational{static_cast<int>(parameters.time_base_num),
                         static_cast<int>(parameters.time_base_den)}
            : AVRational{1, static_cast<int>(tb.timescale)};
    stream->time_base = time_base;
    stream->avg_frame_rate = AVRational{static_cast<int>(tb.fps_num), static_cast<int>(tb.fps_den)};
    stream->r_frame_rate = stream->avg_frame_rate;
  } else {
    const AVRational time_base = video_time_base(parameters.frame_duration);
    stream->time_base = time_base;
    stream->avg_frame_rate = AVRational{time_base.den, time_base.num};
    stream->r_frame_rate = stream->avg_frame_rate;
  }
  return {};
}

core::Status Muxer::Impl::configure_audio(AVStream* stream,
                                             const hal::AudioStreamParams& parameters) {
  AVCodecParameters* codecpar = stream->codecpar;
  codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
  codecpar->codec_id = audio_codec_id(parameters.codec);
  if (codecpar->codec_id == AV_CODEC_ID_NONE) {
    return core::ErrorCode::unsupported_format;
  }
  codecpar->sample_rate = static_cast<int>(parameters.sample_rate);
  if (parameters.channel_layout.valid()) {
    set_av_channel_layout(parameters.channel_layout, codecpar->ch_layout);
  } else {
    av_channel_layout_default(&codecpar->ch_layout, static_cast<int>(parameters.channel_count));
  }

  switch (parameters.codec) {
    case hal::AudioCodec::mp3:
      // MP3 直通：不带 ASC，帧边界由码流自身界定。
      codecpar->frame_size = kMp3FrameSamples;
      if (!parameters.extradata.empty() && !attach_extradata(codecpar, parameters.extradata)) {
        return core::ErrorCode::container_write_failed;
      }
      stream->time_base = AVRational{1, static_cast<int>(parameters.sample_rate)};
      return {};

    case hal::AudioCodec::aac:
      codecpar->frame_size = kAacFrameSamples;
#ifdef AV_PROFILE_AAC_LOW
      codecpar->profile = AV_PROFILE_AAC_LOW;
#else
      codecpar->profile = FF_PROFILE_AAC_LOW;  // FFmpeg 6.1 之前使用 FF_ 前缀
#endif
      if (!parameters.extradata.empty()) {
        if (!attach_extradata(codecpar, parameters.extradata)) {
          return core::ErrorCode::container_write_failed;
        }
      } else {
        std::vector<std::uint8_t> asc;
        if (!build_aac_asc(parameters.sample_rate, parameters.channel_count, asc)) {
          tracer_.logf(core::LogLevel::warn, core::TraceContext{},
                       "mux: AAC parameters need extradata or a supported sample rate/channel count");
          return core::ErrorCode::unsupported_format;
        }
        if (!attach_extradata(codecpar, asc)) {
          return core::ErrorCode::container_write_failed;
        }
      }
      stream->time_base = AVRational{1, static_cast<int>(parameters.sample_rate)};
      return {};

    case hal::AudioCodec::flac: {
      if (!parameters.extradata.empty() && !attach_extradata(codecpar, parameters.extradata)) {
        return core::ErrorCode::container_write_failed;
      }
      const int samples = frame_samples_from_duration(parameters.frame_duration, parameters.sample_rate);
      if (samples > 0) {
        codecpar->frame_size = samples;
      }
      stream->time_base = AVRational{1, static_cast<int>(parameters.sample_rate)};
      return {};
    }

    case hal::AudioCodec::opus: {
      if (!parameters.extradata.empty() && !attach_extradata(codecpar, parameters.extradata)) {
        return core::ErrorCode::container_write_failed;
      }
      const int samples = frame_samples_from_duration(parameters.frame_duration, 48000U);
      codecpar->frame_size = samples > 0 ? samples : 960;
      stream->time_base = AVRational{1, 48000};
      return {};
    }

    case hal::AudioCodec::alac: {
      if (!parameters.extradata.empty() && !attach_extradata(codecpar, parameters.extradata)) {
        return core::ErrorCode::container_write_failed;
      }
      const int samples = frame_samples_from_duration(parameters.frame_duration, parameters.sample_rate);
      codecpar->frame_size = samples > 0 ? samples : 4096;
      stream->time_base = AVRational{1, static_cast<int>(parameters.sample_rate)};
      return {};
    }

    case hal::AudioCodec::pcm_s16le:
      codecpar->bits_per_coded_sample = 16;
      codecpar->bits_per_raw_sample = 16;
      codecpar->block_align = static_cast<int>(parameters.channel_count * 2U);
      codecpar->bit_rate =
          static_cast<std::int64_t>(parameters.sample_rate) * parameters.channel_count * 16LL;
      stream->time_base = AVRational{1, static_cast<int>(parameters.sample_rate)};
      return {};

    case hal::AudioCodec::pcm_f32le:
      codecpar->bits_per_coded_sample = 32;
      codecpar->bits_per_raw_sample = 32;
      codecpar->block_align = static_cast<int>(parameters.channel_count * 4U);
      codecpar->bit_rate =
          static_cast<std::int64_t>(parameters.sample_rate) * parameters.channel_count * 32LL;
      stream->time_base = AVRational{1, static_cast<int>(parameters.sample_rate)};
      return {};
  }

  return core::ErrorCode::unsupported_format;
}

core::Status Muxer::Impl::configure_subtitle(AVStream* stream,
                                             const hal::SubtitleStreamParams& parameters) {
  AVCodecParameters* codecpar = stream->codecpar;
  codecpar->codec_type = AVMEDIA_TYPE_SUBTITLE;
  codecpar->codec_id = subtitle_codec_id(parameters.codec);
  if (codecpar->codec_id == AV_CODEC_ID_NONE) {
    return core::ErrorCode::unsupported_format;
  }
  stream->time_base = AVRational{1, 1000};
  if (!parameters.extradata.empty()) {
    if (!attach_extradata(codecpar, parameters.extradata)) {
      return core::ErrorCode::container_write_failed;
    }
  } else if (parameters.codec == hal::SubtitleCodec::mov_text) {
    if (!attach_extradata(codecpar, kDefaultMovTextExtradata)) {
      return core::ErrorCode::container_write_failed;
    }
  }
  const std::string_view raw_lang = !parameters.language.empty()
                                        ? std::string_view(parameters.language)
                                        : std::string_view(parameters.bcp47_language);
  if (!raw_lang.empty()) {
    const std::string lang = to_mux_language_tag(raw_lang);
    if (!lang.empty()) {
      av_dict_set(&stream->metadata, "language", lang.c_str(), 0);
    }
  }
  const bool is_mkv =
      (format_ != nullptr && format_->oformat != nullptr && format_->oformat->name != nullptr &&
       std::string_view(format_->oformat->name).find("matroska") != std::string_view::npos);
  if (is_mkv) {
    const std::string_view bcp47_src = !parameters.bcp47_language.empty()
                                           ? std::string_view(parameters.bcp47_language)
                                           : std::string_view(parameters.language);
    if (!bcp47_src.empty()) {
      const std::string bcp47 = normalize_bcp47_tag(bcp47_src);
      av_dict_set(&stream->metadata, "LanguageBCP47", bcp47.c_str(), 0);
    }
  }
  if (!parameters.title.empty()) {
    av_dict_set(&stream->metadata, "title", parameters.title.c_str(), 0);
  }
  if (parameters.is_default) {
    stream->disposition |= AV_DISPOSITION_DEFAULT;
  }
  if (parameters.is_forced) {
    stream->disposition |= AV_DISPOSITION_FORCED;
  }
  if (parameters.is_hearing_impaired) {
    stream->disposition |= AV_DISPOSITION_HEARING_IMPAIRED;
  }
  return {};
}

core::Status Muxer::Impl::open(const std::string& path, std::string_view format,
                                  std::span<const hal::StreamParams> streams,
                                  const hal::MuxOptions& mux_options) {
  if (format_ != nullptr) {
    return reject("open called while already opened");
  }
  if (streams.empty()) {
    return reject("no streams requested");
  }
  for (const hal::StreamParams& parameters : streams) {
    if (parameters.kind == hal::StreamKind::video) {
      if (parameters.video.width == 0 || parameters.video.height == 0) {
        return reject("video width/height must be non-zero");
      }
    } else if (parameters.kind == hal::StreamKind::audio) {
      if (parameters.audio.sample_rate == 0 || parameters.audio.channel_count == 0 ||
          parameters.audio.channel_count > 8) {
        return reject("audio sample rate/channel count is invalid");
      }
      if (!parameters.audio.channel_layout.unspecified() &&
          (!parameters.audio.channel_layout.valid() ||
           parameters.audio.channel_layout.channels != parameters.audio.channel_count)) {
        return reject("audio channel layout does not match channel count");
      }
    } else if (parameters.kind == hal::StreamKind::subtitle) {
      if (subtitle_codec_id(parameters.subtitle.codec) == AV_CODEC_ID_NONE) {
        return reject("unsupported subtitle codec");
      }
      const bool is_mp4_mov = (format == "mp4" || format == "mov");
      const bool is_mkv = (format == "mkv" || format == "matroska");
      const bool is_webm = (format == "webm");
      const bool compatible =
          (is_mp4_mov && parameters.subtitle.codec == hal::SubtitleCodec::mov_text) ||
          (is_mkv && parameters.subtitle.codec != hal::SubtitleCodec::mov_text) ||
          (is_webm && parameters.subtitle.codec == hal::SubtitleCodec::webvtt);
      if (!compatible) {
        return reject("subtitle codec is incompatible with container format");
      }
    } else {
      return reject("only video, audio, and subtitle streams can be muxed");
    }
  }

  // FFmpeg 中 .m4a 对应 "ipod"，.mkv 对应 "matroska"；统一在此映射。
  std::string format_name(format);
  if (format == "m4a") {
    format_name = "ipod";
  } else if (format == "mkv") {
    format_name = "matroska";
  }
  if (avformat_alloc_output_context2(&format_, nullptr, format_name.c_str(), path.c_str()) < 0 ||
      format_ == nullptr) {
    format_ = nullptr;
    return reject("unknown output container format");
  }
#ifdef AVFMT_FLAG_AUTO_BSF
  // 由 libavformat 按 muxer 的请求自动插入比特流过滤器（例如 AnnexB → AVCC），
  // 避免在封装层重复实现格式适配。
  format_->flags |= AVFMT_FLAG_AUTO_BSF;
#endif

  streams_.reserve(streams.size());
  for (const hal::StreamParams& parameters : streams) {
    AVStream* stream = avformat_new_stream(format_, nullptr);
    if (stream == nullptr) {
      close();
      return fail("avformat_new_stream", AVERROR(ENOMEM));
    }
    StreamState state;
    state.kind = parameters.kind;
    core::Status status;
    if (parameters.kind == hal::StreamKind::video) {
      status = configure_video(stream, parameters.video);
      state.needs_annexb = (parameters.video.codec == hal::VideoCodec::h264 ||
                            parameters.video.codec == hal::VideoCodec::hevc);
      state.frame_duration = parameters.video.frame_duration;
      if (parameters.video.fps_numerator > 0 && parameters.video.fps_denominator > 0) {
        const hal::ExportVideoTimeBase tb = hal::compute_export_video_time_base(
            parameters.video.fps_numerator, parameters.video.fps_denominator);
        state.frame_duration_rational =
            AVRational{static_cast<int>(tb.fps_den), static_cast<int>(tb.fps_num)};
      }
    } else if (parameters.kind == hal::StreamKind::audio) {
      status = configure_audio(stream, parameters.audio);
      state.frame_duration = parameters.audio.frame_duration;
      if (parameters.audio.sample_rate > 0) {
        switch (parameters.audio.codec) {
          case hal::AudioCodec::aac:
            state.frame_duration_rational =
                AVRational{kAacFrameSamples, static_cast<int>(parameters.audio.sample_rate)};
            break;
          case hal::AudioCodec::mp3:
            state.frame_duration_rational =
                AVRational{kMp3FrameSamples, static_cast<int>(parameters.audio.sample_rate)};
            break;
          case hal::AudioCodec::opus:
            state.frame_duration_rational = AVRational{960, 48000};
            break;
          case hal::AudioCodec::alac:
            state.frame_duration_rational =
                AVRational{4096, static_cast<int>(parameters.audio.sample_rate)};
            break;
          case hal::AudioCodec::flac:
          case hal::AudioCodec::pcm_s16le:
          case hal::AudioCodec::pcm_f32le:
            break;
        }
      }
    } else if (parameters.kind == hal::StreamKind::subtitle) {
      status = configure_subtitle(stream, parameters.subtitle);
    }
    if (!status.ok()) {
      close();
      return status;
    }
    streams_.push_back(state);
  }
  refresh_durations();

  if ((format_->oformat->flags & AVFMT_NOFILE) == 0) {
    const int result = avio_open(&format_->pb, path.c_str(), AVIO_FLAG_WRITE);
    if (result < 0) {
      const core::Status status = fail("avio_open", result);
      close();
      return status;
    }
  }

  interleave_ = mux_options.interleave;
  const bool is_mov_family =
      (format_name == "mp4" || format_name == "mov" || format_name == "ipod");
  fast_start_ = mux_options.fast_start && is_mov_family;
  movie_timescale_ = 0;
  if (is_mov_family) {
    // 纯音频 MP4/MOV/M4A：将 mvhd.timescale 对齐至音频采样率（如 44100），
    // 避免 FFmpeg 默认 movie_timescale=1000（1ms 粒度）在写 elst 时量化截断尾帧采样。
    bool has_video = false;
    std::int64_t audio_rate = 0;
    for (const hal::StreamParams& parameters : streams) {
      if (parameters.kind == hal::StreamKind::video) {
        has_video = true;
      } else if (parameters.kind == hal::StreamKind::audio && audio_rate == 0 &&
                 parameters.audio.sample_rate > 0) {
        audio_rate = static_cast<std::int64_t>(parameters.audio.sample_rate);
      }
    }
    if (!has_video && audio_rate > 0) {
      movie_timescale_ = audio_rate;
    }
  }
  for (const auto& [key, value] : mux_options.metadata) {
    if (!key.empty()) {
      av_dict_set(&format_->metadata, key.c_str(), value.c_str(), 0);
    }
  }
  return {};
}

core::Status Muxer::Impl::write_header() {
  if (format_ == nullptr) {
    return core::ErrorCode::not_ready;
  }
  if (header_written_) {
    return reject("write_header called twice");
  }
  AVDictionary* options = nullptr;
  if (fast_start_) {
    av_dict_set(&options, "movflags", "+faststart", 0);
  }
  if (movie_timescale_ > 0) {
    av_dict_set_int(&options, "movie_timescale", movie_timescale_, 0);
  }
  const int result = avformat_write_header(format_, options != nullptr ? &options : nullptr);
  av_dict_free(&options);
  if (result < 0) {
    return fail("avformat_write_header", result);
  }
  header_written_ = true;
  // muxer 可能在写头时改写流时间基，按最终值重算每包时长。
  refresh_durations();
  return {};
}

void Muxer::Impl::refresh_durations() noexcept {
  for (std::size_t i = 0; i < streams_.size(); ++i) {
    const AVStream* stream = format_->streams[i];
    StreamState& state = streams_[i];
    if (state.frame_duration_rational.num > 0 && state.frame_duration_rational.den > 0) {
      state.duration_ticks = av_rescale_q(state.frame_duration_rational.num,
                                          AVRational{1, state.frame_duration_rational.den},
                                          stream->time_base);
      continue;
    }
    if (state.kind == hal::StreamKind::audio && state.frame_duration.count() <= 0) {
      state.duration_ticks = kAacFrameSamples;
      continue;
    }
    state.duration_ticks = rescale_to(stream->time_base, state.frame_duration);
  }
}

core::Status Muxer::Impl::submit_packet(const hal::EncodedPacket& packet) {
  if (format_ == nullptr || !header_written_) {
    // 规范要求：未写文件头就写包返回容器写入失败，且不产生部分输出。
    return core::ErrorCode::container_write_failed;
  }
  if (trailer_written_) {
    return reject("submit_packet called after write_trailer");
  }
  const std::size_t stream_index = packet.stream_index;
  if (stream_index >= streams_.size()) {
    return reject("packet stream_index is out of range");
  }
  StreamState& state = streams_[stream_index];
  if (state.kind != packet.kind) {
    return reject("packet kind does not match its stream parameters");
  }
  // 同流按解码序（DTS）严格递增校验：兼容含 B 帧的合法重排码流，同时拒绝乱序/重复包。
  const bool use_rational = packet.has_rational_timestamps();
  const AVRational pkt_tb = use_rational
                                ? AVRational{static_cast<int>(packet.time_base_num),
                                             static_cast<int>(packet.time_base_den)}
                                : AVRational{0, 1};
  if (use_rational) {
    if (packet.raw_pts < packet.raw_dts) {
      tracer_.logf(core::LogLevel::warn, core::TraceContext{},
                   "mux: stream %u packet raw_pts < raw_dts", packet.stream_index);
      return core::ErrorCode::mux_pts_not_monotonic;
    }
    if (state.has_last_dts) {
      const bool allow_equal = (packet.kind == hal::StreamKind::subtitle);
      const bool non_increasing =
          state.has_last_raw_dts
              ? (allow_equal
                     ? (av_compare_ts(packet.raw_dts, pkt_tb, state.last_raw_dts, state.last_raw_tb) < 0)
                     : (av_compare_ts(packet.raw_dts, pkt_tb, state.last_raw_dts, state.last_raw_tb) <= 0))
              : (allow_equal ? (packet.dts < state.last_dts) : (packet.dts <= state.last_dts));
      if (non_increasing) {
        tracer_.logf(core::LogLevel::warn, core::TraceContext{},
                     "mux: stream %u dts is not strictly increasing", packet.stream_index);
        return core::ErrorCode::mux_pts_not_monotonic;
      }
    }
  } else {
    if (packet.pts < packet.dts) {
      tracer_.logf(core::LogLevel::warn, core::TraceContext{},
                   "mux: stream %u packet pts < dts", packet.stream_index);
      return core::ErrorCode::mux_pts_not_monotonic;
    }
    const bool allow_equal = (packet.kind == hal::StreamKind::subtitle);
    if (state.has_last_dts &&
        (allow_equal ? (packet.dts < state.last_dts) : (packet.dts <= state.last_dts))) {
      tracer_.logf(core::LogLevel::warn, core::TraceContext{},
                   "mux: stream %u dts is not strictly increasing", packet.stream_index);
      return core::ErrorCode::mux_pts_not_monotonic;
    }
  }
  if (packet.kind == hal::StreamKind::video && state.needs_annexb) {
    if (!video_input_format_.has_value()) {
      video_input_format_ = packet.bitstream_format;
    } else if (*video_input_format_ != packet.bitstream_format) {
      return reject("mixed bitstream formats in one output file");
    }
  }

  AVStream* stream = format_->streams[stream_index];
  AVPacket* native = av_packet_alloc();
  if (native == nullptr) {
    return fail("av_packet_alloc", AVERROR(ENOMEM));
  }
  if (av_new_packet(native, static_cast<int>(packet.data.size())) < 0) {
    av_packet_free(&native);
    return fail("av_new_packet", AVERROR(ENOMEM));
  }
  if (!packet.data.empty()) {
    std::memcpy(native->data, packet.data.data(), packet.data.size());
  }
  // H.264 / HEVC 统一以 AnnexB 提交给容器库，由容器按自身需要转成 AVCC/HVCC；
  // AV1 为原生 OBU 帧，无需做长度前缀改写。
  if (packet.kind == hal::StreamKind::video && state.needs_annexb &&
      packet.bitstream_format != hal::BitstreamFormat::annexb) {
    if (!length_prefixed_to_annexb(native->data, static_cast<std::size_t>(native->size))) {
      av_packet_free(&native);
      return reject("video packet is not a valid length-prefixed bitstream");
    }
  }
  if (use_rational) {
    const bool same_tb =
        (pkt_tb.num == stream->time_base.num && pkt_tb.den == stream->time_base.den);
    native->pts = same_tb ? packet.raw_pts : av_rescale_q(packet.raw_pts, pkt_tb, stream->time_base);
    native->dts = same_tb ? packet.raw_dts : av_rescale_q(packet.raw_dts, pkt_tb, stream->time_base);
    if (packet.raw_duration > 0) {
      native->duration = same_tb ? packet.raw_duration
                                 : av_rescale_q(packet.raw_duration, pkt_tb, stream->time_base);
    } else {
      native->duration = state.duration_ticks;
    }
  } else {
    native->pts = rescale_to(stream->time_base, packet.pts);
    native->dts = rescale_to(stream->time_base, packet.dts);
    native->duration = state.duration_ticks;
  }
  native->stream_index = static_cast<int>(stream_index);
  native->flags = packet.is_key_frame ? AV_PKT_FLAG_KEY : 0;

  for (const hal::SideDataEntry& sd : packet.side_data) {
    if (sd.type == hal::SideDataType::matroska_block_additional && !sd.data.empty()) {
      std::uint8_t* dst = av_packet_new_side_data(
          native, AV_PKT_DATA_MATROSKA_BLOCKADDITIONAL, sd.data.size());
      if (dst == nullptr) {
        av_packet_free(&native);
        return fail("av_packet_new_side_data", AVERROR(ENOMEM));
      }
      std::memcpy(dst, sd.data.data(), sd.data.size());
    }
  }

  const int result = interleave_ ? av_interleaved_write_frame(format_, native)
                                 : av_write_frame(format_, native);
  av_packet_free(&native);
  if (result < 0) {
    return fail(interleave_ ? "av_interleaved_write_frame" : "av_write_frame", result);
  }

  state.last_dts = packet.dts;
  state.has_last_dts = true;
  if (use_rational) {
    state.last_raw_dts = packet.raw_dts;
    state.last_raw_tb = pkt_tb;
    state.has_last_raw_dts = true;
  } else {
    state.has_last_raw_dts = false;
  }
  return {};
}

core::Status Muxer::Impl::write_trailer() {
  if (format_ == nullptr || !header_written_) {
    return core::ErrorCode::not_ready;
  }
  if (trailer_written_) {
    return reject("write_trailer called twice");
  }
  const int result = av_write_trailer(format_);
  if (result < 0) {
    return fail("av_write_trailer", result);
  }
  // trailer 写出后立即落盘，使关闭前输出文件即可被外部完整读取。
  if (format_->pb != nullptr) {
    avio_flush(format_->pb);
  }
  trailer_written_ = true;
  return {};
}

void Muxer::Impl::close() noexcept {
  if (format_ != nullptr) {
    if (format_->pb != nullptr) {
      avio_closep(&format_->pb);
    }
    avformat_free_context(format_);
    format_ = nullptr;
  }
  streams_.clear();
  video_input_format_.reset();
  header_written_ = false;
  trailer_written_ = false;
  interleave_ = true;
  fast_start_ = false;
  movie_timescale_ = 0;
}

Muxer::Muxer(core::TokenTracer tracer)
    : impl_(std::make_unique<Impl>(tracer)) {}

Muxer::~Muxer() = default;

core::Status Muxer::open(const std::string& path, std::string_view format,
                            std::span<const hal::StreamParams> streams,
                            const hal::MuxOptions& options) {
  return impl_->open(path, format, streams, options);
}

core::Status Muxer::write_header() { return impl_->write_header(); }

core::Status Muxer::submit_packet(const hal::EncodedPacket& packet) {
  return impl_->submit_packet(packet);
}

core::Status Muxer::write_trailer() { return impl_->write_trailer(); }

void Muxer::close() noexcept { impl_->close(); }

bool Muxer::opened() const noexcept { return impl_->opened(); }

bool Muxer::header_written() const noexcept { return impl_->header_written(); }

bool Muxer::trailer_written() const noexcept { return impl_->trailer_written(); }

}  // namespace yacut::ffmpeg
