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

import "testing"

func ibanSeen(spans []Span) bool {
	for _, s := range spans {
		if s.Class == "iban" {
			return true
		}
	}
	return false
}

func TestIBAN_ATraceparentSpanIDIsNotAnIBAN(t *testing.T) {
	c := New()
	for _, v := range []string{
		`{"traceparent":"00-59b92c4d37bbd0ec559be5ea353fbcf2-be9669f04fc00822-01","user-agent":"Mozilla/5.0"}`,
		`traceparent: 00-0af7651916cd43dd8448eb211c80319c-be9669f04fc00822-01`,
		`tracestate: rojo=be9669f04fc00822`,
	} {
		if ibanSeen(c.Find([]byte(v))) {
			t.Errorf("a lower-case hex id read as an IBAN in %q", v)
		}
	}
}

func TestIBAN_ARealIBANIsStillFound(t *testing.T) {
	c := New()
	for name, v := range map[string]string{
		"capitals in free text":      `pay to DE89370400440532013000 today`,
		"capitals grouped":           `IBAN DE89 3704 0044 0532 0130 00`,
		"lower case under its key":   `{"iban":"de89370400440532013000"}`,
		"capitals under another key": `{"account":"BE68539007547034"}`,
	} {
		if !ibanSeen(c.Find([]byte(v))) {
			t.Errorf("%s: no IBAN found in %q", name, v)
		}
	}
}
