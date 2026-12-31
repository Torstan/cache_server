#!/usr/bin/env python3
"""Adversarial black-box TCP fault tests for cache_server replication.

Strictly independent of production C++ internals: interacts ONLY via public
CLI flags, standard RESP2 commands, and the public CACHE.REPL v2 wire protocol.

Runs 4 adversarial scenarios and reports each PASS / FAIL independently so every
contract violation is surfaced in one run:
  1. Non-atomic malformed DONE frame (valid slot + out-of-range slot)
  2. Mid-flight wire faults on an already-Online replica with live data
     (corrupt SNAPSHOT, seq-gap LOG, wrong-slot LOG, wrong-session frames)
  3. Slow-drip (Slowloris) master trickle exceeding bounded poll deadline
  4. Reverse attack on master: malformed HELLO burst + stalled slow replica
     head-of-line blocking a healthy replica
"""

from __future__ import annotations

import pathlib
import re
import select
import socket
import subprocess
import sys
import tempfile
import threading
import time

SANITIZER_RE = re.compile(
    r"ERROR: AddressSanitizer|ERROR: LeakSanitizer|WARNING: ThreadSanitizer|"
    r"SUMMARY: UndefinedBehaviorSanitizer|runtime error:"
)


def pack_cmd(*args: bytes | str) -> bytes:
  parts = [f"*{len(args)}\r\n".encode("ascii")]
  for arg in args:
    raw = arg.encode("utf-8") if isinstance(arg, str) else arg
    parts.append(f"${len(raw)}\r\n".encode("ascii"))
    parts.append(raw)
    parts.append(b"\r\n")
  return b"".join(parts)


class RespConn:

  def __init__(self, port: int, timeout: float = 5.0):
    self.sock = socket.create_connection(("127.0.0.1", port), timeout=timeout)
    self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    self.sock.settimeout(timeout)
    self.buf = bytearray()

  def close(self) -> None:
    try:
      self.sock.close()
    except OSError:
      pass

  def __enter__(self) -> "RespConn":
    return self

  def __exit__(self, *_exc) -> None:
    self.close()

  def _read_line(self) -> bytes:
    while True:
      idx = self.buf.find(b"\r\n")
      if idx >= 0:
        line = bytes(self.buf[:idx])
        del self.buf[: idx + 2]
        return line
      chunk = self.sock.recv(65536)
      if not chunk:
        raise EOFError("unexpected EOF from server")
      self.buf.extend(chunk)

  def _read_exact(self, n: int) -> bytes:
    while len(self.buf) < n:
      chunk = self.sock.recv(max(4096, n - len(self.buf)))
      if not chunk:
        raise EOFError("unexpected EOF from server")
      self.buf.extend(chunk)
    out = bytes(self.buf[:n])
    del self.buf[:n]
    return out

  def read_reply(self):
    line = self._read_line()
    prefix = line[:1]
    body = line[1:]
    if prefix == b"+":
      return ("+", body.decode("utf-8", errors="replace"))
    if prefix == b"-":
      return ("-", body.decode("utf-8", errors="replace"))
    if prefix == b":":
      return (":", int(body))
    if prefix == b"$":
      length = int(body)
      if length == -1:
        return ("$", None)
      payload = self._read_exact(length)
      trailer = self._read_exact(2)
      assert trailer == b"\r\n", f"bad bulk trailer: {trailer!r}"
      return ("$", payload)
    if prefix == b"*":
      count = int(body)
      if count == -1:
        return ("*", None)
      return ("*", [self.read_reply() for _ in range(count)])
    raise AssertionError(f"unexpected RESP reply line: {line!r}")

  def execute(self, *args: bytes | str):
    self.sock.sendall(pack_cmd(*args))
    return self.read_reply()


def read_resp_array_raw(conn: socket.socket, timeout: float = 5.0) -> bytes:
  """Read one complete RESP2 bulk array frame from conn and return its raw bytes."""
  conn.settimeout(timeout)
  raw = bytearray()
  buf = bytearray()

  def fill() -> None:
    chunk = conn.recv(65536)
    if not chunk:
      raise EOFError("EOF while reading RESP array")
    raw.extend(chunk)
    buf.extend(chunk)

  def read_line() -> bytes:
    while True:
      idx = buf.find(b"\r\n")
      if idx >= 0:
        line = bytes(buf[:idx])
        del buf[: idx + 2]
        return line
      fill()

  def skip_exact(n: int) -> None:
    while len(buf) < n:
      fill()
    del buf[:n]

  try:
    header = read_line()
    if not header.startswith(b"*"):
      return bytes(raw)
    count = int(header[1:])
    for _ in range(count):
      bulk_hdr = read_line()
      if not bulk_hdr.startswith(b"$"):
        return bytes(raw)
      bulk_len = int(bulk_hdr[1:])
      if bulk_len >= 0:
        skip_exact(bulk_len + 2)
  except (OSError, EOFError, ValueError):
    pass
  return bytes(raw)


def parse_wire_frames(raw: bytes) -> list[list[bytes]]:
  """Parse a sequence of RESP2 bulk arrays from raw bytes."""
  frames: list[list[bytes]] = []
  pos = 0
  n = len(raw)
  while pos < n:
    if raw[pos : pos + 1] != b"*":
      break
    end = raw.find(b"\r\n", pos)
    if end < 0:
      break
    count = int(raw[pos + 1 : end])
    pos = end + 2
    items: list[bytes] = []
    ok = True
    for _ in range(count):
      if raw[pos : pos + 1] != b"$":
        ok = False
        break
      lend = raw.find(b"\r\n", pos)
      if lend < 0:
        ok = False
        break
      blen = int(raw[pos + 1 : lend])
      pos = lend + 2
      if pos + blen + 2 > n:
        ok = False
        break
      items.append(raw[pos : pos + blen])
      pos += blen + 2
    if not ok:
      break
    frames.append(items)
  return frames


def pick_port() -> int:
  with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(("127.0.0.1", 0))
    return int(s.getsockname()[1])


def wait_for_port(port: int, proc: subprocess.Popen[bytes], log_path: pathlib.Path) -> None:
  deadline = time.monotonic() + 15.0
  while time.monotonic() < deadline:
    if proc.poll() is not None:
      log_text = log_path.read_text(encoding="utf-8", errors="replace") if log_path.exists() else ""
      raise RuntimeError(f"server exited early (rc={proc.returncode}): {log_text}")
    try:
      with socket.create_connection(("127.0.0.1", port), timeout=0.2):
        return
    except OSError:
      time.sleep(0.02)
  raise TimeoutError(f"server did not listen on 127.0.0.1:{port}")


def start_server(
    server_bin: pathlib.Path,
    port: int,
    extra_args: list[str],
    log_path: pathlib.Path,
    workers: int = 1,
    coroutines: int = 16,
) -> tuple[subprocess.Popen[bytes], object]:
  log_file = log_path.open("ab")
  proc = subprocess.Popen(
      [str(server_bin), str(port), str(workers), str(coroutines), *extra_args],
      stdout=log_file,
      stderr=subprocess.STDOUT,
  )
  try:
    wait_for_port(port, proc, log_path)
  except Exception:
    stop_server(proc, log_file)
    raise
  return proc, log_file


def stop_server(proc: subprocess.Popen[bytes] | None, log_file: object | None) -> None:
  if proc is not None and proc.poll() is None:
    proc.terminate()
    try:
      proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
      proc.kill()
      proc.wait(timeout=5)
  if log_file is not None:
    log_file.close()  # type: ignore[attr-defined]


def wait_until(predicate, timeout_s: float, desc: str) -> None:
  deadline = time.monotonic() + timeout_s
  last_err: Exception | None = None
  while time.monotonic() < deadline:
    try:
      if predicate():
        return
    except Exception as exc:  # noqa: BLE001
      last_err = exc
    time.sleep(0.1)
  raise AssertionError(f"timed out waiting for {desc} (last_err={last_err!r})")


def discover_slots_via_wire(master_port: int, keys: list[str]) -> tuple[str, dict[str, int]]:
  """Observe (session_id, key -> slot_id) strictly from public CACHE.REPL HELLO/LOG wire frames."""
  with RespConn(master_port) as mc:
    for k in keys:
      assert mc.execute("SET", k, "probe") == ("+", "OK")

  with socket.create_connection(("127.0.0.1", master_port), timeout=5.0) as s:
    s.settimeout(5.0)
    s.sendall(pack_cmd("CACHE.REPL", "HELLO", "wire-observer", "2", "", "0"))
    chunks = bytearray()
    while True:
      data = s.recv(65536)
      if not data:
        break
      chunks.extend(data)

  session_id = ""
  key_to_slot: dict[str, int] = {}
  for frame in parse_wire_frames(bytes(chunks)):
    if len(frame) >= 3 and frame[0] == b"CACHE.REPL":
      if frame[1] == b"BEGIN" and len(frame) >= 4:
        session_id = frame[2].decode("utf-8")
      elif frame[1] == b"LOG" and len(frame) >= 10:
        slot = int(frame[3].decode("ascii"))
        key = frame[9].decode("utf-8")
        if key in keys:
          key_to_slot[key] = slot
  assert session_id and len(key_to_slot) == len(keys), (
      f"failed to discover slots via wire: session={session_id!r}, found={key_to_slot}"
  )
  return session_id, key_to_slot


def scenario_1_malformed_done_must_be_atomic(
    server_bin: pathlib.Path, log_dir: pathlib.Path
) -> None:
  """Attack 1: A DONE frame with [valid_slot, out_of_range_slot] must be rejected atomically."""
  obs_port = pick_port()
  replica_port = pick_port()
  obs_proc, obs_fh = start_server(server_bin, obs_port, [], log_dir / "s1_obs_master.log")
  try:
    _, slot_map = discover_slots_via_wire(obs_port, ["adv:atomic"])
    valid_slot = slot_map["adv:atomic"]
  finally:
    stop_server(obs_proc, obs_fh)

  fake_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
  fake_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
  fake_sock.bind(("127.0.0.1", 0))
  fake_port = int(fake_sock.getsockname()[1])
  fake_sock.listen(8)
  fake_sock.settimeout(0.2)

  stop_ev = threading.Event()
  delivered = threading.Event()

  def fake_master() -> None:
    while not stop_ev.is_set():
      try:
        client, _ = fake_sock.accept()
      except socket.timeout:
        continue
      except OSError:
        break
      try:
        hello = read_resp_array_raw(client)
        if hello:
          # Send valid BEGIN followed by a malformed DONE containing valid_slot FIRST
          # and an out-of-range slot (9999999) SECOND.
          client.sendall(
              pack_cmd("CACHE.REPL", "BEGIN", "s1-sess", "1")
              + pack_cmd("CACHE.REPL", "DONE", "s1-sess", "2", str(valid_slot), "0", "9999999", "0")
          )
          delivered.set()
      except OSError:
        pass
      finally:
        client.close()

  t = threading.Thread(target=fake_master, daemon=True)
  t.start()
  rep_proc = None
  rep_fh = None
  try:
    rep_proc, rep_fh = start_server(
        server_bin,
        replica_port,
        [
            "--replica",
            f"--master=127.0.0.1:{fake_port}",
            "--replica-id=s1-rep",
            "--replica-reads",
        ],
        log_dir / "s1_replica.log",
    )
    assert delivered.wait(timeout=10.0), "replica did not poll fake master"
    time.sleep(0.25)

    with RespConn(replica_port, timeout=3.0) as rc:
      reply = rc.execute("GET", "adv:atomic")
    assert reply[0] == "-" and reply[1].startswith("TRYAGAIN"), (
        f"CONTRACT VIOLATION (non-atomic DONE): valid slot {valid_slot} became readable "
        f"(reply={reply!r}) despite malformed DONE containing out-of-range slot 9999999"
    )
  finally:
    stop_ev.set()
    fake_sock.close()
    t.join(timeout=5.0)
    stop_server(rep_proc, rep_fh)


def scenario_2_online_replica_midflight_faults(
    server_bin: pathlib.Path, log_dir: pathlib.Path
) -> None:
  """Attack 2: Inject corrupt SNAPSHOT, seq-gap LOG, wrong-slot LOG, and wrong-session frames
  into an ALREADY-ONLINE replica holding live data; verify isolation & full self-healing."""
  master_port = pick_port()
  replica_port = pick_port()
  master_proc, master_fh = start_server(
      server_bin, master_port, [], log_dir / "s2_master.log", workers=1, coroutines=16
  )

  # Pick two keys that land on distinct slots (discovered strictly via wire).
  _, smap = discover_slots_via_wire(master_port, ["live:k1", "live:k2", "live:k3"])
  k1 = "live:k1"
  k2 = "live:k2" if smap["live:k2"] != smap[k1] else "live:k3"
  slot1, slot2 = smap[k1], smap[k2]
  assert slot1 != slot2, "failed to find two distinct slots"

  with RespConn(master_port) as mc:
    assert mc.execute("SET", k1, "good-v1") == ("+", "OK")
    assert mc.execute("SET", k2, "good-v2") == ("+", "OK")

  proxy_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
  proxy_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
  proxy_sock.bind(("127.0.0.1", 0))
  proxy_port = int(proxy_sock.getsockname()[1])
  proxy_sock.listen(16)
  proxy_sock.settimeout(0.2)

  stop_ev = threading.Event()
  lock = threading.Lock()
  mode = ["pass"]  # "pass", "corrupt_snap", "seq_gap", "wrong_slot", "wrong_session"
  observed_session = [""]
  observed_seq1 = [0]
  fault_injected = threading.Event()

  def proxy_loop() -> None:
    while not stop_ev.is_set():
      try:
        client, _ = proxy_sock.accept()
      except socket.timeout:
        continue
      except OSError:
        break
      try:
        hello = read_resp_array_raw(client)
        if not hello:
          client.close()
          continue
        with lock:
          cur_mode = mode[0]
          sid = observed_session[0]
          s1_seq = observed_seq1[0]

        if cur_mode == "pass":
          with socket.create_connection(("127.0.0.1", master_port), timeout=5.0) as up:
            up.settimeout(5.0)
            up.sendall(hello)
            resp_bytes = bytearray()
            while True:
              chunk = up.recv(65536)
              if not chunk:
                break
              resp_bytes.extend(chunk)
          for fr in parse_wire_frames(bytes(resp_bytes)):
            if len(fr) >= 4 and fr[0] == b"CACHE.REPL":
              if fr[1] == b"BEGIN":
                with lock:
                  observed_session[0] = fr[2].decode("utf-8")
              elif fr[1] == b"DONE":
                cnt = int(fr[3].decode("ascii"))
                for idx in range(cnt):
                  sl = int(fr[4 + idx * 2].decode("ascii"))
                  sq = int(fr[5 + idx * 2].decode("ascii"))
                  if sl == slot1:
                    with lock:
                      observed_seq1[0] = max(observed_seq1[0], sq)
          client.sendall(bytes(resp_bytes))
          client.close()
        elif cur_mode == "corrupt_snap":
          client.sendall(
              pack_cmd("CACHE.REPL", "BEGIN", sid, "0")
              + pack_cmd("CACHE.REPL", "SNAPSHOT", sid, str(slot1), str(s1_seq + 1), "CORRUPT!!!")
              + pack_cmd("CACHE.REPL", "DONE", sid, "1", str(slot1), str(s1_seq + 1))
          )
          client.close()
          with lock:
            mode[0] = "hold"
          fault_injected.set()
        elif cur_mode == "seq_gap":
          client.sendall(
              pack_cmd("CACHE.REPL", "BEGIN", sid, "0")
              + pack_cmd(
                  "CACHE.REPL", "LOG", sid, str(slot1), str(s1_seq + 5),
                  "1000000", "0", "3", "SET", k1, "poisoned-gap"
              )
              + pack_cmd("CACHE.REPL", "DONE", sid, "1", str(slot1), str(s1_seq + 5))
          )
          client.close()
          with lock:
            mode[0] = "hold"
          fault_injected.set()
        elif cur_mode == "wrong_slot":
          client.sendall(
              pack_cmd("CACHE.REPL", "BEGIN", sid, "0")
              + pack_cmd(
                  "CACHE.REPL", "LOG", sid, str(slot1), str(s1_seq + 1),
                  "1000000", "0", "3", "SET", k2, "hijacked-k2"
              )
              + pack_cmd("CACHE.REPL", "DONE", sid, "1", str(slot1), str(s1_seq + 1))
          )
          client.close()
          with lock:
            mode[0] = "hold"
          fault_injected.set()
        elif cur_mode == "wrong_session":
          client.sendall(
              pack_cmd("CACHE.REPL", "BEGIN", sid, "0")
              + pack_cmd(
                  "CACHE.REPL", "LOG", "bogus-session", str(slot1), str(s1_seq + 1),
                  "1000000", "0", "3", "SET", k1, "wrong-sess-val"
              )
              + pack_cmd("CACHE.REPL", "DONE", "bogus-session", "1", str(slot1), str(s1_seq + 1))
          )
          client.close()
          with lock:
            mode[0] = "hold"
          fault_injected.set()
        else:
          # "hold": refuse poll briefly while assertions inspect replica state.
          client.close()
      except OSError:
        try:
          client.close()
        except OSError:
          pass

  pt = threading.Thread(target=proxy_loop, daemon=True)
  pt.start()
  rep_proc = None
  rep_fh = None
  try:
    rep_proc, rep_fh = start_server(
        server_bin,
        replica_port,
        [
            "--replica",
            f"--master=127.0.0.1:{proxy_port}",
            "--replica-id=s2-rep",
            "--replica-reads",
        ],
        log_dir / "s2_replica.log",
    )

    def both_online() -> bool:
      with RespConn(replica_port, timeout=3.0) as rc:
        return rc.execute("GET", k1) == ("$", b"good-v1") and rc.execute("GET", k2) == ("$", b"good-v2")

    wait_until(both_online, timeout_s=20.0, desc="initial online convergence")

    for fault_name, expect_slot1_offline in [
        ("corrupt_snap", True),
        ("seq_gap", True),
        ("wrong_slot", True),
        ("wrong_session", False),
    ]:
      fault_injected.clear()
      with lock:
        mode[0] = fault_name
      assert fault_injected.wait(timeout=10.0), f"replica did not poll during {fault_name}"
      time.sleep(0.2)

      with RespConn(replica_port, timeout=3.0) as rc:
        r1 = rc.execute("GET", k1)
        r2 = rc.execute("GET", k2)
      assert r2 == ("$", b"good-v2"), (
          f"{fault_name}: unrelated online key {k2} was corrupted or dropped: {r2!r}"
      )
      if expect_slot1_offline:
        assert r1[0] == "-" and r1[1].startswith("TRYAGAIN"), (
            f"{fault_name}: affected slot {slot1} must drop to TRYAGAIN, got {r1!r}"
        )
      else:
        assert r1 == ("$", b"good-v1"), (
            f"{fault_name}: wrong-session frame must not alter online key {k1}, got {r1!r}"
        )

      # Re-enable pass-through to real master and verify full self-healing.
      with lock:
        mode[0] = "pass"
      wait_until(both_online, timeout_s=20.0, desc=f"self-healing after {fault_name}")
  finally:
    stop_ev.set()
    proxy_sock.close()
    pt.join(timeout=5.0)
    stop_server(rep_proc, rep_fh)
    stop_server(master_proc, master_fh)


def scenario_3_slow_drip_master_must_time_out(
    server_bin: pathlib.Path, log_dir: pathlib.Path
) -> None:
  """Attack 3: A slow-drip master sending 1 byte every 1.5s (below per-read 5s SO_RCVTIMEO)
  must not pin the replica's polling loop indefinitely past a bounded total poll deadline."""
  replica_port = pick_port()
  drip_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
  drip_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
  drip_sock.bind(("127.0.0.1", 0))
  drip_port = int(drip_sock.getsockname()[1])
  drip_sock.listen(8)
  drip_sock.settimeout(0.2)

  stop_ev = threading.Event()
  drip_started = threading.Event()
  replica_disconnected_early = threading.Event()
  drip_duration_s = [0.0]
  max_wait_s = 16.0

  def drip_master() -> None:
    while not stop_ev.is_set():
      try:
        client, _ = drip_sock.accept()
      except socket.timeout:
        continue
      except OSError:
        break
      try:
        hello = read_resp_array_raw(client)
        if not hello:
          client.close()
          continue
        drip_started.set()
        t0 = time.monotonic()
        # Send valid BEGIN then trickle a fake huge bulk payload 1 byte every 1.0s
        # (well below 5s per-read SO_RCVTIMEO) and watch for replica EOF/disconnect.
        client.sendall(
            pack_cmd("CACHE.REPL", "BEGIN", "drip-s1", "1")
            + b"*6\r\n$10\r\nCACHE.REPL\r\n$8\r\nSNAPSHOT\r\n$7\r\ndrip-s1\r\n"
            + b"$1\r\n0\r\n$1\r\n1\r\n$10000\r\n"
        )
        while not stop_ev.is_set() and (time.monotonic() - t0) < max_wait_s:
          readable, _, _ = select.select([client], [], [], 1.0)
          if readable:
            try:
              if not client.recv(64):
                drip_duration_s[0] = time.monotonic() - t0
                replica_disconnected_early.set()
                break
            except OSError:
              drip_duration_s[0] = time.monotonic() - t0
              replica_disconnected_early.set()
              break
          try:
            client.sendall(b"x")
          except OSError:
            drip_duration_s[0] = time.monotonic() - t0
            replica_disconnected_early.set()
            break
        else:
          drip_duration_s[0] = time.monotonic() - t0
      except OSError:
        pass
      finally:
        client.close()
      break

  t = threading.Thread(target=drip_master, daemon=True)
  t.start()
  rep_proc = None
  rep_fh = None
  try:
    rep_proc, rep_fh = start_server(
        server_bin,
        replica_port,
        [
            "--replica",
            f"--master=127.0.0.1:{drip_port}",
            "--replica-id=s3-rep",
            "--replica-reads",
        ],
        log_dir / "s3_replica.log",
    )
    assert drip_started.wait(timeout=10.0), "replica never connected to slow-drip master"
    t.join(timeout=max_wait_s + 5.0)
    assert replica_disconnected_early.is_set(), (
        f"CONTRACT VIOLATION (no total poll deadline): replica remained pinned to slow-drip "
        f"master for {drip_duration_s[0]:.1f}s (>= {max_wait_s:.0f}s) without timing out"
    )
  finally:
    stop_ev.set()
    drip_sock.close()
    t.join(timeout=5.0)
    stop_server(rep_proc, rep_fh)


def scenario_4_reverse_attack_on_master(
    server_bin: pathlib.Path, log_dir: pathlib.Path
) -> None:
  """Attack 4: Malformed HELLO flood + stalled slow replica must not crash master,
  stall client reads/writes, or head-of-line block a second healthy replica."""
  master_port = pick_port()
  healthy_rep_port = pick_port()
  master_proc, master_fh = start_server(
      server_bin,
      master_port,
      ["--binlog-budget=0"],
      log_dir / "s4_master.log",
      workers=2,
      coroutines=16,
  )
  rep_proc = None
  rep_fh = None
  slow_sock = None
  try:
    # 4A: Send burst of malformed CACHE.REPL HELLO frames to master.
    malformed_hellos = [
        pack_cmd("CACHE.REPL", "HELLO", "", "2", "", "0"),                      # empty replica_id
        pack_cmd("CACHE.REPL", "HELLO", "bad-v1", "1", "", "0"),                # obsolete version 1
        pack_cmd("CACHE.REPL", "HELLO", "bad-cnt", "2", "", "5", "0", "1"),     # mismatched count
        pack_cmd("CACHE.REPL", "HELLO", "bad-slot", "2", "", "1", "99999999", "1"),  # out-of-range
        pack_cmd("CACHE.REPL", "UNKNOWN", "x"),                                 # unknown subcmd
    ]
    for payload in malformed_hellos:
      with socket.create_connection(("127.0.0.1", master_port), timeout=3.0) as s:
        s.settimeout(2.0)
        s.sendall(payload)
        try:
          _ = s.recv(4096)
        except OSError:
          pass

    # Seed ~6 MiB across 60 keys so snapshot transmission exceeds TCP send+recv buffers.
    big_val = b"S" * (100 * 1024)
    with RespConn(master_port, timeout=10.0) as mc:
      for i in range(60):
        assert mc.execute("SET", f"hol:k{i}", big_val) == ("+", "OK")
      assert mc.execute("SET", "hol:marker", "ready") == ("+", "OK")

    # 4B: Connect a stalled slow replica that sends valid HELLO and NEVER reads responses.
    slow_sock = socket.create_connection(("127.0.0.1", master_port), timeout=5.0)
    slow_sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 8192)
    slow_sock.sendall(pack_cmd("CACHE.REPL", "HELLO", "stalled-replica", "2", "", "0"))
    time.sleep(0.25)

    # Normal business clients must still be fast while slow replica is stalled.
    t_client = time.monotonic()
    with RespConn(master_port, timeout=2.0) as cli:
      assert cli.execute("SET", "hol:biz", "ok") == ("+", "OK")
      assert cli.execute("GET", "hol:biz") == ("$", b"ok")
    client_elapsed = time.monotonic() - t_client
    assert client_elapsed < 1.0, f"business client stalled for {client_elapsed:.2f}s"

    # Now launch a second HEALTHY replica while the slow replica remains connected & unread.
    t_sync_start = time.monotonic()
    rep_proc, rep_fh = start_server(
        server_bin,
        healthy_rep_port,
        [
            "--replica",
            f"--master=127.0.0.1:{master_port}",
            "--replica-id=healthy-replica",
            "--replica-reads",
        ],
        log_dir / "s4_healthy_replica.log",
    )

    def healthy_converged() -> bool:
      with RespConn(healthy_rep_port, timeout=2.0) as rc:
        return rc.execute("GET", "hol:marker") == ("$", b"ready")

    sla_s = 6.0
    try:
      wait_until(healthy_converged, timeout_s=sla_s, desc="healthy replica sync under slow replica")
    except AssertionError as exc:
      elapsed = time.monotonic() - t_sync_start
      raise AssertionError(
          f"CONTRACT VIOLATION (ReplicationWorker HOL blocking): healthy replica failed to "
          f"converge within {elapsed:.1f}s SLA while slow replica stalled unread"
      ) from exc
  finally:
    if slow_sock is not None:
      try:
        slow_sock.close()
      except OSError:
        pass
    stop_server(rep_proc, rep_fh)
    stop_server(master_proc, master_fh)


def main() -> int:
  server_bin = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else pathlib.Path("build/cache_server")
  if not server_bin.is_file():
    print(f"missing server binary: {server_bin}", file=sys.stderr)
    return 2

  scenarios = [
      ("1_non_atomic_malformed_done", scenario_1_malformed_done_must_be_atomic),
      ("2_online_replica_midflight_faults", scenario_2_online_replica_midflight_faults),
      ("3_slow_drip_master_timeout", scenario_3_slow_drip_master_must_time_out),
      ("4_reverse_attack_master_hol", scenario_4_reverse_attack_on_master),
  ]

  failures = 0
  with tempfile.TemporaryDirectory(prefix="cache-server-repl-adv-") as tmp:
    log_dir = pathlib.Path(tmp)
    for name, fn in scenarios:
      t0 = time.monotonic()
      try:
        fn(server_bin, log_dir)
        print(f"[PASS] {name} ({time.monotonic() - t0:.2f}s)", flush=True)
      except Exception as exc:  # noqa: BLE001
        failures += 1
        print(f"[FAIL] {name} ({time.monotonic() - t0:.2f}s): {exc}", flush=True)

    for log_path in sorted(log_dir.glob("*.log")):
      text = log_path.read_text(encoding="utf-8", errors="replace")
      if SANITIZER_RE.search(text):
        failures += 1
        print(f"[FAIL] sanitizer report in {log_path.name}:\n{text}", flush=True)

  if failures:
    print(f"\nSummary: {failures}/{len(scenarios)} adversarial scenario(s) FAILED", file=sys.stderr)
    return 1
  print(f"\nSummary: all {len(scenarios)} adversarial scenarios PASSED")
  return 0


if __name__ == "__main__":
  raise SystemExit(main())
