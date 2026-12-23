/*
 * Copyright 2018- The Pixie Authors.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "src/stirling/source_connectors/socket_tracer/protocols/http/utils.h"

#include <openssl/sha.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <utility>

#include <absl/strings/escaping.h>
#include <absl/strings/substitute.h>

namespace px {
namespace stirling {
namespace protocols {
namespace http {

bool MatchesHTTPHeaders(const HeadersMap& http_headers, const HTTPHeaderFilter& filter) {
  if (!filter.inclusions.empty()) {
    bool included = false;
    for (auto [http_header, substr] : filter.inclusions) {
      auto http_header_iter = http_headers.find(std::string(http_header));
      if (http_header_iter != http_headers.end() &&
          absl::StrContains(http_header_iter->second, substr)) {
        included = true;
        break;
      }
    }
    if (!included) {
      return false;
    }
  }
  // For symmetry with the above if block and safety in case of copy-paste, we put exclusions search
  // also inside a if statement, which is not needed for correctness.
  if (!filter.exclusions.empty()) {
    bool excluded = false;
    for (auto [http_header, substr] : filter.exclusions) {
      auto http_header_iter = http_headers.find(std::string(http_header));
      if (http_header_iter != http_headers.end() &&
          absl::StrContains(http_header_iter->second, substr)) {
        excluded = true;
        break;
      }
    }
    if (excluded) {
      return false;
    }
  }
  return true;
}

HTTPHeaderFilter ParseHTTPHeaderFilters(std::string_view filters) {
  HTTPHeaderFilter result;
  for (std::string_view header_filter : absl::StrSplit(filters, ",", absl::SkipEmpty())) {
    std::pair<std::string_view, std::string_view> header_substr =
        absl::StrSplit(header_filter, absl::MaxSplits(":", 1));
    if (absl::StartsWith(header_substr.first, "-")) {
      header_substr.first.remove_prefix(1);
      result.exclusions.emplace(header_substr);
    } else {
      result.inclusions.emplace(header_substr);
    }
  }
  return result;
}

// Lookup table for fast conversion of hex character to decimal value
static constexpr unsigned char hextable[] = {
    0, 1,  2,  3,  4,  5,  6,  7, 8, 9, 0, 0, 0, 0, 0, 0, /* 0x30 - 0x3f */
    0, 10, 11, 12, 13, 14, 15, 0, 0, 0, 0, 0, 0, 0, 0, 0, /* 0x40 - 0x4f */
    0, 0,  0,  0,  0,  0,  0,  0, 0, 0, 0, 0, 0, 0, 0, 0, /* 0x50 - 0x5f */
    0, 10, 11, 12, 13, 14, 15                             /* 0x60 - 0x66 */
};

#define HEX_TO_DEC(x) hextable[x - '0']

// Checks to see if the char is a valid hex digit [A-Fa-f0-9]
// Used to check that HEX_TO_DEC is safe to apply for the given char
bool IsHexDigit(char c) {
  return (c >= 0x30 && c <= 0x39) || (c >= 0x41 && c <= 0x46) || (c >= 0x61 && c <= 0x66);
}

std::string HTTPUrlDecode(const std::string_view input) {
  std::string output;
  output.reserve(input.size());
  size_t pos = 0;
  size_t end = input.size();
  while (pos < end) {
    auto c = input.at(pos);
    if (c == '+') {
      output.push_back(' ');
      pos += 1;
    } else if (c == '%' && (end - pos >= 2) && IsHexDigit(input[pos + 1]) &&
               IsHexDigit(input[pos + 2])) {
      output.push_back((unsigned char)(HEX_TO_DEC(input[pos + 1]) << 4) |
                       HEX_TO_DEC(input[pos + 2]));
      pos += 3;
    } else {
      output.push_back(c);
      pos += 1;
    }
  }
  return output;
}

bool IsJSONContent(const Message& message) {
  auto content_type_iter = message.headers.find(kContentType);
  if (content_type_iter == message.headers.end()) {
    return false;
  }
  if (absl::StrContains(content_type_iter->second, "json")) {
    return true;
  }
  return false;
}

bool IsBinaryPayload(std::string_view body) {
  if (body.empty()) {
    return false;
  }
  // Preserve ExtractFillerEvent sendfile NUL-filler strings.
  if (std::all_of(body.begin(), body.end(), [](char c) { return c == '\0'; })) {
    return false;
  }

  size_t i = 0;
  const size_t n = body.size();
  while (i < n) {
    const auto b0 = static_cast<uint8_t>(body[i]);
    if (b0 < 0x80) {
      // Disallow ASCII control characters except TAB (0x09), LF (0x0A), CR (0x0D).
      if ((b0 < 0x20 && b0 != 0x09 && b0 != 0x0A && b0 != 0x0D) || b0 == 0x7F) {
        return true;
      }
      ++i;
      continue;
    }
    // Validate multi-byte UTF-8 sequences (RFC 3629).
    if (b0 >= 0xC2 && b0 <= 0xDF) {
      if (i + 1 >= n) return true;
      const auto b1 = static_cast<uint8_t>(body[i + 1]);
      if ((b1 & 0xC0) != 0x80) return true;
      i += 2;
    } else if (b0 >= 0xE0 && b0 <= 0xEF) {
      if (i + 2 >= n) return true;
      const auto b1 = static_cast<uint8_t>(body[i + 1]);
      const auto b2 = static_cast<uint8_t>(body[i + 2]);
      if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80) return true;
      if (b0 == 0xE0 && b1 < 0xA0) return true;   // Overlong 3-byte.
      if (b0 == 0xED && b1 >= 0xA0) return true;  // UTF-16 surrogates.
      i += 3;
    } else if (b0 >= 0xF0 && b0 <= 0xF4) {
      if (i + 3 >= n) return true;
      const auto b1 = static_cast<uint8_t>(body[i + 1]);
      const auto b2 = static_cast<uint8_t>(body[i + 2]);
      const auto b3 = static_cast<uint8_t>(body[i + 3]);
      if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80 || (b3 & 0xC0) != 0x80) return true;
      if (b0 == 0xF0 && b1 < 0x90) return true;  // Overlong 4-byte.
      if (b0 == 0xF4 && b1 > 0x8F) return true;  // > U+10FFFF.
      i += 4;
    } else {
      return true;
    }
  }
  return false;
}

std::string_view DetectBinaryMagic(std::string_view body) {
  if (body.size() >= 4 && body[0] == '\x7f' && body.substr(1, 3) == "ELF") {
    return "elf";
  }
  if (body.size() >= 2 && static_cast<uint8_t>(body[0]) == 0x1f &&
      static_cast<uint8_t>(body[1]) == 0x8b) {
    return "gzip";
  }
  if (body.size() >= 4 && body[0] == 'P' && body[1] == 'K' &&
      (body[2] == '\x03' || body[2] == '\x05' || body[2] == '\x07')) {
    return "zip";
  }
  if (body.size() >= 4 && static_cast<uint8_t>(body[0]) == 0xac &&
      static_cast<uint8_t>(body[1]) == 0xed && static_cast<uint8_t>(body[2]) == 0x00 &&
      static_cast<uint8_t>(body[3]) == 0x05) {
    return "java-serialized";
  }
  if (body.size() >= 4 && static_cast<uint8_t>(body[0]) == 0xca &&
      static_cast<uint8_t>(body[1]) == 0xfe && static_cast<uint8_t>(body[2]) == 0xba &&
      static_cast<uint8_t>(body[3]) == 0xbe) {
    return "class-or-macho";
  }
  if (absl::StartsWith(body, "%PDF-")) {
    return "pdf";
  }
  if (absl::StartsWith(body, std::string_view("SQLite format 3\0", 16))) {
    return "sqlite";
  }
  if (body.size() >= 8 && body.substr(0, 8) == std::string_view("\x89PNG\r\n\x1a\n", 8)) {
    return "png";
  }
  if (body.size() >= 262 && body.substr(257, 5) == "ustar") {
    return "tar";
  }
  if (body.size() >= 2 && body[0] == 'M' && body[1] == 'Z') {
    return "pe-or-mz";
  }
  return "octet-stream";
}

std::string FormatBinaryPayload(std::string_view body, size_t max_preview_bytes) {
  std::array<uint8_t, SHA256_DIGEST_LENGTH> digest;
  SHA256(reinterpret_cast<const uint8_t*>(body.data()), body.size(), digest.data());
  const std::string sha256_hex = absl::BytesToHexString(
      std::string_view(reinterpret_cast<const char*>(digest.data()), digest.size()));
  const size_t preview_len = std::min(body.size(), max_preview_bytes);
  const std::string preview_hex = absl::BytesToHexString(body.substr(0, preview_len));
  return absl::Substitute("<binary: magic=$0 captured=$1B sha256=$2 hex=$3>",
                          DetectBinaryMagic(body), body.size(), sha256_hex, preview_hex);
}

}  // namespace http
}  // namespace protocols
}  // namespace stirling
}  // namespace px
