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
)

// The tracer renders a query result as text: one line of column names, then one line per row, values
// separated by commas and an absent value written [NULL]:
//
//	id,name,email,phone
//	45,Ada Lovelace,ada@example.org,[NULL]
//
// The column names are the key context of every value below them.

const maxTableCols = 200

// tableHeader returns the column names if the first line of s is a header, and where the rows begin.
func tableHeader(s string) ([]string, int) {
	nl := strings.IndexByte(s, '\n')
	if nl < 3 || nl > 4000 {
		return nil, 0
	}
	head := s[:nl]
	if strings.IndexByte(head, ',') < 0 {
		return nil, 0
	}
	cols := strings.Split(head, ",")
	if len(cols) > maxTableCols {
		return nil, 0
	}
	for _, c := range cols {
		if c == "" || len(c) > 64 {
			return nil, 0
		}
		for i := 0; i < len(c); i++ {
			if b := c[i]; (b != '_' && b != '.' && !isDigit(b) && (b < 'a' || b > 'z') && (b < 'A' || b > 'Z')) || (i == 0 && isDigit(b)) {
				return nil, 0
			}
		}
	}
	return cols, nl + 1
}

func (c *Classifier) tableSpans(s string) []Span {
	cols, pos := tableHeader(s)
	if cols == nil {
		return nil
	}
	among := personal(cols) >= minPlainSiblings
	class := func(col, v string) (string, bool) {
		if v == "" || v == "[NULL]" {
			return "", false
		}
		return c.boundClass(col, v, among)
	}
	var out []Span
	for pos < len(s) {
		end := strings.IndexByte(s[pos:], '\n')
		last := end < 0
		if last {
			end = len(s) - pos
		}
		line := s[pos : pos+end]
		if last {
			line = strings.TrimSuffix(line, "... [TRUNCATED]") // the last row may be cut
		}
		// offsets of the values
		var a []int
		start := 0
		for i := 0; i <= len(line); i++ {
			if i == len(line) || line[i] == ',' {
				a = append(a, start, i)
				start = i + 1
			}
		}
		n := len(a) / 2
		switch {
		case n == len(cols) || (last && n < len(cols)):
			for k := 0; k < n; k++ {
				if cls, ok := class(cols[k], line[a[2*k]:a[2*k+1]]); cls != "" && ok {
					out = append(out, spanFor(cls, pos+a[2*k], pos+a[2*k+1], "sql"))
				}
			}
		case n > len(cols):
			// a value holds a comma: the columns no longer line up. Only values whose class recognises
			// them are taken, wherever they stand in the row.
			for _, col := range cols {
				want, _ := classifyKey(col, "x")
				if !strict[want] {
					continue
				}
				for k := 0; k < n; k++ {
					v := line[a[2*k]:a[2*k+1]]
					if cls, ok := classifyKey(col, v); cls == want && ok {
						out = append(out, spanFor(cls, pos+a[2*k], pos+a[2*k+1], "sql"))
					}
				}
			}
		}
		if last {
			break
		}
		pos += end + 1
	}
	return out
}
