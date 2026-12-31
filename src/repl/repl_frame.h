#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cache/binlog.h"

namespace repl {

inline constexpr std::uint64_t kProtocolVersion = 2;
inline constexpr std::size_t kMaxReplStreamBytes = std::size_t{256} * 1024 * 1024;
inline constexpr std::size_t kMaxReplWireElements = kMaxReplStreamBytes / 6;
inline constexpr std::size_t kMasterHelloMaxArrayElements = 1'000'000;
enum class Subcmd : std::uint8_t { kHello, kSnapshot, kLog, kBegin, kDone };

struct Frame {
  Subcmd subcmd = Subcmd::kHello;
  std::string replica_id{};
  std::string session_id{};
  std::uint64_t proto_version = kProtocolVersion;
  bool reset = false;
  std::size_t slot_id = 0;
  std::uint64_t base_seq = 0;
  std::string snapshot_payload{};
  cache::BinlogRecord record{};
  std::vector<std::pair<std::size_t, std::uint64_t>> slot_positions{};

  static Frame Hello(std::string replica_id, std::uint64_t proto_version,
                     std::string previous_session_id,
                     std::vector<std::pair<std::size_t, std::uint64_t>> slots);
  static Frame Snapshot(std::string session_id, std::size_t slot_id, std::uint64_t base_seq,
                        std::string payload);
  static Frame Log(std::string session_id, std::size_t slot_id, cache::BinlogRecord record);
  static Frame Begin(std::string session_id, bool reset);
  static Frame Done(std::string session_id,
                    std::vector<std::pair<std::size_t, std::uint64_t>> slots);
};

bool IsReplCommand(std::span<const std::string_view> args) noexcept;
void PackUintBulk(std::uint64_t value, std::string* out);
std::string EncodeFrame(const Frame& frame);
std::optional<Frame> DecodeFrame(std::string_view wire);
std::optional<Frame> DecodeFrame(std::span<const std::string_view> args);

}  // namespace repl
