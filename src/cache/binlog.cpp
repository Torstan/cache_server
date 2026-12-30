#include "cache/binlog.h"

#include <algorithm>
#include <cstring>
#include <utility>

#include "common/checked_int.h"

namespace cache {
namespace {

void AppendUint32(std::vector<char>* arena, std::uint32_t value) {
  const std::size_t pos = arena->size();
  arena->resize(pos + sizeof(std::uint32_t));
  std::memcpy(arena->data() + pos, &value, sizeof(std::uint32_t));
}

std::uint32_t ReadUint32(const char* ptr) noexcept {
  std::uint32_t value = 0;
  std::memcpy(&value, ptr, sizeof(std::uint32_t));
  return value;
}

template <typename Vec>
void ReserveGeometric(Vec* vec, std::size_t extra, std::size_t min_cap) {
  const std::size_t cap = vec->capacity();
  if (extra <= cap - vec->size()) return;
  const std::size_t needed = common::CheckedAdd(vec->size(), extra);
  const std::size_t doubled = cap <= std::numeric_limits<std::size_t>::max() / 2 ? cap * 2 : needed;
  vec->reserve(std::max<std::size_t>({needed, doubled, min_cap}));
}

std::size_t EstimateBinlogViewsBytes(const std::string_view* args, std::size_t argc) noexcept {
  std::size_t bytes = sizeof(BinlogRecord);
  for (std::size_t i = 0; i < argc; ++i) {
    bytes += sizeof(std::string) + args[i].size();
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
  const BinlogRecordMeta meta{record.seq, record.written_at_us, record.deadline_us};
  if (record.args.size() <= 16) {
    std::string_view views[16];
    for (std::size_t i = 0; i < record.args.size(); ++i) views[i] = record.args[i];
    AppendViews(meta, views, record.args.size());
    return;
  }
  std::vector<std::string_view> views;
  views.reserve(record.args.size());
  for (const std::string& arg : record.args) views.emplace_back(arg);
  AppendViews(meta, views.data(), views.size());
}

void BinlogBuffer::AppendViews(BinlogRecordMeta meta, const std::string_view* args,
                               std::size_t argc) {
  const auto argc_u32 = common::CheckedCast<std::uint32_t>(argc);
  std::size_t payload_bytes = 0;
  for (std::size_t i = 0; i < argc; ++i) {
    (void)common::CheckedCast<std::uint32_t>(args[i].size());
    payload_bytes = common::CheckedAdd(payload_bytes, sizeof(std::uint32_t));
    payload_bytes = common::CheckedAdd(payload_bytes, args[i].size());
  }
  const std::size_t start_offset = arena_.size();
  ReserveGeometric(&index_, 1, 1);
  ReserveGeometric(&arena_, payload_bytes, 128);
  for (std::size_t i = 0; i < argc; ++i) {
    AppendUint32(&arena_, static_cast<std::uint32_t>(args[i].size()));
    if (!args[i].empty()) {
      const std::size_t pos = arena_.size();
      arena_.resize(common::CheckedAdd(pos, args[i].size()));
      std::memcpy(arena_.data() + pos, args[i].data(), args[i].size());
    }
  }
  const std::size_t est = EstimateBinlogViewsBytes(args, argc);
  index_.push_back(
      EntryMeta{meta.seq, meta.written_at_us, meta.deadline_us, start_offset, est, argc_u32});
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
    const char* cur = arena_.data() + it->offset;
    for (std::uint32_t i = 0; i < it->argc; ++i) {
      const std::uint32_t len = ReadUint32(cur);
      cur += sizeof(std::uint32_t);
      rec.args.emplace_back(cur, len);
      cur += len;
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
    std::memmove(arena_.data(), arena_.data() + dead_bytes, live_bytes);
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
