#pragma once

#include <cstdint>

#include "cache/redis_object.h"

namespace cache {

// Immutable pair published atomically via a single pointer in CacheEngine's
// L2-resident hot_roots_ array. Reclaimed via EbrDomain after unpublishing.
struct SlotRoot {
  ObjectMap map;
  std::uint64_t published_seq = 0;
};

inline void DeleteSlotRoot(void* ptr) { delete static_cast<const SlotRoot*>(ptr); }

}  // namespace cache
