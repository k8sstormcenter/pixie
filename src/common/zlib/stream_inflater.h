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

#pragma once

#include <memory>
#include <string>
#include <string_view>

#include "src/common/base/base.h"

struct z_stream_s;

namespace px {
namespace zlib {

/**
 * Inflates a deflate stream that arrives in pieces, and keeps the state of the stream from one
 * piece to the next.
 */
class StreamInflater : public NotCopyMoveable {
 public:
  enum class Format {
    // A deflate stream without a header and without a checksum (RFC 1951).
    kRaw,
    // A deflate stream in the zlib format (RFC 1950).
    kZlib,
    // A deflate stream in the gzip format (RFC 1952).
    kGzip,
  };

  /**
   * @param format The format of the stream.
   * @param dictionary The dictionary of a stream in the zlib format that was deflated with one.
   */
  explicit StreamInflater(Format format, std::string_view dictionary = {});
  ~StreamInflater();

  /**
   * Inflates the next piece of the stream.
   *
   * @param in The piece.
   * @param max_size The largest size that the piece may inflate to.
   * @param room The number of bytes of the result that are appended to out. The rest of the result
   *        is dropped, but still becomes part of the state of the stream.
   * @param out Where the result goes.
   * @return The size that the piece inflated to. An error if the piece does not continue the
   *         stream, if it goes on after the end of the stream, or if it inflates to more than
   *         max_size. After an error, no piece is inflated until Reset() is called.
   */
  StatusOr<size_t> Inflate(std::string_view in, size_t max_size, size_t room, std::string* out);

  /**
   * The size that the last piece inflated to, also if it could not be inflated in full. This is
   * what inflating it cost.
   */
  size_t last_size() const { return last_size_; }

  /**
   * Whether the stream came to its end. A stream in the zlib or in the gzip format says where it
   * ends, and no piece is inflated after that until Reset() is called. A raw stream has no end.
   */
  bool ended() const { return ended_; }

  /**
   * Starts a new stream.
   */
  void Reset();

 private:
  Status Fail(std::string_view reason);

  const Format format_;
  const std::string dictionary_;
  std::unique_ptr<z_stream_s> stream_;
  // Whether the next piece can be inflated.
  bool ok_ = false;
  bool ended_ = false;
  size_t last_size_ = 0;
};

}  // namespace zlib
}  // namespace px
