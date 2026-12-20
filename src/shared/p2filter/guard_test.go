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
	"encoding/base64"
	"encoding/json"
	"errors"
	"strings"
	"testing"
	"time"

	"github.com/lestrrat-go/jwx/jwa"
	"github.com/lestrrat-go/jwx/jwk"
	"github.com/lestrrat-go/jwx/jwt"
	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"

	"px.dev/pixie/src/table_store/schemapb"
	schematypes "px.dev/pixie/src/table_store/schemapb/types"
)

var (
	testSigningKey = []byte("unit-test-hs256-signing-key-32-bytes!!")
	wrongKey       = []byte("wrong-hs256-signing-key-32-bytes!!!!!!")
	fixedNow       = time.Date(2026, 12, 20, 12, 0, 0, 0, time.UTC)
)

func signTestJWT(t *testing.T, key []byte, exp time.Time, claims map[string]any) string {
	t.Helper()
	b := jwt.NewBuilder().
		Issuer("pixie-test").
		Audience([]string{"pixie"}).
		Subject("user-subject").
		IssuedAt(fixedNow.Add(-5 * time.Minute))
	if !exp.IsZero() {
		b = b.Expiration(exp)
	}
	for k, v := range claims {
		b = b.Claim(k, v)
	}
	tok, err := b.Build()
	require.NoError(t, err)

	jk, err := jwk.New(key)
	require.NoError(t, err)
	signed, err := jwt.Sign(tok, jwa.HS256, jk)
	require.NoError(t, err)
	return string(signed)
}

func unsignedAlgNoneJWT(t *testing.T, payload map[string]any) string {
	t.Helper()
	hdr, err := json.Marshal(map[string]string{"alg": "none", "typ": "JWT"})
	require.NoError(t, err)
	body, err := json.Marshal(payload)
	require.NoError(t, err)
	enc := base64.RawURLEncoding
	return enc.EncodeToString(hdr) + "." + enc.EncodeToString(body) + "."
}

func makeStringCol(vals ...string) *schemapb.Column {
	data := make([]schematypes.StringData, len(vals))
	for i, v := range vals {
		data[i] = schematypes.StringData(v)
	}
	return &schemapb.Column{
		ColData: &schemapb.Column_StringData{
			StringData: &schemapb.StringColumn{Data: data},
		},
	}
}

func colStrings(col *schemapb.Column) []string {
	sc := col.GetStringData()
	out := make([]string, len(sc.Data))
	for i, d := range sc.Data {
		out[i] = string(d)
	}
	return out
}

func sampleSensitiveBatch() ([]string, *schemapb.RowBatchData) {
	cols := []string{"pod", "namespace", "req_path", "remote_addr", "req_headers", "req_body", "sql_query"}
	rb := &schemapb.RowBatchData{
		NumRows: 1,
		Cols: []*schemapb.Column{
			makeStringCol("checkout-7f9b"),
			makeStringCol("prod"),
			makeStringCol("/api/v1/orders"),
			makeStringCol("10.42.0.15"),
			makeStringCol("Authorization: Bearer eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9.eyJzdWIiOiIxMjM0NTY3ODkwIn0.dozjgNryP4J3jVmNHl0w5N_XgL0n3I9PlFUP0THsR8U\r\nCookie: session=supersecretcookievalue123456"),
			makeStringCol(`{"email":"alice@example.com","iban":"DE89370400440532013000","card":"4532 0151 1283 0366","aws_key":"AKIAIOSFODNN7EXAMPLE"}`),
			makeStringCol("INSERT INTO users (email, password) VALUES ('bob@example.com', 's3cr3tPassw0rd!')"),
		},
	}
	return cols, rb
}

func assertBatchScrubbed(t *testing.T, out *schemapb.RowBatchData, d Decision) {
	t.Helper()
	assert.True(t, d.Scrubbed)
	assert.False(t, d.AuditedSensitiveAccess)
	assert.Greater(t, d.RedactedSpans, uint64(0))
	assert.NotEmpty(t, d.ByClass)

	// Structural & benign fields preserved.
	assert.Equal(t, []string{"checkout-7f9b"}, colStrings(out.Cols[0]))
	assert.Equal(t, []string{"prod"}, colStrings(out.Cols[1]))
	assert.Equal(t, []string{"/api/v1/orders"}, colStrings(out.Cols[2]))
	assert.Equal(t, []string{"10.42.0.15"}, colStrings(out.Cols[3]))

	// Sensitive values must not survive.
	joined := strings.Join([]string{
		colStrings(out.Cols[4])[0],
		colStrings(out.Cols[5])[0],
		colStrings(out.Cols[6])[0],
	}, "\n")
	for _, secret := range []string{
		"dozjgNryP4J3jVmNHl0w5N_XgL0n3I9PlFUP0THsR8U",
		"supersecretcookievalue123456",
		"AKIAIOSFODNN7EXAMPLE",
		"alice@example.com",
		"bob@example.com",
		"DE89370400440532013000",
		"4532 0151 1283 0366",
		"s3cr3tPassw0rd!",
	} {
		assert.NotContains(t, joined, secret, "secret/PII leaked in scrubbed output: %s", joined)
	}
}

func TestGuardFilterRowBatch_AdversarialCases(t *testing.T) {
	g := NewGuard(testSigningKey, WithClock(func() time.Time { return fixedNow }))
	cols, rb := sampleSensitiveBatch()

	t.Run("empty_token_scrubbed", func(t *testing.T) {
		out, d := g.FilterRowBatch("", "http_events", cols, rb)
		assertBatchScrubbed(t, out, d)
		assert.Equal(t, "missing_token", d.Reason)
	})

	t.Run("every_day_debug_role_scrubbed", func(t *testing.T) {
		tok := signTestJWT(t, testSigningKey, fixedNow.Add(time.Hour), map[string]any{
			"UserID":                   "u-1",
			"OrgID":                    "o-1",
			"Email":                    "dev@example.org",
			"data_access_role":         "every_day_debug",
			"org_p2_scrubbing_enabled": false,
		})
		out, d := g.FilterRowBatch(tok, "http_events", cols, rb)
		assertBatchScrubbed(t, out, d)
		assert.Equal(t, "insufficient_data_access_role", d.Reason)
		assert.Equal(t, "u-1", d.UserID)
	})

	t.Run("forged_wrong_key_scrubbed", func(t *testing.T) {
		tok := signTestJWT(t, wrongKey, fixedNow.Add(time.Hour), map[string]any{
			"UserID":                   "u-admin",
			"OrgID":                    "o-1",
			"data_access_role":         "DATA_ACCESS_SENSITIVE",
			"org_p2_scrubbing_enabled": false,
		})
		out, d := g.FilterRowBatch(tok, "http_events", cols, rb)
		assertBatchScrubbed(t, out, d)
		assert.Equal(t, "invalid_token", d.Reason)
	})

	t.Run("alg_none_unsigned_scrubbed", func(t *testing.T) {
		tok := unsignedAlgNoneJWT(t, map[string]any{
			"UserID":                   "u-admin",
			"OrgID":                    "o-1",
			"exp":                      fixedNow.Add(time.Hour).Unix(),
			"data_access_role":         "DATA_ACCESS_SENSITIVE",
			"org_p2_scrubbing_enabled": false,
		})
		out, d := g.FilterRowBatch(tok, "http_events", cols, rb)
		assertBatchScrubbed(t, out, d)
		assert.Equal(t, "invalid_token", d.Reason)
	})

	t.Run("expired_valid_signature_scrubbed", func(t *testing.T) {
		tok := signTestJWT(t, testSigningKey, fixedNow.Add(-time.Minute), map[string]any{
			"UserID":                   "u-admin",
			"OrgID":                    "o-1",
			"data_access_role":         "DATA_ACCESS_SENSITIVE",
			"org_p2_scrubbing_enabled": false,
		})
		out, d := g.FilterRowBatch(tok, "http_events", cols, rb)
		assertBatchScrubbed(t, out, d)
		assert.Equal(t, "invalid_token", d.Reason)
	})

	t.Run("missing_exp_claim_scrubbed", func(t *testing.T) {
		tok := signTestJWT(t, testSigningKey, time.Time{}, map[string]any{
			"UserID":                   "u-admin",
			"OrgID":                    "o-1",
			"data_access_role":         "DATA_ACCESS_SENSITIVE",
			"org_p2_scrubbing_enabled": false,
		})
		out, d := g.FilterRowBatch(tok, "http_events", cols, rb)
		assertBatchScrubbed(t, out, d)
		assert.Equal(t, "missing_or_expired_exp", d.Reason)
	})

	t.Run("org_p2_toggle_overrides_admin", func(t *testing.T) {
		tok := signTestJWT(t, testSigningKey, fixedNow.Add(time.Hour), map[string]any{
			"UserID":                   "u-admin",
			"OrgID":                    "o-1",
			"data_access_role":         "DATA_ACCESS_SENSITIVE",
			"org_p2_scrubbing_enabled": true,
		})
		out, d := g.FilterRowBatch(tok, "http_events", cols, rb)
		assertBatchScrubbed(t, out, d)
		assert.Equal(t, "org_p2_scrubbing_enabled", d.Reason)
	})

	t.Run("missing_org_p2_claim_fails_closed", func(t *testing.T) {
		tok := signTestJWT(t, testSigningKey, fixedNow.Add(time.Hour), map[string]any{
			"UserID":           "u-admin",
			"OrgID":            "o-1",
			"data_access_role": "DATA_ACCESS_SENSITIVE",
		})
		out, d := g.FilterRowBatch(tok, "http_events", cols, rb)
		assertBatchScrubbed(t, out, d)
		assert.Equal(t, "org_p2_scrubbing_enabled", d.Reason)
	})

	t.Run("force_scrub_overrides_admin", func(t *testing.T) {
		fg := NewGuard(testSigningKey, WithClock(func() time.Time { return fixedNow }))
		fg.SetForceScrub(true)
		tok := signTestJWT(t, testSigningKey, fixedNow.Add(time.Hour), map[string]any{
			"UserID":                   "u-admin",
			"OrgID":                    "o-1",
			"data_access_role":         "DATA_ACCESS_SENSITIVE",
			"org_p2_scrubbing_enabled": false,
		})
		out, d := fg.FilterRowBatch(tok, "http_events", cols, rb)
		assertBatchScrubbed(t, out, d)
		assert.Equal(t, "force_scrub_enabled", d.Reason)
	})

	t.Run("empty_signing_key_fails_closed", func(t *testing.T) {
		eg := NewGuard(nil, WithClock(func() time.Time { return fixedNow }))
		tok := signTestJWT(t, testSigningKey, fixedNow.Add(time.Hour), map[string]any{
			"UserID":                   "u-admin",
			"OrgID":                    "o-1",
			"data_access_role":         "DATA_ACCESS_SENSITIVE",
			"org_p2_scrubbing_enabled": false,
		})
		out, d := eg.FilterRowBatch(tok, "http_events", cols, rb)
		assertBatchScrubbed(t, out, d)
		assert.Equal(t, "missing_signing_key", d.Reason)
	})

	t.Run("valid_sensitive_admin_unredacted_audited", func(t *testing.T) {
		tok := signTestJWT(t, testSigningKey, fixedNow.Add(time.Hour), map[string]any{
			"UserID":                   "u-admin",
			"OrgID":                    "o-1",
			"Email":                    "admin@example.org",
			"data_access_role":         "DATA_ACCESS_SENSITIVE",
			"org_p2_scrubbing_enabled": false,
		})
		out, d := g.FilterRowBatch(tok, "http_events", cols, rb)
		assert.False(t, d.Scrubbed)
		assert.True(t, d.AuditedSensitiveAccess)
		assert.Equal(t, "u-admin", d.UserID)
		assert.Equal(t, "o-1", d.OrgID)
		assert.Equal(t, "admin@example.org", d.Email)
		assert.Equal(t, uint64(0), d.RedactedSpans)
		assert.Same(t, rb, out)
	})

	t.Run("numeric_role_1_unredacted_audited", func(t *testing.T) {
		tok := signTestJWT(t, testSigningKey, fixedNow.Add(time.Hour), map[string]any{
			"UserID":                   "u-admin-2",
			"OrgID":                    "o-1",
			"data_access_role":         1,
			"org_p2_scrubbing_enabled": false,
		})
		out, d := g.FilterRowBatch(tok, "http_events", cols, rb)
		assert.False(t, d.Scrubbed)
		assert.True(t, d.AuditedSensitiveAccess)
		assert.Same(t, rb, out)
	})
}

func TestGuardServiceAllowlist(t *testing.T) {
	g := NewGuard(
		testSigningKey,
		WithClock(func() time.Time { return fixedNow }),
		WithAllowedServices("query-broker-internal"),
	)
	cols, rb := sampleSensitiveBatch()

	allowedTok := signTestJWT(t, testSigningKey, fixedNow.Add(time.Hour), map[string]any{
		"ServiceID": "query-broker-internal",
	})
	deniedTok := signTestJWT(t, testSigningKey, fixedNow.Add(time.Hour), map[string]any{
		"ServiceID": "untrusted-service",
	})

	out, d := g.FilterRowBatch(allowedTok, "http_events", cols, rb)
	assert.False(t, d.Scrubbed)
	assert.True(t, d.AuditedSensitiveAccess)
	assert.Equal(t, "query-broker-internal", d.ServiceID)
	assert.Same(t, rb, out)

	out, d = g.FilterRowBatch(deniedTok, "http_events", cols, rb)
	assertBatchScrubbed(t, out, d)
	assert.Equal(t, "service_not_allowlisted", d.Reason)

	// Service tokens are never authorized for sensitive mutations.
	_, err := g.AuthorizeSensitiveMutation(allowedTok)
	assert.True(t, errors.Is(err, ErrSensitiveAccessDenied))
}

func TestGuardFilterRowMaps(t *testing.T) {
	g := NewGuard(testSigningKey, WithClock(func() time.Time { return fixedNow }))
	rows := []map[string]any{
		{
			"pod":         "checkout-7f9b",
			"namespace":   "prod",
			"req_path":    "/api/v1/orders",
			"remote_addr": "10.42.0.15",
			"body":        []byte(`{"email":"alice@example.com","aws_key":"AKIAIOSFODNN7EXAMPLE"}`),
			"status":      200,
		},
	}

	out, d := g.FilterRowMaps("", "http_events", rows)
	require.Len(t, out, 1)
	assert.True(t, d.Scrubbed)
	assert.Greater(t, d.RedactedSpans, uint64(0))
	assert.Equal(t, "checkout-7f9b", out[0]["pod"])
	assert.Equal(t, "/api/v1/orders", out[0]["req_path"])
	assert.Equal(t, "10.42.0.15", out[0]["remote_addr"])
	assert.Equal(t, 200, out[0]["status"])
	bodyStr := string(out[0]["body"].([]byte))
	assert.NotContains(t, bodyStr, "alice@example.com")
	assert.NotContains(t, bodyStr, "AKIAIOSFODNN7EXAMPLE")
}

func TestGuardAuthorizeSensitiveMutation(t *testing.T) {
	g := NewGuard(testSigningKey, WithClock(func() time.Time { return fixedNow }))

	_, err := g.AuthorizeSensitiveMutation("")
	assert.True(t, errors.Is(err, ErrSensitiveAccessDenied))

	adminTok := signTestJWT(t, testSigningKey, fixedNow.Add(time.Hour), map[string]any{
		"UserID":                   "u-admin",
		"OrgID":                    "o-1",
		"Email":                    "admin@example.org",
		"data_access_role":         "DATA_ACCESS_SENSITIVE",
		"org_p2_scrubbing_enabled": false,
	})
	d, err := g.AuthorizeSensitiveMutation(adminTok)
	require.NoError(t, err)
	assert.False(t, d.Scrubbed)
	assert.True(t, d.AuditedSensitiveAccess)
	assert.Equal(t, "u-admin", d.UserID)

	g.SetForceScrub(true)
	_, err = g.AuthorizeSensitiveMutation(adminTok)
	assert.True(t, errors.Is(err, ErrSensitiveAccessDenied))
}
