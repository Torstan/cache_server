#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace protocol {

enum class ResponseType : std::uint8_t {
  kSimpleString,
  kError,
  kInteger,
  kBulkString,
  kNullBulkString,
  kArray,
};

struct Response {
  ResponseType type = ResponseType::kNullBulkString;
  std::string text;
  std::int64_t integer = 0;
  std::vector<Response> elements;

  static Response SimpleString(std::string value) {
    return {ResponseType::kSimpleString, std::move(value), 0, {}};
  }
  static Response Error(std::string value) {
    return {ResponseType::kError, std::move(value), 0, {}};
  }
  static Response Integer(std::int64_t value) { return {ResponseType::kInteger, {}, value, {}}; }
  static Response BulkString(std::string value) {
    return {ResponseType::kBulkString, std::move(value), 0, {}};
  }
  static Response BulkString(const char* value) { return BulkString(std::string_view(value)); }
  static Response BulkString(std::string_view value) {
    return {ResponseType::kBulkString, std::string(value), 0, {}};
  }
  static Response NullBulk() { return {}; }
  static Response Array(std::vector<Response> values) {
    return {ResponseType::kArray, {}, 0, std::move(values)};
  }
};

}  // namespace protocol
