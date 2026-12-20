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
	"testing"
)

func TestMapDataClass(t *testing.T) {
	cases := []struct {
		in        string
		wantClass string
		wantKind  string
		wantOK    bool
	}{
		{"pii.email", "email", "", true},
		{"pii.phone", "phone", "", true},
		{"pii.name", "name", "", true},
		{"pii.iban", "iban", "", true},
		{"pii.card", "ccn", "", true},
		{"pii.national-id", "ssn", "", true},
		{"pii.health", "health", "", true},
		{"pii.address", "address", "", true},
		{"pii.birth-date", "dob", "", true},
		{"pii.ipv4", "ipv4", "", true},
		{"pii.ipv6", "ipv6", "", true},
		{"secret.bearer", "token", "secret", true},
		{"secret.jwt", "jwt", "secret", true},
		{"secret.private-key", "private_key", "secret", true},
		{"secret.cloud-key", "api_key", "secret", true},
		{"secret.password", "password", "secret", true},
		{"secret.token", "token", "secret", true},
		{"  PII.HEALTH  ", "health", "", true},
		{"ccn", "ccn", "", true},
		{"dob", "dob", "", true},
		{"health", "health", "", true},
		{"api_key", "api_key", "secret", true},
		{"private_key", "private_key", "secret", true},
		{"pii.*", "", "", false},
		{"marker.canary", "", "", false},
		{"unknown", "", "", false},
		{"", "", "", false},
	}
	for _, tc := range cases {
		cls, kind, ok := MapDataClass(tc.in)
		if cls != tc.wantClass || kind != tc.wantKind || ok != tc.wantOK {
			t.Errorf("MapDataClass(%q) = (%q, %q, %v), want (%q, %q, %v)",
				tc.in, cls, kind, ok, tc.wantClass, tc.wantKind, tc.wantOK)
		}
	}
}

func TestCustomFieldsAcrossProtocolsAndADR0028Exemption(t *testing.T) {
	c := New(WithCustomFields(map[string]string{
		"customer_handle":     "pii.name",
		"patient_note":        "pii.health",
		"tax_no":              "pii.national-id",
		"upstream_api_secret": "secret.cloud-key",
		"peer_ip":             "pii.ipv4",
		// Even if declared, *_hash/*_hmac/*_digest must stay exempt per ADR-0028:
		"customer_handle_hash": "pii.name",
		"secret_digest":        "secret.token",
	}))

	// 1. JSON (case-insensitive key match + ADR-0028 hash/UUID/private-IP exemptions)
	jsonIn := []byte(`{"Customer_Handle":"ada_lovelace","patient_note":"Type-2 diabetes","tax_no":98765432,"upstream_api_secret":"custom-k991","peer_ip":"10.42.0.9","customer_handle_hash":"d126657fdb10f4fac417281cc3c4d935734f1d308076ab0ffbd36b9532a309aa","secret_digest":"abc12345","tax_no_hmac":"9caeb29ffcf403dafaac1b516aee8939304e94482e1978e168f29d8cddd9da4b"}`)
	wantJSON := `{"Customer_Handle":"<pii:name>","patient_note":"<pii:health>","tax_no":<pii:ssn>,"upstream_api_secret":"<secret:api_key>","peer_ip":"10.42.0.9","customer_handle_hash":"d126657fdb10f4fac417281cc3c4d935734f1d308076ab0ffbd36b9532a309aa","secret_digest":"abc12345","tax_no_hmac":"9caeb29ffcf403dafaac1b516aee8939304e94482e1978e168f29d8cddd9da4b"}`
	if got := string(c.Redact(jsonIn)); got != wantJSON {
		t.Fatalf("JSON custom fields:\ngot  %s\nwant %s", got, wantJSON)
	}

	// Hash value inside a valid custom field is also exempt (ADR-0028):
	hashValJSON := []byte(`{"customer_handle":"ff6c6212-c2b7-42ef-b24f-96a469ea73c3"}`)
	if sp := c.Find(hashValJSON); len(sp) != 0 {
		t.Fatalf("UUID value in custom field must not be redacted, got %v", sp)
	}

	// 2. Form & single-param URL query string
	formIn := []byte("customer_handle=Ada+Lovelace&patient_note=Acute%20asthma&page=2")
	wantForm := "customer_handle=<pii:name>&patient_note=<pii:health>&page=2"
	if got := string(c.Redact(formIn)); got != wantForm {
		t.Fatalf("form custom fields:\ngot  %s\nwant %s", got, wantForm)
	}
	queryIn := []byte("?patient_note=hypertension")
	if got := string(c.Redact(queryIn)); got != "?patient_note=<pii:health>" {
		t.Fatalf("single query param:\ngot  %s", got)
	}

	// 3. SQL INSERT, UPDATE, SELECT WHERE, and PG Execute/Bind
	sqlIns := []byte(`INSERT INTO clinic (id, customer_handle, patient_note, tax_no) VALUES (1, 'Ada', 'Migraine', 'AT-99120')`)
	wantIns := `INSERT INTO clinic (id, customer_handle, patient_note, tax_no) VALUES (1, '<pii:name>', '<pii:health>', '<pii:ssn>')`
	if got := string(c.Redact(sqlIns)); got != wantIns {
		t.Fatalf("SQL INSERT:\ngot  %s\nwant %s", got, wantIns)
	}

	sqlUpd := []byte(`UPDATE clinic SET patient_note = 'Recovered' WHERE customer_handle = 'Ada'`)
	wantUpd := `UPDATE clinic SET patient_note = '<pii:health>' WHERE customer_handle = '<pii:name>'`
	if got := string(c.Redact(sqlUpd)); got != wantUpd {
		t.Fatalf("SQL UPDATE:\ngot  %s\nwant %s", got, wantUpd)
	}

	pgExec := `query=[insert into clinic (id, patient_note) values ($1, $2)] params=[42, Chronic bronchitis]`
	if got := string(c.Redact([]byte(pgExec))); got != `query=[insert into clinic (id, patient_note) values ($1, $2)] params=[42, <pii:health>]` {
		t.Fatalf("PG Execute:\ngot  %s", got)
	}

	// 4. Redis HGETALL alternating pairs and HSET odd-length req_args
	redisReply := []byte(`["customer_handle","ada","patient_note","asthma","count","3"]`)
	wantReply := `["customer_handle","<pii:name>","patient_note","<pii:health>","count","3"]`
	if got := string(c.Redact(redisReply)); got != wantReply {
		t.Fatalf("Redis reply:\ngot  %s\nwant %s", got, wantReply)
	}

	redisHSet := []byte(`["patient:42","customer_handle","ada","patient_note","asthma"]`)
	wantHSet := `["patient:42","customer_handle","<pii:name>","patient_note","<pii:health>"]`
	if got := string(c.Redact(redisHSet)); got != wantHSet {
		t.Fatalf("Redis HSET req_args:\ngot  %s\nwant %s", got, wantHSet)
	}
}

func TestWithClassFilterAndCanaryOverride(t *testing.T) {
	jwt := "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9.eyJzdWIiOiJhZGEifQ.c2lnbmF0dXJlLXN5bnRoZXRpYw"

	// Default P2 filter: redact PII (kind == "") + canary, keep credentials (kind == "secret") intact!
	p2Only := New(
		WithCanary(regexp.MustCompile(`(?i)canary`)),
		WithClassFilter(func(class, kind string, canary bool) bool {
			return canary || kind == ""
		}),
	)
	p2In := []byte(`{"owner_email":"ada@example.org","Authorization":"Bearer ` + jwt + `","password":"hunter2-synth","api_key":"canary-token-99"}`)
	p2Got := string(p2Only.Redact(p2In))
	p2Want := `{"owner_email":"<pii:email>","Authorization":"Bearer ` + jwt + `","password":"hunter2-synth","api_key":"<secret:api_key:canary>"}`
	if p2Got != p2Want {
		t.Fatalf("P2 default filter (creds untouched):\ngot  %s\nwant %s", p2Got, p2Want)
	}

	// Opt-in secret scrubbing: JSON Authorization header preserves "Bearer " scheme prefix!
	withSecrets := New()
	authIn := []byte(`{"owner_email":"ada@example.org","Authorization":"Bearer ` + jwt + `","x-auth":"Bearer opaque-session-token-1234"}`)
	authGot := string(withSecrets.Redact(authIn))
	authWant := `{"owner_email":"<pii:email>","Authorization":"Bearer <secret:jwt>","x-auth":"Bearer <secret:token>"}`
	if authGot != authWant {
		t.Fatalf("JSON Authorization scheme prefix:\ngot  %s\nwant %s", authGot, authWant)
	}

	c := New(
		WithCanary(regexp.MustCompile(`(?i)canary`)),
		WithClassFilter(func(class, kind string, canary bool) bool {
			return canary || class == "email" || kind == "secret"
		}),
	)
	in := []byte(`{"owner_email":"ada@example.org","owner_phone":"+436641234567","backup_phone":"+436640000000 canary","password":"hunter2-synth"}`)
	got := string(c.Redact(in))
	want := `{"owner_email":"<pii:email>","owner_phone":"+436641234567","backup_phone":"<pii:phone:canary>","password":"<secret:password>"}`
	if got != want {
		t.Fatalf("WithClassFilter:\ngot  %s\nwant %s", got, want)
	}
}

func TestRedactStatsAndCanaryLeakAccounting(t *testing.T) {
	// Even when the canary regex literally matches "canary", emitted <pii:...:canary>
	// and <secret:...:canary> markers must NOT be counted as canary leaks.
	c := New(WithCanary(regexp.MustCompile(`(?i)canary`)))
	in := []byte(`{"owner_email":"canary@example.org","api_key":"canary-secret-key-123"}`)
	out, redacted, leaks := c.RedactStats(in)
	want := `{"owner_email":"<pii:email:canary>","api_key":"<secret:api_key:canary>"}`
	if string(out) != want || redacted != 2 || leaks != 0 {
		t.Fatalf("got out=%s redacted=%d leaks=%d; want %s, 2, 0", out, redacted, leaks, want)
	}

	// If a raw canary value appears in unredacted free text, RedactStats reports the leak!
	leakIn := []byte(`{"owner_email":"canary@example.org","note":"unclassified canary subject"}`)
	out2, redacted2, leaks2 := c.RedactStats(leakIn)
	if redacted2 != 1 || leaks2 != 1 {
		t.Fatalf("expected redacted=1 leaks=1 on unredacted free-text canary, got out=%s redacted=%d leaks=%d", out2, redacted2, leaks2)
	}
}

func TestPlaceholderNonCredentialsAreNeverScrubbed(t *testing.T) {
	// Even with full Classifier (all secret.* classes enabled), public/demo
	// placeholder tokens such as forensic_analyst:changeme-analyst must NEVER
	// be classified or scrubbed as secrets.
	c := New(WithCustomFields(map[string]string{
		"custom_secret": "secret.token",
	}))

	cases := []string{
		`{"username":"forensic_analyst","password":"changeme-analyst"}`,
		`{"password":"forensic_analyst"}`,
		`{"Authorization":"Basic Zm9yZW5zaWNfYW5hbHlzdDpjaGFuZ2VtZS1hbmFseXN0"}`,
		"Authorization: Basic Zm9yZW5zaWNfYW5hbHlzdDpjaGFuZ2VtZS1hbmFseXN0\r\n",
		"Authorization: Bearer changeme-analyst\r\n",
		`{"api_key":"your-api-key","access_key":"your_api_key","token":"placeholder-token","secret":"dummy-secret"}`,
		`{"password":"changeme","token":"example-token","api_key":"replace-me","credential":"todo"}`,
		`{"secret":"<redacted>","password":"redacted","custom_secret":"changeme_demo"}`,
		`["3","auth","forensic_analyst","changeme-analyst"]`,
	}
	for _, body := range cases {
		if sp := c.Find([]byte(body)); len(sp) != 0 {
			t.Errorf("placeholder body should produce 0 spans, got %v on %s", sp, body)
		}
		if got := string(c.Redact([]byte(body))); got != body {
			t.Errorf("placeholder body modified:\ngot  %s\nwant %s", got, body)
		}
	}

	// Idempotence: a second RedactStats pass on already-redacted markers produces 0 new spans.
	first, n1, _ := c.RedactStats([]byte(`{"owner_name":"Maria Huber","owner_email":"maria@example.org","password":"real-prod-password-99"}`))
	second, n2, _ := c.RedactStats(first)
	if n1 != 3 || n2 != 0 || string(second) != string(first) {
		t.Fatalf("expected idempotent second pass (n1=3, n2=0), got n1=%d n2=%d second=%s", n1, n2, second)
	}
}
