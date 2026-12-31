#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

#include "common/checked_int.h"
#include "common/safety_annotations.h"
#include "immutable_container/immutable_hash_trie.h"
#include "immutable_container/imt_map.h"
#include "immutable_container/packed_string.h"
#include "immutable_container/ref_count_policy.h"
#include "immutable_container/shared_ptr.h"

namespace cache {

// Persistent 16-way B+Tree indexed by (score, member) with cached subtree counts
// and min/max scores. Leaves store scores, offsets, and member bytes in one flat
// allocation (zero per-entry heap/refcount overhead); branches store inline
// ChildRefs with string_view max_member backed by their immutable child subtree.
class ScoreBTree {
 public:
  static constexpr std::size_t kLeafMax = 32;
  static constexpr std::size_t kBranchMax = 16;

  struct EntryView {
    double score = 0.0;
    std::string_view member;
  };

  struct ScoreBound {
    double value = 0.0;
    bool inclusive = true;
  };

  static bool Less(double s1, std::string_view m1, double s2, std::string_view m2) noexcept {
    return s1 != s2 ? s1 < s2 : m1 < m2;
  }

  static bool BelowLower(double score, const ScoreBound& lower) noexcept {
    return lower.inclusive ? score < lower.value : score <= lower.value;
  }

  static bool AboveUpper(double score, const ScoreBound& upper) noexcept {
    return upper.inclusive ? score > upper.value : score >= upper.value;
  }

  static bool IsEmptyRange(const ScoreBound& lower, const ScoreBound& upper) noexcept {
    return lower.value > upper.value ||
           (lower.value == upper.value && (!lower.inclusive || !upper.inclusive));
  }

 private:
  struct Node;
  using NodePtr = immutable_container::SharedPtr<const Node>;

  struct ChildRef {
    double min_score = 0.0;
    double max_score = 0.0;
    std::string_view max_member;
    NodePtr child;
    std::uint32_t subtree_size = 0;
  };

  struct alignas(8) Node : public immutable_container::AtomicRefCount::Counter {
    struct Extent {
      std::size_t bytes;
    };

    std::uint32_t total_size = 0;
    std::uint16_t count = 0;
    std::uint8_t is_leaf = 0;
    std::uint8_t pad_ = 0;

    Node(bool leaf, std::uint16_t item_count, std::uint32_t size) noexcept
        : total_size(size), count(item_count), is_leaf(leaf ? 1 : 0) {}

    ~Node() noexcept {
      if (is_leaf == 0) {
        auto* kids = MutableChildren(this);
        for (std::uint16_t i = 0; i < count; ++i) {
          kids[i].~ChildRef();
        }
      }
    }

    Node(const Node&) = delete;
    Node& operator=(const Node&) = delete;

    static void* operator new(std::size_t, Extent extent) {
      return ::operator new(extent.bytes, std::align_val_t{alignof(Node)});
    }
    static void operator delete(void* ptr, Extent) noexcept { operator delete(ptr); }
    static void operator delete(void* ptr) noexcept {
      ::operator delete(ptr, std::align_val_t{alignof(Node)});
    }

    static ChildRef* MutableChildren(Node* node) noexcept {
      return reinterpret_cast<ChildRef*>(reinterpret_cast<char*>(node) + sizeof(Node));
    }
  };

  static_assert(sizeof(Node) == 16 && alignof(Node) == 8);
  static_assert(alignof(ChildRef) <= alignof(Node) && (sizeof(Node) % alignof(ChildRef)) == 0);
  static_assert(alignof(double) <= alignof(Node) && (sizeof(Node) % alignof(double)) == 0);

  static const double* LeafScores(const Node* node) noexcept {
    return reinterpret_cast<const double*>(reinterpret_cast<const char*>(node) + sizeof(Node));
  }

  static const std::uint32_t* LeafOffsets(const Node* node) noexcept {
    return reinterpret_cast<const std::uint32_t*>(reinterpret_cast<const char*>(node) +
                                                  sizeof(Node) + node->count * sizeof(double));
  }

  static const char* LeafArena(const Node* node) noexcept {
    return reinterpret_cast<const char*>(node) + sizeof(Node) + node->count * sizeof(double) +
           (static_cast<std::size_t>(node->count) + 1) * sizeof(std::uint32_t);
  }

  static std::string_view LeafMember(const Node* node, std::size_t i) noexcept {
    const std::uint32_t* offs = LeafOffsets(node);
    return {LeafArena(node) + offs[i], static_cast<std::size_t>(offs[i + 1] - offs[i])};
  }

  static const ChildRef* BranchChildren(const Node* node) noexcept {
    return reinterpret_cast<const ChildRef*>(reinterpret_cast<const char*>(node) + sizeof(Node));
  }

  static std::size_t LeafAllocationBytes(std::size_t n, std::size_t arena_bytes) {
    const std::size_t scores_bytes = common::CheckedMul(n, sizeof(double));
    const std::size_t offs_bytes =
        common::CheckedMul(common::CheckedAdd(n, std::size_t{1}), sizeof(std::uint32_t));
    const std::size_t payload = arena_bytes > 0 ? arena_bytes : std::size_t{1};
    return common::CheckedAdd(
        common::CheckedAdd(common::CheckedAdd(sizeof(Node), scores_bytes), offs_bytes), payload);
  }

  struct LeafBuffers {
    NodePtr owner;
    double* scores = nullptr;
    std::uint32_t* offs = nullptr;
    char* arena = nullptr;
  };

  static LeafBuffers AllocateLeaf(std::size_t n, std::size_t arena_bytes) {
    const auto item_count = common::CheckedCast<std::uint16_t>(n);
    const auto total_size = common::CheckedCast<std::uint32_t>(n);
    (void)common::CheckedCast<std::uint32_t>(arena_bytes);
    auto* node =
        new (Node::Extent{LeafAllocationBytes(n, arena_bytes)}) Node(true, item_count, total_size);
    NodePtr owner = NodePtr::Adopt(node);
    char* base = reinterpret_cast<char*>(node);
    auto* scores = ::new (base + sizeof(Node)) double[n];
    auto* offs = ::new (base + sizeof(Node) + n * sizeof(double)) std::uint32_t[n + 1];
    char* arena = ::new (base + sizeof(Node) + n * sizeof(double) +
                         (n + 1) * sizeof(std::uint32_t)) char[arena_bytes > 0 ? arena_bytes : 1];
    return LeafBuffers{std::move(owner), scores, offs, arena};
  }

  template <typename EntryAt>
  static NodePtr BuildLeaf(std::size_t n, std::size_t arena_bytes, EntryAt&& entry_at) {
    auto leaf = AllocateLeaf(n, arena_bytes);
    std::size_t pos = 0;
    leaf.offs[0] = 0;
    for (std::size_t i = 0; i < n; ++i) {
      const EntryView e = entry_at(i);
      leaf.scores[i] = e.score;
      if (!e.member.empty()) {
        const std::size_t next_pos = common::CheckedAdd(pos, e.member.size());
        if (next_pos > arena_bytes) {
          throw std::overflow_error("ScoreBTree leaf arena overflow");
        }
        std::memcpy(leaf.arena + pos, e.member.data(), e.member.size());
        pos = next_pos;
      }
      leaf.offs[i + 1] = common::CheckedCast<std::uint32_t>(pos);
    }
    return std::move(leaf.owner);
  }

  static NodePtr LeafInsertAt(const Node* leaf, std::size_t idx, double score,
                              std::string_view member) {
    const std::size_t old_n = leaf->count;
    const std::size_t new_n = old_n + 1;
    const double* old_scores = LeafScores(leaf);
    const std::uint32_t* old_offs = LeafOffsets(leaf);
    const char* old_arena = LeafArena(leaf);
    const std::size_t old_arena_bytes = old_offs[old_n];
    const std::size_t new_arena_bytes = common::CheckedAdd(old_arena_bytes, member.size());

    auto dst = AllocateLeaf(new_n, new_arena_bytes);
    if (idx > 0) std::memcpy(dst.scores, old_scores, idx * sizeof(double));
    dst.scores[idx] = score;
    if (idx < old_n) {
      std::memcpy(dst.scores + idx + 1, old_scores + idx, (old_n - idx) * sizeof(double));
    }

    const std::uint32_t prefix_bytes = old_offs[idx];
    const std::uint32_t mlen = common::CheckedCast<std::uint32_t>(member.size());
    std::memcpy(dst.offs, old_offs, (idx + 1) * sizeof(std::uint32_t));
    dst.offs[idx + 1] = prefix_bytes + mlen;
    for (std::size_t i = idx; i < old_n; ++i) {
      dst.offs[i + 2] = old_offs[i + 1] + mlen;
    }

    if (prefix_bytes > 0) std::memcpy(dst.arena, old_arena, prefix_bytes);
    if (mlen > 0) std::memcpy(dst.arena + prefix_bytes, member.data(), mlen);
    const std::size_t tail_bytes = old_arena_bytes - prefix_bytes;
    if (tail_bytes > 0) {
      std::memcpy(dst.arena + prefix_bytes + mlen, old_arena + prefix_bytes, tail_bytes);
    }
    return std::move(dst.owner);
  }

  static NodePtr LeafEraseAt(const Node* leaf, std::size_t idx) {
    const std::size_t old_n = leaf->count;
    const std::size_t new_n = old_n - 1;
    const double* old_scores = LeafScores(leaf);
    const std::uint32_t* old_offs = LeafOffsets(leaf);
    const char* old_arena = LeafArena(leaf);
    const std::uint32_t drop_begin = old_offs[idx];
    const std::uint32_t drop_end = old_offs[idx + 1];
    const std::uint32_t drop_len = drop_end - drop_begin;
    const std::size_t new_arena_bytes = old_offs[old_n] - drop_len;

    auto dst = AllocateLeaf(new_n, new_arena_bytes);
    if (idx > 0) std::memcpy(dst.scores, old_scores, idx * sizeof(double));
    if (idx + 1 < old_n) {
      std::memcpy(dst.scores + idx, old_scores + idx + 1, (old_n - idx - 1) * sizeof(double));
    }

    std::memcpy(dst.offs, old_offs, (idx + 1) * sizeof(std::uint32_t));
    for (std::size_t i = idx + 1; i <= old_n; ++i) {
      dst.offs[i - 1] = old_offs[i] - drop_len;
    }

    if (drop_begin > 0) std::memcpy(dst.arena, old_arena, drop_begin);
    const std::size_t tail_bytes = old_offs[old_n] - drop_end;
    if (tail_bytes > 0) std::memcpy(dst.arena + drop_begin, old_arena + drop_end, tail_bytes);
    return std::move(dst.owner);
  }

  static NodePtr MergeLeaves(const Node* left, const Node* right) {
    const std::size_t ln = left->count;
    const std::size_t rn = right->count;
    const std::size_t total_n = ln + rn;
    const std::uint32_t* loffs = LeafOffsets(left);
    const std::uint32_t* roffs = LeafOffsets(right);
    const std::uint32_t lbytes = loffs[ln];
    const std::uint32_t rbytes = roffs[rn];
    const std::size_t arena_bytes = static_cast<std::size_t>(lbytes) + rbytes;

    auto dst = AllocateLeaf(total_n, arena_bytes);
    std::memcpy(dst.scores, LeafScores(left), ln * sizeof(double));
    std::memcpy(dst.scores + ln, LeafScores(right), rn * sizeof(double));
    std::memcpy(dst.offs, loffs, (ln + 1) * sizeof(std::uint32_t));
    for (std::size_t i = 1; i <= rn; ++i) dst.offs[ln + i] = lbytes + roffs[i];
    if (lbytes > 0) std::memcpy(dst.arena, LeafArena(left), lbytes);
    if (rbytes > 0) std::memcpy(dst.arena + lbytes, LeafArena(right), rbytes);
    return std::move(dst.owner);
  }

  static bool CanMergeLeaves(const ChildRef& left, const ChildRef& right) noexcept {
    constexpr std::size_t kLeafMergeCap = (kLeafMax * 3) / 4;
    if (left.child->is_leaf == 0 || right.child->is_leaf == 0) return false;
    if (static_cast<std::size_t>(left.subtree_size) + right.subtree_size > kLeafMergeCap) {
      return false;
    }
    const Node* l = left.child.get();
    const Node* r = right.child.get();
    const std::uint64_t merged_bytes =
        static_cast<std::uint64_t>(LeafOffsets(l)[l->count]) + LeafOffsets(r)[r->count];
    return std::in_range<std::uint32_t>(merged_bytes);
  }

  static NodePtr MakeBranch(ChildRef* kids, std::size_t n) {
    std::size_t total = 0;
    for (std::size_t i = 0; i < n; ++i) {
      total = common::CheckedAdd(total, static_cast<std::size_t>(kids[i].subtree_size));
    }
    const auto total_u32 = common::CheckedCast<std::uint32_t>(total);
    const std::size_t bytes =
        common::CheckedAdd(sizeof(Node), common::CheckedMul(n, sizeof(ChildRef)));
    auto* node = new (Node::Extent{bytes}) Node(false, 0, total_u32);
    NodePtr owner = NodePtr::Adopt(node);
    ChildRef* dst = Node::MutableChildren(node);
    for (std::size_t i = 0; i < n; ++i) {
      ::new (&dst[i]) ChildRef(std::move(kids[i]));
      node->count = common::CheckedCast<std::uint16_t>(i + 1);
    }
    return owner;
  }

  static ChildRef MakeChildRef(NodePtr child) noexcept {
    const Node* raw = child.get();
    if (raw->is_leaf != 0) {
      const double* scores = LeafScores(raw);
      const std::size_t last = raw->count - 1;
      const double min_s = scores[0];
      const double max_s = scores[last];
      const std::string_view max_m = LeafMember(raw, last);
      const std::uint32_t sz = raw->total_size;
      return ChildRef{min_s, max_s, max_m, std::move(child), sz};
    }
    const ChildRef* kids = BranchChildren(raw);
    const std::size_t last = raw->count - 1;
    const double min_s = kids[0].min_score;
    const double max_s = kids[last].max_score;
    const std::string_view max_m = kids[last].max_member;
    const std::uint32_t sz = raw->total_size;
    return ChildRef{min_s, max_s, max_m, std::move(child), sz};
  }

  static std::size_t LeafLowerBound(const Node* leaf, double score,
                                    std::string_view member) noexcept {
    const double* scores = LeafScores(leaf);
    std::size_t lo = 0;
    std::size_t hi = leaf->count;
    while (lo < hi) {
      const std::size_t mid = lo + (hi - lo) / 2;
      if (Less(scores[mid], LeafMember(leaf, mid), score, member)) {
        lo = mid + 1;
      } else {
        hi = mid;
      }
    }
    return lo;
  }

  static std::pair<NodePtr, NodePtr> InsertNode(const NodePtr& node, double score,
                                                std::string_view member) {
    const Node* raw = node.get();
    if (raw->is_leaf != 0) {
      const std::size_t n = raw->count;
      const std::size_t idx = LeafLowerBound(raw, score, member);
      if (idx < n && LeafScores(raw)[idx] == score && LeafMember(raw, idx) == member) {
        return {node, {}};
      }
      if (n < kLeafMax) {
        return {LeafInsertAt(raw, idx, score, member), {}};
      }
      const std::size_t total = n + 1;
      const std::size_t mid = total / 2;
      const double* old_scores = LeafScores(raw);
      auto entry_at = [&](std::size_t pos) noexcept -> EntryView {
        if (pos < idx) return {old_scores[pos], LeafMember(raw, pos)};
        if (pos == idx) return {score, member};
        return {old_scores[pos - 1], LeafMember(raw, pos - 1)};
      };
      std::size_t left_bytes = 0;
      for (std::size_t i = 0; i < mid; ++i) {
        left_bytes = common::CheckedAdd(left_bytes, entry_at(i).member.size());
      }
      std::size_t right_bytes = 0;
      for (std::size_t i = mid; i < total; ++i) {
        right_bytes = common::CheckedAdd(right_bytes, entry_at(i).member.size());
      }
      NodePtr left = BuildLeaf(mid, left_bytes, entry_at);
      NodePtr right =
          BuildLeaf(total - mid, right_bytes, [&](std::size_t i) { return entry_at(mid + i); });
      return {std::move(left), std::move(right)};
    }

    const ChildRef* kids = BranchChildren(raw);
    const std::size_t n = raw->count;
    std::size_t idx = 0;
    while (idx + 1 < n && Less(kids[idx].max_score, kids[idx].max_member, score, member)) {
      ++idx;
    }
    auto [left_child, right_child] = InsertNode(kids[idx].child, score, member);
    if (!right_child && left_child.get() == kids[idx].child.get()) {
      return {node, {}};
    }

    ChildRef next[kBranchMax + 1];
    std::size_t next_n = 0;
    for (std::size_t i = 0; i < idx; ++i) next[next_n++] = kids[i];
    next[next_n++] = MakeChildRef(std::move(left_child));
    if (right_child) next[next_n++] = MakeChildRef(std::move(right_child));
    for (std::size_t i = idx + 1; i < n; ++i) next[next_n++] = kids[i];

    if (next_n <= kBranchMax) {
      return {MakeBranch(next, next_n), {}};
    }
    const std::size_t mid = next_n / 2;
    return {MakeBranch(next, mid), MakeBranch(next + mid, next_n - mid)};
  }

  static NodePtr EraseNode(const NodePtr& node, double score, std::string_view member) {
    if (!node) return {};
    const Node* raw = node.get();
    if (raw->is_leaf != 0) {
      const std::size_t n = raw->count;
      const std::size_t idx = LeafLowerBound(raw, score, member);
      if (idx == n || LeafScores(raw)[idx] != score || LeafMember(raw, idx) != member) {
        return node;
      }
      if (n == 1) return {};
      return LeafEraseAt(raw, idx);
    }

    const ChildRef* kids = BranchChildren(raw);
    const std::size_t n = raw->count;
    std::size_t idx = 0;
    while (idx < n && Less(kids[idx].max_score, kids[idx].max_member, score, member)) {
      ++idx;
    }
    if (idx >= n) return node;
    NodePtr updated = EraseNode(kids[idx].child, score, member);
    if (updated.get() == kids[idx].child.get()) return node;

    ChildRef next[kBranchMax];
    std::size_t next_n = 0;
    for (std::size_t i = 0; i < idx; ++i) next[next_n++] = kids[i];
    const bool kept_updated = static_cast<bool>(updated);
    if (updated) next[next_n++] = MakeChildRef(std::move(updated));
    for (std::size_t i = idx + 1; i < n; ++i) next[next_n++] = kids[i];

    constexpr std::size_t kLeafMergeTrigger = kLeafMax / 4;
    if (kept_updated && next[idx].child->is_leaf != 0 &&
        next[idx].subtree_size <= kLeafMergeTrigger) {
      if (idx + 1 < next_n && CanMergeLeaves(next[idx], next[idx + 1])) {
        next[idx] = MakeChildRef(MergeLeaves(next[idx].child.get(), next[idx + 1].child.get()));
        for (std::size_t i = idx + 1; i + 1 < next_n; ++i) next[i] = std::move(next[i + 1]);
        --next_n;
      } else if (idx > 0 && CanMergeLeaves(next[idx - 1], next[idx])) {
        next[idx - 1] = MakeChildRef(MergeLeaves(next[idx - 1].child.get(), next[idx].child.get()));
        for (std::size_t i = idx; i + 1 < next_n; ++i) next[i] = std::move(next[i + 1]);
        --next_n;
      }
    }

    if (next_n == 0) return {};
    if (next_n == 1) return std::move(next[0].child);
    return MakeBranch(next, next_n);
  }

  template <typename Fn>
  static void VisitRankForward(const Node* node, std::size_t begin, std::size_t end, Fn&& fn) {
    if (node->is_leaf != 0) {
      const double* scores = LeafScores(node);
      for (std::size_t i = begin; i < end; ++i) {
        fn(LeafMember(node, i), scores[i]);
      }
      return;
    }
    const ChildRef* kids = BranchChildren(node);
    std::size_t off = 0;
    for (std::size_t i = 0; i < node->count; ++i) {
      const ChildRef& c = kids[i];
      const std::size_t sz = c.subtree_size;
      if (off + sz > begin && off < end) {
        const std::size_t cb = begin > off ? begin - off : 0;
        const std::size_t ce = std::min(end - off, sz);
        VisitRankForward(c.child.get(), cb, ce, fn);
      }
      off += sz;
      if (off >= end) break;
    }
  }

  template <typename Fn>
  static void VisitRankReverse(const Node* node, std::size_t begin, std::size_t end, Fn&& fn) {
    if (node->is_leaf != 0) {
      const double* scores = LeafScores(node);
      for (std::size_t i = end; i > begin; --i) {
        fn(LeafMember(node, i - 1), scores[i - 1]);
      }
      return;
    }
    const ChildRef* kids = BranchChildren(node);
    std::size_t off = node->total_size;
    for (std::size_t ci = node->count; ci > 0; --ci) {
      const ChildRef& c = kids[ci - 1];
      const std::size_t sz = c.subtree_size;
      off -= sz;
      if (off + sz > begin && off < end) {
        const std::size_t cb = begin > off ? begin - off : 0;
        const std::size_t ce = std::min(end - off, sz);
        VisitRankReverse(c.child.get(), cb, ce, fn);
      }
      if (off <= begin) break;
    }
  }

  template <typename Fn>
  static bool VisitScoreForward(const Node* node, const ScoreBound& lower, const ScoreBound& upper,
                                Fn&& fn) {
    if (node->is_leaf != 0) {
      const double* scores = LeafScores(node);
      for (std::size_t i = 0; i < node->count; ++i) {
        if (BelowLower(scores[i], lower)) continue;
        if (AboveUpper(scores[i], upper)) return false;
        if (!fn(LeafMember(node, i), scores[i])) return false;
      }
      return true;
    }
    const ChildRef* kids = BranchChildren(node);
    for (std::size_t i = 0; i < node->count; ++i) {
      const ChildRef& c = kids[i];
      if (BelowLower(c.max_score, lower)) continue;
      if (AboveUpper(c.min_score, upper)) return false;
      if (!VisitScoreForward(c.child.get(), lower, upper, fn)) return false;
    }
    return true;
  }

  template <typename Fn>
  static bool VisitScoreReverse(const Node* node, const ScoreBound& lower, const ScoreBound& upper,
                                Fn&& fn) {
    if (node->is_leaf != 0) {
      const double* scores = LeafScores(node);
      for (std::size_t i = node->count; i > 0; --i) {
        const double s = scores[i - 1];
        if (AboveUpper(s, upper)) continue;
        if (BelowLower(s, lower)) return false;
        if (!fn(LeafMember(node, i - 1), s)) return false;
      }
      return true;
    }
    const ChildRef* kids = BranchChildren(node);
    for (std::size_t i = node->count; i > 0; --i) {
      const ChildRef& c = kids[i - 1];
      if (AboveUpper(c.min_score, upper)) continue;
      if (BelowLower(c.max_score, lower)) return false;
      if (!VisitScoreReverse(c.child.get(), lower, upper, fn)) return false;
    }
    return true;
  }

  static std::int64_t CountNode(const Node* node, const ScoreBound& lower,
                                const ScoreBound& upper) noexcept {
    if (node == nullptr) return 0;
    if (node->is_leaf != 0) {
      const double* scores = LeafScores(node);
      std::int64_t count = 0;
      for (std::size_t i = 0; i < node->count; ++i) {
        if (BelowLower(scores[i], lower)) continue;
        if (AboveUpper(scores[i], upper)) break;
        ++count;
      }
      return count;
    }
    const ChildRef* kids = BranchChildren(node);
    std::int64_t count = 0;
    for (std::size_t i = 0; i < node->count; ++i) {
      const ChildRef& c = kids[i];
      if (BelowLower(c.max_score, lower)) continue;
      if (AboveUpper(c.min_score, upper)) break;
      if (!BelowLower(c.min_score, lower) && !AboveUpper(c.max_score, upper)) {
        count += static_cast<std::int64_t>(c.subtree_size);
      } else {
        count += CountNode(c.child.get(), lower, upper);
      }
    }
    return count;
  }

  static std::optional<std::size_t> FindRankNode(const Node* node, double score,
                                                 std::string_view member) noexcept {
    std::size_t before = 0;
    const Node* cur = node;
    while (cur != nullptr) {
      if (cur->is_leaf != 0) {
        const std::size_t idx = LeafLowerBound(cur, score, member);
        if (idx == cur->count || LeafScores(cur)[idx] != score || LeafMember(cur, idx) != member) {
          return std::nullopt;
        }
        return before + idx;
      }
      const ChildRef* kids = BranchChildren(cur);
      const std::size_t n = cur->count;
      std::size_t idx = 0;
      while (idx < n && Less(kids[idx].max_score, kids[idx].max_member, score, member)) {
        before += kids[idx].subtree_size;
        ++idx;
      }
      if (idx >= n) return std::nullopt;
      cur = kids[idx].child.get();
    }
    return std::nullopt;
  }

  NodePtr root_;

  explicit ScoreBTree(NodePtr root) noexcept : root_(std::move(root)) {}

 public:
  ScoreBTree() = default;

  bool Empty() const noexcept { return !root_; }
  std::size_t Size() const noexcept { return root_ ? root_->total_size : 0; }

  static ScoreBTree BuildFromSorted(const std::vector<EntryView>& sorted_entries) {
    if (sorted_entries.empty()) return {};
    constexpr std::size_t kTargetLeaf = 24;
    std::vector<NodePtr> level;
    level.reserve((sorted_entries.size() + kTargetLeaf - 1) / kTargetLeaf);
    for (std::size_t i = 0; i < sorted_entries.size(); i += kTargetLeaf) {
      const std::size_t end = std::min(sorted_entries.size(), i + kTargetLeaf);
      std::size_t arena_bytes = 0;
      for (std::size_t j = i; j < end; ++j) {
        arena_bytes = common::CheckedAdd(arena_bytes, sorted_entries[j].member.size());
      }
      level.push_back(
          BuildLeaf(end - i, arena_bytes, [&](std::size_t k) { return sorted_entries[i + k]; }));
    }
    while (level.size() > 1) {
      constexpr std::size_t kTargetBranch = 12;
      static_assert(kTargetBranch + 1 <= kBranchMax);
      std::vector<NodePtr> parents;
      parents.reserve((level.size() + kTargetBranch - 1) / kTargetBranch);
      for (std::size_t i = 0; i < level.size();) {
        std::size_t end = std::min(level.size(), i + kTargetBranch);
        if (level.size() - end == 1) end = level.size();
        ChildRef kids[kTargetBranch + 1];
        const std::size_t kn = end - i;
        for (std::size_t j = 0; j < kn; ++j) kids[j] = MakeChildRef(std::move(level[i + j]));
        parents.push_back(MakeBranch(kids, kn));
        i = end;
      }
      level = std::move(parents);
    }
    return ScoreBTree(std::move(level[0]));
  }

  ScoreBTree Insert(double score, std::string_view member) const {
    if (!root_) {
      return ScoreBTree(
          BuildLeaf(1, member.size(), [&](std::size_t) -> EntryView { return {score, member}; }));
    }
    auto [left, right] = InsertNode(root_, score, member);
    if (!right) return ScoreBTree(std::move(left));
    ChildRef kids[2] = {MakeChildRef(std::move(left)), MakeChildRef(std::move(right))};
    return ScoreBTree(MakeBranch(kids, 2));
  }

  ScoreBTree Erase(double score, std::string_view member) const {
    if (!root_) return {};
    return ScoreBTree(EraseNode(root_, score, member));
  }

  template <typename Fn>
  void VisitByRank(std::size_t begin, std::size_t end, bool rev, Fn&& fn) const {
    if (!root_ || begin >= end) return;
    const std::size_t total = root_->total_size;
    if (begin >= total) return;
    const std::size_t clamped_end = std::min(end, total);
    if (!rev) {
      VisitRankForward(root_.get(), begin, clamped_end, std::forward<Fn>(fn));
    } else {
      VisitRankReverse(root_.get(), total - clamped_end, total - begin, std::forward<Fn>(fn));
    }
  }

  template <typename Fn>
  void VisitByScore(const ScoreBound& lower, const ScoreBound& upper, bool rev, Fn&& fn) const {
    if (!root_ || IsEmptyRange(lower, upper)) return;
    if (!rev) {
      (void)VisitScoreForward(root_.get(), lower, upper, std::forward<Fn>(fn));
    } else {
      (void)VisitScoreReverse(root_.get(), lower, upper, std::forward<Fn>(fn));
    }
  }

  std::int64_t CountByScore(const ScoreBound& lower, const ScoreBound& upper) const noexcept {
    if (!root_ || IsEmptyRange(lower, upper)) return 0;
    return CountNode(root_.get(), lower, upper);
  }

  std::optional<std::int64_t> Rank(double score, std::string_view member, bool rev) const noexcept {
    if (!root_) return std::nullopt;
    const auto fwd = FindRankNode(root_.get(), score, member);
    if (!fwd) return std::nullopt;
    return rev ? static_cast<std::int64_t>(root_->total_size - 1 - *fwd)
               : static_cast<std::int64_t>(*fwd);
  }
};

// Persistent ZSet holding O(1) member->score AdaptiveImmutableHash plus an
// automatic ScoreBTree once size exceeds kIndexThreshold (128). Handle size is
// 8 bytes (single SharedPtr), keeping sizeof(RedisObject) == 32.
class IndexedZSet {
 public:
  using Policy = immutable_container::HashTriePolicy<128, 4096, 3, 32, 2048>;
  using Backend =
      immutable_container::AdaptiveImmutableHash<double, immutable_container::AtomicRefCount,
                                                 Policy>;
  using MemberMap = immutable_container::ImtMap<immutable_container::PackedString, double,
                                                immutable_container::PackedStringLess,
                                                immutable_container::AtomicRefCount, Backend>;

  using ScoreBound = ScoreBTree::ScoreBound;
  using EntryView = ScoreBTree::EntryView;
  static constexpr std::size_t kIndexThreshold = 128;

 private:
  struct State : public immutable_container::AtomicRefCount::Counter {
    MemberMap members;
    ScoreBTree by_score;

    State(MemberMap m, ScoreBTree s) noexcept : members(std::move(m)), by_score(std::move(s)) {}
  };

  using StatePtr = immutable_container::SharedPtr<const State>;

  static ScoreBTree BuildIndex(const MemberMap& members) {
    if (members.Size() <= kIndexThreshold) return {};
    std::vector<ScoreBTree::EntryView> entries;
    entries.reserve(members.Size());
    members.ForEachView(
        [&](std::string_view m, double s) { entries.push_back(ScoreBTree::EntryView{s, m}); });
    std::sort(entries.begin(), entries.end(),
              [](const ScoreBTree::EntryView& a, const ScoreBTree::EntryView& b) {
                return ScoreBTree::Less(a.score, a.member, b.score, b.member);
              });
    return ScoreBTree::BuildFromSorted(entries);
  }

  static IndexedZSet MakeState(MemberMap members, ScoreBTree by_score) {
    if (members.Empty()) return {};
    return IndexedZSet(StatePtr::Adopt(new State(std::move(members), std::move(by_score))));
  }

  static void SortPrefix(std::span<EntryView> entries, std::size_t end, bool rev) noexcept {
    const auto cmp = [rev](const EntryView& a, const EntryView& b) noexcept {
      return rev ? ScoreBTree::Less(b.score, b.member, a.score, a.member)
                 : ScoreBTree::Less(a.score, a.member, b.score, b.member);
    };
    if (end < entries.size()) {
      std::ranges::partial_sort(entries, entries.begin() + static_cast<std::ptrdiff_t>(end), cmp);
    } else {
      std::ranges::sort(entries, cmp);
    }
  }

  explicit IndexedZSet(StatePtr state) noexcept : state_(std::move(state)) {}

  StatePtr state_;

 public:
  IndexedZSet() = default;

  bool Empty() const noexcept { return !state_ || state_->members.Empty(); }
  std::size_t Size() const noexcept { return state_ ? state_->members.Size() : 0; }
  bool IsCompact() const noexcept { return !state_ || state_->members.IsCompact(); }
  bool HasScoreIndex() const noexcept { return state_ && !state_->by_score.Empty(); }
  std::size_t ScoreIndexSize() const noexcept { return state_ ? state_->by_score.Size() : 0; }

  std::optional<std::int64_t> Rank(std::string_view member, bool rev) const noexcept {
    const double* target = FindAs(member);
    if (target == nullptr) return std::nullopt;
    const double score = *target;
    if (!state_->by_score.Empty()) {
      return state_->by_score.Rank(score, member, rev);
    }
    std::int64_t rank = 0;
    state_->members.ForEachView([&](std::string_view m, double s) {
      const bool before =
          rev ? ScoreBTree::Less(score, member, s, m) : ScoreBTree::Less(s, m, score, member);
      if (before) ++rank;
    });
    return rank;
  }

  std::int64_t CountByScore(const ScoreBound& lower, const ScoreBound& upper) const noexcept {
    if (!state_ || ScoreBTree::IsEmptyRange(lower, upper)) return 0;
    if (!state_->by_score.Empty()) {
      return state_->by_score.CountByScore(lower, upper);
    }
    std::int64_t count = 0;
    state_->members.ForEachView([&](std::string_view, double score) {
      if (!ScoreBTree::BelowLower(score, lower) && !ScoreBTree::AboveUpper(score, upper)) {
        ++count;
      }
    });
    return count;
  }

  template <typename Fn>
  void VisitByRank(std::size_t begin, std::size_t end, bool rev, Fn&& fn) const {
    if (!state_ || begin >= end) return;
    const std::size_t total = state_->members.Size();
    if (begin >= total) return;
    const std::size_t clamped_end = std::min(end, total);
    if (!state_->by_score.Empty()) {
      state_->by_score.VisitByRank(begin, clamped_end, rev, std::forward<Fn>(fn));
      return;
    }
    std::array<EntryView, kIndexThreshold> entries;
    std::size_t n = 0;
    state_->members.ForEachView(
        [&](std::string_view m, double s) { entries[n++] = EntryView{s, m}; });
    SortPrefix(std::span<EntryView>(entries).first(n), clamped_end, rev);
    for (std::size_t i = begin; i < clamped_end; ++i) {
      fn(entries[i].member, entries[i].score);
    }
  }

  template <typename Fn>
  void CollectByScore(const ScoreBound& lower, const ScoreBound& upper, bool rev, std::size_t skip,
                      std::size_t max_take, Fn&& fn) const {
    if (!state_ || max_take == 0 || ScoreBTree::IsEmptyRange(lower, upper)) {
      fn(std::span<const EntryView>{});
      return;
    }
    if (!state_->by_score.Empty()) {
      constexpr std::size_t kStackScoreRangeLimit = 64;
      std::array<EntryView, kStackScoreRangeLimit> stack_buf;
      std::vector<EntryView> heap_buf;
      const bool use_stack = max_take <= kStackScoreRangeLimit;
      std::size_t seen = 0;
      std::size_t count = 0;
      state_->by_score.VisitByScore(lower, upper, rev, [&](std::string_view m, double s) {
        if (seen++ < skip) return true;
        if (use_stack) {
          stack_buf[count++] = EntryView{s, m};
        } else {
          heap_buf.push_back(EntryView{s, m});
          ++count;
        }
        return count < max_take;
      });
      const std::span<const EntryView> result =
          use_stack ? std::span<const EntryView>(stack_buf).first(count)
                    : std::span<const EntryView>(heap_buf);
      fn(result);
      return;
    }
    std::array<EntryView, kIndexThreshold> entries;
    std::size_t n = 0;
    state_->members.ForEachView([&](std::string_view m, double s) {
      if (!ScoreBTree::BelowLower(s, lower) && !ScoreBTree::AboveUpper(s, upper)) {
        entries[n++] = EntryView{s, m};
      }
    });
    if (skip >= n) {
      fn(std::span<const EntryView>{});
      return;
    }
    const std::size_t take = std::min(max_take, n - skip);
    const auto span = std::span<EntryView>(entries).first(n);
    SortPrefix(span, skip + take, rev);
    fn(span.subspan(skip, take));
  }

  const double* FindAs(std::string_view member) const noexcept CACHE_LIFETIMEBOUND {
    return state_ ? state_->members.FindAs(member) : nullptr;
  }

  bool ContainsAs(std::string_view member) const noexcept {
    return state_ && state_->members.ContainsAs(member);
  }

  template <typename Fn>
  void ForEachView(Fn&& fn) const {
    if (state_) state_->members.ForEachView(std::forward<Fn>(fn));
  }

  IndexedZSet SetView(std::string_view member, double score) const {
    const double* prev = FindAs(member);
    MemberMap next_members =
        state_ ? state_->members.SetView(member, score) : MemberMap{}.SetView(member, score);
    if (next_members.Size() <= kIndexThreshold) {
      return MakeState(std::move(next_members), {});
    }
    if (!state_ || state_->by_score.Empty()) {
      ScoreBTree built = BuildIndex(next_members);
      return MakeState(std::move(next_members), std::move(built));
    }
    ScoreBTree next_score = state_->by_score;
    if (prev != nullptr) {
      if (*prev == score) return MakeState(std::move(next_members), std::move(next_score));
      next_score = next_score.Erase(*prev, member);
    }
    next_score = next_score.Insert(score, member);
    return MakeState(std::move(next_members), std::move(next_score));
  }

  template <typename EntryAt>
  IndexedZSet SetBatchViews(std::size_t count, EntryAt&& entry_at) const {
    MemberMap next_members = state_ ? state_->members.SetBatchViews(count, entry_at)
                                    : MemberMap{}.SetBatchViews(count, entry_at);
    if (next_members.Size() <= kIndexThreshold) {
      return MakeState(std::move(next_members), {});
    }
    if (!state_ || state_->by_score.Empty() || count * 4 >= next_members.Size()) {
      ScoreBTree built = BuildIndex(next_members);
      return MakeState(std::move(next_members), std::move(built));
    }
    ScoreBTree next_score = state_->by_score;
    for (std::size_t i = 0; i < count; ++i) {
      const auto [m, unused_score] = entry_at(i);
      (void)unused_score;
      const double* final_score = next_members.FindAs(m);
      if (final_score == nullptr) continue;
      const double* prev = state_->members.FindAs(m);
      if (prev != nullptr) {
        if (*prev == *final_score) continue;
        next_score = next_score.Erase(*prev, m);
      }
      next_score = next_score.Insert(*final_score, m);
    }
    return MakeState(std::move(next_members), std::move(next_score));
  }

  template <typename ForwardIt>
  IndexedZSet EraseBatch(ForwardIt first, ForwardIt last) const {
    if (!state_) return {};
    MemberMap next_members = state_->members.EraseBatch(first, last);
    if (next_members.Empty()) return {};
    if (next_members.Size() <= kIndexThreshold) {
      return MakeState(std::move(next_members), {});
    }
    ScoreBTree next_score = state_->by_score;
    for (auto it = first; it != last; ++it) {
      const double* prev = state_->members.FindAs(*it);
      if (prev != nullptr) next_score = next_score.Erase(*prev, *it);
    }
    return MakeState(std::move(next_members), std::move(next_score));
  }

  template <typename EntryAt>
  static IndexedZSet FromEntryViews(std::size_t count, EntryAt&& entry_at) {
    MemberMap members = MemberMap::FromEntryViews(count, std::forward<EntryAt>(entry_at));
    ScoreBTree by_score = BuildIndex(members);
    return MakeState(std::move(members), std::move(by_score));
  }
};

static_assert(sizeof(IndexedZSet) == 8, "IndexedZSet handle must be a single SharedPtr");

}  // namespace cache
