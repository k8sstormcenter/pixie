// Copyright 2018- The Pixie Authors.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//
// SPDX-License-Identifier: Apache-2.0

// Package pixieapi adapts pxapi to a flat-row Pixie interface for the
// controller. Use when the operator (not the cloud's retention plugin)
// is the writer of pixie observation rows — necessary on deployments
// where the cloud can't reach an internal ClickHouse endpoint.
package pixieapi

import (
	"context"
	"errors"
	"fmt"
	"os"
	"sync"
	"time"

	"google.golang.org/grpc/codes"
	"google.golang.org/grpc/status"

	"px.dev/pixie/src/api/go/pxapi"
	"px.dev/pixie/src/api/go/pxapi/errdefs"
	"px.dev/pixie/src/api/go/pxapi/types"
	jwtutils "px.dev/pixie/src/shared/services/utils"
)

const (
	// directClientRefreshTTL rotates direct-mode pxapi.Clients 2 minutes
	// before GenerateJWTForService's 10-minute JWT expiration window.
	directClientRefreshTTL = 8 * time.Minute
)

var (
	errAdapterClosed  = errors.New("pixieapi: adapter is closed")
	errNilCloudClient = errors.New("pixieapi: nil cloud pxapi client")
)

// Row is a flat per-pixie-row map[col]any. Compatible with sink's
// per-row JSONEachRow encoder.
type Row map[string]any

// clientLease refcounts a cached direct-mode pxapi.Client + VizierClient pair
// so retired gRPC connections are closed immediately once all in-flight RPCs
// using that client have completed.
type clientLease struct {
	client    *pxapi.Client
	vz        *pxapi.VizierClient
	refreshAt time.Time

	mu     sync.Mutex
	refs   int
	closed bool
}

func (l *clientLease) retain() {
	l.mu.Lock()
	l.refs++
	l.mu.Unlock()
}

func (l *clientLease) release() error {
	if l == nil {
		return nil
	}
	l.mu.Lock()
	l.refs--
	shouldClose := l.refs <= 0 && !l.closed
	if shouldClose {
		l.closed = true
	}
	l.mu.Unlock()
	if shouldClose && l.client != nil {
		return l.client.Close()
	}
	return nil
}

// Adapter executes PxL via pxapi and returns flat rows.
type Adapter struct {
	client    *pxapi.Client
	clusterID string
	// directOpts, when non-nil, makes Query reuse a mutex-guarded cached
	// pxapi.Client + pxapi.VizierClient authenticated with a service JWT.
	// Used for direct-mode (in-cluster vizier-pem or vizier-query-broker),
	// refreshing before JWT expiry or on Unauthenticated errors and closing
	// retired gRPC connections cleanly.
	directOpts *DirectOptions

	mu       sync.Mutex
	closed   bool
	cloudVz  *pxapi.VizierClient
	lease    *clientLease
	nowFn    func() time.Time
	dialFunc func(ctx context.Context, jwt string) (*pxapi.Client, error)
}

// DirectOptions configures direct-mode connection to vizier in-cluster.
// Use when the cloud's passthrough proxy can't authorize the operator's
// API key (e.g. self-hosted clouds where API keys are scoped per-cluster
// and a freshly-deployed cluster isn't yet linked to the key's owner).
type DirectOptions struct {
	// VizierAddr is the in-cluster gRPC endpoint, typically
	// "vizier-query-broker-svc.pl.svc.cluster.local:50300".
	VizierAddr string
	// SigningKey is the cluster's JWT signing key, mounted from
	// pl-cluster-secrets/jwt-signing-key.
	SigningKey string
	// ServiceID is the issuer-side service identifier (claim "sub").
	// Defaults to "adaptive_export" if empty.
	ServiceID string
}

// New constructs an Adapter wired to the cluster's vizier via cloud passthrough.
func New(client *pxapi.Client, clusterID string) *Adapter {
	return &Adapter{client: client, clusterID: clusterID}
}

// NewDirect constructs an Adapter that bypasses the pixie cloud and
// connects directly to the in-cluster vizier-pem or vizier-query-broker,
// caching and reusing a single gRPC client across Query calls until JWT
// refresh or Close.
//
// TLS: direct dial uses pxapi.WithDirectTLSSkipVerify() (added in
// PR #49 b523ce362 for the same node-IP-dial scenario PEM
// direct-query needs). That option skips InsecureSkipVerify gating on
// PX_DISABLE_TLS and on addr containing "cluster.local" — the AE
// operator always targets cluster-internal vizier with a self-signed
// CA we don't have a clean way to mount, so the always-skip semantics
// match the deployment shape and remove the brittle env coupling.
// CodeRabbit r3379377607.
func NewDirect(clusterID string, opts DirectOptions) (*Adapter, error) {
	if opts.ServiceID == "" {
		opts.ServiceID = "adaptive_export"
	}
	return &Adapter{clusterID: clusterID, directOpts: &opts}, nil
}

// NewDirectFromEnv builds a direct-mode Adapter from the runtime env.
// Reads ADAPTIVE_VIZIER_DIRECT_ADDR for the broker addr and
// PL_JWT_SIGNING_KEY for the signing key (matching kelvin/metadata
// pod env conventions). Returns an error if either is missing.
func NewDirectFromEnv(clusterID string) (*Adapter, error) {
	addr := os.Getenv("ADAPTIVE_VIZIER_DIRECT_ADDR")
	if addr == "" {
		return nil, errors.New("pixieapi: ADAPTIVE_VIZIER_DIRECT_ADDR not set")
	}
	sk := os.Getenv("PL_JWT_SIGNING_KEY")
	if sk == "" {
		return nil, errors.New("pixieapi: PL_JWT_SIGNING_KEY not set (mount pl-cluster-secrets/jwt-signing-key)")
	}
	return NewDirect(clusterID, DirectOptions{VizierAddr: addr, SigningKey: sk})
}

func (a *Adapter) now() time.Time {
	if a.nowFn != nil {
		return a.nowFn()
	}
	return time.Now()
}

func (a *Adapter) dialDirect(ctx context.Context, jwt string) (*pxapi.Client, error) {
	if a.dialFunc != nil {
		return a.dialFunc(ctx, jwt)
	}
	return pxapi.NewClient(ctx,
		pxapi.WithCloudAddr(a.directOpts.VizierAddr),
		pxapi.WithDirectTLSSkipVerify(),
		pxapi.WithBearerAuth(jwt),
	)
}

func (a *Adapter) acquireDirectLease(ctx context.Context) (*clientLease, error) {
	a.mu.Lock()
	if a.closed {
		a.mu.Unlock()
		return nil, errAdapterClosed
	}
	now := a.now()
	if a.lease != nil && now.Before(a.lease.refreshAt) {
		l := a.lease
		l.retain()
		a.mu.Unlock()
		return l, nil
	}

	jwt, err := jwtutils.SignJWTClaims(
		jwtutils.GenerateJWTForService(a.directOpts.ServiceID, "vizier"),
		a.directOpts.SigningKey,
	)
	if err != nil {
		a.mu.Unlock()
		return nil, fmt.Errorf("pixieapi: sign JWT: %w", err)
	}
	c, err := a.dialDirect(ctx, jwt)
	if err != nil {
		a.mu.Unlock()
		return nil, fmt.Errorf("pixieapi: direct dial: %w", err)
	}
	vz, err := c.NewVizierClient(ctx, a.clusterID)
	if err != nil {
		_ = c.Close()
		a.mu.Unlock()
		return nil, fmt.Errorf("pixieapi: vizier dial: %w", err)
	}

	retired := a.lease
	next := &clientLease{
		client:    c,
		vz:        vz,
		refreshAt: a.now().Add(directClientRefreshTTL),
		refs:      2, // 1 for cache ownership + 1 for active caller
	}
	a.lease = next
	a.mu.Unlock()

	if retired != nil {
		_ = retired.release()
	}
	return next, nil
}

func (a *Adapter) retireDirectLease(target *clientLease) {
	if target == nil {
		return
	}
	var retired *clientLease
	a.mu.Lock()
	if a.lease == target {
		retired = a.lease
		a.lease = nil
	}
	a.mu.Unlock()
	if retired != nil {
		_ = retired.release()
	}
}

func (a *Adapter) acquireCloudVizier(ctx context.Context) (*pxapi.VizierClient, error) {
	a.mu.Lock()
	defer a.mu.Unlock()
	if a.closed {
		return nil, errAdapterClosed
	}
	if a.client == nil {
		return nil, errNilCloudClient
	}
	if a.cloudVz != nil {
		return a.cloudVz, nil
	}
	vz, err := a.client.NewVizierClient(ctx, a.clusterID)
	if err != nil {
		return nil, fmt.Errorf("pixieapi: vizier dial: %w", err)
	}
	a.cloudVz = vz
	return vz, nil
}

// Close releases any cached gRPC client connections owned by the Adapter.
func (a *Adapter) Close() error {
	if a == nil {
		return nil
	}
	a.mu.Lock()
	if a.closed {
		a.mu.Unlock()
		return nil
	}
	a.closed = true
	retired := a.lease
	a.lease = nil
	cloudClient := a.client
	a.client = nil
	a.cloudVz = nil
	a.mu.Unlock()

	var firstErr error
	if retired != nil {
		if err := retired.release(); err != nil && firstErr == nil {
			firstErr = err
		}
	}
	if cloudClient != nil {
		if err := cloudClient.Close(); err != nil && firstErr == nil {
			firstErr = err
		}
	}
	return firstErr
}

func isUnauthenticatedError(err error) bool {
	for cur := err; cur != nil; cur = errors.Unwrap(cur) {
		if s, ok := status.FromError(cur); ok && s.Code() == codes.Unauthenticated {
			return true
		}
	}
	return false
}

func executeVizierQuery(ctx context.Context, vz *pxapi.VizierClient, pxl string) ([]Row, error) {
	mux := newCollector()
	rs, err := vz.ExecuteScript(ctx, pxl, mux)
	if err != nil {
		return nil, fmt.Errorf("pixieapi: ExecuteScript: %w", err)
	}
	defer rs.Close()
	if err := rs.Stream(); err != nil {
		if errdefs.IsCompilationError(err) {
			return nil, fmt.Errorf("pixieapi: PxL compilation: %w", err)
		}
		return nil, fmt.Errorf("pixieapi: stream: %w", err)
	}
	return mux.rows(), nil
}

// Query executes pxl on the configured cluster and aggregates every
// emitted record from every table into one []Row.
func (a *Adapter) Query(ctx context.Context, pxl string) ([]Row, error) {
	if a.directOpts == nil {
		vz, err := a.acquireCloudVizier(ctx)
		if err != nil {
			return nil, err
		}
		return executeVizierQuery(ctx, vz, pxl)
	}

	for attempt := 0; attempt < 2; attempt++ {
		lease, err := a.acquireDirectLease(ctx)
		if err != nil {
			return nil, err
		}
		rows, err := executeVizierQuery(ctx, lease.vz, pxl)
		_ = lease.release()
		if err == nil {
			return rows, nil
		}
		if attempt == 0 && ctx.Err() == nil && isUnauthenticatedError(err) {
			a.retireDirectLease(lease)
			continue
		}
		return nil, err
	}
	return nil, errors.New("pixieapi: direct query retry exhausted")
}

type collector struct {
	mu  sync.Mutex
	all []Row
}

func newCollector() *collector { return &collector{} }

func (c *collector) AcceptTable(_ context.Context, _ types.TableMetadata) (pxapi.TableRecordHandler, error) {
	return &tableHandler{out: c}, nil
}

func (c *collector) rows() []Row {
	c.mu.Lock()
	defer c.mu.Unlock()
	return append([]Row(nil), c.all...)
}

type tableHandler struct {
	out  *collector
	meta types.TableMetadata
}

func (h *tableHandler) HandleInit(_ context.Context, md types.TableMetadata) error {
	h.meta = md
	return nil
}

func (h *tableHandler) HandleRecord(_ context.Context, rec *types.Record) error {
	row := make(Row, len(h.meta.ColInfo))
	for _, col := range h.meta.ColInfo {
		datum := rec.GetDatum(col.Name)
		if datum == nil {
			continue
		}
		row[col.Name] = datumValue(datum)
	}
	h.out.mu.Lock()
	h.out.all = append(h.out.all, row)
	h.out.mu.Unlock()
	return nil
}

func (h *tableHandler) HandleDone(_ context.Context) error { return nil }

func datumValue(d types.Datum) any {
	switch v := d.(type) {
	case *types.BooleanValue:
		return v.Value()
	case *types.Int64Value:
		return v.Value()
	case *types.Float64Value:
		return v.Value()
	case *types.StringValue:
		return v.Value()
	case *types.Time64NSValue:
		return v.Value()
	case *types.UInt128Value:
		return v.Value()
	default:
		return d.String()
	}
}
