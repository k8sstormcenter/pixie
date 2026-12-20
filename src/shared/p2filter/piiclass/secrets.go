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
	"encoding/base64"
	"encoding/json"
	"regexp"
	"strings"
)

// Key material and credentials. A span of these classes has Kind "secret" and is marked <secret:CLASS>.
//
//	private_key  a PEM private-key block, or the base64 of a PKCS#8, SEC1 or OpenSSH private key
//	jwt          three base64url parts whose first decodes to a JSON object with "alg"
//	api_key      a token with a published vendor prefix, or a field named as an API key
//	password     a field named as a password, a Basic authorization value, the password of a Redis AUTH
//	token        a bearer value or a field named as a token or secret
//
// The value is never kept, only its position.
var secretClasses = map[string]bool{"private_key": true, "jwt": true, "api_key": true, "password": true, "token": true}

var (
	pemKey = regexp.MustCompile(`-----BEGIN (?:[A-Z0-9]+ )*PRIVATE KEY-----[A-Za-z0-9+/=\s\\rn]*?(?:-----END (?:[A-Z0-9]+ )*PRIVATE KEY-----|$)`)
	// DER private keys in base64 start with the bytes of their structure: PKCS#8 with the EC, RSA or Ed25519
	// algorithm identifier, SEC1 EC with version 1, or the OpenSSH key format's magic.
	derKey = regexp.MustCompile(`(?:MIGHAgEAMBMGByqGSM49AgEG|MIG2AgEAMBAGByqGSM49AgEG|MI[IG][0-9A-Za-z+/]{2,3}IBADANBgkqhkiG9w0BAQEFAASC|MC4CAQAwBQYDK2VwBCIEI|MHcCAQEE|b3BlbnNzaC1rZXktdjEA)[A-Za-z0-9+/]{16,}={0,2}`)
	jwtRE  = regexp.MustCompile(`eyJ[A-Za-z0-9_-]{8,}\.eyJ[A-Za-z0-9_-]{4,}\.[A-Za-z0-9_-]{8,}`)
	vendor = regexp.MustCompile(`\b(?:AKIA[0-9A-Z]{16}|gh[pousr]_[A-Za-z0-9]{36,}|github_pat_[A-Za-z0-9_]{40,}|xox[baprs]-[A-Za-z0-9-]{10,}|glpat-[A-Za-z0-9_-]{20,}|AIza[0-9A-Za-z_-]{35})\b`)
	scheme = regexp.MustCompile(`(?i)\b(bearer|basic)\s+([A-Za-z0-9+/_.=~-]{8,})`)
	cookie = regexp.MustCompile(`(?im)^(?:set-)?cookie:\s*([^\r\n]+)`)

	secretKey = regexp.MustCompile(`(?i)(pass(word|wd|phrase)?|pwd|secret|token|api[_-]?key|access[_-]?key|private[_-]?key|authorization|credential)`)
	notSecret = regexp.MustCompile(`(?i)(_hash|_hmac|_digest|_id|_type|_expir\w*|_ttl|_url|_uri|_endpoint|_name|_at)$|^(token_type|key_id)$`)
)

func validJWT(v string) bool {
	head, _, _ := strings.Cut(v, ".")
	b, err := base64.RawURLEncoding.DecodeString(head)
	if err != nil {
		return false
	}
	var h map[string]any
	if json.Unmarshal(b, &h) != nil {
		return false
	}
	_, ok := h["alg"]
	return ok
}

// secretSpans finds key material by its own form, wherever it stands.
func secretSpans(s string) []Span {
	var out []Span
	add := func(cls string, a, b int) {
		out = append(out, Span{Class: cls, Kind: "secret", Start: a, End: b, Source: "floor"})
	}
	if strings.Contains(s, "PRIVATE KEY-----") {
		for _, m := range pemKey.FindAllStringIndex(s, -1) {
			add("private_key", m[0], m[1])
		}
	}
	if containsAny(s, derStarts) {
		for _, m := range derKey.FindAllStringIndex(s, -1) {
			if m[0] == 0 || !isBase64(s[m[0]-1]) {
				add("private_key", m[0], m[1])
			}
		}
	}
	if strings.Contains(s, "eyJ") {
		for _, m := range jwtRE.FindAllStringIndex(s, -1) {
			if validJWT(s[m[0]:m[1]]) {
				add("jwt", m[0], m[1])
			}
		}
	}
	if containsAny(s, vendorStarts) {
		for _, m := range vendor.FindAllStringIndex(s, -1) {
			add("api_key", m[0], m[1])
		}
	}
	if containsAny(s, cookieWords) {
		for _, m := range cookie.FindAllStringSubmatchIndex(s, -1) {
			if m[2] < m[3] {
				add("token", m[2], m[3])
			}
		}
	}
	if !containsAny(s, schemeWords) {
		return out
	}
	for _, m := range scheme.FindAllStringSubmatchIndex(s, -1) {
		v := s[m[4]:m[5]]
		switch {
		case strings.EqualFold(s[m[2]:m[3]], "basic"):
			if b, err := base64.StdEncoding.DecodeString(v); err == nil && strings.Contains(string(b), ":") && !isPlaceholderSecret(string(b)) {
				add("password", m[4], m[5])
			}
		case !jwtRE.MatchString(v) && !isPlaceholderSecret(v):
			add("token", m[4], m[5])
		}
	}
	return out
}

// Cheap tests before the patterns: most bodies hold none of these.
var (
	derStarts    = []string{"MIGHAgEA", "MIG2AgEA", "IBADANBgkqhkiG9w0BAQEFAASC", "MC4CAQAwBQYDK2Vw", "MHcCAQEE", "b3BlbnNzaC1rZXktdjEA"}
	vendorStarts = []string{"AKIA", "ghp_", "gho_", "ghu_", "ghs_", "ghr_", "github_pat_", "xox", "glpat-", "AIza"}
	schemeWords  = []string{"earer ", "EARER ", "asic ", "ASIC "}
	cookieWords  = []string{"ookie:", "OOKIE:"}
)

func containsAny(s string, subs []string) bool {
	for _, x := range subs {
		if strings.Contains(s, x) {
			return true
		}
	}
	return false
}

func isBase64(c byte) bool {
	return c >= 'A' && c <= 'Z' || c >= 'a' && c <= 'z' || c >= '0' && c <= '9' || c == '+' || c == '/'
}

// isPlaceholderToken reports whether a single credential/token value is a
// well-known public/demo placeholder rather than real secret material.
func isPlaceholderToken(s string) bool {
	lv := lower(strings.TrimSpace(s))
	if lv == "" {
		return false
	}
	switch lv {
	case "changeme", "forensic_analyst", "forensic_analyst:changeme-analyst",
		"example", "placeholder", "dummy", "<redacted>", "redacted",
		"your-api-key", "your_api_key", "replace-me", "replace_me", "todo":
		return true
	}
	for _, pfx := range []string{
		"changeme-", "changeme_",
		"example-", "example_",
		"placeholder-", "placeholder_",
		"dummy-", "dummy_",
	} {
		if strings.HasPrefix(lv, pfx) {
			return true
		}
	}
	return false
}

// isPlaceholderSecret reports whether v (raw, scheme-prefixed, user:pass, or
// Base64-encoded user:pass) is a public/demo placeholder or an already-emitted
// redaction marker rather than a real credential.
func isPlaceholderSecret(v string) bool {
	v = strings.TrimSpace(v)
	if v == "" {
		return false
	}
	if isRedactedMarker(v) || isPlaceholderToken(v) {
		return true
	}
	// Strip optional leading Bearer / Basic scheme prefix.
	rest := v
	if len(v) > 6 && (strings.EqualFold(v[:7], "bearer ") || strings.EqualFold(v[:6], "basic ")) {
		if strings.EqualFold(v[:6], "basic ") {
			rest = strings.TrimSpace(v[6:])
		} else {
			rest = strings.TrimSpace(v[7:])
		}
		if isRedactedMarker(rest) || isPlaceholderToken(rest) {
			return true
		}
	}
	if user, pass, hasColon := strings.Cut(rest, ":"); hasColon {
		if isPlaceholderToken(pass) || (strings.EqualFold(strings.TrimSpace(user), "forensic_analyst") && isPlaceholderToken(pass)) {
			return true
		}
	}
	if dec, err := base64.StdEncoding.DecodeString(rest); err == nil {
		ds := string(dec)
		if isPlaceholderToken(ds) {
			return true
		}
		if user, pass, hasColon := strings.Cut(ds, ":"); hasColon {
			if isPlaceholderToken(pass) || (strings.EqualFold(strings.TrimSpace(user), "forensic_analyst") && isPlaceholderToken(pass)) {
				return true
			}
		}
	}
	return false
}

// classifySecret classifies a value by the name of its field. It reports false for a field that is not a
// secret, for an empty or boolean-like value, and for a value that is a hash.
func classifySecret(key, value string) (string, string, bool) {
	if !secretKey.MatchString(key) || notSecret.MatchString(key) {
		return "", "", false
	}
	v := strings.TrimSpace(value)
	if len(v) < 4 || v == "true" || v == "false" || v == "null" || hashish.MatchString(v) || strings.Trim(v, "*x•") == "" || isPlaceholderSecret(v) {
		return "", "", false
	}
	lk := lower(key)
	switch {
	case strings.Contains(lk, "private"):
		return "private_key", "secret", true
	case strings.Contains(lk, "pass") || strings.Contains(lk, "pwd"):
		return "password", "secret", true
	case strings.Contains(lk, "api") || strings.Contains(lk, "access"):
		return "api_key", "secret", true
	}
	if jwtRE.MatchString(v) && validJWT(jwtRE.FindString(v)) {
		return "jwt", "secret", true
	}
	return "token", "secret", true
}

// spanFor builds a span of a class found by context, with the kind its class has.
func spanFor(cls string, a, b int, source string) Span {
	sp := Span{Class: cls, Start: a, End: b, Source: source}
	if secretClasses[cls] {
		sp.Kind = "secret"
	}
	return sp
}

// arraySpans reads a JSON array of strings the way the tracer renders Redis arguments and replies:
// alternating field and value (HGETALL, HSET), and the "auth" option followed by user and password.
func (c *Classifier) arraySpans(s string) []Span {
	if len(s) < 6 || s[0] != '[' || s[1] != '"' {
		return nil
	}
	var items []string
	if json.Unmarshal([]byte(s), &items) != nil || len(items) < 2 || len(items) > 400 {
		return nil
	}
	// offsets of every item's content, in order
	type pos struct{ a, b int }
	at := make([]pos, 0, len(items))
	cur := 0
	for _, it := range items {
		enc, _ := json.Marshal(it)
		i := strings.Index(s[cur:], string(enc))
		if i < 0 {
			return nil
		}
		at = append(at, pos{cur + i + 1, cur + i + len(enc) - 1})
		cur += i + len(enc)
	}
	var out []Span
	for i := 0; i+2 < len(items); i++ {
		if strings.EqualFold(items[i], "auth") && len(items[i+2]) >= 4 && !isPlaceholderSecret(items[i+2]) {
			out = append(out, Span{Class: "password", Kind: "secret", Start: at[i+2].a, End: at[i+2].b, Source: "key"})
		}
	}
	hasCustom := len(c.custom) > 0
	startIdx := 0
	if len(items) >= 4 && (strings.EqualFold(items[0], "hset") || strings.EqualFold(items[0], "hmset")) {
		startIdx = 2
	}
	for i := startIdx; i+1 < len(items); i += 2 {
		k, v := items[i], items[i+1]
		if len(k) == 0 || len(k) > maxKey {
			continue
		}
		if hasCustom {
			if cls, kind, ok := c.classifyCustom(k, v); ok {
				out = append(out, Span{Class: cls, Kind: kind, Start: at[i+1].a, End: at[i+1].b, Source: "key"})
				continue
			}
		}
		if cls, _, ok := classifySecret(k, v); ok {
			out = append(out, Span{Class: cls, Kind: "secret", Start: at[i+1].a, End: at[i+1].b, Source: "key"})
		} else if cls, valid := classifyKey(k, v); cls != "" && valid {
			out = append(out, Span{Class: cls, Start: at[i+1].a, End: at[i+1].b, Source: "key"})
		}
	}
	// Pixie redis_events req_args for HSET/HMSET omits the verb and begins with the hash key
	// (["user:42", "field", "val", ...], odd item count): scan custom fields at odd indices.
	if hasCustom && startIdx == 0 && len(items)%2 == 1 {
		for i := 1; i+1 < len(items); i += 2 {
			k, v := items[i], items[i+1]
			if len(k) == 0 || len(k) > maxKey {
				continue
			}
			if cls, kind, ok := c.classifyCustom(k, v); ok {
				out = append(out, Span{Class: cls, Kind: kind, Start: at[i+1].a, End: at[i+1].b, Source: "key"})
			}
		}
	}
	return out
}
