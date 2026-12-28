#!/usr/bin/env python3
"""Prove bounded overflow, dead-reader reclamation and clean resubscription."""

from __future__ import annotations

import json
import os
from pathlib import Path
import re
import select
import signal
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
WRITER = ROOT / "native" / "build" / "ipc-writer"
READER = ROOT / "native" / "build" / "ipc-reader"
BUFFERS: dict[int, bytearray] = {}


def wait_for_bytes(stream, needle: bytes, timeout: float, proc=None) -> bytes:
    fd = stream.fileno()
    os.set_blocking(fd, False)
    buf = BUFFERS.setdefault(fd, bytearray())
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if needle in buf:
            return bytes(buf)
        if proc is not None and proc.poll() is not None:
            raise RuntimeError(f"process exited before {needle!r}: {bytes(buf)!r}")
        ready, _, _ = select.select([fd], [], [], min(0.1, deadline - time.monotonic()))
        if ready:
            try:
                chunk = os.read(fd, 65536)
            except BlockingIOError:
                continue
            if not chunk:
                break
            buf.extend(chunk)
    raise TimeoutError(f"did not receive {needle!r}; got {bytes(buf)[-2000:]!r}")


def wait_for_drop(stream, timeout: float, proc) -> tuple[int, bytes]:
    fd = stream.fileno()
    os.set_blocking(fd, False)
    buf = BUFFERS.setdefault(fd, bytearray())
    pattern = re.compile(rb"dropped=([1-9][0-9]*)")
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        match = pattern.search(buf)
        if match:
            return int(match.group(1)), bytes(buf)
        if proc.poll() is not None:
            raise RuntimeError(f"writer exited before recording overflow: {bytes(buf)[-2000:]!r}")
        ready, _, _ = select.select([fd], [], [], min(0.1, deadline - time.monotonic()))
        if ready:
            chunk = os.read(fd, 65536)
            if not chunk:
                break
            buf.extend(chunk)
    raise TimeoutError(f"writer did not record ring overflow: {bytes(buf)[-2000:]!r}")


def read_exact(stream, size: int, timeout: float) -> bytes:
    fd = stream.fileno()
    os.set_blocking(fd, False)
    result = bytearray()
    deadline = time.monotonic() + timeout
    while len(result) < size and time.monotonic() < deadline:
        ready, _, _ = select.select([fd], [], [], min(0.1, deadline - time.monotonic()))
        if not ready:
            continue
        chunk = os.read(fd, size - len(result))
        if not chunk:
            raise RuntimeError("reader closed its output before the marker arrived")
        result.extend(chunk)
    if len(result) != size:
        raise TimeoutError(f"wanted {size} bytes, got {len(result)}")
    return bytes(result)


def stop(proc: subprocess.Popen, sig=signal.SIGTERM) -> None:
    if proc.poll() is None:
        proc.send_signal(sig)
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=2)


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="ipc-stress-") as temp:
        socket_path = Path(temp) / "writer.sock"
        writer = subprocess.Popen(
            [str(WRITER), "--socket", str(socket_path)],
            stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE
        )
        slow = None
        fast = None
        try:
            wait_for_bytes(writer.stderr, b"READY", 5, writer)
            deadline = time.monotonic() + 5
            while not socket_path.exists() and time.monotonic() < deadline:
                time.sleep(0.01)
            if not socket_path.exists():
                raise RuntimeError("writer socket was not created")

            # Intentionally do not read this pipe: the slow reader blocks in write(2).
            slow = subprocess.Popen(
                [str(READER), "--socket", str(socket_path), "--role", "slow"],
                stdout=subprocess.PIPE, stderr=subprocess.PIPE
            )
            wait_for_bytes(slow.stderr, b"READY", 5, slow)

            assert writer.stdin is not None
            filler = "x" * 1500
            for index in range(2048):
                writer.stdin.write((json.dumps({"index": index, "payload": filler}, separators=(",", ":")) + "\n").encode())
                if index % 64 == 63:
                    writer.stdin.flush()
            writer.stdin.flush()

            dropped, _ = wait_for_drop(writer.stderr, 6, writer)
            print(f"bounded ring overflow: PASS (dropped={dropped})")

            stop(slow, signal.SIGKILL)
            wait_for_bytes(writer.stderr, b"reader removed:", 5, writer)
            print("dead reader reclaimed: PASS")

            # A reconnected reader starts after the current write sequence (no replay).
            fast = subprocess.Popen(
                [str(READER), "--socket", str(socket_path), "--role", "reconnect"],
                stdout=subprocess.PIPE, stderr=subprocess.PIPE
            )
            wait_for_bytes(fast.stderr, b"READY", 5, fast)
            # Malformed JSON is rejected in-place; the following valid
            # record must still be delivered to the same reader.
            marker = json.dumps({"kind": "reconnected", "ok": True}, separators=(",", ":")).encode()
            writer.stdin.write(b'{"broken":}\n')
            writer.stdin.write(marker + b"\n")
            writer.stdin.flush()

            length = int.from_bytes(read_exact(fast.stdout, 4, 5), "big")
            payload = json.loads(read_exact(fast.stdout, length, 5))
            assert payload == {"kind": "reconnected", "ok": True}, payload
            wait_for_bytes(fast.stderr, b"invalid JSON skipped", 5, fast)
            print("direct mmap JSON parse / invalid-record skip: PASS")
            print("reader resubscription without replay: PASS")

            writer.stdin.close()
            writer.wait(timeout=5)
            fast.wait(timeout=5)
            print("writer shutdown / reader final drain: PASS")
        finally:
            if writer.stdin and not writer.stdin.closed:
                writer.stdin.close()
            if slow is not None:
                stop(slow, signal.SIGKILL)
            if fast is not None:
                stop(fast)
            stop(writer)


if __name__ == "__main__":
    raise SystemExit(main())
