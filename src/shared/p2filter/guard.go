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

// Package p2filter provides a pure-Go, fail-closed PII and secret redaction
// gate whose only bypass mechanism is a cryptographically verified JWT carrying
// the required data-access role or an explicitly allowlisted service identity.
package p2filter

import (
	"errors"
	"fmt"
	"strings"
	"sync/atomic"
	"time"

	"github.com/lestrrat-go/jwx/jwa"
	"github.com/lestrrat-go/jwx/jwk"
	"github.com/lestrrat-go/jwx/jwt"

	"px.dev/pixie/src/shared/p2filter/piiclass"
	"px.dev/pixie/src/table_store/schemapb"
	schematypes "px.dev/pixie/src/table_store/schemapb/types"
)

// ErrSensitiveAccessDenied is returned by AuthorizeSensitiveMutation when the
// caller fails to present a valid, unexpired, cryptographically verified JWT
// granting sensitive data access with P2 scrubbing disabled.
var ErrSensitiveAccessDenied = errors.New("p2filter: sensitive data access denied")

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

// Option configures a Guard.
type Option func(*Guard)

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

// WithAudience enforces an expected JWT audience ("aud") claim when non-empty.
func WithAudience(audience string) Option {
	return func(g *Guard) {
		g.audience = audience
	}
}

// WithClassifier overrides the default compiled-in piiclass classifier.
func WithClassifier(c *piiclass.Classifier) Option {
	return func(g *Guard) {
		if c != nil {
			g.classifier = c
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

// Guard enforces fail-closed JWT-capability-gated PII and secret redaction.
// There is intentionally no boolean bypass parameter or Skip method.
type Guard struct {
	signingKey      []byte
	jwkKey          jwk.Key
	audience        string
	allowedServices map[string]struct{}
	classifier      *piiclass.Classifier
	now             func() time.Time
	forceScrub      atomic.Bool
}

// NewGuard constructs a Guard using the given HS256 signing key. If signingKey
// is empty, the Guard still operates and always scrubs (fail-closed).
func NewGuard(signingKey []byte, opts ...Option) *Guard {
	g := &Guard{
		classifier: piiclass.NewDefault(),
		now:        time.Now,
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
	return g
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

// FilterRowBatch returns rb unscrubbed only if rawJWT cryptographically
// verifies for sensitive access (or an allowlisted service) and ForceScrub is
// false. Otherwise it returns a scrubbed copy of rb leaving structural metadata
// columns intact.
func (g *Guard) FilterRowBatch(rawJWT string, tableName string, colNames []string, rb *schemapb.RowBatchData) (*schemapb.RowBatchData, Decision) {
	_ = tableName
	d := g.evaluate(rawJWT, true)
	if !d.Scrubbed || rb == nil {
		return rb, d
	}

	out := &schemapb.RowBatchData{
		NumRows: rb.NumRows,
		Eow:     rb.Eow,
		Eos:     rb.Eos,
		Cols:    make([]*schemapb.Column, len(rb.Cols)),
	}

	for i, col := range rb.Cols {
		if col == nil {
			continue
		}
		sc := col.GetStringData()
		if sc == nil {
			out.Cols[i] = col
			continue
		}
		var colName string
		if i < len(colNames) {
			colName = colNames[i]
		}
		if isStructuralColumn(colName) {
			out.Cols[i] = col
			continue
		}
		newData := make([]schematypes.StringData, len(sc.Data))
		for r, cell := range sc.Data {
			redacted, spans := g.redactBytes([]byte(cell), &d)
			if spans > 0 {
				newData[r] = schematypes.StringData(redacted)
			} else {
				newData[r] = cell
			}
		}
		out.Cols[i] = &schemapb.Column{
			ColData: &schemapb.Column_StringData{
				StringData: &schemapb.StringColumn{Data: newData},
			},
		}
	}

	return out, d
}

// FilterRowMaps returns rows unscrubbed only if rawJWT cryptographically
// verifies for sensitive access (or an allowlisted service) and ForceScrub is
// false. Otherwise it returns a scrubbed copy of rows leaving structural
// metadata columns intact.
func (g *Guard) FilterRowMaps(rawJWT string, tableName string, rows []map[string]any) ([]map[string]any, Decision) {
	_ = tableName
	d := g.evaluate(rawJWT, true)
	if !d.Scrubbed || len(rows) == 0 {
		return rows, d
	}

	out := make([]map[string]any, len(rows))
	for i, row := range rows {
		if row == nil {
			continue
		}
		cp := make(map[string]any, len(row))
		for k, v := range row {
			if isStructuralColumn(k) {
				cp[k] = v
				continue
			}
			switch tv := v.(type) {
			case string:
				redacted, spans := g.redactBytes([]byte(tv), &d)
				if spans > 0 {
					cp[k] = string(redacted)
				} else {
					cp[k] = tv
				}
			case []byte:
				redacted, spans := g.redactBytes(tv, &d)
				if spans > 0 {
					cp[k] = redacted
				} else {
					cp[k] = tv
				}
			default:
				cp[k] = v
			}
		}
		out[i] = cp
	}

	return out, d
}

func (g *Guard) redactBytes(b []byte, d *Decision) ([]byte, uint64) {
	if len(b) == 0 {
		return b, 0
	}
	redacted, spans := g.classifier.RedactWithSpans(b)
	if len(spans) == 0 {
		return b, 0
	}
	if d.ByClass == nil {
		d.ByClass = make(map[string]uint64)
	}
	for _, sp := range spans {
		d.ByClass[sp.Class]++
	}
	d.RedactedSpans += uint64(len(spans))
	return redacted, uint64(len(spans))
}

func (g *Guard) evaluate(rawJWT string, allowService bool) Decision {
	if g.forceScrub.Load() {
		return Decision{Scrubbed: true, Reason: "force_scrub_enabled"}
	}
	if len(g.signingKey) == 0 || g.jwkKey == nil {
		return Decision{Scrubbed: true, Reason: "missing_signing_key"}
	}
	rawJWT = strings.TrimSpace(rawJWT)
	if rawJWT == "" {
		return Decision{Scrubbed: true, Reason: "missing_token"}
	}

	now := g.now()
	parseOpts := []jwt.ParseOption{
		jwt.WithVerify(jwa.HS256, g.jwkKey),
		jwt.WithValidate(true),
		jwt.WithClock(jwt.ClockFunc(func() time.Time { return now })),
	}
	if g.audience != "" {
		parseOpts = append(parseOpts, jwt.WithAudience(g.audience))
	}

	tok, err := jwt.Parse([]byte(rawJWT), parseOpts...)
	if err != nil {
		return Decision{Scrubbed: true, Reason: "invalid_token"}
	}

	// Explicitly require a non-zero exp claim in the future; jwx treats a
	// missing exp claim as valid under WithValidate(true).
	exp := tok.Expiration()
	if exp.IsZero() || !exp.After(now) {
		return Decision{Scrubbed: true, Reason: "missing_or_expired_exp"}
	}

	claims := tok.PrivateClaims()
	userID := claimString(claims, "UserID", "userID", "user_id")
	orgID := claimString(claims, "OrgID", "orgID", "org_id")
	email := claimString(claims, "Email", "email")
	serviceID := claimString(claims, "ServiceID", "serviceID", "service_id")

	// User JWT path: requires explicit sensitive data access role AND
	// org_p2_scrubbing_enabled == false.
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

func isSensitiveRole(claims map[string]interface{}) bool {
	for _, k := range []string{"data_access_role", "DataAccessRole", "dataAccessRole"} {
		v, ok := claims[k]
		if !ok {
			continue
		}
		switch tv := v.(type) {
		case string:
			switch strings.ToLower(strings.TrimSpace(tv)) {
			case "data_access_sensitive", "sensitive_data_access", "1":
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
