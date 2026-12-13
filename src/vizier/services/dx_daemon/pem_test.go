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
	"bytes"
	"context"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/tls"
	"crypto/x509"
	"crypto/x509/pkix"
	"errors"
	"math"
	"math/big"
	"net"
	"strings"
	"testing"
	"time"

	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
	"google.golang.org/grpc"
	"google.golang.org/grpc/codes"
	"google.golang.org/grpc/credentials"
	"google.golang.org/grpc/metadata"
	"google.golang.org/grpc/status"

	"px.dev/pixie/src/api/proto/vizierpb"
	"px.dev/pixie/src/shared/services/utils"
)

const testSigningKey = "test-signing-key"

// pemLeeway is the leeway the PEM takes off a token's not-before time.
const pemLeeway = 30 * time.Second

type fakeVizier struct {
	vizierpb.UnimplementedVizierServiceServer
	responses []*vizierpb.ExecuteScriptResponse
	queries   []string
	subjects  []string
}

func (f *fakeVizier) ExecuteScript(req *vizierpb.ExecuteScriptRequest, srv vizierpb.VizierService_ExecuteScriptServer) error {
	md, _ := metadata.FromIncomingContext(srv.Context())
	auth := md.Get("authorization")
	if len(auth) != 1 {
		return status.Error(codes.Unauthenticated, "no token")
	}
	token, err := utils.ParseToken(strings.TrimPrefix(auth[0], "Bearer "), testSigningKey, "vizier")
	if err != nil {
		return status.Error(codes.Unauthenticated, "invalid token")
	}
	// As the PEM does: a not-before time below the leeway is refused.
	if token.NotBefore().Unix() < int64(pemLeeway/time.Second) {
		return status.Error(codes.Unauthenticated, "invalid token")
	}
	f.subjects = append(f.subjects, token.Subject())
	f.queries = append(f.queries, req.QueryStr)
	for _, r := range f.responses {
		if err := srv.Send(r); err != nil {
			return err
		}
	}
	return nil
}

func selfSigned(t *testing.T) tls.Certificate {
	key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	require.NoError(t, err)
	tmpl := &x509.Certificate{
		SerialNumber: big.NewInt(1),
		Subject:      pkix.Name{CommonName: "pem"},
		NotBefore:    time.Now().Add(-time.Hour),
		NotAfter:     time.Now().Add(time.Hour),
	}
	der, err := x509.CreateCertificate(rand.Reader, tmpl, tmpl, &key.PublicKey, key)
	require.NoError(t, err)
	return tls.Certificate{Certificate: [][]byte{der}, PrivateKey: key}
}

func startFakeVizier(t *testing.T, f *fakeVizier) string {
	lis, err := net.Listen("tcp", "127.0.0.1:0")
	require.NoError(t, err)
	s := grpc.NewServer(grpc.Creds(credentials.NewTLS(&tls.Config{
		Certificates: []tls.Certificate{selfSigned(t)},
		MinVersion:   tls.VersionTLS12,
	})))
	vizierpb.RegisterVizierServiceServer(s, f)
	go func() { _ = s.Serve(lis) }()
	t.Cleanup(s.Stop)
	return lis.Addr().String()
}

func metaData(id string, names ...string) *vizierpb.ExecuteScriptResponse {
	rel := &vizierpb.Relation{}
	for _, n := range names {
		rel.Columns = append(rel.Columns, &vizierpb.Relation_ColumnInfo{ColumnName: n})
	}
	return &vizierpb.ExecuteScriptResponse{Result: &vizierpb.ExecuteScriptResponse_MetaData{
		MetaData: &vizierpb.QueryMetadata{ID: id, Name: "output", Relation: rel},
	}}
}

func batch(id string, rows int64, cols ...*vizierpb.Column) *vizierpb.ExecuteScriptResponse {
	return &vizierpb.ExecuteScriptResponse{Result: &vizierpb.ExecuteScriptResponse_Data{
		Data: &vizierpb.QueryData{Batch: &vizierpb.RowBatchData{TableID: id, NumRows: rows, Cols: cols}},
	}}
}

func newTestPEM(t *testing.T, f *fakeVizier, signingKey string) *directPEM {
	p, err := newDirectPEM(startFakeVizier(t, f), signingKey)
	require.NoError(t, err)
	t.Cleanup(func() { _ = p.conn.Close() })
	return p
}

func TestQueryReturnsTheRowsAsJSON(t *testing.T) {
	at := time.Date(2026, 12, 11, 8, 0, 0, 1, time.UTC).UnixNano()
	f := &fakeVizier{responses: []*vizierpb.ExecuteScriptResponse{
		metaData("t1", "time_", "upid", "latency", "ratio", "ok", "body"),
		batch("t1", 2,
			&vizierpb.Column{ColData: &vizierpb.Column_Time64NsData{Time64NsData: &vizierpb.Time64NSColumn{Data: []int64{at, at + 1}}}},
			&vizierpb.Column{ColData: &vizierpb.Column_Uint128Data{Uint128Data: &vizierpb.UInt128Column{Data: []*vizierpb.UInt128{{High: 0x0000000100000002, Low: 3}, {High: 0, Low: 0}}}}},
			&vizierpb.Column{ColData: &vizierpb.Column_Int64Data{Int64Data: &vizierpb.Int64Column{Data: []int64{math.MaxInt64, -1}}}},
			&vizierpb.Column{ColData: &vizierpb.Column_Float64Data{Float64Data: &vizierpb.Float64Column{Data: []float64{0.5, math.NaN()}}}},
			&vizierpb.Column{ColData: &vizierpb.Column_BooleanData{BooleanData: &vizierpb.BooleanColumn{Data: []bool{true, false}}}},
			&vizierpb.Column{ColData: &vizierpb.Column_StringData{StringData: &vizierpb.StringColumn{Data: [][]byte{[]byte("a\"b\n"), {}}}}},
		),
	}}
	p := newTestPEM(t, f, testSigningKey)

	var rows []byte
	require.NoError(t, p.query(context.Background(), "import px", func(chunk []byte) error {
		rows = append(rows, chunk...)
		return nil
	}))

	assert.Equal(t, []string{"import px"}, f.queries)
	assert.Equal(t, []string{"dx"}, f.subjects)
	assert.Equal(t, `{"time_":"2026-12-11 08:00:00.000000001","upid":"00000001-0000-0002-0000-000000000003","latency":9223372036854775807,"ratio":0.5,"ok":true,"body":"a\"b\n"}`+"\n"+
		`{"time_":"2026-12-11 08:00:00.000000002","upid":"00000000-0000-0000-0000-000000000000","latency":-1,"ratio":null,"ok":false,"body":""}`+"\n", string(rows))
}

func TestQueryHandsOverLargeResultsInChunks(t *testing.T) {
	body := bytes.Repeat([]byte("a"), chunkBytes/4)
	var responses []*vizierpb.ExecuteScriptResponse
	responses = append(responses, metaData("t1", "body"))
	for i := 0; i < 10; i++ {
		responses = append(responses, batch("t1", 1,
			&vizierpb.Column{ColData: &vizierpb.Column_StringData{StringData: &vizierpb.StringColumn{Data: [][]byte{body}}}}))
	}
	p := newTestPEM(t, &fakeVizier{responses: responses}, testSigningKey)

	var chunks, rows int
	require.NoError(t, p.query(context.Background(), "import px", func(chunk []byte) error {
		chunks++
		rows += bytes.Count(chunk, []byte("\n"))
		assert.Less(t, len(chunk), 2*chunkBytes)
		return nil
	}))
	assert.Equal(t, 10, rows)
	assert.Equal(t, 3, chunks)
}

func TestQueryStopsWhenAChunkIsRefused(t *testing.T) {
	refused := errors.New("refused")
	p := newTestPEM(t, &fakeVizier{responses: []*vizierpb.ExecuteScriptResponse{
		metaData("t1", "n"),
		batch("t1", 1, &vizierpb.Column{ColData: &vizierpb.Column_Int64Data{Int64Data: &vizierpb.Int64Column{Data: []int64{1}}}}),
	}}, testSigningKey)
	assert.ErrorIs(t, p.query(context.Background(), "import px", func([]byte) error { return refused }), refused)
}

func TestTheTokenCarriesItsTimes(t *testing.T) {
	now := time.Now()
	md, err := serviceToken{signingKey: testSigningKey}.GetRequestMetadata(context.Background())
	require.NoError(t, err)
	token, err := utils.ParseToken(strings.TrimPrefix(md["authorization"], "Bearer "), testSigningKey, "vizier")
	require.NoError(t, err)

	assert.WithinDuration(t, now, token.IssuedAt(), 5*time.Second)
	assert.WithinDuration(t, now.Add(-notBeforeSkew), token.NotBefore(), 5*time.Second)
	assert.Greater(t, notBeforeSkew, pemLeeway)
	assert.True(t, token.Expiration().After(now))
}

func TestQueryReportsWhatThePEMRefuses(t *testing.T) {
	tests := []struct {
		name       string
		signingKey string
		responses  []*vizierpb.ExecuteScriptResponse
	}{
		{name: "token of another key", signingKey: "another-key"},
		{name: "script error", signingKey: testSigningKey, responses: []*vizierpb.ExecuteScriptResponse{
			{Status: &vizierpb.Status{Code: int32(codes.InvalidArgument), Message: "no such table"}},
		}},
		{name: "rows of a table that was not announced", signingKey: testSigningKey, responses: []*vizierpb.ExecuteScriptResponse{
			batch("t2", 1, &vizierpb.Column{ColData: &vizierpb.Column_Int64Data{Int64Data: &vizierpb.Int64Column{Data: []int64{1}}}}),
		}},
		{name: "fewer columns than announced", signingKey: testSigningKey, responses: []*vizierpb.ExecuteScriptResponse{
			metaData("t1", "a", "b"),
			batch("t1", 1, &vizierpb.Column{ColData: &vizierpb.Column_Int64Data{Int64Data: &vizierpb.Int64Column{Data: []int64{1}}}}),
		}},
	}
	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			p := newTestPEM(t, &fakeVizier{responses: tc.responses}, tc.signingKey)
			assert.Error(t, p.query(context.Background(), "import px", func([]byte) error { return nil }))
		})
	}
}
