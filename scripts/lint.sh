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
      find "$REPO_ROOT/tests/formal" -maxdepth 1 -type f -name '*.cpp'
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

  python3 - "$ct" "$build_dir" "$REPO_ROOT" "$REPO_ROOT/.clang-tidy" "$sdk_path" "$jobs" "${LINT_NO_CACHE:-0}" "${files[@]}" <<'PY'
import concurrent.futures
import hashlib
import json
import os
import shlex
import subprocess
import sys
import tempfile
import threading

ct, build_dir, repo_root, config_file, sdk_path, jobs_str, no_cache_str = sys.argv[1:8]
files = sys.argv[8:]
jobs = max(1, int(jobs_str))
use_cache = no_cache_str != "1"
repo_root_real = os.path.realpath(repo_root)
build_dir_real = os.path.realpath(build_dir)

base_cmd = [ct, "-p", build_dir, "--quiet"]
if sdk_path:
    base_cmd.extend(["--extra-arg=-isysroot", f"--extra-arg={sdk_path}"])

# LPT scheduling: start largest translation units first to minimize tail latency.
def file_size_desc(path):
    try:
        return -os.path.getsize(path)
    except OSError:
        return 0

files = sorted(files, key=file_size_desc)

file_hash_cache = {}
file_hash_lock = threading.Lock()

def sha256_file(path):
    real = os.path.realpath(path)
    with file_hash_lock:
        cached = file_hash_cache.get(real)
        if cached is not None:
            return cached
    try:
        h = hashlib.sha256()
        with open(real, "rb") as fh:
            while True:
                chunk = fh.read(65536)
                if not chunk:
                    break
                h.update(chunk)
        digest = h.hexdigest()
    except OSError:
        digest = ""
    with file_hash_lock:
        file_hash_cache[real] = digest
    return digest

def parse_depfile(text):
    # Unescape makefile line continuations and escaped spaces.
    text = text.replace("\\\n", " ")
    colon = text.find(":")
    if colon < 0:
        return []
    body = text[colon + 1 :]
    deps = []
    cur = []
    i = 0
    n = len(body)
    while i < n:
        ch = body[i]
        if ch == "\\" and i + 1 < n and body[i + 1] in (" ", "\t", "#", "$", "\\"):
            cur.append(body[i + 1])
            i += 2
            continue
        if ch.isspace():
            if cur:
                deps.append("".join(cur))
                cur = []
            i += 1
            continue
        cur.append(ch)
        i += 1
    if cur:
        deps.append("".join(cur))
    return deps

def build_dep_cmd(entry, extra_sdk):
    if "arguments" in entry and entry["arguments"]:
        argv = list(entry["arguments"])
    elif "command" in entry and entry["command"]:
        argv = shlex.split(entry["command"])
    else:
        return None
    if not argv:
        return None
    out = [argv[0]]
    i = 1
    while i < len(argv):
        tok = argv[i]
        if tok in ("-o", "-MF", "-MT", "-MQ"):
            i += 2
            continue
        if tok.startswith(("-o", "-MF", "-MT", "-MQ")) and len(tok) > 2:
            i += 1
            continue
        if tok in ("-c", "-MD", "-MMD", "-MP", "-Werror"):
            i += 1
            continue
        out.append(tok)
        i += 1
    if extra_sdk and "-isysroot" not in out:
        out.extend(["-isysroot", extra_sdk])
    out.extend(["-M", "-MT", "dep"])
    return out

def compute_deps(entry, extra_sdk):
    cmd = build_dep_cmd(entry, extra_sdk)
    if not cmd:
        return None
    cwd = entry.get("directory") or build_dir_real
    proc = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True)
    if proc.returncode != 0:
        return None
    raw_deps = parse_depfile(proc.stdout)
    if not raw_deps:
        return None
    resolved = []
    seen = set()
    for d in raw_deps:
        p = d if os.path.isabs(d) else os.path.normpath(os.path.join(cwd, d))
        rp = os.path.realpath(p)
        if rp not in seen:
            seen.add(rp)
            resolved.append(rp)
    return resolved

cache_path = os.path.join(build_dir, ".clang-tidy-cache", "v1.json")
cache_data = {}
global_key = ""
compile_map = {}

if use_cache:
    try:
        ver_proc = subprocess.run([ct, "--version"], capture_output=True, text=True)
        ct_version = ver_proc.stdout.strip() if ver_proc.returncode == 0 else ""
        cfg_hash = sha256_file(config_file)
        global_key = hashlib.sha256(
            f"{ct_version}\0{cfg_hash}\0{sdk_path}".encode("utf-8")
        ).hexdigest()
        with open(os.path.join(build_dir, "compile_commands.json"), "r", encoding="utf-8") as fh:
            for entry in json.load(fh):
                f = entry.get("file")
                if not f:
                    continue
                d = entry.get("directory") or build_dir_real
                full = f if os.path.isabs(f) else os.path.normpath(os.path.join(d, f))
                compile_map[os.path.realpath(full)] = entry
        if os.path.isfile(cache_path):
            with open(cache_path, "r", encoding="utf-8") as fh:
                loaded = json.load(fh)
            if isinstance(loaded, dict) and loaded.get("global_key") == global_key:
                entries = loaded.get("entries")
                if isinstance(entries, dict):
                    cache_data = entries
    except Exception:
        cache_data = {}
        global_key = ""

cache_updates = {}
cache_updates_lock = threading.Lock()

def entry_cmd_hash(entry):
    if not entry:
        return ""
    payload = json.dumps(
        {
            "directory": entry.get("directory", ""),
            "command": entry.get("command", ""),
            "arguments": entry.get("arguments", []),
        },
        sort_keys=True,
    )
    return hashlib.sha256(payload.encode("utf-8")).hexdigest()

def is_cache_hit(real_path, entry):
    if not use_cache or not global_key or not entry:
        return False
    rec = cache_data.get(real_path)
    if not isinstance(rec, dict):
        return False
    if rec.get("cmd_hash") != entry_cmd_hash(entry):
        return False
    deps = rec.get("deps")
    if not isinstance(deps, list) or not deps:
        return False
    for dep_path, expected_hash in deps:
        if not expected_hash or sha256_file(dep_path) != expected_hash:
            return False
    return True

def run_one(path):
    real_path = os.path.realpath(path)
    entry = compile_map.get(real_path)
    if is_cache_hit(real_path, entry):
        return path, 0, "", ""

    cmd = list(base_cmd)
    if os.path.commonpath([repo_root_real, real_path]) != repo_root_real:
        cmd.append(f"--config-file={config_file}")
    cmd.append(path)
    proc = subprocess.run(cmd, capture_output=True, text=True)
    if proc.returncode == 0 and use_cache and global_key and entry:
        deps = compute_deps(entry, sdk_path)
        if deps:
            dep_hashes = []
            ok = True
            for dp in deps:
                h = sha256_file(dp)
                if not h:
                    ok = False
                    break
                dep_hashes.append([dp, h])
            if ok:
                with cache_updates_lock:
                    cache_updates[real_path] = {
                        "cmd_hash": entry_cmd_hash(entry),
                        "deps": dep_hashes,
                    }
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

if use_cache and global_key and cache_updates:
    merged = dict(cache_data)
    merged.update(cache_updates)
    try:
        cache_dir = os.path.dirname(cache_path)
        os.makedirs(cache_dir, exist_ok=True)
        fd, tmp_path = tempfile.mkstemp(dir=cache_dir, prefix="v1.", suffix=".tmp")
        try:
            with os.fdopen(fd, "w", encoding="utf-8") as fh:
                json.dump({"global_key": global_key, "entries": merged}, fh)
            os.replace(tmp_path, cache_path)
        except Exception:
            if os.path.exists(tmp_path):
                os.unlink(tmp_path)
            raise
    except OSError:
        pass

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
