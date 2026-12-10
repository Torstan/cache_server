#include "protocol/resp_codec.h"

#include <cstring>
#include <limits>

#include "common/parse_utils.h"

namespace protocol {
namespace {

constexpr std::size_t kMaxRetainedStreamBytes = 64 * 1024;

const char* FindLf(const char* begin, const char* end) noexcept {
  return static_cast<const char*>(
      std::memchr(begin, '\n', static_cast<std::size_t>(end - begin)));
}

redis::RespStatus ParseBulkElement(std::string_view input, std::size_t pos,
                                   std::size_t max_bulk_bytes,
                                   std::string_view* text_out,
                                   std::size_t* next_pos_out,
                                   const char** error_out) noexcept {
  if (pos >= input.size()) return redis::RespStatus::kNeedMore;
  if (input[pos] != '$') {
    *error_out = "expected RESP array of bulk strings";
    return redis::RespStatus::kError;
  }
  const char* data = input.data();
  const char* end = data + input.size();
  const char* lf = FindLf(data + pos + 1, end);
  if (lf == nullptr) return redis::RespStatus::kNeedMore;
  const std::size_t lf_idx = static_cast<std::size_t>(lf - data);
  if (lf_idx < pos + 2 || data[lf_idx - 1] != '\r') {
    *error_out = "expected CRLF";
    return redis::RespStatus::kError;
  }
  const std::string_view len_str(data + pos + 1, lf_idx - (pos + 1) - 1);
  if (len_str == "-1") {
    *error_out = "expected RESP array of bulk strings";
    return redis::RespStatus::kError;
  }
  std::uint64_t bulk_len = 0;
  if (!common::ParseUint64(len_str, &bulk_len) ||
      bulk_len > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
    *error_out = "invalid bulk length";
    return redis::RespStatus::kError;
  }
  if (bulk_len > max_bulk_bytes) {
    *error_out = "bulk length limit";
    return redis::RespStatus::kError;
  }
  const std::size_t body = lf_idx + 1;
  const std::size_t avail = input.size() - body;
  if (bulk_len > avail || avail - static_cast<std::size_t>(bulk_len) < 2) {
    return redis::RespStatus::kNeedMore;
  }
  const std::size_t trailer = body + static_cast<std::size_t>(bulk_len);
  if (data[trailer] != '\r' || data[trailer + 1] != '\n') {
    *error_out = "invalid bulk trailer";
    return redis::RespStatus::kError;
  }
  *text_out = std::string_view(data + body, static_cast<std::size_t>(bulk_len));
  *next_pos_out = trailer + 2;
  return redis::RespStatus::kOk;
}

template <typename OnSize, typename OnElement>
redis::RespStatus ParseFlatBulkArray(
    std::string_view input, redis::RespLimits limits,
    const std::function<bool(std::string_view, std::size_t)>& accept,
    OnSize&& on_size, OnElement&& on_element, std::size_t* consumed_out,
    std::size_t* count_out, const char** error_out) {
  *consumed_out = 0;
  *count_out = 0;
  *error_out = "";
  if (input.empty()) return redis::RespStatus::kNeedMore;
  if (input[0] != '*') {
    *error_out = "invalid command array length";
    return redis::RespStatus::kError;
  }
  const char* data = input.data();
  const char* end = data + input.size();
  const char* lf = FindLf(data + 1, end);
  if (lf == nullptr) return redis::RespStatus::kNeedMore;
  const std::size_t lf_idx = static_cast<std::size_t>(lf - data);
  if (lf_idx < 2 || data[lf_idx - 1] != '\r') {
    *error_out = "expected CRLF";
    return redis::RespStatus::kError;
  }
  std::uint64_t count = 0;
  if (!common::ParseUint64(std::string_view(data + 1, lf_idx - 2), &count) ||
      count > limits.max_array_elements) {
    *error_out = "invalid command array length";
    return redis::RespStatus::kError;
  }
  std::size_t pos = lf_idx + 1;
  if (count == 0) {
    on_size(0);
    *consumed_out = pos;
    *count_out = 0;
    return redis::RespStatus::kOk;
  }

  std::string_view first;
  std::size_t next_pos = pos;
  const redis::RespStatus first_st = ParseBulkElement(
      input, pos, limits.max_bulk_bytes, &first, &next_pos, error_out);
  if (first_st != redis::RespStatus::kOk) return first_st;
  if (accept && !accept(first, static_cast<std::size_t>(count))) {
    *error_out = "command array length or name rejected";
    return redis::RespStatus::kError;
  }
  pos = next_pos;

  // Each remaining bulk string requires at least "$0\r\n\r\n" (6 bytes).
  // Avoid allocating for a large declared array before its payload arrives,
  // while still parsing small arrays immediately so short invalid trailing
  // elements (e.g. "$-1\r\n", ":1\r\n") return kError instead of kNeedMore.
  if (count > 16 && count - 1 > (input.size() - pos) / 6) {
    return redis::RespStatus::kNeedMore;
  }

  const std::size_t elem_count = static_cast<std::size_t>(count);
  on_size(elem_count);
  on_element(0, first);
  for (std::size_t i = 1; i < elem_count; ++i) {
    std::string_view elem;
    const redis::RespStatus st = ParseBulkElement(
        input, pos, limits.max_bulk_bytes, &elem, &next_pos, error_out);
    if (st != redis::RespStatus::kOk) return st;
    on_element(i, elem);
    pos = next_pos;
  }
  *consumed_out = pos;
  *count_out = elem_count;
  return redis::RespStatus::kOk;
}

}  // namespace

BulkArrayResult UnpackBulkArray(
    std::string_view input, std::vector<redis::RespValue>* scratch,
    redis::RespLimits limits,
    const std::function<bool(std::string_view, std::size_t)>& accept) {
  std::size_t consumed = 0;
  std::size_t count = 0;
  const char* error = "";
  const redis::RespStatus st = ParseFlatBulkArray(
      input, limits, accept,
      [scratch](std::size_t n) { scratch->resize(n); },
      [scratch](std::size_t i, std::string_view text) {
        redis::RespValue& slot = (*scratch)[i];
        slot.type = redis::RespType::kBulkString;
        slot.text = text;
        slot.integer = 0;
        slot.elements = nullptr;
        slot.element_count = 0;
      },
      &consumed, &count, &error);
  if (st != redis::RespStatus::kOk) {
    return {st, 0, nullptr, 0, error};
  }
  return {redis::RespStatus::kOk, consumed, count > 0 ? scratch->data() : nullptr,
          count, ""};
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
  if (read_offset_ == stream_.size()) {
    stream_.clear();
    read_offset_ = 0;
  } else if (read_offset_ > 0 &&
             (read_offset_ >= kMaxRetainedStreamBytes ||
              bytes.size() > max_stream_bytes_ - stream_.size())) {
    Compact();
  }
  const std::size_t unread = stream_.size() - read_offset_;
  if (bytes.size() > max_stream_bytes_ ||
      unread > max_stream_bytes_ - bytes.size()) {
    protocol_error_ = true;
    protocol_error_text_ = "RESP stream size limit exceeded";
    return false;
  }
  stream_.append(bytes.data(), bytes.size());
  return true;
}

bool RespCodec::NextCommandViews(
    std::vector<std::string_view>* args_out,
    const std::function<bool(std::string_view, std::size_t)>& accept) {
  args_out->clear();
  if (protocol_error_) return false;
  const std::string_view unread(stream_.data() + read_offset_,
                                stream_.size() - read_offset_);
  std::size_t consumed = 0;
  std::size_t count = 0;
  const char* error = "";
  const redis::RespStatus st = ParseFlatBulkArray(
      unread, limits_, accept,
      [args_out](std::size_t n) { args_out->reserve(n); },
      [args_out](std::size_t, std::string_view text) { args_out->push_back(text); },
      &consumed, &count, &error);
  if (st == redis::RespStatus::kNeedMore) {
    args_out->clear();
    return false;
  }
  if (st != redis::RespStatus::kOk) {
    args_out->clear();
    protocol_error_ = true;
    protocol_error_text_ = error;
    return false;
  }
  read_offset_ += consumed;
  return true;
}

void RespCodec::Compact() {
  if (read_offset_ == 0) {
    if (stream_.empty() && stream_.capacity() > kMaxRetainedStreamBytes) {
      std::string().swap(stream_);
    }
    return;
  }
  if (read_offset_ >= stream_.size()) {
    stream_.clear();
    read_offset_ = 0;
    if (stream_.capacity() > kMaxRetainedStreamBytes) {
      std::string().swap(stream_);
    }
    return;
  }
  stream_.erase(0, read_offset_);
  read_offset_ = 0;
}

std::optional<CommandArgs> RespCodec::NextCommand(
    const std::function<bool(std::string_view, std::size_t)>& accept) {
  std::vector<std::string_view> views;
  if (!NextCommandViews(&views, accept)) return std::nullopt;
  CommandArgs command;
  command.args.reserve(views.size());
  for (std::string_view view : views) {
    command.args.emplace_back(view);
  }
  if (read_offset_ == stream_.size() || read_offset_ >= kMaxRetainedStreamBytes) {
    Compact();
  }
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
