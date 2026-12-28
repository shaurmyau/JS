# Linux MCP descriptor handoff + zero-copy IPC

Two independent Ubuntu/Linux demonstrations implemented primarily in JavaScript, with small native C components only where Linux syscalls are required. Each directory has its own build, runtime and tests.

| Project | Directory | Demonstrates |
|---|---|---|
| Nginx → Node.js MCP handoff | `nginx-node/` | Nginx parses HTTP headers, routes by MCP mirror headers and passes the accepted TCP descriptor with Unix `SCM_RIGHTS`. Node supports A (replay into the HTTP parser) and B (headers as envelope payload; read body from the transferred socket). |
| Shared-memory multi-reader IPC | `zero-copy-ipc/` | Independent writer + three independent readers use `memfd`/`mmap`, per-reader `eventfd`, `epoll` and `timerfd`. Readers parse JSON from mapped slots and forward payload views using `writev()`, without a private C payload copy. |

## Build and run

```bash
# Project 1 (build Nginx against the exact source/configure options used by your server)
cd nginx-node
npm test
npm run build:addon
npm run build:nginx
npm run test:handoff
# Full Nginx → Node test: set NGINX_BIN to the matching Nginx executable
NGINX_BIN=/path/to/nginx npm run test:nginx

# Project 2
cd ../zero-copy-ipc
npm run build
npm test
npm run demo
npm run test:stress
```

At repository root, `npm test` runs both unit suites; `npm run test:handoff` tests real descriptor transfer; `npm run test:nginx` runs against a built Nginx binary; and `npm run test:ipc-stress` tests ring overflow and reader reconnection. There are no third-party npm dependencies. Recommended baseline: Ubuntu 24.04+, Node.js 22.16+, GCC and make.

## Project 1: descriptor handoff

The module forwards only the raw HTTP header block and bytes already prefetched into Nginx's header buffer. The original TCP socket is passed separately via `SCM_RIGHTS`; the rest of the request body stays on that socket.

- **A — reconstruction:** Node pushes `headers + leftover` back into the socket stream and lets its HTTP parser consume the complete request.
- **B — explicit header payload (preferred):** Node parses the header block separately and reads the body from `leftover + TCP socket`, then responds on the same connection.
- One persistent `SOCK_SEQPACKET` control connection is used per Nginx worker. Message boundaries are preserved; the Node addon sizes each packet with `MSG_PEEK | MSG_TRUNC` and receives the descriptor with `recvmsg`.
- The MCP endpoint is intentionally small: `server/discover`, `tools/list`, `tools/call` (one `echo` tool), `resources/list`, and `resources/read`. It validates the 2026-07-28 version/method/name mirrors, `_meta`, `x-mcp-header` values and Origin allowlist.
- The demo returns JSON only. SSE responses, subscriptions, authentication, TLS termination and HTTP/2 are out of scope. The transferred descriptor represents a plain HTTP/1.x TCP connection, not a decrypted TLS stream or an individual HTTP/2 stream. Variant A depends on a private Node socket field; B is preferred.

## Project 2: shared-memory IPC

The writer publishes each payload once into a bounded `memfd` ring. Independent readers map the same pages, validate JSON directly from the mapped record, and forward the original payload view with `writev()` without creating a private C payload buffer. The output pipe/Node stream remains a copying boundary, so the complete pipeline is not claimed to be end-to-end zero-copy.

- The writer owns publication; readers own independent cursors.
- Every reader receives the shared `memfd` and its own `eventfd` via `SCM_RIGHTS`.
- `epoll` waits for sockets/events; `timerfd` provides periodic statistics and a recovery tick.
- A slot is not reused until all active readers have finished parsing and forwarding it. If the ring is full, the writer drops the new record and increments `dropped`; it never overwrites unread data or waits for a slow reader.
- A reader's control-socket hangup triggers a final drain and exit. A new reader starts at `write_sequence + 1` and does not replay old events.

This is an at-most-once, best-effort fan-out demo, not a durable message broker. It intentionally has bounded memory and a visible drop policy rather than an unbounded queue.

## CI

GitHub Actions runs on Ubuntu 24.04. It builds the N-API addon and IPC binaries, compiles a pinned Nginx source tree with the dynamic module, tests both real Nginx → Node paths, tests direct `SCM_RIGHTS` handoff, exercises slow-reader overflow/reconnect, and runs the three-sink IPC demo.