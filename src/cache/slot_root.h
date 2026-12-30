#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include "cache/redis_object.h"
#include "common/hash.h"
#include "common/safety_annotations.h"

namespace cache {

// Immutable slot root published atomically via a single pointer in CacheEngine's
// L2-resident hot_roots_ array and reclaimed via EbrDomain after unpublishing.
//
// Two concrete representations share this 16-byte non-virtual header:
//   1. CompactSlotRoot (flags & kFlagCompact): single contiguous allocation holding
//      <= 32 pure-string entries and <= 4096 bytes (optional deadlines, uint16
//      offsets, 1-byte key fingerprints, and inline key+value arena). Eliminates
//      SlotRoot->ObjectMap->AVL Node->PackedString pointer chasing on reads and
//      reduces small-slot string writes to a single allocation.
//   2. TreeSlotRoot (flags == 0): wraps an immutable ObjectMap for slots holding
//      collections (HASH/SET/ZSET) or exceeding compact entry/byte ceilings.
struct alignas(8) SlotRoot {
  static constexpr std::uint16_t kFlagCompact = 0x0001U;
  static constexpr std::uint16_t kFlagHasDeadlines = 0x0002U;

  std::uint64_t published_seq = 0;
  std::uint16_t compact_count = 0;
  std::uint16_t flags = 0;
  std::uint32_t reserved_ = 0;  // Explicit tail padding to keep 8-byte aligned 16 B header.

  bool IsCompact() const noexcept { return (flags & kFlagCompact) != 0; }
  bool HasDeadlines() const noexcept { return (flags & kFlagHasDeadlines) != 0; }
};
static_assert(sizeof(SlotRoot) == 16, "SlotRoot header must remain 16 bytes");

struct TreeSlotRoot final : SlotRoot {
  ObjectMap map;

  TreeSlotRoot(ObjectMap next_map, std::uint64_t seq) noexcept
      : SlotRoot{seq, 0, 0, 0}, map(std::move(next_map)) {}
};

namespace compact_slot {

inline constexpr std::size_t kMaxEntries = 32;
inline constexpr std::size_t kMaxBytes = 4096;

inline std::uint8_t Fingerprint(std::uint64_t hash) noexcept {
  return static_cast<std::uint8_t>(hash >> 56U);
}

inline std::uint8_t FingerprintForKey(std::string_view key) noexcept {
  return Fingerprint(common::Fnva64(key));
}

inline std::size_t DeadlinesOffset() noexcept { return sizeof(SlotRoot); }

inline std::size_t OffsetsOffset(std::size_t count, bool has_deadlines) noexcept {
  return sizeof(SlotRoot) + (has_deadlines ? count * sizeof(std::uint64_t) : 0);
}

inline std::size_t FingerprintsOffset(std::size_t count, bool has_deadlines) noexcept {
  return OffsetsOffset(count, has_deadlines) + (2 * count + 1) * sizeof(std::uint16_t);
}

inline std::size_t ArenaOffset(std::size_t count, bool has_deadlines) noexcept {
  return FingerprintsOffset(count, has_deadlines) + count;
}

inline std::optional<std::size_t> AllocationBytes(std::size_t count, std::size_t arena_bytes,
                                                  bool has_deadlines) noexcept {
  if (count > kMaxEntries) return std::nullopt;
  const std::size_t meta = ArenaOffset(count, has_deadlines);
  if (arena_bytes > kMaxBytes || meta > kMaxBytes - arena_bytes) return std::nullopt;
  return meta + arena_bytes;
}

template <typename T>
inline const T* Region(const SlotRoot* root, std::size_t offset) noexcept {
  return reinterpret_cast<const T*>(reinterpret_cast<const char*>(root) + offset);
}

template <typename T>
inline T* StartArray(void* base, std::size_t offset, std::size_t count) noexcept {
  if (count == 0) return nullptr;
  return ::new (static_cast<char*>(base) + offset) T[count];
}

struct EntryView {
  std::string_view key;
  std::string_view value;
  std::uint64_t deadline_us = 0;
  std::uint8_t fp = 0;
};

inline std::size_t Count(const SlotRoot* root) noexcept { return root->compact_count; }

inline std::span<const std::uint64_t> Deadlines(const SlotRoot* root CACHE_LIFETIMEBOUND) noexcept {
  if (!root->HasDeadlines()) return {};
  return {Region<std::uint64_t>(root, DeadlinesOffset()), root->compact_count};
}

inline std::span<const std::uint16_t> Offsets(const SlotRoot* root CACHE_LIFETIMEBOUND) noexcept {
  return {Region<std::uint16_t>(root, OffsetsOffset(root->compact_count, root->HasDeadlines())),
          std::size_t{2} * root->compact_count + 1};
}

inline std::span<const std::uint8_t> Fingerprints(
    const SlotRoot* root CACHE_LIFETIMEBOUND) noexcept {
  return {Region<std::uint8_t>(root, FingerprintsOffset(root->compact_count, root->HasDeadlines())),
          root->compact_count};
}

inline const char* Arena(const SlotRoot* root CACHE_LIFETIMEBOUND) noexcept {
  return Region<char>(root, ArenaOffset(root->compact_count, root->HasDeadlines()));
}

inline EntryView EntryAt(const SlotRoot* root CACHE_LIFETIMEBOUND, std::size_t i) noexcept {
  const auto offs = Offsets(root);
  const char* arena = Arena(root);
  const std::uint16_t k0 = offs[2 * i];
  const std::uint16_t k1 = offs[2 * i + 1];
  const std::uint16_t v1 = offs[2 * i + 2];
  const std::uint64_t dl = root->HasDeadlines() ? Deadlines(root)[i] : 0;
  return EntryView{.key = std::string_view(arena + k0, static_cast<std::size_t>(k1 - k0)),
                   .value = std::string_view(arena + k1, static_cast<std::size_t>(v1 - k1)),
                   .deadline_us = dl,
                   .fp = Fingerprints(root)[i]};
}

// Returns matching index or `kNotFoundIdx` if absent.
inline constexpr std::size_t kNotFoundIdx = std::numeric_limits<std::size_t>::max();

inline std::size_t FindIndex(const SlotRoot* root, std::string_view key, std::uint8_t fp) noexcept {
  const std::size_t n = root->compact_count;
  if (n == 0) return kNotFoundIdx;
  const auto fps = Fingerprints(root);
  const auto offs = Offsets(root);
  const char* arena = Arena(root);
  const std::size_t klen = key.size();
  for (std::size_t i = 0; i < n; ++i) {
    if (fps[i] != fp) continue;
    const std::uint16_t k0 = offs[2 * i];
    const std::uint16_t k1 = offs[2 * i + 1];
    if (static_cast<std::size_t>(k1 - k0) == klen &&
        (klen == 0 || std::memcmp(arena + k0, key.data(), klen) == 0)) {
      return i;
    }
  }
  return kNotFoundIdx;
}

inline std::size_t FindLiveIndex(const SlotRoot* root, std::string_view key, std::uint8_t fp,
                                 std::uint64_t now_us) noexcept {
  const std::size_t idx = FindIndex(root, key, fp);
  if (idx == kNotFoundIdx) return kNotFoundIdx;
  if (root->HasDeadlines()) {
    const std::uint64_t dl = Deadlines(root)[idx];
    if (dl != 0 && now_us >= dl) return kNotFoundIdx;
  }
  return idx;
}

inline SlotRoot* Allocate(std::uint64_t seq, std::span<const EntryView> entries,
                          std::size_t arena_bytes, bool has_deadlines) {
  const std::size_t count = entries.size();
  const auto bytes = AllocationBytes(count, arena_bytes, has_deadlines);
  if (!bytes) return nullptr;
  void* raw = ::operator new(*bytes, std::align_val_t{alignof(SlotRoot)});
  const std::uint16_t flags = static_cast<std::uint16_t>(
      SlotRoot::kFlagCompact | (has_deadlines ? SlotRoot::kFlagHasDeadlines : 0U));
  auto* root = ::new (raw) SlotRoot{seq, static_cast<std::uint16_t>(count), flags, 0};
  std::uint64_t* deadlines =
      has_deadlines ? StartArray<std::uint64_t>(raw, DeadlinesOffset(), count) : nullptr;
  std::uint16_t* offs =
      StartArray<std::uint16_t>(raw, OffsetsOffset(count, has_deadlines), 2 * count + 1);
  std::uint8_t* fps =
      StartArray<std::uint8_t>(raw, FingerprintsOffset(count, has_deadlines), count);
  char* arena = StartArray<char>(raw, ArenaOffset(count, has_deadlines), arena_bytes);

  std::size_t pos = 0;
  offs[0] = 0;
  for (std::size_t i = 0; i < count; ++i) {
    if (has_deadlines) deadlines[i] = entries[i].deadline_us;
    fps[i] = entries[i].fp;
    if (!entries[i].key.empty()) {
      std::memcpy(arena + pos, entries[i].key.data(), entries[i].key.size());
      pos += entries[i].key.size();
    }
    offs[2 * i + 1] = static_cast<std::uint16_t>(pos);
    if (!entries[i].value.empty()) {
      std::memcpy(arena + pos, entries[i].value.data(), entries[i].value.size());
      pos += entries[i].value.size();
    }
    offs[2 * i + 2] = static_cast<std::uint16_t>(pos);
  }
  return root;
}

inline SlotRoot* AllocateEmpty(std::uint64_t seq) { return Allocate(seq, {}, 0, false); }

inline SlotRoot* CloneWithSeq(const SlotRoot* src, std::uint64_t seq) {
  std::array<EntryView, kMaxEntries> entries;
  const std::size_t n = src->compact_count;
  std::size_t arena_bytes = 0;
  for (std::size_t i = 0; i < n; ++i) {
    entries[i] = EntryAt(src, i);
    arena_bytes += entries[i].key.size() + entries[i].value.size();
  }
  return Allocate(seq, std::span<const EntryView>(entries).first(n), arena_bytes,
                  src->HasDeadlines());
}

// Attempts to build a new CompactSlotRoot with (key -> value, deadline_us) upserted.
// Returns nullptr if the resulting slot exceeds compact limits (caller promotes to TreeSlotRoot).
inline SlotRoot* TryUpsert(const SlotRoot* current, std::uint64_t seq, std::string_view key,
                           std::string_view value, std::uint64_t deadline_us, std::uint8_t fp) {
  std::array<EntryView, kMaxEntries> entries;
  std::size_t count = 0;
  std::size_t arena_bytes = 0;
  bool has_deadlines = deadline_us != 0;
  bool replaced = false;

  if (current != nullptr) {
    const std::size_t cur_n = current->compact_count;
    for (std::size_t i = 0; i < cur_n; ++i) {
      EntryView e = EntryAt(current, i);
      if (!replaced && e.fp == fp && e.key == key) {
        entries[count++] =
            EntryView{.key = key, .value = value, .deadline_us = deadline_us, .fp = fp};
        arena_bytes += key.size() + value.size();
        replaced = true;
      } else {
        entries[count++] = e;
        arena_bytes += e.key.size() + e.value.size();
        if (e.deadline_us != 0) has_deadlines = true;
      }
    }
  }
  if (!replaced) {
    if (count >= kMaxEntries) return nullptr;
    entries[count++] = EntryView{.key = key, .value = value, .deadline_us = deadline_us, .fp = fp};
    arena_bytes += key.size() + value.size();
  }
  return Allocate(seq, std::span<const EntryView>(entries).first(count), arena_bytes,
                  has_deadlines);
}

inline SlotRoot* EraseAt(const SlotRoot* current, std::uint64_t seq, std::size_t erase_idx) {
  std::array<EntryView, kMaxEntries> entries;
  std::size_t count = 0;
  std::size_t arena_bytes = 0;
  bool has_deadlines = false;
  const std::size_t cur_n = current->compact_count;
  for (std::size_t i = 0; i < cur_n; ++i) {
    if (i == erase_idx) continue;
    EntryView e = EntryAt(current, i);
    entries[count++] = e;
    arena_bytes += e.key.size() + e.value.size();
    if (e.deadline_us != 0) has_deadlines = true;
  }
  return Allocate(seq, std::span<const EntryView>(entries).first(count), arena_bytes,
                  has_deadlines);
}

inline ObjectMap ToObjectMap(const SlotRoot* root) {
  ObjectMap map;
  if (root == nullptr) return map;
  if (!root->IsCompact()) return static_cast<const TreeSlotRoot*>(root)->map;
  const std::size_t n = root->compact_count;
  for (std::size_t i = 0; i < n; ++i) {
    const EntryView e = EntryAt(root, i);
    RedisObject obj = RedisObject::MakeString(e.value);
    if (e.deadline_us != 0) obj = std::move(obj).WithDeadline(e.deadline_us);
    map = map.SetAs(e.key, std::move(obj));
  }
  return map;
}

inline SlotRoot* TryFromObjectMap(const ObjectMap& map, std::uint64_t seq) {
  const std::size_t n = map.Size();
  if (n > kMaxEntries) return nullptr;
  std::array<EntryView, kMaxEntries> entries;
  std::size_t count = 0;
  std::size_t arena_bytes = 0;
  bool has_deadlines = false;
  bool all_strings = true;
  map.ForEachUntil([&](const PackedString& key, const RedisObject& obj) {
    const PackedString* str = obj.StringValue();
    if (str == nullptr) {
      all_strings = false;
      return false;
    }
    const std::string_view kv = key.View();
    const std::string_view vv = str->View();
    const std::uint64_t dl = obj.DeadlineUs();
    if (dl != 0) has_deadlines = true;
    arena_bytes += kv.size() + vv.size();
    entries[count++] =
        EntryView{.key = kv, .value = vv, .deadline_us = dl, .fp = FingerprintForKey(kv)};
    return arena_bytes <= kMaxBytes;
  });
  if (!all_strings) return nullptr;
  return Allocate(seq, std::span<const EntryView>(entries).first(count), arena_bytes,
                  has_deadlines);
}

}  // namespace compact_slot

inline void DeleteSlotRoot(void* ptr) noexcept {
  if (ptr == nullptr) return;
  const auto* root = static_cast<const SlotRoot*>(ptr);
  if (root->IsCompact()) {
    ::operator delete(ptr, std::align_val_t{alignof(SlotRoot)});
  } else {
    delete static_cast<const TreeSlotRoot*>(root);
  }
}

}  // namespace cache
