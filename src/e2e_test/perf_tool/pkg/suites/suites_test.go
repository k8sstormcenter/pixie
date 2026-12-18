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

package suites

import (
	"os"
	"path/filepath"
	"testing"

	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
)

func TestProcessStormSuite(t *testing.T) {
	suiteFn, ok := ExperimentSuiteRegistry["process-storm"]
	require.True(t, ok, "process-storm suite must be registered")

	exps := suiteFn()
	exp, ok := exps["process-storm/16w"]
	require.True(t, ok, "process-storm/16w experiment must be present")
	require.NotNil(t, exp)

	assert.Contains(t, exp.Tags, "suite/process-storm")
	assert.Contains(t, exp.Tags, "workload/process-storm")

	require.Len(t, exp.WorkloadSpecs, 2)
	assert.Equal(t, "http_loadtest", exp.WorkloadSpecs[0].Name)
	assert.Equal(t, "process-storm", exp.WorkloadSpecs[1].Name)

	require.Len(t, exp.MetricSpecs, 5)

	// Verify TableStoreMetrics (3rd metric spec).
	tableSpec := exp.MetricSpecs[2].GetPxL()
	require.NotNil(t, tableSpec)
	assert.NotEmpty(t, tableSpec.Script)
	outputs := tableSpec.TableOutputs["*"].GetOutputs()
	require.Len(t, outputs, 4)

	expectedTableMetrics := map[string]string{
		"batches_expired": "table_batches_expired",
		"batches_added":   "table_batches_added",
		"bytes_added":     "table_bytes_added",
		"max_table_size":  "table_max_size_bytes",
	}
	for _, out := range outputs {
		sm := out.GetSingleMetric()
		require.NotNil(t, sm)
		assert.Equal(t, "timestamp", sm.TimestampCol)
		assert.Equal(t, []string{"node_name", "pod", "table_name"}, sm.TagCols)
		wantName, exists := expectedTableMetrics[sm.ValueCol]
		require.True(t, exists, "unexpected ValueCol %q", sm.ValueCol)
		assert.Equal(t, wantName, sm.MetricName)
	}

	// Verify PEMStormPromMetrics (5th metric spec).
	promSpec := exp.MetricSpecs[4].GetProm()
	require.NotNil(t, promSpec)
	assert.Equal(t, PEMNATSMetricsRecorderName, promSpec.Name)
	assert.Equal(t, int32(4222), promSpec.Port)
	assert.Equal(t, map[string]string{
		"proc_fork_events_lost":      "proc_fork_events_lost",
		"proc_exit_events_lost":      "proc_exit_events_lost",
		"cgroup_events_lost":         "cgroup_events_lost",
		"proc_exit_cgroup_throttled": "proc_exit_cgroup_throttled",
		"proc_fork_cgroup_throttled": "proc_fork_cgroup_throttled",
		"table_batches_expired":      "pem_prom_table_batches_expired",
	}, promSpec.MetricNames)

	// Verify manifest exists on disk and contains expected namespace and env var.
	manifestPath := filepath.Join("manifests", "process_storm.yaml")
	data, err := os.ReadFile(manifestPath)
	require.NoError(t, err, "manifest %s must exist", manifestPath)
	content := string(data)
	assert.Contains(t, content, "px-process-storm")
	assert.Contains(t, content, "NUM_WORKERS")
}
