#include "repl/repl_frame.h"

#include <charconv>
#include <limits>
#include <utility>

#include "common/parse_utils.h"
#include "protocol/resp_codec.h"
#include "redis/resp.h"

namespace repl {
namespace {

constexpr std::size_t kMaxFrameElements = 1'000'000;

void PackUint(std::uint64_t value, std::string* out) {
  char buf[32];
  auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), value);
  (void)ec;
  redis::PackBulkString(std::string_view(buf, static_cast<std::size_t>(ptr - buf)), out);
}

void PackPositions(const std::vector<std::pair<std::size_t, std::uint64_t>>& slots,
                   std::string* out) {
  PackUint(slots.size(), out);
  for (const auto& [slot, seq] : slots) {
    PackUint(slot, out);
    PackUint(seq, out);
  }
}

bool ParsePositions(const std::vector<std::string>& args, std::size_t start,
                    std::vector<std::pair<std::size_t, std::uint64_t>>* out) {
  std::uint64_t count = 0;
  if (start >= args.size() || !common::ParseUint64(args[start], &count) ||
      (args.size() - start - 1) % 2 != 0 ||
      count != (args.size() - start - 1) / 2) {
    return false;
  }
  out->reserve(static_cast<std::size_t>(count));
  for (std::size_t i = start + 1; i < args.size(); i += 2) {
    std::uint64_t slot = 0, seq = 0;
    if (!common::ParseUint64(args[i], &slot) ||
        !common::ParseUint64(args[i + 1], &seq) ||
        slot > std::numeric_limits<std::size_t>::max()) {
      return false;
    }
    out->emplace_back(static_cast<std::size_t>(slot), seq);
  }
  return true;
}

}  // namespace

Frame Frame::Hello(std::string replica_id, std::uint64_t proto_version,
                   std::string previous_session_id,
                   std::vector<std::pair<std::size_t, std::uint64_t>> slots) {
  Frame frame;
  frame.subcmd = Subcmd::kHello;
  frame.replica_id = std::move(replica_id);
  frame.proto_version = proto_version;
  frame.session_id = std::move(previous_session_id);
  frame.slot_positions = std::move(slots);
  return frame;
}

Frame Frame::Snapshot(std::string session, std::size_t slot, std::uint64_t seq,
                      std::string payload) {
  Frame frame;
  frame.subcmd = Subcmd::kSnapshot;
  frame.session_id = std::move(session);
  frame.slot_id = slot;
  frame.base_seq = seq;
  frame.snapshot_payload = std::move(payload);
  return frame;
}

Frame Frame::Log(std::string session, std::size_t slot, cache::BinlogRecord record) {
  Frame frame;
  frame.subcmd = Subcmd::kLog;
  frame.session_id = std::move(session);
  frame.slot_id = slot;
  frame.record = std::move(record);
  return frame;
}

Frame Frame::Begin(std::string session, bool reset) {
  Frame frame;
  frame.subcmd = Subcmd::kBegin;
  frame.session_id = std::move(session);
  frame.reset = reset;
  return frame;
}

Frame Frame::Done(std::string session,
                  std::vector<std::pair<std::size_t, std::uint64_t>> slots) {
  Frame frame;
  frame.subcmd = Subcmd::kDone;
  frame.session_id = std::move(session);
  frame.slot_positions = std::move(slots);
  return frame;
}

std::string EncodeFrame(const Frame& frame) {
  std::string out;
  auto header = [&](std::size_t count, std::string_view subcmd) {
    redis::PackArrayHeader(count, &out);
    redis::PackBulkString("CACHE.REPL", &out);
    redis::PackBulkString(subcmd, &out);
  };
  switch (frame.subcmd) {
    case Subcmd::kHello:
      header(6 + frame.slot_positions.size() * 2, "HELLO");
      redis::PackBulkString(frame.replica_id, &out);
      PackUint(frame.proto_version, &out);
      redis::PackBulkString(frame.session_id, &out);
      PackPositions(frame.slot_positions, &out);
      break;
    case Subcmd::kSnapshot:
      header(6, "SNAPSHOT");
      redis::PackBulkString(frame.session_id, &out);
      PackUint(frame.slot_id, &out);
      PackUint(frame.base_seq, &out);
      redis::PackBulkString(frame.snapshot_payload, &out);
      break;
    case Subcmd::kLog:
      header(8 + frame.record.args.size(), "LOG");
      redis::PackBulkString(frame.session_id, &out);
      PackUint(frame.slot_id, &out);
      PackUint(frame.record.seq, &out);
      PackUint(frame.record.written_at_us, &out);
      PackUint(frame.record.deadline_us, &out);
      PackUint(frame.record.args.size(), &out);
      for (const auto& arg : frame.record.args) redis::PackBulkString(arg, &out);
      break;
    case Subcmd::kBegin:
      header(4, "BEGIN");
      redis::PackBulkString(frame.session_id, &out);
      redis::PackBulkString(frame.reset ? "1" : "0", &out);
      break;
    case Subcmd::kDone:
      header(4 + frame.slot_positions.size() * 2, "DONE");
      redis::PackBulkString(frame.session_id, &out);
      PackPositions(frame.slot_positions, &out);
      break;
  }
  return out;
}

std::optional<Frame> DecodeFrame(const std::vector<std::string>& args) {
  if (args.size() < 3 || args[0] != "CACHE.REPL") return std::nullopt;
  Frame frame;
  frame.session_id = args[2];
  if (args[1] == "HELLO") {
    if (args.size() < 6 || !common::ParseUint64(args[3], &frame.proto_version) ||
        frame.proto_version != kProtocolVersion ||
        !ParsePositions(args, 5, &frame.slot_positions)) {
      return std::nullopt;
    }
    frame.subcmd = Subcmd::kHello;
    frame.replica_id = args[2];
    frame.session_id = args[4];
  } else if (args[1] == "SNAPSHOT") {
    std::uint64_t slot = 0;
    if (args.size() != 6 || !common::ParseUint64(args[3], &slot) ||
        slot > std::numeric_limits<std::size_t>::max() ||
        !common::ParseUint64(args[4], &frame.base_seq)) {
      return std::nullopt;
    }
    frame.subcmd = Subcmd::kSnapshot;
    frame.slot_id = static_cast<std::size_t>(slot);
    frame.snapshot_payload = args[5];
  } else if (args[1] == "LOG") {
    std::uint64_t slot = 0, count = 0;
    if (args.size() < 8 || !common::ParseUint64(args[3], &slot) ||
        slot > std::numeric_limits<std::size_t>::max() ||
        !common::ParseUint64(args[4], &frame.record.seq) ||
        !common::ParseUint64(args[5], &frame.record.written_at_us) ||
        !common::ParseUint64(args[6], &frame.record.deadline_us) ||
        !common::ParseUint64(args[7], &count) || count != args.size() - 8) {
      return std::nullopt;
    }
    frame.subcmd = Subcmd::kLog;
    frame.slot_id = static_cast<std::size_t>(slot);
    frame.record.args.assign(args.begin() + 8, args.end());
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
  protocol::RespCodec codec(wire.size(), wire.size(), kMaxFrameElements);
  if (!codec.AppendBytes(wire)) return std::nullopt;
  auto args = codec.NextCommand();
  if (!args || codec.BufferedBytes() != 0) return std::nullopt;
  return DecodeFrame(args->args);
}

}  // namespace repl
