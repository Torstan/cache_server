#include "protocol/resp_codec.h"

#include <algorithm>
#include <cstring>
#include <limits>

#include "common/parse_utils.h"

namespace protocol {
namespace {

constexpr std::size_t kMaxRetainedStreamBytes = 64 * 1024;
constexpr char kOkBulk[32 * 5 + 1] =
    "+OK\r\n+OK\r\n+OK\r\n+OK\r\n+OK\r\n+OK\r\n+OK\r\n+OK\r\n"
    "+OK\r\n+OK\r\n+OK\r\n+OK\r\n+OK\r\n+OK\r\n+OK\r\n+OK\r\n"
    "+OK\r\n+OK\r\n+OK\r\n+OK\r\n+OK\r\n+OK\r\n+OK\r\n+OK\r\n"
    "+OK\r\n+OK\r\n+OK\r\n+OK\r\n+OK\r\n+OK\r\n+OK\r\n+OK\r\n";

const char* FastParseBulk(const char* p, const char* end, std::size_t max_bulk_bytes,
                          std::string_view* out) noexcept {
  if (static_cast<std::size_t>(end - p) < 6 || *p != '$') return nullptr;
  ++p;
  if (*p < '0' || *p > '9') return nullptr;
  const std::uint64_t limit = std::min<std::uint64_t>(
      max_bulk_bytes, static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()));
  std::uint64_t len = static_cast<std::uint64_t>(*p++ - '0');
  if (len > limit) return nullptr;
  while (p < end && *p >= '0' && *p <= '9') {
    const std::uint64_t digit = static_cast<std::uint64_t>(*p++ - '0');
    if (digit > limit || len > (limit - digit) / 10) return nullptr;
    len = len * 10 + digit;
  }
  if (static_cast<std::size_t>(end - p) < 2 || p[0] != '\r' || p[1] != '\n') return nullptr;
  p += 2;
  const auto bulk_len = static_cast<std::size_t>(len);
  const std::size_t avail = static_cast<std::size_t>(end - p);
  if (avail < 2 || avail - 2 < bulk_len) return nullptr;
  if (p[bulk_len] != '\r' || p[bulk_len + 1] != '\n') return nullptr;
  *out = std::string_view(p, bulk_len);
  return p + bulk_len + 2;
}

void ReserveGeometric(std::string* out, std::size_t extra) {
  const std::size_t cap = out->capacity();
  if (extra <= cap - out->size()) return;
  const std::size_t needed = out->size() + extra;
  const std::size_t doubled = cap <= std::numeric_limits<std::size_t>::max() / 2 ? cap * 2 : needed;
  out->reserve(std::max(needed, doubled));
}

void AppendPrefixedLineFast(char prefix, std::string_view value, std::string* out) {
  const std::size_t extra = value.size() + 3;
  ReserveGeometric(out, extra);
  const std::size_t old_size = out->size();
  out->resize(old_size + extra);
  char* dst = out->data() + old_size;
  *dst++ = prefix;
  if (!value.empty()) {
    std::memcpy(dst, value.data(), value.size());
    dst += value.size();
  }
  *dst++ = '\r';
  *dst = '\n';
}

redis::RespStatus ReadCrlfLine(std::string_view input, std::size_t start,
                               std::string_view* line_out, std::size_t* next_pos_out,
                               const char** error_out) noexcept {
  const char* data = input.data();
  const char* lf = static_cast<const char*>(std::memchr(data + start, '\n', input.size() - start));
  if (lf == nullptr) return redis::RespStatus::kNeedMore;
  const std::size_t lf_idx = static_cast<std::size_t>(lf - data);
  if (lf_idx < start + 1 || data[lf_idx - 1] != '\r') {
    *error_out = "expected CRLF";
    return redis::RespStatus::kError;
  }
  *line_out = std::string_view(data + start, lf_idx - start - 1);
  *next_pos_out = lf_idx + 1;
  return redis::RespStatus::kOk;
}

redis::RespStatus ParseBulkElement(std::string_view input, std::size_t pos,
                                   std::size_t max_bulk_bytes, std::string_view* text_out,
                                   std::size_t* next_pos_out, const char** error_out) noexcept {
  if (pos >= input.size()) return redis::RespStatus::kNeedMore;
  if (input[pos] != '$') {
    *error_out = "expected RESP array of bulk strings";
    return redis::RespStatus::kError;
  }
  std::string_view len_str;
  std::size_t body = 0;
  if (const auto st = ReadCrlfLine(input, pos + 1, &len_str, &body, error_out);
      st != redis::RespStatus::kOk) {
    return st;
  }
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
  const std::size_t avail = input.size() - body;
  if (bulk_len > avail || avail - static_cast<std::size_t>(bulk_len) < 2) {
    return redis::RespStatus::kNeedMore;
  }
  const std::size_t trailer = body + static_cast<std::size_t>(bulk_len);
  if (input[trailer] != '\r' || input[trailer + 1] != '\n') {
    *error_out = "invalid bulk trailer";
    return redis::RespStatus::kError;
  }
  *text_out = std::string_view(input.data() + body, static_cast<std::size_t>(bulk_len));
  *next_pos_out = trailer + 2;
  return redis::RespStatus::kOk;
}

template <typename Accept>
BulkArrayResult ParseFlatBulkArray(std::string_view input, std::vector<std::string_view>* out,
                                   redis::RespLimits limits, const Accept& accept) {
  out->clear();
  if (input.empty()) return {redis::RespStatus::kNeedMore, 0, ""};
  if (input[0] != '*') {
    return {redis::RespStatus::kError, 0, "invalid command array length"};
  }
  std::string_view count_str;
  std::size_t pos = 0;
  const char* error = "";
  if (const auto st = ReadCrlfLine(input, 1, &count_str, &pos, &error);
      st != redis::RespStatus::kOk) {
    return {st, 0, error};
  }
  std::uint64_t count = 0;
  if (!common::ParseUint64(count_str, &count) || count > limits.max_array_elements) {
    return {redis::RespStatus::kError, 0, "invalid command array length"};
  }
  if (count == 0) return {redis::RespStatus::kOk, pos, ""};

  std::string_view first;
  std::size_t next_pos = pos;
  const redis::RespStatus first_st =
      ParseBulkElement(input, pos, limits.max_bulk_bytes, &first, &next_pos, &error);
  if (first_st != redis::RespStatus::kOk) return {first_st, 0, error};
  if (accept && !accept(first, static_cast<std::size_t>(count))) {
    return {redis::RespStatus::kError, 0, "command array length or name rejected"};
  }
  pos = next_pos;

  // Each remaining bulk string requires at least "$0\r\n\r\n" (6 bytes).
  // Avoid allocating for a large declared array before its payload arrives,
  // while still parsing small arrays immediately so short invalid trailing
  // elements (e.g. "$-1\r\n", ":1\r\n") return kError instead of kNeedMore.
  if (count > 16 && count - 1 > (input.size() - pos) / 6) {
    return {redis::RespStatus::kNeedMore, 0, ""};
  }

  const std::size_t elem_count = static_cast<std::size_t>(count);
  out->reserve(elem_count);
  out->push_back(first);
  for (std::size_t i = 1; i < elem_count; ++i) {
    std::string_view elem;
    const redis::RespStatus st =
        ParseBulkElement(input, pos, limits.max_bulk_bytes, &elem, &next_pos, &error);
    if (st != redis::RespStatus::kOk) {
      out->clear();
      return {st, 0, error};
    }
    out->push_back(elem);
    pos = next_pos;
  }
  return {redis::RespStatus::kOk, pos, ""};
}

}  // namespace

BulkArrayResult UnpackBulkArray(std::string_view input, std::vector<std::string_view>* out,
                                redis::RespLimits limits,
                                const std::function<bool(std::string_view, std::size_t)>& accept) {
  return ParseFlatBulkArray(input, out, limits, accept);
}

RespCodec::RespCodec(std::size_t max_stream_bytes, std::size_t max_bulk_bytes,
                     std::size_t max_array_elements)
    : max_stream_bytes_(max_stream_bytes) {
  limits_.max_bulk_bytes = max_bulk_bytes;
  limits_.max_array_elements = max_array_elements;
  limits_.max_depth = 1;
}

void RespCodec::GrowBuffer(std::size_t min_capacity) {
  const std::size_t doubled =
      stream_cap_ <= max_stream_bytes_ / 2 ? stream_cap_ * 2 : max_stream_bytes_;
  const std::size_t initial = std::min<std::size_t>(4096, max_stream_bytes_);
  std::size_t new_cap = std::max({min_capacity, doubled, initial});
  if (new_cap > max_stream_bytes_) new_cap = max_stream_bytes_;
  // Avoid zero-filling the entire newly grown buffer; only [0, stream_size_)
  // is copied and subsequent writes initialize incoming bytes before commit.
  std::unique_ptr<char[]> next(new char[new_cap]);
  if (stream_size_ > 0) {
    std::memcpy(next.get(), stream_.get(), stream_size_);
  }
  stream_ = std::move(next);
  stream_cap_ = new_cap;
}

void RespCodec::ResetOrCompactForWrite(std::size_t needed_tail) {
  if (read_offset_ == stream_size_) {
    stream_size_ = 0;
    read_offset_ = 0;
  } else if (read_offset_ > 0 && (read_offset_ >= kMaxRetainedStreamBytes ||
                                  needed_tail > stream_cap_ - stream_size_)) {
    Compact();
  }
}

bool RespCodec::AppendBytes(std::string_view bytes) {
  if (protocol_error_) return false;
  const std::size_t unread = stream_size_ - read_offset_;
  if (bytes.size() > max_stream_bytes_ || unread > max_stream_bytes_ - bytes.size()) {
    protocol_error_ = true;
    protocol_error_text_ = "RESP stream size limit exceeded";
    return false;
  }
  if (bytes.empty()) return true;
  ResetOrCompactForWrite(bytes.size());
  if (bytes.size() > stream_cap_ - stream_size_) {
    GrowBuffer(stream_size_ + bytes.size());
  }
  std::memcpy(stream_.get() + stream_size_, bytes.data(), bytes.size());
  stream_size_ += bytes.size();
  return true;
}

bool RespCodec::PrepareReadBuffer(std::size_t desired_bytes, char** out_ptr, std::size_t* out_cap) {
  if (protocol_error_) return false;
  const std::size_t unread = stream_size_ - read_offset_;
  if (unread >= max_stream_bytes_) {
    protocol_error_ = true;
    protocol_error_text_ = "RESP stream size limit exceeded";
    return false;
  }
  const std::size_t remaining = max_stream_bytes_ - unread;
  const std::size_t want = std::min(std::max<std::size_t>(desired_bytes, 1), remaining);
  ResetOrCompactForWrite(want);
  if (want > stream_cap_ - stream_size_) {
    GrowBuffer(stream_size_ + want);
  }
  *out_ptr = stream_.get() + stream_size_;
  *out_cap = std::min(stream_cap_ - stream_size_, remaining);
  return true;
}

void RespCodec::CommitReadBytes(std::size_t bytes_read) noexcept {
  if (bytes_read <= stream_cap_ - stream_size_) {
    stream_size_ += bytes_read;
  }
}

FastCommand RespCodec::TryNextFastCommand() {
  if (protocol_error_ || limits_.max_bulk_bytes < 3) return {};
  const char* base = stream_.get() + read_offset_;
  const char* end = stream_.get() + stream_size_;
  const std::size_t rem = static_cast<std::size_t>(end - base);
  if (rem >= 19 && limits_.max_array_elements >= 2 && std::memcmp(base, "*2\r\n$3\r\n", 8) == 0 &&
      (static_cast<unsigned char>(base[8]) | 0x20U) == 'g' &&
      (static_cast<unsigned char>(base[9]) | 0x20U) == 'e' &&
      (static_cast<unsigned char>(base[10]) | 0x20U) == 't' && base[11] == '\r' &&
      base[12] == '\n') {
    std::string_view key;
    if (const char* next = FastParseBulk(base + 13, end, limits_.max_bulk_bytes, &key);
        next != nullptr) {
      read_offset_ += static_cast<std::size_t>(next - base);
      return {FastCommandKind::kGet, key, {}};
    }
    return {};
  }
  if (rem >= 25 && limits_.max_array_elements >= 3 && std::memcmp(base, "*3\r\n$3\r\n", 8) == 0 &&
      (static_cast<unsigned char>(base[8]) | 0x20U) == 's' &&
      (static_cast<unsigned char>(base[9]) | 0x20U) == 'e' &&
      (static_cast<unsigned char>(base[10]) | 0x20U) == 't' && base[11] == '\r' &&
      base[12] == '\n') {
    std::string_view key;
    std::string_view value;
    const char* next = FastParseBulk(base + 13, end, limits_.max_bulk_bytes, &key);
    if (next != nullptr) next = FastParseBulk(next, end, limits_.max_bulk_bytes, &value);
    if (next != nullptr) {
      read_offset_ += static_cast<std::size_t>(next - base);
      return {FastCommandKind::kSet, key, value};
    }
  }
  return {};
}

bool RespCodec::NextCommandViews(std::vector<std::string_view>* args_out,
                                 const std::function<bool(std::string_view, std::size_t)>& accept) {
  args_out->clear();
  if (protocol_error_) return false;
  const std::string_view unread(stream_.get() + read_offset_, stream_size_ - read_offset_);
  const BulkArrayResult res = ParseFlatBulkArray(unread, args_out, limits_, accept);
  if (res.status == redis::RespStatus::kNeedMore) return false;
  if (res.status != redis::RespStatus::kOk) {
    protocol_error_ = true;
    protocol_error_text_ = res.error;
    return false;
  }
  read_offset_ += res.consumed;
  return true;
}

bool RespCodec::NextCommandViewsFn(std::vector<std::string_view>* args_out, AcceptFn accept) {
  args_out->clear();
  if (protocol_error_) return false;
  const std::string_view unread(stream_.get() + read_offset_, stream_size_ - read_offset_);
  const BulkArrayResult res = ParseFlatBulkArray(unread, args_out, limits_, accept);
  if (res.status == redis::RespStatus::kNeedMore) return false;
  if (res.status != redis::RespStatus::kOk) {
    protocol_error_ = true;
    protocol_error_text_ = res.error;
    return false;
  }
  read_offset_ += res.consumed;
  return true;
}

void RespCodec::Compact() {
  if (read_offset_ >= stream_size_) {
    stream_size_ = 0;
    read_offset_ = 0;
  } else if (read_offset_ > 0) {
    const std::size_t unread = stream_size_ - read_offset_;
    std::memmove(stream_.get(), stream_.get() + read_offset_, unread);
    stream_size_ = unread;
    read_offset_ = 0;
  }
  if (stream_size_ == 0 && stream_cap_ > kMaxRetainedStreamBytes) {
    stream_.reset();
    stream_cap_ = 0;
  }
}

void AppendSimpleStringFast(std::string_view value, std::string* out) {
  AppendPrefixedLineFast('+', value, out);
}

void AppendIntegerFast(std::int64_t value, std::string* out) {
  char buf[32];
  char* end = buf + sizeof(buf);
  char* cur = end;
  *--cur = '\n';
  *--cur = '\r';
  std::uint64_t mag = static_cast<std::uint64_t>(value);
  if (value < 0) mag = std::uint64_t{0} - mag;
  do {
    *--cur = static_cast<char>('0' + (mag % 10));
    mag /= 10;
  } while (mag != 0);
  if (value < 0) *--cur = '-';
  *--cur = ':';
  const std::size_t len = static_cast<std::size_t>(end - cur);
  ReserveGeometric(out, len);
  out->append(cur, len);
}

void AppendArrayHeaderFast(std::size_t count, std::string* out) {
  char buf[32];
  char* end = buf + sizeof(buf);
  char* cur = end;
  *--cur = '\n';
  *--cur = '\r';
  std::size_t n = count;
  do {
    *--cur = static_cast<char>('0' + (n % 10));
    n /= 10;
  } while (n != 0);
  *--cur = '*';
  const std::size_t len = static_cast<std::size_t>(end - cur);
  ReserveGeometric(out, len);
  out->append(cur, len);
}

void AppendBulkStringFast(std::string_view value, std::string* out) {
  const std::size_t len = value.size();
  if (len < 100) {
    const std::size_t hl = len >= 10 ? 5 : 4;
    const std::size_t extra = hl + len + 2;
    ReserveGeometric(out, extra);
    const std::size_t old_size = out->size();
    out->resize(old_size + extra);
    char* w = out->data() + old_size;
    *w++ = '$';
    if (len >= 10) *w++ = static_cast<char>('0' + (len / 10));
    *w++ = static_cast<char>('0' + (len % 10));
    *w++ = '\r';
    *w++ = '\n';
    if (len > 0) {
      std::memcpy(w, value.data(), len);
      w += len;
    }
    *w++ = '\r';
    *w = '\n';
    return;
  }
  char hdr[24];
  char digits[20];
  std::size_t n = len;
  int d = 0;
  do {
    digits[d++] = static_cast<char>('0' + (n % 10));
    n /= 10;
  } while (n > 0);
  int hl = 0;
  hdr[hl++] = '$';
  for (int i = d - 1; i >= 0; --i) hdr[hl++] = digits[i];
  hdr[hl++] = '\r';
  hdr[hl++] = '\n';
  const std::size_t extra = static_cast<std::size_t>(hl) + len + 2;
  ReserveGeometric(out, extra);
  const std::size_t old_size = out->size();
  out->resize(old_size + extra);
  char* w = out->data() + old_size;
  std::memcpy(w, hdr, static_cast<std::size_t>(hl));
  w += hl;
  std::memcpy(w, value.data(), len);
  w += len;
  *w++ = '\r';
  *w = '\n';
}

void AppendNullBulkFast(std::string* out) {
  ReserveGeometric(out, 5);
  out->append("$-1\r\n", 5);
}

void AppendErrorFast(std::string_view value, std::string* out) {
  AppendPrefixedLineFast('-', value, out);
}

void AppendOkRun(std::size_t count, std::string* out) {
  if (count == 0) return;
  if (count <= 32) {
    out->append(kOkBulk, count * 5);
    return;
  }
  ReserveGeometric(out, count * 5);
  while (count >= 32) {
    out->append(kOkBulk, 32 * 5);
    count -= 32;
  }
  if (count > 0) out->append(kOkBulk, count * 5);
}

void PackResponse(const Response& response, std::string* out) {
  switch (response.type) {
    case ResponseType::kSimpleString:
      AppendSimpleStringFast(response.text, out);
      break;
    case ResponseType::kError:
      AppendErrorFast(response.text, out);
      break;
    case ResponseType::kInteger:
      AppendIntegerFast(response.integer, out);
      break;
    case ResponseType::kBulkString:
      AppendBulkStringFast(response.text, out);
      break;
    case ResponseType::kNullBulkString:
      AppendNullBulkFast(out);
      break;
    case ResponseType::kArray:
      redis::PackArrayHeader(response.elements.size(), out);
      for (const Response& element : response.elements) PackResponse(element, out);
      break;
  }
}

}  // namespace protocol
