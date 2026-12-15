#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
REPO_ROOT=$(cd "$SCRIPT_DIR/.." && pwd)

usage() {
  cat <<'EOF'
Usage:
  scripts/lint.sh format [files...]
  scripts/lint.sh check-format [files...]
  scripts/lint.sh check-tidy [build_dir] [files...]
  scripts/lint.sh all [build_dir]
EOF
}

find_clang_format() {
  if [ -n "${CLANG_FORMAT:-}" ]; then
    if [ -x "$CLANG_FORMAT" ] || command -v "$CLANG_FORMAT" >/dev/null 2>&1; then
      printf '%s\n' "$CLANG_FORMAT"
      return 0
    fi
    echo "Error: CLANG_FORMAT='$CLANG_FORMAT' is not executable." >&2
    return 1
  fi

  local candidate
  for candidate in \
    "$(command -v clang-format 2>/dev/null || true)" \
    "/opt/homebrew/opt/llvm/bin/clang-format" \
    "/usr/local/opt/llvm/bin/clang-format" \
    "$(xcrun -f clang-format 2>/dev/null || true)"; do
    if [ -n "$candidate" ] && [ -x "$candidate" ]; then
      printf '%s\n' "$candidate"
      return 0
    fi
  done

  echo "Error: clang-format not found. Install LLVM/clang-format or Xcode Command Line Tools, or set CLANG_FORMAT=/path/to/clang-format." >&2
  return 1
}

find_clang_tidy() {
  if [ -n "${CLANG_TIDY:-}" ]; then
    if [ -x "$CLANG_TIDY" ] || command -v "$CLANG_TIDY" >/dev/null 2>&1; then
      printf '%s\n' "$CLANG_TIDY"
      return 0
    fi
    echo "Error: CLANG_TIDY='$CLANG_TIDY' is not executable. Install it via 'brew install llvm' (macOS) or 'apt install clang-tidy' (Linux)." >&2
    return 1
  fi

  local candidate
  for candidate in \
    "$(command -v clang-tidy 2>/dev/null || true)" \
    "/opt/homebrew/opt/llvm/bin/clang-tidy" \
    "/usr/local/opt/llvm/bin/clang-tidy"; do
    if [ -n "$candidate" ] && [ -x "$candidate" ]; then
      printf '%s\n' "$candidate"
      return 0
    fi
  done

  echo "Error: clang-tidy not found. Install it via 'brew install llvm' (macOS) or 'apt install clang-tidy' (Linux), or set CLANG_TIDY=/path/to/clang-tidy." >&2
  return 1
}

collect_default_format_files() {
  {
    find "$REPO_ROOT/src" -type f \( -name '*.cpp' -o -name '*.h' \)
    find "$REPO_ROOT/tests" -maxdepth 1 -type f \( -name '*.cpp' -o -name '*.h' \)
    if [ -d "$REPO_ROOT/tests/formal" ]; then
      find "$REPO_ROOT/tests/formal" -maxdepth 1 -type f \( -name '*.cpp' -o -name '*.h' -o -name '*.c' \)
    fi
  } | sort
}

collect_default_tidy_files() {
  {
    find "$REPO_ROOT/src" -type f -name '*.cpp'
    find "$REPO_ROOT/tests" -maxdepth 1 -type f -name '*.cpp'
    if [ -d "$REPO_ROOT/tests/formal" ]; then
      find "$REPO_ROOT/tests/formal" -maxdepth 1 -type f -name '*_test.cpp'
    fi
  } | sort
}

detect_jobs() {
  if [ -n "${LINT_JOBS:-}" ]; then
    printf '%s\n' "$LINT_JOBS"
    return 0
  fi
  if command -v sysctl >/dev/null 2>&1; then
    sysctl -n hw.ncpu 2>/dev/null || echo 4
  elif command -v nproc >/dev/null 2>&1; then
    nproc 2>/dev/null || echo 4
  else
    echo 4
  fi
}

cmd_format() {
  local cf
  cf=$(find_clang_format)
  local files=()
  if [ "$#" -gt 0 ]; then
    files=("$@")
  else
    while IFS= read -r line; do
      [ -n "$line" ] && files+=("$line")
    done < <(collect_default_format_files)
  fi
  "$cf" "--style=file:$REPO_ROOT/.clang-format" -i "${files[@]}"
}

cmd_check_format() {
  local cf
  cf=$(find_clang_format)
  local files=()
  if [ "$#" -gt 0 ]; then
    files=("$@")
  else
    while IFS= read -r line; do
      [ -n "$line" ] && files+=("$line")
    done < <(collect_default_format_files)
  fi

  if ! "$cf" "--style=file:$REPO_ROOT/.clang-format" --dry-run -Werror "${files[@]}"; then
    echo "Formatting check failed. Run 'make format' to fix formatting." >&2
    return 1
  fi
}

cmd_check_tidy() {
  local build_dir="${1:-$REPO_ROOT/build}"
  if [ "$#" -gt 0 ]; then
    shift
  fi

  local ct
  ct=$(find_clang_tidy)

  if [ ! -f "$build_dir/compile_commands.json" ]; then
    echo "Error: $build_dir/compile_commands.json not found. Run 'make configure' first." >&2
    return 1
  fi

  local files=()
  if [ "$#" -gt 0 ]; then
    files=("$@")
  else
    while IFS= read -r line; do
      [ -n "$line" ] && files+=("$line")
    done < <(collect_default_tidy_files)
  fi

  local sdk_path=""
  if [ "$(uname -s)" = "Darwin" ] && command -v xcrun >/dev/null 2>&1; then
    if ! grep -q -- '-isysroot' "$build_dir/compile_commands.json"; then
      sdk_path=$(xcrun --show-sdk-path 2>/dev/null || true)
    fi
  fi

  local jobs
  jobs=$(detect_jobs)

  python3 - "$ct" "$build_dir" "$REPO_ROOT" "$REPO_ROOT/.clang-tidy" "$sdk_path" "$jobs" "${files[@]}" <<'PY'
import concurrent.futures
import os
import subprocess
import sys

ct, build_dir, repo_root, config_file, sdk_path, jobs_str = sys.argv[1:7]
files = sys.argv[7:]
jobs = max(1, int(jobs_str))
repo_root_real = os.path.realpath(repo_root)

base_cmd = [ct, "-p", build_dir, "--quiet"]
if sdk_path:
    base_cmd.extend(["--extra-arg=-isysroot", f"--extra-arg={sdk_path}"])

def run_one(path):
    cmd = list(base_cmd)
    real_path = os.path.realpath(path)
    if os.path.commonpath([repo_root_real, real_path]) != repo_root_real:
        cmd.append(f"--config-file={config_file}")
    cmd.append(path)
    proc = subprocess.run(cmd, capture_output=True, text=True)
    return path, proc.returncode, proc.stdout, proc.stderr

failed = 0
with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
    for path, rc, out, err in pool.map(run_one, files):
        if rc != 0:
            failed += 1
            if out:
                sys.stdout.write(out)
            if err:
                sys.stderr.write(err)

if failed:
    sys.stderr.write(f"clang-tidy failed on {failed}/{len(files)} file(s).\n")
    sys.exit(1)
PY
}

main() {
  if [ "$#" -lt 1 ]; then
    usage >&2
    exit 2
  fi

  local subcmd="$1"
  shift
  case "$subcmd" in
    format)
      cmd_format "$@"
      ;;
    check-format)
      cmd_check_format "$@"
      ;;
    check-tidy)
      cmd_check_tidy "$@"
      ;;
    all)
      local build_dir="${1:-$REPO_ROOT/build}"
      cmd_check_format
      cmd_check_tidy "$build_dir"
      ;;
    *)
      usage >&2
      exit 2
      ;;
  esac
}

main "$@"
