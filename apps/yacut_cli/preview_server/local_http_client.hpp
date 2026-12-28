// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace yacut::preview_server {

struct HttpClientResult {
  bool connected = false;
  int status_code = 0;
  std::string body;
};

// Minimal loopback-only (127.0.0.1) synchronous HTTP/1.1 client.
HttpClientResult local_http_request(std::uint16_t port, std::string_view method,
                                    std::string_view target, std::string_view body = {},
                                    int timeout_ms = 5000);

bool is_local_server_alive(std::uint16_t port);

}  // namespace yacut::preview_server
