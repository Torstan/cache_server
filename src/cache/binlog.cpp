#include "cache/binlog.h"

#include <algorithm>
#include <array>
#include <bit>
#include <utility>

#include "common/checked_int.h"

namespace cache {
namespace {

void AppendUint32(std::vector<char>* arena, std::uint32_t value) {
  const auto bytes = std::bit_cast<std::array<char, sizeof(std::uint32_t)>>(value);
  arena->insert(arena->end(), bytes.begin(), bytes.end());
}

std::uint32_t ReadUint32(std::span<const char, sizeof(std::uint32_t)> bytes) noexcept {
  std::array<char, sizeof(std::uint32_t)> raw;
  std::ranges::copy(bytes, raw.begin());
  return std::bit_cast<std::uint32_t>(raw);
}

template <typename Vec>
void ReserveGeometric(Vec* vec, std::size_t extra, std::size_t min_cap) {
  const std::size_t cap = vec->capacity();
  if (extra <= cap - vec->size()) return;
  const std::size_t needed = common::CheckedAdd(vec->size(), extra);
  const std::size_t doubled = cap <= std::numeric_limits<std::size_t>::max() / 2 ? cap * 2 : needed;
  vec->reserve(std::max<std::size_t>({needed, doubled, min_cap}));
}

std::size_t EstimateBinlogViewsBytes(std::span<const std::string_view> args) noexcept {
  std::size_t bytes = sizeof(BinlogRecord);
  for (std::string_view arg : args) {
    bytes += sizeof(std::string) + arg.size();
  }
  return bytes;
}

}  // namespace

std::size_t EstimateBinlogRecordBytes(const BinlogRecord& record) {
  std::size_t bytes = sizeof(BinlogRecord);
  for (const std::string& arg : record.args) {
    bytes += sizeof(std::string) + arg.size();
  }
  return bytes;
}

void BinlogBuffer::Append(const BinlogRecord& record) {
  const BinlogRecordMeta meta{
      .seq = record.seq, .written_at_us = record.written_at_us, .deadline_us = record.deadline_us};
  if (record.args.size() <= 16) {
    std::array<std::string_view, 16> views;
    for (std::size_t i = 0; i < record.args.size(); ++i) views[i] = record.args[i];
    AppendViews(meta, std::span<const std::string_view>(views).first(record.args.size()));
    return;
  }
  std::vector<std::string_view> views;
  views.reserve(record.args.size());
  for (const std::string& arg : record.args) views.emplace_back(arg);
  AppendViews(meta, views);
}

void BinlogBuffer::AppendViews(BinlogRecordMeta meta, std::span<const std::string_view> args) {
  const auto argc_u32 = common::CheckedCast<std::uint32_t>(args.size());
  std::size_t payload_bytes = 0;
  for (std::string_view arg : args) {
    (void)common::CheckedCast<std::uint32_t>(arg.size());
    payload_bytes = common::CheckedAdd(payload_bytes, sizeof(std::uint32_t));
    payload_bytes = common::CheckedAdd(payload_bytes, arg.size());
  }
  const std::size_t start_offset = arena_.size();
  ReserveGeometric(&index_, 1, 1);
  ReserveGeometric(&arena_, payload_bytes, 128);
  for (std::string_view arg : args) {
    AppendUint32(&arena_, static_cast<std::uint32_t>(arg.size()));
    if (!arg.empty()) {
      arena_.insert(arena_.end(), arg.begin(), arg.end());
    }
  }
  const std::size_t est = EstimateBinlogViewsBytes(args);
  index_.push_back(EntryMeta{.seq = meta.seq,
                             .written_at_us = meta.written_at_us,
                             .deadline_us = meta.deadline_us,
                             .offset = start_offset,
                             .estimated_bytes = est,
                             .argc = argc_u32});
  retained_bytes_ += est;
}

std::vector<BinlogRecord> BinlogBuffer::CopyAfter(std::uint64_t seq, std::size_t limit,
                                                  std::size_t max_bytes) const {
  std::vector<BinlogRecord> result;
  if (limit == 0 || Empty()) return result;
  auto begin_it = index_.begin() + static_cast<std::ptrdiff_t>(head_idx_);
  auto it = std::upper_bound(begin_it, index_.end(), seq,
                             [](std::uint64_t s, const EntryMeta& m) { return s < m.seq; });
  result.reserve(std::min<std::size_t>(limit, static_cast<std::size_t>(index_.end() - it)));
  std::size_t copied_bytes = 0;
  for (; it != index_.end(); ++it) {
    const std::size_t bytes = it->estimated_bytes;
    // Include one oversized record so a small budget cannot stall progress.
    if (!result.empty() && bytes > max_bytes - copied_bytes) break;
    BinlogRecord rec;
    rec.seq = it->seq;
    rec.written_at_us = it->written_at_us;
    rec.deadline_us = it->deadline_us;
    rec.args.reserve(it->argc);
    std::span<const char> cur = std::span<const char>(arena_).subspan(it->offset);
    for (std::uint32_t i = 0; i < it->argc; ++i) {
      if (cur.size() < sizeof(std::uint32_t)) break;
      const std::uint32_t len = ReadUint32(cur.first<sizeof(std::uint32_t)>());
      cur = cur.subspan(sizeof(std::uint32_t));
      if (cur.size() < len) break;
      const auto arg_bytes = cur.first(len);
      rec.args.emplace_back(arg_bytes.data(), arg_bytes.size());
      cur = cur.subspan(len);
    }
    result.push_back(std::move(rec));
    copied_bytes += bytes;
    if (result.size() == limit || copied_bytes >= max_bytes) break;
  }
  return result;
}

void BinlogBuffer::CompactIfNeeded() {
  if (head_idx_ == 0) return;
  if (head_idx_ >= index_.size()) {
    Clear();
    return;
  }
  const std::size_t live_entries = index_.size() - head_idx_;
  const std::size_t dead_bytes = index_[head_idx_].offset;
  if (head_idx_ < live_entries && dead_bytes * 2 < arena_.size()) return;

  const std::size_t live_bytes = arena_.size() - dead_bytes;
  if (live_bytes > 0) {
    std::move(arena_.begin() + static_cast<std::ptrdiff_t>(dead_bytes), arena_.end(),
              arena_.begin());
  }
  arena_.resize(live_bytes);
  for (std::size_t i = 0; i < live_entries; ++i) {
    EntryMeta m = index_[head_idx_ + i];
    m.offset -= dead_bytes;
    index_[i] = m;
  }
  index_.resize(live_entries);
  head_idx_ = 0;
}

std::size_t BinlogBuffer::AckThroughAndCountBytes(std::uint64_t seq) {
  std::size_t removed = 0;
  while (head_idx_ < index_.size() && index_[head_idx_].seq <= seq) {
    removed += index_[head_idx_].estimated_bytes;
    ++head_idx_;
  }
  retained_bytes_ = removed >= retained_bytes_ ? 0 : retained_bytes_ - removed;
  if (removed > 0) {
    if (head_idx_ >= index_.size()) {
      Clear();
    } else {
      CompactIfNeeded();
    }
  }
  return removed;
}

}  // namespace cache
