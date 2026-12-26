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

#pragma once

#include <cstddef>
#include <string>
#include <string_view>

#include "src/carnot/udf/registry.h"
#include "src/shared/types/types.h"

namespace px {
namespace carnot {
namespace builtins {

/**
 * Evaluates a dynamic workload profile rule against a live runtime observation.
 *
 * Exposed publicly for direct unit testing as well as through RuleMatchUDF (px.rule_match).
 */
bool EvaluateRuleMatch(std::string_view surface, std::string_view match_mode, std::string_view path,
                       std::string_view args_expr, std::string_view live_path,
                       std::string_view live_args);

/**
 * Returns the number of regex compilations performed on the calling thread (for cache tests).
 */
size_t RuleMatchRegexCompileCountForTesting();

class RuleMatchUDF : public udf::ScalarUDF {
 public:
  types::BoolValue Exec(FunctionContext*, types::StringValue surface, types::StringValue match_mode,
                        types::StringValue path, types::StringValue args_expr,
                        types::StringValue live_path, types::StringValue live_args) {
    return EvaluateRuleMatch(surface, match_mode, path, args_expr, live_path, live_args);
  }

  static udf::ScalarUDFDocBuilder Doc() {
    return udf::ScalarUDFDocBuilder(
               "Matches a runtime event against a dynamic workload profile rule.")
        .Details(
            "Evaluates whether a live observation (live_path, live_args) matches a profile rule "
            "(surface, match_mode, path, args_expr). Supports exact, regex, and glob-regex "
            "modes with LRU-cached RE2 compilation, auto-anchoring (\\A(?:...)\\z), \\x00 "
            "argument-boundary semantics, exact shebang paths, and fail-closed invalid patterns.")
        .Example(
            "df.matched = px.rule_match(df.surface, df.match_mode, df.path, df.args_expr, "
            "df.exe_path, df.cmdline)")
        .Arg("surface",
             "Rule surface (exec, open, file, dns, egress, ingress, endpoint, "
             "capability, syscall).")
        .Arg("match_mode", "Rule match mode (exact, regex, glob-regex).")
        .Arg("path", "Rule path, DNS pattern, IP/CIDR, endpoint, capability, or syscall.")
        .Arg("args_expr", "Rule argument expression, open flags, HTTP methods, or ports.")
        .Arg("live_path", "Observed runtime path, DNS name, IP, endpoint, capability, or syscall.")
        .Arg("live_args", "Observed runtime arguments (NUL-separated, JSON array, or cmdline).")
        .Returns("True if the live observation matches the rule, false otherwise (fail-closed).");
  }
};

void RegisterRuleMatchOpsOrDie(udf::Registry* registry);

}  // namespace builtins
}  // namespace carnot
}  // namespace px
