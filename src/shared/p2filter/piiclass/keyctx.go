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
	"regexp"
	"strings"

	"px.dev/pixie/src/shared/p2filter/piiclass/internal/pii"
)

// A keyRule classifies a value by the name of the field that carries it. Order matters: the first rule whose
// key regex matches wins (ip_address must be ipv4 before the address rule sees it). trig are the lower-case
// substrings one of which a key must contain before the regex is even tried: most keys ("id", "params", "N")
// fail every trigger in a few byte compares.
type keyRule struct {
	class string
	trig  []string
	key   *regexp.Regexp
	ok    func(v string) bool // validator on the (decoded) value; nil accepts
}

var (
	hashish = regexp.MustCompile(`^[0-9a-fA-F]{32,64}$|^[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}$`)
	// a pseudonymised or opaque field: never personal data (ADR-0028 is the point of *_hash)
	opaqueKey = regexp.MustCompile(`(?i)_(hash|hmac|digest|uuid|ref|token|key)$`)
	idKey     = regexp.MustCompile(`(?i)(^|_)id$`)
	dateRE    = regexp.MustCompile(`^(?:\d{4}-\d{2}-\d{2}|\d{1,2}[./-]\d{1,2}[./-]\d{4})(?:[T ].*)?$`)
	phoneRE   = regexp.MustCompile(`^[+(]?[0-9][0-9 ()./-]{5,24}$`)
	emailRE   = regexp.MustCompile(`^[^@\s]{1,64}@[^@\s]+\.[A-Za-z]{2,}$`)
	ssnRE     = regexp.MustCompile(`^[0-9A-Za-z][0-9A-Za-z -]{5,24}$`)
	digits    = regexp.MustCompile(`[0-9]`)
)

func countDigits(v string) int { return len(digits.FindAllStringIndex(v, -1)) }

var keyRules = []keyRule{
	{"ipv4", []string{"ip"}, regexp.MustCompile(`(?i)ip_?addr|client_?ip|remote_?ip|source_?ip`), publicAddr},
	{"email", []string{"mail"}, regexp.MustCompile(`(?i)e-?mail`), func(v string) bool { return emailRE.MatchString(v) || strings.Contains(v, "@") }}, // "Name <addr>" display forms: the whole value is the e-mail field
	{"phone", []string{"phone", "mobile", "tel", "msisdn", "fax"}, regexp.MustCompile(`(?i)phone|mobile|^tel$|telefon|msisdn|fax`), func(v string) bool { return phoneRE.MatchString(v) && countDigits(v) >= 6 }},
	{"ccn", []string{"card", "pan", "cc", "credit"}, regexp.MustCompile(`(?i)card_?(no|num|number)?$|^pan$|cc_?num|credit`), func(v string) bool { return pii.ValidCard(strings.NewReplacer(" ", "", "-", "").Replace(v)) }},
	{"iban", []string{"iban", "bank"}, regexp.MustCompile(`(?i)iban|bank_?acc`), func(v string) bool { return pii.ValidIBAN(strings.ReplaceAll(v, " ", "")) }},
	{"ssn", []string{"ssn", "social", "national", "tax", "citizen", "passport", "nir", "svnr"}, regexp.MustCompile(`(?i)^ssn$|social_?sec|national_?id|tax_?id|citizen_?id|passport|^nir$|svnr`), func(v string) bool { return ssnRE.MatchString(v) && countDigits(v) >= 6 }},
	{"dob", []string{"dob", "birth"}, regexp.MustCompile(`(?i)^dob$|birth`), dateRE.MatchString},
	// bare "name" is NOT a person key: applications use it for titles (a simulation, a run, a file)
	{"name", []string{"name"}, regexp.MustCompile(`(?i)(first|last|full|sur|owner|user|display|given|family|contact|customer|person|real)_?name$`), func(v string) bool { return len(v) >= 2 && !isDigit(v[0]) }},
	{"address", []string{"address", "street", "zip", "post", "city", "town"}, regexp.MustCompile(`(?i)(^|_)address$|street|^zip|postcode|postal|^city$|^town$`), func(v string) bool { return len(v) >= 3 }},
}

func isDigit(b byte) bool { return b >= '0' && b <= '9' }

func lower(s string) string {
	for i := 0; i < len(s); i++ {
		if s[i] >= 'A' && s[i] <= 'Z' {
			return strings.ToLower(s)
		}
	}
	return s
}

// classify returns the class for a key/value pair, or "" when the field is not personal data.
func classify(key, value string) string {
	cls, valid := classifyKey(key, value)
	if !valid {
		return ""
	}
	return cls
}

// classifyKey returns the class the KEY names ("" when the field is not personal data: no rule, an opaque or
// identifier field, a hash value) and whether the VALUE passes that class's validator.
func classifyKey(key, value string) (string, bool) {
	lk := lower(key)
	for _, r := range keyRules {
		hit := false
		for _, t := range r.trig {
			if strings.Contains(lk, t) {
				hit = true
				break
			}
		}
		if !hit || !r.key.MatchString(key) {
			continue
		}
		if opaqueKey.MatchString(key) || hashish.MatchString(value) || isRedactedMarker(value) || isPlaceholderToken(value) {
			return "", false
		}
		if r.class != "ssn" && idKey.MatchString(key) { // customer_id, card_id, address_id: identifiers, not values
			return "", false
		}
		return r.class, r.ok == nil || r.ok(value)
	}
	return "", false
}

// accept: a key-named field is redacted whole when its value passes the validator, or when the floor already
// found a value of that class inside it ("+43… or +43…", "Name <addr>") — the field is the unit, not the hit.
func accept(cls string, valid bool, vs, ve int, floor []Span) bool {
	if cls == "" {
		return false
	}
	if valid {
		return true
	}
	for _, f := range floor {
		if f.Class == cls && f.Start >= vs && f.End <= ve {
			return true
		}
	}
	return false
}

// key=value in a query string or form body (form bodies are short; the JSON path below is regex-free)
var formKV = regexp.MustCompile(`(?:^|[?&\r\n])([A-Za-z0-9_.\-]{1,40})=([^&\s]{1,200})`)

const maxKey, maxVal = 40, 200

// scanJSONPairs walks s once and calls fn for every "key": "string" and "key": 123456 pair, nested objects
// included. Linear, no regex, no allocation. A key or value longer than the bounds is skipped, not truncated.
func scanJSONPairs(s string, fn func(key string, vs, ve int)) {
	n := len(s)
	i := 0
	for i < n {
		q := strings.IndexByte(s[i:], '"')
		if q < 0 {
			return
		}
		ks := i + q + 1
		ke := ks
		for ke < n && s[ke] != '"' && s[ke] != '\\' && ke-ks <= maxKey {
			ke++
		}
		if ke >= n || s[ke] != '"' || ke == ks { // not a plain key: resume after what we read
			i = ke + 1
			continue
		}
		j := ke + 1
		for j < n && (s[j] == ' ' || s[j] == '\t' || s[j] == '\r' || s[j] == '\n') {
			j++
		}
		if j >= n || s[j] != ':' {
			i = ke + 1
			continue
		}
		j++
		for j < n && (s[j] == ' ' || s[j] == '\t' || s[j] == '\r' || s[j] == '\n') {
			j++
		}
		if j >= n {
			return
		}
		switch {
		case s[j] == '"':
			vs := j + 1
			ve := vs
			for ve < n && s[ve] != '"' && ve-vs <= maxVal {
				if s[ve] == '\\' {
					ve++
				}
				ve++
			}
			if ve < n && s[ve] == '"' && ve > vs {
				fn(s[ks:ke], vs, ve)
			}
			i = ve + 1
		case isDigit(s[j]) || s[j] == '+':
			vs := j
			ve := j + 1
			for ve < n && isDigit(s[ve]) {
				ve++
			}
			if ve-vs >= 6 && ve-vs <= 19 && (ve >= n || (s[ve] != '.' && s[ve] != '-')) {
				fn(s[ks:ke], vs, ve)
			}
			i = ve
		default:
			i = j
		}
	}
}

// schemeValueOffset returns the byte offset inside val where the credential
// begins after a leading "Bearer " or "Basic " authorization scheme prefix so
// redacting JSON/form Authorization headers preserves the scheme prefix.
func schemeValueOffset(val string) (int, string, bool) {
	m := scheme.FindStringSubmatchIndex(val)
	if m == nil || m[0] != 0 {
		return 0, "", false
	}
	cred := val[m[4]:m[5]]
	if strings.EqualFold(val[m[2]:m[3]], "basic") {
		return m[4], "password", true
	}
	if jwtRE.MatchString(cred) && validJWT(jwtRE.FindString(cred)) {
		return m[4], "jwt", true
	}
	return m[4], "token", true
}

func (c *Classifier) keySpans(s string, floor []Span) []Span {
	var out []Span
	hasCustom := len(c.custom) > 0
	if strings.IndexByte(s, '"') >= 0 {
		scanJSONPairs(s, func(key string, vs, ve int) {
			if hasCustom {
				if cls, kind, ok := c.classifyCustom(key, s[vs:ve]); ok {
					if kind == "secret" {
						if off, scls, sok := schemeValueOffset(s[vs:ve]); sok {
							out = append(out, Span{Class: scls, Kind: "secret", Start: vs + off, End: ve, Source: "key"})
							return
						}
					}
					out = append(out, Span{Class: cls, Kind: kind, Start: vs, End: ve, Source: "key"})
					return
				}
			}
			if cls, kind, ok := classifySecret(key, s[vs:ve]); ok {
				if off, scls, sok := schemeValueOffset(s[vs:ve]); sok {
					out = append(out, Span{Class: scls, Kind: kind, Start: vs + off, End: ve, Source: "key"})
					return
				}
				out = append(out, Span{Class: cls, Kind: kind, Start: vs, End: ve, Source: "key"})
				return
			}
			cls, valid := classifyKey(key, s[vs:ve])
			if cls == "" && (key == "name" || key == "Name") && contactRecord(s, vs) {
				// a bare "name" is a title in most objects; in a contact record it is who the record is about
				if v := s[vs:ve]; len(v) >= 2 && !isDigit(v[0]) {
					cls, valid = "name", true
				}
			}
			if accept(cls, valid, vs, ve, floor) {
				out = append(out, Span{Class: cls, Start: vs, End: ve, Source: "key"})
			}
		})
	}
	form := isForm(s)
	if form || (hasCustom && strings.IndexByte(s, '=') > 0) {
		for _, m := range formKV.FindAllStringSubmatchIndex(s, -1) {
			key := s[m[2]:m[3]]
			dec := formDecode(s[m[4]:m[5]])
			if hasCustom {
				if cls, kind, ok := c.classifyCustom(key, dec); ok {
					out = append(out, Span{Class: cls, Kind: kind, Start: m[4], End: m[5], Source: "key"})
					continue
				}
			}
			if !form {
				continue
			}
			if cls, kind, ok := classifySecret(key, dec); ok {
				out = append(out, Span{Class: cls, Kind: kind, Start: m[4], End: m[5], Source: "key"})
				continue
			}
			cls, valid := classifyKey(key, dec)
			if accept(cls, valid, m[4], m[5], floor) {
				out = append(out, Span{Class: cls, Start: m[4], End: m[5], Source: "key"})
			}
		}
	}
	return out
}

// minPlainSiblings is how many plain personal columns a statement or a result needs beside a bare "name"
// for the name to be taken as a person's.
const minPlainSiblings = 3

// contactRecord says the JSON object around position i is a contact record: it has a plain address field and
// a plain e-mail or phone field. A title with an owner's e-mail (owner_email is not a plain field), or an
// object without an address, is not one. The rule cannot tell a person from a firm: a firm's contact record
// has its name marked too. The object is the text between the braces nearest to i.
func contactRecord(s string, i int) bool {
	a := strings.LastIndexByte(s[:i], '{')
	if a < 0 {
		return false
	}
	b := strings.IndexByte(s[i:], '}')
	if b < 0 {
		b = len(s) - i
	}
	if b > 4000 {
		b = 4000
	}
	where, reach := false, false
	scanJSONKeys(s[a:i+b], func(key string) {
		switch ownField(key) {
		case "street", "street2", "address", "zip", "postcode", "postal_code", "city", "town":
			where = true
		case "email", "e_mail", "mail", "phone", "mobile", "tel", "telephone":
			reach = true
		}
	})
	return where && reach
}

// scanJSONKeys calls fn for every "key": in s, whatever the value is.
func scanJSONKeys(s string, fn func(key string)) {
	for i := 0; i < len(s); {
		q := strings.IndexByte(s[i:], '"')
		if q < 0 {
			return
		}
		ks := i + q + 1
		ke := ks
		for ke < len(s) && s[ke] != '"' && s[ke] != '\\' && ke-ks <= maxKey {
			ke++
		}
		if ke >= len(s) || s[ke] != '"' {
			i = ke + 1
			continue
		}
		j := ke + 1
		for j < len(s) && (s[j] == ' ' || s[j] == '\t') {
			j++
		}
		if j < len(s) && s[j] == ':' && ke > ks {
			fn(s[ks:ke])
		}
		i = ke + 1
	}
}
