#!/usr/bin/env python3
"""Integration tests for cache_server TCP I/O, FdNotifier handoff, and RESP framing."""

from __future__ import annotations

import pathlib
import socket
import subprocess
import sys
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
    print("server_io_test PASSED")
    return 0
  finally:
    proc.terminate()
    try:
      proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
      proc.kill()
      proc.wait(timeout=5)
    if proc.stderr:
      proc.stderr.close()


if __name__ == "__main__":
  raise SystemExit(main())
