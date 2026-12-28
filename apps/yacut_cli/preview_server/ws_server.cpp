// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "preview_server/ws_server.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <string_view>
#include <utility>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

namespace yacut::preview_server {

namespace {

#if defined(_WIN32)
using NativeSocket = SOCKET;
constexpr NativeSocket kInvalidSocket = INVALID_SOCKET;

inline void close_socket(NativeSocket s) noexcept {
  if (s != kInvalidSocket) {
    ::closesocket(s);
  }
}

inline void shutdown_socket(NativeSocket s) noexcept {
  if (s != kInvalidSocket) {
    ::shutdown(s, SD_BOTH);
  }
}

inline int last_socket_error() noexcept { return ::WSAGetLastError(); }

inline bool set_socket_timeouts(NativeSocket s, int recv_ms, int send_ms) noexcept {
  const DWORD r = static_cast<DWORD>(recv_ms);
  const DWORD w = static_cast<DWORD>(send_ms);
  const bool ok_r =
      ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&r), sizeof(r)) == 0;
  const bool ok_w =
      ::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&w), sizeof(w)) == 0;
  return ok_r && ok_w;
}

struct WinsockGuard {
  bool ok = false;
  WinsockGuard() {
    WSADATA data{};
    ok = (::WSAStartup(MAKEWORD(2, 2), &data) == 0);
  }
  ~WinsockGuard() {
    if (ok) {
      ::WSACleanup();
    }
  }
};
#else
using NativeSocket = int;
constexpr NativeSocket kInvalidSocket = -1;

inline void close_socket(NativeSocket s) noexcept {
  if (s != kInvalidSocket) {
    ::close(s);
  }
}

inline void shutdown_socket(NativeSocket s) noexcept {
  if (s != kInvalidSocket) {
    ::shutdown(s, SHUT_RDWR);
  }
}

inline int last_socket_error() noexcept { return errno; }

inline bool set_socket_timeouts(NativeSocket s, int recv_ms, int send_ms) noexcept {
  timeval r{};
  r.tv_sec = recv_ms / 1000;
  r.tv_usec = (recv_ms % 1000) * 1000;
  timeval w{};
  w.tv_sec = send_ms / 1000;
  w.tv_usec = (send_ms % 1000) * 1000;
  const bool ok_r = ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &r, sizeof(r)) == 0;
  const bool ok_w = ::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &w, sizeof(w)) == 0;
  return ok_r && ok_w;
}
#endif

inline std::intptr_t to_fd(NativeSocket s) noexcept {
  return s == kInvalidSocket ? static_cast<std::intptr_t>(-1) : static_cast<std::intptr_t>(s);
}

inline NativeSocket from_fd(std::intptr_t fd) noexcept {
  return fd < 0 ? kInvalidSocket : static_cast<NativeSocket>(fd);
}

bool send_all(NativeSocket s, const std::uint8_t* data, std::size_t size) {
  std::size_t sent_total = 0;
  while (sent_total < size) {
    const std::size_t remaining = size - sent_total;
    const int chunk = static_cast<int>(std::min<std::size_t>(remaining, 1U << 20));
#if defined(_WIN32)
    const int n = ::send(s, reinterpret_cast<const char*>(data + sent_total), chunk, 0);
#else
    const ssize_t n = ::send(s, data + sent_total, static_cast<std::size_t>(chunk), MSG_NOSIGNAL);
#endif
    if (n <= 0) {
      return false;
    }
    sent_total += static_cast<std::size_t>(n);
  }
  return true;
}

bool send_all_str(NativeSocket s, std::string_view text) {
  return send_all(s, reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
}

enum class RecvStatus : std::uint8_t {
  ok,
  timeout,
  closed_or_error,
};

RecvStatus recv_exact(NativeSocket s, std::uint8_t* dst, std::size_t size,
                      const std::atomic<bool>& running) {
  std::size_t got = 0;
  while (got < size) {
    if (!running.load(std::memory_order_relaxed)) {
      return RecvStatus::closed_or_error;
    }
    const int want = static_cast<int>(std::min<std::size_t>(size - got, 1U << 20));
#if defined(_WIN32)
    const int n = ::recv(s, reinterpret_cast<char*>(dst + got), want, 0);
    if (n < 0) {
      const int err = last_socket_error();
      if (err == WSAETIMEDOUT || err == WSAEINTR) {
        if (got == 0) {
          return RecvStatus::timeout;
        }
        continue;
      }
      return RecvStatus::closed_or_error;
    }
#else
    const ssize_t n = ::recv(s, dst + got, static_cast<std::size_t>(want), 0);
    if (n < 0) {
      const int err = last_socket_error();
      if (err == EAGAIN || err == EWOULDBLOCK || err == EINTR) {
        if (got == 0) {
          return RecvStatus::timeout;
        }
        continue;
      }
      return RecvStatus::closed_or_error;
    }
#endif
    if (n == 0) {
      return RecvStatus::closed_or_error;
    }
    got += static_cast<std::size_t>(n);
  }
  return RecvStatus::ok;
}

// ---- RFC 3174 SHA-1 (for Sec-WebSocket-Accept) ----

inline std::uint32_t rotl32(std::uint32_t v, unsigned bits) noexcept {
  return (v << bits) | (v >> (32U - bits));
}

std::array<std::uint8_t, 20> sha1_digest(std::string_view input) {
  std::uint32_t h0 = 0x67452301U;
  std::uint32_t h1 = 0xEFCDAB89U;
  std::uint32_t h2 = 0x98BADCFEU;
  std::uint32_t h3 = 0x10325476U;
  std::uint32_t h4 = 0xC3D2E1F0U;

  std::vector<std::uint8_t> msg(input.begin(), input.end());
  const std::uint64_t bit_len = static_cast<std::uint64_t>(msg.size()) * 8ULL;
  msg.push_back(0x80U);
  while ((msg.size() % 64U) != 56U) {
    msg.push_back(0x00U);
  }
  for (int i = 7; i >= 0; --i) {
    msg.push_back(static_cast<std::uint8_t>((bit_len >> (i * 8)) & 0xFFU));
  }

  for (std::size_t chunk = 0; chunk < msg.size(); chunk += 64U) {
    std::uint32_t w[80]{};
    for (int i = 0; i < 16; ++i) {
      const std::size_t idx = chunk + static_cast<std::size_t>(i) * 4U;
      w[i] = (static_cast<std::uint32_t>(msg[idx]) << 24U) |
             (static_cast<std::uint32_t>(msg[idx + 1]) << 16U) |
             (static_cast<std::uint32_t>(msg[idx + 2]) << 8U) |
             static_cast<std::uint32_t>(msg[idx + 3]);
    }
    for (int i = 16; i < 80; ++i) {
      w[i] = rotl32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1U);
    }

    std::uint32_t a = h0;
    std::uint32_t b = h1;
    std::uint32_t c = h2;
    std::uint32_t d = h3;
    std::uint32_t e = h4;

    for (int i = 0; i < 80; ++i) {
      std::uint32_t f = 0;
      std::uint32_t k = 0;
      if (i < 20) {
        f = (b & c) | ((~b) & d);
        k = 0x5A827999U;
      } else if (i < 40) {
        f = b ^ c ^ d;
        k = 0x6ED9EBA1U;
      } else if (i < 60) {
        f = (b & c) | (b & d) | (c & d);
        k = 0x8F1BBCDCU;
      } else {
        f = b ^ c ^ d;
        k = 0xCA62C1D6U;
      }
      const std::uint32_t temp = rotl32(a, 5U) + f + e + k + w[i];
      e = d;
      d = c;
      c = rotl32(b, 30U);
      b = a;
      a = temp;
    }

    h0 += a;
    h1 += b;
    h2 += c;
    h3 += d;
    h4 += e;
  }

  std::array<std::uint8_t, 20> out{};
  const std::uint32_t hs[5] = {h0, h1, h2, h3, h4};
  for (int i = 0; i < 5; ++i) {
    out[static_cast<std::size_t>(i * 4 + 0)] = static_cast<std::uint8_t>((hs[i] >> 24U) & 0xFFU);
    out[static_cast<std::size_t>(i * 4 + 1)] = static_cast<std::uint8_t>((hs[i] >> 16U) & 0xFFU);
    out[static_cast<std::size_t>(i * 4 + 2)] = static_cast<std::uint8_t>((hs[i] >> 8U) & 0xFFU);
    out[static_cast<std::size_t>(i * 4 + 3)] = static_cast<std::uint8_t>(hs[i] & 0xFFU);
  }
  return out;
}

std::string base64_encode(const std::uint8_t* data, std::size_t len) {
  static constexpr char kTable[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((len + 2U) / 3U) * 4U);
  for (std::size_t i = 0; i < len; i += 3U) {
    const std::uint32_t b0 = data[i];
    const std::uint32_t b1 = (i + 1U < len) ? data[i + 1U] : 0U;
    const std::uint32_t b2 = (i + 2U < len) ? data[i + 2U] : 0U;
    const std::uint32_t triple = (b0 << 16U) | (b1 << 8U) | b2;
    out.push_back(kTable[(triple >> 18U) & 0x3FU]);
    out.push_back(kTable[(triple >> 12U) & 0x3FU]);
    out.push_back((i + 1U < len) ? kTable[(triple >> 6U) & 0x3FU] : '=');
    out.push_back((i + 2U < len) ? kTable[triple & 0x3FU] : '=');
  }
  return out;
}

std::string compute_ws_accept(std::string_view key) {
  static constexpr std::string_view kGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
  std::string combined;
  combined.reserve(key.size() + kGuid.size());
  combined.append(key);
  combined.append(kGuid);
  const auto digest = sha1_digest(combined);
  return base64_encode(digest.data(), digest.size());
}

std::string to_lower_ascii(std::string_view sv) {
  std::string out;
  out.reserve(sv.size());
  for (char c : sv) {
    out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  return out;
}

std::string_view trim_ascii(std::string_view sv) {
  while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' ||
                         sv.front() == '\n')) {
    sv.remove_prefix(1);
  }
  while (!sv.empty() &&
         (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) {
    sv.remove_suffix(1);
  }
  return sv;
}

std::string url_decode(std::string_view sv) {
  std::string out;
  out.reserve(sv.size());
  auto hex_val = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
  };
  for (std::size_t i = 0; i < sv.size(); ++i) {
    if (sv[i] == '%' && i + 2 < sv.size()) {
      const int hi = hex_val(sv[i + 1]);
      const int lo = hex_val(sv[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;
        continue;
      }
    } else if (sv[i] == '+') {
      out.push_back(' ');
      continue;
    }
    out.push_back(sv[i]);
  }
  return out;
}

std::string extract_query_param(std::string_view query, std::string_view key) {
  std::size_t pos = 0;
  while (pos < query.size()) {
    const std::size_t amp = query.find('&', pos);
    const std::string_view pair =
        (amp == std::string_view::npos) ? query.substr(pos) : query.substr(pos, amp - pos);
    const std::size_t eq = pair.find('=');
    if (eq != std::string_view::npos) {
      if (pair.substr(0, eq) == key) {
        return url_decode(pair.substr(eq + 1));
      }
    }
    if (amp == std::string_view::npos) {
      break;
    }
    pos = amp + 1;
  }
  return {};
}

bool constant_time_equals(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) {
    return false;
  }
  unsigned char diff = 0;
  for (std::size_t i = 0; i < a.size(); ++i) {
    diff |= static_cast<unsigned char>(a[i] ^ b[i]);
  }
  return diff == 0;
}

void send_http_response(NativeSocket s, int status_code, std::string_view reason,
                        std::string_view content_type, std::string_view body) {
  std::ostringstream oss;
  oss << "HTTP/1.1 " << status_code << " " << reason << "\r\n"
      << "Content-Type: " << content_type << "\r\n"
      << "Content-Length: " << body.size() << "\r\n"
      << "Cache-Control: no-store\r\n"
      << "Connection: close\r\n\r\n";
  const std::string header = oss.str();
  if (send_all_str(s, header) && !body.empty()) {
    static_cast<void>(send_all_str(s, body));
  }
}

}  // namespace

struct WsServer::ClientConn {
  ClientId id = 0;
  NativeSocket sock = kInvalidSocket;
  std::mutex send_mutex;
  std::atomic<bool> alive{true};
};

WsServer::WsServer() {
#if defined(_WIN32)
  static WinsockGuard winsock_init;
  (void)winsock_init;
#endif
}

WsServer::~WsServer() { stop(); }

bool WsServer::start(std::uint16_t port, std::string token, std::string static_html_path,
                     WsServerCallbacks callbacks) {
  if (running_.load(std::memory_order_relaxed)) {
    return false;
  }
  token_ = std::move(token);
  static_html_path_ = std::move(static_html_path);
  callbacks_ = std::move(callbacks);

  NativeSocket s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s == kInvalidSocket) {
    return false;
  }

  const int reuse = 1;
  static_cast<void>(
      ::setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse)));

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);  // 127.0.0.1 only
  addr.sin_port = ::htons(port);

  if (::bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    close_socket(s);
    return false;
  }

  sockaddr_in bound{};
#if defined(_WIN32)
  int bound_len = sizeof(bound);
#else
  socklen_t bound_len = sizeof(bound);
#endif
  if (::getsockname(s, reinterpret_cast<sockaddr*>(&bound), &bound_len) != 0) {
    close_socket(s);
    return false;
  }

  if (::listen(s, 16) != 0) {
    close_socket(s);
    return false;
  }

  bound_port_.store(::ntohs(bound.sin_port), std::memory_order_relaxed);
  listen_fd_.store(to_fd(s), std::memory_order_relaxed);
  running_.store(true, std::memory_order_release);
  accept_thread_ = std::thread(&WsServer::accept_loop, this);
  return true;
}

void WsServer::stop() {
  if (!running_.exchange(false, std::memory_order_acq_rel)) {
    return;
  }

  const NativeSocket listen_sock = from_fd(listen_fd_.exchange(-1, std::memory_order_acq_rel));
  if (listen_sock != kInvalidSocket) {
    shutdown_socket(listen_sock);
    close_socket(listen_sock);
  }

  {
    std::lock_guard<std::mutex> lock(clients_mutex_);
    for (auto& [id, conn] : clients_) {
      conn->alive.store(false, std::memory_order_relaxed);
      shutdown_socket(conn->sock);
    }
  }

  if (accept_thread_.joinable()) {
    accept_thread_.join();
  }

  std::vector<std::thread> to_join;
  {
    std::lock_guard<std::mutex> lock(conn_threads_mutex_);
    to_join.swap(worker_threads_);
  }
  for (std::thread& t : to_join) {
    if (t.joinable()) {
      t.join();
    }
  }

  {
    std::lock_guard<std::mutex> lock(clients_mutex_);
    for (auto& [id, conn] : clients_) {
      close_socket(conn->sock);
    }
    clients_.clear();
  }
}

std::size_t WsServer::client_count() const {
  std::lock_guard<std::mutex> lock(clients_mutex_);
  return clients_.size();
}

void WsServer::accept_loop() {
  while (running_.load(std::memory_order_acquire)) {
    const NativeSocket listen_sock = from_fd(listen_fd_.load(std::memory_order_acquire));
    if (listen_sock == kInvalidSocket) {
      break;
    }
    sockaddr_in peer{};
#if defined(_WIN32)
    int peer_len = sizeof(peer);
#else
    socklen_t peer_len = sizeof(peer);
#endif
    NativeSocket client_sock =
        ::accept(listen_sock, reinterpret_cast<sockaddr*>(&peer), &peer_len);
    if (client_sock == kInvalidSocket) {
      if (!running_.load(std::memory_order_acquire)) {
        break;
      }
      continue;
    }

    const int nodelay = 1;
    static_cast<void>(::setsockopt(client_sock, IPPROTO_TCP, TCP_NODELAY,
                                   reinterpret_cast<const char*>(&nodelay), sizeof(nodelay)));
    static_cast<void>(set_socket_timeouts(client_sock, 500, 2000));

    std::lock_guard<std::mutex> lock(conn_threads_mutex_);
    worker_threads_.emplace_back(&WsServer::handle_connection, this, to_fd(client_sock));
  }
}

void WsServer::handle_connection(std::intptr_t sock_fd) {
  const NativeSocket sock = from_fd(sock_fd);
  if (sock == kInvalidSocket) {
    return;
  }

  // Read HTTP request headers (up to 16 KiB).
  std::string raw;
  raw.reserve(1024);
  std::array<char, 1024> buf{};
  std::size_t header_end = std::string::npos;
  while (running_.load(std::memory_order_acquire) && raw.size() < 16384U) {
#if defined(_WIN32)
    const int n = ::recv(sock, buf.data(), static_cast<int>(buf.size()), 0);
    if (n < 0) {
      const int err = last_socket_error();
      if (err == WSAETIMEDOUT || err == WSAEINTR) {
        continue;
      }
      close_socket(sock);
      return;
    }
#else
    const ssize_t n = ::recv(sock, buf.data(), buf.size(), 0);
    if (n < 0) {
      const int err = last_socket_error();
      if (err == EAGAIN || err == EWOULDBLOCK || err == EINTR) {
        continue;
      }
      close_socket(sock);
      return;
    }
#endif
    if (n == 0) {
      close_socket(sock);
      return;
    }
    raw.append(buf.data(), static_cast<std::size_t>(n));
    header_end = raw.find("\r\n\r\n");
    if (header_end != std::string::npos) {
      break;
    }
  }

  if (header_end == std::string::npos) {
    send_http_response(sock, 400, "Bad Request", "text/plain", "Malformed HTTP request\n");
    close_socket(sock);
    return;
  }

  const std::string_view header_block(raw.data(), header_end);
  const std::size_t first_crlf = header_block.find("\r\n");
  const std::string_view req_line = (first_crlf == std::string_view::npos)
                                        ? header_block
                                        : header_block.substr(0, first_crlf);

  // Parse "METHOD TARGET HTTP/1.1"
  const std::size_t sp1 = req_line.find(' ');
  const std::size_t sp2 = (sp1 == std::string_view::npos) ? std::string_view::npos
                                                          : req_line.find(' ', sp1 + 1);
  if (sp1 == std::string_view::npos || sp2 == std::string_view::npos) {
    send_http_response(sock, 400, "Bad Request", "text/plain", "Invalid request line\n");
    close_socket(sock);
    return;
  }
  const std::string_view method = req_line.substr(0, sp1);
  const std::string_view target = req_line.substr(sp1 + 1, sp2 - sp1 - 1);

  std::unordered_map<std::string, std::string> headers;
  if (first_crlf != std::string_view::npos) {
    std::size_t pos = first_crlf + 2;
    while (pos < header_block.size()) {
      const std::size_t next = header_block.find("\r\n", pos);
      const std::string_view line = (next == std::string_view::npos)
                                        ? header_block.substr(pos)
                                        : header_block.substr(pos, next - pos);
      const std::size_t colon = line.find(':');
      if (colon != std::string_view::npos) {
        headers[to_lower_ascii(trim_ascii(line.substr(0, colon)))] =
            std::string(trim_ascii(line.substr(colon + 1)));
      }
      if (next == std::string_view::npos) {
        break;
      }
      pos = next + 2;
    }
  }

  std::string_view path = target;
  std::string_view query;
  if (const std::size_t qpos = target.find('?'); qpos != std::string_view::npos) {
    path = target.substr(0, qpos);
    query = target.substr(qpos + 1);
  }

  if (method != "GET" && method != "POST") {
    send_http_response(sock, 405, "Method Not Allowed", "text/plain",
                       "Only GET and POST are supported\n");
    close_socket(sock);
    return;
  }

  // Read optional request body for POST requests (capped at 4 MiB).
  std::string body;
  if (method == "POST") {
    std::size_t content_length = 0;
    if (const auto it = headers.find("content-length"); it != headers.end()) {
      try {
        content_length = static_cast<std::size_t>(std::stoull(it->second));
      } catch (...) {
        send_http_response(sock, 400, "Bad Request", "application/json",
                           R"({"ok":false,"error":"Invalid Content-Length"})");
        close_socket(sock);
        return;
      }
    }
    constexpr std::size_t kMaxBodyBytes = 4U * 1024U * 1024U;
    if (content_length > kMaxBodyBytes) {
      send_http_response(sock, 413, "Payload Too Large", "application/json",
                         R"({"ok":false,"error":"Request body too large"})");
      close_socket(sock);
      return;
    }
    const std::size_t body_start = header_end + 4U;
    if (raw.size() > body_start) {
      body.assign(raw.data() + body_start,
                  std::min(content_length, raw.size() - body_start));
    }
    if (body.size() < content_length) {
      const std::size_t prev_size = body.size();
      body.resize(content_length);
      const RecvStatus st = recv_exact(
          sock, reinterpret_cast<std::uint8_t*>(body.data() + prev_size),
          content_length - prev_size, running_);
      if (st != RecvStatus::ok) {
        send_http_response(sock, 400, "Bad Request", "application/json",
                           R"({"ok":false,"error":"Incomplete request body"})");
        close_socket(sock);
        return;
      }
    }
  }

  if (path == "/health") {
    send_http_response(sock, 200, "OK", "application/json", R"({"ok":true})");
    close_socket(sock);
    return;
  }

  if (path.rfind("/api/", 0) == 0) {
    std::string req_token = extract_query_param(query, "token");
    if (req_token.empty()) {
      if (const auto it = headers.find("x-yacut-token"); it != headers.end()) {
        req_token = it->second;
      }
    }
    if (!token_.empty() && !constant_time_equals(req_token, token_)) {
      send_http_response(sock, 401, "Unauthorized", "application/json",
                         R"({"ok":false,"error":"Invalid session token"})");
      close_socket(sock);
      return;
    }
    if (callbacks_.on_http) {
      const HttpResponse resp = callbacks_.on_http(method, path, query, body);
      send_http_response(sock, resp.status_code, resp.reason, resp.content_type, resp.body);
    } else {
      send_http_response(sock, 404, "Not Found", "application/json",
                         R"({"ok":false,"error":"API handler not configured"})");
    }
    close_socket(sock);
    return;
  }

  if (method != "GET") {
    send_http_response(sock, 405, "Method Not Allowed", "text/plain", "Only GET is supported\n");
    close_socket(sock);
    return;
  }

  if (path == "/" || path == "/index.html") {
    if (static_html_path_.empty()) {
      send_http_response(sock, 404, "Not Found", "text/plain", "No static HTML configured\n");
      close_socket(sock);
      return;
    }
    const std::u8string u8(static_html_path_.begin(), static_html_path_.end());
    std::ifstream ifs(std::filesystem::path(u8), std::ios::binary);
    if (!ifs) {
      send_http_response(sock, 404, "Not Found", "text/plain", "Static HTML file not found\n");
      close_socket(sock);
      return;
    }
    const std::string html((std::istreambuf_iterator<char>(ifs)),
                           std::istreambuf_iterator<char>());
    send_http_response(sock, 200, "OK", "text/html; charset=utf-8", html);
    close_socket(sock);
    return;
  }

  if (path != "/ws") {
    send_http_response(sock, 404, "Not Found", "text/plain", "Not Found\n");
    close_socket(sock);
    return;
  }

  // Validate session token before WebSocket upgrade.
  const std::string provided_token = extract_query_param(query, "token");
  if (token_.empty() || !constant_time_equals(provided_token, token_)) {
    send_http_response(sock, 401, "Unauthorized", "text/plain", "Invalid or missing token\n");
    close_socket(sock);
    return;
  }

  const auto it_upgrade = headers.find("upgrade");
  const auto it_key = headers.find("sec-websocket-key");
  if (it_upgrade == headers.end() || to_lower_ascii(it_upgrade->second) != "websocket" ||
      it_key == headers.end() || it_key->second.empty()) {
    send_http_response(sock, 400, "Bad Request", "text/plain", "Expected WebSocket upgrade\n");
    close_socket(sock);
    return;
  }

  const std::string accept_val = compute_ws_accept(it_key->second);
  std::ostringstream resp;
  resp << "HTTP/1.1 101 Switching Protocols\r\n"
       << "Upgrade: websocket\r\n"
       << "Connection: Upgrade\r\n"
       << "Sec-WebSocket-Accept: " << accept_val << "\r\n\r\n";
  if (!send_all_str(sock, resp.str())) {
    close_socket(sock);
    return;
  }

  auto client = std::make_shared<ClientConn>();
  client->id = next_client_id_.fetch_add(1, std::memory_order_relaxed);
  client->sock = sock;

  {
    std::lock_guard<std::mutex> lock(clients_mutex_);
    clients_[client->id] = client;
  }

  if (callbacks_.on_connect) {
    callbacks_.on_connect(client->id);
  }

  run_ws_client(client);

  remove_client(client->id);
  close_socket(sock);

  if (callbacks_.on_disconnect) {
    callbacks_.on_disconnect(client->id);
  }
}

void WsServer::remove_client(ClientId id) {
  std::lock_guard<std::mutex> lock(clients_mutex_);
  clients_.erase(id);
}

void WsServer::run_ws_client(const std::shared_ptr<ClientConn>& client) {
  std::string fragmented_text;
  bool in_fragmented_text = false;

  while (running_.load(std::memory_order_acquire) &&
         client->alive.load(std::memory_order_relaxed)) {
    std::uint8_t hdr[2]{};
    const RecvStatus st = recv_exact(client->sock, hdr, 2, running_);
    if (st == RecvStatus::timeout) {
      continue;
    }
    if (st == RecvStatus::closed_or_error) {
      break;
    }

    const bool fin = (hdr[0] & 0x80U) != 0;
    const std::uint8_t opcode = hdr[0] & 0x0FU;
    const bool masked = (hdr[1] & 0x80U) != 0;
    std::uint64_t payload_len = hdr[1] & 0x7FU;

    if (payload_len == 126U) {
      std::uint8_t ext[2]{};
      if (recv_exact(client->sock, ext, 2, running_) != RecvStatus::ok) {
        break;
      }
      payload_len = (static_cast<std::uint64_t>(ext[0]) << 8U) | ext[1];
    } else if (payload_len == 127U) {
      std::uint8_t ext[8]{};
      if (recv_exact(client->sock, ext, 8, running_) != RecvStatus::ok) {
        break;
      }
      payload_len = 0;
      for (int i = 0; i < 8; ++i) {
        payload_len = (payload_len << 8U) | ext[i];
      }
    }

    // Cap client->server control frame at 4 MiB.
    if (payload_len > (4ULL << 20)) {
      break;
    }

    std::uint8_t mask_key[4]{};
    if (masked) {
      if (recv_exact(client->sock, mask_key, 4, running_) != RecvStatus::ok) {
        break;
      }
    }

    std::vector<std::uint8_t> payload(static_cast<std::size_t>(payload_len));
    if (payload_len > 0) {
      if (recv_exact(client->sock, payload.data(), payload.size(), running_) != RecvStatus::ok) {
        break;
      }
      if (masked) {
        for (std::size_t i = 0; i < payload.size(); ++i) {
          payload[i] ^= mask_key[i & 3U];
        }
      }
    }

    if (opcode == 0x8U) {
      // Close frame: echo close and disconnect.
      static_cast<void>(send_ws_frame(client, 0x8U, payload.data(),
                                      std::min<std::size_t>(payload.size(), 125U)));
      break;
    }
    if (opcode == 0x9U) {
      // Ping -> Pong.
      static_cast<void>(send_ws_frame(client, 0xAU, payload.data(),
                                      std::min<std::size_t>(payload.size(), 125U)));
      continue;
    }
    if (opcode == 0xAU) {
      // Pong -> ignore.
      continue;
    }

    if (opcode == 0x1U) {
      // Text frame.
      if (fin) {
        if (callbacks_.on_text) {
          std::string msg(reinterpret_cast<const char*>(payload.data()), payload.size());
          callbacks_.on_text(client->id, msg);
        }
      } else {
        fragmented_text.assign(reinterpret_cast<const char*>(payload.data()), payload.size());
        in_fragmented_text = true;
      }
    } else if (opcode == 0x0U && in_fragmented_text) {
      fragmented_text.append(reinterpret_cast<const char*>(payload.data()), payload.size());
      if (fin) {
        in_fragmented_text = false;
        if (callbacks_.on_text) {
          callbacks_.on_text(client->id, fragmented_text);
        }
        fragmented_text.clear();
      }
    }
  }

  client->alive.store(false, std::memory_order_relaxed);
}

bool WsServer::send_ws_frame(const std::shared_ptr<ClientConn>& client, std::uint8_t opcode,
                             const std::uint8_t* payload, std::size_t size) {
  if (!client || !client->alive.load(std::memory_order_relaxed)) {
    return false;
  }
  std::uint8_t header[10]{};
  std::size_t header_len = 0;
  header[0] = static_cast<std::uint8_t>(0x80U | (opcode & 0x0FU));
  if (size < 126U) {
    header[1] = static_cast<std::uint8_t>(size);
    header_len = 2;
  } else if (size <= 0xFFFFU) {
    header[1] = 126U;
    header[2] = static_cast<std::uint8_t>((size >> 8U) & 0xFFU);
    header[3] = static_cast<std::uint8_t>(size & 0xFFU);
    header_len = 4;
  } else {
    header[1] = 127U;
    const std::uint64_t len64 = static_cast<std::uint64_t>(size);
    for (int i = 0; i < 8; ++i) {
      header[2 + i] = static_cast<std::uint8_t>((len64 >> ((7 - i) * 8)) & 0xFFU);
    }
    header_len = 10;
  }

  std::lock_guard<std::mutex> lock(client->send_mutex);
  if (!client->alive.load(std::memory_order_relaxed)) {
    return false;
  }
  if (!send_all(client->sock, header, header_len)) {
    client->alive.store(false, std::memory_order_relaxed);
    return false;
  }
  if (size > 0 && payload != nullptr) {
    if (!send_all(client->sock, payload, size)) {
      client->alive.store(false, std::memory_order_relaxed);
      return false;
    }
  }
  return true;
}

void WsServer::send_text(ClientId client_id, const std::string& text) {
  std::shared_ptr<ClientConn> client;
  {
    std::lock_guard<std::mutex> lock(clients_mutex_);
    auto it = clients_.find(client_id);
    if (it != clients_.end()) {
      client = it->second;
    }
  }
  if (client) {
    static_cast<void>(send_ws_frame(
        client, 0x1U, reinterpret_cast<const std::uint8_t*>(text.data()), text.size()));
  }
}

void WsServer::send_binary(ClientId client_id, const std::uint8_t* data, std::size_t size) {
  std::shared_ptr<ClientConn> client;
  {
    std::lock_guard<std::mutex> lock(clients_mutex_);
    auto it = clients_.find(client_id);
    if (it != clients_.end()) {
      client = it->second;
    }
  }
  if (client) {
    static_cast<void>(send_ws_frame(client, 0x2U, data, size));
  }
}

void WsServer::broadcast_text(const std::string& text) {
  std::vector<std::shared_ptr<ClientConn>> snapshot;
  {
    std::lock_guard<std::mutex> lock(clients_mutex_);
    snapshot.reserve(clients_.size());
    for (const auto& [id, conn] : clients_) {
      snapshot.push_back(conn);
    }
  }
  const auto* bytes = reinterpret_cast<const std::uint8_t*>(text.data());
  for (const auto& conn : snapshot) {
    static_cast<void>(send_ws_frame(conn, 0x1U, bytes, text.size()));
  }
}

void WsServer::broadcast_binary(const std::uint8_t* data, std::size_t size) {
  std::vector<std::shared_ptr<ClientConn>> snapshot;
  {
    std::lock_guard<std::mutex> lock(clients_mutex_);
    snapshot.reserve(clients_.size());
    for (const auto& [id, conn] : clients_) {
      snapshot.push_back(conn);
    }
  }
  for (const auto& conn : snapshot) {
    static_cast<void>(send_ws_frame(conn, 0x2U, data, size));
  }
}

}  // namespace yacut::preview_server
