#!/usr/bin/env python3
"""Integration tests for cache_server TCP I/O, FdNotifier handoff, and RESP framing."""

from __future__ import annotations

import pathlib
import socket
import struct
import subprocess
import sys
import threading
import time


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
      return ("+", body.decode("utf-8"))
    if prefix == b"-":
      return ("-", body.decode("utf-8"))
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


def wait_for_port(port: int, proc: subprocess.Popen[bytes]) -> None:
  deadline = time.monotonic() + 10.0
  while time.monotonic() < deadline:
    if proc.poll() is not None:
      err = proc.stderr.read().decode("utf-8", errors="replace") if proc.stderr else ""
      raise RuntimeError(f"cache_server exited early ({proc.returncode}): {err}")
    try:
      with socket.create_connection(("127.0.0.1", port), timeout=0.2):
        return
    except OSError:
      time.sleep(0.02)
  raise TimeoutError(f"cache_server did not start listening on 127.0.0.1:{port}")


def test_saturated_coroutine_pool_handoff(port: int) -> None:
  # Server runs with 1 worker and max 2 connection coroutines.
  # Open 6 concurrent connections: 2 active + 4 queued in pending_fds_.
  c1 = RespConn(port)
  c2 = RespConn(port)
  try:
    assert c1.execute("SET", "sat:1", "v1") == ("+", "OK")
    assert c2.execute("SET", "sat:2", "v2") == ("+", "OK")

    queued = [RespConn(port) for _ in range(4)]
    try:
      for i, c in enumerate(queued):
        c.sock.sendall(pack_cmd("GET", f"sat:{(i % 2) + 1}"))

      # Release the two active coroutine slots; queued connections must be
      # handed off immediately without waiting or losing wakeup.
      c1.close()
      c2.close()

      assert queued[0].read_reply() == ("$", b"v1")
      assert queued[1].read_reply() == ("$", b"v2")
      queued[0].close()
      queued[1].close()

      assert queued[2].read_reply() == ("$", b"v1")
      assert queued[3].read_reply() == ("$", b"v2")
    finally:
      for c in queued:
        c.close()
  finally:
    c1.close()
    c2.close()

  # Rapid sequential open/close stresses FdWatcher detach-before-close & fd reuse.
  for i in range(24):
    with RespConn(port) as c:
      assert c.execute("SET", f"reuse:{i}", f"val:{i}") == ("+", "OK")
      assert c.execute("GET", f"reuse:{i}") == ("$", f"val:{i}".encode("ascii"))


def test_split_packets_and_pipeline(port: int) -> None:
  with RespConn(port) as c:
    # Split a command across tiny chunks with pauses to exercise wait_before_read
    # and RespCodec partial-command retention + Compact().
    frame = pack_cmd("SET", "split:key", "hello-world") + pack_cmd("GET", "split:key")
    for i in range(0, len(frame), 3):
      c.sock.sendall(frame[i : i + 3])
      time.sleep(0.002)
    assert c.read_reply() == ("+", "OK")
    assert c.read_reply() == ("$", b"hello-world")

    # 64-command pipeline in one write.
    pipe = bytearray()
    for i in range(64):
      pipe.extend(pack_cmd("SET", f"pipe:{i}", f"v{i}"))
    c.sock.sendall(bytes(pipe))
    for _ in range(64):
      assert c.read_reply() == ("+", "OK")

    pipe_get = bytearray()
    for i in range(64):
      pipe_get.extend(pack_cmd("GET", f"pipe:{i}"))
    c.sock.sendall(bytes(pipe_get))
    for i in range(64):
      assert c.read_reply() == ("$", f"v{i}".encode("ascii"))


def test_half_close_with_buffered_request(port: int) -> None:
  with RespConn(port) as c:
    assert c.execute("SET", "hc:key", "alive") == ("+", "OK")

  with RespConn(port) as c:
    c.sock.sendall(pack_cmd("GET", "hc:key"))
    c.sock.shutdown(socket.SHUT_WR)
    assert c.read_reply() == ("$", b"alive")
    assert c.sock.recv(64) == b""


def test_large_payload_exceeding_read_buffer(port: int) -> None:
  payload = b"x" * (128 * 1024 + 37)
  with RespConn(port) as c:
    assert c.execute("SET", "big:key", payload) == ("+", "OK")
    assert c.execute("GET", "big:key") == ("$", payload)
    # Subsequent small command after large response buffer reset.
    assert c.execute("GET", "hc:key") == ("$", b"alive")


def test_protocol_error_returns_error_and_reclaims_slot(port: int) -> None:
  for _ in range(4):
    with RespConn(port) as c:
      c.sock.sendall(b"*2\r\n+NOTBULK\r\n$1\r\na\r\n")
      kind, msg = c.read_reply()
      assert kind == "-", f"expected error reply, got {(kind, msg)!r}"
      assert c.sock.recv(64) == b""
  with RespConn(port) as c:
    assert c.execute("GET", "hc:key") == ("$", b"alive")


def test_cli_rejects_invalid_positional_args(server_bin: pathlib.Path) -> None:
  invalid_invocations = [
      ["-1"],
      ["70000"],
      ["notaport"],
      ["6399", "0"],
      ["6399", "-2"],
      ["6399", "1", "0"],
      ["6399", "1", "-8"],
      ["6399", "1", "999999999999999"],
      ["6399", "1", "16", "--unknown-flag"],
      ["6399", "1", "16", "--master=bad"],
      ["6399", "1", "16", "--master=not-an-ip:6399"],
      ["6399", "1", "16", "--binlog-budget=-1"],
      ["6399", "1", "16", "--busy-poll-us=-1"],
      ["6399", "1", "16", "--busy-poll-us=10001"],
  ]
  for args in invalid_invocations:
    res = subprocess.run(
        [str(server_bin), *args],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
        timeout=5,
        check=False,
    )
    assert res.returncode == 2, f"expected rc=2 for args {args!r}, got {res.returncode}"
    assert res.stderr, f"expected diagnostic on stderr for args {args!r}"


def test_slow_client_backpressure_does_not_block_healthy_clients(port: int) -> None:
  # Server runs 1 worker with 2 coroutines. Saturate the TCP send/recv buffers on
  # one connection by pipelining large GET responses without reading, and confirm
  # a second client on the same worker continues completing requests promptly.
  big_payload = b"z" * (128 * 1024)
  with RespConn(port) as setup:
    assert setup.execute("SET", "bp:big", big_payload) == ("+", "OK")

  slow = socket.create_connection(("127.0.0.1", port), timeout=5.0)
  try:
    slow.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 8192)
    slow.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 16384)
    slow.settimeout(0.5)
    req_burst = pack_cmd("GET", "bp:big") * 48
    sent = 0
    while sent < len(req_burst):
      try:
        n = slow.send(req_burst[sent:])
        if n <= 0:
          break
        sent += n
      except (BlockingIOError, socket.timeout):
        break

    # Give the worker a brief moment to start filling the slow client's socket buffer.
    time.sleep(0.05)

    with RespConn(port, timeout=3.0) as healthy:
      for i in range(20):
        key = f"bp:ok:{i}"
        val = f"val:{i}"
        assert healthy.execute("SET", key, val) == ("+", "OK")
        assert healthy.execute("GET", key) == ("$", val.encode("ascii"))
  finally:
    # Abruptly drop the stalled reader without draining its responses.
    slow.close()

  # Confirm the worker cleanly reclaimed the stalled connection's coroutine slot.
  with RespConn(port, timeout=3.0) as after:
    assert after.execute("GET", "bp:ok:19") == ("$", b"val:19")


def test_multi_worker_concurrency_and_disconnects(server_bin: pathlib.Path) -> None:
  port = pick_port()
  proc = subprocess.Popen(
      [str(server_bin), str(port), "4", "8", "--binlog-budget=0"],
      stdout=subprocess.DEVNULL,
      stderr=subprocess.PIPE,
  )
  try:
    wait_for_port(port, proc)

    healthy_threads = 12
    iters_per_thread = 30
    churn_threads = 4
    errors: list[str] = []
    err_lock = threading.Lock()
    start_barrier = threading.Barrier(healthy_threads + churn_threads)

    def record_error(msg: str) -> None:
      with err_lock:
        errors.append(msg)

    def run_healthy(tid: int) -> None:
      try:
        start_barrier.wait(timeout=10.0)
        with RespConn(port, timeout=10.0) as conn:
          for i in range(iters_per_thread):
            key = f"mw:{tid}:{i}"
            val = f"v:{tid}:{i}".encode("ascii")
            cnt_key = f"mw:cnt:{tid}"
            batch = (
                pack_cmd("SET", key, val)
                + pack_cmd("GET", key)
                + pack_cmd("INCRBY", cnt_key, "1")
                + pack_cmd("MGET", key, "mw:missing")
            )
            conn.sock.sendall(batch)
            r_set = conn.read_reply()
            r_get = conn.read_reply()
            r_incr = conn.read_reply()
            r_mget = conn.read_reply()
            if r_set != ("+", "OK"):
              raise AssertionError(f"tid={tid} i={i} bad SET reply: {r_set!r}")
            if r_get != ("$", val):
              raise AssertionError(f"tid={tid} i={i} bad GET reply: {r_get!r}")
            if r_incr != (":", i + 1):
              raise AssertionError(f"tid={tid} i={i} bad INCRBY reply: {r_incr!r}")
            if r_mget != ("*", [("$", val), ("$", None)]):
              raise AssertionError(f"tid={tid} i={i} bad MGET reply: {r_mget!r}")
      except Exception as exc:  # noqa: BLE001
        record_error(f"healthy-{tid}: {exc!r}")

    def run_churn(tid: int) -> None:
      try:
        start_barrier.wait(timeout=10.0)
        for i in range(24):
          s = socket.create_connection(("127.0.0.1", port), timeout=5.0)
          try:
            if i % 2 == 0:
              # Send truncated command and force RST via SO_LINGER(1, 0).
              s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
              s.sendall(b"*3\r\n$3\r\nSET\r\n$4\r\npart")
            else:
              # Send full command and close immediately without reading reply.
              s.sendall(pack_cmd("GET", f"mw:churn:{tid}:{i}"))
          except OSError:
            pass
          finally:
            s.close()
      except Exception as exc:  # noqa: BLE001
        record_error(f"churn-{tid}: {exc!r}")

    threads: list[threading.Thread] = []
    for tid in range(healthy_threads):
      threads.append(threading.Thread(target=run_healthy, args=(tid,)))
    for tid in range(churn_threads):
      threads.append(threading.Thread(target=run_churn, args=(tid,)))
    for t in threads:
      t.start()
    for t in threads:
      t.join(timeout=30.0)
      assert not t.is_alive(), "multi-worker client thread timed out"

    assert not errors, f"multi-worker concurrency errors: {errors[:5]}"

    with RespConn(port, timeout=5.0) as verify:
      for tid in range(healthy_threads):
        assert verify.execute("GET", f"mw:cnt:{tid}") == (
            "$",
            str(iters_per_thread).encode("ascii"),
        )
        last_i = iters_per_thread - 1
        assert verify.execute("GET", f"mw:{tid}:{last_i}") == (
            "$",
            f"v:{tid}:{last_i}".encode("ascii"),
        )
  finally:
    proc.terminate()
    try:
      proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
      proc.kill()
      proc.wait(timeout=5)
    if proc.stderr:
      proc.stderr.close()


def main() -> int:
  server_bin = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else pathlib.Path("build/cache_server")
  if not server_bin.is_file():
    print(f"missing server binary: {server_bin}", file=sys.stderr)
    return 2

  test_cli_rejects_invalid_positional_args(server_bin)

  port = pick_port()
  proc = subprocess.Popen(
      [str(server_bin), str(port), "1", "2", "--binlog-budget=0"],
      stdout=subprocess.DEVNULL,
      stderr=subprocess.PIPE,
  )
  try:
    wait_for_port(port, proc)
    test_saturated_coroutine_pool_handoff(port)
    test_split_packets_and_pipeline(port)
    test_half_close_with_buffered_request(port)
    test_large_payload_exceeding_read_buffer(port)
    test_protocol_error_returns_error_and_reclaims_slot(port)
    test_slow_client_backpressure_does_not_block_healthy_clients(port)
  finally:
    proc.terminate()
    try:
      proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
      proc.kill()
      proc.wait(timeout=5)
    if proc.stderr:
      proc.stderr.close()

  test_multi_worker_concurrency_and_disconnects(server_bin)
  print("server_io_test PASSED")
  return 0


if __name__ == "__main__":
  raise SystemExit(main())
