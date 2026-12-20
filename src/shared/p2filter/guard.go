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
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net/http"
	"strconv"
	"strings"
	"sync/atomic"
	"time"

	"github.com/lestrrat-go/jwx/jwa"
	"github.com/lestrrat-go/jwx/jwk"
	"github.com/lestrrat-go/jwx/jwt"

	"px.dev/pixie/src/api/proto/vizierpb"
	"px.dev/pixie/src/table_store/schemapb"
	schematypes "px.dev/pixie/src/table_store/schemapb/types"
)

const (
	defaultScrubTimeout = 2 * time.Second
	failClosedMask      = "[REDACTED]"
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

// WithScrubberURL configures the optional cluster-internal HTTP endpoint for
// extended P2 payload scrubbing; falls back to built-in P2 redaction when unset.
func WithScrubberURL(endpoint string) Option {
	return func(g *Guard) {
		g.scrubberURL = strings.TrimSpace(endpoint)
	}
}

// WithHTTPClient overrides the HTTP client used for remote scrubber calls.
func WithHTTPClient(hc *http.Client) Option {
	return func(g *Guard) {
		if hc != nil {
			g.httpClient = hc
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
	scrubberURL     string
	httpClient      *http.Client
	now             func() time.Time
	forceScrub      atomic.Bool
}

// NewGuard constructs a Guard using the given HS256 signing key. If signingKey
// is empty, the Guard still operates and always requires scrubbing (fail-closed).
func NewGuard(signingKey []byte, opts ...Option) *Guard {
	g := &Guard{
		httpClient: &http.Client{Timeout: defaultScrubTimeout},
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
		d.Reason = "remote_scrubber_error_fail_closed"
		for key := range stringCols {
			i, convErr := strconv.Atoi(key)
			if convErr != nil {
				continue
			}
			sd := rb.Cols[i].GetStringData()
			for r, cell := range sd.Data {
				if len(cell) > 0 {
					sd.Data[r] = []byte(failClosedMask)
					d.RedactedSpans++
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
					newData[r] = schematypes.StringData(failClosedMask)
					d.RedactedSpans++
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
		d.Reason = "remote_scrubber_error_fail_closed"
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
				val = failClosedMask
				d.RedactedSpans++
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
		d.Reason = "remote_scrubber_error_fail_closed"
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
	if tok := strings.TrimSpace(rawJWT); tok != "" {
		req.Header.Set("Authorization", "Bearer "+tok)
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
