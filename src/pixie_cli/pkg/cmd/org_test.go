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

package cmd

import (
	"testing"

	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
)

func TestIsValidDataAccessRole(t *testing.T) {
	assert.True(t, isValidDataAccessRole("every_day_debug"))
	assert.True(t, isValidDataAccessRole("sensitive_data_access"))
	assert.False(t, isValidDataAccessRole("admin"))
	assert.False(t, isValidDataAccessRole(""))
}

func TestParseOptionalBoolFlag(t *testing.T) {
	v, err := parseOptionalBoolFlag("")
	require.NoError(t, err)
	assert.Nil(t, v)

	v, err = parseOptionalBoolFlag("true")
	require.NoError(t, err)
	require.NotNil(t, v)
	assert.True(t, v.Value)

	v, err = parseOptionalBoolFlag("FALSE")
	require.NoError(t, err)
	require.NotNil(t, v)
	assert.False(t, v.Value)

	_, err = parseOptionalBoolFlag("yes")
	assert.Error(t, err)
}
