#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
REPO_ROOT=$(cd "$SCRIPT_DIR/.." && pwd)
LINT_SCRIPT="$REPO_ROOT/scripts/lint.sh"

TMP_DIR=$(mktemp -d "${TMPDIR:-/tmp}/cache_server_lint_self_test.XXXXXX")
cleanup() {
  rm -rf "$TMP_DIR"
}
trap cleanup EXIT

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

# 1. Verify clang-format check rejects invalid formatting and accepts valid formatting.
BAD_FMT="$TMP_DIR/bad_format.cpp"
GOOD_FMT="$TMP_DIR/good_format.cpp"

cat >"$BAD_FMT" <<'EOF'
int   Add(int a,int b){
return a+b;
}
EOF

cat >"$GOOD_FMT" <<'EOF'
int Add(int a, int b) { return a + b; }
EOF

set +e
fmt_bad_out=$(bash "$LINT_SCRIPT" check-format "$BAD_FMT" 2>&1)
fmt_bad_rc=$?
set -e
if [ "$fmt_bad_rc" -eq 0 ]; then
  fail "check-format unexpectedly accepted invalid formatting"
fi
if ! printf '%s\n' "$fmt_bad_out" | grep -q "make format"; then
  fail "check-format failure did not include repair hint ('make format'): $fmt_bad_out"
fi

if ! bash "$LINT_SCRIPT" check-format "$GOOD_FMT"; then
  fail "check-format unexpectedly rejected valid formatting"
fi

# 2. Verify compiler warning flags reject violations and accept clean code.
CXX_BIN="${CXX:-c++}"
WARN_FLAGS=(
  -std=c++17
  -fsyntax-only
  -Wall
  -Wextra
  -Wpedantic
  -Wconversion
  -Wsign-conversion
  -Wshadow
  -Wcast-qual
  -Wcast-align
  -Wold-style-cast
  -Wnon-virtual-dtor
  -Woverloaded-virtual
  -Wformat=2
  -Wimplicit-fallthrough
  -Wnull-dereference
  -Wundef
  -Werror
)

BAD_WARN="$TMP_DIR/bad_warn.cpp"
BAD_CONV="$TMP_DIR/bad_conversion.cpp"
BAD_SIGN_CONV="$TMP_DIR/bad_sign_conversion.cpp"
BAD_OLD_CAST="$TMP_DIR/bad_old_style_cast.cpp"
BAD_CAST_QUAL="$TMP_DIR/bad_cast_qual.cpp"
GOOD_WARN="$TMP_DIR/good_warn.cpp"

cat >"$BAD_WARN" <<'EOF'
int ShadowExample(int x) {
  int total = x;
  {
    int x = 2;
    total += x;
  }
  return total;
}
EOF

cat >"$BAD_CONV" <<'EOF'
#include <cstddef>
#include <cstdint>

std::uint32_t NarrowExample(std::size_t n) { return n; }
EOF

cat >"$BAD_SIGN_CONV" <<'EOF'
#include <cstddef>

std::size_t SignConvExample(int n) { return n; }
EOF

cat >"$BAD_OLD_CAST" <<'EOF'
#include <cstddef>

int OldStyleCastExample(std::size_t n) { return (int)n; }
EOF

cat >"$BAD_CAST_QUAL" <<'EOF'
int* DropConstExample(const int* p) { return (int*)p; }
EOF

cat >"$GOOD_WARN" <<'EOF'
#include <cstddef>
#include <cstdint>

int CleanExample(int x) {
  int total = x;
  {
    int delta = 2;
    total += delta;
  }
  return total;
}

std::uint32_t ExplicitNarrowExample(std::size_t n) { return static_cast<std::uint32_t>(n); }

std::size_t ExplicitSignExample(int n) { return n > 0 ? static_cast<std::size_t>(n) : 0; }
EOF

if "$CXX_BIN" "${WARN_FLAGS[@]}" "$BAD_WARN" >/dev/null 2>&1; then
  fail "compiler warnings unexpectedly accepted shadowed variable"
fi

if "$CXX_BIN" "${WARN_FLAGS[@]}" "$BAD_CONV" >/dev/null 2>&1; then
  fail "compiler warnings unexpectedly accepted implicit narrowing conversion"
fi

if "$CXX_BIN" "${WARN_FLAGS[@]}" "$BAD_SIGN_CONV" >/dev/null 2>&1; then
  fail "compiler warnings unexpectedly accepted implicit sign conversion"
fi

if "$CXX_BIN" "${WARN_FLAGS[@]}" "$BAD_OLD_CAST" >/dev/null 2>&1; then
  fail "compiler warnings unexpectedly accepted C-style cast"
fi

if "$CXX_BIN" -std=c++17 -fsyntax-only -Wcast-qual -Werror "$BAD_CAST_QUAL" >/dev/null 2>&1; then
  fail "compiler warnings unexpectedly accepted cast dropping const qualifier"
fi

if ! "$CXX_BIN" "${WARN_FLAGS[@]}" "$GOOD_WARN" >/dev/null 2>&1; then
  fail "compiler warnings unexpectedly rejected clean code"
fi

# 2b. Verify Clang thread-safety analysis rejects unguarded access, missing REQUIRES, and violated EXCLUDES.
if "$CXX_BIN" --version 2>&1 | grep -qi "clang"; then
  BAD_TSA_UNGUARDED="$TMP_DIR/bad_tsa_unguarded.cpp"
  BAD_TSA_REQUIRES="$TMP_DIR/bad_tsa_requires.cpp"
  BAD_TSA_EXCLUDES="$TMP_DIR/bad_tsa_excludes.cpp"
  GOOD_TSA="$TMP_DIR/good_tsa.cpp"

  cat >"$BAD_TSA_UNGUARDED" <<'EOF'
#include "common/safety_annotations.h"

struct Counter {
  common::Mutex mu;
  int value CACHE_GUARDED_BY(mu) = 0;
  int ReadBad() { return value; }
};
EOF

  cat >"$BAD_TSA_REQUIRES" <<'EOF'
#include "common/safety_annotations.h"

struct Slot {
  common::Mutex mu;
  int seq CACHE_GUARDED_BY(mu) = 0;
  void CommitUnlocked() CACHE_REQUIRES(mu) { ++seq; }
  void BadCaller() { CommitUnlocked(); }
};
EOF

  cat >"$BAD_TSA_EXCLUDES" <<'EOF'
#include "common/safety_annotations.h"

struct TwoLocks {
  common::Mutex first;
  common::Mutex second;
  int x CACHE_GUARDED_BY(first) = 0;
  int y CACHE_GUARDED_BY(second) = 0;

  void TakeFirst() CACHE_EXCLUDES(first, second) {
    common::MutexLock l1(first);
    ++x;
  }
  void BadInvertedCall() {
    common::MutexLock l2(second);
    ++y;
    TakeFirst();
  }
};
EOF

  cat >"$GOOD_TSA" <<'EOF'
#include "common/safety_annotations.h"

struct TwoLocks {
  common::Mutex first;
  common::Mutex second;
  int x CACHE_GUARDED_BY(first) = 0;
  int y CACHE_GUARDED_BY(second) = 0;

  void CommitUnlocked() CACHE_REQUIRES(first) CACHE_EXCLUDES(second) {
    ++x;
    common::MutexLock l2(second);
    ++y;
  }
  void GoodOrder() CACHE_EXCLUDES(first, second) {
    common::MutexLock l1(first);
    CommitUnlocked();
  }
};
EOF

  if "$CXX_BIN" -std=c++17 -fsyntax-only -I"$REPO_ROOT/src" -Wthread-safety -Werror "$BAD_TSA_UNGUARDED" >/dev/null 2>&1; then
    fail "Clang -Wthread-safety unexpectedly accepted unguarded CACHE_GUARDED_BY access"
  fi
  if "$CXX_BIN" -std=c++17 -fsyntax-only -I"$REPO_ROOT/src" -Wthread-safety -Werror "$BAD_TSA_REQUIRES" >/dev/null 2>&1; then
    fail "Clang -Wthread-safety unexpectedly accepted missing CACHE_REQUIRES lock"
  fi
  if "$CXX_BIN" -std=c++17 -fsyntax-only -I"$REPO_ROOT/src" -Wthread-safety -Werror "$BAD_TSA_EXCLUDES" >/dev/null 2>&1; then
    fail "Clang -Wthread-safety unexpectedly accepted violated CACHE_EXCLUDES lock order"
  fi
  if ! "$CXX_BIN" -std=c++17 -fsyntax-only -I"$REPO_ROOT/src" -Wthread-safety -Werror "$GOOD_TSA" >/dev/null 2>&1; then
    fail "Clang -Wthread-safety unexpectedly rejected valid lock-annotated code"
  fi

  # 2c. Verify Clang -Wdangling-gsl + CACHE_LIFETIMEBOUND rejects dangling views/pointers.
  BAD_DANGLING_VIEW="$TMP_DIR/bad_dangling_view.cpp"
  BAD_LIFETIMEBOUND="$TMP_DIR/bad_lifetimebound.cpp"
  GOOD_LIFETIME="$TMP_DIR/good_lifetime.cpp"

  cat >"$BAD_DANGLING_VIEW" <<'EOF'
#include <string>
#include <string_view>

std::string MakeTmp() { return "hello"; }
std::string_view BadView() {
  std::string_view sv = MakeTmp();
  return sv;
}
EOF

  cat >"$BAD_LIFETIMEBOUND" <<'EOF'
#include <string>
#include "common/safety_annotations.h"

struct Holder {
  std::string text;
  const std::string& Get() const CACHE_LIFETIMEBOUND { return text; }
};
Holder MakeHolder() { return Holder{"abc"}; }
const std::string& BadRef() {
  const std::string& ref = MakeHolder().Get();
  return ref;
}
EOF

  cat >"$GOOD_LIFETIME" <<'EOF'
#include <string>
#include <string_view>
#include "common/safety_annotations.h"

struct Holder {
  std::string text;
  const std::string& Get() const CACHE_LIFETIMEBOUND { return text; }
};
std::size_t GoodLifetime(const Holder& h) {
  std::string_view sv = h.Get();
  return sv.size();
}
EOF

  if "$CXX_BIN" -std=c++17 -fsyntax-only -I"$REPO_ROOT/src" -Wdangling -Wdangling-gsl -Werror "$BAD_DANGLING_VIEW" >/dev/null 2>&1; then
    fail "Clang -Wdangling-gsl unexpectedly accepted dangling std::string_view"
  fi
  if "$CXX_BIN" -std=c++17 -fsyntax-only -I"$REPO_ROOT/src" -Wdangling -Wdangling-gsl -Werror "$BAD_LIFETIMEBOUND" >/dev/null 2>&1; then
    fail "Clang -Wdangling unexpectedly accepted dangling CACHE_LIFETIMEBOUND reference"
  fi
  if ! "$CXX_BIN" -std=c++17 -fsyntax-only -I"$REPO_ROOT/src" -Wdangling -Wdangling-gsl -Werror "$GOOD_LIFETIME" >/dev/null 2>&1; then
    fail "Clang -Wdangling unexpectedly rejected valid lifetime-annotated code"
  fi
fi

# 3. Verify missing clang-tidy fails loudly with an actionable install message.
FAKE_BUILD="$TMP_DIR/build"
mkdir -p "$FAKE_BUILD"
BAD_TIDY="$TMP_DIR/bad_tidy.cpp"
GOOD_TIDY="$TMP_DIR/good_tidy.cpp"
BAD_WIDEN="$TMP_DIR/bad_widen.cpp"
GOOD_WIDEN="$TMP_DIR/good_widen.cpp"

cat >"$BAD_TIDY" <<'EOF'
#include <string>

std::size_t StringLength(std::string value) { return value.size(); }
EOF

cat >"$GOOD_TIDY" <<'EOF'
#include <string>

std::size_t StringLength(const std::string& value) { return value.size(); }
EOF

cat >"$BAD_WIDEN" <<'EOF'
#include <cstddef>

std::size_t MulBytes(int count) { return count * 1024; }
EOF

cat >"$GOOD_WIDEN" <<'EOF'
#include <cstddef>

std::size_t MulBytes(int count) {
  return count > 0 ? static_cast<std::size_t>(count) * 1024 : 0;
}
EOF

cat >"$FAKE_BUILD/compile_commands.json" <<EOF
[
  {
    "directory": "$TMP_DIR",
    "command": "$CXX_BIN -std=c++17 -c $BAD_TIDY",
    "file": "$BAD_TIDY"
  },
  {
    "directory": "$TMP_DIR",
    "command": "$CXX_BIN -std=c++17 -c $GOOD_TIDY",
    "file": "$GOOD_TIDY"
  },
  {
    "directory": "$TMP_DIR",
    "command": "$CXX_BIN -std=c++17 -c $BAD_WIDEN",
    "file": "$BAD_WIDEN"
  },
  {
    "directory": "$TMP_DIR",
    "command": "$CXX_BIN -std=c++17 -c $GOOD_WIDEN",
    "file": "$GOOD_WIDEN"
  }
]
EOF

set +e
missing_out=$(CLANG_TIDY="/nonexistent/clang-tidy" bash "$LINT_SCRIPT" check-tidy "$FAKE_BUILD" "$GOOD_TIDY" 2>&1)
missing_rc=$?
set -e
if [ "$missing_rc" -eq 0 ]; then
  fail "check-tidy unexpectedly succeeded when CLANG_TIDY does not exist"
fi
if ! printf '%s\n' "$missing_out" | grep -q "brew install llvm"; then
  fail "missing clang-tidy diagnostic did not include install hint: $missing_out"
fi

# 4. Verify clang-tidy rejects a violation and accepts a clean file.
set +e
tidy_bad_out=$(LINT_JOBS=1 bash "$LINT_SCRIPT" check-tidy "$FAKE_BUILD" "$BAD_TIDY" 2>&1)
tidy_bad_rc=$?
set -e
if [ "$tidy_bad_rc" -eq 0 ]; then
  fail "check-tidy unexpectedly accepted performance-unnecessary-value-param violation"
fi
if ! printf '%s\n' "$tidy_bad_out" | grep -q "performance-unnecessary-value-param"; then
  fail "check-tidy failure did not report expected diagnostic: $tidy_bad_out"
fi

if ! LINT_JOBS=1 bash "$LINT_SCRIPT" check-tidy "$FAKE_BUILD" "$GOOD_TIDY"; then
  fail "check-tidy unexpectedly rejected clean code"
fi

set +e
tidy_widen_out=$(LINT_JOBS=1 bash "$LINT_SCRIPT" check-tidy "$FAKE_BUILD" "$BAD_WIDEN" 2>&1)
tidy_widen_rc=$?
set -e
if [ "$tidy_widen_rc" -eq 0 ]; then
  fail "check-tidy unexpectedly accepted bugprone-implicit-widening-of-multiplication-result violation"
fi
if ! printf '%s\n' "$tidy_widen_out" | grep -q "bugprone-implicit-widening-of-multiplication-result"; then
  fail "check-tidy failure did not report widening diagnostic: $tidy_widen_out"
fi

if ! LINT_JOBS=1 bash "$LINT_SCRIPT" check-tidy "$FAKE_BUILD" "$GOOD_WIDEN"; then
  fail "check-tidy unexpectedly rejected clean widening code"
fi

echo "lint_self_test: PASS"
