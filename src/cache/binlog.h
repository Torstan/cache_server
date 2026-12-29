#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace cache {

struct BinlogRecord {
  std::uint64_t seq = 0;
  std::vector<std::string> args;
  // Unix microseconds used by the primary command, preserved during replay.
  std::uint64_t written_at_us = 0;
  std::uint64_t deadline_us = 0;
};

std::size_t EstimateBinlogRecordBytes(const BinlogRecord& record);
std::size_t EstimateBinlogViewsBytes(const std::string_view* args, std::size_t argc) noexcept;

// Flat packed binlog buffer: stores serialized command arguments in a single
// contiguous byte arena plus a compact metadata index, eliminating per-record
// std::vector<std::string> and per-arg heap allocations on the write hot path.
class BinlogBuffer {
 public:
  void Append(const BinlogRecord& record);
  void Append(BinlogRecord&& record) { Append(static_cast<const BinlogRecord&>(record)); }
  void AppendViews(std::uint64_t seq, std::uint64_t written_at_us, std::uint64_t deadline_us,
                   const std::string_view* args, std::size_t argc);

  std::vector<BinlogRecord> CopyAfter(
      std::uint64_t seq, std::size_t limit,
      std::size_t max_bytes = std::numeric_limits<std::size_t>::max()) const;
  std::size_t AckThroughAndCountBytes(std::uint64_t seq);
  void Clear() {
    std::vector<EntryMeta>().swap(index_);
    std::vector<char>().swap(arena_);
    head_idx_ = 0;
    retained_bytes_ = 0;
  }
  std::uint64_t MinSeq() const { return Empty() ? 0 : index_[head_idx_].seq; }
  std::uint64_t MaxSeq() const { return Empty() ? 0 : index_.back().seq; }
  std::size_t RetainedBytes() const { return retained_bytes_; }
  bool Empty() const noexcept { return head_idx_ >= index_.size(); }

 private:
  struct EntryMeta {
    std::uint64_t seq = 0;
    std::uint64_t written_at_us = 0;
    std::uint64_t deadline_us = 0;
    std::size_t offset = 0;
    std::size_t estimated_bytes = 0;
    std::uint32_t argc = 0;
  };

  void CompactIfNeeded();

  std::vector<EntryMeta> index_;
  std::vector<char> arena_;
  std::size_t head_idx_ = 0;
  std::size_t retained_bytes_ = 0;
};

}  // namespace cache
