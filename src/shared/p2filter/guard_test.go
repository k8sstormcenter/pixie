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
	"net/http"
	"net/http/httptest"
	"strings"
	"sync/atomic"
	"testing"
	"time"

	"github.com/lestrrat-go/jwx/jwa"
	"github.com/lestrrat-go/jwx/jwk"
	"github.com/lestrrat-go/jwx/jwt"
	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"

	"px.dev/pixie/src/api/proto/vizierpb"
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

func sampleBatch() ([]string, *schemapb.RowBatchData) {
	cols := []string{"namespace", "pod", "status_code", "req_body"}
	rb := &schemapb.RowBatchData{
		NumRows: 1,
		Cols: []*schemapb.Column{
			makeStringCol("prod"),
			makeStringCol("checkout-7f9b"),
			makeStringCol("200"),
			makeStringCol(`{"email":"alice@example.com","token":"secret-value"}`),
		},
	}
	return cols, rb
}

func newFakeScrubberServer(t *testing.T, calls *atomic.Int64) *httptest.Server {
	t.Helper()
	return httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		calls.Add(1)
		assert.Equal(t, http.MethodPost, r.Method)
		assert.Equal(t, "application/json", r.Header.Get("Content-Type"))

		var req scrubRequest
		require.NoError(t, json.NewDecoder(r.Body).Decode(&req))

		// Structural columns must never be sent to the remote scrubber.
		assert.NotContains(t, req.StringCols, "0")
		assert.NotContains(t, req.StringCols, "1")
		assert.NotContains(t, req.StringCols, "2")

		outCols := make(map[string][]string, len(req.StringCols))
		var spans uint64
		for k, vals := range req.StringCols {
			redacted := make([]string, len(vals))
			for i, v := range vals {
				if strings.Contains(v, "alice@example.com") {
					redacted[i] = `{"email":"[EMAIL]","token":"[SECRET]"}`
					spans += 2
				} else {
					redacted[i] = v
				}
			}
			outCols[k] = redacted
		}
		w.Header().Set("Content-Type", "application/json")
		require.NoError(t, json.NewEncoder(w).Encode(scrubResponse{
			Scrubbed:      true,
			Reason:        "remote_scrubbed",
			RedactedSpans: spans,
			ByClass:       map[string]uint64{"email": 1, "secret": 1},
			StringCols:    outCols,
		}))
	}))
}

func TestGuardRemoteScrubber_JWTMatrix(t *testing.T) {
	var calls atomic.Int64
	srv := newFakeScrubberServer(t, &calls)
	defer srv.Close()

	g := NewGuard(
		testSigningKey,
		WithClock(func() time.Time { return fixedNow }),
		WithScrubberURL(srv.URL),
		WithAllowedServices("dx", "adaptive_export"),
	)
	assert.True(t, g.HasRemoteScrubber())
	cols, rb := sampleBatch()

	t.Run("missing_token_calls_remote_scrubber", func(t *testing.T) {
		calls.Store(0)
		out, d := g.FilterRowBatch("", "http_events", cols, rb)
		assert.Equal(t, int64(1), calls.Load())
		assert.True(t, d.Scrubbed)
		assert.Equal(t, uint64(2), d.RedactedSpans)
		assert.Equal(t, []string{"prod"}, colStrings(out.Cols[0]))
		assert.Equal(t, []string{"checkout-7f9b"}, colStrings(out.Cols[1]))
		assert.Equal(t, []string{"200"}, colStrings(out.Cols[2]))
		assert.Equal(t, []string{`{"email":"[EMAIL]","token":"[SECRET]"}`}, colStrings(out.Cols[3]))
	})

	t.Run("invalid_and_expired_jwt_call_remote_scrubber", func(t *testing.T) {
		for _, tok := range []string{
			signTestJWT(t, wrongKey, fixedNow.Add(time.Hour), map[string]any{
				"UserID":                   "u-admin",
				"data_access_role":         "DATA_ACCESS_SENSITIVE",
				"org_p2_scrubbing_enabled": false,
			}),
			unsignedAlgNoneJWT(t, map[string]any{
				"UserID":                   "u-admin",
				"exp":                      fixedNow.Add(time.Hour).Unix(),
				"data_access_role":         "DATA_ACCESS_SENSITIVE",
				"org_p2_scrubbing_enabled": false,
			}),
			signTestJWT(t, testSigningKey, fixedNow.Add(-time.Minute), map[string]any{
				"UserID":                   "u-admin",
				"data_access_role":         "DATA_ACCESS_SENSITIVE",
				"org_p2_scrubbing_enabled": false,
			}),
			signTestJWT(t, testSigningKey, time.Time{}, map[string]any{
				"UserID":                   "u-admin",
				"data_access_role":         "DATA_ACCESS_SENSITIVE",
				"org_p2_scrubbing_enabled": false,
			}),
		} {
			calls.Store(0)
			out, d := g.FilterRowBatch(tok, "http_events", cols, rb)
			assert.Equal(t, int64(1), calls.Load())
			assert.True(t, d.Scrubbed)
			assert.NotContains(t, colStrings(out.Cols[3])[0], "alice@example.com")
		}
	})

	t.Run("everyday_debug_jwt_calls_remote_scrubber", func(t *testing.T) {
		calls.Store(0)
		tok := signTestJWT(t, testSigningKey, fixedNow.Add(time.Hour), map[string]any{
			"UserID":                   "u-dev",
			"OrgID":                    "o-1",
			"data_access_role":         "DATA_ACCESS_EVERYDAY_DEBUG",
			"org_p2_scrubbing_enabled": false,
		})
		out, d := g.FilterRowBatch(tok, "http_events", cols, rb)
		assert.Equal(t, int64(1), calls.Load())
		assert.True(t, d.Scrubbed)
		assert.NotContains(t, colStrings(out.Cols[3])[0], "alice@example.com")
	})

	t.Run("sensitive_jwt_org_toggle_false_bypasses_remote_scrubber", func(t *testing.T) {
		calls.Store(0)
		tok := signTestJWT(t, testSigningKey, fixedNow.Add(time.Hour), map[string]any{
			"UserID":                   "u-admin",
			"OrgID":                    "o-1",
			"Email":                    "admin@example.org",
			"data_access_role":         "DATA_ACCESS_SENSITIVE",
			"org_p2_scrubbing_enabled": false,
		})
		out, d := g.FilterRowBatch(tok, "http_events", cols, rb)
		assert.Equal(t, int64(0), calls.Load())
		assert.False(t, d.Scrubbed)
		assert.True(t, d.AuditedSensitiveAccess)
		assert.Same(t, rb, out)
		assert.Contains(t, colStrings(out.Cols[3])[0], "alice@example.com")
	})

	t.Run("sensitive_jwt_org_toggle_true_calls_remote_scrubber", func(t *testing.T) {
		calls.Store(0)
		tok := signTestJWT(t, testSigningKey, fixedNow.Add(time.Hour), map[string]any{
			"UserID":                   "u-admin",
			"OrgID":                    "o-1",
			"data_access_role":         "DATA_ACCESS_SENSITIVE",
			"org_p2_scrubbing_enabled": true,
		})
		out, d := g.FilterRowBatch(tok, "http_events", cols, rb)
		assert.Equal(t, int64(1), calls.Load())
		assert.True(t, d.Scrubbed)
		assert.NotContains(t, colStrings(out.Cols[3])[0], "alice@example.com")
	})

	t.Run("allowlisted_service_jwt_respects_force_scrub", func(t *testing.T) {
		svcTok := signTestJWT(t, testSigningKey, fixedNow.Add(time.Hour), map[string]any{
			"ServiceID": "adaptive_export",
		})
		calls.Store(0)
		out, d := g.FilterRowBatch(svcTok, "http_events", cols, rb)
		assert.Equal(t, int64(0), calls.Load())
		assert.False(t, d.Scrubbed)
		assert.Same(t, rb, out)

		g.SetForceScrub(true)
		t.Cleanup(func() { g.SetForceScrub(false) })
		calls.Store(0)
		out, d = g.FilterRowBatch(svcTok, "http_events", cols, rb)
		assert.Equal(t, int64(1), calls.Load())
		assert.True(t, d.Scrubbed)
		assert.NotContains(t, colStrings(out.Cols[3])[0], "alice@example.com")
	})

	t.Run("only_structural_columns_skips_http_call", func(t *testing.T) {
		calls.Store(0)
		structRB := &schemapb.RowBatchData{
			NumRows: 1,
			Cols:    []*schemapb.Column{makeStringCol("prod"), makeStringCol("web-1")},
		}
		_, d := g.FilterRowBatch("", "http_events", []string{"namespace", "pod"}, structRB)
		assert.True(t, d.Scrubbed)
		assert.Equal(t, int64(0), calls.Load())
	})
}

func TestGuardRemoteScrubber_FailClosedOnError(t *testing.T) {
	errSrv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		http.Error(w, "scrubber down", http.StatusInternalServerError)
	}))
	defer errSrv.Close()

	g := NewGuard(
		testSigningKey,
		WithClock(func() time.Time { return fixedNow }),
		WithScrubberURL(errSrv.URL),
	)

	cols, rb := sampleBatch()
	out, d := g.FilterRowBatch("", "http_events", cols, rb)
	assert.True(t, d.Scrubbed)
	assert.Equal(t, "remote_scrubber_error_fail_closed", d.Reason)
	assert.Equal(t, []string{"prod"}, colStrings(out.Cols[0]))
	assert.Equal(t, []string{"checkout-7f9b"}, colStrings(out.Cols[1]))
	assert.Equal(t, []string{"200"}, colStrings(out.Cols[2]))
	assert.Equal(t, []string{"[REDACTED]"}, colStrings(out.Cols[3]))

	vrb := &vizierpb.RowBatchData{
		NumRows: 1,
		Cols: []*vizierpb.Column{
			{ColData: &vizierpb.Column_StringData{StringData: &vizierpb.StringColumn{Data: [][]byte{[]byte("prod")}}}},
			{ColData: &vizierpb.Column_StringData{StringData: &vizierpb.StringColumn{Data: [][]byte{[]byte("secret-payload")}}}},
		},
	}
	vd := g.FilterVizierRowBatch("", "http_events", []string{"namespace", "req_body"}, vrb)
	assert.True(t, vd.Scrubbed)
	assert.Equal(t, "remote_scrubber_error_fail_closed", vd.Reason)
	assert.Equal(t, "prod", string(vrb.Cols[0].GetStringData().Data[0]))
	assert.Equal(t, "[REDACTED]", string(vrb.Cols[1].GetStringData().Data[0]))
}

func TestGuardAuthorizeTracepointDeployment(t *testing.T) {
	g := NewGuard(
		testSigningKey,
		WithClock(func() time.Time { return fixedNow }),
		WithAllowedServices("dx", "adaptive_export", "query_broker"),
	)

	_, err := g.AuthorizeTracepointDeployment("", "adaptive_export")
	assert.True(t, errors.Is(err, ErrSensitiveAccessDenied))

	everydayTok := signTestJWT(t, testSigningKey, fixedNow.Add(time.Hour), map[string]any{
		"UserID":                   "u-dev",
		"data_access_role":         "DATA_ACCESS_EVERYDAY_DEBUG",
		"org_p2_scrubbing_enabled": false,
	})
	_, err = g.AuthorizeTracepointDeployment(everydayTok, "adaptive_export")
	assert.True(t, errors.Is(err, ErrSensitiveAccessDenied))

	adminOrgOnTok := signTestJWT(t, testSigningKey, fixedNow.Add(time.Hour), map[string]any{
		"UserID":                   "u-admin",
		"data_access_role":         "DATA_ACCESS_SENSITIVE",
		"org_p2_scrubbing_enabled": true,
	})
	_, err = g.AuthorizeTracepointDeployment(adminOrgOnTok, "adaptive_export")
	assert.True(t, errors.Is(err, ErrSensitiveAccessDenied))

	adminTok := signTestJWT(t, testSigningKey, fixedNow.Add(time.Hour), map[string]any{
		"UserID":                   "u-admin",
		"OrgID":                    "o-1",
		"data_access_role":         "DATA_ACCESS_SENSITIVE",
		"org_p2_scrubbing_enabled": false,
	})
	d, err := g.AuthorizeTracepointDeployment(adminTok, "adaptive_export")
	require.NoError(t, err)
	assert.False(t, d.Scrubbed)
	assert.Equal(t, "u-admin", d.UserID)

	svcAllowed := signTestJWT(t, testSigningKey, fixedNow.Add(time.Hour), map[string]any{
		"ServiceID": "adaptive_export",
	})
	d, err = g.AuthorizeTracepointDeployment(svcAllowed, "adaptive_export", "query_broker")
	require.NoError(t, err)
	assert.Equal(t, "adaptive_export", d.ServiceID)

	// Allowlisted for reads, NOT for tracepoint mutation.
	svcReadOnly := signTestJWT(t, testSigningKey, fixedNow.Add(time.Hour), map[string]any{
		"ServiceID": "dx",
	})
	_, err = g.AuthorizeTracepointDeployment(svcReadOnly, "adaptive_export", "query_broker")
	assert.True(t, errors.Is(err, ErrSensitiveAccessDenied))

	g.SetForceScrub(true)
	_, err = g.AuthorizeTracepointDeployment(adminTok, "adaptive_export")
	assert.True(t, errors.Is(err, ErrSensitiveAccessDenied))
	_, err = g.AuthorizeTracepointDeployment(svcAllowed, "adaptive_export")
	assert.True(t, errors.Is(err, ErrSensitiveAccessDenied))
}
