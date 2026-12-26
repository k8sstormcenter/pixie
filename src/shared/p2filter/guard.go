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

// Package p2filter provides a pure-Go, fail-closed JWT-capability gate and
// optional remote P2 scrubbing client. Its only bypass mechanism is a
// cryptographically verified JWT carrying the required data-access role or an
// explicitly allowlisted service identity.
package p2filter

import (
	"bytes"
	"crypto/ed25519"
	"crypto/tls"
	"crypto/x509"
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"encoding/pem"
	"errors"
	"fmt"
	"io"
	"net/http"
	"os"
	"strconv"
	"strings"
	"sync/atomic"
	"time"

	"github.com/lestrrat-go/jwx/jwa"
	"github.com/lestrrat-go/jwx/jwk"
	"github.com/lestrrat-go/jwx/jwt"

	"px.dev/pixie/src/api/proto/vizierpb"
	"px.dev/pixie/src/shared/k8sauth"
	"px.dev/pixie/src/table_store/schemapb"
	schematypes "px.dev/pixie/src/table_store/schemapb/types"
)

const (
	defaultScrubTimeout = 2 * time.Second
	// CloudCapabilityClaimKey is the custom JWT claim key carrying a compact
	// Ed25519-signed capability assertion ("base64url(payload).base64url(sig)")
	// minted by Pixie Cloud (vzmgr).
	CloudCapabilityClaimKey = "px_cloud_cap"
)

// ErrSensitiveAccessDenied is returned by AuthorizeSensitiveMutation when the
// caller fails to present a valid, unexpired, cryptographically verified JWT
// granting sensitive data access with P2 scrubbing disabled.
var ErrSensitiveAccessDenied = errors.New("p2filter: sensitive data access denied")

// ErrInvalidCapabilityAssertion is returned when an Ed25519 Cloud capability
// assertion fails format, signature, cluster binding, or expiration checks.
var ErrInvalidCapabilityAssertion = errors.New("p2filter: invalid capability assertion")

// CloudCapabilityClaims is the JSON payload signed with Pixie Cloud's Ed25519
// private key in CloudCapabilityClaimKey ("px_cloud_cap").
type CloudCapabilityClaims struct {
	Sub       string `json:"sub"`
	OrgID     string `json:"org_id"`
	ClusterID string `json:"cluster_id"`
	Role      string `json:"role"`
	OrgScrub  bool   `json:"org_scrub"`
	Exp       int64  `json:"exp"`
}

// structuralColumns lists non-sensitive metadata columns preserved intact so
// joins, topology graphs, and service-level aggregations remain unaffected.
var structuralColumns = map[string]struct{}{
	"upid":           {},
	"pod":            {},
	"pod_name":       {},
	"namespace":      {},
	"service":        {},
	"service_name":   {},
	"node":           {},
	"node_name":      {},
	"hostname":       {},
	"container":      {},
	"container_name": {},
	"trace_role":     {},
	"status_code":    {},
	"resp_status":    {},
	"req_method":     {},
	"method":         {},
	"protocol":       {},
	"k8s_cluster":    {},
	"cluster_id":     {},
	"remote_addr":    {},
	"local_addr":     {},
	"src":            {},
	"dst":            {},
	"comm":           {},
}

// Decision describes the outcome of a Guard evaluation for audit logging and
// privacy telemetry.
type Decision struct {
	// Scrubbed is true whenever payload redaction was applied (or denied).
	Scrubbed bool
	// AuditedSensitiveAccess is true when unredacted access was granted to a
	// verified sensitive-data-access principal and should be audit logged.
	AuditedSensitiveAccess bool
	// Identity fields extracted from the cryptographically verified JWT.
	UserID    string
	OrgID     string
	Email     string
	ServiceID string
	// RedactedSpans is the total count of redacted PII/secret spans.
	RedactedSpans uint64
	// ByClass counts redacted spans grouped by classifier class name.
	ByClass map[string]uint64
	// Reason is a short machine-readable explanation of the decision.
	Reason string
}

type scrubRequest struct {
	TableName  string              `json:"table_name"`
	ColNames   []string            `json:"col_names"`
	StringCols map[string][]string `json:"string_cols"`
}

type scrubResponse struct {
	Scrubbed               bool                `json:"scrubbed"`
	AuditedSensitiveAccess bool                `json:"audited_sensitive_access"`
	Reason                 string              `json:"reason"`
	RedactedSpans          uint64              `json:"redacted_spans"`
	ByClass                map[string]uint64   `json:"by_class"`
	StringCols             map[string][]string `json:"string_cols"`
}

// Option configures a Guard.
type Option func(*Guard)

// Config holds configuration for constructing a Guard and its TLS 1.2+ remote
// scrubber HTTP client.
type Config struct {
	SigningKey                []byte
	Audience                  string
	AllowedServices           []string
	ForceScrub                bool
	ScrubberURL               string
	ScrubberCAFile            string
	ScrubberTLSSkipVerify     bool
	CallerTokenFile           string
	CloudCapabilityPubKey     string
	CloudCapabilityPubKeyFile string
	ClusterID                 string
	K8sAllowedSubjects        []string
	K8sAudience               string
	K8sJWKSFile               string
}

// NewHTTPClient constructs a 2s-timeout HTTP client with TLS 1.2+ enforced.
// When caFile is non-empty, its PEM root CA certificates are used to verify the
// remote scrubber server certificate (ignoring tlsSkipVerify). When caFile is
// empty and tlsSkipVerify is true, self-signed server certificates are accepted
// over TLS 1.2+.
func NewHTTPClient(caFile string, tlsSkipVerify bool) (*http.Client, error) {
	tlsCfg := &tls.Config{
		MinVersion: tls.VersionTLS12,
	}
	caFile = strings.TrimSpace(caFile)
	if caFile != "" {
		pemBytes, err := os.ReadFile(caFile)
		if err != nil {
			return nil, fmt.Errorf("p2filter: read scrubber CA file: %w", err)
		}
		pool := x509.NewCertPool()
		if !pool.AppendCertsFromPEM(pemBytes) {
			return nil, errors.New("p2filter: scrubber CA file contains no valid PEM certificates")
		}
		tlsCfg.RootCAs = pool
	} else if tlsSkipVerify {
		tlsCfg.InsecureSkipVerify = true
	}

	var transport *http.Transport
	if base, ok := http.DefaultTransport.(*http.Transport); ok && base != nil {
		transport = base.Clone()
	} else {
		transport = &http.Transport{}
	}
	transport.TLSClientConfig = tlsCfg

	return &http.Client{
		Timeout:   defaultScrubTimeout,
		Transport: transport,
	}, nil
}

// NewGuardFromConfig constructs a Guard from Config.
func NewGuardFromConfig(cfg Config) *Guard {
	opts := []Option{
		WithAudience(cfg.Audience),
		WithAllowedServices(cfg.AllowedServices...),
		WithForceScrub(cfg.ForceScrub),
		WithScrubberURL(cfg.ScrubberURL),
		WithScrubberTLS(cfg.ScrubberCAFile, cfg.ScrubberTLSSkipVerify),
		WithCallerTokenFile(cfg.CallerTokenFile),
		WithClusterID(cfg.ClusterID),
		WithK8sBoundServiceAuth(cfg.K8sJWKSFile, cfg.K8sAudience, cfg.K8sAllowedSubjects...),
	}
	if strings.TrimSpace(cfg.CloudCapabilityPubKeyFile) != "" {
		opts = append(opts, WithCloudCapabilityPubKeyFile(cfg.CloudCapabilityPubKeyFile))
	}
	if strings.TrimSpace(cfg.CloudCapabilityPubKey) != "" {
		opts = append(opts, WithCloudCapabilityPubKeyString(cfg.CloudCapabilityPubKey))
	}
	return NewGuard(cfg.SigningKey, opts...)
}

// WithAllowedServices allowlists internal ServiceJWTClaims ServiceID values
// that may read unredacted rows when ForceScrub is false. Service tokens are
// never accepted by AuthorizeSensitiveMutation.
func WithAllowedServices(serviceIDs ...string) Option {
	return func(g *Guard) {
		if g.allowedServices == nil {
			g.allowedServices = make(map[string]struct{}, len(serviceIDs))
		}
		for _, id := range serviceIDs {
			id = strings.TrimSpace(id)
			if id != "" {
				g.allowedServices[id] = struct{}{}
			}
		}
	}
}

// WithK8sBoundServiceAuth configures optional RS256/ES256 Kubernetes bound
// ServiceAccount JWT verification for internal collector services on read and
// allowlisted tracepoint paths. Service tokens are never accepted by AuthorizeSensitiveMutation.
func WithK8sBoundServiceAuth(jwksFile, audience string, allowedSubjects ...string) Option {
	return func(g *Guard) {
		v, err := k8sauth.SharedVerifier(k8sauth.Config{
			JWKSFile:        jwksFile,
			Audience:        audience,
			AllowedSubjects: allowedSubjects,
		})
		if err == nil && v.Enabled() {
			g.k8sVerifier = v
		}
	}
}

// WithAudience enforces an expected JWT audience ("aud") claim when non-empty.
func WithAudience(audience string) Option {
	return func(g *Guard) {
		g.audience = audience
	}
}

// WithScrubberURL configures the optional cluster-internal HTTP endpoint for
// extended P2 payload scrubbing; falls back to built-in P2 redaction when unset.
func WithScrubberURL(endpoint string) Option {
	return func(g *Guard) {
		g.scrubberURL = strings.TrimSpace(endpoint)
	}
}

// WithScrubberTLS configures the TLS 1.2+ HTTP client transport for outbound
// remote scrubber calls using either a custom PEM root CA bundle or (when
// caFile is empty) tlsSkipVerify for node-local self-signed certs. If caFile is
// non-empty and cannot be loaded, outbound scrubber calls fail closed.
func WithScrubberTLS(caFile string, tlsSkipVerify bool) Option {
	return func(g *Guard) {
		hc, err := NewHTTPClient(caFile, tlsSkipVerify)
		if err != nil {
			g.tlsConfigErr = err
			return
		}
		g.httpClient = hc
		g.tlsConfigErr = nil
	}
}

// WithCallerTokenFile configures the path to a projected Kubernetes
// ServiceAccount token (e.g. "/var/run/secrets/px-soc/token"). When the file
// exists and is non-empty, outbound remote scrubber requests read a fresh token
// from disk and send "Authorization: Bearer <sa_token>", falling back to
// forwarding rawJWT only when callerTokenFile is unset, absent, or empty.
func WithCallerTokenFile(path string) Option {
	return func(g *Guard) {
		g.callerTokenFile = strings.TrimSpace(path)
	}
}

// WithCloudCapabilityPublicKey configures Pixie Cloud's Ed25519 public key used
// to verify CloudCapabilityClaimKey ("px_cloud_cap") assertions on user tokens.
func WithCloudCapabilityPublicKey(pub ed25519.PublicKey) Option {
	return func(g *Guard) {
		if g.cloudPubKeyErr != nil {
			return
		}
		if len(pub) == 0 {
			return
		}
		if len(pub) != ed25519.PublicKeySize {
			g.cloudPubKey = nil
			g.cloudPubKeyErr = fmt.Errorf("p2filter: invalid ed25519 public key length %d", len(pub))
			return
		}
		cp := make(ed25519.PublicKey, ed25519.PublicKeySize)
		copy(cp, pub)
		g.cloudPubKey = cp
	}
}

// WithCloudCapabilityPubKeyString parses an inline PEM, base64, or hex encoded
// Ed25519 public key from Pixie Cloud. When raw is non-empty and cannot be
// parsed, Guard fails closed.
func WithCloudCapabilityPubKeyString(raw string) Option {
	return func(g *Guard) {
		if g.cloudPubKeyErr != nil {
			return
		}
		trimmed := strings.TrimSpace(raw)
		if trimmed == "" {
			return
		}
		pub, err := ParseEd25519PublicKey([]byte(trimmed))
		if err != nil {
			g.cloudPubKey = nil
			g.cloudPubKeyErr = err
			return
		}
		g.cloudPubKey = pub
	}
}

// WithCloudCapabilityPubKeyFile loads a PEM, base64, or hex encoded Ed25519
// public key from path. When path is non-empty and cannot be read or parsed,
// Guard fails closed.
func WithCloudCapabilityPubKeyFile(path string) Option {
	return func(g *Guard) {
		if g.cloudPubKeyErr != nil {
			return
		}
		path = strings.TrimSpace(path)
		if path == "" {
			return
		}
		raw, err := os.ReadFile(path)
		if err != nil {
			g.cloudPubKey = nil
			g.cloudPubKeyErr = fmt.Errorf("p2filter: read cloud capability pubkey file: %w", err)
			return
		}
		pub, err := ParseEd25519PublicKey(raw)
		if err != nil {
			g.cloudPubKey = nil
			g.cloudPubKeyErr = err
			return
		}
		g.cloudPubKey = pub
	}
}

// WithClusterID binds Cloud capability verification to a specific Vizier
// cluster_id when non-empty.
func WithClusterID(clusterID string) Option {
	return func(g *Guard) {
		g.clusterID = strings.TrimSpace(clusterID)
	}
}

// WithHTTPClient overrides the HTTP client used for remote scrubber calls.
func WithHTTPClient(hc *http.Client) Option {
	return func(g *Guard) {
		if hc != nil {
			g.httpClient = hc
			g.tlsConfigErr = nil
		}
	}
}

// WithClock overrides the clock used for JWT exp/nbf validation (useful in tests).
func WithClock(now func() time.Time) Option {
	return func(g *Guard) {
		if now != nil {
			g.now = now
		}
	}
}

// WithForceScrub sets the initial deploy-time force-scrub override state.
func WithForceScrub(on bool) Option {
	return func(g *Guard) {
		g.forceScrub.Store(on)
	}
}

// ParseEd25519PrivateKey parses an Ed25519 private key from PKCS#8 PEM, raw
// seed/key PEM, hex (32-byte seed or 64-byte private key), base64/base64url
// (PKCS#8 DER, 32-byte seed, or 64-byte private key), or raw bytes.
func ParseEd25519PrivateKey(raw []byte) (ed25519.PrivateKey, error) {
	if len(raw) == 0 {
		return nil, errors.New("p2filter: empty ed25519 private key")
	}
	trimmed := strings.TrimSpace(string(raw))
	if trimmed != "" {
		if strings.Contains(trimmed, "-----BEGIN") {
			block, _ := pem.Decode([]byte(trimmed))
			if block == nil {
				return nil, errors.New("p2filter: failed to decode PEM ed25519 private key")
			}
			return parseEd25519KeyBytes(block.Bytes)
		}

		if decodedHex, err := hex.DecodeString(trimmed); err == nil {
			if priv, keyErr := parseEd25519KeyBytes(decodedHex); keyErr == nil {
				return priv, nil
			}
		}

		for _, enc := range []*base64.Encoding{
			base64.StdEncoding,
			base64.RawStdEncoding,
			base64.URLEncoding,
			base64.RawURLEncoding,
		} {
			if decodedB64, err := enc.DecodeString(trimmed); err == nil {
				if priv, keyErr := parseEd25519KeyBytes(decodedB64); keyErr == nil {
					return priv, nil
				}
			}
		}
	}

	if priv, keyErr := parseEd25519KeyBytes(raw); keyErr == nil {
		return priv, nil
	}

	return nil, errors.New("p2filter: unsupported or malformed ed25519 private key encoding")
}

func parseEd25519KeyBytes(b []byte) (ed25519.PrivateKey, error) {
	if parsed, err := x509.ParsePKCS8PrivateKey(b); err == nil {
		priv, ok := parsed.(ed25519.PrivateKey)
		if !ok {
			return nil, fmt.Errorf("p2filter: PKCS#8 key is %T, want ed25519.PrivateKey", parsed)
		}
		return priv, nil
	}
	switch len(b) {
	case ed25519.SeedSize:
		return ed25519.NewKeyFromSeed(b), nil
	case ed25519.PrivateKeySize:
		derived := ed25519.NewKeyFromSeed(b[:ed25519.SeedSize])
		if !bytes.Equal(derived, b) {
			return nil, errors.New("p2filter: 64-byte ed25519 private key public component mismatch")
		}
		cp := make(ed25519.PrivateKey, ed25519.PrivateKeySize)
		copy(cp, b)
		return cp, nil
	default:
		return nil, fmt.Errorf("p2filter: unexpected ed25519 key byte length %d", len(b))
	}
}

// ParseEd25519PublicKey parses an Ed25519 public key from PKIX PEM, raw 32-byte
// PEM, hex (32-byte public key or PKIX DER), base64/base64url (PKIX DER or
// 32-byte public key), or raw bytes.
func ParseEd25519PublicKey(raw []byte) (ed25519.PublicKey, error) {
	if len(raw) == 0 {
		return nil, errors.New("p2filter: empty ed25519 public key")
	}
	trimmed := strings.TrimSpace(string(raw))
	if trimmed != "" {
		if strings.Contains(trimmed, "-----BEGIN") {
			block, _ := pem.Decode([]byte(trimmed))
			if block == nil {
				return nil, errors.New("p2filter: failed to decode PEM ed25519 public key")
			}
			return parseEd25519PublicKeyBytes(block.Bytes)
		}

		if decodedHex, err := hex.DecodeString(trimmed); err == nil {
			if pub, keyErr := parseEd25519PublicKeyBytes(decodedHex); keyErr == nil {
				return pub, nil
			}
		}

		for _, enc := range []*base64.Encoding{
			base64.StdEncoding,
			base64.RawStdEncoding,
			base64.URLEncoding,
			base64.RawURLEncoding,
		} {
			if decodedB64, err := enc.DecodeString(trimmed); err == nil {
				if pub, keyErr := parseEd25519PublicKeyBytes(decodedB64); keyErr == nil {
					return pub, nil
				}
			}
		}
	}

	if pub, keyErr := parseEd25519PublicKeyBytes(raw); keyErr == nil {
		return pub, nil
	}

	return nil, errors.New("p2filter: unsupported or malformed ed25519 public key encoding")
}

func parseEd25519PublicKeyBytes(b []byte) (ed25519.PublicKey, error) {
	if parsed, err := x509.ParsePKIXPublicKey(b); err == nil {
		pub, ok := parsed.(ed25519.PublicKey)
		if !ok {
			return nil, fmt.Errorf("p2filter: PKIX key is %T, want ed25519.PublicKey", parsed)
		}
		return pub, nil
	}
	if len(b) == ed25519.PublicKeySize {
		cp := make(ed25519.PublicKey, ed25519.PublicKeySize)
		copy(cp, b)
		return cp, nil
	}
	return nil, fmt.Errorf("p2filter: unexpected ed25519 public key byte length %d", len(b))
}

// SignCloudCapability signs CloudCapabilityClaims with Pixie Cloud's Ed25519
// private key as a compact "base64url(payload).base64url(sig)" assertion.
func SignCloudCapability(priv ed25519.PrivateKey, claims CloudCapabilityClaims) (string, error) {
	signingKey, err := parseEd25519KeyBytes(priv)
	if err != nil {
		return "", err
	}
	if strings.TrimSpace(claims.Sub) == "" {
		return "", errors.New("p2filter: empty cloud capability subject")
	}
	if strings.TrimSpace(claims.OrgID) == "" {
		return "", errors.New("p2filter: empty cloud capability org_id")
	}
	if claims.Exp <= 0 {
		return "", errors.New("p2filter: invalid cloud capability expiration")
	}
	payload, err := json.Marshal(claims)
	if err != nil {
		return "", fmt.Errorf("p2filter: marshal cloud capability claims: %w", err)
	}
	sig := ed25519.Sign(signingKey, payload)
	enc := base64.RawURLEncoding
	return enc.EncodeToString(payload) + "." + enc.EncodeToString(sig), nil
}

// VerifyCloudCapability verifies a compact Ed25519-signed Cloud capability
// assertion ("base64url(payload).base64url(sig)") against pub, checking non-empty
// sub/org_id, exp > now, and (when expectedClusterID is non-empty) cluster_id match.
func VerifyCloudCapability(assertion string, pub ed25519.PublicKey, expectedClusterID string, now time.Time) (*CloudCapabilityClaims, error) {
	if len(pub) != ed25519.PublicKeySize {
		return nil, fmt.Errorf("%w: invalid public key length", ErrInvalidCapabilityAssertion)
	}
	parts := strings.Split(strings.TrimSpace(assertion), ".")
	if len(parts) != 2 || parts[0] == "" || parts[1] == "" {
		return nil, fmt.Errorf("%w: malformed compact assertion", ErrInvalidCapabilityAssertion)
	}
	payload, err := decodeBase64URL(parts[0])
	if err != nil {
		return nil, fmt.Errorf("%w: decode payload: %v", ErrInvalidCapabilityAssertion, err)
	}
	sig, err := decodeBase64URL(parts[1])
	if err != nil || len(sig) != ed25519.SignatureSize {
		return nil, fmt.Errorf("%w: invalid signature encoding", ErrInvalidCapabilityAssertion)
	}
	if !ed25519.Verify(pub, payload, sig) {
		return nil, fmt.Errorf("%w: signature verification failed", ErrInvalidCapabilityAssertion)
	}
	var capClaims CloudCapabilityClaims
	if err := json.Unmarshal(payload, &capClaims); err != nil {
		return nil, fmt.Errorf("%w: decode JSON payload: %v", ErrInvalidCapabilityAssertion, err)
	}
	if strings.TrimSpace(capClaims.Sub) == "" {
		return nil, fmt.Errorf("%w: empty subject", ErrInvalidCapabilityAssertion)
	}
	if strings.TrimSpace(capClaims.OrgID) == "" {
		return nil, fmt.Errorf("%w: empty org_id", ErrInvalidCapabilityAssertion)
	}
	if capClaims.Exp <= now.Unix() {
		return nil, fmt.Errorf("%w: assertion expired", ErrInvalidCapabilityAssertion)
	}
	if wantCluster := strings.TrimSpace(expectedClusterID); wantCluster != "" && capClaims.ClusterID != wantCluster {
		return nil, fmt.Errorf("%w: cluster_id mismatch", ErrInvalidCapabilityAssertion)
	}
	return &capClaims, nil
}

func decodeBase64URL(s string) ([]byte, error) {
	if b, err := base64.RawURLEncoding.DecodeString(s); err == nil {
		return b, nil
	}
	return base64.URLEncoding.DecodeString(s)
}

// Guard enforces fail-closed JWT-capability-gated PII and secret redaction.
// There is intentionally no boolean bypass parameter or Skip method.
type Guard struct {
	signingKey      []byte
	jwkKey          jwk.Key
	audience        string
	allowedServices map[string]struct{}
	scrubberURL     string
	callerTokenFile string
	cloudPubKey     ed25519.PublicKey
	cloudPubKeyErr  error
	clusterID       string
	k8sVerifier     *k8sauth.Verifier
	tlsConfigErr    error
	httpClient      *http.Client
	now             func() time.Time
	forceScrub      atomic.Bool
}

// NewGuard constructs a Guard using the given HS256 signing key. If signingKey
// is empty, the Guard still operates and always requires scrubbing (fail-closed).
func NewGuard(signingKey []byte, opts ...Option) *Guard {
	g := &Guard{
		now: time.Now,
	}
	if len(signingKey) > 0 {
		g.signingKey = make([]byte, len(signingKey))
		copy(g.signingKey, signingKey)
		if key, err := jwk.New(g.signingKey); err == nil {
			g.jwkKey = key
		}
	}
	for _, opt := range opts {
		if opt != nil {
			opt(g)
		}
	}
	if g.httpClient == nil && g.tlsConfigErr == nil {
		hc, _ := NewHTTPClient("", false)
		g.httpClient = hc
	}
	return g
}

// HasRemoteScrubber reports whether a remote P2 scrubbing service URL is configured.
func (g *Guard) HasRemoteScrubber() bool {
	return g.scrubberURL != ""
}

// SetForceScrub toggles the deploy-time override (e.g. PL_P2_SCRUB_FORCE_ON)
// that forces scrubbing regardless of JWT claims.
func (g *Guard) SetForceScrub(on bool) {
	g.forceScrub.Store(on)
}

// ForceScrub reports whether the deploy-time force-scrub override is enabled.
func (g *Guard) ForceScrub() bool {
	return g.forceScrub.Load()
}

// Evaluate checks rawJWT against the read-path policy (allowing allowlisted
// service identities when ForceScrub is false) and returns the Decision without
// modifying any row batches.
func (g *Guard) Evaluate(rawJWT string) Decision {
	return g.evaluate(rawJWT, true)
}

// AuthorizeSensitiveMutation verifies rawJWT for high-privilege mutation
// operations (such as dynamic tracepoint installation). It fails closed unless
// ForceScrub is false and rawJWT cryptographically verifies as an unexpired
// user JWT with sensitive data access and org_p2_scrubbing_enabled == false.
func (g *Guard) AuthorizeSensitiveMutation(rawJWT string) (Decision, error) {
	d := g.evaluate(rawJWT, false)
	if d.Scrubbed {
		return d, fmt.Errorf("%w: %s", ErrSensitiveAccessDenied, d.Reason)
	}
	return d, nil
}

// AuthorizeTracepointDeployment verifies rawJWT for dynamic tracepoint
// deployment. It rejects immediately when ForceScrub is enabled, allows
// verified user JWTs with sensitive data access and org_p2_scrubbing_enabled
// == false, and allows verified service JWTs only when ServiceID is listed in
// allowedMutationServices.
func (g *Guard) AuthorizeTracepointDeployment(rawJWT string, allowedMutationServices ...string) (Decision, error) {
	d := g.evaluate(rawJWT, false)
	if !d.Scrubbed {
		return d, nil
	}
	if d.Reason == "force_scrub_enabled" || len(allowedMutationServices) == 0 {
		return d, fmt.Errorf("%w: %s", ErrSensitiveAccessDenied, d.Reason)
	}
	// Re-evaluate allowing service claims, then restrict to the explicit mutation allowlist.
	sd := g.evaluate(rawJWT, true)
	if !sd.Scrubbed && sd.ServiceID != "" {
		for _, allowed := range allowedMutationServices {
			if sd.ServiceID == strings.TrimSpace(allowed) {
				return sd, nil
			}
		}
		return Decision{Scrubbed: true, ServiceID: sd.ServiceID, Reason: "mutation_service_not_allowlisted"},
			fmt.Errorf("%w: mutation_service_not_allowlisted", ErrSensitiveAccessDenied)
	}
	return d, fmt.Errorf("%w: %s", ErrSensitiveAccessDenied, d.Reason)
}

// FilterVizierRowBatch delegates scrubbing of non-structural string columns of
// rb in place to the configured remote scrubber unless rawJWT cryptographically
// verifies for sensitive access (or an allowlisted service) and ForceScrub is
// false. On remote scrubber error, non-empty cells in non-structural string
// columns are replaced with "[REDACTED]" (fail-closed).
func (g *Guard) FilterVizierRowBatch(rawJWT string, tableName string, colNames []string, rb *vizierpb.RowBatchData) Decision {
	d := g.evaluate(rawJWT, true)
	if !d.Scrubbed || rb == nil || g.scrubberURL == "" {
		return d
	}

	stringCols := make(map[string][]string)
	for i, col := range rb.Cols {
		if col == nil {
			continue
		}
		if i < len(colNames) && isStructuralColumn(colNames[i]) {
			continue
		}
		sd := col.GetStringData()
		if sd == nil || len(sd.Data) == 0 {
			continue
		}
		vals := make([]string, len(sd.Data))
		for r, cell := range sd.Data {
			vals[r] = string(cell)
		}
		stringCols[strconv.Itoa(i)] = vals
	}
	if len(stringCols) == 0 {
		return d
	}

	resp, err := g.callRemoteScrubber(rawJWT, tableName, colNames, stringCols)
	if err != nil {
		d.Reason = "remote_scrubber_error_builtin_fallback"
		for key := range stringCols {
			i, convErr := strconv.Atoi(key)
			if convErr != nil {
				continue
			}
			sd := rb.Cols[i].GetStringData()
			for r, cell := range sd.Data {
				if len(cell) > 0 {
					redacted, n := builtinRedactString(string(cell))
					sd.Data[r] = []byte(redacted)
					d.RedactedSpans += n
				}
			}
		}
		return d
	}

	for key, vals := range stringCols {
		i, convErr := strconv.Atoi(key)
		if convErr != nil {
			continue
		}
		redactedVals := resp.StringCols[key]
		sd := rb.Cols[i].GetStringData()
		for r := range vals {
			sd.Data[r] = []byte(redactedVals[r])
		}
	}
	d.RedactedSpans = resp.RedactedSpans
	d.ByClass = resp.ByClass
	if resp.Reason != "" {
		d.Reason = resp.Reason
	}
	return d
}

// FilterRowBatch returns rb unscrubbed only if rawJWT cryptographically
// verifies for sensitive access (or an allowlisted service) and ForceScrub is
// false. Otherwise, when a remote scrubber URL is configured, it returns a
// scrubbed copy of rb leaving structural metadata columns intact. On remote
// scrubber error, non-empty cells in non-structural string columns are replaced
// with "[REDACTED]" (fail-closed).
func (g *Guard) FilterRowBatch(rawJWT string, tableName string, colNames []string, rb *schemapb.RowBatchData) (*schemapb.RowBatchData, Decision) {
	d := g.evaluate(rawJWT, true)
	if !d.Scrubbed || rb == nil || g.scrubberURL == "" {
		return rb, d
	}

	stringCols := make(map[string][]string)
	for i, col := range rb.Cols {
		if col == nil {
			continue
		}
		if i < len(colNames) && isStructuralColumn(colNames[i]) {
			continue
		}
		sc := col.GetStringData()
		if sc == nil || len(sc.Data) == 0 {
			continue
		}
		vals := make([]string, len(sc.Data))
		for r, cell := range sc.Data {
			vals[r] = string(cell)
		}
		stringCols[strconv.Itoa(i)] = vals
	}
	if len(stringCols) == 0 {
		return rb, d
	}

	resp, err := g.callRemoteScrubber(rawJWT, tableName, colNames, stringCols)
	out := &schemapb.RowBatchData{
		NumRows: rb.NumRows,
		Eow:     rb.Eow,
		Eos:     rb.Eos,
		Cols:    make([]*schemapb.Column, len(rb.Cols)),
	}
	for i, col := range rb.Cols {
		key := strconv.Itoa(i)
		origVals, scrubCol := stringCols[key]
		if !scrubCol {
			out.Cols[i] = col
			continue
		}
		newData := make([]schematypes.StringData, len(origVals))
		if err != nil {
			for r, cell := range origVals {
				if cell != "" {
					redacted, n := builtinRedactString(cell)
					newData[r] = schematypes.StringData(redacted)
					d.RedactedSpans += n
				}
			}
		} else {
			redactedVals := resp.StringCols[key]
			for r := range origVals {
				newData[r] = schematypes.StringData(redactedVals[r])
			}
		}
		out.Cols[i] = &schemapb.Column{
			ColData: &schemapb.Column_StringData{
				StringData: &schemapb.StringColumn{Data: newData},
			},
		}
	}

	if err != nil {
		d.Reason = "remote_scrubber_error_builtin_fallback"
	} else {
		d.RedactedSpans = resp.RedactedSpans
		d.ByClass = resp.ByClass
		if resp.Reason != "" {
			d.Reason = resp.Reason
		}
	}
	return out, d
}

// FilterRowMaps returns rows unscrubbed only if rawJWT cryptographically
// verifies for sensitive access (or an allowlisted service) and ForceScrub is
// false. Otherwise, when a remote scrubber URL is configured, it returns a
// scrubbed copy of rows leaving structural metadata columns intact.
func (g *Guard) FilterRowMaps(rawJWT string, tableName string, rows []map[string]any) ([]map[string]any, Decision) {
	d := g.evaluate(rawJWT, true)
	if !d.Scrubbed || len(rows) == 0 || g.scrubberURL == "" {
		return rows, d
	}

	colIndex := make(map[string]int)
	var colNames []string
	stringCols := make(map[string][]string)

	type cellRef struct {
		rowIdx int
		colKey string
		asByte bool
		pos    int
	}
	var refs []cellRef

	for r, row := range rows {
		for k, v := range row {
			if isStructuralColumn(k) {
				continue
			}
			var s string
			var asByte bool
			switch tv := v.(type) {
			case string:
				s = tv
			case []byte:
				s = string(tv)
				asByte = true
			default:
				continue
			}
			idx, ok := colIndex[k]
			if !ok {
				idx = len(colNames)
				colIndex[k] = idx
				colNames = append(colNames, k)
			}
			colKey := strconv.Itoa(idx)
			pos := len(stringCols[colKey])
			stringCols[colKey] = append(stringCols[colKey], s)
			refs = append(refs, cellRef{rowIdx: r, colKey: colKey, asByte: asByte, pos: pos})
		}
	}
	if len(stringCols) == 0 {
		return rows, d
	}

	resp, err := g.callRemoteScrubber(rawJWT, tableName, colNames, stringCols)
	out := make([]map[string]any, len(rows))
	for i, row := range rows {
		if row == nil {
			continue
		}
		cp := make(map[string]any, len(row))
		for k, v := range row {
			cp[k] = v
		}
		out[i] = cp
	}
	for _, ref := range refs {
		colName := colNames[mustAtoi(ref.colKey)]
		var val string
		if err != nil {
			orig := stringCols[ref.colKey][ref.pos]
			if orig != "" {
				var n uint64
				val, n = builtinRedactString(orig)
				d.RedactedSpans += n
			}
		} else {
			val = resp.StringCols[ref.colKey][ref.pos]
		}
		if ref.asByte {
			out[ref.rowIdx][colName] = []byte(val)
		} else {
			out[ref.rowIdx][colName] = val
		}
	}

	if err != nil {
		d.Reason = "remote_scrubber_error_builtin_fallback"
	} else {
		d.RedactedSpans = resp.RedactedSpans
		d.ByClass = resp.ByClass
		if resp.Reason != "" {
			d.Reason = resp.Reason
		}
	}
	return out, d
}

func (g *Guard) callRemoteScrubber(rawJWT string, tableName string, colNames []string, stringCols map[string][]string) (*scrubResponse, error) {
	if g.tlsConfigErr != nil {
		return nil, g.tlsConfigErr
	}
	body, err := json.Marshal(scrubRequest{
		TableName:  tableName,
		ColNames:   colNames,
		StringCols: stringCols,
	})
	if err != nil {
		return nil, fmt.Errorf("p2filter: marshal scrub request: %w", err)
	}

	req, err := http.NewRequest(http.MethodPost, g.scrubberURL, bytes.NewReader(body))
	if err != nil {
		return nil, fmt.Errorf("p2filter: build scrub request: %w", err)
	}
	req.Header.Set("Content-Type", "application/json")

	usedCallerToken := false
	if g.callerTokenFile != "" {
		tokenBytes, readErr := os.ReadFile(g.callerTokenFile)
		if readErr != nil && !os.IsNotExist(readErr) {
			return nil, fmt.Errorf("p2filter: read caller token file: %w", readErr)
		}
		if readErr == nil {
			if saTok := strings.TrimSpace(string(tokenBytes)); saTok != "" {
				req.Header.Set("Authorization", "Bearer "+saTok)
				usedCallerToken = true
			}
		}
	}

	if !usedCallerToken {
		if tok := strings.TrimSpace(rawJWT); tok != "" {
			req.Header.Set("Authorization", "Bearer "+tok)
		}
	}

	hc := g.httpClient
	if hc == nil {
		hc = &http.Client{Timeout: defaultScrubTimeout}
	}
	resp, err := hc.Do(req)
	if err != nil {
		return nil, fmt.Errorf("p2filter: remote scrubber request failed: %w", err)
	}
	defer resp.Body.Close()

	if resp.StatusCode != http.StatusOK {
		_, _ = io.Copy(io.Discard, io.LimitReader(resp.Body, 4096))
		return nil, fmt.Errorf("p2filter: remote scrubber returned HTTP %d", resp.StatusCode)
	}

	var parsed scrubResponse
	if err := json.NewDecoder(resp.Body).Decode(&parsed); err != nil {
		return nil, fmt.Errorf("p2filter: decode scrub response: %w", err)
	}

	for key, origVals := range stringCols {
		gotVals, ok := parsed.StringCols[key]
		if !ok || len(gotVals) != len(origVals) {
			return nil, fmt.Errorf("p2filter: remote scrubber response missing or mismatched column %s", key)
		}
	}
	return &parsed, nil
}

func mustAtoi(s string) int {
	n, _ := strconv.Atoi(s)
	return n
}

func (g *Guard) parseVerifiedToken(rawJWT string) (jwt.Token, time.Time, error) {
	now := g.now()
	if len(g.signingKey) == 0 || g.jwkKey == nil {
		return nil, now, errors.New("missing_signing_key")
	}
	rawJWT = strings.TrimSpace(rawJWT)
	if rawJWT == "" {
		return nil, now, errors.New("missing_token")
	}

	parseOpts := []jwt.ParseOption{
		jwt.WithVerify(jwa.HS256, g.jwkKey),
		jwt.WithValidate(true),
		jwt.WithAcceptableSkew(60 * time.Second),
		jwt.WithClock(jwt.ClockFunc(func() time.Time { return now })),
	}
	if g.audience != "" {
		parseOpts = append(parseOpts, jwt.WithAudience(g.audience))
	}

	tok, err := jwt.Parse([]byte(rawJWT), parseOpts...)
	if err != nil {
		return nil, now, errors.New("invalid_token")
	}

	// Explicitly require a non-zero exp claim in the future; jwx treats a
	// missing exp claim as valid under WithValidate(true).
	exp := tok.Expiration()
	if exp.IsZero() || !exp.After(now) {
		return nil, now, errors.New("missing_or_expired_exp")
	}
	return tok, now, nil
}

func (g *Guard) evaluate(rawJWT string, allowService bool) Decision {
	if g.forceScrub.Load() {
		return Decision{Scrubbed: true, Reason: "force_scrub_enabled"}
	}
	if g.cloudPubKeyErr != nil {
		return Decision{Scrubbed: true, Reason: "invalid_cloud_capability_pubkey"}
	}
	tok, now, err := g.parseVerifiedToken(rawJWT)
	if err != nil {
		if allowService && g.k8sVerifier != nil {
			sub, _, k8sErr := g.k8sVerifier.Verify(rawJWT)
			if k8sErr == nil {
				return Decision{
					Scrubbed:               false,
					AuditedSensitiveAccess: true,
					ServiceID:              sub,
					Reason:                 "authorized_k8s_service",
				}
			}
			if errors.Is(k8sErr, k8sauth.ErrJWKSUnavailable) {
				return Decision{Scrubbed: true, Reason: "jwks_unavailable"}
			}
		}
		return Decision{Scrubbed: true, Reason: err.Error()}
	}

	claims := tok.PrivateClaims()
	userID := claimString(claims, "UserID", "userID", "user_id")
	orgID := claimString(claims, "OrgID", "orgID", "org_id")
	email := claimString(claims, "Email", "email")
	serviceID := claimString(claims, "ServiceID", "serviceID", "service_id")
	rawCloudCap := claimString(claims, CloudCapabilityClaimKey)

	// When a Cloud Ed25519 public key is configured, user tokens MUST carry a
	// valid Ed25519-signed px_cloud_cap assertion from Pixie Cloud; HS256
	// UserClaims alone cannot grant sensitive access or disable org scrubbing.
	if len(g.cloudPubKey) == ed25519.PublicKeySize && (userID != "" || rawCloudCap != "") {
		d := Decision{
			Scrubbed: true,
			UserID:   userID,
			OrgID:    orgID,
			Email:    email,
		}
		if rawCloudCap == "" {
			d.Reason = "missing_cloud_capability"
			return d
		}
		capClaims, capErr := VerifyCloudCapability(rawCloudCap, g.cloudPubKey, g.clusterID, now)
		if capErr != nil {
			d.Reason = "invalid_cloud_capability"
			return d
		}
		if (userID != "" && userID != capClaims.Sub) || (orgID != "" && orgID != capClaims.OrgID) {
			d.Reason = "cloud_capability_principal_mismatch"
			return d
		}
		d.UserID = capClaims.Sub
		d.OrgID = capClaims.OrgID
		if !isSensitiveRoleString(capClaims.Role) {
			d.Reason = "insufficient_data_access_role"
			return d
		}
		if capClaims.OrgScrub {
			d.Reason = "org_p2_scrubbing_enabled"
			return d
		}
		d.Scrubbed = false
		d.AuditedSensitiveAccess = true
		d.Reason = "authorized_sensitive_user"
		return d
	}

	// Fallback user JWT path when no Cloud capability public key is configured:
	// requires explicit sensitive data access role AND org_p2_scrubbing_enabled == false.
	if userID != "" {
		d := Decision{
			Scrubbed: true,
			UserID:   userID,
			OrgID:    orgID,
			Email:    email,
		}
		if !isSensitiveRole(claims) {
			d.Reason = "insufficient_data_access_role"
			return d
		}
		if isOrgScrubbingEnabled(claims) {
			d.Reason = "org_p2_scrubbing_enabled"
			return d
		}
		d.Scrubbed = false
		d.AuditedSensitiveAccess = true
		d.Reason = "authorized_sensitive_user"
		return d
	}

	// Internal service JWT path: allowed only for explicitly allowlisted
	// service IDs on read operations.
	if allowService && serviceID != "" {
		if _, ok := g.allowedServices[serviceID]; ok {
			return Decision{
				Scrubbed:               false,
				AuditedSensitiveAccess: true,
				ServiceID:              serviceID,
				Reason:                 "authorized_service",
			}
		}
		return Decision{Scrubbed: true, ServiceID: serviceID, Reason: "service_not_allowlisted"}
	}

	return Decision{Scrubbed: true, Reason: "unauthorized_claims"}
}

func isStructuralColumn(name string) bool {
	if name == "" {
		return false
	}
	_, ok := structuralColumns[strings.ToLower(strings.TrimSpace(name))]
	return ok
}

func claimString(claims map[string]interface{}, keys ...string) string {
	for _, k := range keys {
		if v, ok := claims[k]; ok {
			if s, ok := v.(string); ok {
				return s
			}
		}
	}
	return ""
}

func isSensitiveRoleString(s string) bool {
	switch strings.ToLower(strings.TrimSpace(s)) {
	case "data_access_sensitive", "sensitive_data_access", "1":
		return true
	default:
		return false
	}
}

func isSensitiveRole(claims map[string]interface{}) bool {
	for _, k := range []string{"data_access_role", "DataAccessRole", "dataAccessRole"} {
		v, ok := claims[k]
		if !ok {
			continue
		}
		switch tv := v.(type) {
		case string:
			if isSensitiveRoleString(tv) {
				return true
			}
		case float64:
			if tv == 1 {
				return true
			}
		case int:
			if tv == 1 {
				return true
			}
		case int32:
			if tv == 1 {
				return true
			}
		case int64:
			if tv == 1 {
				return true
			}
		}
	}
	return false
}

func isOrgScrubbingEnabled(claims map[string]interface{}) bool {
	for _, k := range []string{"org_p2_scrubbing_enabled", "OrgP2ScrubbingEnabled", "orgP2ScrubbingEnabled"} {
		v, ok := claims[k]
		if !ok {
			continue
		}
		if b, ok := v.(bool); ok {
			return b
		}
		// Non-boolean value present for this key: fail closed.
		return true
	}
	// Absent claim fails closed (treated as scrubbing enabled).
	return true
}
