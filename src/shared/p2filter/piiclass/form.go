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

import "strings"

// isForm: a request line with a query string, a form content type, or a bare key=value&key=value body.
func isForm(s string) bool {
	if strings.Contains(s, "application/x-www-form-urlencoded") {
		return true
	}
	head := s
	if i := strings.IndexByte(s, '\n'); i > 0 {
		head = s[:i]
	}
	if len(head) > 4 && strings.Contains(head, "?") && (strings.HasPrefix(head, "GET ") || strings.HasPrefix(head, "POST ") || strings.HasPrefix(head, "PUT ") || strings.HasPrefix(head, "PATCH ") || strings.HasPrefix(head, "DELETE ")) {
		return true
	}
	t := strings.TrimLeft(s, " \t\r\n")
	if len(t) > 2 && t[0] == '?' && !strings.ContainsAny(t, " \t\r\n") && strings.Contains(t, "=") {
		return true
	}
	return len(t) > 0 && t[0] != '{' && t[0] != '[' && t[0] != '<' && strings.Contains(t, "=") && strings.Contains(t, "&")
}

func unhex(c byte) (byte, bool) {
	switch {
	case c >= '0' && c <= '9':
		return c - '0', true
	case c >= 'a' && c <= 'f':
		return c - 'a' + 10, true
	case c >= 'A' && c <= 'F':
		return c - 'A' + 10, true
	}
	return 0, false
}

// formDecode decodes %XX and '+' as a form value is decoded; an invalid escape is kept as is.
func formDecode(v string) string {
	if !strings.ContainsAny(v, "%+") {
		return v
	}
	b := make([]byte, 0, len(v))
	for i := 0; i < len(v); i++ {
		c := v[i]
		switch {
		case c == '+':
			b = append(b, ' ')
		case c == '%' && i+2 < len(v):
			if h, ok1 := unhex(v[i+1]); ok1 {
				if l, ok2 := unhex(v[i+2]); ok2 {
					b = append(b, h<<4|l)
					i += 2
					continue
				}
			}
			b = append(b, c)
		default:
			b = append(b, c)
		}
	}
	return string(b)
}

// formSpans: in a form/query body, a value the key layer did not classify is decoded and read by the floor;
// a hit redacts the encoded value whole (no offset mapping back through the encoding).
func (c *Classifier) formSpans(s string) []Span {
	if !isForm(s) {
		return nil
	}
	var out []Span
	for _, m := range formKV.FindAllStringSubmatchIndex(s, -1) {
		key, enc := s[m[2]:m[3]], s[m[4]:m[5]]
		dec := formDecode(enc)
		if _, _, ok := c.classifyCustom(key, dec); ok || classify(key, dec) != "" { // the key layer already has it
			continue
		}
		if dec == enc {
			continue // the floor read it in place already
		}
		for _, h := range c.floor.Find(dec) {
			cls := kindClass[h.Kind]
			if cls == "" || ((cls == "ipv4" || cls == "ipv6") && !publicAddr(dec[h.Start:h.End])) || (cls == "ccn" && hyphenGlued(dec, h.Start, h.End)) {
				continue
			}
			out = append(out, Span{Class: cls, Start: m[4], End: m[5], Source: "form"})
			break
		}
	}
	return out
}
