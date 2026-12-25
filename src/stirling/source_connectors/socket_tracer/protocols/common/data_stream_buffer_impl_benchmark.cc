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

#include <benchmark/benchmark.h>

#include <random>

#include "src/common/base/base.h"

#include "src/stirling/source_connectors/socket_tracer/protocols/common/always_contiguous_data_stream_buffer_impl.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/common/base_data_stream_buffer_impl.h"

template <typename TDataStreamBufferImpl>
// NOLINTNEXTLINE : runtime/references.
static void BM_ContiguousBytes(benchmark::State& state) {
  size_t capacity = 50 * 1024 * 1024;
  size_t max_gap_size = 10 * 1024 * 1024;
  size_t allow_before_gap_size = 1 * 1024 * 1024;

  std::string data(state.range(0), '0');

  int n_chunks = capacity / data.size();

  for (auto _ : state) {
    state.PauseTiming();
    TDataStreamBufferImpl stream_buffer(capacity, max_gap_size, allow_before_gap_size);
    state.ResumeTiming();

    size_t pos = 0;
    uint64_t ts = 0;
    // Add a full capacity worth of contiguous bytes.
    for (int i = 0; i < n_chunks; ++i) {
      stream_buffer.Add(pos, data, ts);
      pos += data.size();
      ts += 1;
    }

    // Access head.
    benchmark::DoNotOptimize(stream_buffer.Head());
  }
  state.SetBytesProcessed(static_cast<uint64_t>(state.iterations()) * n_chunks * data.size());
}

template <typename TDataStreamBufferImpl>
// NOLINTNEXTLINE : runtime/references.
static void BM_SingleAdd(benchmark::State& state) {
  size_t capacity = 50 * 1024 * 1024;
  size_t max_gap_size = 10 * 1024 * 1024;
  size_t allow_before_gap_size = 1 * 1024 * 1024;

  std::string data(state.range(0), '0');

  for (auto _ : state) {
    state.PauseTiming();
    TDataStreamBufferImpl stream_buffer(capacity, max_gap_size, allow_before_gap_size);
    state.ResumeTiming();

    stream_buffer.Add(0, data, 1);
  }
  state.SetBytesProcessed(static_cast<uint64_t>(state.iterations()) * data.size());
}

template <typename TDataStreamBufferImpl>
// NOLINTNEXTLINE : runtime/references.
static void BM_OoOBytes(benchmark::State& state) {
  size_t capacity = 50 * 1024 * 1024;
  size_t max_gap_size = 10 * 1024 * 1024;
  size_t allow_before_gap_size = 1 * 1024 * 1024;

  std::string data(state.range(0), '0');

  int n_chunks = capacity / data.size();

  std::vector<size_t> chunk_pos;
  std::vector<uint64_t> chunk_ts;
  size_t pos = 0;
  size_t ts = 0;
  for (int i = 0; i < n_chunks; ++i) {
    chunk_pos.push_back(pos);
    chunk_ts.push_back(ts);
    pos += data.size();
    ts += 1;
  }

  std::vector<int> indices;
  for (int i = 0; i < n_chunks; ++i) {
    indices.push_back(i);
  }
  std::minstd_rand0 gen(0);
  std::shuffle(indices.begin(), indices.end(), gen);

  std::vector<size_t> shuffled_chunk_pos;
  std::vector<uint64_t> shuffled_chunk_ts;
  for (int i = 0; i < n_chunks; ++i) {
    shuffled_chunk_pos.push_back(chunk_pos[indices[i]]);
    shuffled_chunk_ts.push_back(chunk_ts[indices[i]]);
  }

  for (auto _ : state) {
    state.PauseTiming();
    TDataStreamBufferImpl stream_buffer(capacity, max_gap_size, allow_before_gap_size);
    state.ResumeTiming();

    // Add a full capacity worth of contiguous bytes.
    for (int i = 0; i < n_chunks; ++i) {
      stream_buffer.Add(shuffled_chunk_pos[i], data, shuffled_chunk_ts[i]);
    }

    // Access head.
    benchmark::DoNotOptimize(stream_buffer.Head());
  }
  state.SetBytesProcessed(static_cast<uint64_t>(state.iterations()) * n_chunks * data.size());
}

template <typename TDataStreamBufferImpl>
// NOLINTNEXTLINE : runtime/references.
static void BM_LargeGap(benchmark::State& state) {
  size_t capacity = 50 * 1024 * 1024;
  size_t max_gap_size = 10 * 1024 * 1024;
  size_t allow_before_gap_size = 1 * 1024 * 1024;

  std::string data(state.range(0), '0');

  int n_chunks = capacity / data.size();
  size_t gap_size = 8 * 1024 * 1024;

  for (auto _ : state) {
    state.PauseTiming();
    TDataStreamBufferImpl stream_buffer(capacity, max_gap_size, allow_before_gap_size);
    state.ResumeTiming();

    size_t pos = 0;
    uint64_t ts = 0;
    // Add a full capacity worth of contiguous bytes.
    for (int i = 0; i < n_chunks; ++i) {
      stream_buffer.Add(pos, data, ts);
      pos += data.size();
      ts += 1;
      if (i == (n_chunks / 2)) {
        pos += gap_size;
      }
    }

    // Access head.
    benchmark::DoNotOptimize(stream_buffer.Head());
  }
  state.SetBytesProcessed(static_cast<uint64_t>(state.iterations()) * n_chunks * data.size());
}

template <typename TDataStreamBufferImpl>
// NOLINTNEXTLINE : runtime/references.
static void BM_OverrunCapacity(benchmark::State& state) {
  size_t capacity = 50 * 1024 * 1024;
  size_t max_gap_size = 10 * 1024 * 1024;
  size_t allow_before_gap_size = 1 * 1024 * 1024;

  std::string data(state.range(0), '0');

  int n_chunks = capacity / data.size();
  // Double n_chunks to make the buffer go over capacity.
  n_chunks *= 2;

  for (auto _ : state) {
    state.PauseTiming();
    TDataStreamBufferImpl stream_buffer(capacity, max_gap_size, allow_before_gap_size);
    state.ResumeTiming();

    size_t pos = 0;
    uint64_t ts = 0;
    // Add a full capacity worth of contiguous bytes.
    for (int i = 0; i < n_chunks; ++i) {
      stream_buffer.Add(pos, data, ts);
      pos += data.size();
      ts += 1;
    }

    // Access head.
    benchmark::DoNotOptimize(stream_buffer.Head());
  }
  state.SetBytesProcessed(static_cast<uint64_t>(state.iterations()) * n_chunks * data.size());
}

template <typename TDataStreamBufferImpl>
// NOLINTNEXTLINE : runtime/references.
static void BM_RemovePrefix(benchmark::State& state) {
  size_t capacity = 50 * 1024 * 1024;
  size_t max_gap_size = 10 * 1024 * 1024;
  size_t allow_before_gap_size = 1 * 1024 * 1024;

  std::string data(128 * 1024, '0');

  int n_chunks = capacity / data.size();

  int n_remove_prefix = capacity / state.range(0);

  for (auto _ : state) {
    state.PauseTiming();
    TDataStreamBufferImpl stream_buffer(capacity, max_gap_size, allow_before_gap_size);

    size_t pos = 0;
    uint64_t ts = 0;
    // Add a full capacity worth of contiguous bytes.
    for (int i = 0; i < n_chunks; ++i) {
      stream_buffer.Add(pos, data, ts);
      pos += data.size();
      ts += 1;
    }
    benchmark::DoNotOptimize(stream_buffer.Head());
    state.ResumeTiming();

    for (int i = 0; i < n_remove_prefix; ++i) {
      stream_buffer.RemovePrefix(state.range(0));
    }
  }
}

// What the tracer does with a connection whose events are in order: an event arrives, is parsed,
// and is removed.
template <typename TDataStreamBufferImpl>
// NOLINTNEXTLINE : runtime/references.
static void BM_InOrderEvents(benchmark::State& state) {
  constexpr int kNumEvents = 1000;
  std::string data(state.range(0), '0');
  TDataStreamBufferImpl stream_buffer(50 * 1024 * 1024, 10 * 1024 * 1024, 1024 * 1024);
  size_t pos = 0;
  for (auto _ : state) {
    for (int i = 0; i < kNumEvents; ++i) {
      stream_buffer.Add(pos, data, pos);
      pos += data.size();
      benchmark::DoNotOptimize(stream_buffer.Head());
      stream_buffer.RemovePrefix(data.size());
      stream_buffer.Trim();
    }
  }
  state.SetItemsProcessed(state.iterations() * kNumEvents);
}

// Events of 1 KiB arrive in the reverse order before a buffer that holds a lot already, so that
// each of them moves what is there.
template <typename TDataStreamBufferImpl>
// NOLINTNEXTLINE : runtime/references.
static void BM_LateEvents(benchmark::State& state) {
  constexpr size_t kNumEvents = 128;
  constexpr size_t kGapPos = 1024 * 1024;
  const std::string held(state.range(0), '0');
  const std::string data(1024, '0');
  for (auto _ : state) {
    state.PauseTiming();
    TDataStreamBufferImpl stream_buffer(50 * 1024 * 1024, 10 * 1024 * 1024, 1024 * 1024);
    stream_buffer.Add(kGapPos, held, kGapPos);
    stream_buffer.Trim();
    state.ResumeTiming();

    for (size_t i = 1; i <= kNumEvents; ++i) {
      stream_buffer.Add(kGapPos - i * data.size(), data, kGapPos - i * data.size());
    }
    benchmark::DoNotOptimize(stream_buffer.Head());
  }
  state.SetItemsProcessed(state.iterations() * kNumEvents);
}

using px::stirling::protocols::AlwaysContiguousDataStreamBufferImpl;
using px::stirling::protocols::BaseDataStreamBufferImpl;

#define COMPARE(name, ...)                                        \
  BENCHMARK_TEMPLATE(name, BaseDataStreamBufferImpl) __VA_ARGS__; \
  BENCHMARK_TEMPLATE(name, AlwaysContiguousDataStreamBufferImpl) __VA_ARGS__

COMPARE(BM_InOrderEvents, ->Arg(100)->Arg(1024)->Arg(32 * 1024));
COMPARE(BM_SingleAdd, ->Arg(1024)->Arg(32 * 1024));
COMPARE(BM_ContiguousBytes, ->Arg(1024)->Arg(32 * 1024)->Unit(benchmark::kMillisecond));
COMPARE(BM_OoOBytes, ->Arg(1024)->Arg(32 * 1024)->Unit(benchmark::kMillisecond));
COMPARE(BM_LargeGap, ->Arg(32 * 1024)->Unit(benchmark::kMillisecond));
COMPARE(BM_RemovePrefix, ->Arg(32 * 1024)->Unit(benchmark::kMillisecond));
COMPARE(BM_LateEvents, ->Arg(1024 * 1024)->Arg(40 * 1024 * 1024)->Unit(benchmark::kMillisecond));
