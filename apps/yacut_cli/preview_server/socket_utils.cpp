// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "preview_server/socket_utils.hpp"

#include <algorithm>

namespace yacut::preview_server {

namespace {

#if defined(_WIN32)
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
#endif

bool is_timeout_or_intr(int err) noexcept {
#if defined(_WIN32)
  return err == WSAETIMEDOUT || err == WSAEINTR;
#else
  return err == EAGAIN || err == EWOULDBLOCK || err == EINTR;
#endif
}

}  // namespace

void ensure_sockets_initialized() noexcept {
#if defined(_WIN32)
  static WinsockGuard winsock_init;
  (void)winsock_init;
#endif
}

void close_socket(NativeSocket s) noexcept {
  if (s != kInvalidSocket) {
#if defined(_WIN32)
    ::closesocket(s);
#else
    ::close(s);
#endif
  }
}

void shutdown_socket(NativeSocket s) noexcept {
  if (s != kInvalidSocket) {
#if defined(_WIN32)
    ::shutdown(s, SD_BOTH);
#else
    ::shutdown(s, SHUT_RDWR);
#endif
  }
}

int last_socket_error() noexcept {
#if defined(_WIN32)
  return ::WSAGetLastError();
#else
  return errno;
#endif
}

bool set_socket_timeouts(NativeSocket s, int recv_ms, int send_ms) noexcept {
#if defined(_WIN32)
  const DWORD r = static_cast<DWORD>(recv_ms);
  const DWORD w = static_cast<DWORD>(send_ms);
  const bool ok_r =
      ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&r), sizeof(r)) == 0;
  const bool ok_w =
      ::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&w), sizeof(w)) == 0;
  return ok_r && ok_w;
#else
  timeval r{};
  r.tv_sec = recv_ms / 1000;
  r.tv_usec = static_cast<decltype(r.tv_usec)>(recv_ms % 1000) * 1000;
  timeval w{};
  w.tv_sec = send_ms / 1000;
  w.tv_usec = static_cast<decltype(w.tv_usec)>(send_ms % 1000) * 1000;
  const bool ok_r = ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &r, sizeof(r)) == 0;
  const bool ok_w = ::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &w, sizeof(w)) == 0;
  return ok_r && ok_w;
#endif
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

RecvStatus recv_some(NativeSocket s, char* dst, std::size_t capacity, std::size_t& bytes_read) {
  bytes_read = 0;
#if defined(_WIN32)
  const int n = ::recv(s, dst, static_cast<int>(std::min<std::size_t>(capacity, 1U << 20)), 0);
#else
  const ssize_t n = ::recv(s, dst, std::min<std::size_t>(capacity, 1U << 20), 0);
#endif
  if (n < 0) {
    if (is_timeout_or_intr(last_socket_error())) {
      return RecvStatus::timeout;
    }
    return RecvStatus::closed_or_error;
  }
  if (n == 0) {
    return RecvStatus::closed_or_error;
  }
  bytes_read = static_cast<std::size_t>(n);
  return RecvStatus::ok;
}

RecvStatus recv_exact(NativeSocket s, std::uint8_t* dst, std::size_t size,
                      const std::atomic<bool>& running) {
  std::size_t got = 0;
  while (got < size) {
    if (!running.load(std::memory_order_relaxed)) {
      return RecvStatus::closed_or_error;
    }
    std::size_t chunk = 0;
    const RecvStatus st =
        recv_some(s, reinterpret_cast<char*>(dst + got), size - got, chunk);
    if (st == RecvStatus::timeout) {
      if (got == 0) {
        return RecvStatus::timeout;
      }
      continue;
    }
    if (st != RecvStatus::ok) {
      return RecvStatus::closed_or_error;
    }
    got += chunk;
  }
  return RecvStatus::ok;
}

}  // namespace yacut::preview_server
