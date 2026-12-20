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

// Package piiclass classifies and redacts personal data in captured request/response bodies.
//
// It is the classifier behind the dx-ktls redactor seam (func(b []byte) []byte): bodies go in, bodies with
// every personal value replaced by a class marker come out. Markers follow the existing contract:
//
//	<pii:CLASS>            a value of CLASS
//	<pii:CLASS:canary>     the same, and the value matched the canary pattern (the evaluator's planted subject)
//
// Classes: email, phone, ccn, iban, ssn, ipv4, ipv6, dob, name, address.
//
// Three layers, all deterministic, offline, linear-time (RE2 only) and allocation-light:
//
//  1. floor — the vendored go-llmflow/pii recognisers (internal/pii): e-mail, phone (E.164 / French plan),
//     IBAN (mod-97), payment card (Luhn + issuer network), French NIR, IPv4/IPv6 (net/netip). A hit is a value
//     that could exist, not a string of the right length.
//  2. key context — in JSON ("key":"value", "key": 123…) and form/query (key=value) bodies the VALUE is classified
//     by its KEY (owner_email, phone, iban, dob, address, owner_name, …) and confirmed by the class validator.
//     This is the only deterministic route to names, addresses, birthdates and national phone formats.
//  3. form pre-pass — in form/query bodies an unclassified value is percent-decoded ('+' as space) and read by
//     the floor; a hit redacts the encoded value whole (jane%40example.org, 4532+0151+1283+0366).
//
// Rules learned from real bodies, kept as tests:
//   - a bare "name" key is NOT a person (applications use it for titles); a qualifier is required
//     (owner_name, first_name, full_name, user_name, display_name, …).
//   - *_hash / *_hmac / *_digest fields are never personal data — a pseudonymised field is the goal, not a leak.
//   - a Luhn-valid digit run glued to '-' is a UUID/identifier segment, not a card.
//   - private, loopback and link-local addresses are not personal data.
//
// Known gaps (out of scope here): national phone formats in free text (only key context finds them),
// compressed bodies (gzip/br must be decompressed before the seam), values split by payload truncation,
// free-text names and addresses without a key (no NER), and pg extended-protocol bind parameters: only
// INSERT/UPDATE string literals get column context, a value bound as $n (often binary/typed) is left to the floor.
package piiclass

import (
	"net/netip"
	"regexp"
	"sort"
	"strings"

	"px.dev/pixie/src/shared/p2filter/piiclass/internal/pii"
)

// Span is one classified value: byte offsets into the input, class, and whether it matched the canary.
// It never carries the value.
type Span struct {
	Class string
	// Kind is "secret" for key material and credentials, "" for personal data.
	Kind   string
	Start  int
	End    int
	Canary bool
	Source string // "floor", "key" or "form"
}

// Classifier is safe for concurrent use.
type Classifier struct {
	floor  *pii.Scanner
	canary *regexp.Regexp
	custom map[string]customField
	allow  func(class, kind string, canary bool) bool
}

// Option configures a Classifier.
type Option func(*Classifier)

// WithCanary marks a span whose value matches re as the canary (DX_KTLS_CANARY_RE).
func WithCanary(re *regexp.Regexp) Option { return func(c *Classifier) { c.canary = re } }

// NewDefault returns a Classifier with all compiled-in PII and secret
// recognisers enabled and no external file or ConfigMap dependencies.
func NewDefault() *Classifier {
	return New()
}

// New returns a Classifier with every class enabled.
func New(opts ...Option) *Classifier {
	c := &Classifier{floor: pii.New()}
	for _, o := range opts {
		o(c)
	}
	return c
}

// floor kinds → marker classes
var kindClass = map[pii.Kind]string{
	pii.Email: "email", pii.Phone: "phone", pii.IBAN: "iban", pii.Card: "ccn",
	pii.NIR: "ssn", pii.IPv4: "ipv4", pii.IPv6: "ipv6",
}

// Find returns the classified spans of b, ordered, non-overlapping.
func (c *Classifier) Find(b []byte) []Span {
	s := string(b)
	var out []Span
	for _, m := range c.floor.Find(s) {
		cls := kindClass[m.Kind]
		if cls == "" {
			continue
		}
		switch cls {
		case "email":
			if at := strings.IndexByte(s[m.Start:m.End], '@'); at > 0 {
				if cut := strings.LastIndexAny(s[m.Start:m.Start+at], "=?&"); cut >= 0 {
					m.Start += cut + 1
				}
			}
			for m.Start < m.End && s[m.Start] == '\'' {
				m.Start++
			}
			if m.Start >= m.End || s[m.Start] == '@' {
				continue
			}
		case "ccn":
			// Luhn + issuer prefix still admit ~1 in 20 bare 16-digit identifiers (snowflake ids, nanosecond
			// timestamps). A bare run is a card only when it is printed as one (grouped) or sits next to a
			// card-ish word; the key layer covers "card": "…" fields.
			if hyphenGlued(s, m.Start, m.End) || !cardShaped(s, m.Start, m.End) {
				continue
			}
		case "phone":
			// A digit run glued to a letter/digit, or '-'-joined to a neighbouring group, is part of an
			// identifier (a UUID such as 0XXXXXXX-XXab-4…), not a phone number.
			if m.End < len(s) && isAlnum(s[m.End]) || m.Start > 0 && isAlnum(s[m.Start-1]) || hyphenGlued(s, m.Start, m.End) {
				continue
			}
		case "ipv4", "ipv6":
			if !publicAddr(s[m.Start:m.End]) {
				continue
			}
		case "iban":
			if s[m.Start] < 'A' || s[m.Start] > 'Z' || s[m.Start+1] < 'A' || s[m.Start+1] > 'Z' {
				continue
			}
		}
		out = append(out, Span{Class: cls, Start: m.Start, End: m.End, Source: "floor"})
	}
	out = append(out, usSSNSpans(s)...)
	out = append(out, euSpans(s)...)
	floor := out[:len(out):len(out)] // the key layers may accept a field because the floor hit inside it
	out = append(out, c.keySpans(s, floor)...)
	out = append(out, c.formSpans(s)...)
	out = append(out, c.sqlSpans(s, floor)...)
	out = append(out, c.execSpans(s)...)
	out = append(out, c.tableSpans(s)...)
	out = append(out, c.arraySpans(s)...)
	out = append(out, secretSpans(s)...)
	return c.finalize(s, out)
}

func (c *Classifier) finalize(s string, out []Span) []Span {
	out = merge(out)
	if c.canary != nil {
		for i := range out {
			out[i].Canary = c.canary.MatchString(s[out[i].Start:out[i].End])
		}
	}
	if c.allow != nil && len(out) > 0 {
		kept := out[:0]
		for _, sp := range out {
			if c.allow(sp.Class, sp.Kind, sp.Canary) {
				kept = append(kept, sp)
			}
		}
		out = kept
	}
	return out
}

// Redact replaces every classified value by its marker. This is the seam: func(b []byte) []byte.
func (c *Classifier) Redact(b []byte) []byte {
	out, _ := c.RedactWithSpans(b)
	return out
}

// RedactWithSpans runs Find once and returns both the redacted bytes and the
// matched spans.
func (c *Classifier) RedactWithSpans(b []byte) ([]byte, []Span) {
	spans := c.Find(b)
	if len(spans) == 0 {
		return b, nil
	}
	return renderRedacted(b, spans), spans
}

// hyphenGlued reports a digit run with '-' on either side: a UUID or identifier segment, not a card.
func hyphenGlued(s string, start, end int) bool {
	return (start > 0 && s[start-1] == '-') || (end < len(s) && s[end] == '-')
}

// usSSNSpans finds a free-text US SSN (AAA-GG-SSSS) standing alone (not part
// of a hyphen-joined id such as a UUID); area 000/666/9xx, group 00 and serial
// 0000 are never issued, so they don't count. A hand scan keyed on '-' keeps
// it off the whole-body regexp walk (~40% of the throughput headroom).
func usSSNSpans(s string) []Span {
	var out []Span
	n := len(s)
	for p := strings.IndexByte(s, '-'); p >= 0 && p+1 < n; {
		start, end := p-3, p+8 // AAA-GG-SSSS: p is the first hyphen
		if start >= 0 && end <= n && s[p+3] == '-' && allDigits(s[start:p]) && allDigits(s[p+1:p+3]) && allDigits(s[p+4:end]) &&
			(start == 0 || !isAlnum(s[start-1])) && (end == n || !isAlnum(s[end])) && !hyphenGlued(s, start, end) {
			area, group, serial := s[start:p], s[p+1:p+3], s[p+4:end]
			if area != "000" && area != "666" && area[0] != '9' && group != "00" && serial != "0000" {
				out = append(out, Span{Class: "ssn", Start: start, End: end, Source: "floor"})
				q := strings.IndexByte(s[end:], '-')
				if q < 0 {
					return out
				}
				p = end + q
				continue
			}
		}
		q := strings.IndexByte(s[p+1:], '-')
		if q < 0 {
			return out
		}
		p += 1 + q
	}
	return out
}

func allDigits(v string) bool {
	for i := 0; i < len(v); i++ {
		if !isDigit(v[i]) {
			return false
		}
	}
	return len(v) > 0
}

func isAlnum(b byte) bool {
	return isDigit(b) || (b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z') || b == '_'
}

var cardWord = regexp.MustCompile(`(?i)(card|pan\b|ccn|credit|cc_?num)`)

// cardShaped: grouped like a printed card (4532 0151 1283 0366), or a card-ish word within 32 bytes before it.
func cardShaped(s string, start, end int) bool {
	v := s[start:end]
	for i := 0; i < len(v); i++ {
		if v[i] == ' ' || v[i] == '-' {
			return true
		}
	}
	lo := start - 32
	if lo < 0 {
		lo = 0
	}
	return cardWord.MatchString(s[lo:start])
}

// cgnat is the shared address space (RFC 6598), used by tailnets and carrier NAT: not a person's address.
var cgnat = netip.MustParsePrefix("100.64.0.0/10")

// publicAddr: private, CGNAT, loopback, link-local, unspecified and multicast addresses are not personal data.
func publicAddr(v string) bool {
	a, err := netip.ParseAddr(v)
	if err != nil {
		return false
	}
	return !a.IsPrivate() && !cgnat.Contains(a.Unmap()) && !a.IsLoopback() && !a.IsLinkLocalUnicast() && !a.IsLinkLocalMulticast() && !a.IsUnspecified() && !a.IsMulticast()
}

// merge sorts by start and resolves overlaps: the span that starts first wins, then the longer one.
func merge(sp []Span) []Span {
	if len(sp) < 2 {
		return sp
	}
	sort.Slice(sp, func(i, j int) bool {
		if sp[i].Start != sp[j].Start {
			return sp[i].Start < sp[j].Start
		}
		return sp[i].End > sp[j].End
	})
	out := sp[:1]
	for _, s := range sp[1:] {
		last := &out[len(out)-1]
		if s.Start < last.End { // overlap: keep the earlier/longer one, but let a key span widen a floor span
			if s.End > last.End && s.Source != "floor" {
				last.End, last.Class, last.Kind, last.Source = s.End, s.Class, s.Kind, s.Source
			}
			continue
		}
		out = append(out, s)
	}
	return out
}
