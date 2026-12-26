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

package controllers_test

import (
	"testing"

	"github.com/stretchr/testify/assert"

	"px.dev/pixie/src/cloud/config_manager/controllers"
)

func TestAddDefaultTableStoreSizeMB_Basic(t *testing.T) {
	memory := "2Gi"
	pemFlags := make(map[string]string)

	controllers.AddDefaultTableStoreSize(memory, pemFlags)
	assert.Equal(t, 1, len(pemFlags))
	assert.Equal(t, "1228", pemFlags["PL_TABLE_STORE_DATA_LIMIT_MB"])
}

func TestAddDefaultTableStoreSizeMB_Empty(t *testing.T) {
	memory := ""
	pemFlags := make(map[string]string)

	controllers.AddDefaultTableStoreSize(memory, pemFlags)
	assert.Equal(t, 1, len(pemFlags))
	assert.Equal(t, "1228", pemFlags["PL_TABLE_STORE_DATA_LIMIT_MB"])
}

func TestAddDefaultTableStoreSize_AlreadyPresent(t *testing.T) {
	memory := "2Gi"
	pemFlags := map[string]string{
		"PL_TABLE_STORE_DATA_LIMIT_MB": "1024",
	}

	controllers.AddDefaultTableStoreSize(memory, pemFlags)
	assert.Equal(t, 1, len(pemFlags))
	assert.Equal(t, "1024", pemFlags["PL_TABLE_STORE_DATA_LIMIT_MB"])
}

func TestAddDefaultTableStoreSize_TooLowInput(t *testing.T) {
	memory := "1Mi"
	pemFlags := make(map[string]string)

	controllers.AddDefaultTableStoreSize(memory, pemFlags)
	assert.Equal(t, 0, len(pemFlags))
}

func TestResolveCompanionWorkloadsJSON(t *testing.T) {
	t.Run("empty input returns empty string", func(t *testing.T) {
		got, err := controllers.ResolveCompanionWorkloadsJSON("   ", "0.14.23")
		assert.NoError(t, err)
		assert.Empty(t, got)
	})

	t.Run("array format filters invalid entries and returns canonical JSON", func(t *testing.T) {
		raw := `[
			{"namespace":"observability","kind":"DaemonSet","name":"metrics-agent","container":"agent","image":"ghcr.io/example/metrics-agent@sha256:abc123","pullSecret":"registry-pull"},
			{"name":"","image":"ghcr.io/example/missing-name:1"},
			{"name":"missing-image","image":""}
		]`
		got, err := controllers.ResolveCompanionWorkloadsJSON(raw, "0.14.23")
		assert.NoError(t, err)
		assert.JSONEq(t, `[{"namespace":"observability","kind":"DaemonSet","name":"metrics-agent","container":"agent","image":"ghcr.io/example/metrics-agent@sha256:abc123","pullSecret":"registry-pull"}]`, got)
	})

	t.Run("version map matches exact, trimmed v, wildcard, and default", func(t *testing.T) {
		raw := `{
			"0.14.23": [{"name":"telemetry-exporter","image":"ghcr.io/example/exporter:0.14.23"}],
			"0.14.24": [{"name":"telemetry-exporter","image":"ghcr.io/example/exporter:0.14.24"}],
			"*": [{"name":"telemetry-exporter","image":"ghcr.io/example/exporter:wildcard"}],
			"default": [{"name":"telemetry-exporter","image":"ghcr.io/example/exporter:default"}]
		}`
		got, err := controllers.ResolveCompanionWorkloadsJSON(raw, "0.14.23")
		assert.NoError(t, err)
		assert.JSONEq(t, `[{"name":"telemetry-exporter","image":"ghcr.io/example/exporter:0.14.23"}]`, got)

		got, err = controllers.ResolveCompanionWorkloadsJSON(raw, "v0.14.24")
		assert.NoError(t, err)
		assert.JSONEq(t, `[{"name":"telemetry-exporter","image":"ghcr.io/example/exporter:0.14.24"}]`, got)

		got, err = controllers.ResolveCompanionWorkloadsJSON(raw, "0.99.0")
		assert.NoError(t, err)
		assert.JSONEq(t, `[{"name":"telemetry-exporter","image":"ghcr.io/example/exporter:wildcard"}]`, got)

		rawDefault := `{"default": [{"name":"telemetry-exporter","image":"ghcr.io/example/exporter:default"}]}`
		got, err = controllers.ResolveCompanionWorkloadsJSON(rawDefault, "0.99.0")
		assert.NoError(t, err)
		assert.JSONEq(t, `[{"name":"telemetry-exporter","image":"ghcr.io/example/exporter:default"}]`, got)
	})

	t.Run("malformed JSON returns error", func(t *testing.T) {
		_, err := controllers.ResolveCompanionWorkloadsJSON("{not-json", "0.14.23")
		assert.Error(t, err)
		_, err = controllers.ResolveCompanionWorkloadsJSON("[not-json", "0.14.23")
		assert.Error(t, err)
		_, err = controllers.ResolveCompanionWorkloadsJSON(`"scalar"`, "0.14.23")
		assert.Error(t, err)
	})
}
