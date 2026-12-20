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
	"strconv"
	"strings"
	"sync"
)

// The tracer renders an executed prepared statement as one text:
//
//	query=[insert into payments (ref, name, email, pan) values ($1, $2, $3, $4)] params=[r-1, Ada Lovelace, ada@example.org, 4000…]
//
// The statement names a column for every placeholder, which is the key context the JSON layer has: the value
// bound to "pan" is a card number without any card-ish word next to it. Values are separated by ", " and may
// contain ", " themselves; execSpans resolves that with the columns whose values can be validated.
var (
	execParams  = "] params=["
	insertCols  = regexp.MustCompile(`(?is)^\s*insert\s+into\s+[\w."]+\s*\(([^)]{1,1000})\)\s*values\s*\(([^)]{1,1000})\)`)
	placeholder = regexp.MustCompile(`^\$(\d{1,3})$`)
	colEquals   = regexp.MustCompile(`(?i)([\w."]{1,64})\s*(?:=|<>|!=|<=|>=|<|>|\bi?like\b)\s*\$(\d{1,3})`)
)

// plainPersonal are field names that carry personal data of the entity the record itself describes. A
// qualified name (owner_email, billing_city) points at another entity and does not count: a run with an
// owner's e-mail still has a title for a name.
var plainPersonal = map[string]bool{
	"email": true, "e_mail": true, "mail": true, "phone": true, "mobile": true, "tel": true, "telephone": true, "fax": true,
	"street": true, "street2": true, "address": true, "zip": true, "postcode": true, "postal_code": true, "city": true, "town": true,
	"birthday": true, "birthdate": true, "dob": true, "date_of_birth": true, "iban": true, "pan": true, "vat": true,
}

// ownField returns a field name without a qualifier that still describes the record's own subject:
// work_email and private_street belong to the person the record is about, owner_email does not.
func ownField(k string) string {
	k = lower(k)
	for _, q := range []string{"work_", "private_", "home_", "mobile_", "office_", "personal_", "business_"} {
		if rest, ok := strings.CutPrefix(k, q); ok {
			return rest
		}
	}
	return k
}

// personal says how many of the fields are plain personal fields of the record.
func personal(cols []string) int {
	n := 0
	for _, c := range cols {
		if plainPersonal[ownField(c)] {
			n++
		}
	}
	return n
}

// strict are the classes whose validator recognises the value itself, so a wrong position cannot pass.
var strict = map[string]bool{"email": true, "ccn": true, "iban": true, "dob": true, "ipv4": true}

// stmtColumns reads which column each placeholder of a statement is bound to, and all column names.
func stmtColumns(stmt string) (map[int]string, []string) {
	col := map[int]string{}
	var cols []string
	if m := insertCols.FindStringSubmatch(stmt); m != nil {
		names, vals := strings.Split(m[1], ","), strings.Split(m[2], ",")
		for i, n := range names {
			n = strings.Trim(n, " \t\r\n\"")
			cols = append(cols, n)
			if i < len(vals) {
				if p := placeholder.FindStringSubmatch(strings.TrimSpace(vals[i])); p != nil {
					k, _ := strconv.Atoi(p[1])
					col[k] = n
				}
			}
		}
	}
	for _, m := range colEquals.FindAllStringSubmatch(stmt, -1) {
		k, _ := strconv.Atoi(m[2])
		if _, ok := col[k]; !ok {
			n := strings.Trim(m[1], `"`)
			col[k] = n
			cols = append(cols, n)
		}
	}
	return col, cols
}

// boundClass classifies the value bound to a column. among says the statement carries at least two other
// personal columns, which makes a bare "name" a person's name.
func (c *Classifier) boundClass(col, v string, among bool) (string, bool) {
	if col == "" {
		return "", false
	}
	if cls, _, ok := c.classifyCustom(col, v); ok {
		return cls, true
	}
	if cls, _, ok := classifySecret(col, v); ok {
		return cls, true
	}
	if among && strings.EqualFold(col, "name") {
		return "name", len(v) >= 2 && !isDigit(v[0])
	}
	return classifyKey(col, v)
}

// execStatement returns the statement text of an Execute rendering and where its parameters begin.
func execStatement(s string) (string, int, bool) {
	if !strings.HasPrefix(s, "query=[") {
		return "", 0, false
	}
	cut := strings.LastIndex(s, execParams)
	if cut < 0 {
		return "", 0, false
	}
	return s[len("query=["):cut], cut + len(execParams), true
}

func (c *Classifier) execSpans(s string) []Span {
	stmt, body, ok := execStatement(s)
	if !ok {
		return nil
	}
	col, cols := stmtColumns(stmt)
	if len(col) == 0 {
		return nil
	}
	maxParam := 0
	for k := range col {
		if k > maxParam {
			maxParam = k
		}
	}
	// tokens with their offsets in s
	end := len(s)
	if strings.HasSuffix(s, "]") {
		end--
	}
	type tok struct{ a, b int }
	var toks []tok
	for a := body; a <= end; {
		i := strings.Index(s[a:end], ", ")
		if i < 0 {
			toks = append(toks, tok{a, end})
			break
		}
		toks = append(toks, tok{a, a + i})
		a += i + 2
	}
	among := personal(cols) >= minPlainSiblings
	class := func(k int, v string) (string, bool) { return c.boundClass(col[k], v, among) }
	// assign(extra, at): parameter number `at` takes `extra` more tokens than one
	assign := func(extra, at int) ([]Span, bool) {
		var out []Span
		good := true
		t := 0
		for k := 1; k <= maxParam && t < len(toks); k++ {
			a, b := toks[t].a, toks[t].b
			if k == at {
				if t+extra >= len(toks) {
					return nil, false
				}
				b = toks[t+extra].b
				t += extra
			}
			t++
			cls, valid := class(k, s[a:b])
			if cls == "" {
				continue
			}
			if !valid {
				if strict[cls] {
					good = false
				}
				continue
			}
			out = append(out, spanFor(cls, a, b, "sql"))
		}
		return out, good
	}
	extra := len(toks) - maxParam
	if extra <= 0 {
		out, _ := assign(0, 0)
		return out
	}
	// more tokens than parameters: one value holds the separators. Accept the reading under which every
	// column with a recognisable value has one, if exactly one reading does; otherwise keep only those.
	// Several readings can fit when the value with the separators has no recognisable form. They agree on
	// every value before it, so what all of them say is kept.
	var common []Span
	fits := 0
	for at := 1; at <= maxParam; at++ {
		out, good := assign(extra, at)
		if !good {
			continue
		}
		if fits++; fits == 1 {
			common = out
			continue
		}
		keep := common[:0]
		for _, a := range common {
			for _, b := range out {
				if a == b {
					keep = append(keep, a)
					break
				}
			}
		}
		common = keep
	}
	if fits > 0 {
		return common
	}
	var out []Span
	for k, colName := range col {
		cls, _ := classifyKey(colName, "x")
		if !strict[cls] {
			continue
		}
		_ = k
		for _, t := range toks {
			if got, valid := classifyKey(colName, s[t.a:t.b]); got == cls && valid {
				out = append(out, spanFor(cls, t.a, t.b, "sql"))
			}
		}
	}
	return out
}

// The tracer renders the Bind of a prepared statement as
//
//	portal= statement=NAME parameters=[[format=kText value=V1], [format=kText value=V2], …]
//
// with exact value boundaries and no column names. The columns are in the Execute row that follows on the
// same connection. Statements remembers, per connection, the columns of each statement name once an Execute
// has shown them, so later Binds of that statement are read by column.
type Statements struct {
	mu    sync.Mutex
	conns map[string]*pgConn
}

type pgConn struct {
	lastBind string
	byName   map[string]pgStmt
}

type pgStmt struct {
	col   map[int]string
	among bool
}

const maxPGConns = 4096

var bindName = regexp.MustCompile(`(?:^| )statement=(\S*) parameters=\[`)

// FindPG classifies the request text of one PostgreSQL row. conn names the connection the row belongs to
// (process and connection id, or process and client address and port); cmd is the row's command.
func (c *Classifier) FindPG(st *Statements, conn, cmd, req string) []Span {
	if cmd != "Bind" {
		out := c.Find([]byte(req))
		if st != nil && cmd == "Execute" {
			if stmt, _, ok := execStatement(req); ok {
				if col, cols := stmtColumns(stmt); len(col) > 0 {
					pc := st.conn(conn)
					st.mu.Lock()
					pc.byName[pc.lastBind] = pgStmt{col: col, among: personal(cols) >= minPlainSiblings}
					st.mu.Unlock()
				}
			}
		}
		return out
	}
	m := bindName.FindStringSubmatchIndex(req)
	if m == nil {
		return c.Find([]byte(req))
	}
	var known pgStmt
	if st != nil {
		pc := st.conn(conn)
		st.mu.Lock()
		pc.lastBind = req[m[2]:m[3]]
		known = pc.byName[pc.lastBind]
		st.mu.Unlock()
	}
	// Every parameter is read on its own, by its column if an Execute has named it and by its form otherwise.
	var out []Span
	const open, sep = "[format=", "], "
	pos := m[1]
	for k := 1; pos < len(req) && strings.HasPrefix(req[pos:], open); k++ {
		v := strings.Index(req[pos:], " value=")
		if v < 0 {
			break
		}
		a := pos + v + len(" value=")
		b, next := a+len(strings.TrimRight(req[a:], "]")), len(req)
		if i := strings.Index(req[a:], sep+open); i >= 0 {
			b, next = a+i, a+i+len(sep)
		}
		if cls, valid := c.boundClass(known.col[k], req[a:b], known.among); cls != "" && valid {
			out = append(out, spanFor(cls, a, b, "sql"))
		} else {
			for _, sp := range c.Find([]byte(req[a:b])) {
				sp.Start, sp.End = sp.Start+a, sp.End+a
				out = append(out, sp)
			}
		}
		pos = next
	}
	return c.finalize(req, out)
}

// conn returns the memory of one connection, creating it. The whole memory is dropped when it holds more
// connections than maxPGConns: a statement is then read by form until its next Execute.
func (st *Statements) conn(name string) *pgConn {
	st.mu.Lock()
	defer st.mu.Unlock()
	if st.conns == nil || len(st.conns) > maxPGConns {
		st.conns = map[string]*pgConn{}
	}
	pc := st.conns[name]
	if pc == nil {
		pc = &pgConn{byName: map[string]pgStmt{}}
		st.conns[name] = pc
	}
	return pc
}
