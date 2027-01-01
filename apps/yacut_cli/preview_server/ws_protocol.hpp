// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "preview_server/socket_utils.hpp"

namespace yacut::preview_server {

struct ParsedHttpRequest {
  std::string raw_head;
  std::string_view method;
  std::string_view path;
  std::string_view query;
  std::unordered_map<std::string, std::string> headers;
};

struct WsFrame {
  bool fin = false;
  std::uint8_t opcode = 0;
  std::vector<std::uint8_t> payload;
};

// RFC 3174 SHA-1 & Base64 / WebSocket handshake helpers.
std::array<std::uint8_t, 20> sha1_digest(std::string_view input);
std::string base64_encode(const std::uint8_t* data, std::size_t len);
bool base64_decode(std::string_view input, std::vector<std::uint8_t>& out);
std::string compute_ws_accept(std::string_view key);

// ASCII / URL / token helpers.
std::string to_lower_ascii(std::string_view sv);
std::string_view trim_ascii(std::string_view sv);
std::string url_decode(std::string_view sv);
std::string extract_query_param(std::string_view query, std::string_view key);
bool constant_time_equals(std::string_view a, std::string_view b) noexcept;

// HTTP request/response helpers.
bool parse_http_request_head(std::string_view header_block, ParsedHttpRequest& out);
bool read_http_request(NativeSocket sock, const std::atomic<bool>& running,
                       ParsedHttpRequest& req_out, std::string& body_out);
void send_http_response(NativeSocket s, int status_code, std::string_view reason,
                        std::string_view content_type, std::string_view body);
bool send_ws_handshake_response(NativeSocket s, std::string_view ws_key);

// RFC 6455 WebSocket frame helpers.
std::size_t encode_ws_frame_header(std::uint8_t opcode, std::size_t payload_size,
                                   std::array<std::uint8_t, 10>& out) noexcept;
RecvStatus read_ws_frame(NativeSocket s, const std::atomic<bool>& running, WsFrame& out,
                         std::size_t max_payload_bytes = (16U << 20));

}  // namespace yacut::preview_server
