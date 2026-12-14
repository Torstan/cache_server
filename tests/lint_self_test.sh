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
  -Wshadow
  -Wnon-virtual-dtor
  -Woverloaded-virtual
  -Wformat=2
  -Wimplicit-fallthrough
  -Wnull-dereference
  -Wundef
  -Werror
)

BAD_WARN="$TMP_DIR/bad_warn.cpp"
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

cat >"$GOOD_WARN" <<'EOF'
int CleanExample(int x) {
  int total = x;
  {
    int delta = 2;
    total += delta;
  }
  return total;
}
EOF

if "$CXX_BIN" "${WARN_FLAGS[@]}" "$BAD_WARN" >/dev/null 2>&1; then
  fail "compiler warnings unexpectedly accepted shadowed variable"
fi

if ! "$CXX_BIN" "${WARN_FLAGS[@]}" "$GOOD_WARN" >/dev/null 2>&1; then
  fail "compiler warnings unexpectedly rejected clean code"
fi

# 3. Verify missing clang-tidy fails loudly with an actionable install message.
FAKE_BUILD="$TMP_DIR/build"
mkdir -p "$FAKE_BUILD"
BAD_TIDY="$TMP_DIR/bad_tidy.cpp"
GOOD_TIDY="$TMP_DIR/good_tidy.cpp"

cat >"$BAD_TIDY" <<'EOF'
#include <string>

std::size_t StringLength(std::string value) { return value.size(); }
EOF

cat >"$GOOD_TIDY" <<'EOF'
#include <string>

std::size_t StringLength(const std::string& value) { return value.size(); }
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

echo "lint_self_test: PASS"
