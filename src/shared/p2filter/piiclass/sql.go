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
)

// The backend→database hop (ADR-0028) carries SQL text. Two statement shapes give a column name for every
// value, which is the same key context the JSON layer uses:
//
//	INSERT INTO t (col, col2) VALUES ('v', 'v2'), (...)     column list → values, positionally
//	UPDATE t SET col = 'v', col2 = 'v2' WHERE ...            col = 'v' pairs
//
// Only quoted string values are read; a national phone number or a name in clear in such a value is found by
// its column name. Prepared statements ($1, $2) carry no values here — their bind values arrive as pg-wire
// parameters, which the stream exposes as separate rows the floor reads on its own.
var (
	insertRE = regexp.MustCompile(`(?i)^\s*INSERT\s+INTO\s+[\w."]+\s*\(([^)]{1,1000})\)\s*VALUES\s*\(`)
	setPair  = regexp.MustCompile(`(?i)([\w."]{1,64})\s*=\s*'((?:[^']|''){1,200})'`)
)

func (c *Classifier) sqlSpans(s string, floor []Span) []Span {
	if len(s) < 12 {
		return nil
	}
	head := lower(s[:12])
	trimmed := strings.TrimLeft(head, " \t\r\n")
	var out []Span
	if strings.HasPrefix(trimmed, "insert") {
		if m := insertRE.FindStringSubmatchIndex(s); m != nil {
			cols := strings.Split(s[m[2]:m[3]], ",")
			for i := range cols {
				cols[i] = strings.Trim(cols[i], " \"`\t\r\n")
			}
			out = append(out, c.sqlTuples(s, m[1], cols, floor)...)
		}
		return out
	}
	isUpdate := strings.Contains(head, "update")
	hasCustom := len(c.custom) > 0
	if isUpdate || (hasCustom && (strings.HasPrefix(trimmed, "select") || strings.HasPrefix(trimmed, "delete"))) {
		for _, m := range setPair.FindAllStringSubmatchIndex(s, -1) {
			col := strings.Trim(s[m[2]:m[3]], "\"`")
			if i := strings.LastIndexByte(col, '.'); i >= 0 {
				col = col[i+1:]
			}
			if hasCustom {
				if cls, kind, ok := c.classifyCustom(col, s[m[4]:m[5]]); ok {
					out = append(out, Span{Class: cls, Kind: kind, Start: m[4], End: m[5], Source: "key"})
					continue
				}
			}
			if !isUpdate {
				continue
			}
			if cls, kind, ok := classifySecret(col, s[m[4]:m[5]]); ok {
				out = append(out, Span{Class: cls, Kind: kind, Start: m[4], End: m[5], Source: "key"})
				continue
			}
			cls, valid := classifyKey(col, s[m[4]:m[5]])
			if accept(cls, valid, m[4], m[5], floor) {
				out = append(out, spanFor(cls, m[4], m[5], "key"))
			}
		}
	}
	return out
}

// sqlTuples walks the VALUES tuples from position i (just after the first '('), pairing each quoted value with
// its column. Unquoted values (numbers, NULL, DEFAULT, $n) advance the column index and are left to the floor.
func (c *Classifier) sqlTuples(s string, i int, cols []string, floor []Span) []Span {
	var out []Span
	col := 0
	n := len(s)
	hasCustom := len(c.custom) > 0
	for i < n {
		switch s[i] {
		case '\'':
			vs := i + 1
			ve := vs
			for ve < n {
				if s[ve] == '\'' {
					if ve+1 < n && s[ve+1] == '\'' { // escaped quote
						ve += 2
						continue
					}
					break
				}
				ve++
			}
			if ve >= n {
				return out
			}
			if col < len(cols) && ve > vs && ve-vs <= maxVal {
				if hasCustom {
					if cls, kind, ok := c.classifyCustom(cols[col], s[vs:ve]); ok {
						out = append(out, Span{Class: cls, Kind: kind, Start: vs, End: ve, Source: "key"})
						i = ve + 1
						continue
					}
				}
				if cls, kind, ok := classifySecret(cols[col], s[vs:ve]); ok {
					out = append(out, Span{Class: cls, Kind: kind, Start: vs, End: ve, Source: "key"})
					i = ve + 1
					continue
				}
				cls, valid := classifyKey(cols[col], s[vs:ve])
				if accept(cls, valid, vs, ve, floor) {
					out = append(out, spanFor(cls, vs, ve, "key"))
				}
			}
			i = ve + 1
		case ',':
			col++
			i++
		case '(':
			col = 0 // tuple start
			i++
		case ';':
			return out
		default:
			i++
		}
	}
	return out
}
