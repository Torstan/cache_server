#include "protocol/resp_codec.h"

#include "common/parse_utils.h"

namespace protocol {

BulkArrayResult UnpackBulkArray(
    std::string_view input, std::vector<redis::RespValue>* scratch,
    redis::RespLimits limits,
    const std::function<bool(std::string_view, std::size_t)>& accept) {
  if (input.empty()) return {redis::RespStatus::kNeedMore};
  if (input[0] != '*') {
    return {redis::RespStatus::kError, 0, nullptr, 0, "invalid command array length"};
  }
  const std::size_t lf = input.find('\n');
  if (lf == std::string_view::npos) return {redis::RespStatus::kNeedMore};
  if (lf < 2 || input[lf - 1] != '\r') {
    return {redis::RespStatus::kError, 0, nullptr, 0, "expected CRLF"};
  }
  std::uint64_t count = 0;
  if (!common::ParseUint64(input.substr(1, lf - 2), &count) ||
      count > limits.max_array_elements) {
    return {redis::RespStatus::kError, 0, nullptr, 0, "invalid command array length"};
  }
  const std::size_t body = lf + 1;
  if (accept && count > 0) {
    redis::RespValue name;
    const auto parsed = redis::UnpackOne(input.substr(body), &name, 1, limits);
    if (parsed.status == redis::RespStatus::kNeedMore) return {redis::RespStatus::kNeedMore};
    if (parsed.status != redis::RespStatus::kOk ||
        name.type != redis::RespType::kBulkString ||
        !accept(name.text, static_cast<std::size_t>(count))) {
      return {redis::RespStatus::kError, 0, nullptr, 0, "command array length or name rejected"};
    }
  }
  // Each bulk string requires at least "$0\r\n\r\n". Do not allocate for a
  // large declared array before its contents arrive.
  if (count > (input.size() - body) / 6) return {redis::RespStatus::kNeedMore};
  scratch->resize(static_cast<std::size_t>(count) + 1);
  const redis::RespResult res =
      redis::UnpackOne(input, scratch->data(), scratch->size(), limits);
  if (res.status == redis::RespStatus::kNeedMore) return {redis::RespStatus::kNeedMore};
  if (res.status != redis::RespStatus::kOk || res.value == nullptr) {
    const char* err =
        (res.error && res.error[0] != '\0') ? res.error : "RESP protocol error";
    return {redis::RespStatus::kError, 0, nullptr, 0, err};
  }
  if (res.value->type != redis::RespType::kArray) {
    return {redis::RespStatus::kError, 0, nullptr, 0, "expected RESP array of bulk strings"};
  }
  for (std::size_t i = 0; i < res.value->element_count; ++i) {
    if (res.value->elements[i].type != redis::RespType::kBulkString) {
      return {redis::RespStatus::kError, 0, nullptr, 0, "expected RESP array of bulk strings"};
    }
  }
  return {redis::RespStatus::kOk, res.consumed, res.value->elements,
          res.value->element_count, ""};
}

RespCodec::RespCodec(std::size_t max_stream_bytes, std::size_t max_bulk_bytes,
                     std::size_t max_array_elements)
    : max_stream_bytes_(max_stream_bytes) {
  limits_.max_bulk_bytes = max_bulk_bytes;
  limits_.max_array_elements = max_array_elements;
  limits_.max_depth = 1;
}

bool RespCodec::AppendBytes(std::string_view bytes) {
  if (protocol_error_) return false;
  if (bytes.size() > max_stream_bytes_ ||
      stream_.size() > max_stream_bytes_ - bytes.size()) {
    protocol_error_ = true;
    protocol_error_text_ = "RESP stream size limit exceeded";
    return false;
  }
  stream_.append(bytes.data(), bytes.size());
  return true;
}

std::optional<CommandArgs> RespCodec::NextCommand(
    const std::function<bool(std::string_view, std::size_t)>& accept) {
  if (protocol_error_) return std::nullopt;
  const BulkArrayResult parsed = UnpackBulkArray(stream_, &scratch_, limits_, accept);
  if (parsed.status == redis::RespStatus::kNeedMore) return std::nullopt;
  if (parsed.status != redis::RespStatus::kOk) {
    protocol_error_ = true;
    protocol_error_text_ = parsed.error;
    return std::nullopt;
  }
  CommandArgs command;
  command.args.reserve(parsed.count);
  for (std::size_t i = 0; i < parsed.count; ++i) {
    command.args.emplace_back(parsed.elements[i].text);
  }
  stream_.erase(0, parsed.consumed);
  return command;
}

void PackResponse(const Response& response, std::string* out) {
  switch (response.type) {
    case ResponseType::kSimpleString:
      redis::PackSimpleString(response.text, out);
      break;
    case ResponseType::kError:
      redis::PackError(response.text, out);
      break;
    case ResponseType::kInteger:
      redis::PackInteger(response.integer, out);
      break;
    case ResponseType::kBulkString:
      redis::PackBulkString(response.text, out);
      break;
    case ResponseType::kNullBulkString:
      redis::PackNullBulkString(out);
      break;
    case ResponseType::kArray:
      redis::PackArrayHeader(response.elements.size(), out);
      for (const Response& element : response.elements) PackResponse(element, out);
      break;
  }
}

}  // namespace protocol
