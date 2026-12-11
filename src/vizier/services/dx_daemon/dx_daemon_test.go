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

package main

import (
	"io"
	"net/http"
	"net/http/httptest"
	"testing"

	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
)

func TestBeat(t *testing.T) {
	var method, body string
	s := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		b, err := io.ReadAll(r.Body)
		assert.NoError(t, err)
		method, body = r.Method, string(b)
		w.WriteHeader(http.StatusNoContent)
	}))
	defer s.Close()

	require.NoError(t, beat(s.Client(), s.URL, "node-1"))
	assert.Equal(t, http.MethodPost, method)
	assert.JSONEq(t, `[{"node":"node-1"}]`, body)
}

func TestBeatReportsARefusal(t *testing.T) {
	s := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, _ *http.Request) {
		w.WriteHeader(http.StatusInternalServerError)
	}))
	defer s.Close()

	assert.Error(t, beat(s.Client(), s.URL, "node-1"))
}

func TestBeatReportsAnUnreachableExport(t *testing.T) {
	s := httptest.NewServer(http.NotFoundHandler())
	s.Close()

	assert.Error(t, beat(s.Client(), s.URL, "node-1"))
}
