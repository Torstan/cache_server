#!/usr/bin/env python3
"""Staged, fail-fast parallel orchestrator for the full cache_server test gate."""

from __future__ import annotations

import argparse
import concurrent.futures
import os
import platform
import shlex
import signal
import subprocess
import sys
import threading
import time
from dataclasses import dataclass, field


@dataclass
class Track:
  name: str
  commands: list[list[str]]
  env_overrides: dict[str, str] = field(default_factory=dict)


@dataclass
class TrackResult:
  name: str
  returncode: int
  duration: float
  output: str
  failed_cmd: str = ""


def detect_cpus() -> int:
  return max(1, os.cpu_count() or 4)


def detect_memory_gb() -> float | None:
  # Prefer cgroup v2 limit inside Linux containers.
  for path in ("/sys/fs/cgroup/memory.max",):
    try:
      raw = open(path, encoding="utf-8").read().strip()
      if raw.isdigit():
        return int(raw) / (1024.0 ** 3)
    except OSError:
      pass
  try:
    with open("/proc/meminfo", encoding="utf-8") as fh:
      for line in fh:
        if line.startswith("MemTotal:"):
          kb = int(line.split()[1])
          return kb / (1024.0 ** 2)
  except OSError:
    pass
  return None


def cxx_is_clang() -> bool:
  cxx = os.environ.get("CXX", "c++")
  try:
    proc = subprocess.run(
        [cxx, "--version"],
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        check=False,
    )
    return "clang" in proc.stdout.lower()
  except OSError:
    return False


class Runner:

  def __init__(self, make_bin: str) -> None:
    self.make_bin = make_bin
    self.cancel_event = threading.Event()
    self._lock = threading.Lock()
    self._active_procs: set[subprocess.Popen[str]] = set()
    self.first_failure: TrackResult | None = None

  def abort_all(self) -> None:
    self.cancel_event.set()
    with self._lock:
      procs = list(self._active_procs)
    for proc in procs:
      try:
        os.killpg(proc.pid, signal.SIGTERM)
      except OSError:
        pass
    deadline = time.monotonic() + 2.0
    for proc in procs:
      remaining = max(0.0, deadline - time.monotonic())
      try:
        proc.wait(timeout=remaining)
      except subprocess.TimeoutExpired:
        try:
          os.killpg(proc.pid, signal.SIGKILL)
        except OSError:
          pass

  def run_track(self, track: Track, stream_direct: bool = False) -> TrackResult:
    t0 = time.monotonic()
    chunks: list[str] = []
    env = os.environ.copy()
    env.update(track.env_overrides)

    for cmd in track.commands:
      if self.cancel_event.is_set():
        return TrackResult(track.name, 130, time.monotonic() - t0, "".join(chunks), "cancelled")
      full_cmd = [self.make_bin if tok == "MAKE" else tok for tok in cmd]
      cmd_str = " ".join(shlex.quote(tok) for tok in full_cmd)
      if stream_direct:
        print(f"[gate] >>> {track.name}: {cmd_str}", flush=True)
        proc = subprocess.Popen(full_cmd, env=env, start_new_session=True)
      else:
        chunks.append(f"$ {cmd_str}\n")
        proc = subprocess.Popen(
            full_cmd,
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            start_new_session=True,
        )
      with self._lock:
        self._active_procs.add(proc)
      try:
        if stream_direct:
          rc = proc.wait()
        else:
          assert proc.stdout is not None
          out = proc.stdout.read()
          rc = proc.wait()
          if out:
            chunks.append(out)
      finally:
        with self._lock:
          self._active_procs.discard(proc)

      if rc != 0:
        res = TrackResult(track.name, rc, time.monotonic() - t0, "".join(chunks), cmd_str)
        trigger_abort = False
        with self._lock:
          if not self.cancel_event.is_set() and self.first_failure is None:
            self.first_failure = res
            trigger_abort = True
        if trigger_abort:
          self.abort_all()
        return res

    return TrackResult(track.name, 0, time.monotonic() - t0, "".join(chunks))


def build_host_tracks(ncpu: int, has_clang: bool) -> tuple[Track, list[Track], int]:
  phase1_env = {
      "BUILD_JOBS": str(ncpu),
      "CTEST_JOBS": str(ncpu),
      "LINT_JOBS": str(ncpu),
  }
  phase1 = Track("test-fast", [["MAKE", "test-fast"]], phase1_env)

  # Keep total active threads (host + Docker VM) near 1x physical cores so
  # heavy header rebuilds do not starve timing-sensitive tests (e.g. libco's
  # 30ms busy-poll assertion in test_runtime_boundaries).
  host_budget = max(4, (ncpu * 2) // 3) if platform.system() != "Linux" else ncpu
  worker_cap = max(4, min(6, ncpu // 3))
  sub_jobs = str(max(2, host_budget // max(2, worker_cap - 1)))
  p2_env = {
      "BUILD_JOBS": sub_jobs,
      "CTEST_JOBS": sub_jobs,
  }
  # Ordered longest-first so critical-path tracks launch immediately at t=0.
  phase2: list[Track] = []
  if platform.system() != "Linux":
    phase2.append(Track("test-linux", [["MAKE", "test-linux"]]))
  phase2.extend([
      Track("spec-fuzz", [["MAKE", "spec-fuzz"]], p2_env),
      Track("tsan+chaos", [["MAKE", "test-tsan"], ["MAKE", "spec-chaos-tsan"]], p2_env),
      Track(
          "asan-ubsan+chaos",
          [["MAKE", "test-asan-ubsan"], ["MAKE", "spec-chaos-asan-ubsan"]],
          p2_env,
      ),
      Track("spec-genmc", [["MAKE", "spec-genmc"]]),
      Track("test-trap", [["MAKE", "test-trap"]], p2_env),
  ])
  if has_clang:
    phase2.append(Track("test-integer", [["MAKE", "test-integer"]], p2_env))
  phase2.extend([
      Track("test-debug-stl", [["MAKE", "test-debug-stl"]], p2_env),
      Track(
          "spec-chaos+diff-redis",
          [["MAKE", "spec-chaos"], ["MAKE", "spec-diff-redis"]],
          p2_env,
      ),
      Track("spec-proof", [["MAKE", "spec-proof"]]),
  ])

  return phase1, phase2, min(len(phase2), worker_cap)


def build_linux_tracks(ncpu: int, has_clang: bool) -> tuple[list[Track], int]:
  mem_gb = detect_memory_gb()
  # Keep peak RAM inside an 8 GiB Docker VM and avoid starving host threads
  # when running concurrently with macOS Phase 2.
  if mem_gb is not None and mem_gb <= 10.0:
    default_workers = min(3, max(2, ncpu // 5))
    sub_build_jobs = max(2, min(3, ncpu // max(1, default_workers * 2)))
    lint_jobs = max(2, min(4, ncpu // 3))
  else:
    default_workers = min(4, max(2, ncpu // 3))
    sub_build_jobs = max(2, min(4, ncpu // default_workers))
    lint_jobs = max(2, min(6, ncpu // 2))

  base_env = {
      "BUILD_JOBS": str(sub_build_jobs),
      "CTEST_JOBS": str(sub_build_jobs),
      "LINT_JOBS": str(lint_jobs),
  }
  tracks: list[Track] = [
      Track("linux:test-fast+chaos", [["MAKE", "test-fast"], ["MAKE", "spec-chaos"]], base_env),
      Track("linux:spec-fuzz", [["MAKE", "spec-fuzz"]], base_env),
      Track("linux:tsan+chaos", [["MAKE", "test-tsan"], ["MAKE", "spec-chaos-tsan"]], base_env),
      Track(
          "linux:asan-ubsan+chaos",
          [["MAKE", "test-asan-ubsan"], ["MAKE", "spec-chaos-asan-ubsan"]],
          base_env,
      ),
      Track("linux:test-trap", [["MAKE", "test-trap"]], base_env),
  ]
  if has_clang:
    tracks.append(Track("linux:test-integer", [["MAKE", "test-integer"]], base_env))
  tracks.append(Track("linux:test-debug-stl", [["MAKE", "test-debug-stl"]], base_env))
  return tracks, default_workers


def run_wave(
    runner: Runner,
    tracks: list[Track],
    max_workers: int,
    serial: bool,
) -> tuple[bool, list[TrackResult]]:
  results: list[TrackResult] = []
  if serial or max_workers <= 1:
    for track in tracks:
      res = runner.run_track(track, stream_direct=True)
      results.append(res)
      if res.returncode != 0:
        return False, results
    return True, results

  print(
      f"[gate] Launching {len(tracks)} parallel track(s) (max_workers={max_workers}): "
      + ", ".join(t.name for t in tracks),
      flush=True,
  )
  with concurrent.futures.ThreadPoolExecutor(max_workers=max_workers) as pool:
    future_to_track = {pool.submit(runner.run_track, t, False): t for t in tracks}
    for fut in concurrent.futures.as_completed(future_to_track):
      res = fut.result()
      results.append(res)
      if res.returncode == 0:
        status = "PASS"
      elif runner.first_failure is not None and res.name != runner.first_failure.name:
        status = "CANCELLED"
      else:
        status = f"FAIL(rc={res.returncode})"
      print(f"[gate] {status:12s} {res.name:24s} {res.duration:6.2f}s", flush=True)

  failed_res = runner.first_failure
  if failed_res is None:
    failed_res = next((r for r in results if r.returncode != 0), None)
  if failed_res is not None:
    print(f"\n=== FAILURE LOG [{failed_res.name}] ({failed_res.failed_cmd}) ===", file=sys.stderr)
    if failed_res.output:
      sys.stderr.write(failed_res.output)
      if not failed_res.output.endswith("\n"):
        sys.stderr.write("\n")
    sys.stderr.flush()
    return False, results

  return True, results


def print_summary(
    mode: str,
    total_sec: float,
    results: list[TrackResult],
    first_failure: TrackResult | None = None,
) -> None:
  print(f"\n[gate:{mode}] Summary (total wall time: {total_sec:.2f}s):")
  for res in sorted(results, key=lambda r: r.duration, reverse=True):
    if res.returncode == 0:
      tag = "PASS"
    elif first_failure is not None and res.name != first_failure.name:
      tag = "CANCELLED"
    else:
      tag = f"FAIL({res.returncode})"
    print(f"  {tag:10s} {res.name:24s} {res.duration:6.2f}s")
  sys.stdout.flush()


def main() -> int:
  parser = argparse.ArgumentParser(description="Run cache_server full test gate.")
  parser.add_argument("--mode", choices=("host", "linux"), default="host")
  args = parser.parse_args()

  ncpu = detect_cpus()
  has_clang = cxx_is_clang()
  serial = os.environ.get("TEST_SERIAL", "0") == "1"
  make_bin = os.environ.get("MAKE", "make")
  runner = Runner(make_bin)

  def _handle_sig(_signum: int, _frame: object) -> None:
    runner.abort_all()
    raise SystemExit(130)

  signal.signal(signal.SIGINT, _handle_sig)
  signal.signal(signal.SIGTERM, _handle_sig)

  t_start = time.monotonic()
  all_results: list[TrackResult] = []

  if args.mode == "host":
    phase1, phase2, default_workers = build_host_tracks(ncpu, has_clang)
    workers_env = os.environ.get("TEST_PARALLEL_JOBS")
    max_workers = max(1, int(workers_env)) if workers_env else default_workers

    # Phase 1: fast-fail local gate before launching Docker/Sanitizers/Fuzz.
    res1 = runner.run_track(phase1, stream_direct=True)
    all_results.append(res1)
    if res1.returncode != 0:
      print_summary(args.mode, time.monotonic() - t_start, all_results)
      return res1.returncode
    print(f"[gate] PASS         {res1.name:24s} {res1.duration:6.2f}s", flush=True)

    ok, wave_results = run_wave(runner, phase2, max_workers, serial)
    all_results.extend(wave_results)
    print_summary(args.mode, time.monotonic() - t_start, all_results, runner.first_failure)
    return 0 if ok else 1

  tracks, default_workers = build_linux_tracks(ncpu, has_clang)
  workers_env = os.environ.get("LINUX_PARALLEL_JOBS") or os.environ.get("TEST_PARALLEL_JOBS")
  max_workers = max(1, int(workers_env)) if workers_env else default_workers
  ok, wave_results = run_wave(runner, tracks, max_workers, serial)
  all_results.extend(wave_results)
  print_summary(args.mode, time.monotonic() - t_start, all_results, runner.first_failure)
  return 0 if ok else 1


if __name__ == "__main__":
  raise SystemExit(main())
