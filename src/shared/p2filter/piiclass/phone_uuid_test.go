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

package piiclass

import (
	"strings"
	"testing"
)

func TestPhoneNotInsideUUID(t *testing.T) {
	c := New()
	for _, in := range []string{
		`{"id": "01234567-89ab-4cde-8f01-23456789abcd"}`,
		`[{"id": "06641234-5678-4abc-9def-0123456789ab"}]`,
		`$01234567-89ab-4cde-8f01-23456789abcd`,
	} {
		if got := string(c.Redact([]byte(in))); got != in {
			t.Errorf("redact(%q) = %q, want unchanged", in, got)
		}
	}
	for _, in := range []string{`{"owner_phone": "0664 123 4567"}`, `call +436641234567 now`} {
		if got := string(c.Redact([]byte(in))); !strings.Contains(got, "<pii:phone>") {
			t.Errorf("redact(%q) = %q, want a phone marker", in, got)
		}
	}
}
