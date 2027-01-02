// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "preview_server/preview_server.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <iostream>
#include <mutex>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "preview_server/preview_session.hpp"
#include "preview_server/ws_server.hpp"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace yacut::preview_server {

namespace {

std::atomic<bool> g_signal_stop{false};

void signal_handler(int /*sig*/) { g_signal_stop.store(true, std::memory_order_relaxed); }

std::uint64_t current_pid() noexcept {
#if defined(_WIN32)
  return static_cast<std::uint64_t>(::GetCurrentProcessId());
#else
  return static_cast<std::uint64_t>(::getpid());
#endif
}

std::string generate_hex_token(std::size_t byte_count = 16) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::random_device rd;
  std::string out;
  out.reserve(byte_count * 2U);
  for (std::size_t i = 0; i < byte_count; ++i) {
    const auto b = static_cast<std::uint8_t>(rd() & 0xFFU);
    out.push_back(kHex[(b >> 4U) & 0x0FU]);
    out.push_back(kHex[b & 0x0FU]);
  }
  return out;
}

struct ServerOptions {
  std::uint16_t port = 0;
  std::string token;
  std::string static_html;
  std::string draft_path;
  std::string resource_root;
  std::string note;
  bool parent_stdin_eof = false;
  std::uint32_t hibernate_sec = 20;
  std::uint32_t idle_timeout_sec = 60;
  std::uint32_t fps = 30;
  std::uint32_t max_edge = 1280;
  int jpeg_quality = 80;
  bool prefer_gpu = true;
  bool watch = true;
  bool show_help = false;
};

void print_usage() {
  std::cerr << "Usage: yacut preview-server [options]\n"
            << "  --port <N>               Bind port on 127.0.0.1 (default: 0 = ephemeral)\n"
            << "  --token <str>            Session token (default: random 32-char hex)\n"
            << "  --static-html <path>     Serve HTML file at GET /\n"
            << "  --draft <path>           Load draft.json or media file on startup\n"
            << "  --resource-root <dir>    Resource root directory for startup draft\n"
            << "  --parent-stdin-eof       Exit cleanly when stdin reaches EOF\n"
            << "  --hibernate-sec <N>      Release GPU/audio after N idle seconds (default: 20, 0=off)\n"
            << "  --idle-timeout-sec <N>   Exit after N seconds with 0 WS clients (default: 60)\n"
            << "  --fps <N>                Default playback FPS (default: 30)\n"
            << "  --max-edge <N>           Cap preview resolution long edge (default: 1280)\n"
            << "  --jpeg-quality <1..100>  JPEG frame quality (default: 80)\n"
            << "  --watch                  Watch draft.json for live hot reload (default: on)\n"
            << "  --no-watch               Disable live draft.json watching\n"
            << "  --cpu                    Force CPU renderer\n"
            << "  -h, --help               Show this help\n";
}

bool parse_args(const std::vector<std::string>& args, ServerOptions& out) {
  for (std::size_t i = 0; i < args.size(); ++i) {
    const std::string_view arg = args[i];
    if (arg == "-h" || arg == "--help") {
      out.show_help = true;
      return true;
    }
    if (arg == "--port" && i + 1 < args.size()) {
      try {
        const unsigned long v = std::stoul(args[++i]);
        if (v > 65535UL) {
          return false;
        }
        out.port = static_cast<std::uint16_t>(v);
      } catch (...) {
        return false;
      }
      continue;
    }
    if (arg == "--token" && i + 1 < args.size()) {
      out.token = args[++i];
      continue;
    }
    if (arg == "--static-html" && i + 1 < args.size()) {
      out.static_html = args[++i];
      continue;
    }
    if (arg == "--draft" && i + 1 < args.size()) {
      out.draft_path = args[++i];
      continue;
    }
    if (arg == "--resource-root" && i + 1 < args.size()) {
      out.resource_root = args[++i];
      continue;
    }
    if (arg == "--note" && i + 1 < args.size()) {
      out.note = args[++i];
      continue;
    }
    if (arg == "--parent-stdin-eof") {
      out.parent_stdin_eof = true;
      continue;
    }
    if (arg == "--hibernate-sec" && i + 1 < args.size()) {
      try {
        out.hibernate_sec = static_cast<std::uint32_t>(std::stoul(args[++i]));
      } catch (...) {
        return false;
      }
      continue;
    }
    if (arg == "--idle-timeout-sec" && i + 1 < args.size()) {
      try {
        out.idle_timeout_sec = static_cast<std::uint32_t>(std::stoul(args[++i]));
      } catch (...) {
        return false;
      }
      continue;
    }
    if (arg == "--fps" && i + 1 < args.size()) {
      try {
        const unsigned long v = std::stoul(args[++i]);
        if (v == 0 || v > 240) {
          return false;
        }
        out.fps = static_cast<std::uint32_t>(v);
      } catch (...) {
        return false;
      }
      continue;
    }
    if (arg == "--max-edge" && i + 1 < args.size()) {
      try {
        out.max_edge = static_cast<std::uint32_t>(std::stoul(args[++i]));
      } catch (...) {
        return false;
      }
      continue;
    }
    if (arg == "--jpeg-quality" && i + 1 < args.size()) {
      try {
        out.jpeg_quality = std::stoi(args[++i]);
      } catch (...) {
        return false;
      }
      continue;
    }
    if (arg == "--watch") {
      out.watch = true;
      continue;
    }
    if (arg == "--no-watch") {
      out.watch = false;
      continue;
    }
    if (arg == "--cpu") {
      out.prefer_gpu = false;
      continue;
    }
    std::cerr << "Unknown or incomplete option: " << arg << "\n";
    return false;
  }
  return true;
}

}  // namespace

int run(const std::vector<std::string>& args) {
  ServerOptions opts;
  if (!parse_args(args, opts)) {
    print_usage();
    return 2;
  }
  if (opts.show_help) {
    print_usage();
    return 0;
  }

  if (opts.token.empty()) {
    opts.token = generate_hex_token(16);
  }

  g_signal_stop.store(false, std::memory_order_relaxed);
  std::signal(SIGINT, signal_handler);
  std::signal(SIGTERM, signal_handler);

  std::mutex stop_mutex;
  std::condition_variable stop_cv;
  std::atomic<bool> stop_requested{false};

  auto request_stop = [&]() {
    stop_requested.store(true, std::memory_order_release);
    stop_cv.notify_all();
  };

  std::mutex idle_mutex;
  auto idle_since = std::chrono::steady_clock::now();
  bool is_idle = true;
  bool hibernated = false;

  WsServer ws_server;
  SessionConfig session_cfg{};
  session_cfg.fps = opts.fps;
  session_cfg.max_edge = opts.max_edge;
  session_cfg.jpeg_quality = opts.jpeg_quality;
  session_cfg.prefer_gpu = opts.prefer_gpu;

  PreviewSession session(ws_server, session_cfg, request_stop);

  WsServerCallbacks ws_callbacks{};
  ws_callbacks.on_connect = [&](ClientId id) {
    {
      std::lock_guard<std::mutex> lock(idle_mutex);
      is_idle = false;
      hibernated = false;
    }
    session.on_client_connect(id);
  };
  ws_callbacks.on_disconnect = [&](ClientId /*id*/) {
    if (ws_server.client_count() == 0) {
      {
        std::lock_guard<std::mutex> lock(idle_mutex);
        is_idle = true;
        idle_since = std::chrono::steady_clock::now();
      }
      session.on_all_clients_disconnected();
    }
  };
  ws_callbacks.on_text = [&](ClientId id, const std::string& msg) {
    session.on_text_message(id, msg);
  };
  ws_callbacks.on_http = [&](std::string_view method, std::string_view path,
                             std::string_view query, std::string_view body) -> HttpResponse {
    {
      std::lock_guard<std::mutex> lock(idle_mutex);
      idle_since = std::chrono::steady_clock::now();
      if (method == "POST" && path == "/api/load") {
        hibernated = false;
      }
    }
    return session.handle_http_api(method, path, query, body);
  };

  if (!ws_server.start(opts.port, opts.token, opts.static_html, std::move(ws_callbacks))) {
    std::cerr << "Failed to bind preview-server on 127.0.0.1:" << opts.port << "\n";
    return 1;
  }

  // Print ONE flushed JSON handshake line to stdout immediately after bind.
  nlohmann::json handshake;
  handshake["port"] = ws_server.bound_port();
  handshake["token"] = opts.token;
  handshake["pid"] = current_pid();
  std::cout << handshake.dump() << "\n" << std::flush;

  // Optional parent-stdin-eof watcher thread (detached on exit so we never block on stdin).
  if (opts.parent_stdin_eof) {
    std::thread stdin_watcher([&]() {
#if defined(_WIN32)
      HANDLE h_stdin = ::GetStdHandle(STD_INPUT_HANDLE);
      if (h_stdin == INVALID_HANDLE_VALUE || h_stdin == nullptr) {
        request_stop();
        return;
      }
      char buf[256];
      DWORD read_bytes = 0;
      while (::ReadFile(h_stdin, buf, sizeof(buf), &read_bytes, nullptr)) {
        if (read_bytes == 0) {
          break;
        }
      }
#else
      char buf[256];
      while (true) {
        const ssize_t n = ::read(STDIN_FILENO, buf, sizeof(buf));
        if (n <= 0) {
          break;
        }
      }
#endif
      request_stop();
    });
    stdin_watcher.detach();
  }

  // Load startup draft if specified.
  if (!opts.draft_path.empty()) {
    static_cast<void>(session.load_draft(opts.draft_path, opts.resource_root, opts.note));
  }

  // Main wait loop: wake on shutdown request, OS signal, or idle timeout.
  {
    std::unique_lock<std::mutex> lock(stop_mutex);
    while (!stop_requested.load(std::memory_order_acquire) &&
           !g_signal_stop.load(std::memory_order_relaxed)) {
      stop_cv.wait_for(lock, std::chrono::milliseconds(100));

      if (opts.watch) {
        lock.unlock();
        session.poll_watch();
        lock.lock();
      }

      bool should_hibernate = false;
      bool should_exit = false;
      {
        std::lock_guard<std::mutex> ilock(idle_mutex);
        if (is_idle) {
          const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
              std::chrono::steady_clock::now() - idle_since);
          if (opts.idle_timeout_sec > 0 &&
              elapsed.count() >= static_cast<std::int64_t>(opts.idle_timeout_sec)) {
            should_exit = true;
          } else if (opts.hibernate_sec > 0 && !hibernated &&
                     elapsed.count() >= static_cast<std::int64_t>(opts.hibernate_sec)) {
            hibernated = true;
            should_hibernate = true;
          }
        }
      }
      if (should_exit) {
        break;
      }
      if (should_hibernate) {
        session.hibernate();
      }
    }
  }

  ws_server.stop();
  session.shutdown();
  return 0;
}

}  // namespace yacut::preview_server
