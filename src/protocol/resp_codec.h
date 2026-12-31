#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "common/safety_annotations.h"

namespace protocol {

enum class ParseStatus : std::uint8_t { kOk, kNeedMore, kError };

struct ParseLimits {
  std::size_t max_bulk_bytes = std::size_t{64} * 1024 * 1024;
  std::size_t max_array_elements = 1024;
};

struct BulkArrayResult {
  ParseStatus status = ParseStatus::kError;
  std::size_t consumed = 0;
  const char* error = "";
};

enum class FastCommandKind : std::uint8_t { kNone, kGet, kSet };

struct FastCommand {
  FastCommandKind kind = FastCommandKind::kNone;
  std::string_view key;
  std::string_view value;
};

// Unpacks one top-level RESP array of bulk strings into zero-copy views backed
// by `input`.
BulkArrayResult UnpackBulkArray(std::string_view input, std::vector<std::string_view>* out,
                                ParseLimits limits);

class RespCodec {
 public:
  using AcceptFn = bool (*)(std::string_view, std::size_t);

  explicit RespCodec(std::size_t max_stream_bytes = std::size_t{64} * 1024 * 1024,
                     std::size_t max_bulk_bytes = std::size_t{64} * 1024 * 1024,
                     std::size_t max_array_elements = 1024);

  RespCodec(const RespCodec&) = delete;
  RespCodec& operator=(const RespCodec&) = delete;
  RespCodec(RespCodec&&) = delete;
  RespCodec& operator=(RespCodec&&) = delete;

  bool AppendBytes(std::string_view bytes);
  // Prepares writable tail space in the internal stream for zero-copy socket
  // reads (up to `max_stream_bytes_` minus unread bytes). Returns an empty span
  // and sets a protocol error when the stream limit is already full.
  std::span<char> PrepareReadBuffer(std::size_t desired_bytes) CACHE_LIFETIMEBOUND;
  // Commits `bytes_read` bytes written into the buffer returned by
  // PrepareReadBuffer().
  void CommitReadBytes(std::size_t bytes_read) noexcept;
  // Fast inline parser for fixed-shape GET (`*2\r\n$3\r\nGET\r\n...`) and
  // plain 3-arg SET (`*3\r\n$3\r\nSET\r\n...`). Returns kNone without advancing
  // on any non-matching, partial, or malformed input so callers can fall back to
  // NextCommandViews() with identical error semantics.
  FastCommand TryNextFastCommand() CACHE_LIFETIMEBOUND;
  // Parses one command into zero-copy views backed by the codec's internal stream.
  // Optional `accept` runs once the first element arrives, before sizing `args_out`.
  // Views remain valid until the next AppendBytes(), PrepareReadBuffer(),
  // or Compact() call.
  bool NextCommandViews(std::vector<std::string_view>* args_out, AcceptFn accept = nullptr);
  void Compact();
  bool HasProtocolError() const { return protocol_error_; }
  const std::string& ProtocolError() const CACHE_LIFETIMEBOUND { return protocol_error_text_; }
  std::size_t BufferedBytes() const { return stream_size_ - read_offset_; }

 private:
  void ResetOrCompactForWrite(std::size_t needed_tail);
  void GrowBuffer(std::size_t min_capacity);

  std::unique_ptr<char[]> stream_;
  std::size_t stream_size_ = 0;
  std::size_t stream_cap_ = 0;
  std::size_t read_offset_ = 0;
  ParseLimits limits_;
  std::size_t max_stream_bytes_;
  bool protocol_error_ = false;
  std::string protocol_error_text_;
};

void AppendSimpleStringFast(std::string_view value, std::string* out);
void AppendIntegerFast(std::int64_t value, std::string* out);
void AppendArrayHeaderFast(std::size_t count, std::string* out);
void AppendBulkStringFast(std::string_view value, std::string* out);
void AppendNullBulkFast(std::string* out);
void AppendErrorFast(std::string_view value, std::string* out);
void AppendOkRun(std::size_t count, std::string* out);

}  // namespace protocol
