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

#include "src/vizier/services/agent/kelvin/workload_profile_store.h"

#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include <algorithm>
#include <cstdlib>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_set.h>
#include <absl/strings/match.h>
#include <absl/strings/numbers.h>
#include <absl/strings/str_cat.h>
#include <absl/strings/str_join.h>
#include <absl/strings/str_split.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>

#include "src/shared/types/column_wrapper.h"
#include "src/table_store/table/table.h"

namespace px {
namespace vizier {
namespace agent {

namespace {

constexpr size_t kBatchChunkRows = 4096;
constexpr auto kChunkBufferTTL = std::chrono::seconds(60);
constexpr size_t kMaxPendingChunkKeys = 64;
constexpr size_t kMaxPendingChunkBytes = 16ULL * 1024ULL * 1024ULL;
// U+22EF MIDLINE HORIZONTAL ELLIPSIS in UTF-8 (single-segment / single-arg wildcard token).
constexpr std::string_view kDynamicToken = "\xe2\x8b\xaf";
constexpr std::string_view kExecArgsWildcard = "\xe2\x8b\xaf\xe2\x8b\xaf";

std::string EnvOrDefault(const char* name, std::string_view fallback) {
  const char* raw = std::getenv(name);
  if (raw == nullptr || raw[0] == '\0') {
    return std::string(fallback);
  }
  return std::string(raw);
}

std::string GetStringMember(const rapidjson::Value& obj, const char* key) {
  if (!obj.IsObject()) {
    return "";
  }
  auto it = obj.FindMember(key);
  if (it == obj.MemberEnd() || !it->value.IsString()) {
    return "";
  }
  return std::string(it->value.GetString(), it->value.GetStringLength());
}

std::string SerializeJSONObject(const rapidjson::Value& val) {
  if (!val.IsObject()) {
    return "{}";
  }
  rapidjson::StringBuffer buf;
  rapidjson::Writer<rapidjson::StringBuffer> writer(buf);
  val.Accept(writer);
  return std::string(buf.GetString(), buf.GetSize());
}

// Looks up an exact key first, then matches any namespaced `<prefix>/<key>` entry.
std::string LookupByKeyOrSuffix(const std::map<std::string, std::string>& m, std::string_view key) {
  if (key.empty()) {
    return "";
  }
  auto exact = m.find(std::string(key));
  if (exact != m.end()) {
    return exact->second;
  }
  if (key.find('/') != std::string_view::npos) {
    return "";
  }
  for (const auto& [k, v] : m) {
    size_t slash = k.rfind('/');
    if (slash != std::string::npos && std::string_view(k).substr(slash + 1) == key) {
      return v;
    }
  }
  return "";
}

std::string LookupByKeySuffixPattern(const std::map<std::string, std::string>& m,
                                     std::string_view suffix) {
  for (const auto& [k, v] : m) {
    if (absl::EndsWith(k, suffix) && !v.empty()) {
      return v;
    }
  }
  return "";
}

int64_t ParseRFC3339OrFallback(std::string_view ts, int64_t fallback_ns) {
  if (ts.empty()) {
    return fallback_ns;
  }
  absl::Time parsed;
  std::string err;
  if (absl::ParseTime(absl::RFC3339_full, ts, &parsed, &err)) {
    int64_t ns = absl::ToUnixNanos(parsed);
    if (ns > 0) {
      return ns;
    }
  }
  return fallback_ns;
}

int64_t CountSuspiciousSubtracted(std::string_view val) {
  if (val.empty()) {
    return 0;
  }
  int64_t numeric = 0;
  if (absl::SimpleAtoi(val, &numeric)) {
    return std::max<int64_t>(0, numeric);
  }
  std::vector<std::string_view> parts = absl::StrSplit(val, ';', absl::SkipEmpty());
  return static_cast<int64_t>(parts.size());
}

bool HasWildcard(std::string_view s) {
  return s.find('*') != std::string_view::npos || s.find(kDynamicToken) != std::string_view::npos;
}

bool IsRegexMeta(char c) {
  switch (c) {
    case '\\':
    case '.':
    case '+':
    case '*':
    case '?':
    case '(':
    case ')':
    case '|':
    case '[':
    case ']':
    case '{':
    case '}':
    case '^':
    case '$':
      return true;
    default:
      return false;
  }
}

std::string QuoteArgForRegex(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 4);
  for (char c : s) {
    if (c == ' ') {
      out.append(R"(\x20)");
    } else if (IsRegexMeta(c)) {
      out.push_back('\\');
      out.push_back(c);
    } else {
      out.push_back(c);
    }
  }
  return out;
}

std::string EscapeExactArgToken(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 4);
  for (char c : s) {
    if (c == ' ') {
      out.append(R"(\x20)");
    } else if (c == '\\') {
      out.append(R"(\\)");
    } else {
      out.push_back(c);
    }
  }
  return out;
}

std::string ArgSegmentPatternToRegex(std::string_view seg) {
  std::string out;
  size_t pos = 0;
  while (true) {
    size_t next = seg.find(kDynamicToken, pos);
    if (next == std::string_view::npos) {
      out.append(QuoteArgForRegex(seg.substr(pos)));
      break;
    }
    out.append(QuoteArgForRegex(seg.substr(pos, next - pos)));
    out.append("[^/ ]+");
    pos = next + kDynamicToken.size();
  }
  return out;
}

std::string ArgTokenToRegex(std::string_view token) {
  if (token == kDynamicToken) {
    return "[^ ]*";
  }
  if (token.find(kDynamicToken) == std::string_view::npos) {
    return QuoteArgForRegex(token);
  }
  std::vector<std::string_view> segs = absl::StrSplit(token, '/');
  std::vector<std::string> rendered;
  rendered.reserve(segs.size());
  for (std::string_view seg : segs) {
    if (seg == kExecArgsWildcard) {
      rendered.emplace_back("[^/ ]*(?:/[^/ ]*)*");
    } else if (seg == kDynamicToken) {
      rendered.emplace_back("[^/ ]*");
    } else if (seg.find(kDynamicToken) != std::string_view::npos) {
      rendered.push_back(ArgSegmentPatternToRegex(seg));
    } else {
      rendered.push_back(QuoteArgForRegex(seg));
    }
  }
  return absl::StrJoin(rendered, "/");
}

std::string ArgvPatternToRegex(const std::vector<std::string>& args) {
  std::string out;
  bool skip_sep = false;
  for (size_t i = 0; i < args.size(); ++i) {
    const std::string& tok = args[i];
    if (tok == kExecArgsWildcard) {
      if (i == 0) {
        if (args.size() == 1) {
          out.append("(?:[^ ]*(?: [^ ]*)*)?");
        } else {
          out.append("(?:[^ ]* )*");
          skip_sep = true;
        }
      } else {
        out.append("(?: [^ ]*)*");
      }
      continue;
    }
    if (i > 0 && !skip_sep) {
      out.push_back(' ');
    }
    skip_sep = false;
    out.append(ArgTokenToRegex(tok));
  }
  return out;
}

bool MatchesExcludedRole(std::string_view role, std::string_view exclude_csv) {
  if (role.empty()) {
    return false;
  }
  if (role == "suggestion") {
    return true;
  }
  if (exclude_csv.empty()) {
    return false;
  }
  for (std::string_view item : absl::StrSplit(exclude_csv, ',', absl::SkipEmpty())) {
    if (role == item) {
      return true;
    }
  }
  return false;
}

std::string LookupMeta(const std::map<std::string, std::string>& labels,
                       const std::map<std::string, std::string>& annotations,
                       std::string_view key) {
  std::string val = LookupByKeyOrSuffix(labels, key);
  if (!val.empty()) {
    return val;
  }
  return LookupByKeyOrSuffix(annotations, key);
}

bool IsHostMetadata(std::string_view subject, const std::map<std::string, std::string>& labels,
                    const std::map<std::string, std::string>& annotations) {
  if (subject == "host" || LookupMeta(labels, annotations, "subject") == "host" ||
      LookupMeta(labels, annotations, "subject-type") == "host" ||
      LookupMeta(labels, annotations, "workload-kind") == "Node" ||
      !LookupMeta(labels, annotations, "host-fragment").empty()) {
    return true;
  }
  std::string cname = LookupMeta(labels, annotations, "workload-container-name");
  if (cname.empty()) {
    cname = LookupMeta(labels, annotations, "container-name");
  }
  return absl::StartsWith(cname, "host-");
}

bool ShouldIncludeProfileMetadata(std::string_view subject,
                                  const std::map<std::string, std::string>& labels,
                                  const std::map<std::string, std::string>& annotations,
                                  const WorkloadProfileStoreConfig& config) {
  if (LookupMeta(labels, annotations, "ignore") == "true") {
    return false;
  }
  if (absl::EqualsIgnoreCase(LookupMeta(labels, annotations, "managed-by"), "User")) {
    return true;
  }
  std::string role = LookupMeta(labels, annotations, config.role_annotation);
  if (MatchesExcludedRole(role, config.exclude_role)) {
    return false;
  }
  const bool status_empty = LookupMeta(labels, annotations, "status").empty();
  const bool is_host = IsHostMetadata(subject, labels, annotations);
  if (is_host && (!LookupMeta(labels, annotations, "host-fragment").empty() ||
                  !LookupMeta(labels, annotations, "fragment-type").empty() ||
                  !LookupMeta(labels, annotations, "fragment-class").empty() || status_empty)) {
    return true;
  }
  if (status_empty && (!LookupMeta(labels, annotations, "fragment-type").empty() ||
                       !LookupMeta(labels, annotations, "fragment-class").empty() ||
                       !LookupMeta(labels, annotations, "bundle").empty())) {
    return true;
  }
  if (!config.binding_key.empty() && !LookupMeta(labels, annotations, config.binding_key).empty() &&
      status_empty) {
    return true;
  }
  return false;
}

std::string ResolveFragmentType(std::string_view raw_type, std::string_view raw_class,
                                std::string_view host_frag, bool is_host,
                                std::string_view container_name, std::string_view profile_name) {
  if (raw_type == "kernel" || raw_type == "runtime" || raw_type == "container" ||
      raw_type == "other") {
    return std::string(raw_type);
  }
  if (host_frag == "kernel" || absl::StartsWith(container_name, "host-kernel") ||
      absl::StartsWith(profile_name, "host-kernel")) {
    return "kernel";
  }
  if (host_frag == "runtime" || raw_class == "runtime" ||
      absl::StartsWith(container_name, "host-runtime") ||
      absl::EndsWith(container_name, ".runtime") || profile_name == "runtime" ||
      profile_name == "runtime-exec" || absl::EndsWith(profile_name, "-runtime") ||
      absl::EndsWith(profile_name, "-runtime-exec")) {
    return "runtime";
  }
  if (host_frag == "packages" || host_frag == "custom" ||
      absl::StartsWith(container_name, "host-packages") ||
      absl::StartsWith(container_name, "host-custom") ||
      absl::StartsWith(profile_name, "host-packages") ||
      absl::StartsWith(profile_name, "host-custom") || is_host) {
    return "other";
  }
  return "container";
}

std::string ResolveFragmentClass(std::string_view raw_class, std::string_view profile_name) {
  if (raw_class == "base" || raw_class == "admission" || raw_class == "overlay") {
    return std::string(raw_class);
  }
  if (raw_class == "runtime") {
    return "base";
  }
  if (profile_name == "admission" || absl::EndsWith(profile_name, "-admission")) {
    return "admission";
  }
  if (profile_name == "overlay" || profile_name == "runtime-exec" ||
      absl::EndsWith(profile_name, "-overlay") || absl::EndsWith(profile_name, "-runtime-exec")) {
    return "overlay";
  }
  return "base";
}

std::string_view TrimKnownProfileSuffix(std::string_view name) {
  for (std::string_view suf : {"-runtime-exec", "-admission", "-overlay", "-runtime", "-base"}) {
    if (name.size() > suf.size() && absl::EndsWith(name, suf)) {
      return name.substr(0, name.size() - suf.size());
    }
  }
  return name;
}

std::string ResolveBundle(std::string_view raw_bundle, bool is_host,
                          std::string_view fragment_type, std::string_view workload_name,
                          std::string_view binding_val, std::string_view container_name,
                          std::string_view profile_name) {
  if (!raw_bundle.empty()) {
    return std::string(raw_bundle);
  }
  if (is_host) {
    if (!workload_name.empty()) {
      return absl::StrCat(fragment_type, "-", workload_name);
    }
    return std::string(fragment_type);
  }
  std::string_view owner = !workload_name.empty() ? workload_name : binding_val;
  std::string_view base_ctr = container_name;
  if (absl::EndsWith(base_ctr, ".runtime")) {
    base_ctr.remove_suffix(8);
  }
  if (!owner.empty() && !base_ctr.empty()) {
    return absl::StrCat(owner, "-", base_ctr);
  }
  if (!owner.empty()) {
    return std::string(owner);
  }
  return std::string(TrimKnownProfileSuffix(profile_name));
}

size_t EstimateProfileRowBytes(const WorkloadProfileRow& p) {
  // Fixed widths: time_ (8) + suspicious_subtracted (8) + byte_size (8) + Arrow offsets (~80).
  size_t total = 104;
  total += p.profile_ns.size() + p.profile_name.size() + p.workload_kind.size() +
           p.workload_name.size() + p.subject.size() + p.managed_by.size() + p.version.size() +
           p.inferred_app_type.size() + p.ecosystems.size() + p.labels.size() +
           p.annotations.size() + p.subtract_summary.size() + p.container_name.size() +
           p.fragment_type.size() + p.fragment_class.size() + p.bundle.size();
  return total;
}

size_t EstimateRuleRowBytes(const WorkloadProfileRuleRow& r) {
  // Fixed widths: time_ (8) + is_subtract (1) + Arrow string offsets (~56).
  size_t total = 65;
  total += r.profile_ns.size() + r.profile_name.size() + r.container_name.size() +
           r.surface.size() + r.match_mode.size() + r.path.size() + r.args_expr.size() +
           r.fragment_type.size() + r.fragment_class.size() + r.bundle.size() + r.version.size();
  return total;
}

void ExtractSectionRules(const rapidjson::Value& section, bool is_subtract,
                         const WorkloadProfileRow& meta, std::string_view rule_container_name,
                         std::vector<WorkloadProfileRuleRow>* out) {
  if (!section.IsObject()) {
    return;
  }

  auto make_base_rule = [&](std::string surface, std::string match_mode, std::string path,
                            std::string args_expr) {
    if (path.empty()) {
      return;
    }
    WorkloadProfileRuleRow row;
    row.time_ns = meta.time_ns;
    row.profile_ns = meta.profile_ns;
    row.profile_name = meta.profile_name;
    row.container_name = std::string(rule_container_name);
    row.surface = std::move(surface);
    row.match_mode = std::move(match_mode);
    row.path = std::move(path);
    row.args_expr = std::move(args_expr);
    row.is_subtract = is_subtract;
    row.fragment_type = meta.fragment_type;
    row.fragment_class = meta.fragment_class;
    row.bundle = meta.bundle;
    row.version = meta.version;
    out->push_back(std::move(row));
  };

  // 1. execs
  auto execs_it = section.FindMember("execs");
  if (execs_it != section.MemberEnd() && execs_it->value.IsArray()) {
    for (const auto& item : execs_it->value.GetArray()) {
      if (!item.IsObject()) {
        continue;
      }
      std::string path = GetStringMember(item, "path");
      std::string args_regex = GetStringMember(item, "argsRegex");
      bool args_required = false;
      auto req_it = item.FindMember("argsRequired");
      if (req_it != item.MemberEnd() && req_it->value.IsBool()) {
        args_required = req_it->value.GetBool();
      }

      std::vector<std::string> args;
      auto args_it = item.FindMember("args");
      if (args_it != item.MemberEnd() && args_it->value.IsArray()) {
        for (const auto& a : args_it->value.GetArray()) {
          if (a.IsString()) {
            args.emplace_back(a.GetString(), a.GetStringLength());
          }
        }
      }

      if (!args_regex.empty()) {
        make_base_rule("exec", "regex", std::move(path), std::move(args_regex));
      } else if (!args.empty()) {
        bool has_dyn_arg = false;
        for (const auto& a : args) {
          if (a.find(kDynamicToken) != std::string::npos) {
            has_dyn_arg = true;
            break;
          }
        }
        if (has_dyn_arg) {
          make_base_rule("exec", "glob-regex", std::move(path), ArgvPatternToRegex(args));
        } else {
          std::vector<std::string> escaped;
          escaped.reserve(args.size());
          for (const auto& a : args) {
            escaped.push_back(EscapeExactArgToken(a));
          }
          std::string mode = HasWildcard(path) ? "glob-regex" : "exact";
          make_base_rule("exec", std::move(mode), std::move(path), absl::StrJoin(escaped, " "));
        }
      } else if (args_required) {
        make_base_rule("exec", "regex", std::move(path), R"(\A\z)");
      } else {
        std::string mode = HasWildcard(path) ? "glob-regex" : "exact";
        make_base_rule("exec", std::move(mode), std::move(path), "");
      }
    }
  }

  // 2. opens
  auto opens_it = section.FindMember("opens");
  if (opens_it != section.MemberEnd() && opens_it->value.IsArray()) {
    for (const auto& item : opens_it->value.GetArray()) {
      if (!item.IsObject()) {
        continue;
      }
      std::string path = GetStringMember(item, "path");
      std::vector<std::string> flags;
      auto flags_it = item.FindMember("flags");
      if (flags_it != item.MemberEnd() && flags_it->value.IsArray()) {
        for (const auto& f : flags_it->value.GetArray()) {
          if (f.IsString()) {
            flags.emplace_back(f.GetString(), f.GetStringLength());
          }
        }
      }
      std::string mode = HasWildcard(path) ? "glob-regex" : "exact";
      make_base_rule("open", std::move(mode), std::move(path), absl::StrJoin(flags, ","));
    }
  }

  // 3. capabilities
  auto caps_it = section.FindMember("capabilities");
  if (caps_it != section.MemberEnd() && caps_it->value.IsArray()) {
    for (const auto& c : caps_it->value.GetArray()) {
      if (c.IsString()) {
        std::string cap(c.GetString(), c.GetStringLength());
        std::string mode = (cap == "*") ? "glob-regex" : "exact";
        make_base_rule("capability", std::move(mode), std::move(cap), "");
      }
    }
  }

  // 4. syscalls
  auto sc_it = section.FindMember("syscalls");
  if (sc_it != section.MemberEnd() && sc_it->value.IsArray()) {
    for (const auto& s : sc_it->value.GetArray()) {
      if (s.IsString()) {
        std::string sc(s.GetString(), s.GetStringLength());
        std::string mode = (sc == "*") ? "glob-regex" : "exact";
        make_base_rule("syscall", std::move(mode), std::move(sc), "");
      }
    }
  }

  // 5. endpoints
  auto ep_it = section.FindMember("endpoints");
  if (ep_it != section.MemberEnd() && ep_it->value.IsArray()) {
    for (const auto& item : ep_it->value.GetArray()) {
      if (!item.IsObject()) {
        continue;
      }
      std::string ep = GetStringMember(item, "endpoint");
      std::vector<std::string> methods;
      auto m_it = item.FindMember("methods");
      if (m_it != item.MemberEnd() && m_it->value.IsArray()) {
        for (const auto& m : m_it->value.GetArray()) {
          if (m.IsString()) {
            methods.emplace_back(m.GetString(), m.GetStringLength());
          }
        }
      }
      std::string mode = HasWildcard(ep) ? "glob-regex" : "exact";
      make_base_rule("endpoint", std::move(mode), std::move(ep), absl::StrJoin(methods, ","));
    }
  }

  // 6. egress / ingress
  for (const char* dir_field : {"egress", "ingress"}) {
    auto net_it = section.FindMember(dir_field);
    if (net_it == section.MemberEnd() || !net_it->value.IsArray()) {
      continue;
    }
    for (const auto& item : net_it->value.GetArray()) {
      if (!item.IsObject()) {
        continue;
      }
      std::vector<std::string> ports;
      auto ports_it = item.FindMember("ports");
      if (ports_it != item.MemberEnd() && ports_it->value.IsArray()) {
        for (const auto& p : ports_it->value.GetArray()) {
          if (!p.IsObject()) {
            continue;
          }
          std::string proto = GetStringMember(p, "protocol");
          auto port_num_it = p.FindMember("port");
          if (port_num_it != p.MemberEnd() && port_num_it->value.IsInt()) {
            if (!proto.empty()) {
              ports.push_back(absl::StrCat(proto, ":", port_num_it->value.GetInt()));
            } else {
              ports.push_back(absl::StrCat(port_num_it->value.GetInt()));
            }
          }
        }
      }
      std::string ports_expr = absl::StrJoin(ports, ",");

      bool emitted_any = false;
      auto dns_names_it = item.FindMember("dnsNames");
      if (dns_names_it != item.MemberEnd() && dns_names_it->value.IsArray()) {
        for (const auto& dn : dns_names_it->value.GetArray()) {
          if (dn.IsString() && dn.GetStringLength() > 0) {
            std::string dns_val(dn.GetString(), dn.GetStringLength());
            std::string mode = HasWildcard(dns_val) ? "glob-regex" : "exact";
            make_base_rule("dns", std::move(mode), std::move(dns_val), ports_expr);
            emitted_any = true;
          }
        }
      }
      std::string single_dns = GetStringMember(item, "dns");
      if (!emitted_any && !single_dns.empty()) {
        std::string mode = HasWildcard(single_dns) ? "glob-regex" : "exact";
        make_base_rule("dns", std::move(mode), std::move(single_dns), ports_expr);
        emitted_any = true;
      }

      std::string single_ip = GetStringMember(item, "ipAddress");
      if (!single_ip.empty()) {
        std::string mode = (HasWildcard(single_ip) || single_ip.find('/') != std::string::npos)
                               ? "glob-regex"
                               : "exact";
        make_base_rule(dir_field, std::move(mode), std::move(single_ip), ports_expr);
        emitted_any = true;
      }
      auto ips_it = item.FindMember("ipAddresses");
      if (ips_it != item.MemberEnd() && ips_it->value.IsArray()) {
        for (const auto& ip_v : ips_it->value.GetArray()) {
          if (ip_v.IsString() && ip_v.GetStringLength() > 0) {
            std::string ip_str(ip_v.GetString(), ip_v.GetStringLength());
            std::string mode = (HasWildcard(ip_str) || ip_str.find('/') != std::string::npos)
                                   ? "glob-regex"
                                   : "exact";
            make_base_rule(dir_field, std::move(mode), std::move(ip_str), ports_expr);
            emitted_any = true;
          }
        }
      }

      if (!emitted_any) {
        std::string svc_ns = GetStringMember(item, "serviceRefNamespace");
        std::string svc_name = GetStringMember(item, "serviceRefName");
        std::string target = !svc_name.empty() ? absl::StrCat(svc_ns, "/", svc_name)
                                               : GetStringMember(item, "identifier");
        if (!target.empty()) {
          make_base_rule(dir_field, "exact", std::move(target), ports_expr);
        }
      }
    }
  }
}

}  // namespace

WorkloadProfileStoreConfig WorkloadProfileStoreConfig::FromEnv() {
  WorkloadProfileStoreConfig cfg;
  cfg.profiles_table_name =
      EnvOrDefault("PL_KELVIN_PROFILES_TABLE", kDefaultWorkloadProfilesTableName);
  cfg.rules_table_name =
      EnvOrDefault("PL_KELVIN_PROFILE_RULES_TABLE", kDefaultWorkloadProfileRulesTableName);
  cfg.role_annotation = EnvOrDefault("PL_WORKLOAD_PROFILE_ROLE_ANNOTATION", "profile-role");
  cfg.exclude_role = EnvOrDefault("PL_WORKLOAD_PROFILE_EXCLUDE_ROLE", "");
  cfg.binding_key = EnvOrDefault("PL_WORKLOAD_PROFILE_BINDING_KEY", "runtime-profile");
  return cfg;
}

table_store::schema::Relation WorkloadProfileStore::ProfilesRelation() {
  return table_store::schema::Relation(
      {
          types::DataType::TIME64NS,
          types::DataType::STRING,
          types::DataType::STRING,
          types::DataType::STRING,
          types::DataType::STRING,
          types::DataType::STRING,
          types::DataType::STRING,
          types::DataType::STRING,
          types::DataType::STRING,
          types::DataType::STRING,
          types::DataType::STRING,
          types::DataType::STRING,
          types::DataType::INT64,
          types::DataType::STRING,
          types::DataType::INT64,
          types::DataType::STRING,
          types::DataType::STRING,
          types::DataType::STRING,
          types::DataType::STRING,
      },
      {
          "time_",
          "profile_ns",
          "profile_name",
          "workload_kind",
          "workload_name",
          "subject",
          "managed_by",
          "version",
          "inferred_app_type",
          "ecosystems",
          "labels",
          "annotations",
          "suspicious_subtracted",
          "subtract_summary",
          "byte_size",
          "container_name",
          "fragment_type",
          "fragment_class",
          "bundle",
      },
      {
          "Timestamp of the workload profile update or snapshot.",
          "Namespace of the workload profile.",
          "Name of the workload profile.",
          "Target workload kind (e.g., Deployment, StatefulSet, DaemonSet, Node).",
          "Target workload name.",
          "Profile subject type (container or host).",
          "Management authority annotation.",
          "Profile or fragment version.",
          "Inferred application type metadata.",
          "Detected software ecosystems metadata.",
          "JSON-encoded metadata.labels map.",
          "JSON-encoded metadata.annotations map.",
          "Count of subtracted suspicious entries.",
          "Summary of subtracted suspicious findings.",
          "Raw JSON byte size of the workload profile document.",
          "Target workload container name.",
          "Canonical fragment type (kernel, runtime, container, other).",
          "Canonical fragment class (base, admission, overlay).",
          "Fragment bundle identifier.",
      });
}

table_store::schema::Relation WorkloadProfileStore::RulesRelation() {
  return table_store::schema::Relation(
      {
          types::DataType::TIME64NS,
          types::DataType::STRING,
          types::DataType::STRING,
          types::DataType::STRING,
          types::DataType::STRING,
          types::DataType::STRING,
          types::DataType::STRING,
          types::DataType::STRING,
          types::DataType::BOOLEAN,
          types::DataType::STRING,
          types::DataType::STRING,
          types::DataType::STRING,
          types::DataType::STRING,
      },
      {
          "time_",
          "profile_ns",
          "profile_name",
          "container_name",
          "surface",
          "match_mode",
          "path",
          "args_expr",
          "is_subtract",
          "fragment_type",
          "fragment_class",
          "bundle",
          "version",
      },
      {
          "Timestamp of the parent workload profile.",
          "Namespace of the workload profile.",
          "Name of the workload profile.",
          "Target workload container name.",
          "Rule surface (exec, open, dns, egress, ingress, endpoint, capability, syscall).",
          "Rule match mode (exact, regex, glob-regex).",
          "Target path, DNS pattern, IP/CIDR, endpoint, capability, or syscall.",
          "Argument expression, open flags, HTTP methods, or ports.",
          "True if the rule belongs to a subtract section.",
          "Canonical fragment type (kernel, runtime, container, other).",
          "Canonical fragment class (base, admission, overlay).",
          "Bundle identifier.",
          "Profile or fragment version.",
      });
}

WorkloadProfileStore::WorkloadProfileStore(table_store::TableStore* table_store,
                                           RelationInfoManager* relation_info_manager,
                                           prometheus::Registry* metrics_registry,
                                           WorkloadProfileStoreConfig config)
    : table_store_(table_store),
      relation_info_manager_(relation_info_manager),
      config_(std::move(config)),
      profiles_rel_(ProfilesRelation()),
      rules_rel_(RulesRelation()),
      arrow_bytes_gauge_(
          prometheus::BuildGauge()
              .Name("kelvin_workload_profile_arrow_bytes")
              .Help("Total Arrow bytes stored across Kelvin workload profile tables.")
              .Register(*metrics_registry)
              .Add({})),
      profiles_loaded_gauge_(
          prometheus::BuildGauge()
              .Name("kelvin_workload_profiles_loaded")
              .Help("Current number of workload profiles loaded in Kelvin Arrow tables.")
              .Register(*metrics_registry)
              .Add({})),
      rules_loaded_gauge_(
          prometheus::BuildGauge()
              .Name("kelvin_workload_profile_rules_loaded")
              .Help("Current number of workload profile rules loaded in Kelvin Arrow tables.")
              .Register(*metrics_registry)
              .Add({})),
      profiles_rejected_gauge_(
          prometheus::BuildGauge()
              .Name("kelvin_workload_profiles_rejected")
              .Help("Number of workload profiles currently rejected due to the 64 MB cap.")
              .Register(*metrics_registry)
              .Add({})),
      profiles_rejected_total_counter_(
          prometheus::BuildCounter()
              .Name("kelvin_workload_profiles_rejected_total")
              .Help("Total workload profiles rejected due to 64 MB cap or invalid schema.")
              .Register(*metrics_registry)
              .Add({})) {}

Status WorkloadProfileStore::Init() {
  PX_RETURN_IF_ERROR(RebuildTables());
  if (relation_info_manager_ != nullptr) {
    if (!relation_info_manager_->HasRelation(config_.profiles_table_name)) {
      PX_RETURN_IF_ERROR(relation_info_manager_->AddRelationInfo(
          RelationInfo(config_.profiles_table_name, kWorkloadProfilesTableID,
                       "Singleton Kelvin workload profile metadata snapshot", profiles_rel_)));
    }
    if (!relation_info_manager_->HasRelation(config_.rules_table_name)) {
      PX_RETURN_IF_ERROR(relation_info_manager_->AddRelationInfo(
          RelationInfo(config_.rules_table_name, kWorkloadProfileRulesTableID,
                       "Singleton Kelvin workload profile flattened rules snapshot", rules_rel_)));
    }
  }
  return Status::OK();
}

StatusOr<ParsedWorkloadProfile> WorkloadProfileStore::ParseRuntimeProfileJSON(
    std::string_view raw_json, int64_t fallback_time_ns, const WorkloadProfileStoreConfig& config) {
  rapidjson::Document doc;
  std::string json_copy(raw_json);
  if (doc.Parse(json_copy.c_str()).HasParseError() || !doc.IsObject()) {
    return error::InvalidArgument("Invalid workload profile JSON document.");
  }

  auto meta_it = doc.FindMember("metadata");
  if (meta_it == doc.MemberEnd() || !meta_it->value.IsObject()) {
    return error::InvalidArgument("Workload profile missing metadata object.");
  }
  const auto& meta_obj = meta_it->value;

  std::string name = GetStringMember(meta_obj, "name");
  if (name.empty()) {
    return error::InvalidArgument("Workload profile metadata.name is empty.");
  }
  std::string ns = GetStringMember(meta_obj, "namespace");

  std::map<std::string, std::string> labels_map;
  std::string labels_json = "{}";
  auto labels_it = meta_obj.FindMember("labels");
  if (labels_it != meta_obj.MemberEnd() && labels_it->value.IsObject()) {
    labels_json = SerializeJSONObject(labels_it->value);
    for (auto it = labels_it->value.MemberBegin(); it != labels_it->value.MemberEnd(); ++it) {
      if (it->name.IsString() && it->value.IsString()) {
        labels_map.emplace(std::string(it->name.GetString(), it->name.GetStringLength()),
                           std::string(it->value.GetString(), it->value.GetStringLength()));
      }
    }
  }

  std::map<std::string, std::string> annotations_map;
  std::string annotations_json = "{}";
  auto ann_it = meta_obj.FindMember("annotations");
  if (ann_it != meta_obj.MemberEnd() && ann_it->value.IsObject()) {
    annotations_json = SerializeJSONObject(ann_it->value);
    for (auto it = ann_it->value.MemberBegin(); it != ann_it->value.MemberEnd(); ++it) {
      if (it->name.IsString() && it->value.IsString()) {
        annotations_map.emplace(std::string(it->name.GetString(), it->name.GetStringLength()),
                                std::string(it->value.GetString(), it->value.GetStringLength()));
      }
    }
  }

  std::string subject = GetStringMember(doc, "subject");
  const bool is_host = IsHostMetadata(subject, labels_map, annotations_map);
  if (subject.empty()) {
    subject = LookupMeta(labels_map, annotations_map, "subject");
  }
  if (subject.empty()) {
    subject = LookupMeta(labels_map, annotations_map, "subject-type");
  }
  if (subject.empty()) {
    subject = is_host ? "host" : "container";
  }

  if (!ShouldIncludeProfileMetadata(subject, labels_map, annotations_map, config)) {
    return error::FailedPrecondition("Workload profile excluded by User/host/role filter.");
  }

  if (ns.empty()) {
    ns = LookupByKeyOrSuffix(labels_map, "workload-namespace");
  }

  std::string ts_str = LookupByKeySuffixPattern(annotations_map, "-last-at");
  if (ts_str.empty()) ts_str = LookupByKeyOrSuffix(annotations_map, "last-update");
  if (ts_str.empty()) ts_str = LookupByKeyOrSuffix(annotations_map, "timestamp");
  if (ts_str.empty()) ts_str = LookupByKeyOrSuffix(annotations_map, "report-timestamp");
  if (ts_str.empty()) ts_str = GetStringMember(meta_obj, "creationTimestamp");
  int64_t time_ns = ParseRFC3339OrFallback(ts_str, fallback_time_ns);

  std::string workload_kind = LookupMeta(labels_map, annotations_map, "workload-kind");
  if (workload_kind.empty() && subject == "host") {
    workload_kind = "Node";
  }
  std::string workload_name = LookupMeta(labels_map, annotations_map, "workload-name");
  std::string managed_by = LookupByKeyOrSuffix(annotations_map, "managed-by");
  if (managed_by.empty()) {
    managed_by = LookupByKeyOrSuffix(labels_map, "managed-by");
  }

  std::string version = LookupByKeyOrSuffix(labels_map, "version");
  if (version.empty()) version = LookupByKeySuffixPattern(annotations_map, "-pass");
  if (version.empty()) version = GetStringMember(meta_obj, "resourceVersion");

  std::string inferred_app_type = LookupByKeyOrSuffix(annotations_map, "inferred-app-type");
  if (inferred_app_type.empty()) {
    inferred_app_type = LookupByKeyOrSuffix(labels_map, "inferred-app-type");
  }
  if (inferred_app_type.empty()) {
    inferred_app_type = LookupByKeyOrSuffix(annotations_map, "app-type");
  }
  if (inferred_app_type.empty()) {
    inferred_app_type = LookupByKeyOrSuffix(labels_map, "app-type");
  }

  std::string ecosystems = LookupByKeyOrSuffix(annotations_map, "ecosystems");
  if (ecosystems.empty()) {
    ecosystems = LookupByKeyOrSuffix(labels_map, "ecosystems");
  }

  std::string suspicious_raw = LookupByKeyOrSuffix(annotations_map, "suspicious-subtracted");
  int64_t suspicious_count = CountSuspiciousSubtracted(suspicious_raw);
  std::string subtract_summary = LookupByKeyOrSuffix(annotations_map, "subtract-summary");
  if (subtract_summary.empty()) {
    subtract_summary = suspicious_raw;
  }

  std::string cname = LookupMeta(labels_map, annotations_map, "workload-container-name");
  if (cname.empty()) {
    cname = LookupMeta(labels_map, annotations_map, "container-name");
  }
  auto spec_it = doc.FindMember("spec");
  if (subject == "container" && cname.empty() && spec_it != doc.MemberEnd() &&
      spec_it->value.IsObject()) {
    auto c_it = spec_it->value.FindMember("containers");
    if (c_it != spec_it->value.MemberEnd() && c_it->value.IsArray() &&
        c_it->value.Size() == 1 && c_it->value[0].IsObject()) {
      cname = GetStringMember(c_it->value[0], "name");
    }
  }

  std::string raw_type = LookupMeta(labels_map, annotations_map, "fragment-type");
  std::string raw_class = LookupMeta(labels_map, annotations_map, "fragment-class");
  std::string host_frag = LookupMeta(labels_map, annotations_map, "host-fragment");
  std::string raw_bundle = LookupMeta(labels_map, annotations_map, "bundle");
  std::string bind_val;
  if (!config.binding_key.empty()) {
    bind_val = LookupMeta(labels_map, annotations_map, config.binding_key);
  }

  std::string ftype = ResolveFragmentType(raw_type, raw_class, host_frag, is_host, cname, name);
  std::string fclass = ResolveFragmentClass(raw_class, name);
  std::string bundle =
      ResolveBundle(raw_bundle, is_host, ftype, workload_name, bind_val, cname, name);

  ParsedWorkloadProfile parsed;
  parsed.profile.time_ns = time_ns;
  parsed.profile.profile_ns = std::move(ns);
  parsed.profile.profile_name = std::move(name);
  parsed.profile.workload_kind = std::move(workload_kind);
  parsed.profile.workload_name = std::move(workload_name);
  parsed.profile.subject = std::move(subject);
  parsed.profile.managed_by = std::move(managed_by);
  parsed.profile.version = std::move(version);
  parsed.profile.inferred_app_type = std::move(inferred_app_type);
  parsed.profile.ecosystems = std::move(ecosystems);
  parsed.profile.labels = std::move(labels_json);
  parsed.profile.annotations = std::move(annotations_json);
  parsed.profile.suspicious_subtracted = suspicious_count;
  parsed.profile.subtract_summary = std::move(subtract_summary);
  parsed.profile.byte_size = static_cast<int64_t>(raw_json.size());
  parsed.profile.container_name = std::move(cname);
  parsed.profile.fragment_type = std::move(ftype);
  parsed.profile.fragment_class = std::move(fclass);
  parsed.profile.bundle = std::move(bundle);

  if (spec_it != doc.MemberEnd() && spec_it->value.IsObject()) {
    const auto& spec_obj = spec_it->value;
    ExtractSectionRules(spec_obj, /*is_subtract*/ false, parsed.profile,
                        parsed.profile.container_name, &parsed.rules);
    auto sub_it = spec_obj.FindMember("subtract");
    if (sub_it != spec_obj.MemberEnd() && sub_it->value.IsObject()) {
      ExtractSectionRules(sub_it->value, /*is_subtract*/ true, parsed.profile,
                          parsed.profile.container_name, &parsed.rules);
    }

    for (const char* c_list_name : {"containers", "initContainers", "ephemeralContainers"}) {
      auto c_it = spec_obj.FindMember(c_list_name);
      if (c_it == spec_obj.MemberEnd() || !c_it->value.IsArray()) {
        continue;
      }
      for (const auto& c_obj : c_it->value.GetArray()) {
        if (!c_obj.IsObject()) {
          continue;
        }
        std::string c_name = GetStringMember(c_obj, "name");
        const std::string& eff_cname = !c_name.empty() ? c_name : parsed.profile.container_name;
        ExtractSectionRules(c_obj, /*is_subtract*/ false, parsed.profile, eff_cname, &parsed.rules);
        auto c_sub_it = c_obj.FindMember("subtract");
        if (c_sub_it != c_obj.MemberEnd() && c_sub_it->value.IsObject()) {
          ExtractSectionRules(c_sub_it->value, /*is_subtract*/ true, parsed.profile, eff_cname,
                              &parsed.rules);
        }
      }
    }
  }

  size_t est_bytes = EstimateProfileRowBytes(parsed.profile);
  for (const auto& r : parsed.rules) {
    est_bytes += EstimateRuleRowBytes(r);
  }
  parsed.estimated_arrow_bytes = est_bytes;
  parsed.is_bound = (!parsed.profile.workload_name.empty() || parsed.profile.subject == "host" ||
                     !parsed.profile.bundle.empty() || !bind_val.empty());
  return parsed;
}

Status WorkloadProfileStore::UpsertProfileJSON(std::string_view raw_json) {
  int64_t now_ns = absl::ToUnixNanos(absl::Now());
  auto parsed_or = ParseRuntimeProfileJSON(raw_json, now_ns, config_);
  if (!parsed_or.ok()) {
    if (parsed_or.status().code() != statuspb::FAILED_PRECONDITION) {
      profiles_rejected_total_counter_.Increment();
    }
    return parsed_or.status();
  }
  ParsedWorkloadProfile parsed = parsed_or.ConsumeValueOrDie();
  std::string key = absl::StrCat(parsed.profile.profile_ns, "/", parsed.profile.profile_name);
  cap_rejected_keys_.erase(key);
  active_profiles_[key] = std::move(parsed);
  return RebuildTables();
}

Status WorkloadProfileStore::DeleteProfile(std::string_view ns, std::string_view name) {
  std::string key = absl::StrCat(ns, "/", name);
  auto erased = active_profiles_.erase(key);
  auto cap_erased = cap_rejected_keys_.erase(key);
  auto cb_it = chunk_buffers_.find(key);
  if (cb_it != chunk_buffers_.end()) {
    pending_chunk_bytes_ -= std::min(pending_chunk_bytes_, cb_it->second.total_bytes);
    chunk_buffers_.erase(cb_it);
  }
  if (erased == 0) {
    if (cap_erased > 0) {
      profiles_rejected_ = cap_rejected_keys_.size();
      profiles_rejected_gauge_.Set(static_cast<double>(profiles_rejected_));
    }
    return Status::OK();
  }
  return RebuildTables();
}

Status WorkloadProfileStore::ApplyCompleteUpsert(const std::string& epoch, const std::string& key,
                                                 std::string_view raw_json) {
  int64_t now_ns = absl::ToUnixNanos(absl::Now());
  auto parsed_or = ParseRuntimeProfileJSON(raw_json, now_ns, config_);
  if (!parsed_or.ok()) {
    if (parsed_or.status().code() == statuspb::FAILED_PRECONDITION) {
      if (epoch.empty()) {
        auto erased = active_profiles_.erase(key);
        auto cap_erased = cap_rejected_keys_.erase(key);
        if (erased > 0) {
          return RebuildTables();
        }
        if (cap_erased > 0) {
          profiles_rejected_ = cap_rejected_keys_.size();
          profiles_rejected_gauge_.Set(static_cast<double>(profiles_rejected_));
        }
      }
      return Status::OK();
    }
    profiles_rejected_total_counter_.Increment();
    return parsed_or.status();
  }

  ParsedWorkloadProfile parsed = parsed_or.ConsumeValueOrDie();
  if (!epoch.empty() && epoch == pending_epoch_) {
    staging_profiles_[key] = std::move(parsed);
    return Status::OK();
  }

  cap_rejected_keys_.erase(key);
  active_profiles_[key] = std::move(parsed);
  return RebuildTables();
}

void WorkloadProfileStore::PruneChunkBuffers(std::chrono::steady_clock::time_point now) {
  for (auto it = chunk_buffers_.begin(); it != chunk_buffers_.end();) {
    if (now - it->second.last_updated > kChunkBufferTTL) {
      pending_chunk_bytes_ -= std::min(pending_chunk_bytes_, it->second.total_bytes);
      chunk_buffers_.erase(it++);
    } else {
      ++it;
    }
  }
  while (chunk_buffers_.size() > kMaxPendingChunkKeys ||
         pending_chunk_bytes_ > kMaxPendingChunkBytes) {
    auto oldest = chunk_buffers_.begin();
    for (auto it = chunk_buffers_.begin(); it != chunk_buffers_.end(); ++it) {
      if (it->second.last_updated < oldest->second.last_updated) {
        oldest = it;
      }
    }
    if (oldest == chunk_buffers_.end()) {
      pending_chunk_bytes_ = 0;
      break;
    }
    pending_chunk_bytes_ -= std::min(pending_chunk_bytes_, oldest->second.total_bytes);
    chunk_buffers_.erase(oldest);
  }
}

Status WorkloadProfileStore::HandleChunkedUpsert(const std::string& epoch, const std::string& ns,
                                                 const std::string& name, const std::string& rv,
                                                 size_t chunk_idx, size_t chunk_count,
                                                 std::string_view data) {
  std::string key = absl::StrCat(ns, "/", name);
  if (chunk_count <= 1) {
    return ApplyCompleteUpsert(epoch, key, data);
  }
  if (chunk_idx >= chunk_count || chunk_count > 512) {
    return error::InvalidArgument("Invalid workload profile chunk parameters.");
  }
  if (data.size() > kMaxPendingChunkBytes) {
    return error::InvalidArgument("Workload profile chunk exceeds pending buffer limit.");
  }

  auto now = std::chrono::steady_clock::now();
  PruneChunkBuffers(now);

  // If inserting a new key would exceed kMaxPendingChunkKeys, evict oldest first.
  auto existing_it = chunk_buffers_.find(key);
  if (existing_it == chunk_buffers_.end() && chunk_buffers_.size() >= kMaxPendingChunkKeys) {
    auto oldest = chunk_buffers_.begin();
    for (auto it = chunk_buffers_.begin(); it != chunk_buffers_.end(); ++it) {
      if (it->second.last_updated < oldest->second.last_updated) {
        oldest = it;
      }
    }
    if (oldest != chunk_buffers_.end()) {
      pending_chunk_bytes_ -= std::min(pending_chunk_bytes_, oldest->second.total_bytes);
      chunk_buffers_.erase(oldest);
    }
  }

  auto& buf = chunk_buffers_[key];
  if (buf.chunk_count != chunk_count || buf.rv != rv || buf.epoch != epoch) {
    pending_chunk_bytes_ -= std::min(pending_chunk_bytes_, buf.total_bytes);
    buf.epoch = epoch;
    buf.rv = rv;
    buf.chunk_count = chunk_count;
    buf.received = 0;
    buf.total_bytes = 0;
    buf.chunks.assign(chunk_count, "");
  }
  if (buf.chunks[chunk_idx].empty()) {
    ++buf.received;
  } else {
    size_t old_sz = buf.chunks[chunk_idx].size();
    buf.total_bytes -= std::min(buf.total_bytes, old_sz);
    pending_chunk_bytes_ -= std::min(pending_chunk_bytes_, old_sz);
  }
  buf.chunks[chunk_idx].assign(data.data(), data.size());
  buf.total_bytes += data.size();
  pending_chunk_bytes_ += data.size();
  buf.last_updated = now;

  if (buf.received == chunk_count) {
    std::string combined = absl::StrJoin(buf.chunks, "");
    pending_chunk_bytes_ -= std::min(pending_chunk_bytes_, buf.total_bytes);
    chunk_buffers_.erase(key);
    return ApplyCompleteUpsert(epoch, key, combined);
  }
  if (pending_chunk_bytes_ > kMaxPendingChunkBytes) {
    PruneChunkBuffers(now);
  }
  return Status::OK();
}

Status WorkloadProfileStore::HandleSyncEnvelope(std::string_view envelope_json) {
  rapidjson::Document doc;
  std::string raw(envelope_json);
  if (doc.Parse(raw.c_str()).HasParseError() || !doc.IsObject()) {
    return error::InvalidArgument("Malformed workload profile sync envelope JSON.");
  }
  std::string type = GetStringMember(doc, "type");
  if (type == "snapshot_begin") {
    pending_epoch_ = GetStringMember(doc, "epoch");
    staging_profiles_.clear();
    chunk_buffers_.clear();
    pending_chunk_bytes_ = 0;
    return Status::OK();
  }
  if (type == "snapshot_end") {
    chunk_buffers_.clear();
    pending_chunk_bytes_ = 0;
    std::string epoch = GetStringMember(doc, "epoch");
    if (!pending_epoch_.empty() && epoch == pending_epoch_) {
      active_profiles_ = std::move(staging_profiles_);
      staging_profiles_.clear();
      pending_epoch_.clear();
      cap_rejected_keys_.clear();
      initial_sync_complete_ = true;
      return RebuildTables();
    }
    return Status::OK();
  }
  if (type == "upsert") {
    std::string epoch = GetStringMember(doc, "epoch");
    std::string ns = GetStringMember(doc, "ns");
    std::string name = GetStringMember(doc, "name");
    std::string rv = GetStringMember(doc, "rv");
    std::string data = GetStringMember(doc, "data");
    size_t chunk_idx = 0;
    size_t chunk_count = 1;
    auto idx_it = doc.FindMember("chunk_idx");
    if (idx_it != doc.MemberEnd() && idx_it->value.IsUint64()) {
      chunk_idx = static_cast<size_t>(idx_it->value.GetUint64());
    }
    auto cnt_it = doc.FindMember("chunk_count");
    if (cnt_it != doc.MemberEnd() && cnt_it->value.IsUint64()) {
      chunk_count = static_cast<size_t>(cnt_it->value.GetUint64());
    }
    return HandleChunkedUpsert(epoch, ns, name, rv, chunk_idx, chunk_count, data);
  }
  if (type == "delete") {
    std::string ns = GetStringMember(doc, "ns");
    std::string name = GetStringMember(doc, "name");
    return DeleteProfile(ns, name);
  }
  return error::InvalidArgument("Unknown workload profile sync envelope type: $0", type);
}

Status WorkloadProfileStore::RebuildTables() {
  // Rank candidates for admission under the 64 MB budget:
  // 1) Bound profiles before non-bound profiles,
  // 2) Smaller Arrow byte footprint before larger (so largest / non-bound profiles are shed first),
  // 3) Deterministic (profile_ns, profile_name) tie-breaker.
  std::vector<const ParsedWorkloadProfile*> candidates;
  candidates.reserve(active_profiles_.size());
  for (const auto& [_, prof] : active_profiles_) {
    candidates.push_back(&prof);
  }
  std::sort(candidates.begin(), candidates.end(),
            [](const ParsedWorkloadProfile* a, const ParsedWorkloadProfile* b) {
              if (a->is_bound != b->is_bound) {
                return a->is_bound > b->is_bound;
              }
              if (a->estimated_arrow_bytes != b->estimated_arrow_bytes) {
                return a->estimated_arrow_bytes < b->estimated_arrow_bytes;
              }
              if (a->profile.profile_ns != b->profile.profile_ns) {
                return a->profile.profile_ns < b->profile.profile_ns;
              }
              return a->profile.profile_name < b->profile.profile_name;
            });

  std::vector<const ParsedWorkloadProfile*> admitted;
  admitted.reserve(candidates.size());
  size_t est_used = 0;
  size_t rejected_now = 0;
  for (const ParsedWorkloadProfile* cand : candidates) {
    if (est_used + cand->estimated_arrow_bytes <= config_.max_arrow_bytes) {
      admitted.push_back(cand);
      est_used += cand->estimated_arrow_bytes;
    } else {
      ++rejected_now;
    }
  }

  auto build_tables = [&](const std::vector<const ParsedWorkloadProfile*>& selected,
                          std::shared_ptr<table_store::Table>* out_profiles,
                          std::shared_ptr<table_store::Table>* out_rules,
                          size_t* out_rule_count) -> Status {
    std::vector<const ParsedWorkloadProfile*> time_sorted = selected;
    std::sort(time_sorted.begin(), time_sorted.end(),
              [](const ParsedWorkloadProfile* a, const ParsedWorkloadProfile* b) {
                if (a->profile.time_ns != b->profile.time_ns) {
                  return a->profile.time_ns < b->profile.time_ns;
                }
                if (a->profile.profile_ns != b->profile.profile_ns) {
                  return a->profile.profile_ns < b->profile.profile_ns;
                }
                return a->profile.profile_name < b->profile.profile_name;
              });

    auto prof_table = std::make_shared<table_store::Table>(config_.profiles_table_name,
                                                           profiles_rel_, config_.max_arrow_bytes);
    auto rules_table = std::make_shared<table_store::Table>(config_.rules_table_name, rules_rel_,
                                                            config_.max_arrow_bytes);

    for (size_t offset = 0; offset < time_sorted.size(); offset += kBatchChunkRows) {
      size_t count = std::min(kBatchChunkRows, time_sorted.size() - offset);
      auto batch = std::make_unique<types::ColumnWrapperRecordBatch>();
      auto c_time = std::make_shared<types::Time64NSValueColumnWrapper>(count);
      auto c_ns = std::make_shared<types::StringValueColumnWrapper>(count);
      auto c_name = std::make_shared<types::StringValueColumnWrapper>(count);
      auto c_wkind = std::make_shared<types::StringValueColumnWrapper>(count);
      auto c_wname = std::make_shared<types::StringValueColumnWrapper>(count);
      auto c_subj = std::make_shared<types::StringValueColumnWrapper>(count);
      auto c_mgd = std::make_shared<types::StringValueColumnWrapper>(count);
      auto c_ver = std::make_shared<types::StringValueColumnWrapper>(count);
      auto c_app = std::make_shared<types::StringValueColumnWrapper>(count);
      auto c_eco = std::make_shared<types::StringValueColumnWrapper>(count);
      auto c_lbl = std::make_shared<types::StringValueColumnWrapper>(count);
      auto c_ann = std::make_shared<types::StringValueColumnWrapper>(count);
      auto c_susp = std::make_shared<types::Int64ValueColumnWrapper>(count);
      auto c_subsum = std::make_shared<types::StringValueColumnWrapper>(count);
      auto c_bsize = std::make_shared<types::Int64ValueColumnWrapper>(count);
      auto c_cname = std::make_shared<types::StringValueColumnWrapper>(count);
      auto c_ftype = std::make_shared<types::StringValueColumnWrapper>(count);
      auto c_fcls = std::make_shared<types::StringValueColumnWrapper>(count);
      auto c_bndl = std::make_shared<types::StringValueColumnWrapper>(count);
      c_time->Clear();
      c_ns->Clear();
      c_name->Clear();
      c_wkind->Clear();
      c_wname->Clear();
      c_subj->Clear();
      c_mgd->Clear();
      c_ver->Clear();
      c_app->Clear();
      c_eco->Clear();
      c_lbl->Clear();
      c_ann->Clear();
      c_susp->Clear();
      c_subsum->Clear();
      c_bsize->Clear();
      c_cname->Clear();
      c_ftype->Clear();
      c_fcls->Clear();
      c_bndl->Clear();

      for (size_t i = 0; i < count; ++i) {
        const auto& p = time_sorted[offset + i]->profile;
        c_time->Append(types::Time64NSValue(p.time_ns));
        c_ns->Append(std::string(p.profile_ns));
        c_name->Append(std::string(p.profile_name));
        c_wkind->Append(std::string(p.workload_kind));
        c_wname->Append(std::string(p.workload_name));
        c_subj->Append(std::string(p.subject));
        c_mgd->Append(std::string(p.managed_by));
        c_ver->Append(std::string(p.version));
        c_app->Append(std::string(p.inferred_app_type));
        c_eco->Append(std::string(p.ecosystems));
        c_lbl->Append(std::string(p.labels));
        c_ann->Append(std::string(p.annotations));
        c_susp->Append(types::Int64Value(p.suspicious_subtracted));
        c_subsum->Append(std::string(p.subtract_summary));
        c_bsize->Append(types::Int64Value(p.byte_size));
        c_cname->Append(std::string(p.container_name));
        c_ftype->Append(std::string(p.fragment_type));
        c_fcls->Append(std::string(p.fragment_class));
        c_bndl->Append(std::string(p.bundle));
      }

      batch->push_back(c_time);
      batch->push_back(c_ns);
      batch->push_back(c_name);
      batch->push_back(c_wkind);
      batch->push_back(c_wname);
      batch->push_back(c_subj);
      batch->push_back(c_mgd);
      batch->push_back(c_ver);
      batch->push_back(c_app);
      batch->push_back(c_eco);
      batch->push_back(c_lbl);
      batch->push_back(c_ann);
      batch->push_back(c_susp);
      batch->push_back(c_subsum);
      batch->push_back(c_bsize);
      batch->push_back(c_cname);
      batch->push_back(c_ftype);
      batch->push_back(c_fcls);
      batch->push_back(c_bndl);
      PX_RETURN_IF_ERROR(prof_table->TransferRecordBatch(std::move(batch)));
    }

    std::vector<const WorkloadProfileRuleRow*> all_rules;
    for (const ParsedWorkloadProfile* prof : time_sorted) {
      for (const auto& r : prof->rules) {
        all_rules.push_back(&r);
      }
    }
    *out_rule_count = all_rules.size();

    for (size_t offset = 0; offset < all_rules.size(); offset += kBatchChunkRows) {
      size_t count = std::min(kBatchChunkRows, all_rules.size() - offset);
      auto batch = std::make_unique<types::ColumnWrapperRecordBatch>();
      auto c_time = std::make_shared<types::Time64NSValueColumnWrapper>(count);
      auto c_ns = std::make_shared<types::StringValueColumnWrapper>(count);
      auto c_name = std::make_shared<types::StringValueColumnWrapper>(count);
      auto c_cname = std::make_shared<types::StringValueColumnWrapper>(count);
      auto c_surf = std::make_shared<types::StringValueColumnWrapper>(count);
      auto c_mode = std::make_shared<types::StringValueColumnWrapper>(count);
      auto c_path = std::make_shared<types::StringValueColumnWrapper>(count);
      auto c_args = std::make_shared<types::StringValueColumnWrapper>(count);
      auto c_sub = std::make_shared<types::BoolValueColumnWrapper>(count);
      auto c_ftype = std::make_shared<types::StringValueColumnWrapper>(count);
      auto c_fcls = std::make_shared<types::StringValueColumnWrapper>(count);
      auto c_bndl = std::make_shared<types::StringValueColumnWrapper>(count);
      auto c_ver = std::make_shared<types::StringValueColumnWrapper>(count);
      c_time->Clear();
      c_ns->Clear();
      c_name->Clear();
      c_cname->Clear();
      c_surf->Clear();
      c_mode->Clear();
      c_path->Clear();
      c_args->Clear();
      c_sub->Clear();
      c_ftype->Clear();
      c_fcls->Clear();
      c_bndl->Clear();
      c_ver->Clear();

      for (size_t i = 0; i < count; ++i) {
        const auto& r = *all_rules[offset + i];
        c_time->Append(types::Time64NSValue(r.time_ns));
        c_ns->Append(std::string(r.profile_ns));
        c_name->Append(std::string(r.profile_name));
        c_cname->Append(std::string(r.container_name));
        c_surf->Append(std::string(r.surface));
        c_mode->Append(std::string(r.match_mode));
        c_path->Append(std::string(r.path));
        c_args->Append(std::string(r.args_expr));
        c_sub->Append(types::BoolValue(r.is_subtract));
        c_ftype->Append(std::string(r.fragment_type));
        c_fcls->Append(std::string(r.fragment_class));
        c_bndl->Append(std::string(r.bundle));
        c_ver->Append(std::string(r.version));
      }

      batch->push_back(c_time);
      batch->push_back(c_ns);
      batch->push_back(c_name);
      batch->push_back(c_cname);
      batch->push_back(c_surf);
      batch->push_back(c_mode);
      batch->push_back(c_path);
      batch->push_back(c_args);
      batch->push_back(c_sub);
      batch->push_back(c_ftype);
      batch->push_back(c_fcls);
      batch->push_back(c_bndl);
      batch->push_back(c_ver);
      PX_RETURN_IF_ERROR(rules_table->TransferRecordBatch(std::move(batch)));
    }

    PX_RETURN_IF_ERROR(prof_table->CompactHotToCold(arrow::default_memory_pool()));
    PX_RETURN_IF_ERROR(rules_table->CompactHotToCold(arrow::default_memory_pool()));
    *out_profiles = std::move(prof_table);
    *out_rules = std::move(rules_table);
    return Status::OK();
  };

  std::shared_ptr<table_store::Table> prof_table;
  std::shared_ptr<table_store::Table> rules_table;
  size_t rule_count = 0;
  PX_RETURN_IF_ERROR(build_tables(admitted, &prof_table, &rules_table, &rule_count));

  // Enforce strict actual Arrow byte cap in case Arrow buffer alignment exceeded the estimate.
  // Evict enough trailing profiles in a single pass before rebuilding the Arrow tables.
  size_t actual_bytes =
      static_cast<size_t>(prof_table->GetTableStats().bytes + rules_table->GetTableStats().bytes);
  while (actual_bytes > config_.max_arrow_bytes && !admitted.empty()) {
    size_t excess = actual_bytes - config_.max_arrow_bytes;
    size_t evicted_est = 0;
    while (!admitted.empty() && evicted_est < excess) {
      evicted_est += admitted.back()->estimated_arrow_bytes;
      admitted.pop_back();
      ++rejected_now;
    }
    PX_RETURN_IF_ERROR(build_tables(admitted, &prof_table, &rules_table, &rule_count));
    actual_bytes =
        static_cast<size_t>(prof_table->GetTableStats().bytes + rules_table->GetTableStats().bytes);
  }

  if (rejected_now > 0) {
    absl::flat_hash_set<std::string> keep_keys;
    keep_keys.reserve(admitted.size());
    for (const ParsedWorkloadProfile* kept : admitted) {
      keep_keys.insert(absl::StrCat(kept->profile.profile_ns, "/", kept->profile.profile_name));
    }
    size_t newly_evicted = 0;
    for (auto it = active_profiles_.begin(); it != active_profiles_.end();) {
      if (!keep_keys.contains(it->first)) {
        if (cap_rejected_keys_.insert(it->first).second) {
          ++newly_evicted;
        }
        it = active_profiles_.erase(it);
      } else {
        ++it;
      }
    }
    if (newly_evicted > 0) {
      profiles_rejected_total_counter_.Increment(static_cast<double>(newly_evicted));
    }
  }

  // Atomically swap both snapshot tables in TableStore.
  table_store_->AddTable(prof_table, config_.profiles_table_name, kWorkloadProfilesTableID);
  table_store_->AddTable(rules_table, config_.rules_table_name, kWorkloadProfileRulesTableID);

  current_arrow_bytes_ = actual_bytes;
  profiles_loaded_ = admitted.size();
  rules_loaded_ = rule_count;
  profiles_rejected_ = cap_rejected_keys_.size();

  arrow_bytes_gauge_.Set(static_cast<double>(current_arrow_bytes_));
  profiles_loaded_gauge_.Set(static_cast<double>(profiles_loaded_));
  rules_loaded_gauge_.Set(static_cast<double>(rules_loaded_));
  profiles_rejected_gauge_.Set(static_cast<double>(profiles_rejected_));
  return Status::OK();
}

}  // namespace agent
}  // namespace vizier
}  // namespace px
