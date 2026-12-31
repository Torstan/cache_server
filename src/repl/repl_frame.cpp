#include "repl/repl_frame.h"

#include <array>
#include <limits>
#include <utility>

#include "common/parse_utils.h"
#include "protocol/resp_codec.h"

namespace repl {
namespace {

void PackPositions(const std::vector<std::pair<std::size_t, std::uint64_t>>& slots,
                   std::string* out) {
  PackUintBulk(slots.size(), out);
  for (const auto& [slot, seq] : slots) {
    PackUintBulk(slot, out);
    PackUintBulk(seq, out);
  }
}

bool ParseSlot(std::string_view text, std::size_t* out) {
  std::uint64_t slot = 0;
  if (!common::ParseUint64(text, &slot) || !std::in_range<std::size_t>(slot)) {
    return false;
  }
  *out = static_cast<std::size_t>(slot);
  return true;
}

bool ParsePositions(std::span<const std::string_view> args, std::size_t start,
                    std::vector<std::pair<std::size_t, std::uint64_t>>* out) {
  std::uint64_t count = 0;
  if (start >= args.size() || !common::ParseUint64(args[start], &count) ||
      (args.size() - start - 1) % 2 != 0 || count != (args.size() - start - 1) / 2) {
    return false;
  }
  out->reserve(static_cast<std::size_t>(count));
  for (std::size_t i = start + 1; i < args.size(); i += 2) {
    std::size_t slot = 0;
    std::uint64_t seq = 0;
    if (!ParseSlot(args[i], &slot) || !common::ParseUint64(args[i + 1], &seq)) {
      return false;
    }
    out->emplace_back(slot, seq);
  }
  return true;
}

}  // namespace

bool IsReplCommand(std::span<const std::string_view> args) noexcept {
  return !args.empty() && common::EqualsIgnoreCaseAscii(args[0], "CACHE.REPL");
}

void PackUintBulk(std::uint64_t value, std::string* out) {
  std::array<char, 32> buf{};
  protocol::AppendBulkStringFast(common::FormatUint64ToBuffer(value, buf), out);
}

Frame Frame::Hello(std::string replica_id, std::uint64_t proto_version,
                   std::string previous_session_id,
                   std::vector<std::pair<std::size_t, std::uint64_t>> slots) {
  return Frame{.subcmd = Subcmd::kHello,
               .replica_id = std::move(replica_id),
               .session_id = std::move(previous_session_id),
               .proto_version = proto_version,
               .slot_positions = std::move(slots)};
}

Frame Frame::Snapshot(std::string session, std::size_t slot, std::uint64_t seq,
                      std::string payload) {
  return Frame{.subcmd = Subcmd::kSnapshot,
               .session_id = std::move(session),
               .slot_id = slot,
               .base_seq = seq,
               .snapshot_payload = std::move(payload)};
}

Frame Frame::Log(std::string session, std::size_t slot, cache::BinlogRecord record) {
  return Frame{.subcmd = Subcmd::kLog,
               .session_id = std::move(session),
               .slot_id = slot,
               .record = std::move(record)};
}

Frame Frame::Begin(std::string session, bool reset) {
  return Frame{.subcmd = Subcmd::kBegin, .session_id = std::move(session), .reset = reset};
}

Frame Frame::Done(std::string session, std::vector<std::pair<std::size_t, std::uint64_t>> slots) {
  return Frame{.subcmd = Subcmd::kDone,
               .session_id = std::move(session),
               .slot_positions = std::move(slots)};
}

std::string EncodeFrame(const Frame& frame) {
  std::string out;
  auto header = [&](std::size_t count, std::string_view subcmd) {
    protocol::AppendArrayHeaderFast(count, &out);
    protocol::AppendBulkStringFast("CACHE.REPL", &out);
    protocol::AppendBulkStringFast(subcmd, &out);
  };
  switch (frame.subcmd) {
    case Subcmd::kHello:
      header(6 + frame.slot_positions.size() * 2, "HELLO");
      protocol::AppendBulkStringFast(frame.replica_id, &out);
      PackUintBulk(frame.proto_version, &out);
      protocol::AppendBulkStringFast(frame.session_id, &out);
      PackPositions(frame.slot_positions, &out);
      break;
    case Subcmd::kSnapshot:
      header(6, "SNAPSHOT");
      protocol::AppendBulkStringFast(frame.session_id, &out);
      PackUintBulk(frame.slot_id, &out);
      PackUintBulk(frame.base_seq, &out);
      protocol::AppendBulkStringFast(frame.snapshot_payload, &out);
      break;
    case Subcmd::kLog:
      header(8 + frame.record.args.size(), "LOG");
      protocol::AppendBulkStringFast(frame.session_id, &out);
      PackUintBulk(frame.slot_id, &out);
      PackUintBulk(frame.record.seq, &out);
      PackUintBulk(frame.record.written_at_us, &out);
      PackUintBulk(frame.record.deadline_us, &out);
      PackUintBulk(frame.record.args.size(), &out);
      for (const auto& arg : frame.record.args) protocol::AppendBulkStringFast(arg, &out);
      break;
    case Subcmd::kBegin:
      header(4, "BEGIN");
      protocol::AppendBulkStringFast(frame.session_id, &out);
      protocol::AppendBulkStringFast(frame.reset ? "1" : "0", &out);
      break;
    case Subcmd::kDone:
      header(4 + frame.slot_positions.size() * 2, "DONE");
      protocol::AppendBulkStringFast(frame.session_id, &out);
      PackPositions(frame.slot_positions, &out);
      break;
  }
  return out;
}

std::optional<Frame> DecodeFrame(std::span<const std::string_view> args) {
  if (args.size() < 3 || args[0] != "CACHE.REPL") return std::nullopt;
  Frame frame;
  if (args[1] == "HELLO") {
    if (args.size() < 6 || args[2].empty() || !common::ParseUint64(args[3], &frame.proto_version) ||
        frame.proto_version != kProtocolVersion ||
        !ParsePositions(args, 5, &frame.slot_positions)) {
      return std::nullopt;
    }
    frame.subcmd = Subcmd::kHello;
    frame.replica_id = std::string(args[2]);
    frame.session_id = std::string(args[4]);
    return frame;
  }
  frame.session_id = std::string(args[2]);
  if (args[1] == "SNAPSHOT") {
    if (args.size() != 6 || !ParseSlot(args[3], &frame.slot_id) ||
        !common::ParseUint64(args[4], &frame.base_seq)) {
      return std::nullopt;
    }
    frame.subcmd = Subcmd::kSnapshot;
    frame.snapshot_payload = std::string(args[5]);
  } else if (args[1] == "LOG") {
    std::uint64_t count = 0;
    if (args.size() < 8 || !ParseSlot(args[3], &frame.slot_id) ||
        !common::ParseUint64(args[4], &frame.record.seq) ||
        !common::ParseUint64(args[5], &frame.record.written_at_us) ||
        !common::ParseUint64(args[6], &frame.record.deadline_us) ||
        !common::ParseUint64(args[7], &count) || count != args.size() - 8) {
      return std::nullopt;
    }
    frame.subcmd = Subcmd::kLog;
    frame.record.args.reserve(args.size() - 8);
    for (std::size_t i = 8; i < args.size(); ++i) frame.record.args.emplace_back(args[i]);
  } else if (args[1] == "BEGIN") {
    if (args.size() != 4 || (args[3] != "0" && args[3] != "1") || args[2].empty()) {
      return std::nullopt;
    }
    frame.subcmd = Subcmd::kBegin;
    frame.reset = args[3] == "1";
  } else if (args[1] == "DONE") {
    frame.subcmd = Subcmd::kDone;
    if (!ParsePositions(args, 3, &frame.slot_positions)) return std::nullopt;
  } else {
    return std::nullopt;
  }
  return frame;
}

std::optional<Frame> DecodeFrame(std::string_view wire) {
  std::vector<std::string_view> args;
  const auto parsed =
      protocol::UnpackBulkArray(wire, &args,
                                redis::RespLimits{.max_bulk_bytes = wire.size(),
                                                  .max_array_elements = kMaxReplWireElements,
                                                  .max_depth = 1});
  if (parsed.status != redis::RespStatus::kOk || parsed.consumed != wire.size()) {
    return std::nullopt;
  }
  return DecodeFrame(args);
}

}  // namespace repl
