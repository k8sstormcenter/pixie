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

#include "src/carnot/funcs/builtins/rule_match_ops.h"

#include <arpa/inet.h>
#include <rapidjson/document.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <functional>
#include <list>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/strings/ascii.h>
#include <absl/strings/numbers.h>
#include <absl/strings/str_split.h>

#include "re2/re2.h"
#include "src/common/base/base.h"

namespace px {
namespace carnot {
namespace builtins {

namespace {

constexpr size_t kMaxPatternBytes = 16 * 1024;
constexpr size_t kRegexLRUCapacity = 4096;
// U+22EF MIDLINE HORIZONTAL ELLIPSIS in UTF-8 (single-segment / single-arg wildcard token).
constexpr std::string_view kDynamicToken = "\xe2\x8b\xaf";
// Two U+22EF characters in UTF-8 (multi-arg wildcard token).
constexpr std::string_view kExecArgsWildcard = "\xe2\x8b\xaf\xe2\x8b\xaf";

struct CompiledRegexEntry {
  std::unique_ptr<const re2::RE2> re;
  bool valid = false;
};

struct RegexCacheKey {
  char mode = 0;
  std::string pattern;
};

struct RegexCacheKeyView {
  char mode = 0;
  std::string_view pattern;

  bool operator==(const RegexCacheKeyView& other) const {
    return mode == other.mode && pattern == other.pattern;
  }
};

struct RegexCacheKeyViewHash {
  size_t operator()(const RegexCacheKeyView& k) const {
    size_t h = std::hash<std::string_view>{}(k.pattern);
    h ^= static_cast<size_t>(static_cast<unsigned char>(k.mode)) + 0x9e3779b9 + (h << 6) + (h >> 2);
    return h;
  }
};

class ThreadLocalRegexLRU {
 public:
  explicit ThreadLocalRegexLRU(size_t capacity) : capacity_(capacity) {}

  template <typename BuildPatternsFn>
  const re2::RE2* GetOrCompile(char mode, std::string_view pattern, BuildPatternsFn&& build_fn) {
    RegexCacheKeyView key_view{mode, pattern};
    auto it = map_.find(key_view);
    if (it != map_.end()) {
      lru_.splice(lru_.begin(), lru_, it->second);
      return it->second->second.valid ? it->second->second.re.get() : nullptr;
    }

    ++compile_count_;
    re2::RE2::Options opts;
    opts.set_log_errors(false);
    opts.set_dot_nl(false);
    opts.set_max_mem(8 << 20);

    std::string raw_unanchored;
    std::string anchored_pattern;
    build_fn(&raw_unanchored, &anchored_pattern);

    CompiledRegexEntry entry;
    if (!raw_unanchored.empty()) {
      // Compile unanchored expression first so unbalanced parens such as "a)|(b"
      // cannot break out of the outer \A(?:...)\z anchor wrapper.
      re2::RE2 raw_check(re2::StringPiece(raw_unanchored.data(), raw_unanchored.size()), opts);
      if (!raw_check.ok()) {
        return Insert(mode, pattern, std::move(entry));
      }
    }

    auto compiled = std::make_unique<re2::RE2>(
        re2::StringPiece(anchored_pattern.data(), anchored_pattern.size()), opts);
    if (compiled->ok()) {
      entry.re = std::move(compiled);
      entry.valid = true;
    }
    return Insert(mode, pattern, std::move(entry));
  }

  size_t compile_count() const { return compile_count_; }

 private:
  using ListItem = std::pair<RegexCacheKey, CompiledRegexEntry>;

  const re2::RE2* Insert(char mode, std::string_view pattern, CompiledRegexEntry entry) {
    if (lru_.size() >= capacity_) {
      const auto& back_key = lru_.back().first;
      map_.erase(RegexCacheKeyView{back_key.mode, back_key.pattern});
      lru_.pop_back();
    }
    RegexCacheKey owned_key{mode, std::string(pattern)};
    lru_.emplace_front(std::move(owned_key), std::move(entry));
    const auto& front_key = lru_.front().first;
    map_.emplace(RegexCacheKeyView{front_key.mode, front_key.pattern}, lru_.begin());
    return lru_.front().second.valid ? lru_.front().second.re.get() : nullptr;
  }

  size_t capacity_;
  size_t compile_count_ = 0;
  std::list<ListItem> lru_;
  absl::flat_hash_map<RegexCacheKeyView, std::list<ListItem>::iterator, RegexCacheKeyViewHash> map_;
};

ThreadLocalRegexLRU& GetRegexCache() {
  thread_local ThreadLocalRegexLRU cache(kRegexLRUCapacity);
  return cache;
}

bool ContainsWildcardTokens(std::string_view s) {
  return s.find('*') != std::string_view::npos || s.find(kDynamicToken) != std::string_view::npos;
}

std::string_view TrimTrailingSlashesKeepRoot(std::string_view p) {
  while (p.size() > 1 && p.back() == '/') {
    p.remove_suffix(1);
  }
  return p;
}

std::string CollapseConsecutiveStarSegments(std::string_view p) {
  bool needs_collapse = false;
  for (size_t i = 0; i + 3 < p.size(); ++i) {
    if (p[i] == '/' && p[i + 1] == '*' && p[i + 2] == '/' && p[i + 3] == '*' &&
        (i + 4 == p.size() || p[i + 4] == '/')) {
      needs_collapse = true;
      break;
    }
  }
  if (!needs_collapse) {
    return std::string(p);
  }

  std::string out;
  out.reserve(p.size());
  bool prev_seg_was_star = false;
  bool pending_slash = false;
  size_t i = 0;
  while (i < p.size()) {
    if (p[i] == '/') {
      pending_slash = true;
      ++i;
      continue;
    }
    size_t start = i;
    while (i < p.size() && p[i] != '/') {
      ++i;
    }
    std::string_view seg = p.substr(start, i - start);
    bool is_star = (seg == "*");
    if (is_star && prev_seg_was_star) {
      pending_slash = false;
      continue;
    }
    if (pending_slash) {
      out.push_back('/');
      pending_slash = false;
    }
    out.append(seg.data(), seg.size());
    prev_seg_was_star = is_star;
  }
  if (pending_slash) {
    out.push_back('/');
  }
  return out;
}

bool IsSegmentPattern(std::string_view seg) {
  return seg != kDynamicToken && seg.find(kDynamicToken) != std::string_view::npos &&
         seg.find(kExecArgsWildcard) == std::string_view::npos;
}

std::string SegmentPatternToRegex(std::string_view seg) {
  std::string out;
  size_t pos = 0;
  while (true) {
    size_t next = seg.find(kDynamicToken, pos);
    if (next == std::string_view::npos) {
      std::string tail(seg.substr(pos));
      out.append(re2::RE2::QuoteMeta(tail));
      break;
    }
    std::string part(seg.substr(pos, next - pos));
    out.append(re2::RE2::QuoteMeta(part));
    out.append("[^/]+");
    pos = next + kDynamicToken.size();
  }
  return out;
}

std::string BuildPathAnchoredRegex(std::string_view raw_pattern) {
  if (raw_pattern == "*") {
    return R"(\A(?:.+)\z)";
  }
  std::string collapsed = CollapseConsecutiveStarSegments(TrimTrailingSlashesKeepRoot(raw_pattern));
  std::vector<std::string_view> segs = absl::StrSplit(collapsed, '/');
  while (segs.size() > 1 && segs.back().empty()) {
    segs.pop_back();
  }

  std::string out = R"(\A(?:)";
  bool after_mid_star = false;
  for (size_t i = 0; i < segs.size(); ++i) {
    bool last = (i + 1 == segs.size());
    std::string_view seg = segs[i];
    if (seg == "*") {
      if (last) {
        if (i > 0) {
          out.push_back('/');
        }
        out.append(".+");
        continue;
      }
      if (i > 0 && !after_mid_star) {
        out.push_back('/');
      }
      out.append("(?:[^/]+/)*");
      after_mid_star = true;
      continue;
    }
    if (i > 0 && !after_mid_star) {
      out.push_back('/');
    }
    after_mid_star = false;
    if (seg == kDynamicToken) {
      out.append("[^/]+");
      continue;
    }
    if (IsSegmentPattern(seg)) {
      out.append(SegmentPatternToRegex(seg));
      continue;
    }
    out.append(re2::RE2::QuoteMeta(std::string(seg)));
  }
  out.append(R"()\z)");
  return out;
}

bool MatchProfilePath(std::string_view pattern, std::string_view live_path, bool exact_only) {
  if (pattern.empty() || live_path.empty() || pattern.size() > kMaxPatternBytes) {
    return false;
  }
  std::string_view norm_live = TrimTrailingSlashesKeepRoot(live_path);
  if (exact_only || !ContainsWildcardTokens(pattern)) {
    return TrimTrailingSlashesKeepRoot(pattern) == norm_live;
  }
  const re2::RE2* re = GetRegexCache().GetOrCompile(
      'P', pattern, [pattern](std::string* raw_unanchored, std::string* anchored) {
        raw_unanchored->clear();
        *anchored = BuildPathAnchoredRegex(pattern);
      });
  if (re == nullptr) {
    return false;
  }
  return re2::RE2::FullMatch(re2::StringPiece(norm_live.data(), norm_live.size()), *re);
}

// Maps unescaped literal spaces in an args expression to \x00 argument boundaries,
// preserving escaped sequences such as \x20 (in-argument space) and \\.
std::string MapBoundarySpacesToNullEscape(std::string_view expr) {
  std::string out;
  out.reserve(expr.size() + 8);
  for (size_t i = 0; i < expr.size(); ++i) {
    char c = expr[i];
    if (c == '\\' && i + 1 < expr.size()) {
      out.push_back(c);
      out.push_back(expr[++i]);
    } else if (c == ' ') {
      out.append(R"(\x00)");
    } else {
      out.push_back(c);
    }
  }
  return out;
}

// Fallback pattern used only when live_args came from a space-flattened /proc/pid/cmdline
// (no NUL bytes, not a JSON argv array) and args_expr contains explicit \x20 escapes.
std::string MapBoundaryAndHex20ToSpace(std::string_view expr) {
  std::string out;
  out.reserve(expr.size());
  for (size_t i = 0; i < expr.size(); ++i) {
    char c = expr[i];
    if (c == '\\' && i + 3 < expr.size() && expr[i + 1] == 'x' && expr[i + 2] == '2' &&
        expr[i + 3] == '0') {
      out.push_back(' ');
      i += 3;
    } else if (c == '\\' && i + 1 < expr.size()) {
      out.push_back(c);
      out.push_back(expr[++i]);
    } else {
      out.push_back(c);
    }
  }
  return out;
}

struct NormalizedLiveArgs {
  std::string null_delimited;
  bool explicit_boundaries = false;
};

NormalizedLiveArgs NormalizeLiveArgs(std::string_view live_args) {
  NormalizedLiveArgs out;
  if (live_args.empty()) {
    return out;
  }
  // Support explicit JSON string array encoding, e.g. ["redis-server","--port","6379"] or ["a b"].
  if (live_args.size() >= 2 && live_args.front() == '[' && live_args.back() == ']') {
    rapidjson::Document doc;
    std::string raw_json(live_args);
    if (!doc.Parse(raw_json.c_str()).HasParseError() && doc.IsArray()) {
      bool all_strings = true;
      for (rapidjson::SizeType i = 0; i < doc.Size(); ++i) {
        if (!doc[i].IsString()) {
          all_strings = false;
          break;
        }
      }
      if (all_strings) {
        out.explicit_boundaries = true;
        for (rapidjson::SizeType i = 0; i < doc.Size(); ++i) {
          if (i > 0) {
            out.null_delimited.push_back('\0');
          }
          out.null_delimited.append(doc[i].GetString(), doc[i].GetStringLength());
        }
        return out;
      }
    }
  }

  if (live_args.find('\0') != std::string_view::npos) {
    out.explicit_boundaries = true;
    out.null_delimited.assign(live_args.data(), live_args.size());
    return out;
  }

  // Space-separated cmdline (e.g. from px.upid_to_cmdline): map spaces to NUL arg boundaries.
  out.explicit_boundaries = false;
  out.null_delimited.assign(live_args.data(), live_args.size());
  std::replace(out.null_delimited.begin(), out.null_delimited.end(), ' ', '\0');
  return out;
}

std::string UnescapeExactArgsToNullDelimited(std::string_view args_expr) {
  std::string out;
  out.reserve(args_expr.size());
  for (size_t i = 0; i < args_expr.size(); ++i) {
    char c = args_expr[i];
    if (c == '\\' && i + 3 < args_expr.size() && args_expr[i + 1] == 'x' &&
        args_expr[i + 2] == '2' && args_expr[i + 3] == '0') {
      out.push_back(' ');
      i += 3;
    } else if (c == '\\' && i + 1 < args_expr.size()) {
      out.push_back(args_expr[++i]);
    } else if (c == ' ') {
      out.push_back('\0');
    } else {
      out.push_back(c);
    }
  }
  return out;
}

bool MatchExecArgsExact(std::string_view args_expr, std::string_view live_args) {
  NormalizedLiveArgs norm = NormalizeLiveArgs(live_args);
  std::string expected = UnescapeExactArgsToNullDelimited(args_expr);
  if (expected == norm.null_delimited) {
    return true;
  }
  if (!norm.explicit_boundaries && args_expr.find(R"(\x20)") != std::string_view::npos) {
    if (expected == live_args) {
      return true;
    }
    std::string flattened = expected;
    std::replace(flattened.begin(), flattened.end(), '\0', ' ');
    if (flattened == live_args) {
      return true;
    }
  }
  return false;
}

bool MatchExecArgsRegex(std::string_view args_expr, std::string_view live_args) {
  if (args_expr.size() > kMaxPatternBytes) {
    return false;
  }
  const re2::RE2* re = GetRegexCache().GetOrCompile(
      'A', args_expr, [args_expr](std::string* raw_unanchored, std::string* anchored) {
        *raw_unanchored = MapBoundarySpacesToNullEscape(args_expr);
        *anchored = absl::StrCat(R"(\A(?:)", *raw_unanchored, R"()\z)");
      });
  if (re == nullptr) {
    return false;
  }

  NormalizedLiveArgs norm = NormalizeLiveArgs(live_args);
  if (re2::RE2::FullMatch(re2::StringPiece(norm.null_delimited.data(), norm.null_delimited.size()),
                          *re)) {
    return true;
  }

  // When live_args has no explicit NUL/JSON boundaries (e.g. single arg with space or flattened
  // /proc/pid/cmdline) and the pattern explicitly uses \x20, check raw and space-flattened forms.
  if (!norm.explicit_boundaries && args_expr.find(R"(\x20)") != std::string_view::npos) {
    if (re2::RE2::FullMatch(re2::StringPiece(live_args.data(), live_args.size()), *re)) {
      return true;
    }
    const re2::RE2* flat_re = GetRegexCache().GetOrCompile(
        'F', args_expr, [args_expr](std::string* raw_unanchored, std::string* anchored) {
          *raw_unanchored = MapBoundaryAndHex20ToSpace(args_expr);
          *anchored = absl::StrCat(R"(\A(?:)", *raw_unanchored, R"()\z)");
        });
    if (flat_re != nullptr &&
        re2::RE2::FullMatch(re2::StringPiece(live_args.data(), live_args.size()), *flat_re)) {
      return true;
    }
  }
  return false;
}

bool MatchDNS(std::string_view pattern, std::string_view observed) {
  if (pattern.empty() || observed.empty() || pattern.size() > kMaxPatternBytes) {
    return false;
  }
  auto canonicalize = [](std::string_view s, std::vector<std::string>* labels) -> bool {
    if (!s.empty() && s.back() == '.') {
      s.remove_suffix(1);
    }
    if (s.empty()) {
      return false;
    }
    std::string lower = absl::AsciiStrToLower(s);
    *labels = absl::StrSplit(lower, '.');
    for (const auto& lbl : *labels) {
      if (lbl.empty() || lbl == "**") {
        return false;
      }
    }
    return true;
  };

  std::vector<std::string> obs_labels;
  if (!canonicalize(observed, &obs_labels)) {
    return false;
  }
  if (pattern == "*") {
    return !obs_labels.empty();
  }
  std::vector<std::string> pat_labels;
  if (!canonicalize(pattern, &pat_labels)) {
    return false;
  }

  size_t pi = 0;
  size_t oi = 0;
  while (pi < pat_labels.size()) {
    const std::string& tok = pat_labels[pi];
    bool is_last = (pi + 1 == pat_labels.size());
    if (tok == "*" && is_last && pi > 0) {
      return oi < obs_labels.size();
    }
    if (oi >= obs_labels.size()) {
      return false;
    }
    if (tok == "*" || tok == kDynamicToken || tok == obs_labels[oi]) {
      ++pi;
      ++oi;
      continue;
    }
    return false;
  }
  return oi == obs_labels.size();
}

struct ParsedIP {
  int family = 0;
  std::array<uint8_t, 16> bytes{};
};

bool ParseIPAddress(std::string_view s, ParsedIP* out) {
  if (s.empty() || s.size() >= INET6_ADDRSTRLEN) {
    return false;
  }
  std::string tmp(s);
  if (inet_pton(AF_INET, tmp.c_str(), out->bytes.data()) == 1) {
    out->family = AF_INET;
    return true;
  }
  if (inet_pton(AF_INET6, tmp.c_str(), out->bytes.data()) == 1) {
    static constexpr uint8_t kV4MappedPrefix[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
    if (std::memcmp(out->bytes.data(), kV4MappedPrefix, 12) == 0) {
      std::memmove(out->bytes.data(), out->bytes.data() + 12, 4);
      std::memset(out->bytes.data() + 4, 0, 12);
      out->family = AF_INET;
      return true;
    }
    out->family = AF_INET6;
    return true;
  }
  return false;
}

bool MatchIPOrCIDR(std::string_view rule_ip, std::string_view live_ip) {
  if (rule_ip == "*") {
    ParsedIP obs;
    return ParseIPAddress(live_ip, &obs);
  }
  ParsedIP obs;
  if (!ParseIPAddress(live_ip, &obs)) {
    return false;
  }
  size_t slash = rule_ip.find('/');
  if (slash == std::string_view::npos) {
    ParsedIP target;
    if (!ParseIPAddress(rule_ip, &target)) {
      return false;
    }
    int len = (obs.family == AF_INET) ? 4 : 16;
    return obs.family == target.family &&
           std::memcmp(obs.bytes.data(), target.bytes.data(), len) == 0;
  }

  ParsedIP net;
  if (!ParseIPAddress(rule_ip.substr(0, slash), &net)) {
    return false;
  }
  int prefix_bits = -1;
  if (!absl::SimpleAtoi(rule_ip.substr(slash + 1), &prefix_bits)) {
    return false;
  }
  int max_bits = (net.family == AF_INET) ? 32 : 128;
  if (prefix_bits < 0 || prefix_bits > max_bits || obs.family != net.family) {
    return false;
  }
  int full_bytes = prefix_bits / 8;
  int rem_bits = prefix_bits % 8;
  if (full_bytes > 0 && std::memcmp(obs.bytes.data(), net.bytes.data(), full_bytes) != 0) {
    return false;
  }
  if (rem_bits > 0) {
    uint8_t mask = static_cast<uint8_t>(0xFFu << (8 - rem_bits));
    if ((obs.bytes[full_bytes] & mask) != (net.bytes[full_bytes] & mask)) {
      return false;
    }
  }
  return true;
}

bool MatchTokenSubsetCSV(std::string_view allowed_csv, std::string_view live_tokens) {
  if (allowed_csv.empty() || live_tokens.empty()) {
    return true;
  }
  std::vector<std::string_view> allowed =
      absl::StrSplit(allowed_csv, absl::ByAnyChar(",| "), absl::SkipEmpty());
  std::vector<std::string_view> observed =
      absl::StrSplit(live_tokens, absl::ByAnyChar(",| "), absl::SkipEmpty());
  for (std::string_view obs : observed) {
    if (std::find(allowed.begin(), allowed.end(), obs) == allowed.end()) {
      return false;
    }
  }
  return true;
}

bool MatchAnchoredGenericRegex(std::string_view pattern, std::string_view input) {
  if (pattern.size() > kMaxPatternBytes) {
    return false;
  }
  const re2::RE2* re = GetRegexCache().GetOrCompile(
      'G', pattern, [pattern](std::string* raw_unanchored, std::string* anchored) {
        raw_unanchored->assign(pattern.data(), pattern.size());
        *anchored = absl::StrCat(R"(\A(?:)", pattern, R"()\z)");
      });
  if (re == nullptr) {
    return false;
  }
  return re2::RE2::FullMatch(re2::StringPiece(input.data(), input.size()), *re);
}

bool IsValidMatchMode(std::string_view mode) {
  return mode == "exact" || mode == "regex" || mode == "glob-regex" || mode == "glob";
}

// Checks whether an exec rule represents a shebang interpreter rule whose first argv token is an
// exact absolute script path matching live_path (when live_path was extracted from argv[0]).
bool MatchesExactShebangScriptPath(std::string_view match_mode, std::string_view rule_path,
                                   std::string_view args_expr, std::string_view live_path) {
  if (args_expr.empty() || live_path.empty() || live_path.front() != '/' ||
      args_expr.front() != '/') {
    return false;
  }
  size_t slash = rule_path.rfind('/');
  std::string_view base =
      (slash == std::string_view::npos) ? rule_path : rule_path.substr(slash + 1);
  bool is_interpreter =
      (base == "sh" || base == "dash" || base == "bash" || base == "ash" || base == "zsh" ||
       base == "ksh" || base == "env" || base == "node" || base == "perl" || base == "ruby" ||
       base == "php" || absl::StartsWith(base, "python"));
  if (!is_interpreter) {
    return false;
  }

  size_t end_pos = args_expr.find(' ');
  if (match_mode != "exact") {
    end_pos = std::min(end_pos, args_expr.find("( "));
    end_pos = std::min(end_pos, args_expr.find("(?: "));
  }
  std::string_view first_tok =
      (end_pos == std::string_view::npos) ? args_expr : args_expr.substr(0, end_pos);
  if (match_mode == "exact") {
    return UnescapeExactArgsToNullDelimited(first_tok) == live_path;
  }
  // Unescape regex-escaped dots/slashes in an exact leading script path
  // (e.g. /docker-entrypoint\.sh).
  std::string unescaped;
  unescaped.reserve(first_tok.size());
  for (size_t i = 0; i < first_tok.size(); ++i) {
    char c = first_tok[i];
    if (c == '\\' && i + 1 < first_tok.size()) {
      char next = first_tok[++i];
      if (next == '.' || next == '/' || next == '-' || next == '_') {
        unescaped.push_back(next);
      } else {
        return false;
      }
    } else if (c == '*' || c == '+' || c == '?' || c == '[' || c == ']' || c == '(' || c == ')' ||
               c == '|' || c == '{' || c == '}' || c == '^' || c == '$') {
      return false;
    } else {
      unescaped.push_back(c);
    }
  }
  return unescaped == live_path;
}

}  // namespace

size_t RuleMatchRegexCompileCountForTesting() { return GetRegexCache().compile_count(); }

bool EvaluateRuleMatch(std::string_view surface, std::string_view match_mode, std::string_view path,
                       std::string_view args_expr, std::string_view live_path,
                       std::string_view live_args) {
  if (!IsValidMatchMode(match_mode) || path.empty() || live_path.empty()) {
    return false;
  }
  bool exact_mode = (match_mode == "exact");

  if (surface == "exec") {
    bool path_ok = MatchProfilePath(path, live_path, exact_mode && !ContainsWildcardTokens(path));
    if (!path_ok) {
      path_ok = MatchesExactShebangScriptPath(match_mode, path, args_expr, live_path);
    }
    if (!path_ok) {
      return false;
    }
    if (args_expr.empty()) {
      return true;
    }
    if (exact_mode) {
      return MatchExecArgsExact(args_expr, live_args);
    }
    return MatchExecArgsRegex(args_expr, live_args);
  }

  if (surface == "open" || surface == "file") {
    if (!MatchProfilePath(path, live_path, exact_mode)) {
      return false;
    }
    if (args_expr.empty() || live_args.empty()) {
      return true;
    }
    if (match_mode == "regex") {
      return MatchAnchoredGenericRegex(args_expr, live_args);
    }
    return MatchTokenSubsetCSV(args_expr, live_args);
  }

  if (surface == "dns") {
    if (match_mode == "regex") {
      return MatchAnchoredGenericRegex(path, live_path);
    }
    return MatchDNS(path, live_path);
  }

  if (surface == "egress" || surface == "ingress" || surface == "net") {
    bool addr_ok = MatchIPOrCIDR(path, live_path) || MatchDNS(path, live_path);
    if (!addr_ok && match_mode == "regex") {
      addr_ok = MatchAnchoredGenericRegex(path, live_path);
    }
    if (!addr_ok) {
      return false;
    }
    if (args_expr.empty() || live_args.empty()) {
      return true;
    }
    if (match_mode == "regex") {
      return MatchAnchoredGenericRegex(args_expr, live_args);
    }
    return MatchTokenSubsetCSV(args_expr, live_args);
  }

  if (surface == "endpoint") {
    bool ep_ok = (match_mode == "regex") ? MatchAnchoredGenericRegex(path, live_path)
                                         : MatchProfilePath(path, live_path, exact_mode);
    if (!ep_ok) {
      return false;
    }
    if (args_expr.empty() || live_args.empty()) {
      return true;
    }
    return MatchTokenSubsetCSV(args_expr, live_args);
  }

  if (surface == "capability" || surface == "syscall") {
    if (path == "*") {
      return !live_path.empty();
    }
    if (match_mode == "regex") {
      return MatchAnchoredGenericRegex(path, live_path);
    }
    return path == live_path;
  }

  return false;
}

void RegisterRuleMatchOpsOrDie(udf::Registry* registry) {
  CHECK(registry != nullptr);
  registry->RegisterOrDie<RuleMatchUDF>("rule_match");
}

}  // namespace builtins
}  // namespace carnot
}  // namespace px
