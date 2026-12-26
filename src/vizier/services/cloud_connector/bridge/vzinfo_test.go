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

package bridge_test

import (
	"testing"

	"github.com/stretchr/testify/assert"

	"px.dev/pixie/src/vizier/services/cloud_connector/bridge"
)

func TestIsMonotonicVizierUpgrade(t *testing.T) {
	tests := []struct {
		name    string
		current string
		target  string
		want    bool
	}{
		{"initial install with empty current", "", "0.14.23", true},
		{"forward patch upgrade", "0.14.15", "0.14.23", true},
		{"forward prerelease to release", "0.14.23-rc.1", "0.14.23", true},
		{"leading v and build meta", "v0.14.15+meta", "v0.14.23+build.1", true},
		{"same version rejected", "0.14.23", "0.14.23", false},
		{"downgrade rejected", "0.14.23", "0.14.15", false},
		{"release to prerelease downgrade rejected", "0.14.23", "0.14.23-rc.1", false},
		{"invalid target rejected", "0.14.23", "invalid", false},
		{"empty target rejected", "0.14.23", "", false},
		{"dev target rejected", "0.14.23", "0.0.0-dev", false},
		{"dev current protected from overwrite", "0.0.0-dev+Modified", "0.14.23", false},
		{"unparseable current protected from overwrite", "custom-build", "0.14.23", false},
	}

	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			assert.Equal(t, tc.want, bridge.IsMonotonicVizierUpgrade(tc.current, tc.target))
		})
	}
}
