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

#include <gflags/gflags.h>
#include <optional>
#include <type_traits>
#include <utility>

#include "src/stirling/source_connectors/socket_tracer/data_stream.h"
#include "src/stirling/source_connectors/socket_tracer/metrics.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/common/breaker.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/types.h"

DEFINE_uint32(datastream_buffer_spike_size,
              gflags::Uint32FromEnv("PL_DATASTREAM_BUFFER_SPIKE_SIZE", 50 * 1024 * 1024),
              "The maximum temporary size of a data stream buffer before processing.");
DEFINE_uint32(
    datastream_buffer_max_gap_size,
    gflags::Uint32FromEnv("PL_DATASTREAM_BUFFER_MAX_GAP_SIZE", 10 * 1024 * 1024),
    "The maximum gap in data to allow before giving up on previous events in the buffer.");
DEFINE_uint32(datastream_buffer_allow_before_gap_size,
              gflags::Uint32FromEnv("PL_DATASTREAM_BUFFER_ALLOW_BEFORE_GAP_SIZE", 1 * 1024 * 1024),
              "After a PL_DATASTREAM_BUFFER_MAX_GAP_SIZE gap occurs, we allow for this amount of "
              "data to come in before (byte position wise) the event that caused the large gap. "
              "It is also how far before the head of the buffer late data is still taken; with 0, "
              "late data is ignored.");

DEFINE_uint32(buffer_resync_duration_secs, 5,
              "The duration, in seconds, after which a buffer resync will happen if there has been "
              "no progress in the parser.");
DEFINE_uint32(
    buffer_expiration_duration_secs, 10,
    "The duration, in seconds, after which the buffer will be cleared if there is no progress in "
    "the parser.");

namespace px {
namespace stirling {

void DataStream::AddData(std::unique_ptr<SocketDataEvent> event) {
  LOG_IF(WARNING, event->attr.msg_size > event->msg.size() && !event->msg.empty())
      << absl::Substitute("Message truncated, original size: $0, transferred size: $1",
                          event->attr.msg_size, event->msg.size());

  data_buffer_.Add(event->attr.pos, event->msg, event->attr.timestamp_ns);
  if (event->filler) {
    const size_t begin = event->attr.pos;
    const size_t end = begin + event->msg.size();
    if (!uncaptured_.empty() && uncaptured_.back().second == begin) {
      uncaptured_.back().second = end;
    } else if (uncaptured_.size() < kMaxUncapturedRanges) {
      uncaptured_.emplace_back(begin, end);
    } else {
      // The parser passes what is ahead of it sooner or later. Until then, no more ranges are
      // held than this: the last one is made to reach over the new filler, and over the bytes
      // in between. These are then taken for filler too, which loses their frames, where
      // forgetting a range would have its filler taken for frames.
      uncaptured_.back().first = std::min(uncaptured_.back().first, begin);
      uncaptured_.back().second = std::max(uncaptured_.back().second, end);
    }
  }

  has_new_events_ = true;
}

// ProcessBytesToFrames() processes the raw data in the DataStream to extract parsed frames.
//
// It considers contiguous events from the head of the stream. Any missing events in the sequence
// are treated as lost, but can still arrive in a subsequent iteration: the perf buffers of the CPUs
// are read one after the other, so a later event can be read before an earlier one. Such an event
// is still parsed if nothing behind it was consumed, except for PostgreSQL.
//
// If a gap (missing event) in the stream occurs, it is skipped over, and the next sequence
// of contiguous events are processed. Note that the sequence of contiguous events are parsed
// independently of each other.
//
// To be robust to lost events, which are not necessarily aligned to parseable entity boundaries,
// ProcessBytesToFrames() will invoke a call to ParseFrames() with a stream recovery argument when
// necessary.
template <typename TKey, typename TFrameType, typename TStateType = protocols::NoState>
void DataStream::ProcessBytesToFrames(message_type_t type, TStateType* state) {
  auto& typed_messages = Frames<TKey, TFrameType>();

  // TODO(oazizi): Convert to ECHECK once we have more confidence.
  LOG_IF(WARNING, IsEOS()) << "DataStream reaches EOS, no more data to process.";

  // If the unparsed data of the last iteration is still at the head, then nothing arrived for the
  // gap before it.
  if (unparsed_begin_ <= data_buffer_.position() && data_buffer_.position() < unparsed_end_) {
    data_buffer_.RemovePrefix(unparsed_end_ - data_buffer_.position());
  }
  unparsed_begin_ = 0;
  unparsed_end_ = 0;

  const size_t orig_pos = data_buffer_.position();

  // A description of some key variables in this function:
  //
  // - last_progress_time_: The timestamp of when progress was made in the parser. It's used to
  //                        calculate if we are stuck.
  //
  // - has_new_events_: An optimization to avoid the expensive call to ParseFrames() when
  //                    nothing has changed in the DataStream. Note that we *do* want to call
  //                    ParseFrames() even when there are no new events, if the
  //                    stuck_count_ is high enough and we want to attempt a stream
  //                    recovery.
  //
  // Local variables are intermediate computations to help simplify the code:
  // - keep_processing: Controls the loop iterations. If we hit a gap in the stream events,
  //                    we use keep_processing to indicate that we should make one more iteration
  //                    for the next sequence of contiguous events.
  //
  // - attempt_sync: Indicates that we should attempt to process the stream even if there are no
  //                 new events, because we have hit the threshold to attempt a stream recovery.
  //                 Used for the first iteration only.

  // PostgreSQL has no message IDs, and its requests are matched with responses by their order only.
  // A late request whose response was already dropped would get the response to the next request,
  // and so would all requests after it.
  constexpr bool kIgnoreLateEvents = std::is_same_v<TFrameType, protocols::pgsql::RegularMessage>;

  // We appear to be stuck with an an unparsable sequence of events blocking the head.
  bool attempt_sync = IsSyncRequired();

  bool keep_processing = has_new_events_ || attempt_sync || conn_closed();

  protocols::ParseResult<TKey> parse_result;
  parse_result.state = ParseState::kNeedsMoreData;
  parse_result.end_position = 0;

  size_t frame_bytes = 0;

  while (keep_processing && !data_buffer_.empty()) {
    size_t contiguous_bytes = data_buffer_.Head().size();

    // The parser stopped at next_parse_pos_. If the data no longer starts there, then bytes were
    // dropped in between, whatever the reason was.
    const size_t parse_pos = data_buffer_.position();
    // Not qualified, so that the overloads of the protocol are found.
    using protocols::HandleStreamGap;
    using protocols::UndoStreamGap;
    if (parse_pos < undoable_gap_end_) {
      // Some of the missing bytes arrived. Go on from where the parser was before the gap.
      UndoStreamGap(type, state);
      next_parse_pos_ = undoable_gap_begin_;
      undoable_gap_end_ = 0;
    }
    if (parse_pos != next_parse_pos_) {
      const size_t gap_size = parse_pos > next_parse_pos_ ? parse_pos - next_parse_pos_ : 0;
      const protocols::LateBytes late_bytes = HandleStreamGap(type, state, gap_size);
      if (late_bytes == protocols::LateBytes::kUndoGap) {
        undoable_gap_begin_ = next_parse_pos_;
        undoable_gap_end_ = parse_pos;
      } else {
        undoable_gap_end_ = 0;
      }
      if (late_bytes == protocols::LateBytes::kIgnore) {
        data_buffer_.CloseGap();
      }
    }

    {
      // Not qualified, so that the overload of the protocol is found.
      using protocols::HandleUncapturedRanges;
      HandleUncapturedRanges(type, state, contiguous_bytes,
                             UncapturedRanges(parse_pos, contiguous_bytes));
    }

    // Now parse the raw data.
    parse_result =
        protocols::ParseFrames(type, &data_buffer_, &typed_messages, IsSyncRequired(), state);
    next_parse_pos_ = parse_pos + parse_result.end_position;

    // Tell the protocol which of the new frames have filler among their bytes.
    for (const auto& [stream, positions] : parse_result.frame_positions) {
      if (uncaptured_.empty()) {
        break;
      }
      auto& frames = typed_messages[stream];
      size_t idx = frames.size() - positions.size();
      for (const protocols::StartEndPos& frame_pos : positions) {
        const size_t first = parse_pos + frame_pos.start;
        const size_t last = parse_pos + frame_pos.end;
        if (std::optional<size_t> uncaptured = FirstUncaptured(first, last); uncaptured) {
          // Not qualified, so that the overload of the protocol is found.
          using protocols::HandleUncapturedBytes;
          HandleUncapturedBytes(&frames[idx], uncaptured.value() - first);
        }
        ++idx;
      }
    }
    if (std::string reason = protocols::TakeParserBreakerReason(); !reason.empty()) {
      breaker_reason_ = std::move(reason);
    }
    // Not qualified, so that the overload of the protocol is found.
    using protocols::AwaitsUpgrade;
    if (contiguous_bytes != data_buffer_.size() && !AwaitsUpgrade(type, state)) {
      // We weren't able to submit all bytes, which means we ran into a missing event.
      // Drop all events up to this point, and then try to resume.
      data_buffer_.RemovePrefix(contiguous_bytes);
      data_buffer_.Trim();
      if (kIgnoreLateEvents || parse_result.end_position != contiguous_bytes) {
        // In the second case, the missing events continue a frame whose beginning was just dropped.
        data_buffer_.CloseGap();
      }

      keep_processing = (parse_result.state != ParseState::kEOS);
    } else {
      // We had a contiguous stream, with no missing events, or one whose missing events are for
      // the next protocol to deal with.
      if (parse_pos == undoable_gap_end_ && data_buffer_.HasOpenGap() &&
          parse_result.frame_positions.empty()) {
        // The bytes may be a part of a frame whose beginning is only late.
        unparsed_begin_ = parse_pos;
        unparsed_end_ = parse_pos + parse_result.end_position;
      } else if (parse_result.end_position != 0) {
        // Erase bytes that have been fully processed.
        // If anything was processed at all, reset stuck count.
        data_buffer_.RemovePrefix(parse_result.end_position);
      }

      keep_processing = false;
    }

    for (const auto& [stream, positions] : parse_result.frame_positions) {
      stat_valid_frames_ += positions.size();
    }
    stat_invalid_frames_ += parse_result.invalid_frames;
    stat_raw_data_gaps_ += keep_processing;

    frame_bytes += parse_result.frame_bytes;
  }

  // Check to see if we are blocked on parsing.
  // Note that missing events is handled separately (not considered stuck).
  bool made_progress = data_buffer_.empty() || (data_buffer_.position() != orig_pos);
  if (made_progress) {
    UpdateLastProgressTime();
  }

  if (parse_result.state == ParseState::kEOS) {
    ECHECK(made_progress);
  }

  // If parse state is kInvalid, then no amount of waiting is going to help us.
  // Reset the data right away to potentially unblock.
  if (parse_result.state == ParseState::kInvalid) {
    // Currently, we reset all the data.
    // Alternative is to find the next frame boundary, rather than discarding all data.

    // TODO(oazizi): A dedicated data_buffer_.Flush() implementation would be more efficient.
    if (data_buffer_.HasOpenGap()) {
      unparsed_begin_ = data_buffer_.position();
      unparsed_end_ = unparsed_begin_ + data_buffer_.size();
    } else {
      data_buffer_.RemovePrefix(data_buffer_.size());
    }
    UpdateLastProgressTime();
  }

  // Keep track of "lost" data in prometheus. "lost" data includes any gaps in the data stream as
  // well as data that wasn't able to be successfully parsed.
  ssize_t num_bytes_advanced = data_buffer_.position() - last_processed_pos_;
  if (num_bytes_advanced > 0 && static_cast<size_t>(num_bytes_advanced) > frame_bytes) {
    size_t bytes_lost = num_bytes_advanced - frame_bytes;
    SocketTracerMetrics::GetProtocolMetrics(protocol_, ssl_source_)
        .data_loss_bytes.Increment(bytes_lost);
  }
  last_processed_pos_ = data_buffer_.position();

  last_parse_state_ = parse_result.state;

  while (!uncaptured_.empty() && uncaptured_.front().second <= data_buffer_.position()) {
    uncaptured_.pop_front();
  }

  // has_new_events_ should be false for the next transfer cycle, except for what waits for an
  // upgrade: it is for this protocol after all if the upgrade is refused.
  using protocols::AwaitsUpgrade;
  has_new_events_ = !data_buffer_.empty() && AwaitsUpgrade(type, state);
}

// PROTOCOL_LIST: Requires update on new protocols.
template void DataStream::ProcessBytesToFrames<
    protocols::http::stream_id_t, protocols::http::Message, protocols::http::StateWrapper>(
    message_type_t type, protocols::http::StateWrapper* state);
template void DataStream::ProcessBytesToFrames<protocols::mux::stream_id_t, protocols::mux::Frame,
                                               protocols::NoState>(message_type_t type,
                                                                   protocols::NoState* state);
template void DataStream::ProcessBytesToFrames<
    protocols::mysql::connection_id_t, protocols::mysql::Packet, protocols::mysql::StateWrapper>(
    message_type_t type, protocols::mysql::StateWrapper* state);
template void DataStream::ProcessBytesToFrames<protocols::cass::stream_id_t, protocols::cass::Frame,
                                               protocols::NoState>(message_type_t type,
                                                                   protocols::NoState* state);
template void DataStream::ProcessBytesToFrames<
    protocols::pgsql::connection_id_t, protocols::pgsql::RegularMessage,
    protocols::pgsql::StateWrapper>(message_type_t type, protocols::pgsql::StateWrapper* state);
template void DataStream::ProcessBytesToFrames<protocols::dns::stream_id_t, protocols::dns::Frame,
                                               protocols::NoState>(message_type_t type,
                                                                   protocols::NoState* state);
template void DataStream::ProcessBytesToFrames<protocols::redis::stream_id_t,
                                               protocols::redis::Message, protocols::NoState>(
    message_type_t type, protocols::NoState* state);
template void DataStream::ProcessBytesToFrames<
    protocols::kafka::correlation_id_t, protocols::kafka::Packet, protocols::kafka::StateWrapper>(
    message_type_t type, protocols::kafka::StateWrapper* state);
template void DataStream::ProcessBytesToFrames<protocols::nats::stream_id_t,
                                               protocols::nats::Message, protocols::NoState>(
    message_type_t type, protocols::NoState* state);
template void DataStream::ProcessBytesToFrames<protocols::amqp::channel_id, protocols::amqp::Frame,
                                               protocols::NoState>(message_type_t type,
                                                                   protocols::NoState* state);
template void DataStream::ProcessBytesToFrames<
    protocols::mongodb::stream_id_t, protocols::mongodb::Frame, protocols::mongodb::StateWrapper>(
    message_type_t type, protocols::mongodb::StateWrapper* state);

template void DataStream::ProcessBytesToFrames<protocols::tls::stream_id_t, protocols::tls::Frame,
                                               protocols::NoState>(message_type_t type,
                                                                   protocols::NoState* state);
template void
DataStream::ProcessBytesToFrames<protocols::websocket::stream_id_t, protocols::websocket::Frame,
                                 protocols::websocket::StateWrapper>(
    message_type_t type, protocols::websocket::StateWrapper* state);

void DataStream::Reset() {
  data_buffer_.Reset();
  has_new_events_ = false;
  UpdateLastProgressTime();

  frames_ = std::monostate();
}

}  // namespace stirling
}  // namespace px
