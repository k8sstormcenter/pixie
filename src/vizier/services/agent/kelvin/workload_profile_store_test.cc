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

#include <gtest/gtest.h>
#include <prometheus/registry.h>

#include <memory>
#include <string>
#include <vector>

#include <absl/strings/str_cat.h>
#include <absl/strings/substitute.h>

#include "src/common/testing/testing.h"
#include "src/table_store/table/table.h"
#include "src/table_store/table/table_store.h"

namespace px {
namespace vizier {
namespace agent {

namespace {

constexpr char kSyntheticUserProfileJSON[] = R"json({
  "apiVersion": "profiles.example.io/v1beta1",
  "kind": "RuntimeProfile",
  "subject": "container",
  "metadata": {
    "name": "web-frontend-base",
    "namespace": "prod-apps",
    "resourceVersion": "7",
    "creationTimestamp": "2026-12-22T19:00:00Z",
    "labels": {
      "profiles.example.io/bundle": "web-frontend",
      "profiles.example.io/fragment-class": "base",
      "profiles.example.io/subject-type": "container",
      "profiles.example.io/version": "7",
      "profiles.example.io/workload-container-name": "server",
      "profiles.example.io/workload-kind": "Deployment",
      "profiles.example.io/workload-name": "web-frontend",
      "profiles.example.io/workload-namespace": "prod-apps"
    },
    "annotations": {
      "profiles.example.io/reconcile-last-at": "2026-12-22T19:05:00Z",
      "profiles.example.io/managed-by": "User",
      "profiles.example.io/inferred-app-type": "http-server",
      "profiles.example.io/ecosystems": "debian,c",
      "profiles.example.io/suspicious-subtracted": "shell-spawn:exec:/*/sh;net-tool:exec:/*/curl"
    }
  },
  "spec": {
    "capabilities": ["CAP_NET_BIND_SERVICE"],
    "execs": [
      {
        "path": "/usr/sbin/httpd",
        "args": ["/usr/sbin/httpd", "-DFOREGROUND"]
      },
      {
        "path": "/usr/bin/cut",
        "argsRegex": "/usr/bin/cut -d\\x20 -f [^ ]*"
      },
      {
        "path": "/usr/bin/seq",
        "args": ["/usr/bin/seq", "⋯", "⋯"]
      }
    ],
    "opens": [
      {
        "path": "/etc/httpd/conf/*",
        "flags": ["O_RDONLY", "O_CLOEXEC"]
      }
    ],
    "subtract": {
      "execs": [
        {
          "path": "/*/sh"
        }
      ],
      "egress": [
        {
          "identifier": "metadata-v4",
          "ipAddress": "169.254.169.254",
          "type": "external"
        },
        {
          "identifier": "metadata-dns",
          "dnsNames": ["metadata.internal."],
          "type": "external"
        }
      ]
    }
  }
})json";

constexpr char kSyntheticHostFragmentJSON[] = R"json({
  "apiVersion": "profiles.example.io/v1beta1",
  "kind": "RuntimeProfile",
  "subject": "host",
  "metadata": {
    "name": "node-worker-kernel",
    "namespace": "kube-system",
    "resourceVersion": "3",
    "creationTimestamp": "2026-12-22T18:00:00Z",
    "labels": {
      "profiles.example.io/host-fragment": "kernel",
      "profiles.example.io/subject-type": "host",
      "profiles.example.io/version": "3",
      "profiles.example.io/workload-kind": "Node",
      "profiles.example.io/workload-name": "worker-1"
    },
    "annotations": {
      "profiles.example.io/spec-version": "0.4.0"
    }
  },
  "spec": {
    "syscalls": ["read", "write"]
  }
})json";

constexpr char kSyntheticExcludedProfileJSON[] = R"json({
  "apiVersion": "profiles.example.io/v1beta1",
  "kind": "RuntimeProfile",
  "subject": "container",
  "metadata": {
    "name": "learned-pod-abc",
    "namespace": "prod-apps",
    "labels": {
      "profiles.example.io/profile-role": "transient-recording",
      "profiles.example.io/subject-type": "container"
    },
    "annotations": {
      "profiles.example.io/status": "ready"
    }
  },
  "spec": {
    "execs": [{"path": "/bin/ls"}]
  }
})json";

size_t CountTableRows(table_store::Table* table) {
  size_t total = 0;
  std::vector<int64_t> cols{0};
  table_store::Table::Cursor cursor(table);
  while (!cursor.Done()) {
    auto rb = cursor.GetNextRowBatch(cols).ConsumeValueOrDie();
    total += static_cast<size_t>(rb->num_rows());
  }
  return total;
}

}  // namespace

TEST(WorkloadProfileStoreTest, ParsesUserAndHostProfilesAndSupportsCustomTableNames) {
  table_store::TableStore ts;
  RelationInfoManager rel_mgr;
  prometheus::Registry registry;

  WorkloadProfileStoreConfig cfg;
  cfg.profiles_table_name = "custom_profiles";
  cfg.rules_table_name = "custom_profile_rules";
  cfg.exclude_role = "transient-recording";

  WorkloadProfileStore store(&ts, &rel_mgr, &registry, cfg);
  ASSERT_OK(store.Init());

  EXPECT_TRUE(rel_mgr.HasRelation("custom_profiles"));
  EXPECT_TRUE(rel_mgr.HasRelation("custom_profile_rules"));
  EXPECT_EQ(store.profiles_loaded(), 0U);
  EXPECT_EQ(store.current_arrow_bytes(), 0U);

  // Profiles matching PL_WORKLOAD_PROFILE_EXCLUDE_ROLE without managed-by=User are skipped.
  EXPECT_NOT_OK(store.UpsertProfileJSON(kSyntheticExcludedProfileJSON));
  EXPECT_EQ(store.profiles_loaded(), 0U);

  // User container profile + host fragment are ingested and flattened into rules.
  ASSERT_OK(store.UpsertProfileJSON(kSyntheticUserProfileJSON));
  ASSERT_OK(store.UpsertProfileJSON(kSyntheticHostFragmentJSON));

  EXPECT_EQ(store.profiles_loaded(), 2U);
  EXPECT_EQ(store.rules_loaded(), 10U);
  EXPECT_GT(store.current_arrow_bytes(), 0U);

  auto prof_table = ts.GetTableShared("custom_profiles");
  auto rules_table = ts.GetTableShared("custom_profile_rules");
  ASSERT_NE(prof_table, nullptr);
  ASSERT_NE(rules_table, nullptr);
  EXPECT_EQ(CountTableRows(prof_table.get()), 2U);
  EXPECT_EQ(CountTableRows(rules_table.get()), 10U);

  ASSERT_OK_AND_ASSIGN(auto parsed, WorkloadProfileStore::ParseRuntimeProfileJSON(
                                        kSyntheticUserProfileJSON, 1, cfg));
  EXPECT_EQ(parsed.profile.profile_ns, "prod-apps");
  EXPECT_EQ(parsed.profile.profile_name, "web-frontend-base");
  EXPECT_EQ(parsed.profile.workload_kind, "Deployment");
  EXPECT_EQ(parsed.profile.workload_name, "web-frontend");
  EXPECT_EQ(parsed.profile.subject, "container");
  EXPECT_EQ(parsed.profile.managed_by, "User");
  EXPECT_EQ(parsed.profile.version, "7");
  EXPECT_EQ(parsed.profile.inferred_app_type, "http-server");
  EXPECT_EQ(parsed.profile.ecosystems, "debian,c");
  EXPECT_EQ(parsed.profile.suspicious_subtracted, 2);
  EXPECT_EQ(parsed.profile.subtract_summary, "shell-spawn:exec:/*/sh;net-tool:exec:/*/curl");
  EXPECT_EQ(parsed.profile.container_name, "server");
  EXPECT_EQ(parsed.profile.fragment_type, "container");
  EXPECT_EQ(parsed.profile.fragment_class, "base");
  EXPECT_EQ(parsed.profile.bundle, "web-frontend");
  ASSERT_FALSE(parsed.rules.empty());
  EXPECT_EQ(parsed.rules[0].container_name, "server");
  EXPECT_EQ(parsed.rules[0].fragment_type, "container");
  EXPECT_EQ(parsed.rules[0].fragment_class, "base");
  EXPECT_EQ(parsed.rules[0].bundle, "web-frontend");

  ASSERT_OK_AND_ASSIGN(auto parsed_host, WorkloadProfileStore::ParseRuntimeProfileJSON(
                                             kSyntheticHostFragmentJSON, 1, cfg));
  EXPECT_EQ(parsed_host.profile.fragment_type, "kernel");
  EXPECT_EQ(parsed_host.profile.fragment_class, "base");
  EXPECT_EQ(parsed_host.profile.bundle, "kernel-worker-1");
  EXPECT_EQ(parsed_host.profile.container_name, "");

  // Delete removes profile and atomically replaces snapshot without leaking old rows.
  ASSERT_OK(store.DeleteProfile("kube-system", "node-worker-kernel"));
  EXPECT_EQ(store.profiles_loaded(), 1U);
  EXPECT_EQ(CountTableRows(ts.GetTableShared("custom_profiles").get()), 1U);
  EXPECT_EQ(CountTableRows(ts.GetTableShared("custom_profile_rules").get()), 8U);
}

TEST(WorkloadProfileStoreTest, ChunkedSnapshotSyncAndHardMemoryCap) {
  table_store::TableStore ts;
  RelationInfoManager rel_mgr;
  prometheus::Registry registry;

  WorkloadProfileStoreConfig cfg;
  cfg.max_arrow_bytes = 6 * 1024;
  WorkloadProfileStore store(&ts, &rel_mgr, &registry, cfg);
  ASSERT_OK(store.Init());

  ASSERT_OK(store.HandleSyncEnvelope(R"({"type":"snapshot_begin","epoch":"ep-1"})"));

  std::string raw(kSyntheticHostFragmentJSON);
  size_t mid = raw.size() / 2;
  auto escape_json = [](std::string_view s) {
    std::string out;
    for (char c : s) {
      if (c == '"') {
        out.append(R"(\")");
      } else if (c == '\\') {
        out.append(R"(\\)");
      } else if (c == '\n') {
        out.append(R"(\n)");
      } else {
        out.push_back(c);
      }
    }
    return out;
  };
  std::string c0 = absl::Substitute(
      R"({"type":"upsert","epoch":"ep-1","ns":"kube-system","name":"node-worker-kernel",)"
      R"("rv":"3","chunk_idx":0,"chunk_count":2,"data":"$0"})",
      escape_json(raw.substr(0, mid)));
  std::string c1 = absl::Substitute(
      R"({"type":"upsert","epoch":"ep-1","ns":"kube-system","name":"node-worker-kernel",)"
      R"("rv":"3","chunk_idx":1,"chunk_count":2,"data":"$0"})",
      escape_json(raw.substr(mid)));
  ASSERT_OK(store.HandleSyncEnvelope(c0));
  ASSERT_OK(store.HandleSyncEnvelope(c1));

  // Stage a large unbound profile that exceeds the 6 KB cap.
  std::string big_execs;
  for (int i = 0; i < 80; ++i) {
    if (i > 0) {
      big_execs.append(",");
    }
    absl::StrAppend(&big_execs, R"({"path":"/usr/bin/tool-)", i, R"(","argsRegex":"tool-)", i,
                    R"( --arg-[0-9]+"})");
  }
  std::string huge_unbound =
      absl::StrCat(R"({"apiVersion":"profiles.example.io/v1beta1","kind":"RuntimeProfile",)"
                   R"("metadata":{"name":"unbound-big","namespace":"default",)"
                   R"("annotations":{"managed-by":"User"}},"spec":{"execs":[)",
                   big_execs, "]}}");
  std::string c_big =
      absl::Substitute(R"({"type":"upsert","epoch":"ep-1","ns":"default","name":"unbound-big",)"
                       R"("rv":"1","chunk_idx":0,"chunk_count":1,"data":"$0"})",
                       escape_json(huge_unbound));
  ASSERT_OK(store.HandleSyncEnvelope(c_big));

  ASSERT_OK(store.HandleSyncEnvelope(R"({"type":"snapshot_end","epoch":"ep-1"})"));

  EXPECT_TRUE(store.initial_sync_complete());
  EXPECT_EQ(store.profiles_loaded(), 1U);
  EXPECT_EQ(store.profiles_rejected(), 1U);
  EXPECT_LE(store.current_arrow_bytes(), cfg.max_arrow_bytes);

  // Subsequent rebuild for another small profile preserves the cap-rejected count until deleted.
  std::string second_host = absl::Substitute(
      R"({"apiVersion":"profiles.example.io/v1beta1","kind":"RuntimeProfile",)"
      R"("subject":"host","metadata":{"name":"node-worker-net","namespace":"kube-system",)"
      R"("resourceVersion":"1","labels":{"profiles.example.io/host-fragment":"net",)"
      R"("profiles.example.io/subject-type":"host"}},"spec":{"syscalls":["socket"]}})");
  ASSERT_OK(store.UpsertProfileJSON(second_host));
  EXPECT_EQ(store.profiles_loaded(), 2U);
  EXPECT_EQ(store.profiles_rejected(), 1U);

  // Deleting the cap-rejected profile clears its rejected entry.
  ASSERT_OK(store.DeleteProfile("default", "unbound-big"));
  EXPECT_EQ(store.profiles_rejected(), 0U);
}

TEST(WorkloadProfileStoreTest, DeltaBeforeSnapshotDoesNotCompleteInitialSync) {
  table_store::TableStore ts;
  RelationInfoManager rel_mgr;
  prometheus::Registry registry;

  WorkloadProfileStore store(&ts, &rel_mgr, &registry);
  ASSERT_OK(store.Init());
  EXPECT_FALSE(store.initial_sync_complete());

  auto escape_json = [](std::string_view s) {
    std::string out;
    for (char c : s) {
      if (c == '"') {
        out.append(R"(\")");
      } else if (c == '\\') {
        out.append(R"(\\)");
      } else if (c == '\n') {
        out.append(R"(\n)");
      } else {
        out.push_back(c);
      }
    }
    return out;
  };

  // A watch delta arriving before any full snapshot must NOT mark initial_sync_complete,
  // so Kelvin continues requesting a full snapshot resync from metadata.
  std::string delta_env =
      absl::Substitute(R"({"type":"upsert","ns":"kube-system","name":"node-worker-kernel",)"
                       R"("rv":"3","chunk_idx":0,"chunk_count":1,"data":"$0"})",
                       escape_json(kSyntheticHostFragmentJSON));
  ASSERT_OK(store.HandleSyncEnvelope(delta_env));
  EXPECT_FALSE(store.initial_sync_complete());

  // Full snapshot_begin .. snapshot_end marks initial_sync_complete = true and populates all rows.
  ASSERT_OK(store.HandleSyncEnvelope(R"({"type":"snapshot_begin","epoch":"ep-full"})"));
  std::string snap_u1 = absl::Substitute(
      R"({"type":"upsert","epoch":"ep-full","ns":"prod-apps","name":"web-frontend-base",)"
      R"("rv":"7","chunk_idx":0,"chunk_count":1,"data":"$0"})",
      escape_json(kSyntheticUserProfileJSON));
  std::string snap_u2 = absl::Substitute(
      R"({"type":"upsert","epoch":"ep-full","ns":"kube-system","name":"node-worker-kernel",)"
      R"("rv":"3","chunk_idx":0,"chunk_count":1,"data":"$0"})",
      escape_json(kSyntheticHostFragmentJSON));
  ASSERT_OK(store.HandleSyncEnvelope(snap_u1));
  ASSERT_OK(store.HandleSyncEnvelope(snap_u2));
  ASSERT_OK(store.HandleSyncEnvelope(R"({"type":"snapshot_end","epoch":"ep-full"})"));

  EXPECT_TRUE(store.initial_sync_complete());
  EXPECT_EQ(store.profiles_loaded(), 2U);
}

TEST(WorkloadProfileStoreTest, OrthogonalFragmentTaxonomyAndLegacyFallbacks) {
  WorkloadProfileStoreConfig cfg;

  // Explicit orthogonal runtime overlay fragment CR without managed-by=User is admitted.
  constexpr char kRuntimeOverlayJSON[] = R"json({
    "apiVersion": "profiles.example.io/v1beta1",
    "kind": "RuntimeProfile",
    "subject": "container",
    "metadata": {
      "name": "runtime-exec",
      "namespace": "prod-apps",
      "labels": {
        "profiles.example.io/fragment-type": "runtime",
        "profiles.example.io/fragment-class": "overlay",
        "profiles.example.io/bundle": "web-frontend-server",
        "profiles.example.io/workload-container-name": "server",
        "profiles.example.io/workload-name": "web-frontend"
      }
    },
    "spec": {
      "execs": [{"path": "/usr/lib/ld-linux.so.2"}]
    }
  })json";
  ASSERT_OK_AND_ASSIGN(auto rt_ov,
                       WorkloadProfileStore::ParseRuntimeProfileJSON(kRuntimeOverlayJSON, 1, cfg));
  EXPECT_EQ(rt_ov.profile.fragment_type, "runtime");
  EXPECT_EQ(rt_ov.profile.fragment_class, "overlay");
  EXPECT_EQ(rt_ov.profile.bundle, "web-frontend-server");
  EXPECT_EQ(rt_ov.profile.container_name, "server");
  ASSERT_EQ(rt_ov.rules.size(), 1U);
  EXPECT_EQ(rt_ov.rules[0].fragment_type, "runtime");
  EXPECT_EQ(rt_ov.rules[0].fragment_class, "overlay");

  // Legacy fragment-class=runtime maps to fragment_type=runtime and fragment_class=base.
  constexpr char kLegacyRuntimeJSON[] = R"json({
    "apiVersion": "profiles.example.io/v1beta1",
    "kind": "RuntimeProfile",
    "subject": "container",
    "metadata": {
      "name": "app-runtime",
      "namespace": "prod-apps",
      "labels": {
        "profiles.example.io/fragment-class": "runtime",
        "profiles.example.io/runtime-profile": "app",
        "profiles.example.io/workload-container-name": "worker.runtime"
      }
    },
    "spec": {
      "opens": [{"path": "/usr/lib/libc.so.6"}]
    }
  })json";
  ASSERT_OK_AND_ASSIGN(auto leg_rt,
                       WorkloadProfileStore::ParseRuntimeProfileJSON(kLegacyRuntimeJSON, 1, cfg));
  EXPECT_EQ(leg_rt.profile.fragment_type, "runtime");
  EXPECT_EQ(leg_rt.profile.fragment_class, "base");
  EXPECT_EQ(leg_rt.profile.bundle, "app-worker.runtime");

  // Host packages fragment maps to fragment_type=other, fragment_class=base.
  constexpr char kHostPackagesJSON[] = R"json({
    "apiVersion": "profiles.example.io/v1beta1",
    "kind": "RuntimeProfile",
    "subject": "host",
    "metadata": {
      "name": "host-packages",
      "labels": {
        "profiles.example.io/host-fragment": "packages",
        "profiles.example.io/subject-type": "host"
      }
    },
    "spec": {
      "opens": [{"path": "/usr/share/zoneinfo/UTC"}]
    }
  })json";
  ASSERT_OK_AND_ASSIGN(auto host_pkg,
                       WorkloadProfileStore::ParseRuntimeProfileJSON(kHostPackagesJSON, 1, cfg));
  EXPECT_EQ(host_pkg.profile.fragment_type, "other");
  EXPECT_EQ(host_pkg.profile.fragment_class, "base");
  EXPECT_EQ(host_pkg.profile.bundle, "other");
}

}  // namespace agent
}  // namespace vizier
}  // namespace px
