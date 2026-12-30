#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "cache/cache_engine.h"
#include "command/command_dispatcher.h"
#include "common/hash.h"
#include "common/time.h"
#include "repl/master_replicator.h"
#include "repl/repl_frame.h"
#include "repl/slave_replicator.h"
#include "resp_test_utils.h"

namespace {

#if defined(__clang__)
#define CHAOS_ALLOW_UNSIGNED_WRAP __attribute__((no_sanitize("unsigned-integer-overflow")))
#else
#define CHAOS_ALLOW_UNSIGNED_WRAP
#endif

CHAOS_ALLOW_UNSIGNED_WRAP std::uint64_t NextRand(std::uint64_t* state) noexcept {
  *state += 0x9E3779B97F4A7C15ULL;
  std::uint64_t z = *state;
  z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31U);
}

#undef CHAOS_ALLOW_UNSIGNED_WRAP

std::string CanonicalKeyState(command::CommandDispatcher& disp, cache::CacheEngine& eng,
                              const std::string& key, std::uint64_t now_us) {
  auto run = [&](std::initializer_list<std::string_view> args) {
    return test::Exec(disp, eng, now_us, args);
  };
  const auto t = run({"TYPE", key});
  std::string out = t.text + ":";
  if (t.text == "string") {
    out += run({"GET", key}).text;
  } else if (t.text == "hash") {
    const auto h = run({"HGETALL", key});
    std::vector<std::pair<std::string, std::string>> pairs;
    pairs.reserve(h.elements.size() / 2);
    for (std::size_t i = 0; i + 1 < h.elements.size(); i += 2) {
      pairs.emplace_back(h.elements[i].text, h.elements[i + 1].text);
    }
    std::sort(pairs.begin(), pairs.end());
    for (const auto& [f, v] : pairs) {
      out.append(f);
      out.push_back('=');
      out.append(v);
      out.push_back(',');
    }
  } else if (t.text == "set") {
    const auto s = run({"SMEMBERS", key});
    std::vector<std::string> members;
    members.reserve(s.elements.size());
    for (const auto& m : s.elements) members.push_back(m.text);
    std::sort(members.begin(), members.end());
    for (const auto& m : members) {
      out.append(m);
      out.push_back(',');
    }
  } else if (t.text == "zset") {
    const auto z = run({"ZRANGE", key, "0", "-1", "WITHSCORES"});
    for (std::size_t i = 0; i + 1 < z.elements.size(); i += 2) {
      out.append(z.elements[i].text);
      out.push_back('@');
      out.append(z.elements[i + 1].text);
      out.push_back(',');
    }
  }
  return out;
}

int RunChaosTest(int argc, char** argv) {
  int storm_ms = 2000;
  if (argc >= 2) {
    char* end = nullptr;
    const long parsed = std::strtol(argv[1], &end, 10);
    if (end != argv[1] && *end == '\0' && parsed > 0) storm_ms = static_cast<int>(parsed);
  }
  constexpr int kNumKeys = 24;
  std::vector<std::string> keys;
  keys.reserve(kNumKeys);
  std::unordered_set<std::size_t> active_slot_set;
  for (int i = 0; i < kNumKeys; ++i) {
    keys.push_back("ck:" + std::to_string(i));
    active_slot_set.insert(common::SlotForKey(keys.back()));
  }
  const std::vector<std::size_t> active_slots(active_slot_set.begin(), active_slot_set.end());

  cache::CacheEngine master_engine;
  cache::CacheEngine rep_a_engine;
  cache::CacheEngine rep_b_engine;
  repl::MasterReplicator master(&master_engine);
  repl::SlaveReplicator rep_a(&rep_a_engine);
  repl::SlaveReplicator rep_b(&rep_b_engine);
  command::CommandDispatcher disp;

  // Pre-seed promoted (>128 entries) Hash, Set, and ZSet keys so both compact and
  // Hash-Trie storage modes undergo concurrent mutation, snapshot, expiration, and replay.
  {
    const std::uint64_t seed_now = common::NowMicros();
    std::vector<std::string> hargs = {"HSET", keys[0]};
    std::vector<std::string> sargs = {"SADD", keys[1]};
    std::vector<std::string> zargs = {"ZADD", keys[2]};
    for (int i = 0; i < 160; ++i) {
      const std::string f = "f" + std::to_string(i);
      hargs.push_back(f);
      hargs.push_back("v" + std::to_string(i));
      sargs.push_back(f);
      zargs.push_back(std::to_string(i));
      zargs.push_back(f);
    }
    (void)test::Exec(disp, master_engine, seed_now, hargs);
    (void)test::Exec(disp, master_engine, seed_now, sargs);
    (void)test::Exec(disp, master_engine, seed_now, zargs);
  }

  std::atomic<bool> stop{false};
  std::atomic<bool> failed{false};
  std::atomic<std::uint64_t> write_ops{0};
  std::atomic<std::uint64_t> read_ops{0};
  std::atomic<std::uint64_t> poll_rounds{0};

  // 1. 4 concurrent master writers (including short real-time EXPIRE/SET EX + SPOP + promoted
  // collections).
  std::vector<std::thread> threads;
  threads.reserve(11);
  for (int tid = 0; tid < 4; ++tid) {
    threads.emplace_back([&, tid]() {
      command::CommandDispatcher local_disp;
      std::uint64_t st = 0x1000001ULL * static_cast<std::uint64_t>(tid + 1);
      while (!stop.load(std::memory_order_relaxed)) {
        const std::uint64_t now = common::NowMicros();
        const std::string& k = keys[NextRand(&st) % keys.size()];
        const std::string f = "f" + std::to_string(NextRand(&st) % 180);
        const std::string v = "v" + std::to_string(NextRand(&st) % 64);
        const std::uint64_t op = NextRand(&st) % 14;
        std::vector<std::string> args;
        switch (op) {
          case 0:
            args = {"SET", k, v};
            break;
          case 1:
            args = {"SET", k, v, "EX", "1"};
            break;
          case 2:
            args = {"DEL", k};
            break;
          case 3:
            args = {"EXPIRE", k, (NextRand(&st) % 3 == 0) ? "0" : "1"};
            break;
          case 4:
            args = {"INCRBY", k, "1"};
            break;
          case 5:
            args = {"HSET", k, f, v};
            break;
          case 6:
            args = {"HDEL", k, f};
            break;
          case 7:
            args = {"SADD", k, f, v};
            break;
          case 8:
            args = {"SPOP", k};
            break;
          case 9:
            args = {"SREM", k, f};
            break;
          case 10:
            args = {"ZADD", k, std::to_string(NextRand(&st) % 20), f};
            break;
          case 11:
            args = {"ZINCRBY", k, "1.5", f};
            break;
          case 12:
            args = {"SET", k, v, "KEEPTTL"};
            break;
          default:
            args = {"ZREM", k, f};
            break;
        }
        std::string reply;
        std::vector<std::string_view> arg_views;
        arg_views.reserve(args.size());
        for (const auto& a : args) arg_views.emplace_back(a);
        local_disp.Execute(arg_views, master_engine, now, &reply);
        write_ops.fetch_add(1, std::memory_order_relaxed);
      }
    });
  }

  // 2. Concurrent ExpireSweeper thread (real time expiration + DEL binlog generation).
  threads.emplace_back([&]() {
    while (!stop.load(std::memory_order_relaxed)) {
      const std::uint64_t now = common::NowMicros();
      for (std::size_t slot : active_slots) {
        (void)master_engine.DeleteExpiredInSlot(slot, 16, now);
      }
      master_engine.TryReclaim();
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  });

  // 3. Concurrent MasterReplicator::Maintain + dynamic binlog-budget toggler (0 <-> 512 <-> 1MiB).
  threads.emplace_back([&]() {
    int phase = 0;
    while (!stop.load(std::memory_order_relaxed)) {
      const int mode = (phase++) % 3;
      if (mode == 0)
        master.SetGlobalBinlogBudget(0);
      else if (mode == 1)
        master.SetGlobalBinlogBudget(512);
      else
        master.SetGlobalBinlogBudget(std::size_t{1024} * 1024);
      master.Maintain();
      std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
  });

  // 4. 2 concurrent replica pollers (wire EncodeFrame -> DecodeFrame + fault injection).
  auto run_poller = [&](repl::SlaveReplicator* rep, const std::string& rid, std::uint64_t seed) {
    std::uint64_t st = seed;
    while (!stop.load(std::memory_order_relaxed)) {
      std::string sid = rep->CurrentSessionId();
      if (NextRand(&st) % 7 == 0) sid = "forced-reset";
      const auto hello = repl::Frame::Hello(rid, repl::kProtocolVersion, sid, rep->Positions());
      const auto frames = master.Poll(hello, 32);
      const std::uint64_t drop_mode = NextRand(&st) % 6;
      for (std::size_t i = 0; i < frames.size(); ++i) {
        if (drop_mode == 0 && frames[i].subcmd == repl::Subcmd::kLog && (i % 2 == 1)) continue;
        if (drop_mode == 1 && frames[i].subcmd == repl::Subcmd::kDone) continue;
        const std::string wire = repl::EncodeFrame(frames[i]);
        const auto dec = repl::DecodeFrame(wire);
        if (!dec.has_value()) {
          failed.store(true, std::memory_order_relaxed);
          return;
        }
        (void)rep->EnqueueFrame(*dec);
      }
      poll_rounds.fetch_add(1, std::memory_order_relaxed);
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
  };
  threads.emplace_back(run_poller, &rep_a, "rep-a", 0xAAAA1111ULL);
  threads.emplace_back(run_poller, &rep_b, "rep-b", 0xBBBB2222ULL);

  // 5. Concurrent master lock-free GetBatchVisit + replica read-contract verifier threads.
  threads.emplace_back([&]() {
    std::vector<std::string_view> batch_keys;
    batch_keys.reserve(keys.size());
    for (const auto& k : keys) batch_keys.emplace_back(k);
    while (!stop.load(std::memory_order_relaxed)) {
      const std::uint64_t now = common::NowMicros();
      master_engine.GetBatchVisit(batch_keys.data(), batch_keys.size(), now,
                                  [&](std::size_t, cache::StringLookupStatus, std::string_view) {
                                    read_ops.fetch_add(1, std::memory_order_relaxed);
                                  });
    }
  });

  auto run_replica_reader = [&](repl::SlaveReplicator* rep, std::uint64_t seed) {
    std::uint64_t st = seed;
    while (!stop.load(std::memory_order_relaxed)) {
      const std::uint64_t now = common::NowMicros();
      const std::string_view k0 = keys[NextRand(&st) % keys.size()];
      const std::string_view k1 = keys[NextRand(&st) % keys.size()];
      const auto r1 = test::ReadReplica(*rep, {"MGET", k0, k1}, now, true);
      if (r1.type == test::ResponseType::kError && r1.text.rfind("TRYAGAIN", 0) != 0) {
        failed.store(true, std::memory_order_relaxed);
      }
      const auto r2 = test::ReadReplica(*rep, {"EXISTS", k0, k1}, now, true);
      if (r2.type == test::ResponseType::kError && r2.text.rfind("TRYAGAIN", 0) != 0) {
        failed.store(true, std::memory_order_relaxed);
      }
      const auto r3 = test::ReadReplica(*rep, {"SCAN", "0", "COUNT", "16"}, now, true);
      if (r3.type == test::ResponseType::kError && r3.text.rfind("TRYAGAIN", 0) != 0) {
        failed.store(true, std::memory_order_relaxed);
      }
      read_ops.fetch_add(3, std::memory_order_relaxed);
    }
  };
  threads.emplace_back(run_replica_reader, &rep_a, 0xCCCC3333ULL);
  threads.emplace_back(run_replica_reader, &rep_b, 0xDDDD4444ULL);

  // Run concurrent chaos storm (covers real 1s EXPIRE transitions!).
  std::this_thread::sleep_for(std::chrono::milliseconds(storm_ms));
  stop.store(true, std::memory_order_relaxed);
  for (auto& t : threads) t.join();

  if (failed.load()) {
    std::cerr << "[FAIL] unexpected error during concurrent chaos phase\n";
    return 1;
  }

  // Quiesce & drain all remaining expirations and converge both replicas cleanly.
  master.SetGlobalBinlogBudget(std::size_t{1024} * 1024);
  master.Maintain();
  auto converge = [&](repl::SlaveReplicator* rep, const std::string& rid) -> bool {
    std::size_t last_frames = 0;
    for (int iter = 0; iter < 2048; ++iter) {
      const auto hello = repl::Frame::Hello(rid, repl::kProtocolVersion, rep->CurrentSessionId(),
                                            rep->Positions());
      const auto frames = master.Poll(hello, 2048);
      last_frames = frames.size();
      for (const auto& f : frames) {
        const auto dec = repl::DecodeFrame(repl::EncodeFrame(f));
        if (!dec.has_value() || !rep->EnqueueFrame(*dec)) {
          std::cerr << "[DIAG] " << rid << " EnqueueFrame failed at iter=" << iter
                    << " subcmd=" << static_cast<int>(f.subcmd) << " slot=" << f.slot_id
                    << " base_seq=" << f.base_seq << " rec_seq=" << f.record.seq << "\n";
          return false;
        }
      }
      const std::uint64_t now = common::NowMicros();
      bool all_online = true;
      for (const auto& k : keys) {
        const auto r = test::ReadReplica(*rep, {"TYPE", k}, now, true);
        if (r.type == test::ResponseType::kError) {
          all_online = false;
          break;
        }
      }
      if (all_online) return true;
    }
    std::cerr << "[DIAG] " << rid
              << " did not reach all_online after 2048 iters (last_frames=" << last_frames << ")\n";
    return false;
  };

  if (!converge(&rep_a, "rep-a") || !converge(&rep_b, "rep-b")) {
    std::cerr << "[FAIL] replicas failed to converge after concurrent chaos storm\n";
    return 1;
  }

  // Verify exact external convergence at a single frozen timestamp across master, rep_a, rep_b!
  const std::uint64_t check_now = common::NowMicros();
  for (const auto& k : keys) {
    const std::string mv = CanonicalKeyState(disp, master_engine, k, check_now);
    const std::string av = CanonicalKeyState(disp, rep_a_engine, k, check_now);
    const std::string bv = CanonicalKeyState(disp, rep_b_engine, k, check_now);
    if (mv != av || mv != bv) {
      std::cerr << "[FAIL] post-chaos divergence on key=" << k << "\n  master=" << mv
                << "\n  rep_a =" << av << "\n  rep_b =" << bv << "\n";
      return 1;
    }
  }

  std::cout << "[PASS] repl_expire_chaos_test: writes=" << write_ops.load()
            << " reads=" << read_ops.load() << " polls=" << poll_rounds.load()
            << " — master, rep_a, and rep_b converged identically\n";
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    return RunChaosTest(argc, argv);
  } catch (const std::exception& ex) {
    std::fprintf(stderr, "[FAIL] repl_expire_chaos_test exception: %s\n", ex.what());
    return 1;
  } catch (...) {
    std::fprintf(stderr, "[FAIL] repl_expire_chaos_test unknown exception\n");
    return 1;
  }
}
