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
	"bytes"
	"regexp"
	"strings"
)

type customField struct {
	class string
	kind  string
}

var pseudoKey = regexp.MustCompile(`(?i)_(hash|hmac|digest)$`)

// classMap maps both internal piiclass names and canonical dotted dotted
// data_classes to (Class, Kind).
var classMap = map[string]customField{
	// Internal PII class names
	"email":   {class: "email"},
	"phone":   {class: "phone"},
	"name":    {class: "name"},
	"iban":    {class: "iban"},
	"ccn":     {class: "ccn"},
	"ssn":     {class: "ssn"},
	"health":  {class: "health"},
	"address": {class: "address"},
	"dob":     {class: "dob"},
	"ipv4":    {class: "ipv4"},
	"ipv6":    {class: "ipv6"},

	// Internal secret class names
	"password":    {class: "password", kind: "secret"},
	"token":       {class: "token", kind: "secret"},
	"api_key":     {class: "api_key", kind: "secret"},
	"jwt":         {class: "jwt", kind: "secret"},
	"private_key": {class: "private_key", kind: "secret"},

	// canonical dotted dotted PII classes
	"pii.email":       {class: "email"},
	"pii.phone":       {class: "phone"},
	"pii.name":        {class: "name"},
	"pii.iban":        {class: "iban"},
	"pii.card":        {class: "ccn"},
	"pii.national-id": {class: "ssn"},
	"pii.health":      {class: "health"},
	"pii.address":     {class: "address"},
	"pii.birth-date":  {class: "dob"},
	"pii.ipv4":        {class: "ipv4"},
	"pii.ipv6":        {class: "ipv6"},

	// canonical dotted dotted secret classes
	"secret.bearer":      {class: "token", kind: "secret"},
	"secret.jwt":         {class: "jwt", kind: "secret"},
	"secret.private-key": {class: "private_key", kind: "secret"},
	"secret.cloud-key":   {class: "api_key", kind: "secret"},
	"secret.password":    {class: "password", kind: "secret"},
	"secret.token":       {class: "token", kind: "secret"},
}

var internalToDataClass = map[string]string{
	"email":       "pii.email",
	"phone":       "pii.phone",
	"name":        "pii.name",
	"iban":        "pii.iban",
	"ccn":         "pii.card",
	"ssn":         "pii.national-id",
	"health":      "pii.health",
	"address":     "pii.address",
	"dob":         "pii.birth-date",
	"ipv4":        "pii.ipv4",
	"ipv6":        "pii.ipv6",
	"jwt":         "secret.jwt",
	"private_key": "secret.private-key",
	"api_key":     "secret.cloud-key",
	"password":    "secret.password",
	"token":       "secret.token",
}

// MapDataClass resolves either a piiclass internal class name ("ccn", "dob",
// "api_key", ...) or a dotted canonical dotted data_classes name ("pii.card",
// "pii.birth-date", "secret.cloud-key", ...) into the Span Class and Kind.
func MapDataClass(s string) (string, string, bool) {
	cf, ok := classMap[strings.ToLower(strings.TrimSpace(s))]
	if !ok {
		return "", "", false
	}
	return cf.class, cf.kind, true
}

// DataClass returns the canonical dotted canonical dotted data_classes name for a
// Span's class and kind, or "" if unknown.
func DataClass(class, kind string) string {
	if kind == "secret" && !secretClasses[class] {
		return "secret.token"
	}
	return internalToDataClass[class]
}

// WithCustomFields configures workload-declared field/column names (matched
// case-insensitively across JSON, URL forms, SQL INSERT/UPDATE/prepared
// statements, and Redis hash pairs) mapped to piiclass or canonical dotted
// classes. Pseudonymised keys (*_hash, *_hmac, *_digest) and hash/UUID values
// remain exempt per ADR-0028.
func WithCustomFields(fields map[string]string) Option {
	return func(c *Classifier) {
		if len(fields) == 0 {
			return
		}
		if c.custom == nil {
			c.custom = make(map[string]customField, len(fields))
		}
		for k, v := range fields {
			k = strings.ToLower(strings.TrimSpace(k))
			if k == "" {
				continue
			}
			cls, kind, ok := MapDataClass(v)
			if !ok {
				continue
			}
			c.custom[k] = customField{class: cls, kind: kind}
		}
	}
}

// WithClassFilter restricts which classified spans are emitted by Find, Redact,
// and RedactStats. allow receives the internal class, kind ("" or "secret"),
// and whether the span matched the canary pattern.
func WithClassFilter(allow func(class, kind string, canary bool) bool) Option {
	return func(c *Classifier) { c.allow = allow }
}

func (c *Classifier) classifyCustom(key, value string) (string, string, bool) {
	if len(c.custom) == 0 || key == "" {
		return "", "", false
	}
	k := key
	if i := strings.LastIndexByte(k, '.'); i >= 0 {
		k = k[i+1:]
	}
	k = strings.TrimLeft(k, "-")
	cf, found := c.custom[lower(k)]
	if !found {
		return "", "", false
	}
	v := strings.TrimSpace(value)
	if v == "" || v == "null" || v == "NULL" || v == "[NULL]" || v == "true" || v == "false" || isRedactedMarker(v) {
		return "", "", false
	}
	if hashish.MatchString(v) {
		return "", "", false
	}
	if cf.kind == "secret" {
		if pseudoKey.MatchString(k) || strings.Trim(v, "*x•") == "" || isPlaceholderSecret(v) {
			return "", "", false
		}
		return cf.class, cf.kind, true
	}
	if opaqueKey.MatchString(k) {
		return "", "", false
	}
	if (cf.class == "ipv4" || cf.class == "ipv6") && !publicAddr(v) {
		return "", "", false
	}
	return cf.class, "", true
}

func renderRedacted(b []byte, spans []Span) []byte {
	var w bytes.Buffer
	w.Grow(len(b))
	pos := 0
	for _, sp := range spans {
		w.Write(b[pos:sp.Start])
		if sp.Kind == "secret" {
			w.WriteString("<secret:")
		} else {
			w.WriteString("<pii:")
		}
		w.WriteString(sp.Class)
		if sp.Canary {
			w.WriteString(":canary")
		}
		w.WriteByte('>')
		pos = sp.End
	}
	w.Write(b[pos:])
	return w.Bytes()
}

// RedactStats redacts b like Redact, returning the redacted bytes, the number
// of redacted spans, and (when WithCanary is configured) the count of raw
// canary pattern matches that survived in out outside <pii:...>/<secret:...>
// markers.
func (c *Classifier) RedactStats(b []byte) ([]byte, int, int) {
	var out []byte
	spans := c.Find(b)
	if len(spans) == 0 {
		out = b
	} else {
		out = renderRedacted(b, spans)
	}
	redacted := len(spans)
	canaryLeaks := 0
	if c.canary != nil && len(out) > 0 {
		canaryLeaks = countCanaryOutsideMarkers(out, c.canary)
	}
	return out, redacted, canaryLeaks
}

func countCanaryOutsideMarkers(out []byte, re *regexp.Regexp) int {
	s := string(out)
	leaks := 0
	segStart := 0
	for i := 0; i < len(s); {
		if s[i] == '<' {
			if end, ok := markerEnd(s, i); ok {
				if i > segStart {
					leaks += len(re.FindAllStringIndex(s[segStart:i], -1))
				}
				i = end + 1
				segStart = i
				continue
			}
		}
		i++
	}
	if segStart < len(s) {
		leaks += len(re.FindAllStringIndex(s[segStart:], -1))
	}
	return leaks
}

func isRedactedMarker(s string) bool {
	s = strings.TrimSpace(s)
	if len(s) < len("<pii:a>") || s[0] != '<' || s[len(s)-1] != '>' {
		return false
	}
	end, ok := markerEnd(s, 0)
	return ok && end == len(s)-1
}

func markerEnd(s string, start int) (int, bool) {
	var bodyStart int
	switch {
	case strings.HasPrefix(s[start:], "<pii:"):
		bodyStart = start + len("<pii:")
	case strings.HasPrefix(s[start:], "<secret:"):
		bodyStart = start + len("<secret:")
	default:
		return 0, false
	}
	limit := min(len(s), bodyStart+32)
	j := bodyStart
	for j < limit && s[j] != '>' {
		ch := s[j]
		if (ch < 'a' || ch > 'z') && (ch < '0' || ch > '9') && ch != '_' && ch != ':' {
			return 0, false
		}
		j++
	}
	if j <= bodyStart || j >= limit || s[j] != '>' {
		return 0, false
	}
	return j, true
}
