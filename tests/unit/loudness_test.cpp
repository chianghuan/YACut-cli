// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "support/test_framework.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/dsp/loudness.hpp"
#include "yacut/core/executor/inline_executor.hpp"
#include "yacut/core/runtime/audio_mixer.hpp"
#include "yacut/draft/draft_asset.hpp"
#include "yacut/editor/editor.hpp"
#include "yacut/editor/exporter.hpp"

namespace {

using yacut::core::AudioBlock;
using yacut::core::AudioFormat;
using yacut::core::AudioMixer;
using yacut::core::AudioRequest;
using yacut::core::AudioResult;
using yacut::core::ChannelLayout;
using yacut::core::ErrorCode;
using yacut::core::ExecStatus;
using yacut::core::InlineExecutor;
using yacut::core::LoudnessMeter;
using yacut::core::SampleRange;
using yacut::core::Status;
using yacut::core::Task;
using yacut::core::TrackId;
using yacut::core::TruePeakLimiter;
using yacut::draft::AssetOpener;
using yacut::editor::AudioExportCodec;
using yacut::editor::EditorConfig;
using yacut::editor::ExportConfig;
using yacut::editor::ExportState;
using yacut::editor::YACutEditor;
using yacut::editor::YACutExporter;

constexpr double kTwoPi = 6.283185307179586476925286766559;

class FileExistsOpener final : public AssetOpener {
 public:
  Status open(std::string_view, std::string_view path) override {
    if (!std::filesystem::exists(std::filesystem::path(path))) {
      return ErrorCode::container_open_failed;
    }
    return {};
  }
};

struct TempDirGuard {
  std::filesystem::path dir;
  ~TempDirGuard() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
};

bool write_f32_wav(const std::filesystem::path& path, std::uint32_t sample_rate,
                   std::uint32_t channels, const std::vector<float>& interleaved) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) {
    return false;
  }
  const std::uint32_t data_bytes = static_cast<std::uint32_t>(interleaved.size() * sizeof(float));
  const std::uint32_t riff_size = 36U + data_bytes;
  const std::uint32_t fmt_size = 16U;
  const std::uint16_t fmt_tag = 3U;  // IEEE float
  const std::uint16_t ch16 = static_cast<std::uint16_t>(channels);
  const std::uint16_t bits = 32U;
  const std::uint16_t block_align = static_cast<std::uint16_t>(channels * 4U);
  const std::uint32_t byte_rate = sample_rate * block_align;

  out.write("RIFF", 4);
  out.write(reinterpret_cast<const char*>(&riff_size), 4);
  out.write("WAVE", 4);
  out.write("fmt ", 4);
  out.write(reinterpret_cast<const char*>(&fmt_size), 4);
  out.write(reinterpret_cast<const char*>(&fmt_tag), 2);
  out.write(reinterpret_cast<const char*>(&ch16), 2);
  out.write(reinterpret_cast<const char*>(&sample_rate), 4);
  out.write(reinterpret_cast<const char*>(&byte_rate), 4);
  out.write(reinterpret_cast<const char*>(&block_align), 2);
  out.write(reinterpret_cast<const char*>(&bits), 2);
  out.write("data", 4);
  out.write(reinterpret_cast<const char*>(&data_bytes), 4);
  out.write(reinterpret_cast<const char*>(interleaved.data()),
            static_cast<std::streamsize>(data_bytes));
  return out.good();
}

bool read_f32_wav(const std::filesystem::path& path, std::uint32_t& out_rate,
                  std::uint32_t& out_channels, std::vector<float>& out_samples) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return false;
  }
  char hdr[44]{};
  in.read(hdr, 44);
  if (!in || std::memcmp(hdr, "RIFF", 4) != 0 || std::memcmp(hdr + 8, "WAVE", 4) != 0) {
    return false;
  }
  std::uint16_t ch = 0;
  std::uint32_t rate = 0;
  std::uint32_t data_bytes = 0;
  std::memcpy(&ch, hdr + 22, 2);
  std::memcpy(&rate, hdr + 24, 4);
  std::memcpy(&data_bytes, hdr + 40, 4);
  if (ch == 0 || rate == 0 || (data_bytes % sizeof(float)) != 0) {
    return false;
  }
  out_rate = rate;
  out_channels = ch;
  out_samples.resize(data_bytes / sizeof(float));
  in.read(reinterpret_cast<char*>(out_samples.data()), static_cast<std::streamsize>(data_bytes));
  return in.good();
}

std::string make_audio_only_draft(const std::string& filename, std::int64_t duration_ms) {
  return R"json({"version":2,"canvas":{"width":320,"height":180},"assets":{"a1":")json" +
         filename +
         R"json("},"tracks":[{"id":"a_trk","kind":"audio","clips":[{"id":"c1","type":"audio","asset":"a1","layer":0,"timeline":{"start":0,"end":)json" +
         std::to_string(duration_ms) + R"json(},"source":{"in":0,"out":)json" +
         std::to_string(duration_ms) + R"json(}}]}]})json";
}

}  // namespace

TEST(Loudness, Bs1770SineWaveAndTruePeakReference) {
  constexpr std::uint32_t kRate = 48000U;
  constexpr std::size_t kFrames = kRate * 2U;  // 2 seconds

  // 1) 1 kHz 0 dBFS mono sine wave -> -3.01 LUFS, 0.0 dBTP (ITU-R BS.1770-4).
  {
    LoudnessMeter meter(kRate, ChannelLayout::mono());
    std::vector<float> mono(kFrames);
    for (std::size_t i = 0; i < kFrames; ++i) {
      mono[i] = static_cast<float>(std::sin(kTwoPi * 1000.0 * static_cast<double>(i) / kRate));
    }
    meter.process_interleaved(mono, kFrames);
    EXPECT_NEAR(meter.integrated_lufs(), -3.01, 0.15);
    EXPECT_NEAR(meter.momentary_lufs(), -3.01, 0.15);
    EXPECT_NEAR(meter.true_peak_dbtp(), 0.0, 0.1);
  }

  // 2) 1 kHz stereo sine wave:
  //    - Both channels 0 dBFS peak -> 0.00 LUFS, 0.0 dBTP
  //    - Both channels -3.01 dBFS peak (1/sqrt(2)) -> -3.01 LUFS, -3.01 dBTP
  //    - Both channels -23.0 dBFS peak (EBU Tech 3341 ref) -> -23.00 LUFS
  {
    LoudnessMeter m_full(kRate, ChannelLayout::stereo());
    LoudnessMeter m_half_power(kRate, ChannelLayout::stereo());
    LoudnessMeter m_ebu23(kRate, ChannelLayout::stereo());

    const float amp_half = static_cast<float>(std::sqrt(0.5));
    const float amp_23 = static_cast<float>(std::pow(10.0, -23.0 / 20.0));
    std::vector<float> buf_full(kFrames * 2U);
    std::vector<float> buf_half(kFrames * 2U);
    std::vector<float> buf_23(kFrames * 2U);
    for (std::size_t i = 0; i < kFrames; ++i) {
      const float s =
          static_cast<float>(std::sin(kTwoPi * 1000.0 * static_cast<double>(i) / kRate));
      buf_full[i * 2U] = s;
      buf_full[i * 2U + 1U] = s;
      buf_half[i * 2U] = s * amp_half;
      buf_half[i * 2U + 1U] = s * amp_half;
      buf_23[i * 2U] = s * amp_23;
      buf_23[i * 2U + 1U] = s * amp_23;
    }
    m_full.process_interleaved(buf_full, kFrames);
    m_half_power.process_interleaved(buf_half, kFrames);
    m_ebu23.process_interleaved(buf_23, kFrames);

    EXPECT_NEAR(m_full.integrated_lufs(), 0.0, 0.15);
    EXPECT_NEAR(m_full.true_peak_dbtp(), 0.0, 0.1);
    EXPECT_NEAR(m_half_power.integrated_lufs(), -3.01, 0.15);
    EXPECT_NEAR(m_half_power.true_peak_dbtp(), -3.01, 0.1);
    EXPECT_NEAR(m_ebu23.integrated_lufs(), -23.0, 0.15);
  }

  // 3) Non-48kHz bilinear transform (44.1 kHz) -> 1 kHz 0 dBFS mono reads -3.01 LUFS.
  {
    constexpr std::uint32_t kRate441 = 44100U;
    constexpr std::size_t kFrames441 = kRate441 * 2U;
    LoudnessMeter meter(kRate441, ChannelLayout::mono());
    std::vector<float> mono(kFrames441);
    for (std::size_t i = 0; i < kFrames441; ++i) {
      mono[i] = static_cast<float>(std::sin(kTwoPi * 1000.0 * static_cast<double>(i) / kRate441));
    }
    meter.process_interleaved(mono, kFrames441);
    EXPECT_NEAR(meter.integrated_lufs(), -3.01, 0.2);
  }

  // 4) 5.1 surround channel weights: LFE = 0.0 (excluded), Ls = 1.41 (+1.49 dB over L).
  {
    LoudnessMeter m_lfe(kRate, ChannelLayout::surround_5_1());
    LoudnessMeter m_l(kRate, ChannelLayout::surround_5_1());
    LoudnessMeter m_ls(kRate, ChannelLayout::surround_5_1());
    constexpr std::size_t kSurroundFrames = kRate;  // 1s
    std::vector<float> buf_lfe(kSurroundFrames * 6U, 0.0F);
    std::vector<float> buf_l(kSurroundFrames * 6U, 0.0F);
    std::vector<float> buf_ls(kSurroundFrames * 6U, 0.0F);
    for (std::size_t i = 0; i < kSurroundFrames; ++i) {
      const float s =
          0.5F * static_cast<float>(std::sin(kTwoPi * 1000.0 * static_cast<double>(i) / kRate));
      buf_lfe[i * 6U + 3U] = s;  // LFE
      buf_l[i * 6U + 0U] = s;    // Front Left
      buf_ls[i * 6U + 4U] = s;   // Back Left (Ls)
    }
    m_lfe.process_interleaved(buf_lfe, kSurroundFrames);
    m_l.process_interleaved(buf_l, kSurroundFrames);
    m_ls.process_interleaved(buf_ls, kSurroundFrames);

    EXPECT_FALSE(std::isfinite(m_lfe.integrated_lufs()));
    EXPECT_NEAR(m_ls.integrated_lufs() - m_l.integrated_lufs(), 10.0 * std::log10(1.41), 0.05);
  }
}

TEST(Loudness, Oversampled4xTruePeakDetectsIntersamplePeaks) {
  constexpr std::uint32_t kRate = 48000U;
  constexpr std::size_t kFrames = 2048U;

  // fs/4 45-degree phase signal [+1, +1, -1, -1, ...]:
  // Sample peak is 1.0 (0.0 dBFS), while reconstructed true intersample peak is sqrt(2) (+3.01 dBTP).
  std::vector<float> samples(kFrames);
  for (std::size_t i = 0; i < kFrames; ++i) {
    const std::size_t phase = i & 3U;
    samples[i] = (phase < 2U) ? 1.0F : -1.0F;
  }

  LoudnessMeter meter(kRate, ChannelLayout::mono());
  meter.process_interleaved(samples, kFrames);
  EXPECT_TRUE(meter.true_peak_dbtp() > 2.5);
  EXPECT_NEAR(meter.true_peak_dbtp(), 3.01, 0.6);

  // Even when sample peaks are below 0 dBFS (0.95 = -0.45 dBFS), true peak still exceeds 0 dBTP.
  for (float& s : samples) {
    s *= 0.95F;
  }
  meter.reset();
  meter.process_interleaved(samples, kFrames);
  EXPECT_TRUE(meter.true_peak_dbtp() > 0.0);
}

TEST(Loudness, TruePeakLimiterStrictlyBoundsCeilingAndResistsNaNInf) {
  constexpr std::uint32_t kRate = 48000U;
  constexpr std::uint32_t kCh = 2U;
  constexpr std::size_t kFrames = kRate;  // 1s

  TruePeakLimiter limiter(kRate, kCh, -1.0F);
  EXPECT_TRUE(limiter.latency_frames() > 0U && limiter.latency_frames() < 1024U);

  std::vector<float> buf(kFrames * kCh, 0.0F);
  for (std::size_t i = 0; i < kFrames; ++i) {
    // Mix of +6 dB sine and +6 dB intersample-peak square pattern.
    const float sine =
        2.0F * static_cast<float>(std::sin(kTwoPi * 1000.0 * static_cast<double>(i) / kRate));
    const float isp = ((i & 3U) < 2U) ? 1.8F : -1.8F;
    buf[i * 2U] = (i < kFrames / 2U) ? sine : isp;
    buf[i * 2U + 1U] = -buf[i * 2U];
  }
  // Inject NaN / +Inf / -Inf poison samples.
  buf[1000] = std::numeric_limits<float>::quiet_NaN();
  buf[1001] = std::numeric_limits<float>::infinity();
  buf[2000] = -std::numeric_limits<float>::infinity();

  limiter.process_interleaved(buf, kFrames);

  for (float s : buf) {
    EXPECT_TRUE(std::isfinite(s));
  }

  LoudnessMeter meter(kRate, ChannelLayout::stereo());
  meter.process_interleaved(buf, kFrames);
  EXPECT_TRUE(std::isfinite(meter.true_peak_dbtp()));
  EXPECT_TRUE(meter.true_peak_dbtp() <= -1.0 + 0.02);

  // Verify reset() restores clean state.
  limiter.reset();
  std::vector<float> silence(512U * kCh, 0.0F);
  limiter.process_interleaved(silence, 512U);
  for (float s : silence) {
    EXPECT_EQ(s, 0.0F);
  }
}

TEST(Loudness, AudioMixerOptionalTruePeakLimiterBoundsOutput) {
  InlineExecutor executor;
  AudioMixer mixer("tp_limit_mix", executor);
  EXPECT_FALSE(mixer.true_peak_limiter_enabled());

  mixer.enable_true_peak_limiter(-1.0F);
  EXPECT_TRUE(mixer.true_peak_limiter_enabled());
  EXPECT_NEAR(mixer.true_peak_ceiling_dbtp(), -1.0F, 1e-6F);

  constexpr std::uint32_t kRate = 48000U;
  constexpr std::int64_t kBlockFrames = 1024;
  LoudnessMeter meter(kRate, ChannelLayout::stereo());

  for (int b = 0; b < 20; ++b) {
    AudioRequest req;
    req.context.epoch = 1;
    req.range = SampleRange{static_cast<std::int64_t>(b) * kBlockFrames, kBlockFrames};
    req.output_format = AudioFormat{kRate, 2, ChannelLayout::stereo()};
    req.master_gain = 2.0F;
    auto pull = [b, kBlockFrames](TrackId, AudioRequest sub) -> Task<AudioResult> {
      AudioBlock blk = AudioBlock::silence(sub.output_format, sub.range.frames);
      for (std::int64_t i = 0; i < sub.range.frames; ++i) {
        const std::size_t idx = static_cast<std::size_t>(b * kBlockFrames + i);
        const float v = ((idx & 3U) < 2U) ? 1.0F : -1.0F;
        blk.channel_data(0)[i] = v;
        blk.channel_data(1)[i] = v;
      }
      co_return AudioResult::success(std::move(blk), sub.range);
    };
    const AudioResult res = yacut::core::sync_wait(mixer.mix(req, {1}, pull));
    ASSERT_EQ(res.status, ExecStatus::ok);
    const float* ptrs[2] = {res.samples.channel_data(0), res.samples.channel_data(1)};
    meter.process_planar(ptrs, static_cast<std::size_t>(res.samples.frames));
  }

  EXPECT_TRUE(std::isfinite(meter.true_peak_dbtp()));
  EXPECT_TRUE(meter.true_peak_dbtp() <= -1.0 + 0.02);
}

TEST(Loudness, ExporterTwoPassNormalizationTargetsMinus14LufsAndBoundsTruePeak) {
  const std::filesystem::path dir =
      std::filesystem::temp_directory_path() / "yacut_loudness_e2e_test";
  std::filesystem::create_directories(dir);
  TempDirGuard guard{dir};

  constexpr std::uint32_t kRate = 48000U;
  constexpr std::uint32_t kCh = 2U;
  constexpr std::size_t kFrames = kRate * 2U;  // 2 seconds

  // Quiet input (~-26 LUFS): 1 kHz stereo sine at amplitude 0.05 (~-26.0 dBFS).
  const std::filesystem::path in_wav = dir / "quiet_in.wav";
  std::vector<float> in_pcm(kFrames * kCh);
  for (std::size_t i = 0; i < kFrames; ++i) {
    const float s =
        0.05F * static_cast<float>(std::sin(kTwoPi * 1000.0 * static_cast<double>(i) / kRate));
    in_pcm[i * 2U] = s;
    in_pcm[i * 2U + 1U] = s;
  }
  ASSERT_TRUE(write_f32_wav(in_wav, kRate, kCh, in_pcm));

  auto opener = std::make_shared<FileExistsOpener>();
  EditorConfig ed_cfg;
  ed_cfg.resource_root = dir.string();
  ed_cfg.asset_opener = opener;
  auto created = YACutEditor::create(ed_cfg);
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(make_audio_only_draft(in_wav.filename().string(), 2000)).ok());

  const std::filesystem::path out_wav = dir / "normalized_out.wav";
  ExportConfig exp_cfg;
  exp_cfg.output_path = out_wav.string();
  exp_cfg.container.format = "wav";
  exp_cfg.video.enabled = false;
  exp_cfg.audio.enabled = true;
  exp_cfg.audio.codec = AudioExportCodec::pcm_f32le;
  exp_cfg.audio.sample_rate = kRate;
  exp_cfg.audio.channel_count = kCh;
  exp_cfg.audio.target_lufs = -14.0F;
  exp_cfg.audio.true_peak_limit_dbtp = -1.0F;

  ASSERT_TRUE(editor.attach_exporter(exp_cfg).ok());
  YACutExporter& exporter = editor.exporter();
  ASSERT_TRUE(exporter.start().ok());
  ASSERT_TRUE(exporter.wait().ok());
  EXPECT_EQ(exporter.snapshot().state, ExportState::completed);

  std::uint32_t out_rate = 0;
  std::uint32_t out_ch = 0;
  std::vector<float> out_pcm;
  ASSERT_TRUE(read_f32_wav(out_wav, out_rate, out_ch, out_pcm));
  EXPECT_EQ(out_rate, kRate);
  EXPECT_EQ(out_ch, kCh);
  EXPECT_TRUE(out_pcm.size() >= kRate * kCh);

  LoudnessMeter meter(out_rate, ChannelLayout::stereo());
  meter.process_interleaved(out_pcm, out_pcm.size() / out_ch);
  EXPECT_NEAR(meter.integrated_lufs(), -14.0, 0.5);
  EXPECT_TRUE(meter.true_peak_dbtp() <= -1.0 + 0.02);

  // Also verify muxed M4A (AAC) export exercises two-pass normalization cleanly.
  ASSERT_TRUE(editor.detach_target().ok());
  const std::filesystem::path out_m4a = dir / "normalized_out.m4a";
  ExportConfig m4a_cfg;
  m4a_cfg.output_path = out_m4a.string();
  m4a_cfg.container.format = "m4a";
  m4a_cfg.video.enabled = false;
  m4a_cfg.audio.enabled = true;
  m4a_cfg.audio.codec = AudioExportCodec::aac_lc;
  m4a_cfg.audio.sample_rate = kRate;
  m4a_cfg.audio.channel_count = kCh;
  m4a_cfg.audio.bitrate_bps = 192000U;
  m4a_cfg.audio.target_lufs = -16.0F;
  m4a_cfg.audio.true_peak_limit_dbtp = -1.0F;
  ASSERT_TRUE(editor.attach_exporter(m4a_cfg).ok());
  ASSERT_TRUE(exporter.start().ok());
  ASSERT_TRUE(exporter.wait().ok());
  EXPECT_EQ(exporter.snapshot().state, ExportState::completed);
  EXPECT_TRUE(exporter.snapshot().bytes_written > 0U);

  // Also verify pure silence input does not produce NaN/Inf or blow up gain.
  auto silent_editor_created = YACutEditor::create(ed_cfg);
  ASSERT_TRUE(silent_editor_created.has_value());
  YACutEditor& silent_editor = *silent_editor_created.value();
  const std::filesystem::path silent_in = dir / "silent_in.wav";
  std::vector<float> silent_pcm(kRate * kCh, 0.0F);
  ASSERT_TRUE(write_f32_wav(silent_in, kRate, kCh, silent_pcm));
  ASSERT_TRUE(silent_editor.load(make_audio_only_draft(silent_in.filename().string(), 1000)).ok());

  const std::filesystem::path silent_out = dir / "silent_out.wav";
  exp_cfg.output_path = silent_out.string();
  ASSERT_TRUE(silent_editor.attach_exporter(exp_cfg).ok());
  YACutExporter& silent_exporter = silent_editor.exporter();
  ASSERT_TRUE(silent_exporter.start().ok());
  ASSERT_TRUE(silent_exporter.wait().ok());
  EXPECT_EQ(silent_exporter.snapshot().state, ExportState::completed);

  std::vector<float> out_silent;
  ASSERT_TRUE(read_f32_wav(silent_out, out_rate, out_ch, out_silent));
  std::size_t non_finite = 0;
  float max_abs = 0.0F;
  for (float s : out_silent) {
    if (!std::isfinite(s)) {
      ++non_finite;
    } else {
      max_abs = std::max(max_abs, std::fabs(s));
    }
  }
  EXPECT_EQ(non_finite, std::size_t{0});
  EXPECT_NEAR(max_abs, 0.0F, 1e-6F);
}

TEST(Loudness, StressLongMultiBlockStreamingSilenceAndBursts) {
  constexpr std::uint32_t kRate = 48000U;
  constexpr std::uint32_t kCh = 2U;
  constexpr std::size_t kTotalFrames = kRate * 30U;  // 30 seconds (300 hops)

  TruePeakLimiter limiter(kRate, kCh, -1.0F);
  LoudnessMeter meter(kRate, ChannelLayout::stereo());

  const std::size_t chunk_sizes[] = {137U, 512U, 1024U, 2048U, 333U};
  std::size_t chunk_idx = 0;
  std::size_t processed = 0;
  std::vector<float> buf;

  while (processed < kTotalFrames) {
    const std::size_t n = std::min(chunk_sizes[chunk_idx % 5U], kTotalFrames - processed);
    ++chunk_idx;
    buf.resize(n * kCh);
    for (std::size_t i = 0; i < n; ++i) {
      const std::size_t global_f = processed + i;
      const std::size_t sec = global_f / kRate;
      float s = 0.0F;
      if (sec % 6U == 0U || sec % 6U == 1U) {
        // Pure silence segment.
        s = 0.0F;
      } else if (sec % 6U == 2U || sec % 6U == 3U) {
        // Quiet -32 dBFS tone (should be gated out by -10 LU relative gate against hot bursts).
        s = 0.025F *
            static_cast<float>(std::sin(kTwoPi * 440.0 * static_cast<double>(global_f) / kRate));
      } else {
        // Hot +6 dB burst with intersample peaks.
        s = ((global_f & 3U) < 2U) ? 2.0F : -2.0F;
      }
      buf[i * 2U] = s;
      buf[i * 2U + 1U] = s;
    }

    limiter.process_interleaved(buf, n);
    for (float v : buf) {
      EXPECT_TRUE(std::isfinite(v));
    }
    meter.process_interleaved(buf, n);
    processed += n;
  }

  EXPECT_TRUE(meter.gated_block_count() > 100U);
  EXPECT_TRUE(std::isfinite(meter.integrated_lufs()));
  EXPECT_TRUE(std::isfinite(meter.short_term_lufs()));
  EXPECT_TRUE(meter.true_peak_dbtp() <= -1.0 + 0.02);
  // Hot bursts limited to ~-1 dBTP dominate the relative gate, so integrated loudness > -8 LUFS.
  EXPECT_TRUE(meter.integrated_lufs() > -8.0);
}

TEST(Loudness, CombinedBlendModesTimeStretchAndLoudnessExportStress) {
  const std::filesystem::path dir =
      std::filesystem::temp_directory_path() / "yacut_combined_blend_stretch_loudness_test";
  std::filesystem::create_directories(dir);
  TempDirGuard guard{dir};

  auto write_solid_bmp = [](const std::filesystem::path& path, std::uint8_t r, std::uint8_t g,
                            std::uint8_t b) -> bool {
    constexpr std::uint32_t kW = 64U;
    constexpr std::uint32_t kH = 64U;
    constexpr std::uint32_t kPixelBytes = kW * kH * 3U;
    constexpr std::uint32_t kFileSize = 54U + kPixelBytes;
    std::uint8_t hdr[54] = {};
    hdr[0] = 'B';
    hdr[1] = 'M';
    hdr[2] = static_cast<std::uint8_t>(kFileSize & 0xFFU);
    hdr[3] = static_cast<std::uint8_t>((kFileSize >> 8U) & 0xFFU);
    hdr[4] = static_cast<std::uint8_t>((kFileSize >> 16U) & 0xFFU);
    hdr[5] = static_cast<std::uint8_t>((kFileSize >> 24U) & 0xFFU);
    hdr[10] = 54U;
    hdr[14] = 40U;
    hdr[18] = static_cast<std::uint8_t>(kW);
    hdr[22] = static_cast<std::uint8_t>(kH);
    hdr[26] = 1U;
    hdr[28] = 24U;
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs) {
      return false;
    }
    ofs.write(reinterpret_cast<const char*>(hdr), sizeof(hdr));
    std::vector<std::uint8_t> row(kW * 3U);
    for (std::uint32_t x = 0; x < kW; ++x) {
      row[x * 3U + 0U] = b;
      row[x * 3U + 1U] = g;
      row[x * 3U + 2U] = r;
    }
    for (std::uint32_t y = 0; y < kH; ++y) {
      ofs.write(reinterpret_cast<const char*>(row.data()),
                static_cast<std::streamsize>(row.size()));
    }
    return ofs.good();
  };

  ASSERT_TRUE(write_solid_bmp(dir / "base.bmp", 140U, 90U, 70U));
  ASSERT_TRUE(write_solid_bmp(dir / "layer_screen.bmp", 60U, 120U, 180U));
  ASSERT_TRUE(write_solid_bmp(dir / "layer_overlay.bmp", 190U, 110U, 60U));
  ASSERT_TRUE(write_solid_bmp(dir / "layer_soft.bmp", 100U, 170U, 130U));

  constexpr std::uint32_t kRate = 48000U;
  constexpr std::uint32_t kCh = 2U;
  constexpr std::size_t kFrames = kRate * 2U;
  std::vector<float> in_pcm(kFrames * kCh);
  for (std::size_t i = 0; i < kFrames; ++i) {
    const float s =
        0.08F * static_cast<float>(std::sin(kTwoPi * 440.0 * static_cast<double>(i) / kRate));
    in_pcm[i * 2U] = s;
    in_pcm[i * 2U + 1U] = s;
  }
  ASSERT_TRUE(write_f32_wav(dir / "tone.wav", kRate, kCh, in_pcm));

  const std::string draft_json = R"({
    "version": 2,
    "canvas": { "width": 128, "height": 128 },
    "assets": {
      "img0": "base.bmp",
      "img1": "layer_screen.bmp",
      "img2": "layer_overlay.bmp",
      "img3": "layer_soft.bmp",
      "aud0": "tone.wav"
    },
    "tracks": [
      { "id": "v0", "kind": "video", "clips": [
        { "id": "c0", "type": "image", "asset": "img0", "layer": 0, "timeline": { "start": 0, "end": 1000 } }
      ]},
      { "id": "v1", "kind": "video", "clips": [
        { "id": "c1", "type": "image", "asset": "img1", "layer": 1, "timeline": { "start": 0, "end": 1000 } }
      ]},
      { "id": "v2", "kind": "video", "clips": [
        { "id": "c2", "type": "image", "asset": "img2", "layer": 2, "timeline": { "start": 0, "end": 1000 } }
      ]},
      { "id": "v3", "kind": "video", "clips": [
        { "id": "c3", "type": "image", "asset": "img3", "layer": 3, "timeline": { "start": 0, "end": 1000 } }
      ]},
      { "id": "a0", "kind": "audio", "clips": [
        { "id": "ca0", "type": "audio", "asset": "aud0", "layer": 0,
          "timeline": { "start": 0, "end": 1000 },
          "source": { "in": 0 },
          "speed": 1.5,
          "preserve_pitch": true }
      ]}
    ],
    "params": {
      "clips": {
        "c1": { "blend_mode": "screen", "opacity": 0.75 },
        "c2": { "blend_mode": "overlay", "opacity": 0.65 },
        "c3": { "blend_mode": "soft_light", "opacity": 0.8 }
      }
    }
  })";

  auto opener = std::make_shared<FileExistsOpener>();
  EditorConfig ed_cfg;
  ed_cfg.resource_root = dir.string();
  ed_cfg.asset_opener = opener;
  auto created = YACutEditor::create(ed_cfg);
  ASSERT_TRUE(created.has_value());
  YACutEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(draft_json).ok());

  const std::filesystem::path out_mp4 = dir / "combined_out.mp4";
  ExportConfig exp_cfg;
  exp_cfg.output_path = out_mp4.string();
  exp_cfg.container.format = "mp4";
  exp_cfg.video.enabled = true;
  exp_cfg.video.width = 128U;
  exp_cfg.video.height = 128U;
  exp_cfg.audio.enabled = true;
  exp_cfg.audio.codec = AudioExportCodec::aac_lc;
  exp_cfg.audio.sample_rate = kRate;
  exp_cfg.audio.channel_count = kCh;
  exp_cfg.audio.bitrate_bps = 192000U;
  exp_cfg.audio.target_lufs = -14.0F;
  exp_cfg.audio.true_peak_limit_dbtp = -1.0F;

  ASSERT_TRUE(editor.attach_exporter(exp_cfg).ok());
  YACutExporter& exporter = editor.exporter();
  ASSERT_TRUE(exporter.start().ok());
  ASSERT_TRUE(exporter.wait().ok());
  EXPECT_EQ(exporter.snapshot().state, ExportState::completed);
  EXPECT_TRUE(exporter.snapshot().bytes_written > 0U);
  EXPECT_TRUE(std::filesystem::exists(out_mp4));
}
