// Build against each checkout with the same C++17 release flags.
// Define MEASURE_HEAP to measure macOS allocator-rounded live C++ bytes.
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "cache/cache_engine.h"
#include "command/command_dispatcher.h"

#ifdef MEASURE_HEAP
#include <malloc/malloc.h>
namespace {
std::size_t live_bytes;
std::size_t peak_live_bytes;
std::size_t live_allocations;
std::size_t cumulative_blocks;
std::size_t cumulative_bytes;
void* charge(void* ptr) {
  if (!ptr) throw std::bad_alloc();
  const auto bytes = malloc_size(ptr);
  live_bytes += bytes;
  peak_live_bytes = std::max(peak_live_bytes, live_bytes);
  ++live_allocations;
  ++cumulative_blocks;
  cumulative_bytes += bytes;
  return ptr;
}
}  // namespace
void* operator new(std::size_t n) { return charge(std::malloc(n ? n : 1)); }
void* operator new[](std::size_t n) { return ::operator new(n); }
void* operator new(std::size_t n, std::align_val_t alignment) {
  void* ptr = nullptr;
  if (posix_memalign(&ptr, static_cast<std::size_t>(alignment), n ? n : 1))
    throw std::bad_alloc();
  return charge(ptr);
}
void* operator new[](std::size_t n, std::align_val_t alignment) {
  return ::operator new(n, alignment);
}
void operator delete(void* p) noexcept {
  if (p) {
    live_bytes -= malloc_size(p);
    --live_allocations;
    std::free(p);
  }
}
void operator delete[](void* p) noexcept { ::operator delete(p); }
void operator delete(void* p, std::size_t) noexcept { ::operator delete(p); }
void operator delete[](void* p, std::size_t) noexcept { ::operator delete(p); }
void operator delete(void* p, std::align_val_t) noexcept {
  ::operator delete(p);
}
void operator delete[](void* p, std::align_val_t) noexcept {
  ::operator delete(p);
}
void operator delete(void* p, std::size_t, std::align_val_t) noexcept {
  ::operator delete(p);
}
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept {
  ::operator delete(p);
}
#endif

namespace {
using Strings = std::vector<std::string>;
using Args = std::vector<std::string_view>;
using Clock = std::chrono::steady_clock;
using Type = protocol::ResponseType;
constexpr std::array<std::string_view, 3> kinds{"hash", "set", "zset"};
constexpr std::string_view dbkey = "key";

std::string field(int index, int width) {
  char suffix[9];
  std::snprintf(suffix, sizeof(suffix), "%08x", unsigned(index));
  return std::string(width - 8, 'f') + suffix;
}

void require(bool condition, const char* why) {
  if (!condition) throw std::runtime_error(why);
}

int position(int sample, int count) {
  return static_cast<int>((std::uint64_t(sample) * 2654435761ULL) % count);
}

struct Fixture {
  int size;
  std::string_view kind;
  Strings keys;
  Strings missing;
  std::string value;
  std::string updated;
  Fixture(int n, std::string_view type, bool long_input)
      : size(n),
        kind(type),
        value(long_input ? 64 : 8, 'v'),
        updated(value.size(), 'w') {
    keys.reserve(n + 65);
    const int width = long_input ? 32 : 8;
    for (int i = 0; i < n + 65; ++i) keys.push_back(field(2 * i, width));
    for (int i = 0; i < 64; ++i) {
      int hit = position(i, n);
      missing.push_back(field(2 * hit + 1, width));
    }
  }

  std::string_view write_command() const {
    return kind == "hash" ? "HSET" : kind == "set" ? "SADD" : "ZADD";
  }

  void append(Args& args, int key, bool update) const {
    if (kind == "zset") args.emplace_back(update ? "2" : "1");
    args.push_back(keys[key]);
    if (kind == "hash") args.push_back(update ? updated : value);
  }

  Args write(int first, int length, bool existing, bool update) const {
    Args result{write_command(), dbkey};
    result.reserve(length * 2 + 2);
    for (int i = 0; i < length; ++i) {
      append(result, existing ? (first + i) % size : first + i, update);
    }
    return result;
  }

  Args read(std::string_view field) const {
    return {kind == "hash"  ? "HGET"
            : kind == "set" ? "SISMEMBER"
                            : "ZSCORE",
            dbkey, field};
  }

  Args enumerate() const {
    if (kind == "hash") return {"HGETALL", dbkey};
    if (kind == "set") return {"SMEMBERS", dbkey};
    return {"ZRANGE", dbkey, "0", "-1"};
  }

  Args erase(int at, int count = 1) const {
    Args args{kind == "hash" ? "HDEL" : kind == "set" ? "SREM" : "ZREM", dbkey};
    for (int i = 0; i < count; ++i) args.push_back(keys[at + i]);
    return args;
  }
};

#ifdef MEASURE_LIMITS
// Measure the actual representation selected for these keys and values.
// Old comparison checkouts can then use the same boundary samples.
template <typename Value, typename Policy>
void print_limits(std::string_view kind) {
  std::printf("%zu ", Policy::kMaxEntries);
  for (bool long_input : {false, true}) {
    const Fixture shape(1, kind, long_input);
    cache::CollectionTree<Value, Policy> tree;
    Value value{};
    if constexpr (std::is_same_v<Value, cache::PackedString>)
      value = cache::PackedString(shape.value);
    std::size_t n = 0;
    while (n < Policy::kMaxEntries) {
      const auto element = field(2 * n, int(shape.keys[0].size()));
      tree = tree.Set(cache::PackedString(std::string_view(element)), value);
      if (!tree.DebugIsCompactForTest()) break;
      ++n;
    }
    std::printf("%zu ", n);
  }
}
}  // namespace

int main() {
  print_limits<cache::PackedString, cache::HashCompactPolicy>("hash");
  print_limits<immutable_container::UnitValue, cache::SetCompactPolicy>("set");
  print_limits<double, cache::ZSetCompactPolicy>("zset");
}
#else
struct Server {
  cache::CacheEngine engine;
  command::CommandDispatcher dispatcher;
  cache::HashSlot& slot = engine.SlotForKey(dbkey);
  Server() { engine.DisableBinlog(); }

  protocol::Response run(const Args& args) {
    auto response = dispatcher.Execute(args, engine, 1);
    if (response.type == Type::kError) throw std::runtime_error(response.text);
    return response;
  }

  void fill(const Fixture& f, std::string_view key = dbkey) {
    for (int first = 0; first < f.size; first += 64) {
      int count = std::min(64, f.size - first);
      auto args = f.write(first, count, false, false);
      args[1] = key;
      auto response = run(args);
      require(response.type == Type::kInteger && response.integer == count,
              "fixture cardinality");
    }
  }
};

#ifdef MEASURE_HEAP
struct Footprint {
  std::size_t bytes;
  std::size_t blocks;
  static Footprint current() { return {live_bytes, live_allocations}; }
  Footprint operator-(Footprint other) const {
    return {bytes - other.bytes, blocks - other.blocks};
  }
};

void memory_row(const Fixture& f, const std::string& label,
                Footprint footprint) {
  std::printf("%.*s,%zu,%d,%s,%zu,%zu,%.3f\n", int(f.kind.size()),
              f.kind.data(), f.keys[0].size(), f.size, label.c_str(),
              footprint.bytes, footprint.blocks,
              double(footprint.bytes) / f.size);
}

void measure_memory(Server& server, const Fixture& f, bool versions) {
  const auto before = Footprint::current();
  server.fill(f);
  const auto resident = Footprint::current() - before;
  memory_row(f, "resident", resident);
  if (versions) {
    // Restore the same initial cardinality for each edit. Arguments are outside
    // the measured heap.
    for (std::string action : {"overwrite", "delete", "insert"}) {
      if (action == "overwrite" && f.kind == "set") continue;
      const Args edit = action == "delete" ? f.erase(f.size / 2)
                        : action == "insert"
                            ? f.write(f.size, 1, false, true)
                            : f.write(f.size / 2, 1, true, true);
      const auto outside = Footprint::current() - resident;
      auto held = server.slot.Snapshot();
      server.run(edit);
      const auto dual = Footprint::current() - outside;
      held.map = {};
      const auto single = Footprint::current() - outside;
      memory_row(f, action + "_dual", dual);
      memory_row(f, action + "_after_release", single);
      memory_row(f, action + "_freed", dual - single);
      server.run({"DEL", dbkey});
      server.fill(f);
    }
  }
  server.run({"DEL", dbkey});
  require(live_bytes == before.bytes && live_allocations == before.blocks,
          "collection did not free all storage");
}

void allocations(Server& server) {
  std::puts("kind,key_width,n,operation,allocated_blocks,allocated_bytes,peak_live_bytes");
  for (auto kind : kinds)
    for (bool long_input : {false, true})
      for (int n : {10, 100000}) {
        Fixture f(n, kind, long_input);
        server.fill(f);
        server.slot.SetLogWrites(true);
        auto snap = server.slot.Snapshot();
        auto record = [&](const char* name, const Args& args) {
          server.run(args);
          server.slot.InstallReplicaSnapshot(snap.map, snap.published_seq);
          const auto blocks = cumulative_blocks, bytes = cumulative_bytes;
          const auto initial_live = live_bytes;
          peak_live_bytes = initial_live;
          server.run(args);
          const auto delta_blocks = cumulative_blocks - blocks,
                     delta_bytes = cumulative_bytes - bytes;
          std::printf("%.*s,%zu,%d,%s,%zu,%zu,%zu\n", int(kind.size()), kind.data(),
                      f.keys[0].size(), n, name, delta_blocks, delta_bytes,
                      peak_live_bytes - initial_live);
          server.slot.InstallReplicaSnapshot(snap.map, snap.published_seq);
        };
        record("lookup_hit", f.read(f.keys[n / 2]));
        record("existing_write", f.write(n / 2, 1, true, true));
        record("insert8", f.write(n, 8, false, true));
        if (!long_input && kind != "zset") {
          const std::string payload(64 * 1024, 'p');
          Args repeated{f.write_command(), dbkey};
          for (int i = 0; i < 256; ++i) {
            if (kind == "hash") repeated.emplace_back("duplicate");
            repeated.emplace_back(payload);
          }
          record("duplicate_batch_256x64KiB", repeated);
        }
        if (kind == "zset")
          record("zadd_nx_existing", {"ZADD", dbkey, "NX", "2", f.keys[n / 2]});
        record("enumerate", f.enumerate());
        server.slot.SetLogWrites(false);
        server.run({"DEL", dbkey});
      }
}

void string_memory(Server& server) {
  Strings input;
  for (int i = 0; i < 10000; ++i) input.push_back(field(i, 8));
  auto before = live_bytes, alloc_before = live_allocations;
  for (const auto& key : input) server.run({"SET", key, "12345678"});
  std::printf("string,8,%zu,resident,%zu,%zu,%.3f\n", input.size(),
              live_bytes - before, live_allocations - alloc_before,
              double(live_bytes - before) / input.size());
  for (const auto& key : input) server.run({"DEL", key});
  require(live_bytes == before && live_allocations == alloc_before,
          "strings did not free all storage");
}
#else
struct TimedKeys {
  static constexpr int kWidth = 16;
  Server& server;
  const Fixture& fixture;
  bool paired;
  std::array<std::string, kWidth> names;
  std::array<cache::HashSlot*, kWidth> slots;

  TimedKeys(Server& s, const Fixture& f, bool paired_run)
      : server(s), fixture(f), paired(paired_run) {
    std::set<const cache::HashSlot*> distinct;
    for (int i = 0; i < kWidth; ++i) {
      names[i] = i == 0 ? std::string(dbkey) : "bench-" + std::to_string(i);
      slots[i] = &server.engine.SlotForKey(names[i]);
      require(distinct.insert(slots[i]).second,
              "timed keys must occupy distinct slots");
      // Build each collection independently. Copying a RedisObject would keep
      // its blocks or AVL nodes alive while another lane replaces them.
      slots[i]->SetLogWrites(false);
      server.fill(fixture, names[i]);
      slots[i]->SetLogWrites(true);
    }
  }

  void clear() {
    for (int i = 0; i < kWidth; ++i) {
      slots[i]->SetLogWrites(false);
      server.run({"DEL", names[i]});
    }
  }
};

void measure(TimedKeys& keys, const char* op, const std::vector<Args>& commands,
             int samples, Type type, int expected = -1,
             const std::vector<Args>& undo = {}, bool rebuild = false) {
  require(!commands.empty(), "empty command sequence");
  const bool writes = !undo.empty();
  require(!writes || undo.size() == commands.size(), "missing inverse commands");
  const auto& f = keys.fixture;
  auto check = [&](const protocol::Response& r) {
    require(r.type == type, op);
    if (expected >= 0 && type == Type::kInteger)
      require(r.integer == expected, op);
    if (expected >= 0 && type == Type::kArray)
      require(int(r.elements.size()) == expected, op);
  };
  std::array<Args, TimedKeys::kWidth> batch;
  std::array<cache::SlotSnapshot, TimedKeys::kWidth> held;
  for (bool retain : {false, true}) {
    if (retain && !(writes && keys.paired)) break;
    auto windows = [&](int total, int width, std::vector<double>* durations) {
      Clock::duration elapsed{};
      for (int first = 0; first < total; first += width) {
        const int count = std::min(width, total - first);
        for (int i = 0; i < count; ++i) {
          batch[i] = commands[(first + i) % commands.size()];
          if (writes) batch[i][1] = keys.names[i];
          if (retain) held[i] = keys.slots[i]->Snapshot();
        }
        const auto start = Clock::now();
        for (int i = 0; i < count; ++i) check(keys.server.run(batch[i]));
        const auto duration = Clock::now() - start;
        elapsed += duration;
        if (durations) {
          durations->push_back(std::chrono::duration<double, std::nano>(duration).count());
        }
        for (int i = 0; writes && i < count; ++i) {
          if (retain) held[i] = {};
          keys.slots[i]->SetLogWrites(false);
          if (rebuild) {
            // Erasing an insertion cannot undo an AVL promotion.
            keys.server.run({"DEL", keys.names[i]});
            keys.server.fill(f, keys.names[i]);
          } else {
            batch[i] = undo[(first + i) % commands.size()];
            batch[i][1] = keys.names[i];
            keys.server.run(batch[i]);
          }
          keys.slots[i]->SetLogWrites(true);
        }
      }
      return std::chrono::duration<double>(elapsed).count();
    };
    windows(std::min(32, std::max(2, samples / 10)), 1, nullptr);
    std::vector<double> durations;
    durations.reserve(samples);
    const double serial_seconds = windows(samples, 1, &durations);
    const double batch_seconds = windows(samples, TimedKeys::kWidth, nullptr);
    std::sort(durations.begin(), durations.end());
    auto quantile = [&](double q) {
      return durations[std::size_t(std::ceil(q * samples)) - 1];
    };
    std::printf("%.*s,%zu,%d,%s,%s,%d,%.3f,%.0f,%.0f,%.1f\n", int(f.kind.size()),
                f.kind.data(), f.keys[0].size(), f.size, op, retain ? "held" : "none",
                samples, serial_seconds * 1e9 / samples, quantile(.50), quantile(.99),
                samples / batch_seconds);
  }
}

void command_cases(Server& server, const Fixture& f, bool sweep, int compact_max) {
  TimedKeys keys(server, f, !sweep);
  const int calls = sweep ? 160 : 640;
  std::vector<Args> hits, misses, multi;
  for (int i = 0; i < 64; ++i) {
    const int pos = position(i, f.size);
    hits.push_back(f.read(f.keys[pos]));
    misses.push_back(f.read(f.missing[i]));
    if (f.kind == "hash") {
      Args args{"HMGET", dbkey};
      for (int j = 0; j < 8; ++j)
        args.push_back(
            (j % 2 ? f.missing[(i + j) % 64] : f.keys[(pos + j) % f.size]));
      multi.push_back(std::move(args));
    }
  }
  bool set = f.kind == "set";
  measure(keys, "lookup_hit", hits, calls,
          set ? Type::kInteger : Type::kBulkString, set ? 1 : -1);
  measure(keys, "lookup_miss", misses, calls,
          set ? Type::kInteger : Type::kNullBulkString, set ? 0 : -1);
  if (f.kind == "hash")
    measure(keys, "hmget8", multi, calls, Type::kArray, 8);
  if (!sweep && f.kind == "zset" && f.size == 1000) {
    for (int width : {64, 256}) {
      Args retry{"ZADD", dbkey, "NX"};
      for (int i = 0; i < width; ++i) {
        retry.push_back("2");
        retry.push_back(f.keys[position(i, width)]);
      }
      measure(keys, width == 64 ? "nx_retry64" : "nx_retry256", {retry},
              calls, Type::kInteger, 0);
    }
  }
  for (int width : {1, 8, 64}) {
    std::string update =
        (set ? "duplicate" : "overwrite") + std::to_string(width);
    std::string add = "insert" + std::to_string(width);
    int samples = std::max(40, calls / (width == 64 ? 4 : 1));
    std::vector<Args> updates, originals;
    for (int i = 0; i < 16; ++i) {
      int pos = position(i, f.size);
      updates.push_back(f.write(pos, width, true, true));
      originals.push_back(f.write(pos, width, true, false));
    }
    measure(keys, update.c_str(), updates, samples, Type::kInteger, 0, originals);
    measure(keys, add.c_str(), {f.write(f.size, width, false, true)}, samples,
            Type::kInteger, width, {f.erase(f.size, width)},
            // Sweep sizes are at most 128. Use the same fresh input for every
            // policy, including those that already use a tree at this size.
            sweep || (f.size <= compact_max && f.size + width > compact_max));
  }
  measure(keys, "delete", {f.erase(f.size / 2)}, calls, Type::kInteger, 1,
          {f.write(f.size / 2, 1, true, false)});
  const int walks = f.size >= 100000 ? 100 : sweep ? 40 : 120;
  measure(keys, "enumerate", {f.enumerate()}, walks, Type::kArray,
          f.size * (f.kind == "hash" ? 2 : 1));
  keys.clear();
}

#endif

using Limits = std::array<std::array<int, 3>, 3>;

void collections(Server& server, bool sweep, const Limits& limits) {
#ifdef MEASURE_HEAP
  std::puts("kind,key_width,n,state,live_bytes,blocks,bytes_per_element");
  string_memory(server);
#else
  std::puts(
      "kind,key_width,n,operation,snapshot,samples,mean_ns,p50_ns,p99_ns,ops_per_s");
#endif
  for (std::size_t k = 0; k < kinds.size(); ++k) {
    for (bool long_input : {false, true}) {
      const int entries = limits[k][0];
      const int t = limits[k][long_input ? 2 : 1];
      std::set<int> sizes =
          sweep ? std::set<int>{10, 16, 24, 32, 48, 64, 96, 128}
                : std::set<int>{
                      10, t - 1, t, t + 1, entries - 1, entries, entries + 1, 1000, 100000};
#ifdef MEASURE_HEAP
      if (!sweep) sizes.insert(1);
#endif
      for (int n : sizes) {
        if (n <= 0) continue;
        const Fixture f(n, kinds[k], long_input);
#ifdef MEASURE_HEAP
        measure_memory(server, f, !sweep && (n == 10 || n == t));
#else
        command_cases(server, f, sweep, t);
#endif
      }
    }
  }
}
}  // namespace

int main(int argc, char** argv) {
  if (argc != 11) {
    std::fprintf(stderr,
                 "usage: collection_bench paired|sweep|allocs "
                 "<entries short_capacity long_capacity> for each of HASH, SET, ZSET\n");
    return 2;
  }
  Limits limits{};
  for (int i = 0; i < 3; ++i) {
    for (int j = 0; j < 3; ++j) limits[i][j] = std::stoi(argv[2 + i * 3 + j]);
  }
  Server server;
#ifdef MEASURE_HEAP
  if (std::string_view(argv[1]) == "allocs") {
    allocations(server);
    return 0;
  }
#endif
  collections(server, std::string_view(argv[1]) == "sweep", limits);
}
#endif
