#!/usr/bin/env python3
"""Direct benchmark comparison harness: cache_server vs redis-server via proxy-benchmark."""

from __future__ import annotations

import argparse
import ctypes
import dataclasses
import json
import pathlib
import random
import shutil
import socket
import statistics
import struct
import subprocess
import sys
import tempfile
import time
from typing import Any, Callable


ROOT = pathlib.Path(__file__).resolve().parent.parent
DEFAULT_CACHE_BIN = ROOT / "build" / "cache_server"
DEFAULT_REDIS_BIN = pathlib.Path(shutil.which("redis-server") or "/opt/homebrew/bin/redis-server")
DEFAULT_BENCH_BIN = pathlib.Path("/Users/ginobili/code/self/redis_proxy/build/proxy-benchmark")

D1 = ["--threads=2", "--clients=100", "--pipeline-len=1"]
D64 = ["--threads=4", "--clients=50", "--pipeline-len=64"]
MIB = 1024 * 1024

# macOS proc_pid_rusage(RUSAGE_INFO_V4): 296 bytes; offsets verified against <sys/resource.h>.
_LIB = ctypes.CDLL("/usr/lib/libSystem.B.dylib")
_LIB.proc_pid_rusage.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_void_p]
_LIB.proc_pid_rusage.restype = ctypes.c_int
_LIB.mach_timebase_info.argtypes = [ctypes.c_void_p]
_LIB.mach_timebase_info.restype = ctypes.c_int

_tb = ctypes.create_string_buffer(8)
if _LIB.mach_timebase_info(_tb) != 0:
    raise RuntimeError("mach_timebase_info failed")
_TB_NUMER, _TB_DENOM = struct.unpack("<II", _tb.raw)
_TICKS_TO_SEC = (_TB_NUMER / _TB_DENOM) / 1e9


def sample_proc(pid: int) -> tuple[float, float, float, int, int, int]:
    """Return (wall, user_sec, sys_sec, rss_bytes, phys_bytes, max_phys_bytes)."""
    buf = ctypes.create_string_buffer(296)
    if (rc := _LIB.proc_pid_rusage(pid, 4, buf)) != 0:
        raise OSError(f"proc_pid_rusage({pid}) returned {rc}")
    raw = buf.raw
    u64 = lambda off: struct.unpack_from("<Q", raw, off)[0]
    return (
        time.monotonic(), u64(16) * _TICKS_TO_SEC, u64(24) * _TICKS_TO_SEC,
        u64(64), u64(72), u64(240),
    )


def sample_ps(pid: int) -> tuple[float, int]:
    cpu_str, rss_kb = subprocess.check_output(["ps", "-o", "cputime=,rss=", "-p", str(pid)], text=True).split()
    p = [float(x) for x in cpu_str.split(":")]
    return (p[0] * 60 + p[1] if len(p) == 2 else p[0] * 3600 + p[1] * 60 + p[2]), int(rss_kb) * 1024


def pack_cmd(*args: bytes | str) -> bytes:
    parts = [f"*{len(args)}\r\n".encode()]
    for a in args:
        b = a.encode() if isinstance(a, str) else a
        parts.extend((f"${len(b)}\r\n".encode(), b, b"\r\n"))
    return b"".join(parts)


class RespClient:
    def __init__(self, port: int, timeout: float = 15.0):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=timeout)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.rfile = self.sock.makefile("rb", buffering=65536)

    def __enter__(self) -> "RespClient": return self

    def __exit__(self, *_exc: Any) -> None:
        try: self.rfile.close()
        finally: self.sock.close()

    def read_reply(self) -> Any:
        line = self.rfile.readline()
        if not line: raise ConnectionError("EOF from server")
        p, body = line[:1], line[1:-2]
        if p == b"+": return body.decode(errors="replace")
        if p == b"-": raise RuntimeError(f"RESP error: {body.decode(errors='replace')}")
        if p == b":": return int(body)
        if p == b"$":
            n = int(body)
            if n == -1: return None
            data = self.rfile.read(n)
            assert self.rfile.read(2) == b"\r\n"
            return data
        if p == b"*":
            n = int(body)
            return None if n == -1 else [self.read_reply() for _ in range(n)]
        raise RuntimeError(f"Unexpected RESP prefix: {line!r}")

    def execute(self, *args: bytes | str) -> Any:
        self.sock.sendall(pack_cmd(*args))
        return self.read_reply()

    def pipeline(self, payload: bytes, count: int) -> None:
        self.sock.sendall(payload)
        for _ in range(count): self.read_reply()


@dataclasses.dataclass(frozen=True)
class ServerSpec:
    name: str
    kind: str  # "redis" or "cache"
    workers: int = 1
    coroutines: int = 1024
    binlog_budget: int = 0


ALL_SPECS = [
    ServerSpec("redis", "redis"),
    ServerSpec("cache_1w", "cache", workers=1, binlog_budget=0),
    ServerSpec("cache_2w", "cache", workers=2, binlog_budget=0),
    ServerSpec("cache_4w", "cache", workers=4, binlog_budget=0),
]


class ManagedServer:
    def __init__(self, spec: ServerSpec, cache_bin: pathlib.Path, redis_bin: pathlib.Path):
        self.spec, self.cache_bin, self.redis_bin = spec, cache_bin, redis_bin
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
            s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            s.bind(("127.0.0.1", 0))
            self.port = int(s.getsockname()[1])
        self.tmpdir: pathlib.Path | None = None
        self.proc: subprocess.Popen[bytes] | None = None

    def __enter__(self) -> "ManagedServer":
        if self.spec.kind == "redis":
            self.tmpdir = pathlib.Path(tempfile.mkdtemp(prefix="bench-redis-"))
            cmd = [str(self.redis_bin), "--bind", "127.0.0.1", "--port", str(self.port),
                   "--save", "", "--appendonly", "no", "--dir", str(self.tmpdir), "--loglevel", "warning"]
        else:
            cmd = [str(self.cache_bin), str(self.port), str(self.spec.workers),
                   str(self.spec.coroutines), f"--binlog-budget={self.spec.binlog_budget}"]
        self.proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        deadline = time.monotonic() + 10.0
        while time.monotonic() < deadline:
            if self.proc.poll() is not None:
                err = self.proc.stderr.read().decode(errors="replace") if self.proc.stderr else ""
                raise RuntimeError(f"Server {self.spec.name} exited early ({self.proc.returncode}): {err}")
            try:
                with socket.create_connection(("127.0.0.1", self.port), timeout=0.2):
                    time.sleep(0.25)
                    return self
            except OSError:
                time.sleep(0.05)
        self.__exit__()
        raise TimeoutError(f"Server {self.spec.name} failed to listen on 127.0.0.1:{self.port}")

    def __exit__(self, *_exc: Any) -> None:
        if self.proc is not None:
            if self.proc.poll() is None:
                self.proc.terminate()
                try: self.proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    self.proc.kill(); self.proc.wait(timeout=5)
            if self.proc.stderr: self.proc.stderr.close()
            self.proc = None
        if self.tmpdir and self.tmpdir.exists():
            shutil.rmtree(self.tmpdir, ignore_errors=True)
            self.tmpdir = None

    def redis_info(self, section: str) -> dict[str, str]:
        if self.spec.kind != "redis": return {}
        with RespClient(self.port) as c: raw: bytes = c.execute("INFO", section)
        return {k.strip(): v.strip() for ln in raw.decode(errors="replace").splitlines()
                if ln and not ln.startswith("#") and ":" in ln for k, v in [ln.split(":", 1)]}

    def redis_cmd_calls(self, cmd_lower: str) -> int | None:
        if self.spec.kind != "redis": return None
        for part in self.redis_info("commandstats").get(f"cmdstat_{cmd_lower}", "").split(","):
            if part.startswith("calls="): return int(part.split("=", 1)[1])
        return 0

    def redis_memory_info(self) -> dict[str, int]:
        info = self.redis_info("memory")
        return {k: int(info[k]) for k in ("used_memory", "used_memory_rss", "used_memory_peak", "used_memory_overhead") if k in info}


def parse_summary(text: str) -> dict[str, int]:
    for line in reversed(text.splitlines()):
        if line.startswith("summary "):
            out: dict[str, int] = {}
            for item in line.split()[1:]:
                k, v = item.split("=", 1)
                if v != "-":
                    out[k] = int(v)
            return out
    raise RuntimeError(f"Missing summary line in output:\n{text}")


def prefill_collection(port: int, kind: str, key_count: int, elem_count: int, val_size: int = 16) -> float:
    if kind == "hash":
        prefix, wcmd, lcmd, batch = "h:", b"HSET", "HLEN", min(elem_count, 100)
    elif kind == "set":
        prefix, wcmd, lcmd, batch = "s:", b"SADD", "SCARD", min(elem_count, 200)
    elif kind == "zset":
        prefix, wcmd, lcmd, batch = "z:", b"ZADD", "ZCARD", min(elem_count, 100)
    else:
        raise ValueError(f"Unsupported collection kind: {kind}")
    val, t0 = b"v" * val_size, time.monotonic()
    with RespClient(port, timeout=60.0) as client:
        buf, pending = bytearray(), 0
        for k in range(key_count):
            key = f"{prefix}{k:016d}".encode("ascii")
            for i0 in range(0, elem_count, batch):
                args: list[bytes] = [wcmd, key]
                for i in range(i0, min(elem_count, i0 + batch)):
                    if kind == "zset":
                        args.append(str(i).encode("ascii"))
                        args.append(f"{i:016d}".encode("ascii"))
                    else:
                        args.append(f"{i:016d}".encode("ascii"))
                        if kind == "hash":
                            args.append(val)
                buf.extend(pack_cmd(*args))
                pending += 1
                if pending >= 200 or len(buf) >= 256 * 1024:
                    client.pipeline(bytes(buf), pending)
                    buf.clear()
                    pending = 0
        if pending:
            client.pipeline(bytes(buf), pending)
        assert client.execute(lcmd, f"{prefix}{0:016d}") == elem_count
        assert client.execute(lcmd, f"{prefix}{key_count - 1:016d}") == elem_count
    return time.monotonic() - t0


def sample_steady_memory(server: ManagedServer, settle_sec: float = 2.5) -> dict[str, Any]:
    assert server.proc is not None
    time.sleep(settle_sec)
    _, _, _, rss, phys, max_phys = sample_proc(server.proc.pid)
    _, ps_rss = sample_ps(server.proc.pid)
    out: dict[str, Any] = {
        "phys_bytes": phys, "rss_bytes": rss, "peak_phys_bytes": max_phys,
        "phys_mib": round(phys / MIB, 2), "rss_mib": round(rss / MIB, 2),
        "peak_phys_mib": round(max_phys / MIB, 2), "ps_rss_mib": round(ps_rss / MIB, 2),
    }
    if server.spec.kind == "redis":
        out["redis_info_memory"] = server.redis_memory_info()
    return out


def sample_scard_stats(port: int, key_count: int, samples: int = 200) -> dict[str, float]:
    rng = random.Random(42)
    with RespClient(port) as c:
        counts = [int(c.execute("SCARD", f"s:{rng.randrange(key_count):016d}")) for _ in range(min(samples, key_count))]
    return {"mean": round(statistics.mean(counts), 2), "max": max(counts), "min": min(counts)}


def log_case(name: str, spec_name: str, r: dict[str, Any], extra: str = "") -> None:
    print(
        f"  [{name} {spec_name}] QPS={r['qps']:.0f} avg={r['avg_ms']}ms p99={r['p99_ms']}ms "
        f"srvCPU={r.get('server_cpu_pct')}% ({r.get('server_us_per_op')} us/op) phys={r.get('server_phys_mib')} MiB{extra}",
        flush=True,
    )


class BenchEnv:
    def __init__(self, cache_bin: pathlib.Path, redis_bin: pathlib.Path, bench_bin: pathlib.Path, seconds: int):
        self.cache_bin, self.redis_bin, self.bench_bin, self.seconds = cache_bin, redis_bin, bench_bin, seconds

    def server(self, spec: ServerSpec) -> ManagedServer:
        return ManagedServer(spec, self.cache_bin, self.redis_bin)

    def prefill_strings(self, port: int, key_count: int, val_size: int = 16) -> dict[str, Any]:
        val, t0 = b"v" * val_size, time.monotonic()
        with RespClient(port, timeout=60.0) as client:
            buf, pending = bytearray(), 0
            for k in range(key_count):
                buf.extend(pack_cmd(b"SET", f"{k:016d}".encode("ascii"), val))
                pending += 1
                if pending >= 200 or len(buf) >= 256 * 1024:
                    client.pipeline(bytes(buf), pending)
                    buf.clear()
                    pending = 0
            if pending:
                client.pipeline(bytes(buf), pending)
            assert client.execute("GET", f"{0:016d}") == val
            assert client.execute("GET", f"{key_count - 1:016d}") == val
        return {"elapsed_sec": round(time.monotonic() - t0, 3), "keys": key_count}

    def run_case(
        self, server: ManagedServer, bench_args: list[str], seconds: int | None = None,
        warmup_sec: int = 2, redis_stat_cmd: str | None = None,
        expect_zero_drop: bool = False, check_ps: bool = False, timeout_ms: int = 1000,
    ) -> dict[str, Any]:
        assert server.proc is not None
        dur = self.seconds if seconds is None else seconds
        srv_pid = server.proc.pid
        calls_before = server.redis_cmd_calls(redis_stat_cmd) if redis_stat_cmd else None
        sample_end = max(warmup_sec + 1, dur - 1)
        cmd = [str(self.bench_bin), f"--server=127.0.0.1:{server.port}", f"--seconds={dur}", f"--timeout-ms={timeout_ms}", *bench_args]

        proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, bufsize=1)
        assert proc.stdout is not None
        rows: list[tuple[float, ...]] = []
        seen_int_secs: set[int] = set()
        col_idx: dict[str, int] = {}
        lat_scale = 1.0
        t0_srv = t1_srv = t0_b = t1_b = ps0 = ps1 = summary = None
        raw_lines: list[str] = []
        try:
            for raw in proc.stdout:
                line = raw.strip()
                raw_lines.append(line)
                if not line: continue
                if line.startswith("sec "):
                    cols = line.split()
                    col_idx = {name: i for i, name in enumerate(cols)}
                    lat_scale = 1e-6 if "avg_ns" in col_idx else 1.0
                    continue
                if line.startswith("summary "): summary = parse_summary(line); continue
                p = line.split()
                if not col_idx or len(p) != len(col_idx): continue
                sec = float(p[0])
                si = int(round(sec))
                if abs(sec - si) >= 0.01 or si in seen_int_secs:
                    continue
                seen_int_secs.add(si)
                qps_val = float(p[col_idx["total_qps"]])
                lat_cols = (
                    ("avg_ns", "p50_ns", "p99_ns", "p999_ns", "p9999_ns", "max_ns")
                    if lat_scale != 1.0
                    else ("avg_ms", "p50_ms", "p99_ms", "p999_ms", "p9999_ms", "max_ms")
                )
                lats = tuple(
                    float("nan") if (c not in col_idx or p[col_idx[c]] == "-") else float(p[col_idx[c]]) * lat_scale
                    for c in lat_cols
                )
                rows.append((sec, qps_val, *lats))
                if si == warmup_sec and t0_srv is None:
                    t0_srv, t0_b = sample_proc(srv_pid), sample_proc(proc.pid)
                    ps0 = sample_ps(srv_pid) if check_ps else None
                elif si == sample_end and t1_srv is None:
                    t1_srv, t1_b = sample_proc(srv_pid), sample_proc(proc.pid)
                    ps1 = sample_ps(srv_pid) if check_ps else None
            stderr_text = proc.stderr.read() if proc.stderr else ""
            rc = proc.wait(timeout=15)
        finally:
            if proc.poll() is None:
                proc.kill(); proc.wait(timeout=5)

        if rc != 0 or summary is None:
            raise RuntimeError(f"proxy-benchmark failed (rc={rc}): {stderr_text}\n" + "\n".join(raw_lines))
        if summary["failed"] != 0 or summary["planned"] != summary["success"] + summary["failed"] + summary["dropped"]:
            raise RuntimeError(f"Invalid benchmark summary: {summary}")

        calls_delta = None
        if redis_stat_cmd and calls_before is not None:
            calls_after = server.redis_cmd_calls(redis_stat_cmd)
            assert calls_after is not None
            calls_delta = calls_after - calls_before
            if calls_delta != summary["success"]:
                raise RuntimeError(f"Redis commandstats mismatch ({redis_stat_cmd}): {calls_delta} vs {summary['success']}")

        steady = [r for r in rows if warmup_sec + 0.01 < r[0] <= sample_end + 0.01] or rows
        window_ops = sum(r[1] for r in steady)
        lat_metrics: dict[str, float] = {}
        for i, k in enumerate(("avg_ms", "p50_ms", "p99_ms", "p999_ms", "p9999_ms", "max_ms"), 2):
            vals = [r[i] for r in steady if r[i] == r[i]]
            if vals:
                lat_metrics[k] = round(statistics.mean(vals), 3)
        out: dict[str, Any] = {
            "server": server.spec.name, "qps": round(statistics.mean(r[1] for r in steady), 1),
            **lat_metrics,
            "summary": summary, "target_met": (summary["dropped"] == 0) if expect_zero_drop else None,
            "redis_calls_delta": calls_delta, "steady_secs": len(steady),
        }
        if t0_srv and t1_srv and t0_b and t1_b:
            dt = t1_srv[0] - t0_srv[0]
            u_dt, s_dt = t1_srv[1] - t0_srv[1], t1_srv[2] - t0_srv[2]
            srv_cpu, bench_cpu = u_dt + s_dt, (t1_b[1] + t1_b[2]) - (t0_b[1] + t0_b[2])
            out.update({
                "wall_dt": round(dt, 4), "server_cpu_pct": round(100.0 * srv_cpu / dt, 2),
                "server_user_pct": round(100.0 * u_dt / dt, 2), "server_sys_pct": round(100.0 * s_dt / dt, 2),
                "server_us_per_op": round((srv_cpu * 1e6) / window_ops, 3) if window_ops > 0 else None,
                "bench_cpu_pct": round(100.0 * bench_cpu / dt, 2), "server_phys_mib": round(t1_srv[4] / MIB, 2),
                "server_rss_mib": round(t1_srv[3] / MIB, 2), "server_peak_phys_mib": round(t1_srv[5] / MIB, 2),
            })
            if check_ps and ps0 and ps1:
                ps_dt = ps1[0] - ps0[0]
                out["ps_calibration"] = {
                    "rusage_cpu_dt": round(srv_cpu, 4), "ps_cpu_dt": round(ps_dt, 4),
                    "cpu_dt_diff": round(abs(srv_cpu - ps_dt), 4),
                    "rusage_rss_mib": round(t1_srv[3] / MIB, 2), "ps_rss_mib": round(ps1[1] / MIB, 2),
                }
        return out

    def run_suite(
        self, specs: list[ServerSpec], cases: list[tuple[Any, ...]],
        setup_fn: Callable[[ManagedServer], None] | None = None,
        verify_fn: Callable[[ManagedServer], None] | None = None,
    ) -> dict[str, dict[str, Any]]:
        res: dict[str, dict[str, Any]] = {case[0]: {} for case in cases}
        for spec in specs:
            with self.server(spec) as srv:
                if setup_fn:
                    setup_fn(srv)
                    time.sleep(1.5)
                for case in cases:
                    name, args, stat_cmd, zero_drop = case[:4]
                    timeout_ms = case[4] if len(case) > 4 else 1000
                    r = self.run_case(srv, args, redis_stat_cmd=stat_cmd,
                                      expect_zero_drop=zero_drop, timeout_ms=timeout_ms)
                    res[name][spec.name] = r
                    log_case(name, spec.name, r)
                if verify_fn:
                    verify_fn(srv)
        return res

    def run_calibration(self) -> dict[str, Any]:
        print("=== Running Calibration (proc_pid_rusage vs ps + --cmd smoke) ===", flush=True)
        out: dict[str, Any] = {}
        for spec in ALL_SPECS[:2]:
            with self.server(spec) as srv:
                idle = sample_steady_memory(srv, settle_sec=0.3)
                prefill_collection(srv.port, "hash", 100, 8)
                r = self.run_case(
                    srv,
                    ["--cmd=HGET h:__rand__int:100__ __rand__int__", "--rand_int_count=8", "--rand_int_length=16",
                     "--qps=3000000", "--threads=2", "--clients=50", "--pipeline-len=1"],
                    seconds=5, warmup_sec=1, redis_stat_cmd="hget", check_ps=True,
                )
                out[spec.name] = {"idle": idle, "hget_cal": r}
                cal = r["ps_calibration"]
                print(
                    f"  [{spec.name}] QPS={r['qps']:.0f} CPU={r['server_cpu_pct']:.1f}% "
                    f"rusage_dt={cal['rusage_cpu_dt']}s vs ps_dt={cal['ps_cpu_dt']}s "
                    f"(diff={cal['cpu_dt_diff']}s) RSS={cal['rusage_rss_mib']} vs ps={cal['ps_rss_mib']} MiB",
                    flush=True,
                )
                assert cal["cpu_dt_diff"] <= 0.15, f"CPU calibration diff too large: {cal}"
        return out

    def run_group_a(self, specs: list[ServerSpec]) -> dict[str, Any]:
        print("\n=== Group A: Memory Consumption (Idle / String / Hash / Set / ZSet 8&10K) ===", flush=True)
        res: dict[str, Any] = {"A0_idle": {}, "A1_string": {}, "A2_hash": {}, "A3_set": {}, "A4_zset": {}}
        for spec in specs:
            with self.server(spec) as srv:
                mem = sample_steady_memory(srv, settle_sec=0.5)
                res["A0_idle"][spec.name] = mem
                print(f"  [A0 {spec.name}] idle phys={mem['phys_mib']} MiB rss={mem['rss_mib']} MiB", flush=True)

        def measure(grp: str, name: str, cspecs: list[ServerSpec], kcnt: int, ecnt: int | None, fill_fn: Callable[[ManagedServer], Any]) -> None:
            res[grp][name] = {}
            for spec in cspecs:
                with self.server(spec) as srv:
                    idle = sample_steady_memory(srv, settle_sec=0.3)
                    fill_info = fill_fn(srv)
                    steady = sample_steady_memory(srv, settle_sec=2.5)
                    delta = steady["phys_bytes"] - idle["phys_bytes"]
                    entry: dict[str, Any] = {"idle": idle, "steady": steady, "bytes_per_key": round(delta / kcnt, 1)}
                    if ecnt is None:
                        entry["fill"] = fill_info
                        extra = f"B/key={entry['bytes_per_key']}"
                    else:
                        entry.update({"bytes_per_elem": round(delta / (kcnt * ecnt), 1), "fill_sec": round(fill_info, 2)})
                        extra = f"B/elem={entry['bytes_per_elem']}"
                    res[grp][name][spec.name] = entry
                    print(f"  [{grp[:2]} {name} {spec.name}] steady={steady['phys_mib']} MiB peak={steady['peak_phys_mib']} MiB {extra}", flush=True)

        a1 = [*ALL_SPECS[:3], ServerSpec("cache_2w_64m", "cache", workers=2, binlog_budget=64 * MIB)]
        for name, kcnt, vsize, cs in (("str_200k_16b", 200_000, 16, a1[:2]), ("str_1m_16b", 1_000_000, 16, a1), ("str_100k_256b", 100_000, 256, a1[:2])):
            measure("A1_string", name, cs, kcnt, None, lambda s, k=kcnt, v=vsize: self.prefill_strings(s.port, k, v))
        for grp, kind, cases in (
            ("A2_hash", "hash", (("hash_100k_x_8", 100_000, 8), ("hash_200_x_10000", 200, 10_000))),
            ("A3_set", "set", (("set_100k_x_8", 100_000, 8), ("set_200_x_10000", 200, 10_000))),
            ("A4_zset", "zset", (("zset_100k_x_8", 100_000, 8), ("zset_200_x_10000", 200, 10_000))),
        ):
            for name, kcnt, ecnt in cases:
                measure(grp, name, ALL_SPECS[:2], kcnt, ecnt, lambda s, kd=kind, k=kcnt, e=ecnt: prefill_collection(s.port, kd, k, e))
        return res

    def run_group_b(self, specs: list[ServerSpec]) -> dict[str, Any]:
        print("\n=== Group B: String Read/Write (200K keys, 16B/16B) ===", flush=True)
        gb = ["--cmd=GET __rand__int__", "--rand_int_count=200000", "--rand_int_length=16"]
        sb = ["--cmd=SET __rand__int__ __rand_str__", "--rand_int_count=200000", "--rand_int_length=16", "--rand_str_length=16"]
        cases = [
            ("B1_get_d1", [*gb, "--qps=3000000", *D1], "get", False),
            ("B2_get_d64", [*gb, "--qps=5000000", *D64], "get", False),
            ("B3_set_d1", [*sb, "--qps=3000000", *D1], "set", False),
            ("B4_set_d64", [*sb, "--qps=5000000", *D64], "set", False),
            ("B5_get_d1_40k", [*gb, "--qps=40000", *D1], "get", True),
            ("B6_get_d64_500k", [*gb, "--qps=500000", *D64], "get", True),
            ("B7_set_d1_40k", [*sb, "--qps=40000", *D1], "set", True),
        ]
        return self.run_suite(specs, cases, lambda s: self.prefill_strings(s.port, 200_000, 16))

    def run_group_c(self, specs: list[ServerSpec]) -> dict[str, Any]:
        print("\n=== Group C: Hash Read/Write (8 elements vs 10,000 elements, incl. HGETALL) ===", flush=True)
        res: dict[str, Any] = {}
        for tag, kcnt, ecnt in (("C1", 100_000, 8), ("C2", 200, 10_000)):
            sfx = "8" if ecnt == 8 else "10k"
            rc = [f"--rand_int_count={ecnt}", "--rand_int_length=16"]
            wc = [*rc, "--rand_str_length=16"]
            kr = f"h:__rand__int:{kcnt}__"
            hga = [f"--cmd=HGETALL {kr}", "--rand_int_length=16"]
            if ecnt == 8:
                hga_cases: list[tuple[Any, ...]] = [
                    (f"{tag}_hgetall_{sfx}_d1", [*hga, "--qps=3000000", *D1], "hgetall", False),
                    (f"{tag}_hgetall_{sfx}_d64", [*hga, "--qps=5000000", *D64], "hgetall", False),
                    (f"{tag}_hgetall_{sfx}_40k", [*hga, "--qps=40000", *D1], "hgetall", True),
                ]
            else:
                hga_cases = [
                    (f"{tag}_hgetall_{sfx}_d1", [*hga, "--qps=100000", *D1], "hgetall", False, 5000),
                    (f"{tag}_hgetall_{sfx}_d8", [*hga, "--qps=100000", "--threads=4", "--clients=16", "--pipeline-len=8"], "hgetall", False, 5000),
                    (f"{tag}_hgetall_{sfx}_1k", [*hga, "--qps=1000", "--threads=2", "--clients=16", "--pipeline-len=1"], "hgetall", True, 5000),
                ]
            cases: list[tuple[Any, ...]] = [
                (f"{tag}_hget_{sfx}_d1", [f"--cmd=HGET {kr} __rand__int__", *rc, "--qps=3000000", *D1], "hget", False),
                (f"{tag}_hget_{sfx}_d64", [f"--cmd=HGET {kr} __rand__int__", *rc, "--qps=5000000", *D64], "hget", False),
                *hga_cases,
                (f"{tag}_hset_{sfx}_d1", [f"--cmd=HSET {kr} __rand__int__ __rand_str__", *wc, "--qps=3000000", *D1], "hset", False),
                (f"{tag}_hset_{sfx}_d64", [f"--cmd=HSET {kr} __rand__int__ __rand_str__", *wc, "--qps=5000000", *D64], "hset", False),
                (f"{tag}_hmset3_{sfx}_d1", [f"--cmd=HMSET {kr} __rand__int__ __rand_str__ __rand__int__ __rand_str__ __rand__int__ __rand_str__", *wc, "--qps=3000000", *D1], "hmset", False),
                (f"{tag}_hget_{sfx}_40k", [f"--cmd=HGET {kr} __rand__int__", *rc, "--qps=40000", *D1], "hget", True),
            ]
            verify = lambda srv, exp=ecnt: self._assert_hlen(srv.port, exp)
            res.update(self.run_suite(specs, cases, lambda s, k=kcnt, e=ecnt: prefill_collection(s.port, "hash", k, e), verify))
        return res

    @staticmethod
    def _assert_hlen(port: int, expected: int) -> None:
        with RespClient(port) as c:
            assert c.execute("HLEN", f"h:{0:016d}") == expected

    def run_group_d(self, specs: list[ServerSpec]) -> dict[str, Any]:
        print("\n=== Group D: Set Read/Write (<=10 elements vs 10,000 elements) ===", flush=True)
        res: dict[str, Any] = {}
        for tag, kcnt, ecnt in (("D1", 100_000, 8), ("D2", 200, 10_000)):
            sfx = "8" if ecnt == 8 else "10k"
            base = [f"--cmd=SISMEMBER s:__rand__int:{kcnt}__ __rand__int__", f"--rand_int_count={ecnt}", "--rand_int_length=16"]
            cases = [
                (f"{tag}_sismember_{sfx}_d1", [*base, "--qps=3000000", *D1], "sismember", False),
                (f"{tag}_sismember_{sfx}_d64", [*base, "--qps=5000000", *D64], "sismember", False),
                (f"{tag}_sismember_{sfx}_40k", [*base, "--qps=40000", *D1], "sismember", True),
            ]
            res.update(self.run_suite(specs, cases, lambda s, k=kcnt, e=ecnt: prefill_collection(s.port, "set", k, e)))

        jobs = [
            ("D1_sadd_le10_d1", None, 500_000, 200, ["--cmd=SADD s:__rand__int:500000__ __rand_str__", "--rand_int_length=16", "--rand_str_length=16", "--qps=3000000", *D1], self.seconds),
            ("D1_sadd_le10_d64", None, 4_000_000, 200, ["--cmd=SADD s:__rand__int:4000000__ __rand_str__", "--rand_int_length=16", "--rand_str_length=16", "--qps=5000000", *D64], self.seconds),
            ("D2_sadd_10k_d1", (200, 10_000), 200, 50, ["--cmd=SADD s:__rand__int:200__ __rand__int:10000:100000000__", "--rand_int_length=16", "--qps=3000000", *D1], self.seconds),
            ("D2_sadd_10k_d64", (200, 10_000), 200, 50, ["--cmd=SADD s:__rand__int:200__ __rand__int:10000:100000000__", "--rand_int_length=16", "--qps=5000000", *D64], min(self.seconds, 6)),
        ]
        for name, prefill, kspace, scard_n, args, dur in jobs:
            res[name] = {}
            for spec in specs:
                with self.server(spec) as srv:
                    if prefill:
                        prefill_collection(srv.port, "set", *prefill)
                        time.sleep(1.5)
                    r = self.run_case(srv, args, seconds=dur, warmup_sec=2 if dur >= 6 else 1, redis_stat_cmd="sadd")
                    r["post_scard"] = sample_scard_stats(srv.port, kspace, scard_n)
                    res[name][spec.name] = r
                    log_case(name, spec.name, r, f" scard={r['post_scard']}")
        return res

    def run_group_e(self, specs: list[ServerSpec]) -> dict[str, Any]:
        print("\n=== Group E: ZSet Read/Write/Range (8 elements vs 10,000 elements, ScoreBTree vs Skiplist) ===", flush=True)
        res: dict[str, Any] = {}
        for tag, kcnt, ecnt in (("E1", 100_000, 8), ("E2", 200, 10_000)):
            sfx = "8" if ecnt == 8 else "10k"
            rc = [f"--rand_int_count={ecnt}", "--rand_int_length=16"]
            kr = f"z:__rand__int:{kcnt}__"
            if ecnt == 8:
                cases: list[tuple[Any, ...]] = [
                    (f"{tag}_zscore_{sfx}_d1", [f"--cmd=ZSCORE {kr} __rand__int__", *rc, "--qps=3000000", *D1], "zscore", False),
                    (f"{tag}_zscore_{sfx}_d64", [f"--cmd=ZSCORE {kr} __rand__int__", *rc, "--qps=5000000", *D64], "zscore", False),
                    (f"{tag}_zrange_{sfx}_d1", [f"--cmd=ZRANGE {kr} 0 -1 WITHSCORES", "--rand_int_length=16", "--qps=3000000", *D1], "zrange", False),
                    (f"{tag}_zrange_{sfx}_d64", [f"--cmd=ZRANGE {kr} 0 -1 WITHSCORES", "--rand_int_length=16", "--qps=5000000", *D64], "zrange", False),
                    (f"{tag}_zadd_{sfx}_d1", [f"--cmd=ZADD {kr} __rand__int:100000__ __rand__int__", *rc, "--qps=3000000", *D1], "zadd", False),
                    (f"{tag}_zadd_{sfx}_d64", [f"--cmd=ZADD {kr} __rand__int:100000__ __rand__int__", *rc, "--qps=5000000", *D64], "zadd", False),
                    (f"{tag}_zscore_{sfx}_40k", [f"--cmd=ZSCORE {kr} __rand__int__", *rc, "--qps=40000", *D1], "zscore", True),
                ]
            else:
                cases = [
                    (f"{tag}_zscore_{sfx}_d1", [f"--cmd=ZSCORE {kr} __rand__int__", *rc, "--qps=3000000", *D1], "zscore", False),
                    (f"{tag}_zscore_{sfx}_d64", [f"--cmd=ZSCORE {kr} __rand__int__", *rc, "--qps=5000000", *D64], "zscore", False),
                    (f"{tag}_zrank_{sfx}_d1", [f"--cmd=ZRANK {kr} __rand__int__", *rc, "--qps=3000000", *D1], "zrank", False),
                    (f"{tag}_zrank_{sfx}_d64", [f"--cmd=ZRANK {kr} __rand__int__", *rc, "--qps=5000000", *D64], "zrank", False),
                    (f"{tag}_zrange10_{sfx}_d1", [f"--cmd=ZRANGE {kr} 0 9 WITHSCORES", "--rand_int_length=16", "--qps=3000000", *D1], "zrange", False),
                    (f"{tag}_zrange10_{sfx}_d64", [f"--cmd=ZRANGE {kr} 0 9 WITHSCORES", "--rand_int_length=16", "--qps=5000000", *D64], "zrange", False),
                    (f"{tag}_zrange10_{sfx}_40k", [f"--cmd=ZRANGE {kr} 0 9 WITHSCORES", "--rand_int_length=16", "--qps=40000", *D1], "zrange", True),
                    (f"{tag}_zadd_{sfx}_d1", [f"--cmd=ZADD {kr} __rand__int:100000__ __rand__int__", *rc, "--qps=3000000", *D1], "zadd", False),
                    (f"{tag}_zadd_{sfx}_d64", [f"--cmd=ZADD {kr} __rand__int:100000__ __rand__int__", *rc, "--qps=5000000", *D64], "zadd", False),
                ]
            verify = lambda srv, exp=ecnt: self._assert_zcard(srv.port, exp)
            res.update(self.run_suite(specs, cases, lambda s, k=kcnt, e=ecnt: prefill_collection(s.port, "zset", k, e), verify))
        return res

    @staticmethod
    def _assert_zcard(port: int, expected: int) -> None:
        with RespClient(port) as c:
            assert c.execute("ZCARD", f"z:{0:016d}") == expected

    def run_recheck(self) -> dict[str, Any]:
        print("\n=== Stability Recheck (Round 2 on Key Representative Cases) ===", flush=True)
        pair, out = ALL_SPECS[:2], {}
        out.update(self.run_suite(pair, [("B1_get_d1_rep2", ["--cmd=GET __rand__int__", "--rand_int_count=200000", "--rand_int_length=16", "--qps=3000000", *D1], "get", False)], lambda s: self.prefill_strings(s.port, 200_000, 16)))
        out.update(self.run_suite(pair, [
            ("C2_hget_10k_d1_rep2", ["--cmd=HGET h:__rand__int:200__ __rand__int__", "--rand_int_count=10000", "--rand_int_length=16", "--qps=3000000", *D1], "hget", False),
            ("C2_hgetall_10k_d1_rep2", ["--cmd=HGETALL h:__rand__int:200__", "--rand_int_length=16", "--qps=100000", *D1], "hgetall", False, 5000),
            ("C2_hset_10k_d1_rep2", ["--cmd=HSET h:__rand__int:200__ __rand__int__ __rand_str__", "--rand_int_count=10000", "--rand_int_length=16", "--rand_str_length=16", "--qps=3000000", *D1], "hset", False),
        ], lambda s: prefill_collection(s.port, "hash", 200, 10_000)))
        out.update(self.run_suite(pair, [("D2_sismember_10k_d1_rep2", ["--cmd=SISMEMBER s:__rand__int:200__ __rand__int__", "--rand_int_count=10000", "--rand_int_length=16", "--qps=3000000", *D1], "sismember", False)], lambda s: prefill_collection(s.port, "set", 200, 10_000)))
        out.update(self.run_suite(pair, [
            ("E2_zrange10_10k_d1_rep2", ["--cmd=ZRANGE z:__rand__int:200__ 0 9 WITHSCORES", "--rand_int_length=16", "--qps=3000000", *D1], "zrange", False),
            ("E2_zadd_10k_d1_rep2", ["--cmd=ZADD z:__rand__int:200__ __rand__int:100000__ __rand__int__", "--rand_int_count=10000", "--rand_int_length=16", "--qps=3000000", *D1], "zadd", False),
        ], lambda s: prefill_collection(s.port, "zset", 200, 10_000)))
        return out

    def collect_env(self) -> dict[str, Any]:
        def out(cmd: list[str]) -> str:
            try: return subprocess.check_output(cmd, text=True).strip()
            except Exception: return ""
        return {
            "timestamp": time.strftime("%Y-%m-%d %H:%M:%S %Z"),
            "cpu_brand": out(["sysctl", "-n", "machdep.cpu.brand_string"]), "ncpu": out(["sysctl", "-n", "hw.ncpu"]),
            "mem_gib": round(int(out(["sysctl", "-n", "hw.memsize"]) or "0") / (1024 ** 3), 1),
            "macos_version": out(["sw_vers", "-productVersion"]), "redis_version": out([str(self.redis_bin), "--version"]),
            "cache_bin": str(self.cache_bin), "bench_bin": str(self.bench_bin),
            "mach_timebase": {"numer": _TB_NUMER, "denom": _TB_DENOM},
        }


def main() -> int:
    p = argparse.ArgumentParser(description="Benchmark cache_server vs redis-server via proxy-benchmark.")
    for flag, kw in (
        ("--cache-bin", {"type": pathlib.Path, "default": DEFAULT_CACHE_BIN}),
        ("--redis-bin", {"type": pathlib.Path, "default": DEFAULT_REDIS_BIN}),
        ("--bench-bin", {"type": pathlib.Path, "default": DEFAULT_BENCH_BIN}),
        ("--groups", {"default": "A,B,C,D,E,R"}), ("--servers", {"default": "redis,cache_1w,cache_2w,cache_4w"}),
        ("--seconds", {"type": int, "default": 8}), ("--calibrate", {"action": "store_true"}),
        ("--out", {"type": pathlib.Path, "default": ROOT / "benchmark" / "results.json"}),
    ):
        p.add_argument(flag, **kw)
    args = p.parse_args()

    env = BenchEnv(args.cache_bin, args.redis_bin, args.bench_bin, args.seconds)
    groups = {g.strip().upper() for g in args.groups.split(",") if g.strip()}
    specs = [s for s in ALL_SPECS if s.name in {x.strip() for x in args.servers.split(",") if x.strip()}]

    data = json.loads(args.out.read_text()) if args.out.exists() and not args.calibrate else {}
    data["env"] = env.collect_env()
    if args.calibrate:
        data["calibration"] = env.run_calibration()
    else:
        for g, key, fn in (
            ("A", "group_a", lambda: env.run_group_a(specs)), ("B", "group_b", lambda: env.run_group_b(specs)),
            ("C", "group_c", lambda: env.run_group_c(specs)), ("D", "group_d", lambda: env.run_group_d(specs)),
            ("E", "group_e", lambda: env.run_group_e(specs)), ("R", "recheck", env.run_recheck),
        ):
            if g in groups: data[key] = fn()

    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(data, indent=2, ensure_ascii=False) + "\n")
    print(f"\nSaved results to {args.out}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
