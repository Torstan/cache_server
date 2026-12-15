#!/usr/bin/env python3
"""Black-box RESP2 differential test: cache_server vs real Docker Redis.

Compares cache_server against an independent Redis server over standard RESP2
TCP without reading or linking any production source internals. Exits non-zero
on the first behavioral divergence outside documented Redis 6.2 boundaries.
"""

import argparse
import random
import socket
import subprocess
import sys
import time


def pick_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


def encode_resp(args) -> bytes:
    parts = [f"*{len(args)}\r\n".encode("ascii")]
    for arg in args:
        raw = arg.encode("utf-8") if isinstance(arg, str) else arg
        parts.append(f"${len(raw)}\r\n".encode("ascii") + raw + b"\r\n")
    return b"".join(parts)


class RespClient:
    def __init__(self, host: str, port: int):
        self.sock = socket.create_connection((host, port), timeout=5)
        self.buf = bytearray()

    def _read_line(self) -> bytes:
        while True:
            idx = self.buf.find(b"\r\n")
            if idx != -1:
                line = bytes(self.buf[:idx])
                del self.buf[: idx + 2]
                return line
            chunk = self.sock.recv(65536)
            if not chunk:
                raise EOFError("connection closed")
            self.buf.extend(chunk)

    def _read_exact(self, n: int) -> bytes:
        while len(self.buf) < n:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise EOFError("connection closed")
            self.buf.extend(chunk)
        data = bytes(self.buf[:n])
        del self.buf[:n]
        return data

    def read_resp(self):
        line = self._read_line()
        prefix, body = line[:1], line[1:]
        if prefix == b"+":
            return ("+", body.decode("utf-8", "replace"))
        if prefix == b"-":
            return ("-", body.decode("utf-8", "replace"))
        if prefix == b":":
            return (":", int(body))
        if prefix == b"$":
            n = int(body)
            if n == -1:
                return ("$", None)
            data = self._read_exact(n)
            if self._read_exact(2) != b"\r\n":
                raise ValueError("missing bulk CRLF")
            return ("$", data)
        if prefix == b"*":
            n = int(body)
            if n == -1:
                return ("*", None)
            return ("*", [self.read_resp() for _ in range(n)])
        raise ValueError(f"unexpected RESP prefix: {line!r}")

    def cmd(self, *args):
        self.sock.sendall(encode_resp(args))
        return self.read_resp()

    def close(self) -> None:
        self.sock.close()


def normalize_resp(resp, *, unordered: bool = False, pair_unordered: bool = False, zero_float: bool = False):
    kind, val = resp
    if kind == "-":
        return ("-", val.split()[0] if val else "-")
    if zero_float and kind == "$" and val == b"-0":
        return ("$", b"0")
    if kind == "*" and val is not None:
        if pair_unordered and len(val) % 2 == 0:
            pairs = sorted((val[i], val[i + 1]) for i in range(0, len(val), 2))
            return ("*pairs", pairs)
        if unordered:
            return ("*set", sorted(val))
    return resp


def wait_ready(port: int, timeout_s: float = 10.0) -> None:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        try:
            cli = RespClient("127.0.0.1", port)
            cli.cmd("EXISTS", "__ready_probe__")
            cli.close()
            return
        except Exception:
            time.sleep(0.1)
    raise RuntimeError(f"server on 127.0.0.1:{port} did not become ready in {timeout_s}s")


def full_scan(cli: RespClient, pattern: str):
    cursor = "0"
    found = set()
    for _ in range(5000):
        resp = cli.cmd("SCAN", cursor, "MATCH", pattern, "COUNT", "1000")
        if resp[0] == "-":
            return normalize_resp(resp)
        cursor = resp[1][0][1].decode("utf-8")
        for item in resp[1][1][1]:
            found.add(item[1])
        if cursor == "0":
            break
    return ("scan", sorted(found))


def run_diff(server_bin: str, redis_image: str, steps: int, seed: int) -> int:
    cs_port = pick_free_port()
    rd_port = pick_free_port()

    cs_proc = subprocess.Popen(
        [server_bin, str(cs_port), "1", "64"],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
    )
    container_id = subprocess.check_output(
        ["docker", "run", "-d", "--rm", "-p", f"127.0.0.1:{rd_port}:6379", redis_image],
        text=True,
    ).strip()

    try:
        wait_ready(cs_port)
        wait_ready(rd_port)

        c_cs = RespClient("127.0.0.1", cs_port)
        c_rd = RespClient("127.0.0.1", rd_port)

        checked = 0
        diffs = []

        def check(args, *, unordered=False, pair_unordered=False, zero_float=False, label=""):
            nonlocal checked
            checked += 1
            r1 = c_cs.cmd(*args)
            r2 = c_rd.cmd(*args)
            n1 = normalize_resp(r1, unordered=unordered, pair_unordered=pair_unordered, zero_float=zero_float)
            n2 = normalize_resp(r2, unordered=unordered, pair_unordered=pair_unordered, zero_float=zero_float)
            if n1 != n2:
                diffs.append((label, args, r1, r2))
                return False
            return True

        # 1. Targeted Redis 6.2 semantic & parser edge cases.
        edge_cases = [
            # Canonical integer parsing & int64 boundaries
            ("SET", "s1", "10"),
            ("INCR", "s1"),
            ("DECR", "s1"),
            ("INCRBY", "s1", "9223372036854775797"),
            ("INCR", "s1"),
            ("SET", "s2", "-9223372036854775808"),
            ("DECR", "s2"),
            ("DECRBY", "s2", "1"),
            ("DECRBY", "s2", "-1"),
            ("SET", "s_ws1", " 10"),
            ("INCR", "s_ws1"),
            ("SET", "s_ws2", "10 "),
            ("INCR", "s_ws2"),
            ("SET", "s_plus", "+10"),
            ("INCR", "s_plus"),
            ("SET", "s_neg0", "-0"),
            ("INCR", "s_neg0"),
            ("SET", "s_lead0", "007"),
            ("INCR", "s_lead0"),
            ("SET", "s_dbl0", "00"),
            ("INCR", "s_dbl0"),
            ("SET", "s_empty", ""),
            ("INCR", "s_empty"),
            ("APPEND", "s_app", ""),
            ("EXISTS", "s_app"),
            ("STRLEN", "s_app"),
            # SET options (Redis 6.2 subset)
            ("SET", "opt1", "v1"),
            ("SET", "opt1", "v3", "XX", "GET"),
            ("SET", "opt3", "v3", "XX", "GET"),
            ("SET", "opt4", "v", "EX", "0"),
            ("SET", "opt4", "v", "EX", "-5"),
            ("SET", "opt4", "v", "PX", "0"),
            ("SET", "opt4", "v", "EXAT", "1"),
            ("GET", "opt4"),
            ("EXISTS", "opt4"),
            ("SET", "opt6", "v", "EX", "100"),
            ("SET", "opt6", "v2", "KEEPTTL"),
            ("EXPIRE", "opt6", "-10"),
            ("EXISTS", "opt6"),
            ("SET", "opt7", "v"),
            ("EXPIRE", "opt7", "0"),
            ("EXISTS", "opt7"),
            # Hash integer & duplicate field boundaries
            ("HSET", "h1", "f1", "10"),
            ("HINCRBY", "h1", "f1", "9223372036854775797"),
            ("HINCRBY", "h1", "f1", "1"),
            ("HSET", "h1", "f2", "-0", "f3", "+5", "f4", " 5", "f5", "005", "f6", ""),
            ("HINCRBY", "h1", "f2", "1"),
            ("HINCRBY", "h1", "f3", "1"),
            ("HINCRBY", "h1", "f4", "1"),
            ("HINCRBY", "h1", "f5", "1"),
            ("HINCRBY", "h1", "f6", "1"),
            ("HSET", "hd", "f", "1", "f", "2"),
            ("HGET", "hd", "f"),
            ("HDEL", "hd", "f", "f"),
            ("EXISTS", "hd"),
            ("HMGET", "h_missing", "a", "b"),
            ("HMGET", "s1", "a", "b"),
            ("MGET", "s1", "h1", "missing"),
            # Set boundaries
            ("SADD", "set1", "a", "b", "c", "a"),
            ("SMISMEMBER", "set1", "a", "x", "b"),
            ("SMISMEMBER", "set_missing", "a", "x"),
            ("SMISMEMBER", "s1", "a"),
            ("SRANDMEMBER", "set1", "0"),
            ("SRANDMEMBER", "set1", "10"),
            ("SPOP", "set1", "0"),
            ("SPOP", "set1", "-1"),
            ("SPOP", "set_missing", "3"),
            ("SREM", "set1", "a", "b", "c", "a"),
            ("EXISTS", "set1"),
            # ZSet float boundaries (+/-inf, subnormal, underflow, NaN, flags, BYSCORE, BYLEX)
            ("ZADD", "z1", "-0.0", "neg0", "0", "pos0", "+inf", "pinf", "-inf", "ninf", "inf", "inf2"),
            ("ZADD", "z1", "nan", "nanm"),
            ("ZADD", "z1", "1e-320", "subnorm"),
            ("ZADD", "z1", "1e-400", "underflow"),
            ("ZADD", "z1", "1e309", "overflow"),
            ("ZADD", "z1", "1e308", "big"),
            ("ZSCORE", "z1", "neg0"),
            ("ZSCORE", "z1", "pinf"),
            ("ZSCORE", "z1", "ninf"),
            ("ZSCORE", "z1", "subnorm"),
            ("ZINCRBY", "z1", "1e308", "big"),
            ("ZINCRBY", "z1", "-inf", "pinf"),
            ("ZINCRBY", "z1", "inf", "pinf"),
            ("ZINCRBY", "z1", "nan", "pos0"),
            ("ZADD", "z1", "NX", "XX", "1", "m1"),
            ("ZADD", "z1", "GT", "LT", "1", "m1"),
            ("ZADD", "z1", "CH", "GT", "10", "pos0"),
            ("ZADD", "z1", "CH", "LT", "5", "pos0"),
            ("ZADD", "z1", "CH", "INCR", "GT", "1", "pos0"),
            ("ZRANGE", "z1", "0", "-1", "WITHSCORES"),
            ("ZRANGE", "z1", "0", "-1", "REV", "WITHSCORES"),
            ("ZRANGE", "z1", "-inf", "+inf", "BYSCORE", "WITHSCORES"),
            ("ZRANGE", "z1", "+inf", "-inf", "BYSCORE", "REV", "WITHSCORES"),
            ("ZRANGE", "z1", "(-inf", "(+inf", "BYSCORE", "WITHSCORES"),
            ("ZCOUNT", "z1", "-inf", "+inf"),
            ("ZCOUNT", "z1", "(-inf", "(+inf"),
            ("ZRANK", "z1", "pos0"),
            ("ZREVRANK", "z1", "pos0"),
            # Equal-score ZRANGE BYLEX & rank int64 bounds
            ("ZADD", "zl", "0", "a", "0", "b", "0", "c", "0", "d", "0", "e", "0", "f"),
            ("ZRANGE", "zl", "-", "+", "BYLEX"),
            ("ZRANGE", "zl", "+", "-", "BYLEX", "REV"),
            ("ZRANGE", "zl", "[b", "[e", "BYLEX", "LIMIT", "1", "2"),
            ("ZRANGE", "zl", "(e", "(b", "BYLEX", "REV", "LIMIT", "0", "3"),
            ("ZRANGE", "zl", "-9223372036854775808", "9223372036854775807"),
            # SCAN boundaries & glob escaping
            ("SET", "g[a]1", "1"),
            ("SET", "g*1", "1"),
            ("SET", "g?1", "1"),
            ("SET", "ga1", "1"),
            ("SET", "gb1", "1"),
            ("SCAN", "0", "COUNT", "0"),
            ("SCAN", "0", "TYPE", "string", "COUNT", "0"),
            ("SCAN", "0", "COUNT", "-1"),
            ("SCAN", "0", "COUNT", "abc"),
            ("SCAN", "abc"),
            # Binary safety (\0, \r, \n, high bytes)
            ("SET", b"bin\x00key\r\n", b"val\x00\xff\r\n"),
            ("GET", b"bin\x00key\r\n"),
            ("HSET", b"bh\x00", b"f\x00a", b"v\x001", b"f\x00b", b"v\x002"),
            ("HGET", b"bh\x00", b"f\x00a"),
            ("ZADD", b"bz\x00", "1.5", b"m\x001", "1.5", b"m\x002"),
            ("ZRANGE", b"bz\x00", "0", "-1", "WITHSCORES"),
        ]

        for args in edge_cases:
            unordered = args[0] == "SRANDMEMBER" and len(args) == 3 and args[2] == "10"
            check(args, unordered=unordered, label="edge")

        for pat in ("g[a-b]1", "g[^a]1", r"g\*1", r"g\?1", r"g\[a\]1", "g[a-z"):
            checked += 1
            s1, s2 = full_scan(c_cs, pat), full_scan(c_rd, pat)
            if s1 != s2:
                diffs.append(("scan", pat, s1, s2))

        # 2. Promoted (>128 entries) Hash / Set / ZSet collections.
        h_args = ["HSET", "big_h"]
        s_args = ["SADD", "big_s"]
        z_args = ["ZADD", "big_z"]
        zl_args = ["ZADD", "big_zl"]
        for i in range(150):
            f = f"m{i:03d}"
            h_args.extend([f, f"v{i}"])
            s_args.append(f)
            z_args.extend([str((i % 7) * 0.5 - 1.5), f])
            zl_args.extend(["0", f])
        check(h_args, label="big")
        check(s_args, label="big")
        check(z_args, label="big")
        check(zl_args, label="big")
        check(("HGETALL", "big_h"), pair_unordered=True, label="big")
        check(("SMEMBERS", "big_s"), unordered=True, label="big")
        check(("ZRANGE", "big_z", "0", "-1", "WITHSCORES"), label="big")
        check(("ZRANGE", "big_z", "-1.5", "1.0", "BYSCORE", "LIMIT", "5", "10", "WITHSCORES"), label="big")
        check(("ZRANGE", "big_z", "1.0", "-1.5", "BYSCORE", "REV", "LIMIT", "5", "10", "WITHSCORES"), label="big")
        check(("ZRANGE", "big_zl", "[m010", "(m050", "BYLEX", "LIMIT", "2", "8"), label="big")
        check(("ZRANGE", "big_zl", "(m050", "[m010", "BYLEX", "REV", "LIMIT", "2", "8"), label="big")

        # 3. Stateful random differential stream.
        rng = random.Random(seed)
        rkeys = [f"rk:{i}" for i in range(8)]
        fields = [f"f{i}" for i in range(12)]
        vals = ["", "0", "-0", "00", "1", "-1", "42", "9223372036854775807", "-9223372036854775808", "abc"]
        scores = ["-inf", "+inf", "-100", "-0.0", "0", "0.25", "1e-320", "100", "1e308", "nan"]
        for step in range(steps):
            k = rng.choice(rkeys)
            f = rng.choice(fields)
            v = rng.choice(vals)
            sc = rng.choice(scores)
            op = rng.randint(0, 24)
            if op == 0:
                args = ("SET", k, v)
            elif op == 1:
                args = ("SET", k, v, rng.choice(["NX", "XX"]))
            elif op == 2:
                args = ("SET", k, v, "XX", "GET")
            elif op == 3:
                args = ("GET", k)
            elif op == 4:
                args = ("GETSET", k, v)
            elif op == 5:
                args = ("SETNX", k, v)
            elif op == 6:
                args = ("APPEND", k, v)
            elif op == 7:
                args = ("STRLEN", k)
            elif op == 8:
                args = ("INCRBY", k, rng.choice(["-5", "0", "1", "9223372036854775807"]))
            elif op == 9:
                args = ("DECRBY", k, rng.choice(["-5", "0", "1", "9223372036854775807"]))
            elif op == 10:
                args = ("DEL", k)
            elif op == 11:
                args = ("HSET", k, f, v, rng.choice(fields), rng.choice(vals))
            elif op == 12:
                args = ("HDEL", k, f, rng.choice(fields))
            elif op == 13:
                args = ("HINCRBY", k, f, rng.choice(["-3", "0", "1", "9223372036854775807"]))
            elif op == 14:
                args = ("HGETALL", k)
            elif op == 15:
                args = ("HMGET", k, f, rng.choice(fields))
            elif op == 16:
                args = ("SADD", k, f, v)
            elif op == 17:
                args = ("SREM", k, f)
            elif op == 18:
                args = ("SMEMBERS", k)
            elif op == 19:
                args = ("SMISMEMBER", k, f, v)
            elif op == 20:
                args = ("ZADD", k, rng.choice(["NX", "XX", "GT", "LT", "CH"]), sc, f)
            elif op == 21:
                args = ("ZADD", k, sc, f, rng.choice(scores), rng.choice(fields))
            elif op == 22:
                args = ("ZINCRBY", k, sc, f)
            elif op == 23:
                args = ("ZREM", k, f)
            else:
                args = ("ZRANGE", k, str(rng.randint(-4, 4)), str(rng.randint(-4, 4)), "WITHSCORES")

            ok = check(
                args,
                unordered=(args[0] == "SMEMBERS"),
                pair_unordered=(args[0] == "HGETALL"),
                zero_float=(args[0] == "ZINCRBY"),
                label=f"rand#{step}",
            )
            if not ok and len(diffs) >= 20:
                break

        c_cs.close()
        c_rd.close()

        if diffs:
            print(f"[FAIL] diff_redis: {len(diffs)} divergence(s) out of {checked} commands", file=sys.stderr)
            for item in diffs:
                print(f"  DIFF: {item}", file=sys.stderr)
            return 1

        print(f"[PASS] diff_redis: {checked} commands matched {redis_image} identically (seed={seed})")
        return 0
    finally:
        cs_proc.terminate()
        try:
            cs_proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            cs_proc.kill()
        subprocess.run(["docker", "stop", container_id], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def main() -> int:
    parser = argparse.ArgumentParser(description="Black-box RESP2 differential check against Docker Redis")
    parser.add_argument("--server", default="./build/cache_server", help="Path to cache_server binary")
    parser.add_argument("--redis-image", default="redis:7.0-alpine", help="Docker Redis image")
    parser.add_argument("--steps", type=int, default=3000, help="Number of random stateful commands")
    parser.add_argument("--seed", type=int, default=2026, help="PRNG seed")
    args = parser.parse_args()
    return run_diff(args.server, args.redis_image, args.steps, args.seed)


if __name__ == "__main__":
    raise SystemExit(main())
