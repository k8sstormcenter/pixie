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

package pixieapi

import (
	"context"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/tls"
	"crypto/x509"
	"crypto/x509/pkix"
	"errors"
	"math/big"
	"net"
	"os"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"google.golang.org/grpc"
	"google.golang.org/grpc/codes"
	"google.golang.org/grpc/credentials"
	"google.golang.org/grpc/metadata"
	"google.golang.org/grpc/status"

	"px.dev/pixie/src/api/go/pxapi"
	"px.dev/pixie/src/api/proto/vizierpb"
)

// The direct-mode constructors are the #36 broker-direct entry points (AE bypasses
// the cloud passthrough -> immune to the "cluster is not in a healthy state" gate).
// These guards are what stop a misconfigured operator from crashing at first Query
// (pxapi log.Fatal's on cluster.local without PX_DISABLE_TLS), so they must hold.

func clearDirectEnv(t *testing.T) {
	t.Helper()
	for _, k := range []string{"ADAPTIVE_VIZIER_DIRECT_ADDR", "PL_JWT_SIGNING_KEY", "PX_DISABLE_TLS"} {
		t.Setenv(k, "") // t.Setenv records + restores; "" then Unsetenv for a clean slate
		os.Unsetenv(k)
	}
}

func TestNewDirectFromEnv_MissingAddr(t *testing.T) {
	clearDirectEnv(t)
	if _, err := NewDirectFromEnv("cid"); err == nil {
		t.Fatal("expected error when ADAPTIVE_VIZIER_DIRECT_ADDR is unset")
	}
}

func TestNewDirectFromEnv_MissingSigningKey(t *testing.T) {
	clearDirectEnv(t)
	t.Setenv("ADAPTIVE_VIZIER_DIRECT_ADDR", "vizier-query-broker-svc.pl.svc.cluster.local:50300")
	if _, err := NewDirectFromEnv("cid"); err == nil {
		t.Fatal("expected error when PL_JWT_SIGNING_KEY is unset")
	}
}

// TestNewDirect_NoEnvGate — direct dial now uses pxapi.WithDirectTLSSkipVerify
// (PR #49 b523ce362), which doesn't read PX_DISABLE_TLS at all. NewDirect
// must therefore accept any addr regardless of env.
func TestNewDirect_NoEnvGate(t *testing.T) {
	clearDirectEnv(t)
	for _, addr := range []string{
		"vizier-query-broker-svc.pl.svc.cluster.local:50300",
		"vizier.example:50300",
		"10.42.0.5:50300",
	} {
		a, err := NewDirect("cid", DirectOptions{VizierAddr: addr, SigningKey: "k"})
		if err != nil {
			t.Fatalf("NewDirect(%q): %v", addr, err)
		}
		if a.directOpts == nil {
			t.Fatalf("direct-mode Adapter must carry directOpts (so Query takes the broker path)")
		}
		if a.client != nil {
			t.Error("direct-mode Adapter must NOT hold a cloud client")
		}
		if a.directOpts.ServiceID != "adaptive_export" {
			t.Errorf("ServiceID should default to adaptive_export, got %q", a.directOpts.ServiceID)
		}
	}
}

func TestNewDirectFromEnv_Success(t *testing.T) {
	clearDirectEnv(t)
	t.Setenv("ADAPTIVE_VIZIER_DIRECT_ADDR", "vizier-query-broker-svc.pl.svc.cluster.local:50300")
	t.Setenv("PL_JWT_SIGNING_KEY", "signing-key")
	t.Setenv("PX_DISABLE_TLS", "1")
	a, err := NewDirectFromEnv("cluster-123")
	if err != nil {
		t.Fatalf("unexpected error: %v", err)
	}
	if a.directOpts == nil || a.clusterID != "cluster-123" {
		t.Fatalf("expected direct Adapter for cluster-123, got %+v", a)
	}
	if a.directOpts.VizierAddr == "" || a.directOpts.SigningKey != "signing-key" {
		t.Errorf("directOpts not populated from env: %+v", a.directOpts)
	}
}

// New (cloud) path stays cloud — sanity that the two constructors don't cross-wire.
func TestNewCloudHasNoDirectOpts(t *testing.T) {
	a := New(nil, "cid")
	if a.directOpts != nil {
		t.Error("cloud Adapter must not have directOpts")
	}
}

type trackedConn struct {
	net.Conn
	closeOnce sync.Once
	onClose   func()
}

func (c *trackedConn) Close() error {
	c.closeOnce.Do(c.onClose)
	return c.Conn.Close()
}

type trackedListener struct {
	net.Listener
	accepted atomic.Int64
	open     atomic.Int64
}

func (l *trackedListener) Accept() (net.Conn, error) {
	conn, err := l.Listener.Accept()
	if err != nil {
		return nil, err
	}
	l.accepted.Add(1)
	l.open.Add(1)
	return &trackedConn{
		Conn: conn,
		onClose: func() {
			l.open.Add(-1)
		},
	}, nil
}

type fakeVizierServer struct {
	vizierpb.UnimplementedVizierServiceServer

	mu              sync.Mutex
	seenAuthHeaders []string
	failNextAuth    bool
}

func (s *fakeVizierServer) ExecuteScript(req *vizierpb.ExecuteScriptRequest, srv vizierpb.VizierService_ExecuteScriptServer) error {
	md, _ := metadata.FromIncomingContext(srv.Context())
	authVals := md.Get("authorization")
	authHeader := ""
	if len(authVals) > 0 {
		authHeader = authVals[0]
	}

	s.mu.Lock()
	s.seenAuthHeaders = append(s.seenAuthHeaders, authHeader)
	failAuth := s.failNextAuth
	if s.failNextAuth {
		s.failNextAuth = false
	}
	s.mu.Unlock()

	if !strings.HasPrefix(authHeader, "bearer ") || failAuth {
		return status.Error(codes.Unauthenticated, "invalid or expired token")
	}

	if err := srv.Send(&vizierpb.ExecuteScriptResponse{
		QueryID: "q-1",
		Status:  &vizierpb.Status{Code: 0},
		Result: &vizierpb.ExecuteScriptResponse_MetaData{
			MetaData: &vizierpb.QueryMetadata{
				Name: "test_table",
				ID:   "tbl-1",
				Relation: &vizierpb.Relation{
					Columns: []*vizierpb.Relation_ColumnInfo{
						{
							ColumnName: "msg",
							ColumnType: vizierpb.STRING,
						},
					},
				},
			},
		},
	}); err != nil {
		return err
	}

	return srv.Send(&vizierpb.ExecuteScriptResponse{
		QueryID: "q-1",
		Status:  &vizierpb.Status{Code: 0},
		Result: &vizierpb.ExecuteScriptResponse_Data{
			Data: &vizierpb.QueryData{
				Batch: &vizierpb.RowBatchData{
					TableID: "tbl-1",
					NumRows: 1,
					Eow:     true,
					Eos:     true,
					Cols: []*vizierpb.Column{
						{
							ColData: &vizierpb.Column_StringData{
								StringData: &vizierpb.StringColumn{
									Data: [][]byte{[]byte(req.QueryStr)},
								},
							},
						},
					},
				},
			},
		},
	})
}

func startFakeDirectVizier(t *testing.T) (*fakeVizierServer, *trackedListener, string) {
	t.Helper()

	priv, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatalf("generate ecdsa key: %v", err)
	}
	tmpl := &x509.Certificate{
		SerialNumber: big.NewInt(1),
		Subject:      pkix.Name{CommonName: "vizier-pem"},
		NotBefore:    time.Now().Add(-time.Hour),
		NotAfter:     time.Now().Add(time.Hour),
		KeyUsage:     x509.KeyUsageDigitalSignature,
		ExtKeyUsage:  []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth},
		IPAddresses:  []net.IP{net.ParseIP("127.0.0.1")},
	}
	der, err := x509.CreateCertificate(rand.Reader, tmpl, tmpl, &priv.PublicKey, priv)
	if err != nil {
		t.Fatalf("create certificate: %v", err)
	}
	tlsCert := tls.Certificate{
		Certificate: [][]byte{der},
		PrivateKey:  priv,
	}

	rawLis, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatalf("listen: %v", err)
	}
	tl := &trackedListener{Listener: rawLis}

	srv := grpc.NewServer(grpc.Creds(credentials.NewTLS(&tls.Config{
		MinVersion:   tls.VersionTLS12,
		Certificates: []tls.Certificate{tlsCert},
	})))
	svc := &fakeVizierServer{}
	vizierpb.RegisterVizierServiceServer(srv, svc)

	go func() {
		_ = srv.Serve(tl)
	}()
	t.Cleanup(func() {
		srv.Stop()
		_ = tl.Close()
	})
	return svc, tl, tl.Addr().String()
}

func waitForOpenConns(t *testing.T, tl *trackedListener, want int64) {
	t.Helper()
	deadline := time.Now().Add(2 * time.Second)
	for time.Now().Before(deadline) {
		if tl.open.Load() == want {
			return
		}
		time.Sleep(10 * time.Millisecond)
	}
	t.Fatalf("timed out waiting for open TCP connections to reach %d (got %d)", want, tl.open.Load())
}

func TestDirectAdapter_ReusesClientRefreshesOnTTLAndAuthErrorAndClosesCleanly(t *testing.T) {
	svc, tl, addr := startFakeDirectVizier(t)

	a, err := NewDirect("cluster-abc", DirectOptions{
		VizierAddr: addr,
		SigningKey: "test-jwt-signing-secret",
	})
	if err != nil {
		t.Fatalf("NewDirect: %v", err)
	}

	var clkMu sync.Mutex
	curTime := time.Date(2026, 12, 19, 12, 0, 0, 0, time.UTC)
	a.nowFn = func() time.Time {
		clkMu.Lock()
		defer clkMu.Unlock()
		return curTime
	}
	var dials atomic.Int64
	a.dialFunc = func(ctx context.Context, jwt string) (*pxapi.Client, error) {
		dials.Add(1)
		return pxapi.NewClient(ctx,
			pxapi.WithCloudAddr(addr),
			pxapi.WithDirectTLSSkipVerify(),
			pxapi.WithE2EEncryption(false),
			pxapi.WithBearerAuth(jwt),
		)
	}

	ctx := context.Background()

	// 1. Repeated Query calls within TTL reuse a single pxapi.Client + single HTTP/2 TCP connection.
	for i := 0; i < 4; i++ {
		rows, qErr := a.Query(ctx, "q-reuse")
		if qErr != nil {
			t.Fatalf("Query %d failed: %v", i, qErr)
		}
		if len(rows) != 1 || rows[0]["msg"] != "q-reuse" {
			t.Fatalf("unexpected rows on Query %d: %+v", i, rows)
		}
	}
	if got := dials.Load(); got != 1 {
		t.Fatalf("expected 1 client dial across 4 cached queries, got %d", got)
	}
	if got := tl.accepted.Load(); got != 1 {
		t.Fatalf("expected 1 accepted TCP connection across 4 cached queries, got %d", got)
	}
	waitForOpenConns(t, tl, 1)

	// 2. Advancing past directClientRefreshTTL rotates the client and closes the retired connection.
	clkMu.Lock()
	curTime = curTime.Add(directClientRefreshTTL + time.Second)
	clkMu.Unlock()

	rows, err := a.Query(ctx, "q-ttl-refresh")
	if err != nil {
		t.Fatalf("Query after TTL advance failed: %v", err)
	}
	if len(rows) != 1 || rows[0]["msg"] != "q-ttl-refresh" {
		t.Fatalf("unexpected rows after TTL refresh: %+v", rows)
	}
	if got := dials.Load(); got != 2 {
		t.Fatalf("expected 2 total dials after TTL refresh, got %d", got)
	}
	if got := tl.accepted.Load(); got != 2 {
		t.Fatalf("expected 2 accepted TCP connections after TTL refresh, got %d", got)
	}
	// Retired connection must be closed so open connections stays at 1.
	waitForOpenConns(t, tl, 1)

	// 3. Unauthenticated error on cached client triggers immediate retire, close, re-dial, and transparent retry.
	svc.mu.Lock()
	svc.failNextAuth = true
	svc.mu.Unlock()

	rows, err = a.Query(ctx, "q-auth-retry")
	if err != nil {
		t.Fatalf("Query with transient Unauthenticated failed: %v", err)
	}
	if len(rows) != 1 || rows[0]["msg"] != "q-auth-retry" {
		t.Fatalf("unexpected rows after auth retry: %+v", rows)
	}
	if got := dials.Load(); got != 3 {
		t.Fatalf("expected 3 total dials after Unauthenticated refresh, got %d", got)
	}
	waitForOpenConns(t, tl, 1)

	// 4. Close() tears down the active gRPC connection and rejects subsequent queries.
	if err := a.Close(); err != nil {
		t.Fatalf("Adapter.Close failed: %v", err)
	}
	waitForOpenConns(t, tl, 0)

	// Idempotent second Close().
	if err := a.Close(); err != nil {
		t.Fatalf("second Adapter.Close failed: %v", err)
	}

	if _, err := a.Query(ctx, "q-after-close"); !errors.Is(err, errAdapterClosed) {
		t.Fatalf("expected errAdapterClosed after Close(), got %v", err)
	}
}

func TestDirectAdapter_DefaultDialPath(t *testing.T) {
	_, tl, addr := startFakeDirectVizier(t)

	a, err := NewDirect("cluster-default-dial", DirectOptions{
		VizierAddr: addr,
		SigningKey: "default-dial-secret",
	})
	if err != nil {
		t.Fatalf("NewDirect: %v", err)
	}

	rows, err := a.Query(context.Background(), "hello-default-dial")
	if err != nil {
		t.Fatalf("Query via default dialDirect failed: %v", err)
	}
	if len(rows) != 1 || rows[0]["msg"] != "hello-default-dial" {
		t.Fatalf("unexpected rows: %+v", rows)
	}
	waitForOpenConns(t, tl, 1)

	if err := a.Close(); err != nil {
		t.Fatalf("Close: %v", err)
	}
	waitForOpenConns(t, tl, 0)
}
