// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "support/test_framework.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "yacut/config.hpp"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <poll.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

using nlohmann::json;

struct ProcessResult {
  int exit_code = -1;
  std::string stdout_text;
  std::string stderr_text;
};

#if defined(_WIN32)
std::wstring utf8_to_wide(std::string_view utf8) {
  if (utf8.empty()) {
    return {};
  }
  const int needed = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
                                         nullptr, 0);
  if (needed <= 0) {
    return {};
  }
  std::wstring out(static_cast<std::size_t>(needed), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), needed);
  return out;
}

std::wstring quote_win32_arg(std::string_view arg) {
  const std::wstring w = utf8_to_wide(arg);
  if (w.empty()) {
    return L"\"\"";
  }
  if (w.find_first_of(L" \t\"") == std::wstring::npos) {
    return w;
  }
  std::wstring out = L"\"";
  std::size_t backslashes = 0;
  for (wchar_t ch : w) {
    if (ch == L'\\') {
      ++backslashes;
    } else if (ch == L'"') {
      out.append(backslashes * 2 + 1, L'\\');
      out.push_back(L'"');
      backslashes = 0;
    } else {
      out.append(backslashes, L'\\');
      out.push_back(ch);
      backslashes = 0;
    }
  }
  out.append(backslashes * 2, L'\\');
  out.push_back(L'"');
  return out;
}

void read_all_handle(HANDLE h, std::string& dst) {
  char buf[4096];
  DWORD n = 0;
  while (ReadFile(h, buf, sizeof(buf), &n, nullptr) && n > 0) {
    dst.append(buf, static_cast<std::size_t>(n));
  }
}

ProcessResult run_cli_process(const std::vector<std::string>& args) {
  ProcessResult res;
  SECURITY_ATTRIBUTES sa{};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;

  HANDLE out_read = nullptr;
  HANDLE out_write = nullptr;
  HANDLE err_read = nullptr;
  HANDLE err_write = nullptr;
  if (!CreatePipe(&out_read, &out_write, &sa, 0) || !CreatePipe(&err_read, &err_write, &sa, 0)) {
    if (out_read) CloseHandle(out_read);
    if (out_write) CloseHandle(out_write);
    if (err_read) CloseHandle(err_read);
    if (err_write) CloseHandle(err_write);
    return res;
  }
  SetHandleInformation(out_read, HANDLE_FLAG_INHERIT, 0);
  SetHandleInformation(err_read, HANDLE_FLAG_INHERIT, 0);

  std::wstring cmdline = quote_win32_arg(YACUT_CLI_EXE_PATH);
  for (const std::string& a : args) {
    cmdline.push_back(L' ');
    cmdline.append(quote_win32_arg(a));
  }

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdOutput = out_write;
  si.hStdError = err_write;
  si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

  PROCESS_INFORMATION pi{};
  const BOOL ok = CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, TRUE,
                                 CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
  CloseHandle(out_write);
  CloseHandle(err_write);

  if (!ok) {
    CloseHandle(out_read);
    CloseHandle(err_read);
    return res;
  }

  // 并发排空 stdout 与 stderr，防止子进程 stderr 输出超过管道缓冲区时发生写阻塞死锁。
  std::thread err_thread([err_read, &res]() { read_all_handle(err_read, res.stderr_text); });
  read_all_handle(out_read, res.stdout_text);
  err_thread.join();
  CloseHandle(out_read);
  CloseHandle(err_read);

  WaitForSingleObject(pi.hProcess, INFINITE);
  DWORD code = 0;
  if (GetExitCodeProcess(pi.hProcess, &code)) {
    res.exit_code = static_cast<int>(code);
  }
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return res;
}
#else
ProcessResult run_cli_process(const std::vector<std::string>& args) {
  ProcessResult res;
  int out_pipe[2] = {-1, -1};
  int err_pipe[2] = {-1, -1};
  if (pipe(out_pipe) != 0 || pipe(err_pipe) != 0) {
    return res;
  }
  const pid_t pid = fork();
  if (pid < 0) {
    close(out_pipe[0]);
    close(out_pipe[1]);
    close(err_pipe[0]);
    close(err_pipe[1]);
    return res;
  }
  if (pid == 0) {
    dup2(out_pipe[1], STDOUT_FILENO);
    dup2(err_pipe[1], STDERR_FILENO);
    close(out_pipe[0]);
    close(out_pipe[1]);
    close(err_pipe[0]);
    close(err_pipe[1]);
    std::vector<char*> argv;
    std::string exe(YACUT_CLI_EXE_PATH);
    argv.push_back(exe.data());
    std::vector<std::string> copy = args;
    for (std::string& a : copy) {
      argv.push_back(a.data());
    }
    argv.push_back(nullptr);
    execv(exe.c_str(), argv.data());
    _exit(127);
  }
  close(out_pipe[1]);
  close(err_pipe[1]);
  // 使用 poll() 并发排空 stdout 与 stderr，避免子进程大量日志/Sanitizer 报告撑满 64KB 管道导致死锁。
  struct pollfd fds[2]{};
  fds[0].fd = out_pipe[0];
  fds[0].events = POLLIN;
  fds[1].fd = err_pipe[0];
  fds[1].events = POLLIN;
  int open_count = 2;
  char buf[4096];
  while (open_count > 0) {
    const int pr = poll(fds, 2, -1);
    if (pr < 0) {
      if (errno == EINTR) {
        continue;
      }
      break;
    }
    for (int i = 0; i < 2; ++i) {
      if (fds[i].fd < 0 || fds[i].revents == 0) {
        continue;
      }
      const auto revents = static_cast<unsigned int>(fds[i].revents);
      const auto kReadMask = static_cast<unsigned int>(POLLIN) | static_cast<unsigned int>(POLLHUP);
      const auto kErrMask = static_cast<unsigned int>(POLLERR) | static_cast<unsigned int>(POLLNVAL);
      if ((revents & kReadMask) != 0U) {
        const ssize_t n = read(fds[i].fd, buf, sizeof(buf));
        if (n > 0) {
          (i == 0 ? res.stdout_text : res.stderr_text).append(buf, static_cast<std::size_t>(n));
        } else if (n == 0 || errno != EINTR) {
          close(fds[i].fd);
          fds[i].fd = -1;
          --open_count;
        }
      } else if ((revents & kErrMask) != 0U) {
        close(fds[i].fd);
        fds[i].fd = -1;
        --open_count;
      }
    }
  }
  if (fds[0].fd >= 0) {
    close(fds[0].fd);
  }
  if (fds[1].fd >= 0) {
    close(fds[1].fd);
  }
  int status = 0;
  if (waitpid(pid, &status, 0) >= 0 && WIFEXITED(status)) {
    res.exit_code = WEXITSTATUS(status);
  }
  return res;
}
#endif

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
          ("yacut_cli_test_" + std::string(tag) + "_" + std::to_string(stamp));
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

std::string make_short_draft_json(std::string_view asset_rel_path) {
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
                        {"timeline", {{"start", 0}, {"end", 1000}}},
                        {"source", {{"in", 0}}},
                    },
                })},
           },
       })},
  };
  return doc.dump(2);
}

}  // namespace

TEST(YacutCli, HelpAndVersion) {
  const ProcessResult help_res = run_cli_process({"--help"});
  EXPECT_EQ(help_res.exit_code, 0);
  EXPECT_TRUE(help_res.stdout_text.find("yacut") != std::string::npos);

  const ProcessResult ver_res = run_cli_process({"--version", "--json"});
  ASSERT_EQ(ver_res.exit_code, 0);
  const json parsed = json::parse(ver_res.stdout_text);
  EXPECT_TRUE(parsed.at("ok").get<bool>());
  EXPECT_EQ(parsed.at("command").get<std::string>(), "version");
  EXPECT_FALSE(parsed.at("data").at("version").get<std::string>().empty());
}

TEST(YacutCli, BadArgsReturnsExitCode2) {
  const ProcessResult unknown_cmd = run_cli_process({"nonexistent-cmd", "--json"});
  ASSERT_EQ(unknown_cmd.exit_code, 2);
  const json j1 = json::parse(unknown_cmd.stdout_text);
  EXPECT_FALSE(j1.at("ok").get<bool>());
  EXPECT_EQ(j1.at("error").at("code").get<std::string>(), "unknown_command");

  const ProcessResult missing_arg = run_cli_process({"probe", "--json"});
  ASSERT_EQ(missing_arg.exit_code, 2);
  const json j2 = json::parse(missing_arg.stdout_text);
  EXPECT_FALSE(j2.at("ok").get<bool>());

  const ProcessResult bad_preset =
      run_cli_process({"validate", "dummy.json", "--preset", "no_such_preset", "--json"});
  ASSERT_EQ(bad_preset.exit_code, 2);
  const json j3 = json::parse(bad_preset.stdout_text);
  EXPECT_FALSE(j3.at("ok").get<bool>());
  EXPECT_EQ(j3.at("error").at("code").get<std::string>(), "invalid_preset");
}

TEST(YacutCli, PresetsJson) {
  const ProcessResult res = run_cli_process({"presets", "--json"});
  ASSERT_EQ(res.exit_code, 0);
  const json parsed = json::parse(res.stdout_text);
  ASSERT_TRUE(parsed.at("ok").get<bool>());
  EXPECT_EQ(parsed.at("command").get<std::string>(), "presets");
  const auto& workflows = parsed.at("data").at("workflow_presets");
  const auto& exports = parsed.at("data").at("export_presets");
  EXPECT_EQ(workflows.size(), 5U);
  EXPECT_EQ(exports.size(), 17U);
  EXPECT_TRUE(workflows[0].contains("reference_width"));
  EXPECT_TRUE(exports[0].contains("group"));
  EXPECT_TRUE(exports[0].contains("target_lufs"));
}

TEST(YacutCli, ProbeMediaJson) {
  const std::string mp4 = sample_mp4_path();
  ASSERT_TRUE(std::filesystem::exists(mp4));

  const ProcessResult res = run_cli_process({"probe", mp4, "--json"});
  ASSERT_EQ(res.exit_code, 0);
  const json parsed = json::parse(res.stdout_text);
  ASSERT_TRUE(parsed.at("ok").get<bool>());
  EXPECT_EQ(parsed.at("command").get<std::string>(), "probe");

  const auto& data = parsed.at("data");
  EXPECT_EQ(data.at("kind").get<std::string>(), "video");
  EXPECT_TRUE(data.at("duration_ms").get<std::int64_t>() > 0);
  ASSERT_FALSE(data.at("video").is_null());
  EXPECT_EQ(data.at("video").at("width").get<std::uint32_t>(), 1280U);
  EXPECT_EQ(data.at("video").at("height").get<std::uint32_t>(), 720U);
  EXPECT_EQ(data.at("video").at("display_width").get<std::uint32_t>(), 1280U);
  EXPECT_EQ(data.at("video").at("display_height").get<std::uint32_t>(), 720U);
  EXPECT_TRUE(data.at("video").contains("color"));
  EXPECT_TRUE(data.contains("audio_streams"));
  EXPECT_TRUE(data.contains("subtitles"));

  // Also probe an A/V file to verify audio stream metadata.
  const std::string av_mp4 = sample_av_mp4_path();
  if (std::filesystem::exists(av_mp4)) {
    const ProcessResult av_res = run_cli_process({"probe", av_mp4, "--json"});
    ASSERT_EQ(av_res.exit_code, 0);
    const json av_parsed = json::parse(av_res.stdout_text);
    ASSERT_TRUE(av_parsed.at("ok").get<bool>());
    EXPECT_FALSE(av_parsed.at("data").at("audio_streams").empty());
  }
}

TEST(YacutCli, ValidateValidAndBrokenDraft) {
  TempDirGuard tmp("validate");
  const std::filesystem::path valid_draft = tmp.dir / "valid.json";
  write_file_text(valid_draft, make_short_draft_json("BigBuckBunny-720p.mp4"));

  const ProcessResult ok_res = run_cli_process(
      {"validate", valid_draft.generic_string(), "--resource-root", sample_media_root(), "--json"});
  ASSERT_EQ(ok_res.exit_code, 0);
  const json ok_json = json::parse(ok_res.stdout_text);
  EXPECT_TRUE(ok_json.at("ok").get<bool>());
  EXPECT_TRUE(ok_json.at("data").at("valid").get<bool>());

  // Broken draft: missing asset file -> exit 3 with JSON Pointer path
  const std::filesystem::path missing_asset_draft = tmp.dir / "missing_asset.json";
  write_file_text(missing_asset_draft, make_short_draft_json("does_not_exist.mp4"));
  const ProcessResult miss_res = run_cli_process(
      {"validate", missing_asset_draft.generic_string(), "--resource-root", sample_media_root(),
       "--json"});
  ASSERT_EQ(miss_res.exit_code, 3);
  const json miss_json = json::parse(miss_res.stdout_text);
  EXPECT_FALSE(miss_json.at("ok").get<bool>());
  EXPECT_FALSE(miss_json.at("data").at("valid").get<bool>());
  ASSERT_FALSE(miss_json.at("data").at("errors").empty());
  EXPECT_EQ(miss_json.at("data").at("errors")[0].at("path").get<std::string>(), "/assets/a1/path");

  // Broken draft: invalid timeline range (end <= start) -> exit 3 with field-level JSON Pointer
  const std::filesystem::path bad_tl_draft = tmp.dir / "bad_timeline.json";
  const json bad_tl_doc = {
      {"version", 1},
      {"canvas", {{"width", 640}, {"height", 360}}},
      {"assets", {{"a1", {{"path", "BigBuckBunny-720p.mp4"}}}}},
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
                        {"timeline", {{"start", 1000}, {"end", 500}}},
                        {"source", {{"in", 0}}},
                    },
                })},
           },
       })},
  };
  write_file_text(bad_tl_draft, bad_tl_doc.dump(2));
  const ProcessResult tl_res = run_cli_process(
      {"validate", bad_tl_draft.generic_string(), "--resource-root", sample_media_root(),
       "--json"});
  ASSERT_EQ(tl_res.exit_code, 3);
  const json tl_json = json::parse(tl_res.stdout_text);
  EXPECT_FALSE(tl_json.at("ok").get<bool>());
  bool found_timeline_ptr = false;
  for (const auto& err : tl_json.at("data").at("errors")) {
    const std::string p = err.value("path", "");
    if (p.find("/tracks/0/clips/0/timeline") != std::string::npos) {
      found_timeline_ptr = true;
      EXPECT_FALSE(err.value("code", "").empty());
    }
  }
  EXPECT_TRUE(found_timeline_ptr);

  // Broken draft: malformed JSON -> exit 3
  const std::filesystem::path bad_json_draft = tmp.dir / "broken.json";
  write_file_text(bad_json_draft, "{ not valid json ");
  const ProcessResult bad_res =
      run_cli_process({"validate", bad_json_draft.generic_string(), "--json"});
  ASSERT_EQ(bad_res.exit_code, 3);
  const json bad_json = json::parse(bad_res.stdout_text);
  EXPECT_FALSE(bad_json.at("ok").get<bool>());

  // 1) Zero-font-asset mixed EN + ZH draft succeeds out-of-the-box via bundled SIL OFL defaults,
  //    and fails under --strict-portable with MISSING_FONT_ASSET.
  const std::filesystem::path zero_font_cjk_draft = tmp.dir / "zero_font_cjk.json";
  write_file_text(zero_font_cjk_draft, R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {},
    "tracks": [
      {
        "id": "v_txt",
        "kind": "video",
        "clips": [
          {
            "id": "t_default",
            "type": "text",
            "text": "你好 YACut 默认中英兜底",
            "timeline": {"start": 0, "end": 1500}
          }
        ]
      }
    ]
  })json");
  const ProcessResult zero_ok_res =
      run_cli_process({"validate", zero_font_cjk_draft.generic_string(), "--json"});
  ASSERT_EQ(zero_ok_res.exit_code, 0);
  const json zero_ok_json = json::parse(zero_ok_res.stdout_text);
  EXPECT_TRUE(zero_ok_json.at("ok").get<bool>());
  EXPECT_TRUE(zero_ok_json.at("data").at("valid").get<bool>());

  const ProcessResult zero_strict_res = run_cli_process(
      {"validate", zero_font_cjk_draft.generic_string(), "--strict-portable", "--json"});
  ASSERT_EQ(zero_strict_res.exit_code, 3);
  const json zero_strict_json = json::parse(zero_strict_res.stdout_text);
  EXPECT_FALSE(zero_strict_json.at("ok").get<bool>());

  // 2) P0 guardrails: misplaced fields + strict-portable CJK tofu check + unrenderable PUA glyph check.
  const std::filesystem::path cjk_tofu_draft = tmp.dir / "cjk_tofu_and_misplaced.json";
  const std::filesystem::path data_root =
      std::filesystem::path(YACUT_SOURCE_DIR) / "tests" / "data";
  write_file_text(cjk_tofu_draft, R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720, "fps": 30},
    "assets": {
      "font_latin": {"kind": "font", "path": "fonts/DejaVuSans.ttf"}
    },
    "tracks": [
      {
        "id": "v_txt",
        "kind": "video",
        "clips": [
          {
            "id": "t1",
            "type": "text",
            "text": "你好 YACut",
            "font_asset": "font_latin",
            "volume": 0.0,
            "timeline": {"start": 0, "end": 1500}
          }
        ]
      }
    ]
  })json");
  const ProcessResult tofu_res = run_cli_process(
      {"validate", cjk_tofu_draft.generic_string(), "--resource-root", data_root.generic_string(),
       "--strict-portable", "--json"});
  ASSERT_EQ(tofu_res.exit_code, 3);
  const json tofu_json = json::parse(tofu_res.stdout_text);
  EXPECT_FALSE(tofu_json.at("ok").get<bool>());
  bool saw_fps_err = false;
  bool saw_vol_err = false;
  bool saw_glyph_err = false;
  for (const auto& err : tofu_json.at("data").at("errors")) {
    const std::string code = err.value("code", "");
    const std::string path = err.value("path", "");
    if (code == "UNKNOWN_FIELD" && path == "/canvas/fps") saw_fps_err = true;
    if (code == "UNKNOWN_FIELD" && path == "/tracks/0/clips/0/volume") saw_vol_err = true;
    if (code == "FONT_MISSING_GLYPHS" && path == "/tracks/0/clips/0/text") saw_glyph_err = true;
  }
  EXPECT_TRUE(saw_fps_err);
  EXPECT_TRUE(saw_vol_err);
  EXPECT_TRUE(saw_glyph_err);

  // Even in default mode, an unrenderable Supplementary PUA-B glyph (U+10FFFD) fails FONT_MISSING_GLYPHS.
  const std::filesystem::path pua_draft = tmp.dir / "unrenderable_pua.json";
  write_file_text(
      pua_draft,
      "{\"version\":1,\"canvas\":{\"width\":1280,\"height\":720},\"assets\":{},\"tracks\":["
      "{\"id\":\"v1\",\"kind\":\"video\",\"clips\":[{\"id\":\"t1\",\"type\":\"text\","
      "\"text\":\"bad \xF4\x8F\xBF\xBD\",\"timeline\":{\"start\":0,\"end\":1000}}]}]}");
  const ProcessResult pua_res = run_cli_process({"validate", pua_draft.generic_string(), "--json"});
  ASSERT_EQ(pua_res.exit_code, 3);
  const json pua_json = json::parse(pua_res.stdout_text);
  EXPECT_FALSE(pua_json.at("ok").get<bool>());
}

TEST(YacutCli, InspectVideoAt500msJson) {
  TempDirGuard tmp("inspect");
  const std::filesystem::path out_png = tmp.dir / "frame_500ms.png";

  const ProcessResult res = run_cli_process(
      {"inspect-video", sample_mp4_path(), "-o", out_png.generic_string(), "--at", "500",
       "--json"});
  ASSERT_EQ(res.exit_code, 0);
  const json parsed = json::parse(res.stdout_text);
  ASSERT_TRUE(parsed.at("ok").get<bool>());
  EXPECT_EQ(parsed.at("command").get<std::string>(), "inspect-video");
  EXPECT_EQ(parsed.at("data").at("count").get<std::size_t>(), 1U);
  ASSERT_TRUE(std::filesystem::exists(out_png));
  EXPECT_TRUE(std::filesystem::file_size(out_png) > 100U);
}

TEST(YacutCli, InspectVideoBoundsCropOnionAndTargetedContactSheet) {
  TempDirGuard tmp("inspect_v2");
  const std::filesystem::path data_root =
      std::filesystem::path(YACUT_SOURCE_DIR) / "tests" / "data";
  const std::filesystem::path draft30 =
      data_root / "drafts" / "30-preview-generator-lua-vector-multi-outlet-720p.json";
  ASSERT_TRUE(std::filesystem::exists(draft30));

  // Helper to read PNG IHDR width & height (big-endian u32 at bytes 16..24).
  auto read_png_dims = [](const std::filesystem::path& p) -> std::pair<std::uint32_t, std::uint32_t> {
    std::ifstream ifs(p, std::ios::binary);
    std::array<unsigned char, 24> hdr{};
    ifs.read(reinterpret_cast<char*>(hdr.data()), static_cast<std::streamsize>(hdr.size()));
    if (ifs.gcount() != 24) {
      return {0U, 0U};
    }
    auto u32 = [&](std::size_t off) -> std::uint32_t {
      return (static_cast<std::uint32_t>(hdr[off]) << 24U) |
             (static_cast<std::uint32_t>(hdr[off + 1U]) << 16U) |
             (static_cast<std::uint32_t>(hdr[off + 2U]) << 8U) |
             static_cast<std::uint32_t>(hdr[off + 3U]);
    };
    return {u32(16U), u32(20U)};
  };

  // A1: --show-bounds --json
  const std::filesystem::path bounds_png = tmp.dir / "bounds.png";
  const ProcessResult r_bounds = run_cli_process({
      "inspect-video",
      draft30.generic_string(),
      "--resource-root",
      data_root.generic_string(),
      "-o",
      bounds_png.generic_string(),
      "--at",
      "2000",
      "--show-bounds",
      "--json",
  });
  ASSERT_EQ(r_bounds.exit_code, 0);
  const json j_bounds = json::parse(r_bounds.stdout_text);
  ASSERT_TRUE(j_bounds.at("ok").get<bool>());
  ASSERT_TRUE(j_bounds.at("data").contains("bounds"));
  const auto& b_arr = j_bounds.at("data").at("bounds");
  ASSERT_EQ(b_arr.size(), 1U);
  EXPECT_EQ(b_arr[0].at("timestamp_ms").get<std::int64_t>(), 2000);
  ASSERT_FALSE(b_arr[0].at("layers").empty());
  const auto& first_layer = b_arr[0].at("layers")[0];
  EXPECT_TRUE(first_layer.contains("clip_id"));
  EXPECT_TRUE(first_layer.contains("track_id"));
  EXPECT_TRUE(first_layer.contains("layer"));
  EXPECT_EQ(first_layer.at("center").size(), 2U);
  EXPECT_EQ(first_layer.at("corners").size(), 4U);
  EXPECT_EQ(first_layer.at("aabb").size(), 4U);
  EXPECT_EQ(read_png_dims(bounds_png), std::make_pair(1280U, 720U));

  // A3: --crop 0.5,0.5,0.5,0.5 -> 640x360
  const std::filesystem::path crop_png = tmp.dir / "crop.png";
  const ProcessResult r_crop = run_cli_process({
      "inspect-video",
      draft30.generic_string(),
      "--resource-root",
      data_root.generic_string(),
      "-o",
      crop_png.generic_string(),
      "--at",
      "2000",
      "--crop",
      "0.5,0.5,0.5,0.5",
      "--json",
  });
  ASSERT_EQ(r_crop.exit_code, 0);
  EXPECT_EQ(read_png_dims(crop_png), std::make_pair(640U, 360U));

  // A4: --onion 0:2000:4
  const std::filesystem::path onion_png = tmp.dir / "onion.png";
  const ProcessResult r_onion = run_cli_process({
      "inspect-video",
      draft30.generic_string(),
      "--resource-root",
      data_root.generic_string(),
      "-o",
      onion_png.generic_string(),
      "--onion",
      "0:2000:4",
      "--json",
  });
  ASSERT_EQ(r_onion.exit_code, 0);
  const json j_onion = json::parse(r_onion.stdout_text);
  EXPECT_EQ(j_onion.at("data").at("mode").get<std::string>(), "onion");
  EXPECT_EQ(read_png_dims(onion_png), std::make_pair(1280U, 720U));

  // A5: --contact-sheet 2x2 --at 500,1500,2500,3500
  const std::filesystem::path sheet_at_png = tmp.dir / "sheet_at.png";
  const ProcessResult r_sheet_at = run_cli_process({
      "inspect-video",
      draft30.generic_string(),
      "--resource-root",
      data_root.generic_string(),
      "-o",
      sheet_at_png.generic_string(),
      "--contact-sheet",
      "2x2",
      "--at",
      "500,1500,2500,3500",
      "--json",
  });
  ASSERT_EQ(r_sheet_at.exit_code, 0);
  const json j_sheet_at = json::parse(r_sheet_at.stdout_text);
  EXPECT_EQ(j_sheet_at.at("data").at("mode").get<std::string>(), "contact_sheet");
  EXPECT_EQ(j_sheet_at.at("data").at("count").get<std::size_t>(), 1U);
  ASSERT_TRUE(std::filesystem::exists(sheet_at_png));

  // A5: --contact-sheet 2x2 --range 0:1500:500
  const std::filesystem::path sheet_rng_png = tmp.dir / "sheet_rng.png";
  const ProcessResult r_sheet_rng = run_cli_process({
      "inspect-video",
      draft30.generic_string(),
      "--resource-root",
      data_root.generic_string(),
      "-o",
      sheet_rng_png.generic_string(),
      "--contact-sheet",
      "2x2",
      "--range",
      "0:1500:500",
      "--json",
  });
  ASSERT_EQ(r_sheet_rng.exit_code, 0);
  ASSERT_TRUE(std::filesystem::exists(sheet_rng_png));

  // A5: multi-timestamp --at without --contact-sheet -> output directory
  const std::filesystem::path multi_dir = tmp.dir / "multi_at";
  const ProcessResult r_multi = run_cli_process({
      "inspect-video",
      draft30.generic_string(),
      "--resource-root",
      data_root.generic_string(),
      "-o",
      multi_dir.generic_string(),
      "--at",
      "500,1500",
      "--json",
  });
  ASSERT_EQ(r_multi.exit_code, 0);
  const json j_multi = json::parse(r_multi.stdout_text);
  EXPECT_EQ(j_multi.at("data").at("mode").get<std::string>(), "multi");
  EXPECT_EQ(j_multi.at("data").at("count").get<std::size_t>(), 2U);

  // Argument validation negative checks
  const ProcessResult bad_crop = run_cli_process({
      "inspect-video", sample_mp4_path(), "-o", (tmp.dir / "bad.png").generic_string(),
      "--crop", "0.8,0.0,0.5,0.5", "--json"});
  EXPECT_EQ(bad_crop.exit_code, 2);

  const ProcessResult bad_onion = run_cli_process({
      "inspect-video", sample_mp4_path(), "-o", (tmp.dir / "bad2.png").generic_string(),
      "--onion", "2000:1000:4", "--json"});
  EXPECT_EQ(bad_onion.exit_code, 2);

  const ProcessResult bad_onion_cs = run_cli_process({
      "inspect-video", sample_mp4_path(), "-o", (tmp.dir / "bad3.png").generic_string(),
      "--onion", "0:1000:4", "--contact-sheet", "2x2", "--json"});
  EXPECT_EQ(bad_onion_cs.exit_code, 2);
}

TEST(YacutCli, InspectVideoSafeAreaDetectScenesAndBySceneSheet) {
  TempDirGuard tmp("inspect_a2_c1_c2");
  const std::filesystem::path data_root =
      std::filesystem::path(YACUT_SOURCE_DIR) / "tests" / "data";
  const std::filesystem::path draft30 =
      data_root / "drafts" / "30-preview-generator-lua-vector-multi-outlet-720p.json";
  ASSERT_TRUE(std::filesystem::exists(draft30));

  // A2: --safe-area auto on landscape 1280x720 -> title-safe
  const std::filesystem::path sa_auto = tmp.dir / "sa_auto.png";
  const ProcessResult r_sa = run_cli_process({
      "inspect-video", draft30.generic_string(), "--resource-root", data_root.generic_string(),
      "-o", sa_auto.generic_string(), "--at", "2000", "--safe-area", "--json"});
  ASSERT_EQ(r_sa.exit_code, 0);
  const json j_sa = json::parse(r_sa.stdout_text);
  ASSERT_TRUE(j_sa.at("data").contains("safe_area"));
  EXPECT_EQ(j_sa.at("data").at("safe_area").at("preset").get<std::string>(), "title-safe");
  EXPECT_EQ(j_sa.at("data").at("safe_area").at("rect_norm").size(), 4U);
  ASSERT_TRUE(std::filesystem::exists(sa_auto));

  // A2: --safe-area reels-ads
  const std::filesystem::path sa_reels = tmp.dir / "sa_reels.png";
  const ProcessResult r_reels = run_cli_process({
      "inspect-video", draft30.generic_string(), "--resource-root", data_root.generic_string(),
      "-o", sa_reels.generic_string(), "--at", "2000", "--safe-area", "reels-ads", "--json"});
  ASSERT_EQ(r_reels.exit_code, 0);
  const json j_reels = json::parse(r_reels.stdout_text);
  EXPECT_EQ(j_reels.at("data").at("safe_area").at("preset").get<std::string>(), "reels-ads");
  EXPECT_NEAR(j_reels.at("data").at("safe_area").at("bottom_pct").get<double>(), 35.0, 1e-6);

  // A2: custom T,R,B,L (normalized 0.1,0.05,0.2,0.05 -> 10,5,20,5%) + invalid rejection
  const std::filesystem::path sa_custom = tmp.dir / "sa_custom.png";
  const ProcessResult r_cust = run_cli_process({
      "inspect-video", sample_mp4_path(), "-o", sa_custom.generic_string(), "--at", "500",
      "--safe-area", "0.1,0.05,0.2,0.05", "--json"});
  ASSERT_EQ(r_cust.exit_code, 0);
  const json j_cust = json::parse(r_cust.stdout_text);
  EXPECT_EQ(j_cust.at("data").at("safe_area").at("preset").get<std::string>(), "custom");
  EXPECT_NEAR(j_cust.at("data").at("safe_area").at("top_pct").get<double>(), 10.0, 1e-6);
  EXPECT_NEAR(j_cust.at("data").at("safe_area").at("bottom_pct").get<double>(), 20.0, 1e-6);

  const ProcessResult r_bad_sa = run_cli_process({
      "inspect-video", sample_mp4_path(), "-o", (tmp.dir / "bad_sa.png").generic_string(),
      "--at", "500", "--safe-area", "60,10,40,10", "--json"});
  EXPECT_EQ(r_bad_sa.exit_code, 2);

  // C1: --detect-scenes (no -o required) on media & draft
  const ProcessResult r_sc_media = run_cli_process({
      "inspect-video", sample_mp4_path(), "--detect-scenes", "--json"});
  ASSERT_EQ(r_sc_media.exit_code, 0);
  const json j_sc_media = json::parse(r_sc_media.stdout_text);
  EXPECT_EQ(j_sc_media.at("data").at("mode").get<std::string>(), "detect_scenes");
  ASSERT_FALSE(j_sc_media.at("data").at("scenes").empty());
  EXPECT_TRUE(j_sc_media.at("data").contains("static_ranges"));
  EXPECT_TRUE(j_sc_media.at("data").contains("black_frames"));

  const ProcessResult r_sc_draft = run_cli_process({
      "inspect-video", draft30.generic_string(), "--resource-root", data_root.generic_string(),
      "--detect-scenes", "--json"});
  ASSERT_EQ(r_sc_draft.exit_code, 0);
  const json j_sc_draft = json::parse(r_sc_draft.stdout_text);
  ASSERT_FALSE(j_sc_draft.at("data").at("scenes").empty());

  // C2: --contact-sheet auto --by-scene on media & draft
  const std::filesystem::path cs_media = tmp.dir / "cs_scene_media.png";
  const ProcessResult r_cs_media = run_cli_process({
      "inspect-video", sample_mp4_path(), "-o", cs_media.generic_string(), "--contact-sheet",
      "auto", "--by-scene", "--max-cells", "8", "--json"});
  ASSERT_EQ(r_cs_media.exit_code, 0);
  const json j_cs_media = json::parse(r_cs_media.stdout_text);
  EXPECT_EQ(j_cs_media.at("data").at("mode").get<std::string>(), "contact_sheet");
  ASSERT_TRUE(j_cs_media.at("data").contains("scenes"));
  ASSERT_FALSE(j_cs_media.at("data").at("selected_scene_ids").empty());
  ASSERT_TRUE(std::filesystem::exists(cs_media));

  const std::filesystem::path cs_draft = tmp.dir / "cs_scene_draft.png";
  const ProcessResult r_cs_draft = run_cli_process({
      "inspect-video", draft30.generic_string(), "--resource-root", data_root.generic_string(),
      "-o", cs_draft.generic_string(), "--contact-sheet", "auto", "--by-scene", "--json"});
  ASSERT_EQ(r_cs_draft.exit_code, 0);
  ASSERT_TRUE(std::filesystem::exists(cs_draft));
}

TEST(YacutCli, ExtractAudioJson) {
  TempDirGuard tmp("extract_audio");
  const std::filesystem::path out_wav = tmp.dir / "asr_16k.wav";

  const ProcessResult res = run_cli_process(
      {"extract-audio", sample_av_mp4_path(), "-o", out_wav.generic_string(), "--json"});
  ASSERT_EQ(res.exit_code, 0);
  const json parsed = json::parse(res.stdout_text);
  ASSERT_TRUE(parsed.at("ok").get<bool>());
  EXPECT_EQ(parsed.at("command").get<std::string>(), "extract-audio");
  EXPECT_EQ(parsed.at("data").at("sample_rate").get<std::uint32_t>(), 16000U);
  EXPECT_EQ(parsed.at("data").at("channels").get<std::uint32_t>(), 1U);
  ASSERT_TRUE(std::filesystem::exists(out_wav));
  EXPECT_TRUE(std::filesystem::file_size(out_wav) > 44U);
}

TEST(YacutCli, ExportShortDraftWebCompatH264Jsonl) {
  TempDirGuard tmp("export");
  const std::filesystem::path draft_path = tmp.dir / "short_1s.json";
#if YACUT_ALLOW_GPL_CODECS
  const std::filesystem::path out_video = tmp.dir / "exported.mp4";
  const std::string preset = "web_compat_h264";
#else
  const std::filesystem::path out_video = tmp.dir / "exported.mov";
  const std::string preset = "proxy_prores";
#endif
  write_file_text(draft_path, make_short_draft_json("BigBuckBunny-720p.mp4"));

  const ProcessResult res = run_cli_process(
      {"export", draft_path.generic_string(), "-o", out_video.generic_string(), "--preset",
       preset, "--resource-root", sample_media_root(), "--json"});
  ASSERT_EQ(res.exit_code, 0);

  // Every non-empty stdout line must be a valid JSON object; final line is event == "result".
  std::istringstream lines(res.stdout_text);
  std::string line;
  std::vector<json> events;
  while (std::getline(lines, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    if (line.empty()) {
      continue;
    }
    events.push_back(json::parse(line));
  }
  ASSERT_FALSE(events.empty());
  const json& final_event = events.back();
  EXPECT_EQ(final_event.at("event").get<std::string>(), "result");
  ASSERT_TRUE(final_event.at("ok").get<bool>());
  EXPECT_EQ(final_event.at("command").get<std::string>(), "export");
  EXPECT_TRUE(final_event.at("data").at("bytes_written").get<std::uint64_t>() > 0U);
  EXPECT_TRUE(final_event.at("data").at("committed_frames").get<std::uint64_t>() > 0U);
  ASSERT_TRUE(std::filesystem::exists(out_video));
  EXPECT_TRUE(std::filesystem::file_size(out_video) > 1024U);
}

TEST(YacutCli, AudioAnalyzeDraftBeatsWaveformAndAudioAtJson) {
  TempDirGuard tmp("audio_diag");
  const std::filesystem::path data_root =
      std::filesystem::path(YACUT_SOURCE_DIR) / "tests" / "data";
  const std::filesystem::path draft30 =
      data_root / "drafts" / "30-preview-generator-lua-vector-multi-outlet-720p.json";
  ASSERT_TRUE(std::filesystem::exists(draft30));

  // 1) `yacut audio at <draft.json> --at 500,2000 --window-ms 100 --json`
  const ProcessResult at_res = run_cli_process({
      "audio",
      "at",
      draft30.generic_string(),
      "--at",
      "500,2000",
      "--window-ms",
      "100",
      "--resource-root",
      data_root.generic_string(),
      "--json",
  });
  ASSERT_EQ(at_res.exit_code, 0);
  const json at_json = json::parse(at_res.stdout_text);
  ASSERT_TRUE(at_json.at("ok").get<bool>());
  EXPECT_EQ(at_json.at("command").get<std::string>(), "audio at");
  ASSERT_EQ(at_json.at("data").at("snapshots").size(), 2U);
  const auto& snap0 = at_json.at("data").at("snapshots")[0];
  EXPECT_EQ(snap0.at("timestamp_ms").get<std::int64_t>(), 500);
  ASSERT_FALSE(snap0.at("active_tracks").empty());
  EXPECT_TRUE(snap0.at("active_tracks")[0].contains("effective_gain_db"));
  EXPECT_TRUE(snap0.at("active_tracks")[0].contains("track_rms_db"));

  // 2) `yacut audio analyze <draft.json> --beats --waveform <out.png> --json`
  const std::filesystem::path wf_png = tmp.dir / "draft30_waveform.png";
  const ProcessResult an_res = run_cli_process({
      "audio",
      "analyze",
      draft30.generic_string(),
      "--resource-root",
      data_root.generic_string(),
      "--beats",
      "--waveform",
      wf_png.generic_string(),
      "--json",
  });
  ASSERT_EQ(an_res.exit_code, 0);
  const json an_json = json::parse(an_res.stdout_text);
  ASSERT_TRUE(an_json.at("ok").get<bool>());
  EXPECT_EQ(an_json.at("command").get<std::string>(), "audio analyze");
  const auto& d = an_json.at("data");
  EXPECT_TRUE(d.at("is_draft").get<bool>());
  EXPECT_TRUE(d.at("beats_analyzed").get<bool>());
  EXPECT_TRUE(d.contains("estimated_bpm"));
  EXPECT_TRUE(d.contains("bpm_confidence"));
  EXPECT_TRUE(d.contains("beat_timestamps_ms"));
  EXPECT_TRUE(d.contains("energy_drops_ms"));
  EXPECT_TRUE(d.contains("lra_lu"));
  EXPECT_TRUE(d.contains("short_term_lufs"));
  EXPECT_TRUE(d.contains("video_cuts_ms"));
  EXPECT_TRUE(d.contains("unexpected_silent_ranges"));
  EXPECT_TRUE(d.contains("waveform_path"));
  ASSERT_TRUE(std::filesystem::exists(wf_png));

  std::ifstream ifs(wf_png, std::ios::binary);
  std::array<unsigned char, 24> hdr{};
  ifs.read(reinterpret_cast<char*>(hdr.data()), static_cast<std::streamsize>(hdr.size()));
  ASSERT_EQ(ifs.gcount(), 24);
  const std::uint32_t png_w =
      (static_cast<std::uint32_t>(hdr[16]) << 24U) | (static_cast<std::uint32_t>(hdr[17]) << 16U) |
      (static_cast<std::uint32_t>(hdr[18]) << 8U) | static_cast<std::uint32_t>(hdr[19]);
  const std::uint32_t png_h =
      (static_cast<std::uint32_t>(hdr[20]) << 24U) | (static_cast<std::uint32_t>(hdr[21]) << 16U) |
      (static_cast<std::uint32_t>(hdr[22]) << 8U) | static_cast<std::uint32_t>(hdr[23]);
  EXPECT_EQ(png_w, 1600U);
  EXPECT_EQ(png_h, 520U);
}

TEST(YacutCli, AudioAnalyzeJson) {
  const std::string av_mp4 = sample_av_mp4_path();
  ASSERT_TRUE(std::filesystem::exists(av_mp4));

  const ProcessResult res = run_cli_process(
      {"audio", "analyze", av_mp4, "--silence-db", "-40", "--min-silence-ms", "250", "--peak-ms",
       "100", "--json"});
  ASSERT_EQ(res.exit_code, 0);
  const json parsed = json::parse(res.stdout_text);
  ASSERT_TRUE(parsed.at("ok").get<bool>());
  EXPECT_EQ(parsed.at("command").get<std::string>(), "audio analyze");
  const auto& data = parsed.at("data");
  EXPECT_TRUE(data.at("duration_ms").get<std::int64_t>() > 0);
  EXPECT_TRUE(data.at("sample_rate").get<std::uint32_t>() > 0U);
  EXPECT_TRUE(data.at("channels").get<std::uint32_t>() > 0U);
  EXPECT_TRUE(data.contains("integrated_lufs"));
  EXPECT_TRUE(data.contains("max_short_term_lufs"));
  EXPECT_TRUE(data.contains("max_momentary_lufs"));
  EXPECT_TRUE(data.contains("true_peak_dbtp"));
  ASSERT_TRUE(data.at("waveform_peaks").is_array());
  EXPECT_FALSE(data.at("waveform_peaks").empty());
  EXPECT_TRUE(data.at("silence_segments").is_array());

  // Video-only file without audio stream -> exit 1 (runtime_error / unsupported_format).
  const ProcessResult no_audio = run_cli_process({"audio", "analyze", sample_mp4_path(), "--json"});
  ASSERT_EQ(no_audio.exit_code, 1);
  const json err_json = json::parse(no_audio.stdout_text);
  EXPECT_FALSE(err_json.at("ok").get<bool>());
  EXPECT_EQ(err_json.at("error").at("code").get<std::string>(), "unsupported_format");

  // Invalid option -> exit 2 (usage_error).
  const ProcessResult bad_opt =
      run_cli_process({"audio", "analyze", av_mp4, "--peak-ms", "0", "--json"});
  ASSERT_EQ(bad_opt.exit_code, 2);
}

TEST(YacutCli, ExportLufsOverrideAndUnknownEffectValidation) {
  TempDirGuard tmp("lufs_and_fx");
  const std::filesystem::path draft_path = tmp.dir / "short_av.json";
  write_file_text(draft_path, make_short_draft_json("BigBuckBunny-720p-av.mp4"));

  // 1) Invalid --lufs values -> exit 2 (usage_error).
  const ProcessResult bad_str = run_cli_process({
      "export", draft_path.generic_string(), "-o", (tmp.dir / "bad1.mp4").generic_string(),
      "--lufs", "not_a_number", "--resource-root", sample_media_root(), "--json"});
  EXPECT_EQ(bad_str.exit_code, 2);

  const ProcessResult bad_range = run_cli_process({
      "export", draft_path.generic_string(), "-o", (tmp.dir / "bad2.mp4").generic_string(),
      "--lufs", "5", "--resource-root", sample_media_root(), "--json"});
  EXPECT_EQ(bad_range.exit_code, 2);

  // 2) Valid --lufs -16 and --lufs none overrides succeed cleanly.
#if YACUT_ALLOW_GPL_CODECS
  const std::string preset = "web_compat_h264";
  const std::string ext = ".mp4";
#else
  const std::string preset = "proxy_prores";
  const std::string ext = ".mov";
#endif
  const std::filesystem::path out_norm = tmp.dir / ("out_lufs16" + ext);
  const ProcessResult ok_norm = run_cli_process({
      "export", draft_path.generic_string(), "-o", out_norm.generic_string(), "--preset", preset,
      "--lufs", "-16", "--resource-root", sample_media_root(), "--json"});
  ASSERT_EQ(ok_norm.exit_code, 0);
  ASSERT_TRUE(std::filesystem::exists(out_norm));

  const std::filesystem::path out_none = tmp.dir / ("out_lufs_none" + ext);
  const ProcessResult ok_none = run_cli_process({
      "export", draft_path.generic_string(), "-o", out_none.generic_string(), "--preset", preset,
      "--lufs", "none", "--resource-root", sample_media_root(), "--json"});
  ASSERT_EQ(ok_none.exit_code, 0);
  ASSERT_TRUE(std::filesystem::exists(out_none));

  // 3) `yacut validate` rejects undeclared effect asset with UNKNOWN_EFFECT_ASSET.
  const std::filesystem::path bad_fx_draft = tmp.dir / "unknown_fx.json";
  write_file_text(bad_fx_draft, R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {"v1": {"path": "BigBuckBunny-720p.mp4"}},
    "tracks": [{
      "id": "t1",
      "kind": "video",
      "clips": [{
        "id": "c1",
        "type": "video",
        "asset": "v1",
        "timeline": {"start": 0, "end": 1000},
        "source": {"in": 0},
        "effects": [{"id": "fx1", "asset": "nonexistent_fx"}]
      }]
    }]
  })json");
  const ProcessResult val_res = run_cli_process({
      "validate", bad_fx_draft.generic_string(), "--resource-root", sample_media_root(), "--json"});
  EXPECT_EQ(val_res.exit_code, 3);
  const json val_json = json::parse(val_res.stdout_text);
  EXPECT_FALSE(val_json.at("ok").get<bool>());
  bool found_unknown_fx = false;
  for (const auto& issue : val_json.at("data").at("issues")) {
    if (issue.value("code", "") == "UNKNOWN_EFFECT_ASSET") {
      found_unknown_fx = true;
      break;
    }
  }
  EXPECT_TRUE(found_unknown_fx);
}

TEST(YacutCli, BundledEffectsListInspectCheckAndStrictValidateCrossChecks) {
  const std::filesystem::path effects_dir =
      std::filesystem::path(YACUT_SOURCE_DIR) / "assets" / "effects";
  ASSERT_TRUE(std::filesystem::is_directory(effects_dir));

  // 1) `yacut effect list --dir assets/effects --json` returns all 18 bundled .yafx packages
  //    (7 transitions with explicit layout, 8 filters, 3 generators) and zero blend_style keys.
  const ProcessResult list_res =
      run_cli_process({"effect", "list", "--dir", effects_dir.generic_string(), "--json"});
  ASSERT_EQ(list_res.exit_code, 0);
  EXPECT_EQ(list_res.stdout_text.find("blend_style"), std::string::npos);

  const json list_json = json::parse(list_res.stdout_text);
  ASSERT_TRUE(list_json.at("ok").get<bool>());
  EXPECT_EQ(list_json.at("command").get<std::string>(), "effect list");
  const auto& effects = list_json.at("data").at("effects");
  ASSERT_EQ(effects.size(), 18U);

  int transition_count = 0;
  int filter_count = 0;
  int generator_count = 0;
  for (const auto& fx : effects) {
    const std::string kind = fx.at("kind").get<std::string>();
    const std::string path = fx.at("path").get<std::string>();
    EXPECT_TRUE(path.ends_with(".yafx"));
    EXPECT_FALSE(fx.at("id").get<std::string>().empty());
    EXPECT_FALSE(fx.at("display_name").get<std::string>().empty());
    EXPECT_FALSE(fx.at("description").get<std::string>().empty());
    EXPECT_TRUE(fx.at("params").is_array());
    EXPECT_FALSE(fx.contains("blend_style"));
    if (kind == "transition") {
      ++transition_count;
      ASSERT_TRUE(fx.contains("layout"));
      const std::string layout = fx.at("layout").get<std::string>();
      EXPECT_TRUE(layout == "handle" || layout == "ripple");
    } else if (kind == "filter") {
      ++filter_count;
      EXPECT_FALSE(fx.contains("layout"));
    } else if (kind == "generator") {
      ++generator_count;
      EXPECT_FALSE(fx.contains("layout"));
    }
  }
  EXPECT_EQ(transition_count, 7);
  EXPECT_EQ(filter_count, 8);
  EXPECT_EQ(generator_count, 3);

  // 2) `yacut effect inspect` on transition, filter, and generator .yafx packages.
  {
    const ProcessResult tr_res = run_cli_process(
        {"effect", "inspect", (effects_dir / "transitions" / "cross_dissolve.yafx").generic_string(),
         "--json"});
    ASSERT_EQ(tr_res.exit_code, 0);
    EXPECT_EQ(tr_res.stdout_text.find("blend_style"), std::string::npos);
    EXPECT_EQ(tr_res.stdout_text.find("draft_binding"), std::string::npos);
    const json tr_j = json::parse(tr_res.stdout_text);
    ASSERT_TRUE(tr_j.at("ok").get<bool>());
    const auto& d = tr_j.at("data");
    EXPECT_EQ(d.at("kind").get<std::string>(), "transition");
    EXPECT_EQ(d.at("layout").get<std::string>(), "ripple");
    EXPECT_EQ(d.at("default_duration_ms").get<std::int64_t>(), 500);
    EXPECT_FALSE(d.at("tags").empty());
    EXPECT_FALSE(d.at("outputs").empty());
    ASSERT_FALSE(d.at("params").empty());
    EXPECT_FALSE(d.at("params")[0].at("description").get<std::string>().empty());
  }
  {
    const ProcessResult flt_res = run_cli_process(
        {"effect", "inspect", (effects_dir / "filters" / "vignette.yafx").generic_string(),
         "--json"});
    ASSERT_EQ(flt_res.exit_code, 0);
    const json flt_j = json::parse(flt_res.stdout_text);
    ASSERT_TRUE(flt_j.at("ok").get<bool>());
    const auto& d = flt_j.at("data");
    EXPECT_EQ(d.at("kind").get<std::string>(), "filter");
    EXPECT_FALSE(d.contains("layout"));
    EXPECT_FALSE(d.contains("blend_style"));
    ASSERT_FALSE(d.at("params").empty());
    EXPECT_FALSE(d.at("params")[0].at("description").get<std::string>().empty());
  }
  {
    const ProcessResult gen_res = run_cli_process(
        {"effect", "inspect", (effects_dir / "generators" / "lower_third.yafx").generic_string(),
         "--json"});
    ASSERT_EQ(gen_res.exit_code, 0);
    const json gen_j = json::parse(gen_res.stdout_text);
    ASSERT_TRUE(gen_j.at("ok").get<bool>());
    const auto& d = gen_j.at("data");
    EXPECT_EQ(d.at("kind").get<std::string>(), "generator");
    EXPECT_TRUE(d.at("has_script").get<bool>());
    ASSERT_TRUE(d.contains("view_box"));
    EXPECT_EQ(d.at("view_box").size(), 2U);
    ASSERT_FALSE(d.at("params").empty());
  }

  // 3) `yacut effect check` passes with exit 0 on ALL 18 bundled .yafx packages.
  for (const auto& fx : effects) {
    const std::string pkg_path = fx.at("path").get<std::string>();
    const ProcessResult chk_res = run_cli_process({"effect", "check", pkg_path, "--json"});
    ASSERT_EQ(chk_res.exit_code, 0);
    const json chk_j = json::parse(chk_res.stdout_text);
    ASSERT_TRUE(chk_j.at("ok").get<bool>());
    EXPECT_TRUE(chk_j.at("data").contains("outputs"));
    EXPECT_TRUE(chk_j.at("data").contains("params"));
    EXPECT_TRUE(chk_j.at("data").at("warnings").empty());
  }

  // 4) `yacut validate` rejects EFFECT_KIND_MISMATCH and UNKNOWN_EFFECT_ARG with exit 3.
  TempDirGuard tmp("fx_strict_validate");
  const std::string repo_root = std::filesystem::path(YACUT_SOURCE_DIR).generic_string();

  const std::filesystem::path mismatch_draft = tmp.dir / "kind_mismatch.json";
  write_file_text(mismatch_draft, R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {
      "v1": {"path": "tests/data/media-720p/BigBuckBunny-720p.mp4"},
      "tr_pkg": {"path": "assets/effects/transitions/cross_dissolve.yafx"},
      "flt_pkg": {"path": "assets/effects/filters/vignette.yafx"}
    },
    "tracks": [
      {
        "id": "t1",
        "kind": "video",
        "clips": [
          {
            "id": "c1",
            "type": "video",
            "asset": "v1",
            "timeline": {"start": 0, "end": 1000},
            "source": {"in": 0},
            "effects": [{"id": "fx_wrong", "asset": "tr_pkg"}]
          },
          {
            "id": "c2",
            "type": "video",
            "asset": "v1",
            "timeline": {"start": 600, "end": 1600},
            "source": {"in": 0}
          }
        ],
        "transitions": [
          {"id": "tr_wrong", "from_clip": "c1", "to_clip": "c2", "duration": 400, "asset": "flt_pkg"}
        ]
      },
      {
        "id": "t2",
        "kind": "video",
        "clips": [
          {
            "id": "g_wrong",
            "type": "graphic",
            "asset": "flt_pkg",
            "timeline": {"start": 0, "end": 1000}
          }
        ]
      }
    ]
  })json");

  const ProcessResult r_mis = run_cli_process(
      {"validate", mismatch_draft.generic_string(), "--resource-root", repo_root, "--json"});
  EXPECT_EQ(r_mis.exit_code, 3);
  const json j_mis = json::parse(r_mis.stdout_text);
  int kind_mismatch_count = 0;
  for (const auto& issue : j_mis.at("data").at("errors")) {
    if (issue.value("code", "") == "EFFECT_KIND_MISMATCH") {
      ++kind_mismatch_count;
    }
  }
  EXPECT_EQ(kind_mismatch_count, 3);

  const std::filesystem::path bad_arg_draft = tmp.dir / "unknown_arg.json";
  write_file_text(bad_arg_draft, R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {
      "v1": {"path": "tests/data/media-720p/BigBuckBunny-720p.mp4"},
      "flt_pkg": {"path": "assets/effects/filters/vignette.yafx"},
      "gen_pkg": {"path": "assets/effects/generators/progress_bar.yafx"}
    },
    "tracks": [
      {
        "id": "t1",
        "kind": "video",
        "clips": [{
          "id": "c1",
          "type": "video",
          "asset": "v1",
          "timeline": {"start": 0, "end": 1000},
          "source": {"in": 0},
          "effects": [{"id": "fx1", "asset": "flt_pkg"}]
        }]
      },
      {
        "id": "t2",
        "kind": "video",
        "clips": [{
          "id": "g1",
          "type": "graphic",
          "asset": "gen_pkg",
          "timeline": {"start": 0, "end": 1000}
        }]
      }
    ],
    "params": {
      "effects": {
        "fx1": {"args": {"strength": 0.4, "bogus_filter_arg": 1.0}}
      },
      "clips": {
        "g1": {"args": {"bogus_gen_arg": 42}}
      }
    }
  })json");

  const ProcessResult r_arg = run_cli_process(
      {"validate", bad_arg_draft.generic_string(), "--resource-root", repo_root, "--json"});
  EXPECT_EQ(r_arg.exit_code, 3);
  const json j_arg = json::parse(r_arg.stdout_text);
  int unknown_arg_count = 0;
  for (const auto& issue : j_arg.at("data").at("errors")) {
    if (issue.value("code", "") == "UNKNOWN_EFFECT_ARG") {
      ++unknown_arg_count;
      EXPECT_FALSE(issue.value("hint", "").empty());
    }
  }
  EXPECT_EQ(unknown_arg_count, 2);
}

TEST(YacutCli, HistorySaveListUndoRedoAndDriftJson) {
  TempDirGuard tmp("history_cli");
  const std::filesystem::path srt_path = tmp.dir / "sub.srt";
  write_file_text(srt_path, "1\n00:00:00,000 --> 00:00:01,000\nHello v1\n");

  const std::filesystem::path draft_path = tmp.dir / "demo.json";
  const std::string draft_v1 = R"json({
    "version": 1,
    "canvas": {"width": 1280, "height": 720},
    "assets": {"sub1": {"path": "sub.srt"}},
    "tracks": [{"id": "t1", "kind": "subtitle", "clips": []}]
  })json";
  const std::string draft_v2 = R"json({
    "version": 1,
    "canvas": {"width": 1920, "height": 1080},
    "assets": {"sub1": {"path": "sub.srt"}},
    "tracks": [{"id": "t1", "kind": "subtitle", "clips": []}]
  })json";
  write_file_text(draft_path, draft_v1);

  const ProcessResult save1 = run_cli_process({
      "history", "save", draft_path.generic_string(), "--note", "initial_v1", "--json"});
  ASSERT_EQ(save1.exit_code, 0);
  const json j_save1 = json::parse(save1.stdout_text);
  ASSERT_TRUE(j_save1.at("ok").get<bool>());
  EXPECT_EQ(j_save1.at("command").get<std::string>(), "history save");
  EXPECT_TRUE(j_save1.at("data").at("recorded").get<bool>());
  EXPECT_EQ(j_save1.at("data").at("rev").get<std::uint64_t>(), 1U);

  write_file_text(draft_path, draft_v2);
  const ProcessResult save2 = run_cli_process({
      "history", "save", draft_path.generic_string(), "--note", "switch_1080p", "--json"});
  ASSERT_EQ(save2.exit_code, 0);
  const json j_save2 = json::parse(save2.stdout_text);
  ASSERT_TRUE(j_save2.at("ok").get<bool>());
  EXPECT_EQ(j_save2.at("data").at("rev").get<std::uint64_t>(), 2U);

  const ProcessResult list_res = run_cli_process({
      "history", "list", draft_path.generic_string(), "--json"});
  ASSERT_EQ(list_res.exit_code, 0);
  const json j_list = json::parse(list_res.stdout_text);
  ASSERT_TRUE(j_list.at("ok").get<bool>());
  EXPECT_EQ(j_list.at("data").at("cursor").get<std::uint64_t>(), 2U);
  EXPECT_TRUE(j_list.at("data").at("can_undo").get<bool>());
  EXPECT_FALSE(j_list.at("data").at("can_redo").get<bool>());
  ASSERT_EQ(j_list.at("data").at("entries").size(), 2U);
  EXPECT_EQ(j_list.at("data").at("entries")[0].at("note").get<std::string>(), "initial_v1");
  EXPECT_EQ(j_list.at("data").at("entries")[1].at("note").get<std::string>(), "switch_1080p");

  // Modify external referenced asset to trigger drift warning on undo.
  write_file_text(srt_path, "1\n00:00:00,000 --> 00:00:02,000\nModified externally!\n");

  const ProcessResult undo_res = run_cli_process({"undo", draft_path.generic_string(), "--json"});
  ASSERT_EQ(undo_res.exit_code, 0);
  const json j_undo = json::parse(undo_res.stdout_text);
  ASSERT_TRUE(j_undo.at("ok").get<bool>());
  EXPECT_EQ(j_undo.at("command").get<std::string>(), "undo");
  EXPECT_EQ(j_undo.at("data").at("from_rev").get<std::uint64_t>(), 2U);
  EXPECT_EQ(j_undo.at("data").at("to_rev").get<std::uint64_t>(), 1U);
  ASSERT_EQ(j_undo.at("data").at("drifted_assets").size(), 1U);
  EXPECT_EQ(j_undo.at("data").at("drifted_assets")[0].get<std::string>(), "sub.srt");
  EXPECT_FALSE(j_undo.at("data").at("warnings").empty());
  {
    std::ifstream ifs(draft_path);
    const std::string restored_text((std::istreambuf_iterator<char>(ifs)),
                                    std::istreambuf_iterator<char>());
    EXPECT_NE(restored_text.find("1280"), std::string::npos);
  }

  const ProcessResult redo_res = run_cli_process({"redo", draft_path.generic_string(), "--json"});
  ASSERT_EQ(redo_res.exit_code, 0);
  const json j_redo = json::parse(redo_res.stdout_text);
  ASSERT_TRUE(j_redo.at("ok").get<bool>());
  EXPECT_EQ(j_redo.at("data").at("to_rev").get<std::uint64_t>(), 2U);

  const ProcessResult restore_res = run_cli_process({
      "history", "restore", draft_path.generic_string(), "--rev", "1", "--json"});
  ASSERT_EQ(restore_res.exit_code, 0);
  const json j_restore = json::parse(restore_res.stdout_text);
  ASSERT_TRUE(j_restore.at("ok").get<bool>());
  EXPECT_EQ(j_restore.at("data").at("to_rev").get<std::uint64_t>(), 1U);

  const ProcessResult clear_res = run_cli_process({
      "history", "clear", draft_path.generic_string(), "--json"});
  ASSERT_EQ(clear_res.exit_code, 0);
  const json j_clear = json::parse(clear_res.stdout_text);
  ASSERT_TRUE(j_clear.at("ok").get<bool>());
  EXPECT_TRUE(j_clear.at("data").at("cleared").get<bool>());

  const ProcessResult list_after = run_cli_process({
      "history", "list", draft_path.generic_string(), "--json"});
  ASSERT_EQ(list_after.exit_code, 0);
  const json j_list_after = json::parse(list_after.stdout_text);
  EXPECT_TRUE(j_list_after.at("data").at("entries").empty());
}
