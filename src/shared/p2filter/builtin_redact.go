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

package p2filter

import (
	"regexp"
	"strings"
)

// Built-in best-effort redaction patterns ported from Pixie's Carnot UDF
// (src/carnot/funcs/builtins/pii_ops.cc) plus standard HTTP credential headers.
// Used as the graceful fallback when a configured remote P2 scrubber is
// unavailable, preserving request paths, headers, and non-sensitive structure.
var (
	reEmail    = regexp.MustCompile(`[0-9a-zA-Z!#$%&'*+\-/=?^_` + "`" + `{|}~.]+(?:@|%40)(?:[a-zA-Z0-9-]+\.)+[a-zA-Z0-9-]+`)
	reIBAN     = regexp.MustCompile(`\b[A-Za-z]{2}[ -]?[0-9]{2}[ -]?(?:[A-Za-z0-9][ -]?){11,28}\b`)
	reCC       = regexp.MustCompile(`\b(?:[0-9][ -]*){12,18}[0-9]\b`)
	reIMEI     = regexp.MustCompile(`\b[0-9]{2}-[0-9]{6}-[0-9]{6}-[0-9]{1,2}\b`)
	reMAC      = regexp.MustCompile(`\b(?:[0-9a-fA-F]{2}[-:]){5}[0-9a-fA-F]{2}\b`)
	reIPv4     = regexp.MustCompile(`\b(?:25[0-5]|2[0-4][0-9]|[01]?[0-9]{1,2})\.(?:25[0-5]|2[0-4][0-9]|[01]?[0-9]{1,2})\.(?:25[0-5]|2[0-4][0-9]|[01]?[0-9]{1,2})\.(?:25[0-5]|2[0-4][0-9]|[01]?[0-9]{1,2})\b`)
	reBearer   = regexp.MustCompile(`(?i)\b(Bearer\s+)[A-Za-z0-9._~+/=-]{8,}`)
	reCookieKV = regexp.MustCompile(`(?i)("Cookie"\s*:\s*")([^"]+)(")`)
	rePassJSON = regexp.MustCompile(`(?i)("(?:password|passwd|pwd|secret|api_key|apikey|access_token)"\s*:\s*")([^"]+)(")`)
	rePassSQL  = regexp.MustCompile(`(?i)(\b(?:password|passwd|pwd)\s*=\s*')([^']+)(')`)
)

func checkLuhn(raw string) bool {
	var digits []byte
	for i := 0; i < len(raw); i++ {
		c := raw[i]
		if c >= '0' && c <= '9' {
			digits = append(digits, c-'0')
		}
	}
	if len(digits) < 13 || len(digits) > 19 {
		return false
	}
	sum := 0
	for idx := 0; idx < len(digits)-1; idx++ {
		val := int(digits[(len(digits)-2)-idx])
		if idx%2 == 0 {
			val *= 2
			if val > 9 {
				val -= 9
			}
		}
		sum += val
	}
	return int(digits[len(digits)-1]) == (10-(sum%10))%10
}

func checkIBANMod97(raw string) bool {
	var clean strings.Builder
	for i := 0; i < len(raw); i++ {
		c := raw[i]
		if c == ' ' || c == '-' {
			continue
		}
		if c >= 'a' && c <= 'z' {
			c -= 'a' - 'A'
		}
		clean.WriteByte(c)
	}
	s := clean.String()
	if len(s) < 15 || len(s) > 34 {
		return false
	}
	rearranged := s[4:] + s[:4]
	rem := 0
	for i := 0; i < len(rearranged); i++ {
		c := rearranged[i]
		if c >= '0' && c <= '9' {
			rem = (rem*10 + int(c-'0')) % 97
		} else if c >= 'A' && c <= 'Z' {
			v := int(c-'A') + 10
			rem = (rem*100 + v) % 97
		} else {
			return false
		}
	}
	return rem == 1
}

// builtinRedactString applies Pixie's built-in best-effort PII and credential
// redaction in-process, returning the redacted string and count of spans.
func builtinRedactString(in string) (string, uint64) {
	if in == "" {
		return in, 0
	}
	var spans uint64
	out := in

	out = reBearer.ReplaceAllStringFunc(out, func(m string) string {
		spans++
		idx := strings.IndexAny(m, " \t")
		if idx < 0 {
			return "<REDACTED_SECRET>"
		}
		return m[:idx+1] + "<REDACTED_SECRET>"
	})
	out = reCookieKV.ReplaceAllStringFunc(out, func(m string) string {
		sub := reCookieKV.FindStringSubmatch(m)
		if len(sub) != 4 {
			return m
		}
		spans++
		return sub[1] + "<REDACTED_SECRET>" + sub[3]
	})
	out = rePassJSON.ReplaceAllStringFunc(out, func(m string) string {
		sub := rePassJSON.FindStringSubmatch(m)
		if len(sub) != 4 {
			return m
		}
		spans++
		return sub[1] + "<REDACTED_SECRET>" + sub[3]
	})
	out = rePassSQL.ReplaceAllStringFunc(out, func(m string) string {
		sub := rePassSQL.FindStringSubmatch(m)
		if len(sub) != 4 {
			return m
		}
		spans++
		return sub[1] + "<REDACTED_SECRET>" + sub[3]
	})
	out = reEmail.ReplaceAllStringFunc(out, func(string) string {
		spans++
		return "<REDACTED_EMAIL>"
	})
	out = reIBAN.ReplaceAllStringFunc(out, func(m string) string {
		if !checkIBANMod97(m) {
			return m
		}
		spans++
		return "<REDACTED_IBAN>"
	})
	out = reIMEI.ReplaceAllStringFunc(out, func(m string) string {
		if len(m) == 18 && !checkLuhn(m) {
			return m
		}
		spans++
		return "<REDACTED_IMEI>"
	})
	out = reCC.ReplaceAllStringFunc(out, func(m string) string {
		if !checkLuhn(m) {
			return m
		}
		spans++
		return "<REDACTED_CC_NUMBER>"
	})
	out = reMAC.ReplaceAllStringFunc(out, func(string) string {
		spans++
		return "<REDACTED_MAC_ADDR>"
	})
	out = reIPv4.ReplaceAllStringFunc(out, func(string) string {
		spans++
		return "<REDACTED_IPV4>"
	})

	return out, spans
}
