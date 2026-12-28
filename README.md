# Linux MCP descriptor handoff + direct shared-memory IPC

Two independent Ubuntu/Linux demonstrations implemented primarily in JavaScript, with small native C components only where Linux syscalls are required. Each directory has its own build, runtime and tests.

| Project | Directory | Demonstrates |
|---|---|---|
| Nginx → Node.js MCP handoff | `nginx-node/` | Nginx parses HTTP headers, routes by MCP mirror headers and passes the accepted TCP descriptor with Unix `SCM_RIGHTS`. Node supports A (replay into the HTTP parser) and B (headers as envelope payload; read body from the transferred socket). |
| Shared-memory multi-reader IPC | `zero-copy-ipc/` | Independent Writer + three independent Node.js Readers map the same `memfd` pages. A Node-API addon exposes borrowed external Buffers pointing directly into shared ring slots; there is no Pipe or intermediate payload copy in the Reader data path. |

## Build and run

```bash
# Project 1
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

At repository root, `npm test` runs both unit suites; `npm run test:handoff` tests real descriptor transfer; `npm run test:nginx` runs against a built Nginx binary; and `npm run test:ipc-stress` tests ring overflow and direct-reader reconnection. There are no third-party npm dependencies. Recommended baseline: Ubuntu 24.04+, Node.js 22.16+, GCC and make.

## Project 1: descriptor handoff

The module forwards only the raw HTTP header block and bytes already prefetched into Nginx's header buffer. The original TCP socket is passed separately via `SCM_RIGHTS`; the rest of the request body stays on that socket.

- **A — reconstruction:** Node pushes `headers + leftover` back into the socket stream and lets its HTTP parser consume the complete request.
- **B — explicit header payload (preferred):** Node parses the header block separately and reads the body from `leftover + TCP socket`, then responds on the same connection.
- One persistent `SOCK_SEQPACKET` control connection is used per Nginx worker. Message boundaries are preserved; the Node addon sizes each packet with `MSG_PEEK | MSG_TRUNC` and receives descriptors with `recvmsg`.
- The MCP endpoint is intentionally small: `server/discover`, `tools/list`, `tools/call` (one `echo` tool), `resources/list`, and `resources/read`. It validates the 2026-07-28 version/method/name mirrors, `_meta`, `x-mcp-header` values and Origin allowlist.
- The demo returns JSON only. SSE responses, subscriptions, authentication, TLS termination and HTTP/2 are out of scope. The transferred descriptor represents a plain HTTP/1.x TCP connection, not a decrypted TLS stream or an individual HTTP/2 stream. Variant A depends on a private Node socket field; B is preferred.

## Project 2: direct shared-memory IPC

The Writer publishes each payload once into a bounded `memfd` ring. Independent Node.js Reader processes receive the `memfd` and their own `eventfd` through `SCM_RIGHTS`, map the same pages, validate JSON directly from the mapped slot and expose it to JavaScript as a borrowed external Buffer. There is no Reader-to-JavaScript Pipe, stdout frame, or intermediate C payload buffer.

- The Writer owns publication; Readers own independent cursors.
- Every Reader maps the same physical pages into its own virtual address space; each Buffer points directly to that Reader's mapping of a ring slot.
- `eventfd` and `epoll` notify Readers; `timerfd` provides periodic Writer statistics.
- A slot is not reused until a Reader explicitly releases its borrowed Buffer after the sink operation completes. If the ring is full, the Writer drops the new record and increments `dropped`; it never overwrites unread data or waits for a slow Reader.
- A Reader's control-socket hangup triggers cleanup. A new Reader starts at `write_sequence + 1` and does not replay old events.
- The demo's stdin pipe only feeds input lines into the Writer; it is not used to deliver ring records to the Readers.

This is an at-most-once, best-effort fan-out demo, not a durable message broker. It intentionally has bounded memory and a visible drop policy rather than an unbounded queue.

## CI

GitHub Actions runs on Ubuntu 24.04. It builds the N-API addons and IPC binary, compiles a pinned Nginx source tree with the dynamic module, tests both real Nginx → Node paths, tests direct `SCM_RIGHTS` handoff, checks that JavaScript Buffers view the shared mapping, exercises slow-reader overflow/reconnect, and runs the three-sink IPC demo.
