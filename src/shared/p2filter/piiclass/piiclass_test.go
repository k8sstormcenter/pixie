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
	"testing"
)

func classes(sp []Span) string {
	var out []string
	for _, s := range sp {
		c := s.Class
		if s.Canary {
			c += ":canary"
		}
		out = append(out, c)
	}
	return strings.Join(out, ",")
}

func TestBareNameIsNotAPerson(t *testing.T) {
	c := New()
	in := []byte(`{"id":"ff6c6212-c2b7-42ef-b24f-96a469ea73c3","name":"k6 simulation","owner_name":"Maria Huber","owner_email":"maria.huber@example.at"}`)
	got := string(c.Redact(in))
	want := `{"id":"ff6c6212-c2b7-42ef-b24f-96a469ea73c3","name":"k6 simulation","owner_name":"<pii:name>","owner_email":"<pii:email>"}`
	if got != want {
		t.Fatalf("got  %s\nwant %s", got, want)
	}
}

func TestHashedFieldsAreNeverPII(t *testing.T) {
	c := New()
	in := []byte(`{"owner_name_hash":"9caeb29ffcf403dafaac1b516aee8939304e94482e1978e168f29d8cddd9da4b","owner_email_hash":"d126657fdb10f4fac417281cc3c4d935734f1d308076ab0ffbd36b9532a309aa","address_id":"8d89669b-1f2e-4c1d-9a1b-2f3c4d5e6f70"}`)
	if sp := c.Find(in); len(sp) != 0 {
		t.Fatalf("expected no spans, got %s", classes(sp))
	}
}

func TestLuhnRunGluedToHyphenIsNotACard(t *testing.T) {
	c := New()
	in := []byte(`{"ref":"a1b2-4532015112830366-c3d4","card":"4532015112830366"}`)
	if got := classes(c.Find(in)); got != "ccn" {
		t.Fatalf("want exactly one ccn (the card field), got %q", got)
	}
}

func TestBareDigitRunNeedsCardContext(t *testing.T) {
	c := New()
	// 4532015112830366 is Luhn-valid with a Visa prefix: as a bare id it is not a card, under a card key or word it is
	cases := map[string]string{
		`{"ns":"4532015112830366"}`:                                 "",
		`{"snowflake":4532015112830366}`:                            "",
		`{"card":"4532015112830366"}`:                               "ccn",
		`{"pan":4532015112830366}`:                                  "ccn",
		`{"x":"4532 0151 1283 0366"}`:                               "ccn",
		`INSERT INTO pay (card_number) VALUES ('4532015112830366')`: "ccn",
		`card=4532015112830366&x=1`:                                 "ccn",
	}
	for in, want := range cases {
		if got := classes(c.Find([]byte(in))); got != want {
			t.Errorf("%s: got %q want %q", in, got, want)
		}
	}
}

func TestDecoysDoNotFire(t *testing.T) {
	c := New()
	in := []byte(`{"ts":1793985580,"ns":1793985580123456789,"sha":"` + strings.Repeat("ab12", 16) + `","ver":"10.0.256.1","order":"ORD-123-45-6789","bad":"4111111111111112","node":"10.42.0.235","lo":"127.0.0.1","link":"169.254.169.254","ports":"8080 8443 9090 3000"}`)
	if sp := c.Find(in); len(sp) != 0 {
		t.Fatalf("decoys fired: %s", classes(sp))
	}
}

func TestFormBodyDecoded(t *testing.T) {
	c := New()
	in := []byte("POST /api/runs?search=grid+load&page=2 HTTP/1.1\r\nHost: commons-grid\r\nContent-Type: application/x-www-form-urlencoded\r\n\r\nemail=maria.huber%40example.at&card=4532+0151+1283+0366&phone=%2B43+664+123+4567&note=hello+world&id=ff6c6212-c2b7-42ef-b24f-96a469ea73c3")
	got := string(c.Redact(in))
	want := "POST /api/runs?search=grid+load&page=2 HTTP/1.1\r\nHost: commons-grid\r\nContent-Type: application/x-www-form-urlencoded\r\n\r\nemail=<pii:email>&card=<pii:ccn>&phone=<pii:phone>&note=hello+world&id=ff6c6212-c2b7-42ef-b24f-96a469ea73c3"
	if got != want {
		t.Fatalf("got  %q\nwant %q", got, want)
	}
}

func TestQueryStringWithoutKeyHint(t *testing.T) {
	c := New()
	in := []byte("GET /api/search?q=maria.huber%40example.at&x=1 HTTP/1.1\r\n")
	if got := string(c.Redact(in)); got != "GET /api/search?q=<pii:email>&x=1 HTTP/1.1\r\n" {
		t.Fatalf("got %q", got)
	}
}

func TestCanaryMarker(t *testing.T) {
	c := New(WithCanary(regexp.MustCompile(`(?i)adr-canary`)))
	in := []byte(`{"owner_name":"ADR Canary x7q2","owner_email":"adr-canary-x7q2@example.invalid","other":"lukas.gruber@example.org"}`)
	if got := classes(c.Find(in)); got != "name,email:canary,email" {
		t.Fatalf("got %q", got)
	}
}

func TestPostgresStatementAndRow(t *testing.T) {
	c := New()
	in := []byte("INSERT INTO runs (id, owner_email, owner_phone) VALUES ('ff6c6212-c2b7-42ef-b24f-96a469ea73c3', 'maria.huber@example.at', '+436641234567')")
	if got := classes(c.Find(in)); got != "email,phone" {
		t.Fatalf("got %q", got)
	}
}

func TestSQLColumnContext(t *testing.T) {
	c := New()
	cases := map[string]string{
		// national phone and a name in clear, found by their column names; the hash column is left alone
		`INSERT INTO runs (id, owner_name, owner_phone, owner_email_hash, created) VALUES ('ff6c6212-c2b7-42ef-b24f-96a469ea73c3', 'Maria Huber', '0664/1234567', 'd126657fdb10f4fac417281cc3c4d935734f1d308076ab0ffbd36b9532a309aa', 1793985580)`: "name,phone",
		// two tuples
		`INSERT INTO m (id, mobile) VALUES (1, '0664 123 4567'), (2, '0699 765 4321')`: "phone,phone",
		// UPDATE pairs; an escaped quote inside a value
		`UPDATE runs SET owner_name = 'O''Brien', note = 'x' WHERE id = 7`: "name",
		// a prepared statement carries no values
		`INSERT INTO runs (owner_phone) VALUES ($1)`: "",
	}
	for in, want := range cases {
		if got := classes(c.Find([]byte(in))); got != want {
			t.Errorf("%s\n  got %q want %q", in, got, want)
		}
	}
}

func TestKeyContextClasses(t *testing.T) {
	c := New()
	in := []byte(`{"phone":"0664 123 4567","mobile":"0664/1234567","dob":"1985-03-14","birth_date":"14.03.1985","address":"Hauptstrasse 12, 1010 Wien","iban":"AT61 1904 3002 3457 3201","national_id":"078-05-1120","client_ip":"203.0.113.5","ip_address":"10.0.0.7","tel":4366412345678,"card_id":"c-9"}`)
	if got := classes(c.Find(in)); got != "phone,phone,dob,dob,address,iban,ssn,ipv4,phone" {
		t.Fatalf("got %q", got)
	}
}

func TestNoCollateralOnScript(t *testing.T) {
	c := New()
	js := []byte(`</span></header>${kpiStrip([{l:'Members',v:R.members.length,s:Object.entries(byTier).map(([k,v])=>` + "`${v} ${k}`" + `).join(', ')},{l:'Providers',v:provs.length,s:` + "`${fmtN(DYN.sum(provs.map(m=>m.capacity)))} units pledged / month`" + `}])} const ids=["0e1f2a3b-4c5d-4e6f-8a9b-0c1d2e3f4a5b"]; const t0=1793985580123; version="10.0.256.1"; sha="` + strings.Repeat("9f", 32) + `"; a@b`)
	if out := c.Redact(js); string(out) != string(js) {
		t.Fatalf("script body changed:\n%s", out)
	}
}

func TestIPv6PublicOnly(t *testing.T) {
	c := New()
	in := []byte(`{"a":"2001:db8::1","b":"fe80::1","c":"::1"}`)
	if got := classes(c.Find(in)); got != "ipv6" {
		t.Fatalf("got %q", got)
	}
}

func BenchmarkRedact16KiB(b *testing.B) {
	c := New(WithCanary(regexp.MustCompile(`(?i)canary`)))
	body := []byte(strings.Repeat(`{"id":"ff6c6212-c2b7-42ef-b24f-96a469ea73c3","name":"k6 run","params":{"N":10,"M":5},"owner_name":"k6 user 9","owner_email":"user9@example.org","owner_email_hash":"d126657fdb10f4fac417281cc3c4d935734f1d308076ab0ffbd36b9532a309aa"},`, 70))
	b.SetBytes(int64(len(body)))
	b.ReportAllocs()
	for i := 0; i < b.N; i++ {
		c.Redact(body)
	}
}

func TestMergeKeySpanWidensFloorSpan(t *testing.T) {
	c := New()
	// the floor finds the e-mail inside the value; the key span is the whole value: one marker, the whole value
	in := []byte(`{"contact_email":"Maria Huber <maria.huber@example.at>"}`)
	if got := string(c.Redact(in)); got != `{"contact_email":"<pii:email>"}` {
		t.Fatalf("got %s", got)
	}
	// two floor spans inside one key value: one marker, the key's class
	in = []byte(`{"owner_phone":"+436641234567 or +436647654321","x":1}`)
	if got := string(c.Redact(in)); got != `{"owner_phone":"<pii:phone>","x":1}` {
		t.Fatalf("got %s", got)
	}
	// a floor span never widens a key span: the e-mail after the value stays its own marker
	in = []byte(`{"first_name":"Maria"} maria.huber@example.at`)
	if got := string(c.Redact(in)); got != `{"first_name":"<pii:name>"} <pii:email>` {
		t.Fatalf("got %s", got)
	}
}
