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

#include <gtest/gtest.h>

#include <string>

#include "src/carnot/udf/test_utils.h"
#include "src/common/base/base.h"
#include "src/common/testing/testing.h"

namespace px {
namespace carnot {
namespace builtins {

TEST(RuleMatchOps, ExecExactAndShebangPaths) {
  auto tester = udf::UDFTester<RuleMatchUDF>();

  // Exact binary + exact argv.
  tester
      .ForInput("exec", "exact", "/usr/bin/sort", "/usr/bin/sort -V", "/usr/bin/sort",
                "/usr/bin/sort -V")
      .Expect(true);
  tester
      .ForInput("exec", "exact", "/usr/bin/sort", "/usr/bin/sort -V", "/usr/bin/sort",
                "/usr/bin/sort -r")
      .Expect(false);

  // Path-only exec rule (empty args_expr) matches any args on that path.
  tester.ForInput("exec", "exact", "/usr/bin/openssl", "", "/usr/bin/openssl", "openssl version")
      .Expect(true);

  // Exact in-argument space (\x20) with NUL-delimited and flattened cmdline inputs.
  std::string nul_nginx = std::string("/usr/sbin/nginx") + '\0' + "-g" + '\0' + "daemon off;";
  tester
      .ForInput("exec", "exact", "/usr/sbin/nginx", R"(/usr/sbin/nginx -g daemon\x20off;)",
                "/usr/sbin/nginx", nul_nginx)
      .Expect(true);
  tester
      .ForInput("exec", "exact", "/usr/sbin/nginx", R"(/usr/sbin/nginx -g daemon\x20off;)",
                "/usr/sbin/nginx", "/usr/sbin/nginx -g daemon off;")
      .Expect(true);

  // Exact shebang script execution: kernel exe is /usr/bin/dash, argv[0] is script path,
  // or live_path comes from script argv[0].
  tester
      .ForInput("exec", "exact", "/usr/bin/dash", "/entrypoint.d/10-init.sh", "/usr/bin/dash",
                "/entrypoint.d/10-init.sh")
      .Expect(true);
  tester
      .ForInput("exec", "exact", "/usr/bin/dash", "/entrypoint.d/10-init.sh",
                "/entrypoint.d/10-init.sh", "/entrypoint.d/10-init.sh")
      .Expect(true);
  tester
      .ForInput("exec", "regex", "/usr/bin/dash", R"(/entrypoint\.sh( [^ ]*)*)", "/entrypoint.sh",
                "/entrypoint.sh start")
      .Expect(true);
  tester
      .ForInput("exec", "regex", "/usr/bin/dash", R"(/entrypoint\.sh( [^ ]*)*)", "/tmp/other.sh",
                "/entrypoint.sh start")
      .Expect(false);
}

TEST(RuleMatchOps, ExecRegexAnchoringAndNullArgBoundaries) {
  auto tester = udf::UDFTester<RuleMatchUDF>();

  // Anchored full match over joined vector; extra arguments or prefixed argv0 fail.
  tester
      .ForInput("exec", "regex", "/usr/local/bin/redis-server", "redis-server --port [0-9]+",
                "/usr/local/bin/redis-server", "redis-server --port 6379")
      .Expect(true);
  tester
      .ForInput("exec", "regex", "/usr/local/bin/redis-server", "redis-server --port [0-9]+",
                "/usr/local/bin/redis-server", "redis-server --port 6379 --daemonize yes")
      .Expect(false);
  tester
      .ForInput("exec", "regex", "/usr/local/bin/redis-server", "redis-server --port [0-9]+",
                "/usr/local/bin/redis-server", "xredis-server --port 6379")
      .Expect(false);

  // Alternation remains anchored inside \A(?:...)\z.
  tester.ForInput("exec", "regex", "/bin/echo", "a|b", "/bin/echo", "b").Expect(true);
  tester.ForInput("exec", "regex", "/bin/echo", "a|b", "/bin/echo", "ab").Expect(false);

  // Literal space in args_expr is \x00 arg boundary; \x20 is literal space inside one arg.
  std::string two_args("a\0b", 3);
  tester.ForInput("exec", "regex", "/bin/echo", "a b", "/bin/echo", two_args).Expect(true);
  tester.ForInput("exec", "regex", "/bin/echo", "a b", "/bin/echo", R"(["a b"])").Expect(false);
  tester.ForInput("exec", "regex", "/bin/echo", R"(a\x20b)", "/bin/echo", R"(["a b"])")
      .Expect(true);
  tester.ForInput("exec", "regex", "/bin/echo", R"(a\x20b)", "/bin/echo", two_args).Expect(false);

  // [^ ]* matches an entire single argument (including spaces inside it) up to \x00 boundary.
  std::string cut_args = std::string("/usr/bin/cut") + '\0' + "-d " + '\0' + "-f" + '\0' + "1,2";
  tester
      .ForInput("exec", "regex", "/usr/bin/cut", R"(/usr/bin/cut -d\x20 -f [^ ]*)", "/usr/bin/cut",
                cut_args)
      .Expect(true);

  // Dot does not cross newline; negated character class does.
  std::string nl_args("sh\0-c\0id\nwhoami", 15);
  tester.ForInput("exec", "regex", "/bin/sh", "sh -c .*", "/bin/sh", nl_args).Expect(false);
  tester.ForInput("exec", "regex", "/bin/sh", "sh -c [^;]*", "/bin/sh", nl_args).Expect(true);
}

TEST(RuleMatchOps, InvalidRegexAndBreakoutFailClosedAndCacheReused) {
  auto tester = udf::UDFTester<RuleMatchUDF>();

  // Unclosed paren, anchor-breakout attempt "a)|(b", oversized repeat, and >16KB pattern all fail.
  tester.ForInput("exec", "regex", "/bin/sh", "(", "/bin/sh", "(").Expect(false);
  tester.ForInput("exec", "regex", "/bin/sh", "a)|(b", "/bin/sh", "a").Expect(false);
  tester.ForInput("exec", "regex", "/bin/sh", "a{1001}", "/bin/sh", "a").Expect(false);
  std::string huge(16385, 'a');
  tester.ForInput("exec", "regex", "/bin/sh", huge, "/bin/sh", huge).Expect(false);
  tester.ForInput("exec", "unknown_mode", "/bin/sh", ".*", "/bin/sh", "sh").Expect(false);

  // Verify compiled RE2 LRU cache avoids recompiling identical patterns across rows.
  const std::string cached_expr = "app-worker --shard [0-9]+";
  tester
      .ForInput("exec", "regex", "/usr/bin/app", cached_expr, "/usr/bin/app",
                "app-worker --shard 1")
      .Expect(true);
  size_t after_first = RuleMatchRegexCompileCountForTesting();
  for (int i = 0; i < 50; ++i) {
    tester
        .ForInput("exec", "regex", "/usr/bin/app", cached_expr, "/usr/bin/app",
                  "app-worker --shard 42")
        .Expect(true);
  }
  EXPECT_EQ(RuleMatchRegexCompileCountForTesting(), after_first);
}

TEST(RuleMatchOps, PathGlobOpenDnsAndNetworkSurfaces) {
  auto tester = udf::UDFTester<RuleMatchUDF>();

  // Mid-path /*/ matches 0+ segments; trailing /* matches 1+ segments (not directory itself).
  tester.ForInput("exec", "glob-regex", "/*/sh", "", "/bin/sh", "sh -i").Expect(true);
  tester.ForInput("exec", "glob-regex", "/*/sh", "", "/usr/local/bin/sh", "sh").Expect(true);
  tester.ForInput("open", "glob-regex", "/var/log/*", "", "/var/log/syslog", "").Expect(true);
  tester.ForInput("open", "glob-regex", "/var/log/*", "", "/var/log", "").Expect(false);
  tester.ForInput("open", "glob-regex", "/var/log/*", "", "/var/log/", "").Expect(false);
  tester.ForInput("open", "glob-regex", "*", "", "/", "").Expect(true);
  tester.ForInput("open", "glob-regex", "/*", "", "/", "").Expect(false);

  // U+22EF ("\xe2\x8b\xaf") single-segment and segment-affix patterns.
  tester.ForInput("open", "glob-regex", "/proc/⋯/maps", "O_RDONLY", "/proc/1234/maps", "O_RDONLY")
      .Expect(true);
  tester.ForInput("open", "glob-regex", "/proc/⋯/maps", "O_RDONLY", "/proc/1234/maps", "O_WRONLY")
      .Expect(false);
  tester.ForInput("open", "glob-regex", "/proc/⋯/maps", "", "/proc/1/2/maps", "").Expect(false);
  tester.ForInput("open", "glob-regex", "/run/app-⋯.pid", "", "/run/app-99.pid", "").Expect(true);
  tester.ForInput("open", "glob-regex", "/run/app-⋯.pid", "", "/run/app-.pid", "").Expect(false);

  // DNS, IP/CIDR egress, capability, and syscall surfaces.
  tester.ForInput("dns", "glob-regex", "*.svc.cluster.local.", "", "api.svc.cluster.local", "")
      .Expect(true);
  tester.ForInput("dns", "glob-regex", "*.*", "", "singlelabel.", "").Expect(false);
  tester.ForInput("egress", "exact", "169.254.169.254", "", "169.254.169.254", "").Expect(true);
  tester.ForInput("egress", "glob-regex", "10.244.0.0/16", "TCP:443", "10.244.5.9", "TCP:443")
      .Expect(true);
  tester.ForInput("egress", "glob-regex", "10.244.0.0/16", "TCP:443", "10.245.5.9", "TCP:443")
      .Expect(false);
  tester.ForInput("capability", "exact", "CAP_NET_BIND_SERVICE", "", "CAP_NET_BIND_SERVICE", "")
      .Expect(true);
  tester.ForInput("syscall", "glob-regex", "*", "", "ptrace", "").Expect(true);
}

}  // namespace builtins
}  // namespace carnot
}  // namespace px
