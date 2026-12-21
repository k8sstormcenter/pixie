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

package controllers_test

import (
	"bytes"
	"testing"

	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"

	"px.dev/pixie/src/api/proto/vizierpb"
	"px.dev/pixie/src/vizier/services/query_broker/controllers"
)

type sliceResultConsumer struct {
	resps []*vizierpb.ExecuteScriptResponse
}

func (s *sliceResultConsumer) Consume(result *vizierpb.ExecuteScriptResponse) error {
	s.resps = append(s.resps, result)
	return nil
}

func TestSplitOversizedRowBatch_AllColumnTypesAndEosPreservation(t *testing.T) {
	const numRows = 40
	bools := make([]bool, numRows)
	ints := make([]int64, numRows)
	u128s := make([]*vizierpb.UInt128, numRows)
	times := make([]int64, numRows)
	floats := make([]float64, numRows)
	strs := make([][]byte, numRows)

	payload := bytes.Repeat([]byte("x"), 50*1024) // 50 KiB * 40 = ~2 MiB (> 512 KiB)
	for i := 0; i < numRows; i++ {
		bools[i] = i%2 == 0
		ints[i] = int64(i * 10)
		u128s[i] = &vizierpb.UInt128{High: 1, Low: uint64(i)}
		times[i] = int64(1000 + i)
		floats[i] = float64(i) + 0.5
		rowBytes := make([]byte, len(payload))
		copy(rowBytes, payload)
		rowBytes[0] = byte('A' + (i % 26))
		strs[i] = rowBytes
	}

	rb := &vizierpb.RowBatchData{
		TableID: "tbl-1",
		NumRows: numRows,
		Eow:     true,
		Eos:     true,
		Cols: []*vizierpb.Column{
			{ColData: &vizierpb.Column_BooleanData{BooleanData: &vizierpb.BooleanColumn{Data: bools}}},
			{ColData: &vizierpb.Column_Int64Data{Int64Data: &vizierpb.Int64Column{Data: ints}}},
			{ColData: &vizierpb.Column_Uint128Data{Uint128Data: &vizierpb.UInt128Column{Data: u128s}}},
			{ColData: &vizierpb.Column_Time64NsData{Time64NsData: &vizierpb.Time64NSColumn{Data: times}}},
			{ColData: &vizierpb.Column_Float64Data{Float64Data: &vizierpb.Float64Column{Data: floats}}},
			{ColData: &vizierpb.Column_StringData{StringData: &vizierpb.StringColumn{Data: strs}}},
		},
	}

	sink := &sliceResultConsumer{}
	consumer := controllers.NewBatchChunkConsumerForTest(sink, 512*1024)
	err := consumer.Consume(&vizierpb.ExecuteScriptResponse{
		QueryID: "q-oversized",
		Result: &vizierpb.ExecuteScriptResponse_Data{
			Data: &vizierpb.QueryData{
				Batch:          rb,
				ExecutionStats: &vizierpb.QueryExecutionStats{BytesProcessed: 4242},
			},
		},
	})
	require.NoError(t, err)
	require.Greater(t, len(sink.resps), 3)

	totalRows := 0
	for idx, r := range sink.resps {
		assert.Equal(t, "q-oversized", r.QueryID)
		chunk := r.GetData().GetBatch()
		require.NotNil(t, chunk)
		assert.LessOrEqual(t, chunk.Size(), 512*1024)
		assert.Equal(t, "tbl-1", chunk.TableID)

		isLast := idx == len(sink.resps)-1
		assert.Equal(t, isLast, chunk.Eow)
		assert.Equal(t, isLast, chunk.Eos)
		if isLast {
			require.NotNil(t, r.GetData().GetExecutionStats())
			assert.Equal(t, int64(4242), r.GetData().GetExecutionStats().GetBytesProcessed())
		} else {
			assert.Nil(t, r.GetData().GetExecutionStats())
		}

		for row := 0; row < int(chunk.NumRows); row++ {
			globalIdx := totalRows + row
			assert.Equal(t, globalIdx%2 == 0, chunk.Cols[0].GetBooleanData().Data[row])
			assert.Equal(t, int64(globalIdx*10), chunk.Cols[1].GetInt64Data().Data[row])
			assert.Equal(t, uint64(globalIdx), chunk.Cols[2].GetUint128Data().Data[row].Low)
			assert.Equal(t, int64(1000+globalIdx), chunk.Cols[3].GetTime64NsData().Data[row])
			assert.InDelta(t, float64(globalIdx)+0.5, chunk.Cols[4].GetFloat64Data().Data[row], 1e-9)
			assert.Equal(t, byte('A'+(globalIdx%26)), chunk.Cols[5].GetStringData().Data[row][0])
		}
		totalRows += int(chunk.NumRows)
	}
	assert.Equal(t, numRows, totalRows)
}

func TestBatchChunkConsumer_PassesThroughEncryptedBatch(t *testing.T) {
	rb := &vizierpb.RowBatchData{
		TableID: "tbl-enc",
		NumRows: 4,
		Cols: []*vizierpb.Column{
			{
				ColData: &vizierpb.Column_StringData{
					StringData: &vizierpb.StringColumn{
						Data: [][]byte{
							bytes.Repeat([]byte("a"), 2048),
							bytes.Repeat([]byte("b"), 2048),
							bytes.Repeat([]byte("c"), 2048),
							bytes.Repeat([]byte("d"), 2048),
						},
					},
				},
			},
		},
	}
	orig := &vizierpb.ExecuteScriptResponse{
		QueryID: "q-enc",
		Result: &vizierpb.ExecuteScriptResponse_Data{
			Data: &vizierpb.QueryData{
				Batch:          rb,
				EncryptedBatch: []byte("encrypted-payload"),
			},
		},
	}

	sink := &sliceResultConsumer{}
	consumer := controllers.NewBatchChunkConsumerForTest(sink, 1024)
	require.NoError(t, consumer.Consume(orig))
	require.Len(t, sink.resps, 1)
	assert.Same(t, orig, sink.resps[0])
}
