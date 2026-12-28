#!/usr/bin/env python3
"""Exercise the Node receiver with multiple queued SCM_RIGHTS TCP descriptors."""

from __future__ import annotations

import array
import json
import os
from pathlib import Path
import signal
import socket
import struct
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
MAGIC = 0x4D435046


def wait_for_socket(path: Path, process: subprocess.Popen[str]) -> None:
    deadline = time.monotonic() + 8
    while time.monotonic() < deadline:
        if path.exists():
            return
        if process.poll() is not None:
            _, stderr = process.communicate(timeout=1)
            raise RuntimeError(f"Node receiver exited early: {stderr}")
        time.sleep(0.025)
    raise RuntimeError("Node receiver did not create its Unix socket")


def make_request(body: bytes, chunked: bool) -> tuple[bytes, bytes]:
    common = (
        b"POST /mcp HTTP/1.1\r\nHost: localhost\r\n"
        b"Content-Type: application/json\r\n"
        b"Accept: application/json, text/event-stream\r\n"
        b"MCP-Protocol-Version: 2026-07-28\r\n"
        b"Mcp-Method: tools/call\r\nMcp-Name: echo\r\n"
        b"Mcp-Param-Region: eu-west\r\n"
    )
    if chunked:
        wire_body = f"{len(body):X}\r\n".encode() + body + b"\r\n0\r\n\r\n"
        headers = common + b"Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
    else:
        wire_body = body
        headers = common + b"Content-Length: " + str(len(body)).encode() + b"\r\nConnection: close\r\n\r\n"
    return headers, wire_body


def prepare_connection(mode: int, sequence: int):
    body = json.dumps({
        "jsonrpc": "2.0",
        "id": mode * 10 + sequence,
        "method": "tools/call",
        "params": {
            "name": "echo",
            "arguments": {"text": f"handoff-{mode}-{sequence}", "region": "eu-west"},
            "_meta": {
                "io.modelcontextprotocol/protocolVersion": "2026-07-28",
                "io.modelcontextprotocol/clientCapabilities": {},
            },
        },
    }, separators=(",", ":")).encode()
    headers, wire_body = make_request(body, chunked=(mode == 2))

    listener = socket.socket()
    listener.bind(("127.0.0.1", 0))
    listener.listen(1)
    client = socket.socket()
    client.settimeout(5)
    client.connect(listener.getsockname())
    accepted, _ = listener.accept()
    accepted.settimeout(5)

    client.sendall(headers)
    received = bytearray()
    while len(received) < len(headers):
        received.extend(accepted.recv(len(headers) - len(received)))
    split = min(17, len(wire_body))
    client.sendall(wire_body[:split])
    leftover = bytearray()
    while len(leftover) < split:
        leftover.extend(accepted.recv(split - len(leftover)))
    return client, accepted, listener, headers, wire_body, bytes(leftover), split


def run_mode(mode: int, uds_path: Path) -> None:
    control = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    control.connect(str(uds_path))
    connections = [prepare_connection(mode, sequence) for sequence in (1, 2)]

    # Queue two descriptor-bearing records on one persistent Unix channel.
    for client, accepted, listener, headers, wire_body, leftover, split in connections:
        frame = struct.pack(">IHHIII", MAGIC, 1, mode, len(headers), len(leftover), 1)
        sent = control.sendmsg(
            [frame + headers + leftover],
            [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array("i", [accepted.fileno()]))],
        )
        assert sent == len(frame) + len(headers) + len(leftover)
    for client, accepted, listener, headers, wire_body, leftover, split in connections:
        client.sendall(wire_body[split:])

    for sequence, (client, accepted, listener, headers, wire_body, leftover, split) in enumerate(connections, start=1):
        response = bytearray()
        while True:
            part = client.recv(65536)
            if not part:
                break
            response.extend(part)
        text = bytes(response).decode("latin1")
        assert "200 OK" in text, f"mode {mode}/{sequence} returned unexpected response: {text}"
        assert f"handoff-{mode}-{sequence} (region=eu-west, enabled=false)" in text, text
        accepted.close()
        listener.close()
        client.close()

    control.close()
    print(f"variant {'A' if mode == 1 else 'B'}: PASS (two TCP descriptors on one Unix channel)")


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="mcp-fd-smoke-") as temp:
        uds_path = Path(temp) / "receiver.sock"
        env = os.environ.copy()
        env["MCP_FD_SOCKET"] = str(uds_path)
        process = subprocess.Popen(
            ["node", "src/main.js"], cwd=ROOT, env=env,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True
        )
        try:
            wait_for_socket(uds_path, process)
            run_mode(1, uds_path)
            run_mode(2, uds_path)
        finally:
            if process.poll() is None:
                process.send_signal(signal.SIGTERM)
                try:
                    process.wait(timeout=4)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(timeout=2)
            stdout, stderr = process.communicate(timeout=1)
            if process.returncode not in (0, -signal.SIGTERM):
                raise RuntimeError(f"Node receiver failed. stdout={stdout}\nstderr={stderr}")
            if stderr.strip():
                print(stderr.strip())
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
