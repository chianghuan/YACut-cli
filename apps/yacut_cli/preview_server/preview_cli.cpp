// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "preview_server/preview_cli.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#endif

namespace yacut::preview_server {

namespace {

using json = nlohmann::json;
namespace fs = std::filesystem;

#if defined(_WIN32)
using NativeSocket = SOCKET;
constexpr NativeSocket kInvalidSocket = INVALID_SOCKET;

inline void close_socket(NativeSocket s) noexcept {
  if (s != kInvalidSocket) {
    ::closesocket(s);
  }
}

struct WinsockInit {
  bool ok = false;
  WinsockInit() {
    WSADATA data{};
    ok = (::WSAStartup(MAKEWORD(2, 2), &data) == 0);
  }
  ~WinsockInit() {
    if (ok) {
      ::WSACleanup();
    }
  }
};

std::wstring utf8_to_wide(std::string_view s) {
  if (s.empty()) {
    return {};
  }
  const int needed =
      ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  if (needed <= 0) {
    return {};
  }
  std::wstring out(static_cast<std::size_t>(needed), L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), needed);
  return out;
}

std::string wide_to_utf8(std::wstring_view ws) {
  if (ws.empty()) {
    return {};
  }
  const int needed = ::WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()),
                                           nullptr, 0, nullptr, nullptr);
  if (needed <= 0) {
    return {};
  }
  std::string out(static_cast<std::size_t>(needed), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), out.data(), needed,
                        nullptr, nullptr);
  return out;
}

std::wstring quote_win_arg(std::wstring_view arg) {
  if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring_view::npos) {
    return std::wstring(arg);
  }
  std::wstring out;
  out.push_back(L'"');
  for (auto it = arg.begin();; ++it) {
    std::size_t backslashes = 0;
    while (it != arg.end() && *it == L'\\') {
      ++it;
      ++backslashes;
    }
    if (it == arg.end()) {
      out.append(backslashes * 2U, L'\\');
      break;
    }
    if (*it == L'"') {
      out.append(backslashes * 2U + 1U, L'\\');
      out.push_back(L'"');
    } else {
      out.append(backslashes, L'\\');
      out.push_back(*it);
    }
  }
  out.push_back(L'"');
  return out;
}

fs::path get_home_dir() {
  if (const wchar_t* up = ::_wgetenv(L"USERPROFILE"); up != nullptr && up[0] != L'\0') {
    return fs::path(up);
  }
  if (const wchar_t* home = ::_wgetenv(L"HOME"); home != nullptr && home[0] != L'\0') {
    return fs::path(home);
  }
  return fs::temp_directory_path();
}

fs::path get_self_exe_path() {
  std::wstring buf(32768, L'\0');
  const DWORD len = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
  if (len == 0 || len >= buf.size()) {
    return {};
  }
  buf.resize(len);
  return fs::path(buf);
}

std::string get_env_utf8(const char* name) {
  const std::wstring wname = utf8_to_wide(name);
  if (const wchar_t* val = ::_wgetenv(wname.c_str()); val != nullptr && val[0] != L'\0') {
    return wide_to_utf8(val);
  }
  return {};
}
#else
using NativeSocket = int;
constexpr NativeSocket kInvalidSocket = -1;

inline void close_socket(NativeSocket s) noexcept {
  if (s != kInvalidSocket) {
    ::close(s);
  }
}

fs::path get_home_dir() {
  if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
    return fs::path(home);
  }
  return fs::temp_directory_path();
}

fs::path get_self_exe_path() {
#if defined(__APPLE__)
  std::uint32_t size = 0;
  ::_NSGetExecutablePath(nullptr, &size);
  std::string buf(size, '\0');
  if (::_NSGetExecutablePath(buf.data(), &size) == 0) {
    return fs::weakly_canonical(fs::path(buf.c_str()));
  }
  return {};
#else
  std::error_code ec;
  return fs::read_symlink("/proc/self/exe", ec);
#endif
}

std::string get_env_utf8(const char* name) {
  if (const char* val = std::getenv(name); val != nullptr && val[0] != '\0') {
    return std::string(val);
  }
  return {};
}
#endif

fs::path path_from_utf8(std::string_view utf8) {
#if defined(_WIN32)
  return fs::path(utf8_to_wide(utf8));
#else
  return fs::path(std::string(utf8));
#endif
}

std::string path_to_utf8(const fs::path& p) {
#if defined(_WIN32)
  return wide_to_utf8(p.wstring());
#else
  return p.string();
#endif
}

struct HttpClientResult {
  bool connected = false;
  int status_code = 0;
  std::string body;
};

HttpClientResult http_request(std::uint16_t port, std::string_view method, std::string_view target,
                              std::string_view body = {}, int timeout_ms = 5000) {
#if defined(_WIN32)
  static WinsockInit ws_init;
  (void)ws_init;
#endif
  HttpClientResult res;
  NativeSocket s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s == kInvalidSocket) {
    return res;
  }

#if defined(_WIN32)
  const DWORD tv = static_cast<DWORD>(timeout_ms);
  static_cast<void>(
      ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv)));
  static_cast<void>(
      ::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv)));
#else
  timeval tv{};
  tv.tv_sec = timeout_ms / 1000;
  tv.tv_usec = (timeout_ms % 1000) * 1000;
  static_cast<void>(::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)));
  static_cast<void>(::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)));
#endif

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
  addr.sin_port = ::htons(port);

  if (::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    close_socket(s);
    return res;
  }
  res.connected = true;

  std::ostringstream req;
  req << method << " " << target << " HTTP/1.1\r\n"
      << "Host: 127.0.0.1:" << port << "\r\n"
      << "Connection: close\r\n";
  if (!body.empty() || method == "POST") {
    req << "Content-Type: application/json\r\n"
        << "Content-Length: " << body.size() << "\r\n";
  }
  req << "\r\n" << body;
  const std::string req_str = req.str();

  std::size_t sent = 0;
  while (sent < req_str.size()) {
#if defined(_WIN32)
    const int n = ::send(s, req_str.data() + sent, static_cast<int>(req_str.size() - sent), 0);
#else
    const ssize_t n = ::send(s, req_str.data() + sent, req_str.size() - sent, 0);
#endif
    if (n <= 0) {
      close_socket(s);
      return res;
    }
    sent += static_cast<std::size_t>(n);
  }

  std::string raw;
  std::array<char, 4096> buf{};
  while (true) {
#if defined(_WIN32)
    const int n = ::recv(s, buf.data(), static_cast<int>(buf.size()), 0);
#else
    const ssize_t n = ::recv(s, buf.data(), buf.size(), 0);
#endif
    if (n <= 0) {
      break;
    }
    raw.append(buf.data(), static_cast<std::size_t>(n));
  }
  close_socket(s);

  const std::size_t hdr_end = raw.find("\r\n\r\n");
  if (hdr_end == std::string::npos) {
    return res;
  }
  const std::size_t first_crlf = raw.find("\r\n");
  const std::string_view status_line =
      (first_crlf == std::string::npos) ? std::string_view(raw) : std::string_view(raw.data(), first_crlf);
  const std::size_t sp1 = status_line.find(' ');
  if (sp1 != std::string_view::npos) {
    try {
      res.status_code = std::stoi(std::string(status_line.substr(sp1 + 1, 3)));
    } catch (...) {
      res.status_code = 0;
    }
  }
  res.body = raw.substr(hdr_end + 4U);
  return res;
}

fs::path session_state_file_path() { return get_home_dir() / ".yacut" / "preview.json"; }

struct StoredSession {
  std::uint16_t port = 0;
  std::string token;
  std::uint64_t pid = 0;
  std::string static_html;
};

std::optional<StoredSession> read_stored_session() {
  const fs::path p = session_state_file_path();
  std::ifstream ifs(p, std::ios::binary);
  if (!ifs) {
    return std::nullopt;
  }
  try {
    json j = json::parse(ifs);
    if (!j.is_object() || !j.contains("port") || !j.contains("token")) {
      return std::nullopt;
    }
    StoredSession s;
    s.port = static_cast<std::uint16_t>(j["port"].get<unsigned>());
    s.token = j["token"].get<std::string>();
    if (j.contains("pid") && j["pid"].is_number_unsigned()) {
      s.pid = j["pid"].get<std::uint64_t>();
    }
    if (j.contains("static_html") && j["static_html"].is_string()) {
      s.static_html = j["static_html"].get<std::string>();
    }
    if (s.port == 0 || s.token.empty()) {
      return std::nullopt;
    }
    return s;
  } catch (...) {
    return std::nullopt;
  }
}

void write_stored_session(const StoredSession& s, const std::string& draft_path,
                          const std::string& resource_root) {
  const fs::path p = session_state_file_path();
  std::error_code ec;
  fs::create_directories(p.parent_path(), ec);
  json j;
  j["port"] = s.port;
  j["token"] = s.token;
  j["pid"] = s.pid;
  j["static_html"] = s.static_html;
  j["draft_path"] = draft_path;
  j["resource_root"] = resource_root;
  std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
  if (ofs) {
    ofs << j.dump(2) << "\n";
  }
}

void remove_stored_session() {
  std::error_code ec;
  fs::remove(session_state_file_path(), ec);
}

bool is_server_alive(std::uint16_t port) {
  const auto r = http_request(port, "GET", "/health", {}, 600);
  return r.connected && r.status_code == 200;
}

std::string resolve_static_html(const std::string& explicit_html) {
  std::error_code ec;
  if (!explicit_html.empty()) {
    const fs::path p = fs::absolute(path_from_utf8(explicit_html), ec);
    if (!ec && fs::is_regular_file(p, ec)) {
      return path_to_utf8(p);
    }
    return explicit_html;
  }

  const std::string env_html = get_env_utf8("YACUT_PREVIEW_HTML");
  if (!env_html.empty()) {
    const fs::path p = path_from_utf8(env_html);
    if (fs::is_regular_file(p, ec)) {
      return path_to_utf8(fs::absolute(p, ec));
    }
  }

  std::vector<fs::path> candidates;
  const fs::path exe_dir = get_self_exe_path().parent_path();
  if (!exe_dir.empty()) {
    candidates.push_back(exe_dir / "preview.html");
    candidates.push_back(exe_dir / "share" / "yacut" / "preview.html");
    candidates.push_back(exe_dir.parent_path() / "share" / "yacut" / "preview.html");
  }

  const fs::path home = get_home_dir();
  candidates.push_back(home / "Doubao" / "skills" / "yacut-editor" / "assets" / "preview.html");
  candidates.push_back(home / "Doubao" / "skills" / "yacut-editor" / "mcp" / "preview.html");
  candidates.push_back(home / ".workbuddy" / "skills" / "yacut-editor" / "assets" / "preview.html");
  candidates.push_back(home / ".workbuddy" / "skills" / "yacut-editor" / "mcp" / "preview.html");
  candidates.push_back(home / ".workbuddy" / "plugins" / "marketplaces" /
                       "workbuddy-plugins-local" / "yacut-editor" / "mcp" / "preview.html");
  candidates.push_back(home / ".gemini" / "config" / "plugins" / "yacut-editor" / "mcp" /
                       "preview.html");
  candidates.push_back(home / ".claude" / "skills" / "yacut-editor" / "assets" / "preview.html");
  candidates.push_back(home / ".cursor" / "skills" / "yacut-editor" / "assets" / "preview.html");

  for (const fs::path& cand : candidates) {
    if (fs::is_regular_file(cand, ec)) {
      return path_to_utf8(fs::weakly_canonical(cand, ec));
    }
  }
  return {};
}

std::optional<StoredSession> spawn_detached_preview_server(const std::vector<std::string>& sub_args,
                                                           const std::string& static_html,
                                                           std::string& err_out) {
  const fs::path exe = get_self_exe_path();
  if (exe.empty()) {
    err_out = "Failed to locate current yacut executable path";
    return std::nullopt;
  }

  std::string handshake_line;

#if defined(_WIN32)
  SECURITY_ATTRIBUTES sa{};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;

  HANDLE h_read = nullptr;
  HANDLE h_write = nullptr;
  if (!::CreatePipe(&h_read, &h_write, &sa, 0)) {
    err_out = "CreatePipe failed";
    return std::nullopt;
  }
  ::SetHandleInformation(h_read, HANDLE_FLAG_INHERIT, 0);

  HANDLE h_nul = ::CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL, nullptr);

  std::wstring cmdline = quote_win_arg(exe.wstring()) + L" preview-server";
  for (const std::string& a : sub_args) {
    cmdline.push_back(L' ');
    cmdline += quote_win_arg(utf8_to_wide(a));
  }

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdInput = (h_nul != INVALID_HANDLE_VALUE) ? h_nul : nullptr;
  si.hStdOutput = h_write;
  si.hStdError = (h_nul != INVALID_HANDLE_VALUE) ? h_nul : nullptr;

  PROCESS_INFORMATION pi{};
  const DWORD flags = CREATE_NO_WINDOW | DETACHED_PROCESS;
  const BOOL ok = ::CreateProcessW(exe.c_str(), cmdline.data(), nullptr, nullptr, TRUE, flags,
                                   nullptr, nullptr, &si, &pi);

  ::CloseHandle(h_write);
  if (h_nul != INVALID_HANDLE_VALUE) {
    ::CloseHandle(h_nul);
  }

  if (!ok) {
    ::CloseHandle(h_read);
    err_out = "CreateProcessW failed (error " + std::to_string(::GetLastError()) + ")";
    return std::nullopt;
  }

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  std::string buf;
  while (std::chrono::steady_clock::now() < deadline) {
    DWORD avail = 0;
    if (!::PeekNamedPipe(h_read, nullptr, 0, nullptr, &avail, nullptr)) {
      break;
    }
    if (avail > 0) {
      std::array<char, 512> chunk{};
      DWORD got = 0;
      const DWORD to_read = std::min<DWORD>(avail, static_cast<DWORD>(chunk.size()));
      if (!::ReadFile(h_read, chunk.data(), to_read, &got, nullptr) || got == 0) {
        break;
      }
      buf.append(chunk.data(), got);
      const std::size_t nl = buf.find('\n');
      if (nl != std::string::npos) {
        handshake_line = buf.substr(0, nl);
        if (!handshake_line.empty() && handshake_line.back() == '\r') {
          handshake_line.pop_back();
        }
        break;
      }
    } else {
      DWORD exit_code = 0;
      if (::GetExitCodeProcess(pi.hProcess, &exit_code) && exit_code != STILL_ACTIVE) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
  }

  ::CloseHandle(h_read);
  ::CloseHandle(pi.hThread);
  ::CloseHandle(pi.hProcess);
#else
  int pipefd[2]{-1, -1};
  if (::pipe(pipefd) != 0) {
    err_out = "pipe() failed";
    return std::nullopt;
  }

  const pid_t pid = ::fork();
  if (pid < 0) {
    ::close(pipefd[0]);
    ::close(pipefd[1]);
    err_out = "fork() failed";
    return std::nullopt;
  }
  if (pid == 0) {
    ::setsid();
    ::close(pipefd[0]);
    const int devnull = ::open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      ::dup2(devnull, STDIN_FILENO);
      ::dup2(devnull, STDERR_FILENO);
      ::close(devnull);
    }
    ::dup2(pipefd[1], STDOUT_FILENO);
    ::close(pipefd[1]);

    std::vector<std::string> argv_storage;
    argv_storage.push_back(exe.string());
    argv_storage.push_back("preview-server");
    for (const std::string& a : sub_args) {
      argv_storage.push_back(a);
    }
    std::vector<char*> argv_ptrs;
    argv_ptrs.reserve(argv_storage.size() + 1U);
    for (std::string& a : argv_storage) {
      argv_ptrs.push_back(a.data());
    }
    argv_ptrs.push_back(nullptr);
    ::execv(exe.c_str(), argv_ptrs.data());
    ::_exit(127);
  }

  ::close(pipefd[1]);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  std::string buf;
  while (std::chrono::steady_clock::now() < deadline) {
    pollfd pfd{};
    pfd.fd = pipefd[0];
    pfd.events = POLLIN;
    const int pr = ::poll(&pfd, 1, 100);
    if (pr > 0) {
      std::array<char, 512> chunk{};
      const ssize_t got = ::read(pipefd[0], chunk.data(), chunk.size());
      if (got <= 0) {
        break;
      }
      buf.append(chunk.data(), static_cast<std::size_t>(got));
      const std::size_t nl = buf.find('\n');
      if (nl != std::string::npos) {
        handshake_line = buf.substr(0, nl);
        break;
      }
    } else if (pr < 0) {
      break;
    }
  }
  ::close(pipefd[0]);
#endif

  if (handshake_line.empty()) {
    err_out = "Timed out waiting for yacut preview-server handshake";
    return std::nullopt;
  }

  try {
    json hs = json::parse(handshake_line);
    StoredSession s;
    s.port = static_cast<std::uint16_t>(hs.at("port").get<unsigned>());
    s.token = hs.at("token").get<std::string>();
    s.pid = hs.value("pid", static_cast<std::uint64_t>(0));
    s.static_html = static_html;
    return s;
  } catch (const std::exception& e) {
    err_out = std::string("Invalid preview-server handshake: ") + e.what();
    return std::nullopt;
  }
}

void print_usage() {
  std::cerr << "Usage: yacut preview <subcommand> [options]\n"
            << "Subcommands:\n"
            << "  open <draft.json|media> [--resource-root <dir>] [--static-html <path>]\n"
            << "                          [--port <N>] [--idle-timeout-sec <N>] [--cpu] [--json]\n"
            << "  notes [--json]          Fetch canvas review notes from running Review Deck\n"
            << "  clear-notes [--json]    Clear resolved review notes from running Review Deck\n"
            << "  status [--json]         Show current Review Deck server status\n"
            << "  stop [--json]           Stop the background Review Deck server\n";
}

int cmd_open(const std::vector<std::string>& args) {
  std::string draft_path;
  std::string resource_root;
  std::string static_html;
  std::uint16_t port = 0;
  std::uint32_t idle_timeout_sec = 180;
  bool prefer_gpu = true;

  for (std::size_t i = 0; i < args.size(); ++i) {
    const std::string_view a = args[i];
    if (a == "-h" || a == "--help") {
      print_usage();
      return 0;
    }
    if (a == "--json") {
      continue;
    }
    if (a == "--cpu") {
      prefer_gpu = false;
      continue;
    }
    if ((a == "--draft" || a == "-i") && i + 1 < args.size()) {
      draft_path = args[++i];
      continue;
    }
    if (a == "--resource-root" && i + 1 < args.size()) {
      resource_root = args[++i];
      continue;
    }
    if (a == "--static-html" && i + 1 < args.size()) {
      static_html = args[++i];
      continue;
    }
    if (a == "--port" && i + 1 < args.size()) {
      try {
        port = static_cast<std::uint16_t>(std::stoul(args[++i]));
      } catch (...) {
        std::cerr << "Invalid --port value\n";
        return 2;
      }
      continue;
    }
    if (a == "--idle-timeout-sec" && i + 1 < args.size()) {
      try {
        idle_timeout_sec = static_cast<std::uint32_t>(std::stoul(args[++i]));
      } catch (...) {
        std::cerr << "Invalid --idle-timeout-sec value\n";
        return 2;
      }
      continue;
    }
    if (!a.empty() && a[0] != '-' && draft_path.empty()) {
      draft_path = std::string(a);
      continue;
    }
    std::cerr << "Unknown option for `yacut preview open`: " << a << "\n";
    return 2;
  }

  if (draft_path.empty()) {
    json err;
    err["ok"] = false;
    err["error"] = "Missing required <draft.json|media> path";
    std::cout << err.dump() << "\n";
    return 2;
  }

  std::error_code ec;
  const fs::path abs_draft = fs::absolute(path_from_utf8(draft_path), ec);
  if (ec || !fs::exists(abs_draft, ec)) {
    json err;
    err["ok"] = false;
    err["error"] = "Draft or media file not found: " + draft_path;
    std::cout << err.dump() << "\n";
    return 1;
  }
  const std::string resolved_draft = path_to_utf8(abs_draft);
  const std::string resolved_root =
      resource_root.empty() ? path_to_utf8(abs_draft.parent_path())
                            : path_to_utf8(fs::absolute(path_from_utf8(resource_root), ec));
  const std::string resolved_html = resolve_static_html(static_html);

  // 1. Try reusing an existing live preview-server if static_html matches (or wasn't overridden).
  if (const auto stored = read_stored_session(); stored.has_value()) {
    const bool html_compatible =
        static_html.empty() || stored->static_html == resolved_html;
    const bool port_compatible = (port == 0) || (stored->port == port);
    if (html_compatible && port_compatible && is_server_alive(stored->port)) {
      json load_req;
      load_req["draft_path"] = resolved_draft;
      load_req["resource_root"] = resolved_root;
      const auto resp = http_request(stored->port, "POST", "/api/load?token=" + stored->token,
                                     load_req.dump(), 15000);
      if (resp.connected && resp.status_code == 200) {
        write_stored_session(*stored, resolved_draft, resolved_root);
        json out;
        out["ok"] = true;
        out["reused"] = true;
        out["preview_url"] =
            "http://127.0.0.1:" + std::to_string(stored->port) + "/?token=" + stored->token;
        out["ws_url"] =
            "ws://127.0.0.1:" + std::to_string(stored->port) + "/ws?token=" + stored->token;
        out["port"] = stored->port;
        out["token"] = stored->token;
        out["pid"] = stored->pid;
        out["draft_path"] = resolved_draft;
        out["resource_root"] = resolved_root;
        try {
          out["state"] = json::parse(resp.body);
        } catch (...) {
        }
        std::cout << out.dump() << "\n";
        return 0;
      }
    }
  }

  // 2. Spawn a fresh detached preview-server.
  std::vector<std::string> sub_args;
  sub_args.push_back("--draft");
  sub_args.push_back(resolved_draft);
  sub_args.push_back("--resource-root");
  sub_args.push_back(resolved_root);
  sub_args.push_back("--idle-timeout-sec");
  sub_args.push_back(std::to_string(idle_timeout_sec));
  if (port != 0) {
    sub_args.push_back("--port");
    sub_args.push_back(std::to_string(port));
  }
  if (!resolved_html.empty()) {
    sub_args.push_back("--static-html");
    sub_args.push_back(resolved_html);
  }
  if (!prefer_gpu) {
    sub_args.push_back("--cpu");
  }

  std::string spawn_err;
  const auto launched = spawn_detached_preview_server(sub_args, resolved_html, spawn_err);
  if (!launched.has_value()) {
    json err;
    err["ok"] = false;
    err["error"] = spawn_err;
    std::cout << err.dump() << "\n";
    return 1;
  }

  write_stored_session(*launched, resolved_draft, resolved_root);

  // Poll /api/state briefly until the startup draft finishes loading (or errors).
  json state_json;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
  while (std::chrono::steady_clock::now() < deadline) {
    const auto r = http_request(launched->port, "GET", "/api/state?token=" + launched->token, {},
                                1500);
    if (r.connected && r.status_code == 200) {
      try {
        state_json = json::parse(r.body);
        if (state_json.value("loaded", false) ||
            (state_json.contains("error") && state_json["error"].is_string())) {
          break;
        }
      } catch (...) {
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
  }

  json out;
  out["ok"] = true;
  out["reused"] = false;
  out["preview_url"] =
      "http://127.0.0.1:" + std::to_string(launched->port) + "/?token=" + launched->token;
  out["ws_url"] =
      "ws://127.0.0.1:" + std::to_string(launched->port) + "/ws?token=" + launched->token;
  out["port"] = launched->port;
  out["token"] = launched->token;
  out["pid"] = launched->pid;
  out["draft_path"] = resolved_draft;
  out["resource_root"] = resolved_root;
  if (!resolved_html.empty()) {
    out["static_html"] = resolved_html;
  }
  if (!state_json.is_null()) {
    out["state"] = state_json;
  }
  std::cout << out.dump() << "\n";
  return 0;
}

int cmd_notes() {
  const auto stored = read_stored_session();
  if (!stored.has_value() || !is_server_alive(stored->port)) {
    json out;
    out["ok"] = true;
    out["running"] = false;
    out["count"] = 0;
    out["notes"] = json::array();
    std::cout << out.dump() << "\n";
    return 0;
  }
  const auto r =
      http_request(stored->port, "GET", "/api/review-notes?token=" + stored->token, {}, 3000);
  if (!r.connected || r.status_code != 200) {
    json err;
    err["ok"] = false;
    err["error"] = "Failed to fetch review notes from preview-server";
    std::cout << err.dump() << "\n";
    return 1;
  }
  try {
    json payload = json::parse(r.body);
    json out;
    out["ok"] = true;
    out["running"] = true;
    out["draft_path"] = payload.value("draft_path", std::string{});
    out["resource_root"] = payload.value("resource_root", std::string{});
    const json notes = payload.contains("notes") && payload["notes"].is_array() ? payload["notes"]
                                                                                : json::array();
    out["count"] = notes.size();
    out["notes"] = notes;
    std::cout << out.dump() << "\n";
    return 0;
  } catch (const std::exception& e) {
    json err;
    err["ok"] = false;
    err["error"] = std::string("Invalid review notes payload: ") + e.what();
    std::cout << err.dump() << "\n";
    return 1;
  }
}

int cmd_clear_notes() {
  const auto stored = read_stored_session();
  if (!stored.has_value() || !is_server_alive(stored->port)) {
    json out;
    out["ok"] = true;
    out["running"] = false;
    out["cleared"] = false;
    std::cout << out.dump() << "\n";
    return 0;
  }
  const auto r =
      http_request(stored->port, "POST", "/api/clear-notes?token=" + stored->token, "{}", 3000);
  json out;
  out["ok"] = r.connected && r.status_code == 200;
  out["running"] = true;
  out["cleared"] = out["ok"];
  std::cout << out.dump() << "\n";
  return out["ok"].get<bool>() ? 0 : 1;
}

int cmd_status() {
  const auto stored = read_stored_session();
  if (!stored.has_value() || !is_server_alive(stored->port)) {
    json out;
    out["ok"] = true;
    out["running"] = false;
    std::cout << out.dump() << "\n";
    return 0;
  }
  const auto r =
      http_request(stored->port, "GET", "/api/state?token=" + stored->token, {}, 3000);
  json out;
  out["ok"] = true;
  out["running"] = true;
  out["port"] = stored->port;
  out["pid"] = stored->pid;
  out["preview_url"] =
      "http://127.0.0.1:" + std::to_string(stored->port) + "/?token=" + stored->token;
  if (r.connected && r.status_code == 200) {
    try {
      out["state"] = json::parse(r.body);
    } catch (...) {
    }
  }
  std::cout << out.dump() << "\n";
  return 0;
}

int cmd_stop() {
  const auto stored = read_stored_session();
  bool stopped = false;
  if (stored.has_value() && is_server_alive(stored->port)) {
    const auto r =
        http_request(stored->port, "POST", "/api/shutdown?token=" + stored->token, "{}", 2000);
    stopped = r.connected && r.status_code == 200;
  }
  remove_stored_session();
  json out;
  out["ok"] = true;
  out["stopped"] = stopped;
  std::cout << out.dump() << "\n";
  return 0;
}

}  // namespace

int run_preview_cli(const std::vector<std::string>& args) {
  if (args.empty() || args[0] == "-h" || args[0] == "--help") {
    print_usage();
    return args.empty() ? 2 : 0;
  }
  const std::string_view sub = args[0];
  std::vector<std::string> rest(args.begin() + 1, args.end());
  if (sub == "open") {
    return cmd_open(rest);
  }
  if (sub == "notes") {
    return cmd_notes();
  }
  if (sub == "clear-notes") {
    return cmd_clear_notes();
  }
  if (sub == "status") {
    return cmd_status();
  }
  if (sub == "stop") {
    return cmd_stop();
  }
  std::cerr << "Unknown preview subcommand: " << sub << "\n";
  print_usage();
  return 2;
}

}  // namespace yacut::preview_server
