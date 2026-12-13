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
	"crypto/tls"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"math"
	"strconv"
	"time"

	"google.golang.org/grpc"
	"google.golang.org/grpc/credentials"

	"px.dev/pixie/src/api/proto/vizierpb"
	"px.dev/pixie/src/shared/services/utils"
)

const chunkBytes = 1 << 20

// notBeforeSkew is how far before its signing a token becomes valid, for a
// PEM whose clock is behind the daemon's.
const notBeforeSkew = time.Minute

type serviceToken struct {
	signingKey string
}

func (s serviceToken) GetRequestMetadata(context.Context, ...string) (map[string]string, error) {
	claims := utils.GenerateJWTForService("dx", "vizier")
	// The PEM refuses a token whose not-before time is unset.
	now := time.Now()
	claims.IssuedAt = now.Unix()
	claims.NotBefore = now.Add(-notBeforeSkew).Unix()
	token, err := utils.SignJWTClaims(claims, s.signingKey)
	if err != nil {
		return nil, err
	}
	return map[string]string{"authorization": "Bearer " + token}, nil
}

func (serviceToken) RequireTransportSecurity() bool {
	return true
}

type directPEM struct {
	conn   *grpc.ClientConn
	client vizierpb.VizierServiceClient
}

func newDirectPEM(addr string, signingKey string) (*directPEM, error) {
	if signingKey == "" {
		return nil, errors.New("no signing key for the PEM")
	}
	conn, err := grpc.Dial(addr,
		grpc.WithTransportCredentials(credentials.NewTLS(&tls.Config{
			MinVersion:         tls.VersionTLS12,
			InsecureSkipVerify: true, //nolint:gosec
		})),
		grpc.WithPerRPCCredentials(serviceToken{signingKey: signingKey}),
	)
	if err != nil {
		return nil, err
	}
	return &directPEM{conn: conn, client: vizierpb.NewVizierServiceClient(conn)}, nil
}

func (p *directPEM) query(ctx context.Context, pxl string, emit func(rows []byte) error) error {
	ctx, cancel := context.WithCancel(ctx)
	defer cancel()
	stream, err := p.client.ExecuteScript(ctx, &vizierpb.ExecuteScriptRequest{QueryStr: pxl})
	if err != nil {
		return err
	}
	columns := map[string][]string{}
	rows := &bytes.Buffer{}
	for {
		resp, err := stream.Recv()
		if errors.Is(err, io.EOF) {
			if rows.Len() == 0 {
				return nil
			}
			return emit(rows.Bytes())
		}
		if err != nil {
			return err
		}
		if resp.Status != nil && resp.Status.Code != 0 {
			return fmt.Errorf("the PEM refused the script: %s", resp.Status.Message)
		}
		if md := resp.GetMetaData(); md != nil {
			var names []string
			for _, c := range md.GetRelation().GetColumns() {
				names = append(names, c.ColumnName)
			}
			columns[md.ID] = names
		}
		if b := resp.GetData().GetBatch(); b != nil {
			if err := appendRows(rows, columns[b.TableID], b, emit); err != nil {
				return err
			}
		}
	}
}

func appendRows(rows *bytes.Buffer, names []string, b *vizierpb.RowBatchData, emit func(rows []byte) error) error {
	if len(names) != len(b.Cols) {
		return fmt.Errorf("table %s: %d columns announced, %d sent", b.TableID, len(names), len(b.Cols))
	}
	for row := 0; row < int(b.NumRows); row++ {
		for i, col := range b.Cols {
			sep := byte(',')
			if i == 0 {
				sep = '{'
			}
			rows.WriteByte(sep)
			name, err := json.Marshal(names[i])
			if err != nil {
				return err
			}
			rows.Write(name)
			rows.WriteByte(':')
			value, err := valueAt(col, row)
			if err != nil {
				return fmt.Errorf("table %s column %s: %w", b.TableID, names[i], err)
			}
			rows.Write(value)
		}
		rows.WriteString("}\n")
		if rows.Len() >= chunkBytes {
			if err := emit(rows.Bytes()); err != nil {
				return err
			}
			rows.Reset()
		}
	}
	return nil
}

func valueAt(col *vizierpb.Column, row int) ([]byte, error) {
	switch c := col.ColData.(type) {
	case *vizierpb.Column_BooleanData:
		if row < len(c.BooleanData.Data) {
			return strconv.AppendBool(nil, c.BooleanData.Data[row]), nil
		}
	case *vizierpb.Column_Int64Data:
		if row < len(c.Int64Data.Data) {
			return strconv.AppendInt(nil, c.Int64Data.Data[row], 10), nil
		}
	case *vizierpb.Column_Float64Data:
		if row < len(c.Float64Data.Data) {
			v := c.Float64Data.Data[row]
			if math.IsNaN(v) || math.IsInf(v, 0) {
				return []byte("null"), nil
			}
			return strconv.AppendFloat(nil, v, 'g', -1, 64), nil
		}
	case *vizierpb.Column_Time64NsData:
		if row < len(c.Time64NsData.Data) {
			return json.Marshal(time.Unix(0, c.Time64NsData.Data[row]).UTC().Format("2006-01-02 15:04:05.000000000"))
		}
	case *vizierpb.Column_Uint128Data:
		if row < len(c.Uint128Data.Data) {
			v := c.Uint128Data.Data[row]
			return json.Marshal(fmt.Sprintf("%08x-%04x-%04x-%04x-%012x",
				v.High>>32, v.High>>16&0xffff, v.High&0xffff, v.Low>>48, v.Low&0xffffffffffff))
		}
	case *vizierpb.Column_StringData:
		if row < len(c.StringData.Data) {
			return json.Marshal(string(c.StringData.Data[row]))
		}
	default:
		return nil, errors.New("unknown column type")
	}
	return nil, errors.New("fewer values than rows")
}
