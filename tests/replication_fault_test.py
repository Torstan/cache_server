#!/usr/bin/env python3
"""Black-box TCP replication fault & snapshot integration tests.

Exercises cache_server strictly through public CLI flags, standard RESP2 TCP
commands, and the public CACHE.REPL v2 wire protocol without depending on any
production source internals.
"""

from __future__ import annotations

import pathlib
import re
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
    time.sleep(0.15)
  raise AssertionError(f"timed out waiting for {desc} (last_err={last_err!r})")


def check_sanitizer_logs(log_dir: pathlib.Path) -> None:
  for log_path in sorted(log_dir.glob("*.log")):
    text = log_path.read_text(encoding="utf-8", errors="replace")
    if SANITIZER_RE.search(text):
      raise AssertionError(f"detected sanitizer report in {log_path.name}:\n{text}")


def test_zero_binlog_snapshot_and_master_restart(
    server_bin: pathlib.Path, log_dir: pathlib.Path
) -> None:
  master_port = pick_port()
  replica_port = pick_port()
  master_log = log_dir / "snap_master.log"
  master2_log = log_dir / "restart_master.log"
  replica_log = log_dir / "snap_replica.log"

  master_proc = None
  master_fh = None
  replica_proc = None
  replica_fh = None
  try:
    # Scenario A: Master with --binlog-budget=0 must converge replica via snapshots.
    master_proc, master_fh = start_server(
        server_bin, master_port, ["--binlog-budget=0"], master_log, workers=2, coroutines=16
    )

    binary_key = b"snap:bin\x00key\r\n"
    binary_val = b"val\x00\xff\r\n"
    with RespConn(master_port) as mc:
      assert mc.execute("SET", "snap:str", "hello-snapshot") == ("+", "OK")
      assert mc.execute("SET", binary_key, binary_val) == ("+", "OK")
      assert mc.execute("SET", "snap:ttl", "alive", "EX", "120") == ("+", "OK")

      h_args: list[str] = ["HSET", "snap:h"]
      s_args: list[str] = ["SADD", "snap:s"]
      z_args: list[str] = ["ZADD", "snap:z"]
      for i in range(160):
        member = f"m{i:03d}"
        h_args.extend([member, f"hv{i:03d}"])
        s_args.append(member)
        z_args.extend([f"{i * 0.5:.1f}", member])
      assert mc.execute(*h_args) == (":", 160)
      assert mc.execute(*s_args) == (":", 160)
      assert mc.execute(*z_args) == (":", 160)

    # Probe master continuously while replica performs full snapshot sync.
    probe_stop = threading.Event()
    probe_errors: list[str] = []
    probe_count = 0

    def master_probe() -> None:
      nonlocal probe_count
      try:
        with RespConn(master_port, timeout=3.0) as pc:
          i = 0
          while not probe_stop.is_set():
            k = f"probe:{i % 8}"
            v = f"pv:{i}".encode("ascii")
            assert pc.execute("SET", k, v) == ("+", "OK")
            assert pc.execute("GET", k) == ("$", v)
            probe_count += 1
            i += 1
            time.sleep(0.01)
      except Exception as exc:  # noqa: BLE001
        probe_errors.append(repr(exc))

    probe_thread = threading.Thread(target=master_probe)
    probe_thread.start()
    try:
      replica_proc, replica_fh = start_server(
          server_bin,
          replica_port,
          [
              "--replica",
              f"--master=127.0.0.1:{master_port}",
              "--replica-id=snap-replica",
              "--replica-reads",
          ],
          replica_log,
          workers=1,
          coroutines=16,
      )

      def snap_converged() -> bool:
        with RespConn(replica_port, timeout=3.0) as rc:
          if rc.execute("GET", "snap:str") != ("$", b"hello-snapshot"):
            return False
          if rc.execute("GET", binary_key) != ("$", binary_val):
            return False
          if rc.execute("HLEN", "snap:h") != (":", 160):
            return False
          if rc.execute("SCARD", "snap:s") != (":", 160):
            return False
          if rc.execute("ZCARD", "snap:z") != (":", 160):
            return False
          ttl = rc.execute("TTL", "snap:ttl")
          return ttl[0] == ":" and 1 <= ttl[1] <= 120

      wait_until(snap_converged, timeout_s=30.0, desc="zero-binlog snapshot convergence")
    finally:
      probe_stop.set()
      probe_thread.join(timeout=5.0)

    assert not probe_errors, f"master client probes failed during snapshot sync: {probe_errors}"
    assert probe_count > 0, "master probe thread did not execute any requests"

    with RespConn(replica_port, timeout=3.0) as rc:
      assert rc.execute("HGET", "snap:h", "m000") == ("$", b"hv000")
      assert rc.execute("HGET", "snap:h", "m159") == ("$", b"hv159")
      assert rc.execute("SISMEMBER", "snap:s", "m077") == (":", 1)
      assert rc.execute("ZSCORE", "snap:z", "m040") == ("$", b"20")
      assert rc.execute("ZRANGE", "snap:z", "0", "2", "WITHSCORES") == (
          "*",
          [
              ("$", b"m000"),
              ("$", b"0"),
              ("$", b"m001"),
              ("$", b"0.5"),
              ("$", b"m002"),
              ("$", b"1"),
          ],
      )
      ro_reply = rc.execute("SET", "snap:ro", "blocked")
      assert ro_reply[0] == "-" and "READONLY" in ro_reply[1], f"expected READONLY, got {ro_reply!r}"

    # Scenario B: Kill master and restart a fresh empty master on the same port.
    # Replica must detect the new master session, drop old keys, and converge to new data.
    stop_server(master_proc, master_fh)
    master_proc, master_fh = None, None

    master_proc, master_fh = start_server(
        server_bin, master_port, [], master2_log, workers=1, coroutines=16
    )
    with RespConn(master_port) as mc2:
      assert mc2.execute("SET", "after:str", "fresh-master") == ("+", "OK")
      assert mc2.execute("HSET", "after:h", "k", "v") == (":", 1)
      assert mc2.execute("ZADD", "after:z", "3.5", "z1") == (":", 1)

    def restart_converged() -> bool:
      with RespConn(replica_port, timeout=3.0) as rc:
        if rc.execute("GET", "after:str") != ("$", b"fresh-master"):
          return False
        if rc.execute("HGET", "after:h", "k") != ("$", b"v"):
          return False
        if rc.execute("ZSCORE", "after:z", "z1") != ("$", b"3.5"):
          return False
        # Old keys from the previous master must be cleared after session reset.
        return rc.execute("EXISTS", "snap:str", "snap:h", "snap:s", "snap:z") == (":", 0)

    wait_until(restart_converged, timeout_s=30.0, desc="master restart session reset convergence")
  finally:
    stop_server(replica_proc, replica_fh)
    stop_server(master_proc, master_fh)


def _read_hello_frame(conn: socket.socket) -> bytes:
  """Read one complete RESP2 bulk array frame (CACHE.REPL HELLO) from conn."""
  conn.settimeout(5.0)
  raw = bytearray()
  buf = bytearray()

  def fill() -> None:
    chunk = conn.recv(65536)
    if not chunk:
      raise EOFError("unexpected EOF while reading HELLO")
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


def _relay_tcp(src: socket.socket, dst: socket.socket) -> None:
  try:
    while True:
      data = src.recv(65536)
      if not data:
        break
      dst.sendall(data)
  except OSError:
    pass
  finally:
    try:
      dst.shutdown(socket.SHUT_WR)
    except OSError:
      pass


def test_fault_injecting_wire_proxy_and_recovery(
    server_bin: pathlib.Path, log_dir: pathlib.Path
) -> None:
  """Scenario C: Inject TCP/wire faults on CACHE.REPL v2, then recover via real master."""
  real_master_port = pick_port()
  replica_port = pick_port()
  master_log = log_dir / "fault_real_master.log"
  replica_log = log_dir / "fault_replica.log"

  master_proc = None
  master_fh = None
  replica_proc = None
  replica_fh = None

  stop_proxy = threading.Event()
  stages_seen: list[str] = []
  stage_lock = threading.Lock()
  faults_done = threading.Event()
  proxy_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
  proxy_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
  proxy_sock.bind(("127.0.0.1", 0))
  proxy_port = int(proxy_sock.getsockname()[1])
  proxy_sock.listen(16)
  proxy_sock.settimeout(0.2)

  def proxy_loop() -> None:
    attempt = 0
    while not stop_proxy.is_set():
      try:
        client, _ = proxy_sock.accept()
      except socket.timeout:
        continue
      except OSError:
        break
      try:
        hello = _read_hello_frame(client)
        if not hello:
          client.close()
          continue
        if attempt == 0:
          # Fault 1: Immediate EOF before BEGIN.
          with stage_lock:
            stages_seen.append("eof_before_begin")
          client.close()
        elif attempt == 1:
          # Fault 2: Valid BEGIN followed by truncated LOG frame and abrupt disconnect.
          with stage_lock:
            stages_seen.append("truncated_log")
          client.sendall(
              pack_cmd("CACHE.REPL", "BEGIN", "fault-sess-1", "1")
              + b"*9\r\n$10\r\nCACHE.REPL\r\n$3\r\nLOG\r\n$12\r\nfault-se"
          )
          client.close()
        elif attempt == 2:
          # Fault 3: Malformed RESP wire garbage.
          with stage_lock:
            stages_seen.append("malformed_resp")
          client.sendall(b"*2\r\n+BADFRAME\r\n$1\r\nx\r\n")
          client.close()
        elif attempt == 3:
          # Fault 4: Out-of-order DONE without leading BEGIN.
          with stage_lock:
            stages_seen.append("done_without_begin")
          client.sendall(pack_cmd("CACHE.REPL", "DONE", "fault-sess-1", "0"))
          client.close()
        elif attempt == 4:
          # Fault 5: Duplicate BEGIN within one poll stream.
          with stage_lock:
            stages_seen.append("duplicate_begin")
          client.sendall(
              pack_cmd("CACHE.REPL", "BEGIN", "fault-sess-1", "1")
              + pack_cmd("CACHE.REPL", "BEGIN", "fault-sess-1", "0")
          )
          client.close()
          faults_done.set()
        else:
          # Recovery: Forward transparently to the real master.
          with stage_lock:
            stages_seen.append("proxy_pass")
          upstream = socket.create_connection(("127.0.0.1", real_master_port), timeout=5.0)
          try:
            upstream.settimeout(5.0)
            client.settimeout(5.0)
            upstream.sendall(hello)
            t1 = threading.Thread(target=_relay_tcp, args=(client, upstream), daemon=True)
            t2 = threading.Thread(target=_relay_tcp, args=(upstream, client), daemon=True)
            t1.start()
            t2.start()
            t1.join(timeout=10.0)
            t2.join(timeout=10.0)
          finally:
            upstream.close()
            client.close()
        attempt += 1
      except OSError:
        try:
          client.close()
        except OSError:
          pass

  proxy_thread = threading.Thread(target=proxy_loop, daemon=True)
  try:
    master_proc, master_fh = start_server(
        server_bin, real_master_port, [], master_log, workers=1, coroutines=16
    )
    with RespConn(real_master_port) as mc:
      assert mc.execute("SET", "fault:k1", "recovered-1") == ("+", "OK")
      assert mc.execute("HSET", "fault:h1", "f", "recovered-2") == (":", 1)

    proxy_thread.start()

    replica_proc, replica_fh = start_server(
        server_bin,
        replica_port,
        [
            "--replica",
            f"--master=127.0.0.1:{proxy_port}",
            "--replica-id=fault-replica",
            "--replica-reads",
        ],
        replica_log,
        workers=1,
        coroutines=16,
    )

    # While faults are being injected, the replica must stay alive and keep slots offline (TRYAGAIN).
    with RespConn(replica_port, timeout=3.0) as rc:
      reply = rc.execute("GET", "fault:k1")
      assert reply[0] == "-" and reply[1].startswith("TRYAGAIN"), (
          f"expected TRYAGAIN while master link faults, got {reply!r}"
      )

    assert faults_done.wait(timeout=25.0), f"not all fault stages observed: {stages_seen}"
    assert replica_proc.poll() is None, "replica crashed during wire fault injection"

    # Once faults clear and proxy passes through to the real master, replica must converge.
    def recovered() -> bool:
      with RespConn(replica_port, timeout=3.0) as rc:
        return (
            rc.execute("GET", "fault:k1") == ("$", b"recovered-1")
            and rc.execute("HGET", "fault:h1", "f") == ("$", b"recovered-2")
        )

    wait_until(recovered, timeout_s=25.0, desc="replica recovery after wire faults")

    with stage_lock:
      expected_prefix = [
          "eof_before_begin",
          "truncated_log",
          "malformed_resp",
          "done_without_begin",
          "duplicate_begin",
          "proxy_pass",
      ]
      assert stages_seen[: len(expected_prefix)] == expected_prefix, (
          f"unexpected fault sequence: {stages_seen}"
      )
  finally:
    stop_proxy.set()
    proxy_sock.close()
    proxy_thread.join(timeout=5.0)
    stop_server(replica_proc, replica_fh)
    stop_server(master_proc, master_fh)


def main() -> int:
  server_bin = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else pathlib.Path("build/cache_server")
  if not server_bin.is_file():
    print(f"missing server binary: {server_bin}", file=sys.stderr)
    return 2

  with tempfile.TemporaryDirectory(prefix="cache-server-repl-fault-") as tmp:
    log_dir = pathlib.Path(tmp)
    test_zero_binlog_snapshot_and_master_restart(server_bin, log_dir)
    test_fault_injecting_wire_proxy_and_recovery(server_bin, log_dir)
    check_sanitizer_logs(log_dir)

  print("replication_fault_test PASSED")
  return 0


if __name__ == "__main__":
  raise SystemExit(main())
