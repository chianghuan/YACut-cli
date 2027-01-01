// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "preview_server/ws_protocol.hpp"

#include <algorithm>
#include <cctype>
#include <sstream>

namespace yacut::preview_server {

namespace {

inline std::uint32_t rotl32(std::uint32_t v, unsigned bits) noexcept {
  return (v << bits) | (v >> (32U - bits));
}

}  // namespace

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
  for (std::size_t i = 0; i < 5U; ++i) {
    out[i * 4U + 0U] = static_cast<std::uint8_t>((hs[i] >> 24U) & 0xFFU);
    out[i * 4U + 1U] = static_cast<std::uint8_t>((hs[i] >> 16U) & 0xFFU);
    out[i * 4U + 2U] = static_cast<std::uint8_t>((hs[i] >> 8U) & 0xFFU);
    out[i * 4U + 3U] = static_cast<std::uint8_t>(hs[i] & 0xFFU);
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

bool base64_decode(std::string_view input, std::vector<std::uint8_t>& out) {
  out.clear();
  auto decode_char = [](unsigned char c) noexcept -> int {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return 26 + (c - 'a');
    if (c >= '0' && c <= '9') return 52 + (c - '0');
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
  };

  out.reserve((input.size() * 3U) / 4U);
  std::uint32_t accum = 0;
  int bits = 0;
  bool seen_padding = false;
  for (const char ch : input) {
    const auto uc = static_cast<unsigned char>(ch);
    if (uc == ' ' || uc == '\t' || uc == '\r' || uc == '\n') {
      continue;
    }
    if (uc == '=') {
      seen_padding = true;
      continue;
    }
    if (seen_padding) {
      return false;
    }
    const int val = decode_char(uc);
    if (val < 0) {
      return false;
    }
    accum = (accum << 6U) | static_cast<std::uint32_t>(val);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out.push_back(static_cast<std::uint8_t>((accum >> bits) & 0xFFU));
    }
  }
  return !out.empty() || input.empty();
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
    if (eq != std::string_view::npos && pair.substr(0, eq) == key) {
      return url_decode(pair.substr(eq + 1));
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

bool parse_http_request_head(std::string_view header_block, ParsedHttpRequest& out) {
  const std::size_t first_crlf = header_block.find("\r\n");
  const std::string_view req_line = (first_crlf == std::string_view::npos)
                                        ? header_block
                                        : header_block.substr(0, first_crlf);

  const std::size_t sp1 = req_line.find(' ');
  const std::size_t sp2 =
      (sp1 == std::string_view::npos) ? std::string_view::npos : req_line.find(' ', sp1 + 1);
  if (sp1 == std::string_view::npos || sp2 == std::string_view::npos) {
    return false;
  }

  out.method = req_line.substr(0, sp1);
  const std::string_view target = req_line.substr(sp1 + 1, sp2 - sp1 - 1);
  out.path = target;
  out.query = {};
  if (const std::size_t qpos = target.find('?'); qpos != std::string_view::npos) {
    out.path = target.substr(0, qpos);
    out.query = target.substr(qpos + 1);
  }

  out.headers.clear();
  if (first_crlf != std::string_view::npos) {
    std::size_t pos = first_crlf + 2;
    while (pos < header_block.size()) {
      const std::size_t next = header_block.find("\r\n", pos);
      const std::string_view line = (next == std::string_view::npos)
                                        ? header_block.substr(pos)
                                        : header_block.substr(pos, next - pos);
      const std::size_t colon = line.find(':');
      if (colon != std::string_view::npos) {
        out.headers[to_lower_ascii(trim_ascii(line.substr(0, colon)))] =
            std::string(trim_ascii(line.substr(colon + 1)));
      }
      if (next == std::string_view::npos) {
        break;
      }
      pos = next + 2;
    }
  }
  return true;
}

void send_http_response(NativeSocket s, int status_code, std::string_view reason,
                        std::string_view content_type, std::string_view body) {
  std::ostringstream oss;
  const bool is_image = (content_type.rfind("image/", 0) == 0);
  oss << "HTTP/1.1 " << status_code << " " << reason << "\r\n"
      << "Content-Type: " << content_type << "\r\n"
      << "Content-Length: " << body.size() << "\r\n"
      << "Access-Control-Allow-Origin: *\r\n"
      << "Cache-Control: " << (is_image ? "public, max-age=86400, immutable" : "no-store") << "\r\n"
      << "Connection: close\r\n\r\n";
  const std::string header = oss.str();
  if (send_all_str(s, header) && !body.empty()) {
    static_cast<void>(send_all_str(s, body));
  }
}

bool read_http_request(NativeSocket sock, const std::atomic<bool>& running,
                       ParsedHttpRequest& req_out, std::string& body_out) {
  std::string raw;
  raw.reserve(1024);
  std::array<char, 1024> buf{};
  std::size_t header_end = std::string::npos;
  while (running.load(std::memory_order_acquire) && raw.size() < 16384U) {
    std::size_t got = 0;
    const RecvStatus st = recv_some(sock, buf.data(), buf.size(), got);
    if (st == RecvStatus::timeout) {
      continue;
    }
    if (st != RecvStatus::ok) {
      return false;
    }
    raw.append(buf.data(), got);
    header_end = raw.find("\r\n\r\n");
    if (header_end != std::string::npos) {
      break;
    }
  }
  if (header_end == std::string::npos) {
    send_http_response(sock, 400, "Bad Request", "text/plain", "Malformed HTTP request\n");
    return false;
  }

  req_out.raw_head = raw.substr(0, header_end);
  if (!parse_http_request_head(req_out.raw_head, req_out)) {
    send_http_response(sock, 400, "Bad Request", "text/plain", "Invalid request line\n");
    return false;
  }
  if (req_out.method != "GET" && req_out.method != "POST") {
    send_http_response(sock, 405, "Method Not Allowed", "text/plain",
                       "Only GET and POST are supported\n");
    return false;
  }

  body_out.clear();
  if (req_out.method == "POST") {
    std::size_t content_length = 0;
    if (const auto it = req_out.headers.find("content-length"); it != req_out.headers.end()) {
      try {
        content_length = static_cast<std::size_t>(std::stoull(it->second));
      } catch (...) {
        send_http_response(sock, 400, "Bad Request", "application/json",
                           R"({"ok":false,"error":"Invalid Content-Length"})");
        return false;
      }
    }
    constexpr std::size_t kMaxBodyBytes = std::size_t{4} * 1024U * 1024U;
    if (content_length > kMaxBodyBytes) {
      send_http_response(sock, 413, "Payload Too Large", "application/json",
                         R"({"ok":false,"error":"Request body too large"})");
      return false;
    }
    const std::size_t body_start = header_end + 4U;
    if (raw.size() > body_start) {
      body_out.assign(raw.data() + body_start,
                      std::min(content_length, raw.size() - body_start));
    }
    if (body_out.size() < content_length) {
      const std::size_t prev_size = body_out.size();
      body_out.resize(content_length);
      if (recv_exact(sock, reinterpret_cast<std::uint8_t*>(body_out.data() + prev_size),
                     content_length - prev_size, running) != RecvStatus::ok) {
        send_http_response(sock, 400, "Bad Request", "application/json",
                           R"({"ok":false,"error":"Incomplete request body"})");
        return false;
      }
    }
  }
  return true;
}

bool send_ws_handshake_response(NativeSocket s, std::string_view ws_key) {
  std::ostringstream resp;
  resp << "HTTP/1.1 101 Switching Protocols\r\n"
       << "Upgrade: websocket\r\n"
       << "Connection: Upgrade\r\n"
       << "Sec-WebSocket-Accept: " << compute_ws_accept(ws_key) << "\r\n\r\n";
  return send_all_str(s, resp.str());
}

std::size_t encode_ws_frame_header(std::uint8_t opcode, std::size_t payload_size,
                                   std::array<std::uint8_t, 10>& out) noexcept {
  out[0] = static_cast<std::uint8_t>(0x80U | (opcode & 0x0FU));
  if (payload_size < 126U) {
    out[1] = static_cast<std::uint8_t>(payload_size);
    return 2U;
  }
  if (payload_size <= 0xFFFFU) {
    out[1] = 126U;
    out[2] = static_cast<std::uint8_t>((payload_size >> 8U) & 0xFFU);
    out[3] = static_cast<std::uint8_t>(payload_size & 0xFFU);
    return 4U;
  }
  out[1] = 127U;
  const auto len64 = static_cast<std::uint64_t>(payload_size);
  for (std::size_t i = 0; i < 8U; ++i) {
    out[2U + i] = static_cast<std::uint8_t>((len64 >> ((7U - i) * 8U)) & 0xFFU);
  }
  return 10U;
}

RecvStatus read_ws_frame(NativeSocket s, const std::atomic<bool>& running, WsFrame& out,
                         std::size_t max_payload_bytes) {
  std::uint8_t hdr[2]{};
  const RecvStatus st = recv_exact(s, hdr, 2, running);
  if (st != RecvStatus::ok) {
    return st;
  }

  out.fin = (hdr[0] & 0x80U) != 0;
  out.opcode = hdr[0] & 0x0FU;
  const bool masked = (hdr[1] & 0x80U) != 0;
  std::uint64_t payload_len = hdr[1] & 0x7FU;

  if (payload_len == 126U) {
    std::uint8_t ext[2]{};
    if (recv_exact(s, ext, 2, running) != RecvStatus::ok) {
      return RecvStatus::closed_or_error;
    }
    payload_len = (static_cast<std::uint64_t>(ext[0]) << 8U) | ext[1];
  } else if (payload_len == 127U) {
    std::uint8_t ext[8]{};
    if (recv_exact(s, ext, 8, running) != RecvStatus::ok) {
      return RecvStatus::closed_or_error;
    }
    payload_len = 0;
    for (int i = 0; i < 8; ++i) {
      payload_len = (payload_len << 8U) | ext[i];
    }
  }

  if (payload_len > static_cast<std::uint64_t>(max_payload_bytes)) {
    return RecvStatus::closed_or_error;
  }

  std::uint8_t mask_key[4]{};
  if (masked && recv_exact(s, mask_key, 4, running) != RecvStatus::ok) {
    return RecvStatus::closed_or_error;
  }

  out.payload.resize(static_cast<std::size_t>(payload_len));
  if (payload_len > 0) {
    if (recv_exact(s, out.payload.data(), out.payload.size(), running) != RecvStatus::ok) {
      return RecvStatus::closed_or_error;
    }
    if (masked) {
      for (std::size_t i = 0; i < out.payload.size(); ++i) {
        out.payload[i] ^= mask_key[i & 3U];
      }
    }
  }
  return RecvStatus::ok;
}

}  // namespace yacut::preview_server
