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

package controllers

import (
	"px.dev/pixie/src/api/proto/vizierpb"
)

// maxPlaintextRowBatchBytes caps individual RowBatchData protobuf payloads
// before optional JWE base64 expansion (~4/3x) so every V2C NATS reply stays
// comfortably under NATS's 1 MiB ErrMaxPayload limit in ptproxy.
const maxPlaintextRowBatchBytes = 512 * 1024

type batchChunkConsumer struct {
	c        QueryResultConsumer
	maxBytes int
}

func newBatchChunkConsumer(c QueryResultConsumer) *batchChunkConsumer {
	return &batchChunkConsumer{
		c:        c,
		maxBytes: maxPlaintextRowBatchBytes,
	}
}

// NewBatchChunkConsumerForTest constructs a chunking consumer with a custom byte threshold.
func NewBatchChunkConsumerForTest(c QueryResultConsumer, maxBytes int) QueryResultConsumer {
	if maxBytes <= 0 {
		maxBytes = maxPlaintextRowBatchBytes
	}
	return &batchChunkConsumer{c: c, maxBytes: maxBytes}
}

func (b *batchChunkConsumer) Consume(result *vizierpb.ExecuteScriptResponse) error {
	data := result.GetData()
	if data == nil || data.EncryptedBatch != nil || data.Batch == nil || data.Batch.NumRows <= 1 || data.Batch.Size() <= b.maxBytes {
		return b.c.Consume(result)
	}

	chunks := SplitOversizedRowBatch(data.Batch, b.maxBytes)
	if len(chunks) <= 1 {
		return b.c.Consume(result)
	}

	for idx, chunk := range chunks {
		qd := &vizierpb.QueryData{
			Batch: chunk,
		}
		if idx == len(chunks)-1 {
			qd.ExecutionStats = data.ExecutionStats
		}
		subResp := &vizierpb.ExecuteScriptResponse{
			QueryID: result.QueryID,
			Status:  result.Status,
			Result: &vizierpb.ExecuteScriptResponse_Data{
				Data: qd,
			},
		}
		if err := b.c.Consume(subResp); err != nil {
			return err
		}
	}
	return nil
}

// SplitOversizedRowBatch recursively splits rb along row boundaries until each
// resulting RowBatchData has NumRows <= 1 or serialized Size() <= maxBytes.
// Intermediate chunks always carry Eow=false, Eos=false; only the final chunk
// preserves rb.Eow and rb.Eos.
//
// Known single-row limit: a single row (NumRows <= 1) whose serialized size
// exceeds maxBytes cannot be split across row boundaries and is passed through
// as-is (so a single row > 1 MiB will still hit NATS ErrMaxPayload).
func SplitOversizedRowBatch(rb *vizierpb.RowBatchData, maxBytes int) []*vizierpb.RowBatchData {
	if rb == nil || rb.NumRows <= 1 || maxBytes <= 0 || rb.Size() <= maxBytes {
		return []*vizierpb.RowBatchData{rb}
	}

	n := int(rb.NumRows)
	for _, col := range rb.Cols {
		if l := columnLen(col); l < n {
			// Malformed column length: do not slice out of bounds.
			return []*vizierpb.RowBatchData{rb}
		}
	}

	var out []*vizierpb.RowBatchData
	var splitRange func(start, end int, isLast bool)
	splitRange = func(start, end int, isLast bool) {
		sub := sliceRowBatch(rb, start, end, isLast)
		if end-start <= 1 || sub.Size() <= maxBytes {
			out = append(out, sub)
			return
		}
		mid := start + (end-start)/2
		splitRange(start, mid, false)
		splitRange(mid, end, isLast)
	}
	splitRange(0, n, true)
	return out
}

func columnLen(col *vizierpb.Column) int {
	if col == nil {
		return 0
	}
	switch c := col.ColData.(type) {
	case *vizierpb.Column_BooleanData:
		return len(c.BooleanData.Data)
	case *vizierpb.Column_Int64Data:
		return len(c.Int64Data.Data)
	case *vizierpb.Column_Uint128Data:
		return len(c.Uint128Data.Data)
	case *vizierpb.Column_Time64NsData:
		return len(c.Time64NsData.Data)
	case *vizierpb.Column_Float64Data:
		return len(c.Float64Data.Data)
	case *vizierpb.Column_StringData:
		return len(c.StringData.Data)
	default:
		return 0
	}
}

func sliceColumn(col *vizierpb.Column, start, end int) *vizierpb.Column {
	switch c := col.ColData.(type) {
	case *vizierpb.Column_BooleanData:
		return &vizierpb.Column{
			ColData: &vizierpb.Column_BooleanData{
				BooleanData: &vizierpb.BooleanColumn{Data: c.BooleanData.Data[start:end:end]},
			},
		}
	case *vizierpb.Column_Int64Data:
		return &vizierpb.Column{
			ColData: &vizierpb.Column_Int64Data{
				Int64Data: &vizierpb.Int64Column{Data: c.Int64Data.Data[start:end:end]},
			},
		}
	case *vizierpb.Column_Uint128Data:
		return &vizierpb.Column{
			ColData: &vizierpb.Column_Uint128Data{
				Uint128Data: &vizierpb.UInt128Column{Data: c.Uint128Data.Data[start:end:end]},
			},
		}
	case *vizierpb.Column_Time64NsData:
		return &vizierpb.Column{
			ColData: &vizierpb.Column_Time64NsData{
				Time64NsData: &vizierpb.Time64NSColumn{Data: c.Time64NsData.Data[start:end:end]},
			},
		}
	case *vizierpb.Column_Float64Data:
		return &vizierpb.Column{
			ColData: &vizierpb.Column_Float64Data{
				Float64Data: &vizierpb.Float64Column{Data: c.Float64Data.Data[start:end:end]},
			},
		}
	case *vizierpb.Column_StringData:
		return &vizierpb.Column{
			ColData: &vizierpb.Column_StringData{
				StringData: &vizierpb.StringColumn{Data: c.StringData.Data[start:end:end]},
			},
		}
	default:
		return col
	}
}

func sliceRowBatch(rb *vizierpb.RowBatchData, start, end int, isLast bool) *vizierpb.RowBatchData {
	cols := make([]*vizierpb.Column, len(rb.Cols))
	for i, col := range rb.Cols {
		cols[i] = sliceColumn(col, start, end)
	}
	sub := &vizierpb.RowBatchData{
		TableID: rb.TableID,
		NumRows: int64(end - start),
		Cols:    cols,
	}
	if isLast {
		sub.Eow = rb.Eow
		sub.Eos = rb.Eos
	}
	return sub
}
