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

// Tests of events that arrive after later ones. The perf buffers of the CPUs are read one after the
// other, so an iteration can get an event without the ones that another CPU submitted before it.

#include "src/stirling/source_connectors/socket_tracer/data_stream.h"

#include <algorithm>
#include <deque>
#include <iterator>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "src/common/testing/testing.h"
#include "src/stirling/source_connectors/socket_tracer/metrics.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/common/event_parser.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/http/parse.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/mysql/parse.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/redis/parse.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/types.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/parse.h"

namespace px {
namespace stirling {

using ::testing::ElementsAre;

using Rng = std::mt19937;

constexpr size_t kSpikeSize = 50 * 1024 * 1024;
constexpr size_t kMaxGapSize = 10 * 1024 * 1024;
constexpr size_t kAllowBeforeGapSize = 1024 * 1024;
constexpr size_t kRetentionSize = 1024 * 1024;

//-----------------------------------------------------------------------------
// Protocols
//-----------------------------------------------------------------------------

// Each has messages with an id and a text, and says of a parsed frame which message it is.

struct HTTPRequests {
  using Key = protocols::http::stream_id_t;
  using Frame = protocols::http::Message;
  using State = protocols::http::StateWrapper;
  static constexpr traffic_protocol_t kProtocol = kProtocolHTTP;
  static constexpr message_type_t kType = message_type_t::kRequest;

  static std::string Message(int id, std::string_view text) {
    return absl::Substitute("GET /$0 HTTP/1.1\r\nHost: pixie\r\nX-Text: $1\r\n\r\n", id, text);
  }
  static std::string Describe(const Frame& frame) { return frame.ToString(); }
};

struct HTTPResponses {
  using Key = protocols::http::stream_id_t;
  using Frame = protocols::http::Message;
  using State = protocols::http::StateWrapper;
  static constexpr traffic_protocol_t kProtocol = kProtocolHTTP;
  static constexpr message_type_t kType = message_type_t::kResponse;

  static std::string Message(int id, std::string_view text) {
    return absl::Substitute("HTTP/1.1 200 OK\r\nX-Id: $0\r\nContent-Length: $1\r\n\r\n$2", id,
                            text.size(), text);
  }
  static std::string Describe(const Frame& frame) { return frame.ToString(); }
};

struct RedisRequests {
  using Key = protocols::redis::stream_id_t;
  using Frame = protocols::redis::Message;
  using State = protocols::NoState;
  static constexpr traffic_protocol_t kProtocol = kProtocolRedis;
  static constexpr message_type_t kType = message_type_t::kRequest;

  static std::string Message(int id, std::string_view text) {
    const std::string value = absl::StrCat(id, " ", text);
    return absl::StrCat("*2\r\n$4\r\nECHO\r\n$", value.size(), "\r\n", value, "\r\n");
  }
  static std::string Describe(const Frame& frame) { return frame.payload; }
};

struct MySQLRequests {
  using Key = protocols::mysql::connection_id_t;
  using Frame = protocols::mysql::Packet;
  using State = protocols::mysql::StateWrapper;
  static constexpr traffic_protocol_t kProtocol = kProtocolMySQL;
  static constexpr message_type_t kType = message_type_t::kRequest;

  static std::string Message(int id, std::string_view text) {
    const std::string packet = absl::StrCat("\x03", "SELECT ", id, " ", text);
    std::string message = {static_cast<char>(packet.size()), 0, 0, 0};
    return absl::StrCat(message, packet);
  }
  static std::string Describe(const Frame& frame) { return frame.msg; }
};

struct WebSocketFrames {
  using Key = protocols::websocket::stream_id_t;
  using Frame = protocols::websocket::Frame;
  using State = protocols::websocket::StateWrapper;
  static constexpr traffic_protocol_t kProtocol = kProtocolWebSocket;
  static constexpr message_type_t kType = message_type_t::kResponse;

  static std::string Message(int id, std::string_view text) {
    const std::string payload = absl::StrCat(id, " ", text);
    std::string header = {'\x82', static_cast<char>(payload.size())};
    return absl::StrCat(header, payload);
  }
  static std::string Describe(const Frame& frame) {
    return absl::StrCat(frame.ToString(), frame.payload);
  }
};

//-----------------------------------------------------------------------------
// Streams
//-----------------------------------------------------------------------------

struct Event {
  size_t pos;
  uint64_t timestamp;
  std::string data;
};

using Events = std::vector<Event>;

struct Stream {
  Events events;
  // The number of events up to the end of each message at which an event ends too.
  std::vector<size_t> message_ends = {0};
};

size_t Uniform(Rng* rng, size_t min, size_t max) {
  return std::uniform_int_distribution<size_t>(min, max)(*rng);
}

bool Chance(Rng* rng, double p) { return std::bernoulli_distribution(p)(*rng); }

template <typename TProtocol>
Stream RandomStream(Rng* rng) {
  constexpr std::string_view kChars = "abcdefghijklmnopqrstuvwxyz0123456789 $*+-:/";
  Stream stream;
  // A stream that is traced from its beginning can still start at a later position: the bytes of a
  // TLS handshake count.
  size_t pos = Chance(rng, 0.5) ? 0 : Uniform(rng, 1, 3000);

  const int num_messages = Uniform(rng, 1, 8);
  std::string data;
  auto add_event = [&](size_t size) {
    stream.events.push_back({pos, 1000 + 10 * stream.events.size(), data.substr(0, size)});
    pos += size;
    data.erase(0, size);
  };
  for (int id = 0; id < num_messages; ++id) {
    std::string text;
    for (size_t size = Uniform(rng, 0, 60); text.size() < size;) {
      text.push_back(kChars[Uniform(rng, 0, kChars.size() - 1)]);
    }
    data.append(TProtocol::Message(id, text));
    const bool ends_with_event = id == num_messages - 1 || Chance(rng, 0.6);
    while (data.size() > 1 && Chance(rng, 0.6)) {
      add_event(Uniform(rng, 1, data.size() - 1));
    }
    if (ends_with_event) {
      add_event(data.size());
      stream.message_ends.push_back(stream.events.size());
    }
  }
  return stream;
}

// Assigns events to iterations. An iteration reads one perf buffer after the other, and gets what
// was submitted to each until then. The next iteration begins when all of them were read.
std::vector<Events> RandomIterations(const Events& events, bool cpus_differ, Rng* rng) {
  const size_t num_cpus = Uniform(rng, 1, 4);
  std::vector<size_t> cpus;
  size_t cpu = 0;
  for (size_t i = 0; i < events.size(); ++i) {
    cpu = Chance(rng, 0.4) ? Uniform(rng, 0, num_cpus - 1) : cpu;
    cpus.push_back(cpu);
  }

  std::vector<bool> read(events.size());
  std::vector<Events> iterations;
  for (size_t begin = 0, end = 0; begin < events.size(); begin = end) {
    iterations.emplace_back();
    begin = Uniform(rng, begin, events.size());
    end = begin;
    for (size_t c = 0; c < num_cpus; ++c) {
      const size_t until = begin + (cpus_differ ? Uniform(rng, 0, 8) : 0);
      end = std::max(end, until);
      for (size_t i = 0; i < std::min(until, events.size()); ++i) {
        if (cpus[i] == c && !read[i]) {
          read[i] = true;
          iterations.back().push_back(events[i]);
        }
      }
    }
    if (end == begin) {
      ++end;
    }
  }
  iterations.emplace_back();
  for (size_t i = 0; i < events.size(); ++i) {
    if (!read[i]) {
      iterations.back().push_back(events[i]);
    }
  }
  return iterations;
}

Events LoseSome(const Events& events, Rng* rng) {
  Events kept;
  std::copy_if(events.begin(), events.end(), std::back_inserter(kept),
               [&](const Event&) { return !Chance(rng, 0.15); });
  return kept;
}

//-----------------------------------------------------------------------------
// Runs
//-----------------------------------------------------------------------------

struct Result {
  std::vector<std::string> frames;
  // How many frames there were after each iteration.
  std::vector<size_t> num_frames;
  int valid_frames;
  int invalid_frames;
  int gaps;
  double lost_bytes;
};

template <typename TProtocol>
Result Run(const std::vector<Events>& iterations, size_t allow_before_gap_size,
           size_t retention_size = kRetentionSize) {
  using Key = typename TProtocol::Key;
  using Frame = typename TProtocol::Frame;

  auto& lost_bytes =
      SocketTracerMetrics::GetProtocolMetrics(TProtocol::kProtocol, kSSLNone).data_loss_bytes;
  const double lost_bytes_before = lost_bytes.Value();

  typename TProtocol::State state{};
  DataStream stream(kSpikeSize, kMaxGapSize, allow_before_gap_size);
  stream.set_protocol(TProtocol::kProtocol);
  Result result;
  auto iterate = [&](const Events& events) {
    for (const Event& event : events) {
      auto data_event = std::make_unique<SocketDataEvent>();
      data_event->attr.pos = event.pos;
      data_event->attr.timestamp_ns = event.timestamp;
      data_event->attr.msg_size = event.data.size();
      data_event->attr.msg_buf_size = event.data.size();
      data_event->msg = event.data;
      stream.AddData(std::move(data_event));
    }
    stream.ProcessBytesToFrames<Key, Frame>(TProtocol::kType, &state);
    stream.CleanupEvents(retention_size, std::chrono::steady_clock::time_point::min());
    result.num_frames.push_back(stream.Frames<Key, Frame>()[0].size());
  };
  for (const Events& events : iterations) {
    iterate(events);
  }
  // What is kept for one more iteration is dropped now, and what was dropped before is counted.
  iterate({});
  iterate({});

  for (const Frame& frame : stream.Frames<Key, Frame>()[0]) {
    result.frames.push_back(absl::StrCat(frame.timestamp_ns, " ", TProtocol::Describe(frame)));
  }
  result.valid_frames = stream.stat_valid_frames();
  result.invalid_frames = stream.stat_invalid_frames();
  result.gaps = stream.stat_raw_data_gaps();
  result.lost_bytes = lost_bytes.Value() - lost_bytes_before;
  return result;
}

// Whether the parser takes nothing of the events, which follow one another.
template <typename TProtocol>
bool TakesNothing(const Events& events) {
  std::string data;
  for (const Event& event : events) {
    data.append(event.data);
  }
  typename TProtocol::State state{};
  absl::flat_hash_map<typename TProtocol::Key, std::deque<typename TProtocol::Frame>> frames;
  return protocols::ParseFramesLoop(TProtocol::kType, data, &frames, &state).end_position == 0;
}

std::string DebugString(const std::vector<Events>& iterations) {
  std::string out;
  for (const Events& events : iterations) {
    absl::StrAppend(&out, "iteration\n");
    for (const Event& event : events) {
      absl::StrAppend(&out, "  ", event.pos, " ", absl::CEscape(event.data), "\n");
    }
  }
  return out;
}

//-----------------------------------------------------------------------------
// Tests
//-----------------------------------------------------------------------------

template <typename TProtocol>
class LateEventsTest : public ::testing::Test {};

using Protocols =
    ::testing::Types<HTTPRequests, HTTPResponses, RedisRequests, MySQLRequests, WebSocketFrames>;
TYPED_TEST_SUITE(LateEventsTest, Protocols);

constexpr int kNumStreams = 20000;

// If nothing behind late events was parsed yet, then the frames are the same, with the same times,
// as if the events had been in time.
TYPED_TEST(LateEventsTest, AreParsedLikeEventsInTime) {
  int num_checked = 0;
  for (int seed = 0; seed < kNumStreams; ++seed) {
    Rng rng(seed);
    const Stream stream = RandomStream<TypeParam>(&rng);
    const Events& events = stream.events;
    if (events.size() < 2) {
      continue;
    }

    // The first iteration gets whole messages, or nothing, and then events behind a gap.
    const size_t gap_begin = stream.message_ends[Uniform(&rng, 0, stream.message_ends.size() - 1)];
    if (gap_begin + 1 >= events.size()) {
      continue;
    }
    const size_t gap_end = Uniform(&rng, gap_begin + 1, events.size() - 1);
    const size_t end = Uniform(&rng, gap_end + 1, events.size());
    const Events early(events.begin() + gap_end, events.begin() + end);
    if (!TakesNothing<TypeParam>(early)) {
      continue;
    }

    const Events first(events.begin(), events.begin() + gap_begin);
    Events late(events.begin() + gap_begin, events.begin() + gap_end);
    Events rest(events.begin() + end, events.end());
    if (Chance(&rng, 0.3)) {
      late = LoseSome(late, &rng);
      rest = LoseSome(rest, &rng);
    }
    if (late.empty()) {
      continue;
    }

    std::vector<Events> iterations = {first, late};
    iterations[0].insert(iterations[0].end(), early.begin(), early.end());
    iterations[1].insert(iterations[1].begin() + Uniform(&rng, 0, 1) * late.size(), rest.begin(),
                         rest.end());

    Events in_time = first;
    for (const Events& part : {late, early, rest}) {
      in_time.insert(in_time.end(), part.begin(), part.end());
    }

    ASSERT_EQ(Run<TypeParam>(iterations, kAllowBeforeGapSize).frames,
              Run<TypeParam>({in_time}, kAllowBeforeGapSize).frames)
        << "seed " << seed << "\n"
        << DebugString(iterations);
    ++num_checked;
  }
  EXPECT_GT(num_checked, kNumStreams / 100);
}

// However the reads of the perf buffers fall together with the events: no message is missing that
// was there when late events were ignored, and there are more messages overall.
TYPED_TEST(LateEventsTest, NeverCostAMessage) {
  size_t num_frames = 0;
  size_t num_frames_if_ignored = 0;
  for (int seed = 0; seed < kNumStreams; ++seed) {
    Rng rng(seed);
    const Stream stream = RandomStream<TypeParam>(&rng);
    const std::vector<Events> iterations = RandomIterations(stream.events, true, &rng);

    const std::vector<std::string> sent = Run<TypeParam>({stream.events}, 0).frames;
    auto messages = [&](size_t allow_before_gap_size) {
      std::multiset<std::string> messages;
      for (const std::string& frame : Run<TypeParam>(iterations, allow_before_gap_size).frames) {
        // Bytes from the middle of a message can look like a frame.
        if (std::find(sent.begin(), sent.end(), frame) != sent.end()) {
          messages.insert(frame);
        }
      }
      return messages;
    };
    const std::multiset<std::string> found = messages(kAllowBeforeGapSize);
    const std::multiset<std::string> found_if_ignored = messages(0);
    ASSERT_TRUE(
        std::includes(found.begin(), found.end(), found_if_ignored.begin(), found_if_ignored.end()))
        << "seed " << seed << "\n"
        << DebugString(iterations);
    ASSERT_LE(found.size(), sent.size()) << "seed " << seed << "\n" << DebugString(iterations);
    num_frames += found.size();
    num_frames_if_ignored += found_if_ignored.size();
  }
  EXPECT_GT(num_frames, num_frames_if_ignored);
}

// Without late events, everything is as if they were ignored, also if events are lost.
TYPED_TEST(LateEventsTest, ChangeNothingIfThereAreNone) {
  for (int seed = 0; seed < kNumStreams; ++seed) {
    Rng rng(seed);
    const Events events = LoseSome(RandomStream<TypeParam>(&rng).events, &rng);
    const std::vector<Events> iterations = RandomIterations(events, false, &rng);
    const size_t retention_size = Chance(&rng, 0.3) ? Uniform(&rng, 1, 100) : kRetentionSize;

    const Result result = Run<TypeParam>(iterations, kAllowBeforeGapSize, retention_size);
    const Result expected = Run<TypeParam>(iterations, 0, retention_size);
    const std::string info = absl::StrCat("seed ", seed, "\n", DebugString(iterations));
    ASSERT_EQ(result.frames, expected.frames) << info;
    ASSERT_EQ(result.num_frames, expected.num_frames) << info;
    ASSERT_EQ(result.valid_frames, expected.valid_frames) << info;
    ASSERT_EQ(result.invalid_frames, expected.invalid_frames) << info;
    ASSERT_EQ(result.gaps, expected.gaps) << info;
    ASSERT_EQ(result.lost_bytes, expected.lost_bytes) << info;
  }
}

std::vector<std::string> RequestPaths(const std::vector<Events>& iterations) {
  std::vector<std::string> paths;
  protocols::http::StateWrapper state{};
  DataStream stream;
  stream.set_protocol(kProtocolHTTP);
  for (const Events& events : iterations) {
    for (const Event& event : events) {
      auto data_event = std::make_unique<SocketDataEvent>();
      data_event->attr.pos = event.pos;
      data_event->attr.timestamp_ns = event.timestamp;
      data_event->attr.msg_size = event.data.size();
      data_event->attr.msg_buf_size = event.data.size();
      data_event->msg = event.data;
      stream.AddData(std::move(data_event));
    }
    stream.ProcessBytesToFrames<protocols::http::stream_id_t, protocols::http::Message>(
        message_type_t::kRequest, &state);
  }
  for (const auto& frame :
       stream.Frames<protocols::http::stream_id_t, protocols::http::Message>()[0]) {
    paths.push_back(frame.req_path);
  }
  return paths;
}

TEST(LateHTTPEventsTest, FillTheGapBeforeDataThatWaits) {
  const Event a1 = {0, 1, "GET /a HTTP/1.1\r\n"};
  const Event a2 = {17, 2, "Host: pixie\r\n\r\n"};
  const Event b1 = {32, 3, "GET /b HTTP/1.1\r\n"};
  const Event b2 = {49, 4, "Host: pixie\r\n\r\n"};

  // The end of a request is not valid by itself.
  EXPECT_THAT(RequestPaths({{a2}, {a1}, {b1, b2}}), ElementsAre("/a", "/b"));
  // The beginning of a request waits for the rest of it.
  EXPECT_THAT(RequestPaths({{b1}, {a1, a2}, {b2}}), ElementsAre("/a", "/b"));
  EXPECT_THAT(RequestPaths({{b1}, {}, {}, {a1, a2}, {b2}}), ElementsAre("/a", "/b"));
  EXPECT_THAT(RequestPaths({{a2, b1}, {a1, b2}}), ElementsAre("/a", "/b"));
}

TEST(LateHTTPEventsTest, AreIgnoredBehindWhatWasConsumedOrDropped) {
  const Event a1 = {0, 1, "GET /a HTTP/1.1\r\n"};
  const Event a2 = {17, 2, "Host: pixie\r\n\r\n"};
  const Event b = {32, 3, "GET /b HTTP/1.1\r\nHost: pixie\r\n\r\n"};
  const Event c1 = {64, 4, "GET /c HTTP/1.1\r\n"};
  const Event c2 = {81, 5, "Host: pixie\r\n\r\n"};

  // The later request was already parsed.
  EXPECT_THAT(RequestPaths({{b}, {a1, a2}, {c1, c2}}), ElementsAre("/b", "/c"));
  // The beginning of the request was dropped at the gap.
  EXPECT_THAT(RequestPaths({{a1, c1}, {a2, b}, {c2}}), ElementsAre("/c"));
  // Data that cannot be parsed is kept for one iteration only.
  EXPECT_THAT(RequestPaths({{a2}, {}, {a1}, {b}}), ElementsAre("/b"));
}

}  // namespace stirling
}  // namespace px
