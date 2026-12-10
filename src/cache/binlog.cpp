#include "cache/binlog.h"

#include <algorithm>
#include <utility>

namespace cache {

std::size_t EstimateBinlogRecordBytes(const BinlogRecord& record) {
  std::size_t bytes = sizeof(BinlogRecord);
  for (const std::string& arg : record.args) {
    bytes += sizeof(std::string) + arg.size();
  }
  return bytes;
}

void BinlogBuffer::Append(BinlogRecord record) {
  retained_bytes_ += EstimateBinlogRecordBytes(record);
  records_.push_back(std::move(record));
}

std::vector<BinlogRecord> BinlogBuffer::CopyAfter(std::uint64_t seq,
                                                  std::size_t limit,
                                                  std::size_t max_bytes) const {
  std::vector<BinlogRecord> result;
  if (limit == 0) return result;
  auto it = std::upper_bound(
      records_.begin(), records_.end(), seq,
      [](std::uint64_t s, const BinlogRecord& r) { return s < r.seq; });
  result.reserve(std::min<std::size_t>(limit, static_cast<std::size_t>(records_.end() - it)));
  std::size_t copied_bytes = 0;
  for (; it != records_.end(); ++it) {
    const auto bytes = EstimateBinlogRecordBytes(*it);
    // Include one oversized record so a small budget cannot stall progress.
    if (!result.empty() && bytes > max_bytes - copied_bytes) break;
    result.push_back(*it);
    copied_bytes += bytes;
    if (result.size() == limit || copied_bytes >= max_bytes) break;
  }
  return result;
}

std::size_t BinlogBuffer::AckThroughAndCountBytes(std::uint64_t seq) {
  std::size_t removed = 0;
  while (!records_.empty() && records_.front().seq <= seq) {
    removed += EstimateBinlogRecordBytes(records_.front());
    records_.pop_front();
  }
  retained_bytes_ = removed >= retained_bytes_ ? 0 : retained_bytes_ - removed;
  if (removed > 0 && records_.empty()) {
    std::deque<BinlogRecord>().swap(records_);
  }
  return removed;
}

}  // namespace cache
