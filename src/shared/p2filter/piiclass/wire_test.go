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
	"testing"
)

// Shapes taken from rows the tracer produced for the sample shop (21 Nov); every value is synthetic.
const (
	execRow = `query=[insert into payments (payment_ref, order_id, name, email, pan, iban, amount_cents, note) values ($1, $2, $3, $4, $5, $6, $7, $8)] params=[pay-6dbfa55b321d48fa, a1e6ea20b6920e39, Luca Dvorak-ACFB0000, luca.dvorak@polyshop.example, 4000000862217041, AT770000069548134862, \x17m, Gift wrapping requested, no invoice in the box. Gift wrapping requested, no invoi`
	bindRow = `portal= statement=_pg3_0 parameters=[[format=kText value=pay-6dbfa55b321d48fa], [format=kText value=a1e6ea20b6920e39], [format=kText value=Luca Dvorak-ACFB0000], [format=kText value=luca.dvorak@polyshop.example], [format=kText value=4000000862217041], [format=kText value=AT770000069548134862], [format=kBinary value=\x17m], [format=kText value=Gift wrapping requested, no invoice in the box.]]`
)

func classesOf(s string, spans []Span) map[string]string {
	out := map[string]string{}
	for _, sp := range spans {
		out[s[sp.Start:sp.End]] = sp.Kind + ":" + sp.Class
	}
	return out
}

func TestExecutedStatementGivesItsParametersAColumn(t *testing.T) {
	got := classesOf(execRow, New().Find([]byte(execRow)))
	for v, want := range map[string]string{
		"Luca Dvorak-ACFB0000": ":name", "luca.dvorak@polyshop.example": ":email",
		"4000000862217041": ":ccn", "AT770000069548134862": ":iban",
	} {
		if got[v] != want {
			t.Errorf("%s: %q, want %q (all: %v)", v, got[v], want, got)
		}
	}
	for v := range got {
		if strings.HasPrefix(v, "pay-") || v == "a1e6ea20b6920e39" || strings.HasPrefix(v, "Gift") {
			t.Errorf("%q is a reference or free text and was marked %s", v, got[v])
		}
	}
}

func TestStatementContextDoesNotInventData(t *testing.T) {
	for name, s := range map[string]string{
		// a bare 16-digit Luhn-valid identifier bound to a column that is not a card
		"identifier column": `query=[insert into events (event_id, trace) values ($1, $2)] params=[4000000862217041, abc]`,
		// "name" beside no other personal column is a title
		"name of a thing": `query=[insert into products (sku, name, price) values ($1, $2, $3)] params=[sku-1, Garden Chair, 4900]`,
		// the value under the card column is not a card number
		"not a card":    `query=[update cards set pan = $1 where id = $2] params=[1234567890123456, 7]`,
		"no params":     `query=[select 1] params=[]`,
		"not execute":   `insert into payments (name, email, pan) values ($1, $2, $3)`,
		"cut statement": `query=[insert into payments (payment_ref, order_id, name, email, pan, iban, amount_c`,
	} {
		if sp := New().Find([]byte(s)); len(sp) != 0 {
			t.Errorf("%s: marked %v", name, classesOf(s, sp))
		}
	}
}

func TestSeparatorsInsideAValueDoNotShiftTheColumns(t *testing.T) {
	// the address holds ", " and sits before the card number
	s := `query=[insert into customers (full_name, street_address, card_number, email) values ($1, $2, $3, $4)] params=[Ada Lovelace, Hauptstr. 5, Top 3, 1010 Wien, 4000000862217041, ada@example.org]`
	got := classesOf(s, New().Find([]byte(s)))
	if got["4000000862217041"] != ":ccn" || got["ada@example.org"] != ":email" {
		t.Errorf("%v", got)
	}
	// Whether the name or the address holds the separators cannot be told from this text; neither is
	// guessed. The Bind row of the same statement has exact boundaries.
	// the street has a form of its own and is found without the column
	if got["Ada Lovelace"] != "" || got["Hauptstr. 5, Top 3, 1010 Wien"] != ":address" || len(got) != 3 {
		t.Errorf("a value with unknown boundaries was marked: %v", got)
	}
	// where = $n gives a column too
	s = `query=[select * from users where email = $1 and created_at > $2] params=[ada@example.org, 2026-01-01]`
	if got := classesOf(s, New().Find([]byte(s))); got["ada@example.org"] != ":email" || len(got) != 1 {
		t.Errorf("where clause: %v", got)
	}
}

func TestBindRowsAreReadOnceAnExecuteNamedTheColumns(t *testing.T) {
	c, st := New(), &Statements{}
	// before any Execute on this connection nothing names the columns: only what has its own form is found
	first := classesOf(bindRow, c.FindPG(st, "conn-1", "Bind", bindRow))
	if first["4000000862217041"] != "" || first["Luca Dvorak-ACFB0000"] != "" {
		t.Errorf("the first bind was read by columns nobody had named: %v", first)
	}
	if first["luca.dvorak@polyshop.example"] != ":email" || first["AT770000069548134862"] != ":iban" {
		t.Errorf("the first bind lost what has its own form: %v", first)
	}
	c.FindPG(st, "conn-1", "Execute", execRow)
	got := classesOf(bindRow, c.FindPG(st, "conn-1", "Bind", bindRow))
	for v, want := range map[string]string{
		"Luca Dvorak-ACFB0000": ":name", "luca.dvorak@polyshop.example": ":email",
		"4000000862217041": ":ccn", "AT770000069548134862": ":iban",
	} {
		if got[v] != want {
			t.Errorf("%s: %q, want %q", v, got[v], want)
		}
	}
	if len(got) != 4 {
		t.Errorf("marked %v", got)
	}
	// another connection has its own statement names
	if other := classesOf(bindRow, c.FindPG(st, "conn-2", "Bind", bindRow)); other["4000000862217041"] != "" {
		t.Errorf("a statement name was carried over to another connection: %v", other)
	}
	// without a memory the row is still classified by form
	if plain := c.FindPG(nil, "x", "Bind", bindRow); len(plain) != 2 {
		t.Errorf("without statements: %v", classesOf(bindRow, plain))
	}
}

func TestKeyMaterialAndCredentials(t *testing.T) {
	jwt := "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9.eyJzdWIiOiJhZGEiLCJzY29wZSI6InJlYWQifQ.c2lnbmF0dXJlLXN5bnRoZXRpYw"
	for name, c := range map[string]struct {
		body string
		want map[string]string
	}{
		"redis hello with auth":     {`["3","auth","default","s3cr3t-redis-pass"]`, map[string]string{"s3cr3t-redis-pass": "secret:password"}},
		"redis hash reply":          {`["email","ada@example.org","sku:sku-001","1"]`, map[string]string{"ada@example.org": ":email"}},
		"pem block":                 {"key=-----BEGIN " + "EC PRIVATE KEY-----\nMHcCAQEEIBq3\n-----END " + "EC PRIVATE KEY-----", map[string]string{"-----BEGIN " + "EC PRIVATE KEY-----\nMHcCAQEEIBq3\n-----END " + "EC PRIVATE KEY-----": "secret:private_key"}},
		"pkcs8 ec key in base64":    {`{"blob":"MIGHAgEAMBMGByqGSM49AgEGCCqGSM49AwEHBG0wawIBAQQgc3ludGhldGljLWtleS1ieXRlcw"}`, map[string]string{"MIGHAgEAMBMGByqGSM49AgEGCCqGSM49AwEHBG0wawIBAQQgc3ludGhldGljLWtleS1ieXRlcw": "secret:private_key"}},
		"jwt in free text":          {"sent " + jwt + " to the client", map[string]string{jwt: "secret:jwt"}},
		"bearer that is not a jwt":  {`authorization: Bearer 9f8e7d6c5b4a39281706f5e4d3c2b1a0`, map[string]string{"9f8e7d6c5b4a39281706f5e4d3c2b1a0": "secret:token"}},
		"basic authorization":       {`Authorization: Basic YWRhOmh1bnRlcjItc3ludGg=`, map[string]string{"YWRhOmh1bnRlcjItc3ludGg=": "secret:password"}},
		"password field":            {`{"user":"ada","password":"hunter2-synth"}`, map[string]string{"hunter2-synth": "secret:password"}},
		"api key header":            {`{"x-api-key":"k-4f3a9c1e77b2"}`, map[string]string{"k-4f3a9c1e77b2": "secret:api_key"}},
		"client secret in a form":   {`grant_type=password&client_secret=cs-91ab77&username=ada`, map[string]string{"cs-91ab77": "secret:token", "ada": ":name"}},
		"vendor token by its form":  {`config: AKIAIOSFODNN7EXAMPLE rest`, map[string]string{"AKIAIOSFODNN7EXAMPLE": "secret:api_key"}},
		"password column of a bind": {`query=[update users set password = $1 where email = $2] params=[hunter2-synth, ada@example.org]`, map[string]string{"hunter2-synth": "secret:password", "ada@example.org": ":email"}},
	} {
		got := classesOf(c.body, New().Find([]byte(c.body)))
		for v, want := range c.want {
			if got[v] != want {
				t.Errorf("%s: %q is %q, want %q (all %v)", name, v, got[v], want, got)
			}
		}
		if len(got) != len(c.want) {
			t.Errorf("%s: marked %v, want only %v", name, got, c.want)
		}
	}
}

func TestWhatIsNotASecret(t *testing.T) {
	for name, body := range map[string]string{
		"hashed password":           `{"password_hash":"5e884898da28047151d0e56f8dc6292773603d0d6aabbdd62a11ef721d1542d8"}`,
		"a password that is a hash": `{"password":"5e884898da28047151d0e56f8dc6292773603d0d6aabbdd62a11ef721d1542d8"}`,
		"token metadata":            `{"token_type":"Bearer","token_expires_at":"2026-12-01","token_url":"https://idp/token"}`,
		"masked value":              `{"password":"********"}`,
		"flags":                     `{"password":"true","secret":"null"}`,
		"three dotted parts":        `the file eyJub3Qtand0.txt.gz and version 1.2.3`,
		"base64 that is no key":     `{"blob":"MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEAsynthetic"}`,
		"the word basic":            `a basic example of bearer bonds`,
		"key id":                    `{"key_id":"kid-2026-11","api_key_name":"primary"}`,
	} {
		if sp := New().Find([]byte(body)); len(sp) != 0 {
			t.Errorf("%s: marked %v", name, classesOf(body, sp))
		}
	}
}

func TestSecretsAreMarkedAsSecrets(t *testing.T) {
	got := string(New().Redact([]byte(`{"owner_email":"ada@example.org","password":"hunter2-synth"}`)))
	if got != `{"owner_email":"<pii:email>","password":"<secret:password>"}` {
		t.Errorf("%s", got)
	}
}
