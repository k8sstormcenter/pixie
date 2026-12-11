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

package main

import (
	"context"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/tls"
	"crypto/x509"
	"encoding/pem"
	"errors"
	"net"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/lestrrat-go/jwx/jwa"
	"github.com/lestrrat-go/jwx/jwt"
	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
	"google.golang.org/grpc"
	"google.golang.org/grpc/codes"
	"google.golang.org/grpc/credentials"
	"google.golang.org/grpc/metadata"
	"google.golang.org/grpc/status"

	"px.dev/pixie/src/vizier/services/dx_daemon/directpb"
)

type fakeNodeAgent struct {
	key *ecdsa.PublicKey

	mu       sync.Mutex
	requests []*directpb.SubscribeRequest
	batches  [][]*directpb.AlertBatch
}

func (f *fakeNodeAgent) Subscribe(req *directpb.SubscribeRequest, srv directpb.AlertStream_SubscribeServer) error {
	md, _ := metadata.FromIncomingContext(srv.Context())
	auth := md.Get("authorization")
	if len(auth) != 1 {
		return status.Error(codes.Unauthenticated, "no token")
	}
	token, err := jwt.Parse([]byte(strings.TrimPrefix(auth[0], "Bearer ")),
		jwt.WithVerify(jwa.ES256, f.key), jwt.WithValidate(true), jwt.WithAudience("node-agent"), jwt.WithIssuer("PL"), jwt.WithSubject("dx"))
	if err != nil || token.Expiration().IsZero() {
		return status.Error(codes.Unauthenticated, "invalid token")
	}
	f.mu.Lock()
	f.requests = append(f.requests, req)
	var batches []*directpb.AlertBatch
	if len(f.batches) > 0 {
		batches, f.batches = f.batches[0], f.batches[1:]
	}
	f.mu.Unlock()
	for _, b := range batches {
		if err := srv.Send(b); err != nil {
			return err
		}
	}
	return status.Error(codes.Unavailable, "stream ended")
}

func startFakeNodeAgent(t *testing.T, f *fakeNodeAgent) string {
	lis, err := net.Listen("tcp", "127.0.0.1:0")
	require.NoError(t, err)
	s := grpc.NewServer(grpc.Creds(credentials.NewTLS(&tls.Config{
		Certificates: []tls.Certificate{selfSigned(t)},
		MinVersion:   tls.VersionTLS12,
	})))
	directpb.RegisterAlertStreamServer(s, f)
	go func() { _ = s.Serve(lis) }()
	t.Cleanup(s.Stop)
	return lis.Addr().String()
}

func writeKey(t *testing.T, path string) *ecdsa.PublicKey {
	key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	require.NoError(t, err)
	der, err := x509.MarshalECPrivateKey(key)
	require.NoError(t, err)
	require.NoError(t, os.WriteFile(path, pem.EncodeToMemory(&pem.Block{Type: "EC PRIVATE KEY", Bytes: der}), 0o600))
	return &key.PublicKey
}

func newTestStream(t *testing.T, f *fakeNodeAgent) *alertStream {
	keyFile := filepath.Join(t.TempDir(), "jwt.key")
	f.key = writeKey(t, keyFile)
	s, err := newAlertStream(startFakeNodeAgent(t, f), keyFile)
	require.NoError(t, err)
	t.Cleanup(func() { _ = s.conn.Close() })
	return s
}

func collect(s *alertStream) ([]alert, error) {
	var got []alert
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	err := s.run(ctx, func(_ context.Context, a alert) error {
		got = append(got, a)
		return nil
	})
	return got, err
}

func TestRunHoldsAtAnAlertThatWasNotDelivered(t *testing.T) {
	f := &fakeNodeAgent{batches: [][]*directpb.AlertBatch{
		{{ProducerEpoch: "e1", Alerts: []*directpb.Alert{{Seq: 7, RuleId: "R0001"}, {Seq: 8, RuleId: "R0002"}, {Seq: 9, RuleId: "R0001"}}}},
		{},
	}}
	s := newTestStream(t, f)
	refused := errors.New("not delivered")
	var got []string
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	err := s.run(ctx, func(_ context.Context, a alert) error {
		got = append(got, a.Rule)
		if a.Rule == "R0002" {
			return refused
		}
		return nil
	})
	require.ErrorIs(t, err, refused)
	assert.Equal(t, []string{"R0001", "R0002"}, got)

	_, err = collect(s)
	require.Error(t, err)
	require.Len(t, f.requests, 2)
	assert.Equal(t, uint64(7), f.requests[1].SinceSeq)
}

func TestRunDeliversAlertsAndResumesAfterTheLastOne(t *testing.T) {
	f := &fakeNodeAgent{batches: [][]*directpb.AlertBatch{
		{
			{ProducerEpoch: "e1", Alerts: []*directpb.Alert{
				{
					Seq: 7, Hostname: "node-1", EventTimeNs: 1765440000000000001, RuleId: "R0001", Message: "exec",
					BaseRuntimeMetadata: []byte(`{"a":1}`), MitreTactic: "TA0002",
					RuntimeK8SDetails: []byte(`{"namespace":"demo","podName":"web-1"}`),
				},
				{Seq: 8, RuleId: "R0002"},
			}},
			{ProducerEpoch: "e1", Alerts: []*directpb.Alert{{Seq: 9, RuleId: "R0001"}}},
		},
		{},
	}}
	s := newTestStream(t, f)

	got, err := collect(s)
	require.Error(t, err)
	require.Len(t, got, 3)
	assert.Equal(t, "R0001", got[0].Rule)
	assert.JSONEq(t, `{"seq":7,"hostname":"node-1","event_time_ns":1765440000000000001,"rule_id":"R0001","message":"exec",
		"base_runtime_metadata":"{\"a\":1}","runtime_k8s_details":"{\"namespace\":\"demo\",\"podName\":\"web-1\"}",
		"runtime_process_details":"","cloud_metadata":"",
		"mitre_tactic":"TA0002","mitre_technique":""}`, string(got[0].Row))
	assert.Equal(t, "demo", got[0].Namespace)
	assert.Equal(t, "web-1", got[0].Pod)
	assert.Equal(t, "R0002", got[1].Rule)
	assert.Equal(t, "", got[1].Pod)

	_, err = collect(s)
	require.Error(t, err)
	require.Len(t, f.requests, 2)
	assert.Equal(t, uint64(0), f.requests[0].SinceSeq)
	assert.Equal(t, "", f.requests[0].ProducerEpoch)
	assert.Equal(t, uint64(9), f.requests[1].SinceSeq)
	assert.Equal(t, "e1", f.requests[1].ProducerEpoch)
}

func TestRunSkipsWhatTheNodeAgentNoLongerHolds(t *testing.T) {
	f := &fakeNodeAgent{batches: [][]*directpb.AlertBatch{
		{{ProducerEpoch: "e2", Gap: true, OldestSeq: 41}},
		{},
	}}
	s := newTestStream(t, f)

	got, err := collect(s)
	require.Error(t, err)
	assert.Empty(t, got)
	_, err = collect(s)
	require.Error(t, err)
	require.Len(t, f.requests, 2)
	assert.Equal(t, uint64(40), f.requests[1].SinceSeq)
	assert.Equal(t, "e2", f.requests[1].ProducerEpoch)
}

func TestRunReportsATokenTheNodeAgentRefuses(t *testing.T) {
	f := &fakeNodeAgent{}
	s := newTestStream(t, f)
	writeKey(t, s.keyFile)

	_, err := collect(s)
	assert.Equal(t, codes.Unauthenticated, status.Code(err))
	assert.Empty(t, f.requests)
}

func TestNewAlertStreamRefusesAKeyItCannotUse(t *testing.T) {
	dir := t.TempDir()
	notAKey := filepath.Join(dir, "not-a-key")
	require.NoError(t, os.WriteFile(notAKey, []byte("not a key"), 0o600))
	for _, keyFile := range []string{filepath.Join(dir, "missing"), notAKey} {
		_, err := newAlertStream("127.0.0.1:1", keyFile)
		assert.Error(t, err, keyFile)
	}
}
