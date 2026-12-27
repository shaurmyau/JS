# Linux MCP descriptor handoff + zero-copy IPC

Two independent Linux projects implemented primarily in JavaScript, with small native C components only where Linux syscalls are required. The projects are deliberately separated: each has its own package, build, tests and README, and neither depends on the other.

| Project | Directory | What it demonstrates |
|---|---|---|
| Nginx → Node.js MCP gateway | [`nginx-node/`](nginx-node/README.md) | Nginx parses request headers, routes by mirrored MCP headers and transfers the client TCP descriptor via Unix `SCM_RIGHTS`. Node supports A (restore headers into the HTTP parser) and B (headers as envelope payload; read body from the received fd). |
| Zero-copy multi-reader IPC | [`zero-copy-ipc/`](zero-copy-ipc/README.md) | Independent writer and three independent readers use `memfd` + `mmap`, per-reader `eventfd`, `epoll` and `timerfd`. Readers copy records into private buffers before processing. |

## Quick start

```bash
# Project 1: see nginx-node/README.md for matching Nginx module build requirements.
cd nginx-node
npm test
npm run build:addon
npm run test:handoff

# Project 2
cd ../zero-copy-ipc
npm run build
npm test
npm run demo
```

At repository root, `npm test` runs both Node test suites; `npm run test:handoff` runs the real descriptor-transfer smoke test. No third-party npm packages are required. Recommended baseline: Ubuntu 24.04+, Node.js 22.16+, GCC and make.

## Key design choices

- Keep the projects independent and minimize their runtime dependencies.
- In the Nginx gateway, only the HTTP header block and bytes already preread after it pass through the Unix control channel. The request body remains on the original TCP connection referenced by the transferred descriptor.
- Variant B is preferred because it separates HTTP headers from body parsing and avoids handing reconstructed bytes through Node's internal HTTP-parser path.
- In IPC, the payload is written once into a shared ring. Each reader makes one copy into its own private buffer. The writer never overwrites a slot still needed by a reader; a full ring drops the new record and increments a counter.
- A dedicated eventfd per reader avoids one reader consuming another reader's wake-up counter.

## MCP transport scope

The gateway implements the request-header mirror checks relevant to the MCP Streamable HTTP revision `2026-07-28`, including protocol-version and method/name mirrors, `params._meta` version matching, parameter headers driven by the demo tool's `x-mcp-header` schema, Base64 sentinel decoding, and Origin allowlisting. It is a compact reference endpoint, not a complete production MCP server: JSON responses and a small set of methods are implemented; SSE streaming is not.

See each project README for Ubuntu build/run instructions, protocol limitations, architecture details and test commands. In particular, the Nginx dynamic module must be built against the exact compatible Nginx source/configuration used by the target server.
