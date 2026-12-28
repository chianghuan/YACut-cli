// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "preview_server/ws_server.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string_view>
#include <utility>

#include "preview_server/socket_utils.hpp"
#include "preview_server/ws_protocol.hpp"

namespace yacut::preview_server {

struct WsServer::ClientConn {
  ClientId id = 0;
  NativeSocket sock = kInvalidSocket;
  std::mutex send_mutex;
  std::atomic<bool> alive{true};
};

WsServer::WsServer() { ensure_sockets_initialized(); }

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
  static_cast<void>(::setsockopt(s, SOL_SOCKET, SO_REUSEADDR,
                                 reinterpret_cast<const char*>(&reuse), sizeof(reuse)));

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

  ParsedHttpRequest req;
  std::string body;
  if (!read_http_request(sock, running_, req, body)) {
    close_socket(sock);
    return;
  }

  if (req.path == "/health") {
    send_http_response(sock, 200, "OK", "application/json", R"({"ok":true})");
    close_socket(sock);
    return;
  }

  if (req.path.rfind("/api/", 0) == 0) {
    std::string req_token = extract_query_param(req.query, "token");
    if (req_token.empty()) {
      if (const auto it = req.headers.find("x-yacut-token"); it != req.headers.end()) {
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
      const HttpResponse resp = callbacks_.on_http(req.method, req.path, req.query, body);
      send_http_response(sock, resp.status_code, resp.reason, resp.content_type, resp.body);
    } else {
      send_http_response(sock, 404, "Not Found", "application/json",
                         R"({"ok":false,"error":"API handler not configured"})");
    }
    close_socket(sock);
    return;
  }

  if (req.method != "GET") {
    send_http_response(sock, 405, "Method Not Allowed", "text/plain", "Only GET is supported\n");
    close_socket(sock);
    return;
  }

  if (req.path == "/" || req.path == "/index.html") {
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

  if (req.path != "/ws") {
    send_http_response(sock, 404, "Not Found", "text/plain", "Not Found\n");
    close_socket(sock);
    return;
  }

  // Validate session token before WebSocket upgrade.
  const std::string provided_token = extract_query_param(req.query, "token");
  if (token_.empty() || !constant_time_equals(provided_token, token_)) {
    send_http_response(sock, 401, "Unauthorized", "text/plain", "Invalid or missing token\n");
    close_socket(sock);
    return;
  }

  const auto it_upgrade = req.headers.find("upgrade");
  const auto it_key = req.headers.find("sec-websocket-key");
  if (it_upgrade == req.headers.end() || to_lower_ascii(it_upgrade->second) != "websocket" ||
      it_key == req.headers.end() || it_key->second.empty()) {
    send_http_response(sock, 400, "Bad Request", "text/plain", "Expected WebSocket upgrade\n");
    close_socket(sock);
    return;
  }

  if (!send_ws_handshake_response(sock, it_key->second)) {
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
  WsFrame frame;

  while (running_.load(std::memory_order_acquire) &&
         client->alive.load(std::memory_order_relaxed)) {
    const RecvStatus st = read_ws_frame(client->sock, running_, frame);
    if (st == RecvStatus::timeout) {
      continue;
    }
    if (st != RecvStatus::ok) {
      break;
    }

    if (frame.opcode == 0x8U) {
      static_cast<void>(send_ws_frame(client, 0x8U, frame.payload.data(),
                                      std::min<std::size_t>(frame.payload.size(), 125U)));
      break;
    }
    if (frame.opcode == 0x9U) {
      static_cast<void>(send_ws_frame(client, 0xAU, frame.payload.data(),
                                      std::min<std::size_t>(frame.payload.size(), 125U)));
      continue;
    }
    if (frame.opcode == 0xAU) {
      continue;
    }

    if (frame.opcode == 0x1U) {
      if (frame.fin) {
        if (callbacks_.on_text) {
          std::string msg(reinterpret_cast<const char*>(frame.payload.data()),
                          frame.payload.size());
          callbacks_.on_text(client->id, msg);
        }
      } else {
        fragmented_text.assign(reinterpret_cast<const char*>(frame.payload.data()),
                               frame.payload.size());
        in_fragmented_text = true;
      }
    } else if (frame.opcode == 0x0U && in_fragmented_text) {
      fragmented_text.append(reinterpret_cast<const char*>(frame.payload.data()),
                             frame.payload.size());
      if (frame.fin) {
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
  std::array<std::uint8_t, 10> header{};
  const std::size_t header_len = encode_ws_frame_header(opcode, size, header);

  std::lock_guard<std::mutex> lock(client->send_mutex);
  if (!client->alive.load(std::memory_order_relaxed)) {
    return false;
  }
  if (!send_all(client->sock, header.data(), header_len)) {
    client->alive.store(false, std::memory_order_relaxed);
    return false;
  }
  if (size > 0 && payload != nullptr && !send_all(client->sock, payload, size)) {
    client->alive.store(false, std::memory_order_relaxed);
    return false;
  }
  return true;
}

void WsServer::send_text(ClientId client_id, const std::string& text) {
  std::shared_ptr<ClientConn> client;
  {
    std::lock_guard<std::mutex> lock(clients_mutex_);
    if (const auto it = clients_.find(client_id); it != clients_.end()) {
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
    if (const auto it = clients_.find(client_id); it != clients_.end()) {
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
