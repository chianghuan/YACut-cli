// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "preview_server/local_http_client.hpp"

#include <array>
#include <sstream>

#include "preview_server/socket_utils.hpp"

namespace yacut::preview_server {

HttpClientResult local_http_request(std::uint16_t port, std::string_view method,
                                    std::string_view target, std::string_view body,
                                    int timeout_ms) {
  ensure_sockets_initialized();
  HttpClientResult res;
  NativeSocket s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s == kInvalidSocket) {
    return res;
  }

  static_cast<void>(set_socket_timeouts(s, timeout_ms, timeout_ms));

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

  if (!send_all_str(s, req.str())) {
    close_socket(s);
    return res;
  }

  std::string raw;
  std::array<char, 4096> buf{};
  while (true) {
    std::size_t got = 0;
    if (recv_some(s, buf.data(), buf.size(), got) != RecvStatus::ok) {
      break;
    }
    raw.append(buf.data(), got);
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
