// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "support/test_framework.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "yacut/cli/cli.hpp"
#include "yacut/config.hpp"

namespace {

using nlohmann::json;
using namespace yacut::cli;

std::string sample_mp4_path() {
  return (std::filesystem::path(YACUT_SOURCE_DIR) / "tests" / "data" / "media-720p" /
          "BigBuckBunny-720p.mp4")
      .generic_string();
}

std::string sample_av_mp4_path() {
  return (std::filesystem::path(YACUT_SOURCE_DIR) / "tests" / "data" / "media-720p" /
          "BigBuckBunny-720p-av.mp4")
      .generic_string();
}

std::string sample_media_root() {
  return (std::filesystem::path(YACUT_SOURCE_DIR) / "tests" / "data" / "media-720p")
      .generic_string();
}

struct TempDirGuard {
  std::filesystem::path dir;

  explicit TempDirGuard(std::string_view tag) {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    dir = std::filesystem::temp_directory_path() /
          ("yacut_cli_sdk_test_" + std::string(tag) + "_" + std::to_string(stamp));
    std::filesystem::create_directories(dir);
  }

  ~TempDirGuard() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
};

void write_file_text(const std::filesystem::path& path, std::string_view text) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(text.data(), static_cast<std::streamsize>(text.size()));
}

std::string make_draft_json(std::string_view asset_rel_path, std::int64_t end_ms) {
  const json doc = {
      {"version", 1},
      {"canvas", {{"width", 640}, {"height", 360}}},
      {"assets", {{"a1", {{"path", asset_rel_path}}}}},
      {"tracks",
       json::array({
           {
               {"id", "v1"},
               {"kind", "video"},
               {"clips",
                json::array({
                    {
                        {"id", "c1"},
                        {"type", "video"},
                        {"asset", "a1"},
                        {"layer", 0},
                        {"timeline", {{"start", 0}, {"end", end_ms}}},
                        {"source", {{"in", 0}}},
                    },
                })},
           },
       })},
  };
  return doc.dump(2);
}

std::string quote_arg(std::string_view s) {
  std::string out;
  out.push_back('"');
  for (char ch : s) {
    if (ch == '"' || ch == '\\') {
      out.push_back('\\');
    }
    out.push_back(ch);
  }
  out.push_back('"');
  return out;
}

std::string cpu_export_preset_name() {
#if YACUT_ALLOW_GPL_CODECS
  return "web_compat_h264";
#else
  return "proxy_prores";
#endif
}

std::string cpu_export_ext() {
#if YACUT_ALLOW_GPL_CODECS
  return ".mp4";
#else
  return ".mov";
#endif
}

}  // namespace

TEST(YacutCliSdk, TokenizeCommandLineEdgeCases) {
  {
    const auto res = tokenize_command_line("probe \"my video \\\"1\\\".mp4\" 'single arg' --json");
    ASSERT_TRUE(res.has_value());
    ASSERT_EQ(res.value().size(), 4U);
    EXPECT_EQ(res.value()[0], "probe");
    EXPECT_EQ(res.value()[1], "my video \"1\".mp4");
    EXPECT_EQ(res.value()[2], "single arg");
    EXPECT_EQ(res.value()[3], "--json");
  }
  {
    // Ordinary backslashes inside double quotes (e.g. Windows paths) are preserved.
    const auto res = tokenize_command_line("probe \"C:\\media\\clip.mp4\"");
    ASSERT_TRUE(res.has_value());
    ASSERT_EQ(res.value().size(), 2U);
    EXPECT_EQ(res.value()[1], "C:\\media\\clip.mp4");
  }
  {
    // Unterminated quote returns invalid_argument.
    const auto bad1 = tokenize_command_line("probe \"unterminated.mp4");
    EXPECT_FALSE(bad1.has_value());
    const auto bad2 = tokenize_command_line("probe 'unterminated.mp4");
    EXPECT_FALSE(bad2.has_value());
  }
  {
    // Unterminated quote through run_command returns usage_error JSON envelope.
    CliRunOptions opts{};
    opts.default_json = true;
    const CliResult res = run_command("probe \"unterminated", opts);
    EXPECT_EQ(res.exit_code, ExitCode::usage_error);
    const json parsed = json::parse(res.stdout_text);
    EXPECT_FALSE(parsed.at("ok").get<bool>());
    EXPECT_EQ(parsed.at("error").at("code").get<std::string>(), "invalid_command_line");
  }
}

TEST(YacutCliSdk, LeadingProgramNameAndCommandReference) {
  CliSessionConfig cfg{};
  cfg.default_json = true;
  CliSession session(cfg);

  const CliResult r1 = session.run_command("yacut --version");
  ASSERT_EQ(r1.exit_code, ExitCode::ok);
  const json j1 = json::parse(r1.stdout_text);
  EXPECT_TRUE(j1.at("ok").get<bool>());
  EXPECT_EQ(j1.at("command").get<std::string>(), "version");

  const CliResult r2 = session.run_command("YACUT.EXE presets");
  ASSERT_EQ(r2.exit_code, ExitCode::ok);
  const json j2 = json::parse(r2.stdout_text);
  EXPECT_TRUE(j2.at("ok").get<bool>());
  EXPECT_EQ(j2.at("command").get<std::string>(), "presets");

  const std::string_view ref = command_reference_markdown();
  EXPECT_FALSE(ref.empty());
  EXPECT_TRUE(ref.find("inspect-video") != std::string_view::npos);
  EXPECT_TRUE(ref.find("Cancelled") != std::string_view::npos);
}

TEST(YacutCliSdk, WorkingDirAndSandboxRootIsolation) {
  TempDirGuard tmp("sandbox");
  const std::filesystem::path ws = tmp.dir / "workspace";
  const std::filesystem::path outside = tmp.dir / "outside";
  std::filesystem::create_directories(ws);
  std::filesystem::create_directories(outside);

  // Copy sample media into workspace so relative path works cleanly inside sandbox.
  const std::filesystem::path ws_mp4 = ws / "clip.mp4";
  std::filesystem::copy_file(sample_mp4_path(), ws_mp4);
  const std::filesystem::path outside_mp4 = outside / "secret.mp4";
  std::filesystem::copy_file(sample_mp4_path(), outside_mp4);

  const std::filesystem::path cwd_before = std::filesystem::current_path();

  CliSessionConfig cfg{};
  cfg.working_dir = ws.generic_string();
  cfg.sandbox_root = ws.generic_string();
  cfg.default_json = true;
  CliSession session(cfg);

  // Relative path inside working_dir / sandbox_root succeeds.
  const CliResult ok_res = session.run_command("probe clip.mp4");
  ASSERT_EQ(ok_res.exit_code, ExitCode::ok);
  const json ok_json = json::parse(ok_res.stdout_text);
  EXPECT_TRUE(ok_json.at("ok").get<bool>());
  EXPECT_EQ(ok_json.at("data").at("kind").get<std::string>(), "video");

  // Relative path traversal outside sandbox_root is blocked.
  const CliResult trav_res = session.run_command("probe ../outside/secret.mp4");
  ASSERT_EQ(trav_res.exit_code, ExitCode::usage_error);
  const json trav_json = json::parse(trav_res.stdout_text);
  EXPECT_FALSE(trav_json.at("ok").get<bool>());
  EXPECT_EQ(trav_json.at("error").at("code").get<std::string>(), "path_outside_sandbox");

  // Absolute path outside sandbox_root is blocked.
  const CliResult abs_res =
      session.run_command("probe " + quote_arg(outside_mp4.generic_string()));
  ASSERT_EQ(abs_res.exit_code, ExitCode::usage_error);
  const json abs_json = json::parse(abs_res.stdout_text);
  EXPECT_EQ(abs_json.at("error").at("code").get<std::string>(), "path_outside_sandbox");

  // Output path escaping sandbox_root is blocked.
  const CliResult out_res =
      session.run_command("inspect-video clip.mp4 -o ../outside/leak.png --at 100");
  ASSERT_EQ(out_res.exit_code, ExitCode::usage_error);
  const json out_json = json::parse(out_res.stdout_text);
  EXPECT_EQ(out_json.at("error").at("code").get<std::string>(), "path_outside_sandbox");

  // Process global cwd must remain untouched.
  EXPECT_EQ(std::filesystem::current_path(), cwd_before);
}

TEST(YacutCliSdk, ConcurrentCommandsDoNotInterleaveOutput) {
  CliSessionConfig cfg{};
  cfg.default_json = true;
  CliSession session(cfg);

  const std::string mp4 = sample_mp4_path();
  const std::string av_mp4 = sample_av_mp4_path();
  ASSERT_TRUE(std::filesystem::exists(mp4));
  ASSERT_TRUE(std::filesystem::exists(av_mp4));

  constexpr int kThreads = 8;
  std::vector<std::thread> workers;
  std::vector<CliResult> results(static_cast<std::size_t>(kThreads));

  for (int i = 0; i < kThreads; ++i) {
    workers.emplace_back([&, i]() {
      if (i % 4 == 0) {
        results[static_cast<std::size_t>(i)] = session.run_command("probe " + quote_arg(mp4));
      } else if (i % 4 == 1) {
        results[static_cast<std::size_t>(i)] = session.run_command("presets");
      } else if (i % 4 == 2) {
        results[static_cast<std::size_t>(i)] = session.run_command("doctor");
      } else {
        results[static_cast<std::size_t>(i)] =
            session.run_command("audio analyze " + quote_arg(av_mp4));
      }
    });
  }
  for (auto& t : workers) {
    t.join();
  }

  for (int i = 0; i < kThreads; ++i) {
    const CliResult& r = results[static_cast<std::size_t>(i)];
    ASSERT_EQ(r.exit_code, ExitCode::ok);
    const json parsed = json::parse(r.stdout_text);
    EXPECT_TRUE(parsed.at("ok").get<bool>());
    if (i % 4 == 0) {
      EXPECT_EQ(parsed.at("command").get<std::string>(), "probe");
    } else if (i % 4 == 1) {
      EXPECT_EQ(parsed.at("command").get<std::string>(), "presets");
    } else if (i % 4 == 2) {
      EXPECT_EQ(parsed.at("command").get<std::string>(), "doctor");
    } else {
      EXPECT_EQ(parsed.at("command").get<std::string>(), "audio analyze");
    }
  }
  EXPECT_EQ(session.active_command_count(), 0U);
}

TEST(YacutCliSdk, ExportStreamingAndCancellation) {
  TempDirGuard tmp("cancel_export");
  const std::filesystem::path draft_path = tmp.dir / "long_draft.json";
  const std::filesystem::path out_video = tmp.dir / ("cancelled" + cpu_export_ext());
  write_file_text(draft_path, make_draft_json("BigBuckBunny-720p.mp4", 8000));

  CliSessionConfig cfg{};
  cfg.default_json = true;
  CliSession session(cfg);

  auto cancel_src = std::make_shared<CliCancelSource>();
  std::atomic<int> progress_events{0};
  std::atomic<bool> returned{false};
  std::atomic<bool> callback_after_return{false};

  CliRunOptions opts{};
  opts.cancel_source = cancel_src;
  opts.on_stdout = [&](std::string_view line) {
    if (returned.load(std::memory_order_acquire)) {
      callback_after_return.store(true, std::memory_order_release);
    }
    if (line.find("\"progress\"") != std::string_view::npos) {
      if (progress_events.fetch_add(1, std::memory_order_relaxed) == 0) {
        cancel_src->cancel();
      }
    }
  };

  const std::string cmd = "export " + quote_arg(draft_path.generic_string()) + " -o " +
                          quote_arg(out_video.generic_string()) + " --preset " +
                          cpu_export_preset_name() + " --cpu --resource-root " +
                          quote_arg(sample_media_root());

  // Fallback timer thread in case progress callback doesn't fire quickly on fast machines.
  std::thread fallback_canceller([&]() {
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    cancel_src->cancel();
  });

  const CliResult res = session.run_command(cmd, opts);
  returned.store(true, std::memory_order_release);
  fallback_canceller.join();

  EXPECT_FALSE(callback_after_return.load());
  // Either cancelled in-flight (ExitCode::cancelled) or completed extremely fast (ExitCode::ok).
  EXPECT_TRUE(res.exit_code == ExitCode::cancelled || res.exit_code == ExitCode::ok);

  // Every stdout line must be valid JSON, and the final line must be event == "result".
  std::istringstream lines(res.stdout_text);
  std::string line;
  std::vector<json> events;
  while (std::getline(lines, line)) {
    if (!line.empty()) {
      events.push_back(json::parse(line));
    }
  }
  ASSERT_FALSE(events.empty());
  EXPECT_EQ(events.back().at("event").get<std::string>(), "result");
  if (res.exit_code == ExitCode::cancelled) {
    EXPECT_FALSE(events.back().at("ok").get<bool>());
    EXPECT_EQ(events.back().at("error").at("code").get<std::string>(), "cancelled");
  }
}

TEST(YacutCliSdk, DestroySessionConcurrentlyWithInFlightCommands) {
  TempDirGuard tmp("concurrent_dtor");
  const std::filesystem::path draft_path = tmp.dir / "short.json";
  write_file_text(draft_path, make_draft_json("BigBuckBunny-720p.mp4", 4000));

  for (int iter = 0; iter < 6; ++iter) {
    CliSessionConfig cfg{};
    cfg.default_json = true;
    auto session = std::make_shared<CliSession>(cfg);

    const std::filesystem::path out_video =
        tmp.dir / ("out_" + std::to_string(iter) + cpu_export_ext());
    const std::string export_cmd = "export " + quote_arg(draft_path.generic_string()) + " -o " +
                                   quote_arg(out_video.generic_string()) + " --preset " +
                                   cpu_export_preset_name() + " --cpu --resource-root " +
                                   quote_arg(sample_media_root());
    const std::string probe_cmd = "probe " + quote_arg(sample_mp4_path());

    std::atomic<bool> started{false};
    CliResult export_res{};
    CliResult probe_res{};

    std::thread t_export([session, export_cmd, &started, &export_res]() {
      started.store(true, std::memory_order_release);
      export_res = session->run_command(export_cmd);
    });
    std::thread t_probe([session, probe_cmd, &probe_res]() {
      probe_res = session->run_command(probe_cmd);
    });

    while (!started.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(15));

    // Close and drop our external reference while worker threads may still be active.
    session->close();
    EXPECT_TRUE(session->is_closed());

    // Subsequent commands on a closed session are rejected immediately.
    const CliResult rejected = session->run_command("presets");
    EXPECT_EQ(rejected.exit_code, ExitCode::cancelled);

    session.reset();

    t_export.join();
    t_probe.join();

    EXPECT_TRUE(export_res.exit_code == ExitCode::cancelled ||
                export_res.exit_code == ExitCode::ok);
    EXPECT_TRUE(probe_res.exit_code == ExitCode::cancelled || probe_res.exit_code == ExitCode::ok);
  }
}

TEST(YacutCliSdk, WaitAllFromCallbackDoesNotDeadlock) {
  CliSessionConfig cfg{};
  cfg.default_json = true;
  CliSession session(cfg);

  CliRunOptions opts{};
  bool callback_ran = false;
  opts.on_stdout = [&](std::string_view) {
    callback_ran = true;
    // Must detect self-thread and return immediately without deadlocking.
    session.wait_all();
  };

  const CliResult res = session.run_command("--version", opts);
  ASSERT_EQ(res.exit_code, ExitCode::ok);
  EXPECT_TRUE(callback_ran);
  session.wait_all();
  EXPECT_EQ(session.active_command_count(), 0U);
}
