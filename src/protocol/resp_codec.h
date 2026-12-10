#pragma once

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "protocol/response.h"
#include "redis/resp.h"

namespace protocol {

struct CommandArgs {
  std::vector<std::string> args;
};

struct BulkArrayResult {
  redis::RespStatus status = redis::RespStatus::kError;
  std::size_t consumed = 0;
  const redis::RespValue* elements = nullptr;
  std::size_t count = 0;
  const char* error = "";
};

// Unpacks one top-level RESP array of bulk strings into zero-copy views backed
// by `input` and `scratch`. Optional `accept` runs once the first element
// arrives, before sizing `scratch` to the full array.
BulkArrayResult UnpackBulkArray(
    std::string_view input, std::vector<redis::RespValue>* scratch,
    redis::RespLimits limits,
    const std::function<bool(std::string_view, std::size_t)>& accept = {});

class RespCodec {
 public:
  explicit RespCodec(std::size_t max_stream_bytes = 64 * 1024 * 1024,
                     std::size_t max_bulk_bytes = 64 * 1024 * 1024,
                     std::size_t max_array_elements = 1024);

  bool AppendBytes(std::string_view bytes);
  std::optional<CommandArgs> NextCommand(
      const std::function<bool(std::string_view, std::size_t)>& accept = {});
  bool HasProtocolError() const { return protocol_error_; }
  const std::string& ProtocolError() const { return protocol_error_text_; }
  std::size_t BufferedBytes() const { return stream_.size(); }

 private:
  std::string stream_;
  std::vector<redis::RespValue> scratch_;
  redis::RespLimits limits_;
  std::size_t max_stream_bytes_;
  bool protocol_error_ = false;
  std::string protocol_error_text_;
};

void PackResponse(const Response& response, std::string* out);

}  // namespace protocol
