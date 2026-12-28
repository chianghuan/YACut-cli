// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string_view>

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
#include <cerrno>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

namespace yacut::preview_server {

#if defined(_WIN32)
using NativeSocket = SOCKET;
constexpr NativeSocket kInvalidSocket = INVALID_SOCKET;
#else
using NativeSocket = int;
constexpr NativeSocket kInvalidSocket = -1;
#endif

enum class RecvStatus : std::uint8_t {
  ok,
  timeout,
  closed_or_error,
};

// Thread-safe one-time Winsock2 initialization (no-op on POSIX).
void ensure_sockets_initialized() noexcept;

inline std::intptr_t to_fd(NativeSocket s) noexcept {
  return s == kInvalidSocket ? static_cast<std::intptr_t>(-1) : static_cast<std::intptr_t>(s);
}

inline NativeSocket from_fd(std::intptr_t fd) noexcept {
  return fd < 0 ? kInvalidSocket : static_cast<NativeSocket>(fd);
}

void close_socket(NativeSocket s) noexcept;
void shutdown_socket(NativeSocket s) noexcept;
int last_socket_error() noexcept;
bool set_socket_timeouts(NativeSocket s, int recv_ms, int send_ms) noexcept;

bool send_all(NativeSocket s, const std::uint8_t* data, std::size_t size);
bool send_all_str(NativeSocket s, std::string_view text);

RecvStatus recv_exact(NativeSocket s, std::uint8_t* dst, std::size_t size,
                      const std::atomic<bool>& running);

// Receives up to `capacity` bytes into `dst`. Sets `bytes_read` on RecvStatus::ok.
RecvStatus recv_some(NativeSocket s, char* dst, std::size_t capacity, std::size_t& bytes_read);

}  // namespace yacut::preview_server
