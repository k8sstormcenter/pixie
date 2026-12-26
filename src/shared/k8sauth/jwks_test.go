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

package k8sauth

import (
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/rsa"
	"encoding/json"
	"encoding/pem"
	"errors"
	"net"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"sync/atomic"
	"testing"
	"time"

	"github.com/lestrrat-go/jwx/jwa"
	"github.com/lestrrat-go/jwx/jwk"
	"github.com/lestrrat-go/jwx/jwt"
	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
)

func signToken(t *testing.T, alg jwa.SignatureAlgorithm, kid string, priv interface{}, sub string, aud []string, exp time.Time) string {
	t.Helper()
	tok := jwt.New()
	require.NoError(t, tok.Set(jwt.SubjectKey, sub))
	require.NoError(t, tok.Set(jwt.AudienceKey, aud))
	require.NoError(t, tok.Set(jwt.ExpirationKey, exp))
	require.NoError(t, tok.Set(jwt.IssuedAtKey, exp.Add(-5*time.Minute)))

	key, err := jwk.New(priv)
	require.NoError(t, err)
	if kid != "" {
		require.NoError(t, key.Set(jwk.KeyIDKey, kid))
	}
	signed, err := jwt.Sign(tok, alg, key)
	require.NoError(t, err)
	return string(signed)
}

func TestVerifier_RS256AndES256(t *testing.T) {
	now := time.Unix(1770000000, 0)
	rsaPriv, err := rsa.GenerateKey(rand.Reader, 2048)
	require.NoError(t, err)
	ecPriv, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	require.NoError(t, err)

	rsaPubJWK, err := jwk.New(&rsaPriv.PublicKey)
	require.NoError(t, err)
	require.NoError(t, rsaPubJWK.Set(jwk.KeyIDKey, "rsa-1"))

	ecPubJWK, err := jwk.New(&ecPriv.PublicKey)
	require.NoError(t, err)
	require.NoError(t, ecPubJWK.Set(jwk.KeyIDKey, "ec-1"))

	set := jwk.NewSet()
	set.Add(rsaPubJWK)
	set.Add(ecPubJWK)
	jwksBytes, err := json.Marshal(set)
	require.NoError(t, err)

	jwksPath := filepath.Join(t.TempDir(), "jwks.json")
	require.NoError(t, os.WriteFile(jwksPath, jwksBytes, 0o600))

	v := NewVerifier(Config{
		JWKSFile:        jwksPath,
		Audience:        "px-soc",
		AllowedSubjects: []string{"system:serviceaccount:honey:dx-daemon"},
		Now:             func() time.Time { return now },
	})

	rsaTok := signToken(t, jwa.RS256, "rsa-1", rsaPriv, "system:serviceaccount:honey:dx-daemon", []string{"px-soc"}, now.Add(5*time.Minute))
	sub, exp, err := v.Verify(rsaTok)
	require.NoError(t, err)
	assert.Equal(t, "system:serviceaccount:honey:dx-daemon", sub)
	assert.Equal(t, now.Add(5*time.Minute).Unix(), exp)

	ecTok := signToken(t, jwa.ES256, "ec-1", ecPriv, "system:serviceaccount:honey:dx-daemon", []string{"px-soc"}, now.Add(5*time.Minute))
	sub, _, err = v.Verify(ecTok)
	require.NoError(t, err)
	assert.Equal(t, "system:serviceaccount:honey:dx-daemon", sub)

	wrongSub := signToken(t, jwa.ES256, "ec-1", ecPriv, "system:serviceaccount:default:other", []string{"px-soc"}, now.Add(5*time.Minute))
	_, _, err = v.Verify(wrongSub)
	assert.Error(t, err)

	wrongAud := signToken(t, jwa.ES256, "ec-1", ecPriv, "system:serviceaccount:honey:dx-daemon", []string{"other-aud"}, now.Add(5*time.Minute))
	_, _, err = v.Verify(wrongAud)
	assert.Error(t, err)

	expired := signToken(t, jwa.ES256, "ec-1", ecPriv, "system:serviceaccount:honey:dx-daemon", []string{"px-soc"}, now.Add(-2*time.Minute))
	_, _, err = v.Verify(expired)
	assert.Error(t, err)
}

func TestVerifier_InClusterMissingCAFailsClosed(t *testing.T) {
	now := time.Unix(1770000000, 0)
	rsaPriv, err := rsa.GenerateKey(rand.Reader, 2048)
	require.NoError(t, err)
	tok := signToken(t, jwa.RS256, "rsa-1", rsaPriv, "system:serviceaccount:ns:sa", []string{"px-soc"}, now.Add(5*time.Minute))

	t.Setenv("KUBERNETES_SERVICE_HOST", "127.0.0.1")
	t.Setenv("KUBERNETES_SERVICE_PORT", "6443")

	tmpDir := t.TempDir()
	missingCA := filepath.Join(tmpDir, "missing-ca.crt")
	vMissing := NewVerifier(Config{
		CACertFile:      missingCA,
		Audience:        "px-soc",
		AllowedSubjects: []string{"system:serviceaccount:ns:sa"},
		Now:             func() time.Time { return now },
	})
	_, _, err = vMissing.Verify(tok)
	require.Error(t, err)
	assert.Contains(t, err.Error(), "failed to read in-cluster CA file")

	emptyCA := filepath.Join(tmpDir, "empty-ca.crt")
	require.NoError(t, os.WriteFile(emptyCA, []byte("   \n"), 0o600))
	vEmpty := NewVerifier(Config{
		CACertFile:      emptyCA,
		Audience:        "px-soc",
		AllowedSubjects: []string{"system:serviceaccount:ns:sa"},
		Now:             func() time.Time { return now },
	})
	_, _, err = vEmpty.Verify(tok)
	require.Error(t, err)
	assert.Contains(t, err.Error(), "empty in-cluster CA file")
}

func TestSharedVerifier_ReusesCacheAndBoundedTransport(t *testing.T) {
	now := time.Now()
	rsaPriv, err := rsa.GenerateKey(rand.Reader, 2048)
	require.NoError(t, err)

	rsaPubJWK, err := jwk.New(&rsaPriv.PublicKey)
	require.NoError(t, err)
	require.NoError(t, rsaPubJWK.Set(jwk.KeyIDKey, "rsa-shared-1"))

	set := jwk.NewSet()
	set.Add(rsaPubJWK)
	jwksBytes, err := json.Marshal(set)
	require.NoError(t, err)

	var fetches atomic.Int64
	var newTCPConns atomic.Int64
	srv := httptest.NewUnstartedServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		fetches.Add(1)
		w.Header().Set("Content-Type", "application/json")
		_, _ = w.Write(jwksBytes)
	}))
	srv.Config.ConnState = func(_ net.Conn, state http.ConnState) {
		if state == http.StateNew {
			newTCPConns.Add(1)
		}
	}
	srv.StartTLS()
	defer srv.Close()

	caPEM := pem.EncodeToMemory(&pem.Block{
		Type:  "CERTIFICATE",
		Bytes: srv.Certificate().Raw,
	})
	caPath := filepath.Join(t.TempDir(), "ca.crt")
	require.NoError(t, os.WriteFile(caPath, caPEM, 0o600))

	tok := signToken(t, jwa.RS256, "rsa-shared-1", rsaPriv, "system:serviceaccount:ns:collector", []string{"px-soc"}, now.Add(5*time.Minute))

	var first *Verifier
	for i := 0; i < 50; i++ {
		subjects := []string{"system:serviceaccount:ns:other", "system:serviceaccount:ns:collector"}
		if i%2 == 1 {
			subjects = []string{" system:serviceaccount:ns:collector , system:serviceaccount:ns:other "}
		}
		v, err := SharedVerifier(Config{
			JWKSURL:         srv.URL + "/openid/v1/jwks",
			CACertFile:      caPath,
			Audience:        "px-soc",
			AllowedSubjects: subjects,
		})
		require.NoError(t, err)
		if first == nil {
			first = v
		} else {
			assert.Same(t, first, v)
		}
		sub, _, err := v.Verify(tok)
		require.NoError(t, err)
		assert.Equal(t, "system:serviceaccount:ns:collector", sub)
	}

	assert.Equal(t, int64(1), fetches.Load(), "expected JWKS endpoint to be fetched exactly once across 50 calls")
	assert.Equal(t, int64(1), newTCPConns.Load(), "expected exactly 1 TCP connection across 50 calls")

	require.NotNil(t, first)
	require.NotNil(t, first.httpClient)
	tr, ok := first.httpClient.Transport.(*http.Transport)
	require.True(t, ok, "expected *http.Transport")
	assert.Equal(t, 1, tr.MaxIdleConnsPerHost)
	assert.Equal(t, 2, tr.MaxIdleConns)
	assert.Equal(t, 90*time.Second, tr.IdleConnTimeout)
	assert.Equal(t, 5*time.Second, tr.TLSHandshakeTimeout)
}

func TestVerifier_DistinguishesJWKSUnavailableFromInvalidToken(t *testing.T) {
	now := time.Now()
	rsaPriv, err := rsa.GenerateKey(rand.Reader, 2048)
	require.NoError(t, err)

	rsaPubJWK, err := jwk.New(&rsaPriv.PublicKey)
	require.NoError(t, err)
	require.NoError(t, rsaPubJWK.Set(jwk.KeyIDKey, "rsa-err-1"))

	set := jwk.NewSet()
	set.Add(rsaPubJWK)
	jwksBytes, err := json.Marshal(set)
	require.NoError(t, err)

	var return500 atomic.Bool
	return500.Store(true)
	srv := httptest.NewTLSServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if return500.Load() {
			http.Error(w, "upstream down", http.StatusInternalServerError)
			return
		}
		w.Header().Set("Content-Type", "application/json")
		_, _ = w.Write(jwksBytes)
	}))
	defer srv.Close()

	caPEM := pem.EncodeToMemory(&pem.Block{
		Type:  "CERTIFICATE",
		Bytes: srv.Certificate().Raw,
	})
	caPath := filepath.Join(t.TempDir(), "ca.crt")
	require.NoError(t, os.WriteFile(caPath, caPEM, 0o600))

	tok := signToken(t, jwa.RS256, "rsa-err-1", rsaPriv, "system:serviceaccount:ns:collector", []string{"px-soc"}, now.Add(5*time.Minute))

	vUnavail := NewVerifier(Config{
		JWKSURL:         srv.URL + "/openid/v1/jwks",
		CACertFile:      caPath,
		Audience:        "px-soc",
		AllowedSubjects: []string{"system:serviceaccount:ns:collector"},
	})
	_, _, err = vUnavail.Verify(tok)
	require.Error(t, err)
	assert.True(t, errors.Is(err, ErrJWKSUnavailable), "expected ErrJWKSUnavailable, got: %v", err)
	assert.False(t, errors.Is(err, ErrInvalidToken))

	return500.Store(false)
	vOK := NewVerifier(Config{
		JWKSURL:         srv.URL + "/openid/v1/jwks",
		CACertFile:      caPath,
		Audience:        "px-soc",
		AllowedSubjects: []string{"system:serviceaccount:ns:other"},
	})
	_, _, err = vOK.Verify(tok)
	require.Error(t, err)
	assert.True(t, errors.Is(err, ErrInvalidToken), "expected ErrInvalidToken, got: %v", err)
	assert.False(t, errors.Is(err, ErrJWKSUnavailable))
}
