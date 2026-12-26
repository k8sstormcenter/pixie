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
	"context"
	"crypto/tls"
	"crypto/x509"
	"encoding/base64"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net"
	"net/http"
	"os"
	"sort"
	"strings"
	"sync"
	"time"

	"github.com/lestrrat-go/jwx/jwa"
	"github.com/lestrrat-go/jwx/jwk"
	"github.com/lestrrat-go/jwx/jwt"
)

const (
	// DefaultAudience is the default bound ServiceAccount token audience.
	DefaultAudience = "px-soc"

	defaultRefreshTTL      = 5 * time.Minute
	defaultKidMissCooldown = 60 * time.Second
	defaultAcceptableSkew  = 60 * time.Second
	inClusterCACertPath    = "/var/run/secrets/kubernetes.io/serviceaccount/ca.crt"
	inClusterSATokenPath   = "/var/run/secrets/kubernetes.io/serviceaccount/token"
)

// ErrJWKSUnavailable is returned when Kubernetes JWKS keys cannot be fetched
// or parsed (e.g. API server unreachable, TLS/CA failure, or non-200 response).
var ErrJWKSUnavailable = errors.New("k8sauth: JWKS unavailable")

// ErrInvalidToken is returned when a bound ServiceAccount token fails format,
// signature, audience, expiration, or subject allowlist validation.
var ErrInvalidToken = errors.New("k8sauth: invalid token")

// Config configures a Kubernetes bound ServiceAccount JWT verifier.
type Config struct {
	JWKSFile        string
	JWKSURL         string
	CACertFile      string
	SATokenFile     string
	Audience        string
	AllowedSubjects []string
	Now             func() time.Time
}

// Verifier validates RS256 and ES256 Kubernetes bound ServiceAccount tokens
// against a local JWKS file or the in-cluster /openid/v1/jwks endpoint.
type Verifier struct {
	jwksFile        string
	jwksURL         string
	caCertFile      string
	saTokenFile     string
	audience        string
	allowedSubjects map[string]struct{}
	now             func() time.Time

	mu          sync.Mutex
	cachedSet   jwk.Set
	lastFetch   time.Time
	lastAttempt time.Time
	httpClient  *http.Client
}

func normalizeConfig(cfg Config) (jwksFile, jwksURL, caFile, tokFile, aud string, allowed map[string]struct{}, cacheKey string) {
	aud = strings.TrimSpace(cfg.Audience)
	if aud == "" {
		aud = DefaultAudience
	}
	allowed = make(map[string]struct{}, len(cfg.AllowedSubjects))
	for _, s := range cfg.AllowedSubjects {
		for _, item := range strings.Split(s, ",") {
			if trimmed := strings.TrimSpace(item); trimmed != "" {
				allowed[trimmed] = struct{}{}
			}
		}
	}
	sortedSubjects := make([]string, 0, len(allowed))
	for s := range allowed {
		sortedSubjects = append(sortedSubjects, s)
	}
	sort.Strings(sortedSubjects)

	jwksFile = strings.TrimSpace(cfg.JWKSFile)
	jwksURL = strings.TrimSpace(cfg.JWKSURL)
	caFile = strings.TrimSpace(cfg.CACertFile)
	if caFile == "" {
		caFile = inClusterCACertPath
	}
	tokFile = strings.TrimSpace(cfg.SATokenFile)
	if tokFile == "" {
		tokFile = inClusterSATokenPath
	}
	cacheKey = strings.Join([]string{
		jwksFile,
		jwksURL,
		caFile,
		tokFile,
		aud,
		strings.Join(sortedSubjects, ","),
	}, "\x00")
	return jwksFile, jwksURL, caFile, tokFile, aud, allowed, cacheKey
}

// NewVerifier creates a Verifier from cfg.
func NewVerifier(cfg Config) *Verifier {
	jwksFile, jwksURL, caFile, tokFile, aud, allowed, _ := normalizeConfig(cfg)
	nowFn := cfg.Now
	if nowFn == nil {
		nowFn = time.Now
	}
	return &Verifier{
		jwksFile:        jwksFile,
		jwksURL:         jwksURL,
		caCertFile:      caFile,
		saTokenFile:     tokFile,
		audience:        aud,
		allowedSubjects: allowed,
		now:             nowFn,
	}
}

var (
	sharedMu        sync.Mutex
	sharedVerifiers = make(map[string]*Verifier)
)

// SharedVerifier returns a process-wide cached Verifier keyed by the
// canonicalized Config so repeated callers share the same JWKS cache and HTTP
// transport instead of leaking idle connections to the Kubernetes API server.
// When cfg.Now is non-nil (typically in tests), a standalone Verifier is
// returned to avoid polluting the shared cache with a custom clock.
func SharedVerifier(cfg Config) (*Verifier, error) {
	if cfg.Now != nil {
		return NewVerifier(cfg), nil
	}
	_, _, _, _, _, _, cacheKey := normalizeConfig(cfg)
	sharedMu.Lock()
	defer sharedMu.Unlock()
	if v, ok := sharedVerifiers[cacheKey]; ok {
		return v, nil
	}
	v := NewVerifier(cfg)
	sharedVerifiers[cacheKey] = v
	return v, nil
}

// Enabled reports whether at least one allowed subject is configured.
func (v *Verifier) Enabled() bool {
	return v != nil && len(v.allowedSubjects) > 0
}

// Audience returns the expected JWT audience.
func (v *Verifier) Audience() string {
	if v == nil || v.audience == "" {
		return DefaultAudience
	}
	return v.audience
}

type jwtHeader struct {
	Alg string `json:"alg"`
	Kid string `json:"kid"`
}

func parseHeader(tokenString string) (jwa.SignatureAlgorithm, jwa.KeyType, string, error) {
	parts := strings.Split(tokenString, ".")
	if len(parts) != 3 {
		return "", "", "", errors.New("k8sauth: malformed compact JWT")
	}
	rawHdr, err := base64.RawURLEncoding.DecodeString(parts[0])
	if err != nil {
		rawHdr, err = base64.StdEncoding.DecodeString(parts[0])
		if err != nil {
			return "", "", "", errors.New("k8sauth: invalid JWT header encoding")
		}
	}
	var hdr jwtHeader
	if err := json.Unmarshal(rawHdr, &hdr); err != nil {
		return "", "", "", errors.New("k8sauth: invalid JWT header JSON")
	}
	switch hdr.Alg {
	case "RS256":
		return jwa.RS256, jwa.RSA, hdr.Kid, nil
	case "ES256":
		return jwa.ES256, jwa.EC, hdr.Kid, nil
	default:
		return "", "", "", fmt.Errorf("k8sauth: unsupported JWT alg %q", hdr.Alg)
	}
}

func (v *Verifier) loadRawJWKS() ([]byte, error) {
	if v.jwksFile != "" {
		return os.ReadFile(v.jwksFile)
	}
	endpoint := v.jwksURL
	inCluster := endpoint == ""
	if inCluster {
		host := strings.TrimSpace(os.Getenv("KUBERNETES_SERVICE_HOST"))
		port := strings.TrimSpace(os.Getenv("KUBERNETES_SERVICE_PORT"))
		if host == "" {
			return nil, errors.New("k8sauth: KUBERNETES_SERVICE_HOST not set and no JWKS file configured")
		}
		if port == "" {
			port = "443"
		}
		endpoint = "https://" + net.JoinHostPort(host, port) + "/openid/v1/jwks"
	}
	if v.httpClient == nil {
		tlsCfg := &tls.Config{MinVersion: tls.VersionTLS12}
		caBytes, caErr := os.ReadFile(v.caCertFile)
		if inCluster {
			if caErr != nil {
				return nil, fmt.Errorf("k8sauth: failed to read in-cluster CA file %q: %w", v.caCertFile, caErr)
			}
			if strings.TrimSpace(string(caBytes)) == "" {
				return nil, fmt.Errorf("k8sauth: empty in-cluster CA file %q", v.caCertFile)
			}
		}
		if caErr == nil && len(caBytes) > 0 {
			pool := x509.NewCertPool()
			if !pool.AppendCertsFromPEM(caBytes) {
				return nil, errors.New("k8sauth: invalid PEM in Kubernetes CA file")
			}
			tlsCfg.RootCAs = pool
		}
		v.httpClient = &http.Client{
			Timeout: 5 * time.Second,
			Transport: &http.Transport{
				Proxy:               http.ProxyFromEnvironment,
				TLSClientConfig:     tlsCfg,
				MaxIdleConns:        2,
				MaxIdleConnsPerHost: 1,
				IdleConnTimeout:     90 * time.Second,
				TLSHandshakeTimeout: 5 * time.Second,
			},
		}
	}
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	req, err := http.NewRequestWithContext(ctx, http.MethodGet, endpoint, nil)
	if err != nil {
		return nil, err
	}
	if saTok, err := os.ReadFile(v.saTokenFile); err == nil {
		if bearer := strings.TrimSpace(string(saTok)); bearer != "" {
			req.Header.Set("Authorization", "Bearer "+bearer)
		}
	}
	resp, err := v.httpClient.Do(req)
	if err != nil {
		return nil, err
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		return nil, fmt.Errorf("k8sauth: JWKS endpoint returned HTTP %d", resp.StatusCode)
	}
	return io.ReadAll(io.LimitReader(resp.Body, 1<<20))
}

func (v *Verifier) keySet(forceOnKidMiss bool) (jwk.Set, error) {
	v.mu.Lock()
	defer v.mu.Unlock()

	now := v.now()
	if v.jwksFile != "" {
		raw, err := v.loadRawJWKS()
		if err != nil {
			return nil, err
		}
		return jwk.Parse(raw)
	}
	needFetch := v.cachedSet == nil || now.Sub(v.lastFetch) >= defaultRefreshTTL
	if !needFetch && forceOnKidMiss && now.Sub(v.lastAttempt) >= defaultKidMissCooldown {
		needFetch = true
	}
	if !needFetch {
		return v.cachedSet, nil
	}
	v.lastAttempt = now
	raw, err := v.loadRawJWKS()
	if err != nil {
		if v.cachedSet != nil {
			return v.cachedSet, nil
		}
		return nil, err
	}
	parsed, err := jwk.Parse(raw)
	if err != nil {
		return nil, err
	}
	v.cachedSet = parsed
	v.lastFetch = now
	return parsed, nil
}

// Verify cryptographically validates tokenString and checks aud, exp/nbf, and
// explicit subject allowlisting. Returns the verified subject and exp unix timestamp.
func (v *Verifier) Verify(tokenString string) (string, int64, error) {
	if !v.Enabled() {
		return "", 0, errors.New("k8sauth: bound SA subject allowlist is empty")
	}
	trimmed := strings.TrimSpace(tokenString)
	sigAlg, wantKty, kid, err := parseHeader(trimmed)
	if err != nil {
		return "", 0, fmt.Errorf("%w: %v", ErrInvalidToken, err)
	}

	set, err := v.keySet(false)
	if err != nil {
		return "", 0, fmt.Errorf("%w: %v", ErrJWKSUnavailable, err)
	}

	trySet := func(ks jwk.Set) (jwt.Token, bool) {
		matchedKid := false
		for it := ks.Iterate(context.Background()); it.Next(context.Background()); {
			k, ok := it.Pair().Value.(jwk.Key)
			if !ok || k.KeyType() != wantKty {
				continue
			}
			if kid != "" {
				if k.KeyID() != kid {
					continue
				}
				matchedKid = true
			}
			var rawKey interface{}
			if err := k.Raw(&rawKey); err != nil {
				continue
			}
			tok, parseErr := jwt.Parse(
				[]byte(trimmed),
				jwt.WithVerify(sigAlg, rawKey),
				jwt.WithAudience(v.audience),
				jwt.WithAcceptableSkew(defaultAcceptableSkew),
				jwt.WithClock(jwt.ClockFunc(v.now)),
				jwt.WithValidate(true),
			)
			if parseErr == nil {
				return tok, matchedKid
			}
		}
		return nil, matchedKid
	}

	tok, matchedKid := trySet(set)
	if tok == nil && kid != "" && !matchedKid && v.jwksFile == "" {
		if refreshed, rErr := v.keySet(true); rErr == nil && refreshed != nil {
			tok, _ = trySet(refreshed)
		}
	}
	if tok == nil {
		return "", 0, fmt.Errorf("%w: token signature or temporal/audience validation failed", ErrInvalidToken)
	}

	sub := strings.TrimSpace(tok.Subject())
	if sub == "" {
		return "", 0, fmt.Errorf("%w: empty subject claim", ErrInvalidToken)
	}
	if _, ok := v.allowedSubjects[sub]; !ok {
		return "", 0, fmt.Errorf("%w: subject %q is not allowlisted", ErrInvalidToken, sub)
	}
	return sub, tok.Expiration().Unix(), nil
}

var (
	envMu       sync.Mutex
	envCacheKey string
	envVerifier *Verifier
)

// AudienceFromEnv returns PL_K8S_BOUND_SA_AUDIENCE or DefaultAudience ("px-soc").
func AudienceFromEnv() string {
	if aud := strings.TrimSpace(os.Getenv("PL_K8S_BOUND_SA_AUDIENCE")); aud != "" {
		return aud
	}
	return DefaultAudience
}

// VerifyFromEnv verifies tokenString against the process-wide environment
// configuration (PL_K8S_BOUND_SA_ALLOWED_SUBJECTS, PL_K8S_BOUND_SA_AUDIENCE,
// PL_K8S_JWKS_FILE). Fails closed when PL_K8S_BOUND_SA_ALLOWED_SUBJECTS is unset.
func VerifyFromEnv(tokenString string) (string, int64, error) {
	subjects := strings.TrimSpace(os.Getenv("PL_K8S_BOUND_SA_ALLOWED_SUBJECTS"))
	if subjects == "" {
		return "", 0, errors.New("k8sauth: PL_K8S_BOUND_SA_ALLOWED_SUBJECTS not set")
	}
	aud := AudienceFromEnv()
	jwksFile := strings.TrimSpace(os.Getenv("PL_K8S_JWKS_FILE"))
	cacheKey := subjects + "|" + aud + "|" + jwksFile

	envMu.Lock()
	if envVerifier == nil || envCacheKey != cacheKey {
		envCacheKey = cacheKey
		envVerifier = NewVerifier(Config{
			JWKSFile:        jwksFile,
			Audience:        aud,
			AllowedSubjects: []string{subjects},
		})
	}
	v := envVerifier
	envMu.Unlock()

	return v.Verify(tokenString)
}
