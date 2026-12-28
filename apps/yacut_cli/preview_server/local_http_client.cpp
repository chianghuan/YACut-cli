// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "preview_server/local_http_client.hpp"

#include <array>
#include <sstream>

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
#include <netinet/in.h>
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
#else
using NativeSocket = int;
constexpr NativeSocket kInvalidSocket = -1;

inline void close_socket(NativeSocket s) noexcept {
  if (s != kInvalidSocket) {
    ::close(s);
  }
}
#endif

}  // namespace

HttpClientResult local_http_request(std::uint16_t port, std::string_view method,
                                    std::string_view target, std::string_view body,
                                    int timeout_ms) {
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
  const std::string_view status_line = (first_crlf == std::string_view::npos)
                                           ? std::string_view(raw)
                                           : std::string_view(raw.data(), first_crlf);
  if (const std::size_t sp1 = status_line.find(' '); sp1 != std::string_view::npos) {
    try {
      res.status_code = std::stoi(std::string(status_line.substr(sp1 + 1, 3)));
    } catch (...) {
      res.status_code = 0;
    }
  }
  res.body = raw.substr(hdr_end + 4U);
  return res;
}

bool is_local_server_alive(std::uint16_t port) {
  const auto r = local_http_request(port, "GET", "/health", {}, 600);
  return r.connected && r.status_code == 200;
}

}  // namespace yacut::preview_server
