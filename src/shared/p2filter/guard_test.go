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
	"crypto/ed25519"
	"crypto/rand"
	"crypto/x509"
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"encoding/pem"
	"errors"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"sync"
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
	assert.Equal(t, "remote_scrubber_error_builtin_fallback", d.Reason)
	assert.Equal(t, []string{"prod"}, colStrings(out.Cols[0]))
	assert.Equal(t, []string{"checkout-7f9b"}, colStrings(out.Cols[1]))
	assert.Equal(t, []string{"200"}, colStrings(out.Cols[2]))
	assert.Equal(t, []string{`{"email":"<REDACTED_EMAIL>","token":"secret-value"}`}, colStrings(out.Cols[3]))

	vrb := &vizierpb.RowBatchData{
		NumRows: 1,
		Cols: []*vizierpb.Column{
			{ColData: &vizierpb.Column_StringData{StringData: &vizierpb.StringColumn{Data: [][]byte{[]byte("prod")}}}},
			{ColData: &vizierpb.Column_StringData{StringData: &vizierpb.StringColumn{Data: [][]byte{[]byte("/api/login")}}}},
			{ColData: &vizierpb.Column_StringData{StringData: &vizierpb.StringColumn{Data: [][]byte{[]byte(`{"email":"alice@example.com","iban":"DE89370400440532013000","password":"top-secret-pw"}`)}}}},
		},
	}
	vd := g.FilterVizierRowBatch("", "http_events", []string{"namespace", "req_path", "req_body"}, vrb)
	assert.True(t, vd.Scrubbed)
	assert.Equal(t, "remote_scrubber_error_builtin_fallback", vd.Reason)
	assert.Equal(t, "prod", string(vrb.Cols[0].GetStringData().Data[0]))
	assert.Equal(t, "/api/login", string(vrb.Cols[1].GetStringData().Data[0]))
	assert.Equal(t, `{"email":"<REDACTED_EMAIL>","iban":"<REDACTED_IBAN>","password":"<REDACTED_SECRET>"}`, string(vrb.Cols[2].GetStringData().Data[0]))
}

func TestGuard_PreservesNetworkStructuralColumns(t *testing.T) {
	var calls atomic.Int64
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		calls.Add(1)
		var req scrubRequest
		require.NoError(t, json.NewDecoder(r.Body).Decode(&req))
		assert.NotContains(t, req.StringCols, "0")
		assert.NotContains(t, req.StringCols, "1")
		assert.NotContains(t, req.StringCols, "2")
		assert.NotContains(t, req.StringCols, "3")
		assert.NotContains(t, req.StringCols, "4")

		outCols := make(map[string][]string, len(req.StringCols))
		for k, vals := range req.StringCols {
			scrubbed := make([]string, len(vals))
			for i, v := range vals {
				scrubbed[i] = strings.ReplaceAll(v, "alice@example.com", "<REDACTED_EMAIL>")
			}
			outCols[k] = scrubbed
		}
		w.Header().Set("Content-Type", "application/json")
		require.NoError(t, json.NewEncoder(w).Encode(scrubResponse{
			Scrubbed:      true,
			Reason:        "remote_scrubbed",
			RedactedSpans: 1,
			StringCols:    outCols,
		}))
	}))
	defer srv.Close()

	g := NewGuard(
		testSigningKey,
		WithClock(func() time.Time { return fixedNow }),
		WithScrubberURL(srv.URL),
	)

	vrb := &vizierpb.RowBatchData{
		NumRows: 1,
		Cols: []*vizierpb.Column{
			{ColData: &vizierpb.Column_StringData{StringData: &vizierpb.StringColumn{Data: [][]byte{[]byte("10.244.1.15")}}}},
			{ColData: &vizierpb.Column_StringData{StringData: &vizierpb.StringColumn{Data: [][]byte{[]byte("10.244.2.30")}}}},
			{ColData: &vizierpb.Column_StringData{StringData: &vizierpb.StringColumn{Data: [][]byte{[]byte("10.0.0.1")}}}},
			{ColData: &vizierpb.Column_StringData{StringData: &vizierpb.StringColumn{Data: [][]byte{[]byte("10.0.0.2")}}}},
			{ColData: &vizierpb.Column_StringData{StringData: &vizierpb.StringColumn{Data: [][]byte{[]byte("curl")}}}},
			{ColData: &vizierpb.Column_StringData{StringData: &vizierpb.StringColumn{Data: [][]byte{[]byte("alice@example.com")}}}},
		},
	}
	colNames := []string{"remote_addr", "local_addr", "src", "dst", "comm", "req_body"}
	d := g.FilterVizierRowBatch("", "http_events", colNames, vrb)
	assert.True(t, d.Scrubbed)
	assert.Equal(t, int64(1), calls.Load())
	assert.Equal(t, "10.244.1.15", string(vrb.Cols[0].GetStringData().Data[0]))
	assert.Equal(t, "10.244.2.30", string(vrb.Cols[1].GetStringData().Data[0]))
	assert.Equal(t, "10.0.0.1", string(vrb.Cols[2].GetStringData().Data[0]))
	assert.Equal(t, "10.0.0.2", string(vrb.Cols[3].GetStringData().Data[0]))
	assert.Equal(t, "curl", string(vrb.Cols[4].GetStringData().Data[0]))
	assert.Equal(t, "<REDACTED_EMAIL>", string(vrb.Cols[5].GetStringData().Data[0]))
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

func TestParseEd25519Key_Formats(t *testing.T) {
	pub, priv, err := ed25519.GenerateKey(rand.Reader)
	require.NoError(t, err)

	pkcs8DER, err := x509.MarshalPKCS8PrivateKey(priv)
	require.NoError(t, err)
	pkcs8PEM := pem.EncodeToMemory(&pem.Block{Type: "PRIVATE KEY", Bytes: pkcs8DER})

	seed := priv.Seed()
	rawSeedPEM := pem.EncodeToMemory(&pem.Block{Type: "ED25519 PRIVATE KEY", Bytes: seed})

	for _, tc := range []struct {
		name string
		raw  []byte
	}{
		{"pkcs8_pem", pkcs8PEM},
		{"raw_seed_pem", rawSeedPEM},
		{"hex_seed", []byte(hex.EncodeToString(seed) + "\n")},
		{"hex_full_priv", []byte(hex.EncodeToString(priv))},
		{"base64_std_seed", []byte(base64.StdEncoding.EncodeToString(seed))},
		{"base64_rawurl_priv", []byte(base64.RawURLEncoding.EncodeToString(priv))},
		{"base64_pkcs8_der", []byte(base64.StdEncoding.EncodeToString(pkcs8DER))},
		{"raw_seed_bytes", seed},
		{"raw_priv_bytes", priv},
	} {
		t.Run("priv_"+tc.name, func(t *testing.T) {
			parsed, parseErr := ParseEd25519PrivateKey(tc.raw)
			require.NoError(t, parseErr)
			assert.Equal(t, pub, parsed.Public().(ed25519.PublicKey))
		})
	}

	_, err = ParseEd25519PrivateKey([]byte("not-a-valid-key"))
	assert.Error(t, err)

	pkixDER, err := x509.MarshalPKIXPublicKey(pub)
	require.NoError(t, err)
	pkixPEM := pem.EncodeToMemory(&pem.Block{Type: "PUBLIC KEY", Bytes: pkixDER})
	rawPubPEM := pem.EncodeToMemory(&pem.Block{Type: "ED25519 PUBLIC KEY", Bytes: pub})

	for _, tc := range []struct {
		name string
		raw  []byte
	}{
		{"pkix_pem", pkixPEM},
		{"raw_pub_pem", rawPubPEM},
		{"hex_pub", []byte(hex.EncodeToString(pub) + "\n")},
		{"hex_pkix_der", []byte(hex.EncodeToString(pkixDER))},
		{"base64_std_pub", []byte(base64.StdEncoding.EncodeToString(pub))},
		{"base64_rawurl_pub", []byte(base64.RawURLEncoding.EncodeToString(pub))},
		{"base64_pkix_der", []byte(base64.StdEncoding.EncodeToString(pkixDER))},
		{"raw_pub_bytes", pub},
	} {
		t.Run("pub_"+tc.name, func(t *testing.T) {
			parsed, parseErr := ParseEd25519PublicKey(tc.raw)
			require.NoError(t, parseErr)
			assert.Equal(t, pub, parsed)
		})
	}

	_, err = ParseEd25519PublicKey([]byte("not-a-valid-pubkey"))
	assert.Error(t, err)
}

func TestGuard_CloudCapabilityEd25519Verification(t *testing.T) {
	cloudPub, cloudPriv, err := ed25519.GenerateKey(rand.Reader)
	require.NoError(t, err)
	_, roguePriv, err := ed25519.GenerateKey(rand.Reader)
	require.NoError(t, err)

	const targetClusterID = "123e4567-e89b-12d3-a456-426655440001"
	tmpDir := t.TempDir()
	pkixDER, err := x509.MarshalPKIXPublicKey(cloudPub)
	require.NoError(t, err)
	pubKeyFile := filepath.Join(tmpDir, "cloud_cap_pub.pem")
	require.NoError(t, os.WriteFile(pubKeyFile, pem.EncodeToMemory(&pem.Block{Type: "PUBLIC KEY", Bytes: pkixDER}), 0o600))

	g := NewGuard(
		testSigningKey,
		WithClock(func() time.Time { return fixedNow }),
		WithCloudCapabilityPubKeyFile(pubKeyFile),
		WithClusterID(targetClusterID),
	)

	t.Run("forged_hs256_sensitive_jwt_without_px_cloud_cap_fails_closed", func(t *testing.T) {
		forgedHS256 := signTestJWT(t, testSigningKey, fixedNow.Add(time.Hour), map[string]any{
			"UserID":                   "u-attacker",
			"OrgID":                    "org-42",
			"data_access_role":         "DATA_ACCESS_SENSITIVE",
			"org_p2_scrubbing_enabled": false,
		})
		d := g.Evaluate(forgedHS256)
		assert.True(t, d.Scrubbed)
		assert.Equal(t, "missing_cloud_capability", d.Reason)

		_, mutErr := g.AuthorizeSensitiveMutation(forgedHS256)
		assert.ErrorIs(t, mutErr, ErrSensitiveAccessDenied)
	})

	t.Run("wrong_ed25519_key_expired_or_wrong_cluster_fails_closed", func(t *testing.T) {
		wrongKeyCap, signErr := SignCloudCapability(roguePriv, CloudCapabilityClaims{
			Sub:       "u-admin",
			OrgID:     "org-42",
			ClusterID: targetClusterID,
			Role:      "DATA_ACCESS_SENSITIVE",
			OrgScrub:  false,
			Exp:       fixedNow.Add(5 * time.Minute).Unix(),
		})
		require.NoError(t, signErr)

		expiredCap, signErr := SignCloudCapability(cloudPriv, CloudCapabilityClaims{
			Sub:       "u-admin",
			OrgID:     "org-42",
			ClusterID: targetClusterID,
			Role:      "DATA_ACCESS_SENSITIVE",
			OrgScrub:  false,
			Exp:       fixedNow.Unix(),
		})
		require.NoError(t, signErr)

		wrongClusterCap, signErr := SignCloudCapability(cloudPriv, CloudCapabilityClaims{
			Sub:       "u-admin",
			OrgID:     "org-42",
			ClusterID: "999e4567-e89b-12d3-a456-426655449999",
			Role:      "DATA_ACCESS_SENSITIVE",
			OrgScrub:  false,
			Exp:       fixedNow.Add(5 * time.Minute).Unix(),
		})
		require.NoError(t, signErr)

		for _, capStr := range []string{wrongKeyCap, expiredCap, wrongClusterCap, "malformed"} {
			tok := signTestJWT(t, testSigningKey, fixedNow.Add(time.Hour), map[string]any{
				"UserID":                   "u-admin",
				"OrgID":                    "org-42",
				"data_access_role":         "DATA_ACCESS_SENSITIVE",
				"org_p2_scrubbing_enabled": false,
				CloudCapabilityClaimKey:    capStr,
			})
			d := g.Evaluate(tok)
			assert.True(t, d.Scrubbed)
			assert.Equal(t, "invalid_cloud_capability", d.Reason)
		}
	})

	t.Run("cloud_cap_enforces_role_org_scrub_and_principal_match", func(t *testing.T) {
		// Outer HS256 JWT lies about DATA_ACCESS_SENSITIVE, but Cloud signed EVERYDAY_DEBUG.
		everydayCap, signErr := SignCloudCapability(cloudPriv, CloudCapabilityClaims{
			Sub:       "u-dev",
			OrgID:     "org-42",
			ClusterID: targetClusterID,
			Role:      "DATA_ACCESS_EVERYDAY_DEBUG",
			OrgScrub:  false,
			Exp:       fixedNow.Add(5 * time.Minute).Unix(),
		})
		require.NoError(t, signErr)
		tok := signTestJWT(t, testSigningKey, fixedNow.Add(time.Hour), map[string]any{
			"UserID":                   "u-dev",
			"OrgID":                    "org-42",
			"data_access_role":         "DATA_ACCESS_SENSITIVE",
			"org_p2_scrubbing_enabled": false,
			CloudCapabilityClaimKey:    everydayCap,
		})
		d := g.Evaluate(tok)
		assert.True(t, d.Scrubbed)
		assert.Equal(t, "insufficient_data_access_role", d.Reason)

		// Outer HS256 JWT lies about org_p2_scrubbing_enabled=false, but Cloud signed OrgScrub=true.
		orgScrubCap, signErr := SignCloudCapability(cloudPriv, CloudCapabilityClaims{
			Sub:       "u-admin",
			OrgID:     "org-42",
			ClusterID: targetClusterID,
			Role:      "DATA_ACCESS_SENSITIVE",
			OrgScrub:  true,
			Exp:       fixedNow.Add(5 * time.Minute).Unix(),
		})
		require.NoError(t, signErr)
		tok = signTestJWT(t, testSigningKey, fixedNow.Add(time.Hour), map[string]any{
			"UserID":                   "u-admin",
			"OrgID":                    "org-42",
			"data_access_role":         "DATA_ACCESS_SENSITIVE",
			"org_p2_scrubbing_enabled": false,
			CloudCapabilityClaimKey:    orgScrubCap,
		})
		d = g.Evaluate(tok)
		assert.True(t, d.Scrubbed)
		assert.Equal(t, "org_p2_scrubbing_enabled", d.Reason)

		// Valid sensitive capability, but outer HS256 JWT changes UserID to frame another user.
		validCap, signErr := SignCloudCapability(cloudPriv, CloudCapabilityClaims{
			Sub:       "u-admin",
			OrgID:     "org-42",
			ClusterID: targetClusterID,
			Role:      "DATA_ACCESS_SENSITIVE",
			OrgScrub:  false,
			Exp:       fixedNow.Add(5 * time.Minute).Unix(),
		})
		require.NoError(t, signErr)
		mismatchTok := signTestJWT(t, testSigningKey, fixedNow.Add(time.Hour), map[string]any{
			"UserID":                   "u-other",
			"OrgID":                    "org-42",
			"data_access_role":         "DATA_ACCESS_SENSITIVE",
			"org_p2_scrubbing_enabled": false,
			CloudCapabilityClaimKey:    validCap,
		})
		d = g.Evaluate(mismatchTok)
		assert.True(t, d.Scrubbed)
		assert.Equal(t, "cloud_capability_principal_mismatch", d.Reason)

		// Valid Cloud Ed25519 capability + matching HS256 JWT succeeds!
		validTok := signTestJWT(t, testSigningKey, fixedNow.Add(time.Hour), map[string]any{
			"UserID":                   "u-admin",
			"OrgID":                    "org-42",
			"Email":                    "admin@example.org",
			"data_access_role":         "DATA_ACCESS_SENSITIVE",
			"org_p2_scrubbing_enabled": false,
			CloudCapabilityClaimKey:    validCap,
		})
		d = g.Evaluate(validTok)
		assert.False(t, d.Scrubbed)
		assert.True(t, d.AuditedSensitiveAccess)
		assert.Equal(t, "u-admin", d.UserID)
		assert.Equal(t, "org-42", d.OrgID)
		assert.Equal(t, "authorized_sensitive_user", d.Reason)
	})

	t.Run("corrupt_cloud_capability_pubkey_fails_closed", func(t *testing.T) {
		badGuard := NewGuardFromConfig(Config{
			SigningKey:            testSigningKey,
			CloudCapabilityPubKey: "corrupt-pubkey",
		})
		d := badGuard.Evaluate("")
		assert.True(t, d.Scrubbed)
		assert.Equal(t, "invalid_cloud_capability_pubkey", d.Reason)
	})
}

func TestGuard_BoundSATokenOutboundAuth(t *testing.T) {
	tmpDir := t.TempDir()
	saTokenPath := filepath.Join(tmpDir, "token")
	require.NoError(t, os.WriteFile(saTokenPath, []byte("projected-k8s-sa-token-v1\n"), 0o600))

	var mu sync.Mutex
	var lastAuthHeader string
	var lastCapHeader string

	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		mu.Lock()
		lastAuthHeader = r.Header.Get("Authorization")
		lastCapHeader = r.Header.Get("X-PX-P2-Capability")
		mu.Unlock()

		var req scrubRequest
		require.NoError(t, json.NewDecoder(r.Body).Decode(&req))
		out := make(map[string][]string, len(req.StringCols))
		for k, vals := range req.StringCols {
			scrubbed := make([]string, len(vals))
			for i, v := range vals {
				scrubbed[i] = strings.ReplaceAll(v, "alice@example.com", "[EMAIL]")
			}
			out[k] = scrubbed
		}
		w.Header().Set("Content-Type", "application/json")
		require.NoError(t, json.NewEncoder(w).Encode(scrubResponse{
			Scrubbed:      true,
			Reason:        "remote_scrubbed",
			RedactedSpans: 1,
			StringCols:    out,
		}))
	}))
	defer srv.Close()

	g := NewGuard(
		testSigningKey,
		WithClock(func() time.Time { return fixedNow }),
		WithScrubberURL(srv.URL),
		WithCallerTokenFile(saTokenPath),
	)
	cols, rb := sampleBatch()

	t.Run("sends_projected_sa_token_and_never_signs_outbound_capability_header", func(t *testing.T) {
		userTok := signTestJWT(t, testSigningKey, fixedNow.Add(time.Hour), map[string]any{
			"UserID":                   "u-admin",
			"OrgID":                    "org-42",
			"data_access_role":         "DATA_ACCESS_SENSITIVE",
			"org_p2_scrubbing_enabled": true,
		})
		out, d := g.FilterRowBatch(userTok, "http_events", cols, rb)
		assert.True(t, d.Scrubbed)
		assert.Equal(t, []string{`{"email":"[EMAIL]","token":"secret-value"}`}, colStrings(out.Cols[3]))

		mu.Lock()
		gotAuth := lastAuthHeader
		gotCap := lastCapHeader
		mu.Unlock()

		assert.Equal(t, "Bearer projected-k8s-sa-token-v1", gotAuth)
		assert.NotContains(t, gotAuth, userTok)
		assert.Empty(t, gotCap)
	})

	t.Run("rotated_sa_token_is_read_fresh", func(t *testing.T) {
		require.NoError(t, os.WriteFile(saTokenPath, []byte("projected-k8s-sa-token-v2"), 0o600))
		forgedTok := signTestJWT(t, wrongKey, fixedNow.Add(time.Hour), map[string]any{
			"UserID":                   "u-attacker",
			"OrgID":                    "org-42",
			"data_access_role":         "DATA_ACCESS_SENSITIVE",
			"org_p2_scrubbing_enabled": false,
		})
		_, d := g.FilterRowBatch(forgedTok, "http_events", cols, rb)
		assert.True(t, d.Scrubbed)

		mu.Lock()
		gotAuth := lastAuthHeader
		gotCap := lastCapHeader
		mu.Unlock()

		assert.Equal(t, "Bearer projected-k8s-sa-token-v2", gotAuth)
		assert.Empty(t, gotCap)
	})

	t.Run("absent_or_empty_caller_token_file_falls_back_to_forwarding_raw_jwt", func(t *testing.T) {
		emptyTokenPath := filepath.Join(tmpDir, "empty-token")
		require.NoError(t, os.WriteFile(emptyTokenPath, []byte("   \n"), 0o600))

		userTok := signTestJWT(t, testSigningKey, fixedNow.Add(time.Hour), map[string]any{
			"UserID":                   "u-dev",
			"OrgID":                    "org-42",
			"data_access_role":         "DATA_ACCESS_EVERYDAY_DEBUG",
			"org_p2_scrubbing_enabled": false,
		})

		for _, path := range []string{filepath.Join(tmpDir, "missing-token"), emptyTokenPath} {
			fallbackGuard := NewGuard(
				testSigningKey,
				WithClock(func() time.Time { return fixedNow }),
				WithScrubberURL(srv.URL),
				WithCallerTokenFile(path),
			)
			_, d := fallbackGuard.FilterRowBatch(userTok, "http_events", cols, rb)
			assert.True(t, d.Scrubbed)

			mu.Lock()
			gotAuth := lastAuthHeader
			gotCap := lastCapHeader
			mu.Unlock()
			assert.Equal(t, "Bearer "+userTok, gotAuth)
			assert.Empty(t, gotCap)
		}
	})
}

func TestGuard_ScrubberTLS_CustomCAAndSkipVerify(t *testing.T) {
	tlsSrv := httptest.NewTLSServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		require.NotNil(t, r.TLS)
		var req scrubRequest
		require.NoError(t, json.NewDecoder(r.Body).Decode(&req))
		out := make(map[string][]string, len(req.StringCols))
		for k, vals := range req.StringCols {
			scrubbed := make([]string, len(vals))
			for i, v := range vals {
				scrubbed[i] = strings.ReplaceAll(v, "alice@example.com", "[TLS_SCRUBBED_EMAIL]")
			}
			out[k] = scrubbed
		}
		w.Header().Set("Content-Type", "application/json")
		require.NoError(t, json.NewEncoder(w).Encode(scrubResponse{
			Scrubbed:      true,
			Reason:        "remote_tls_scrubbed",
			RedactedSpans: 1,
			StringCols:    out,
		}))
	}))
	defer tlsSrv.Close()

	caFile := filepath.Join(t.TempDir(), "scrubber-ca.pem")
	certPEM := pem.EncodeToMemory(&pem.Block{
		Type:  "CERTIFICATE",
		Bytes: tlsSrv.Certificate().Raw,
	})
	require.NoError(t, os.WriteFile(caFile, certPEM, 0o600))

	cols, rb := sampleBatch()

	t.Run("default_tls_rejects_untrusted_cert_and_falls_back_to_builtin", func(t *testing.T) {
		g := NewGuard(
			testSigningKey,
			WithClock(func() time.Time { return fixedNow }),
			WithScrubberURL(tlsSrv.URL),
		)
		out, d := g.FilterRowBatch("", "http_events", cols, rb)
		assert.True(t, d.Scrubbed)
		assert.Equal(t, "remote_scrubber_error_builtin_fallback", d.Reason)
		assert.Equal(t, []string{`{"email":"<REDACTED_EMAIL>","token":"secret-value"}`}, colStrings(out.Cols[3]))
	})

	t.Run("custom_ca_file_verifies_tls_server_cert", func(t *testing.T) {
		g := NewGuardFromConfig(Config{
			SigningKey:     testSigningKey,
			ScrubberURL:    tlsSrv.URL,
			ScrubberCAFile: caFile,
		})
		out, d := g.FilterRowBatch("", "http_events", cols, rb)
		assert.True(t, d.Scrubbed)
		assert.Equal(t, "remote_tls_scrubbed", d.Reason)
		assert.Equal(t, []string{`{"email":"[TLS_SCRUBBED_EMAIL]","token":"secret-value"}`}, colStrings(out.Cols[3]))
	})

	t.Run("tls_skip_verify_accepts_self_signed_cert_when_no_ca_file", func(t *testing.T) {
		hc, err := NewHTTPClient("", true)
		require.NoError(t, err)
		assert.Equal(t, defaultScrubTimeout, hc.Timeout)

		g := NewGuardFromConfig(Config{
			SigningKey:            testSigningKey,
			ScrubberURL:           tlsSrv.URL,
			ScrubberTLSSkipVerify: true,
		})
		out, d := g.FilterRowBatch("", "http_events", cols, rb)
		assert.True(t, d.Scrubbed)
		assert.Equal(t, "remote_tls_scrubbed", d.Reason)
		assert.Equal(t, []string{`{"email":"[TLS_SCRUBBED_EMAIL]","token":"secret-value"}`}, colStrings(out.Cols[3]))
	})

	t.Run("invalid_ca_file_falls_back_to_builtin", func(t *testing.T) {
		badCA := filepath.Join(t.TempDir(), "bad-ca.pem")
		require.NoError(t, os.WriteFile(badCA, []byte("not-a-pem-cert"), 0o600))

		g := NewGuardFromConfig(Config{
			SigningKey:            testSigningKey,
			ScrubberURL:           tlsSrv.URL,
			ScrubberCAFile:        badCA,
			ScrubberTLSSkipVerify: true,
		})
		out, d := g.FilterRowBatch("", "http_events", cols, rb)
		assert.True(t, d.Scrubbed)
		assert.Equal(t, "remote_scrubber_error_builtin_fallback", d.Reason)
		assert.Equal(t, []string{`{"email":"<REDACTED_EMAIL>","token":"secret-value"}`}, colStrings(out.Cols[3]))
	})
}
