// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace yacut::preview_server {

using ClientId = std::uint64_t;

struct HttpResponse {
  int status_code = 200;
  std::string reason = "OK";
  std::string content_type = "application/json";
  std::string body;
};

struct WsServerCallbacks {
  std::function<void(ClientId)> on_connect;
  std::function<void(ClientId)> on_disconnect;
  std::function<void(ClientId, const std::string&)> on_text;
  std::function<HttpResponse(std::string_view method, std::string_view path,
                             std::string_view query, std::string_view body)>
      on_http;
};

// Minimal loopback-only (127.0.0.1) HTTP + RFC 6455 WebSocket server.
// Zero third-party networking libraries: uses Winsock2 on Windows and POSIX sockets on Unix.
class WsServer {
 public:
  WsServer();
  ~WsServer();

  WsServer(const WsServer&) = delete;
  WsServer& operator=(const WsServer&) = delete;

  // Bind and start accepting connections on 127.0.0.1:<port> (port=0 picks an ephemeral port).
  // `token` is required as `/ws?token=<token>` on WebSocket upgrade requests.
  // `static_html_path` (optional) is served at `GET /`.
  bool start(std::uint16_t port, std::string token, std::string static_html_path,
             WsServerCallbacks callbacks);

  void stop();

  std::uint16_t bound_port() const noexcept { return bound_port_.load(std::memory_order_relaxed); }
  std::size_t client_count() const;

  void send_text(ClientId client_id, const std::string& text);
  void send_binary(ClientId client_id, const std::uint8_t* data, std::size_t size);
  void broadcast_text(const std::string& text);
  void broadcast_binary(const std::uint8_t* data, std::size_t size);

 private:
  struct ClientConn;

  void accept_loop();
  void handle_connection(std::intptr_t sock_fd);
  void run_ws_client(const std::shared_ptr<ClientConn>& client);
  bool send_ws_frame(const std::shared_ptr<ClientConn>& client, std::uint8_t opcode,
                     const std::uint8_t* payload, std::size_t size);
  void remove_client(ClientId id);

  std::string token_;
  std::string static_html_path_;
  WsServerCallbacks callbacks_;

  std::atomic<bool> running_{false};
  std::atomic<std::uint16_t> bound_port_{0};
  std::atomic<std::intptr_t> listen_fd_{-1};
  std::atomic<ClientId> next_client_id_{1};

  std::thread accept_thread_;

  mutable std::mutex clients_mutex_;
  std::unordered_map<ClientId, std::shared_ptr<ClientConn>> clients_;
  std::vector<std::thread> finished_threads_;

  mutable std::mutex conn_threads_mutex_;
  std::vector<std::thread> worker_threads_;
};

}  // namespace yacut::preview_server
