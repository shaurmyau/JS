# Zero-copy multi-reader IPC

A Linux-only, independent-process publish/subscribe demo built around a `memfd`-backed shared-memory ring. The writer copies each payload once into shared memory. Three separate reader processes consume the same record; each reader copies it into its own private buffer before advancing its cursor, then its Node.js sink writes to a log, SQLite or a UDP collector.

```text
                  writer
      memfd: metadata + ring + reader cursors
                 /   |   \
           SCM_RIGHTS  SCM_RIGHTS  SCM_RIGHTS
             /          |           \
        reader-log  reader-db   reader-net
        private     private     private
        buffer      buffer      buffer
          |            |           |
        log.txt     SQLite       UDP collector
```

## Requirements (Ubuntu)

- Linux kernel with `memfd_create`, `eventfd`, `timerfd`, `epoll` and Unix `SCM_RIGHTS`.
- GCC or Clang with C11 atomics and `make`.
- Node.js 22.5+ (Node 22.16+ recommended; the SQLite sink uses the built-in `node:sqlite`).

```bash
sudo apt update
sudo apt install -y build-essential make
```

There are no third-party npm dependencies.

## Build and run

```bash
cd zero-copy-ipc
npm run build
npm test
npm run demo
```

The demo starts one writer process and three independent reader processes, submits 20 small JSON-line events and waits for each sink to flush. Output is written under `data/`:

- `data/log.txt` — append-only log reader.
- `data/events.sqlite` — SQLite reader using WAL and `synchronous=NORMAL`.
- `data/net-events.ndjson` — output of the local UDP collector.

The demo uses loopback UDP by default. Change `IPC_UDP_HOST`, `IPC_UDP_PORT`, `IPC_LOG`, `IPC_DB` or the demo variables to redirect outputs.

## Shared-memory layout and synchronization

The compact native implementation uses a fixed-size layout (`native/ipc_shared.h`):

- one `memfd` containing the header, reader table and ring slots;
- a bounded ring with 256 slots and payloads up to 2048 bytes;
- up to 16 reader slots, each with its own monotonically increasing cursor and `eventfd`;
- 64-bit lock-free atomics for the write sequence, reader cursors and drop counter;
- one eventfd per reader, passed alongside the shared memfd using `SCM_RIGHTS`;
- one `epoll` loop per native process, with `timerfd` used for periodic statistics/recovery instead of a polling sleep.

The writer owns publication. It writes the payload and metadata into a slot before release-publishing the sequence number. Readers acquire-load the sequence, copy the payload to a private buffer, and only then release-store their cursor. No reader operates directly on another process's private memory.

### Slow readers and bounded memory

A slot is not overwritten while any active reader has not advanced past it. When the ring is full, the writer drops the incoming record and increments a counter instead of blocking or overwriting data that a reader may still be copying. This gives bounded memory and predictable writer latency. It is an at-most-once, best-effort fan-out: drops are visible in writer statistics, not silently hidden. A reader reconnect/restart is a new subscription and starts at `write_sequence + 1`; it does not replay old records. The Unix control connection is also watched by the reader's epoll loop: on writer shutdown the reader drains the final published range, then exits.

Each reader has a distinct eventfd because reading a shared eventfd consumes its counter and can leave other waiters asleep. The periodic timerfd tick is a recovery path if a notification is coalesced or an eventfd write is temporarily unavailable; correctness is based on the shared sequence/cursor state, not on eventfd counts.

## Tuning

The default limits are intentionally small for the assignment and reduce cache footprint. Adjust `IPC_RING_CAPACITY`, `IPC_MAX_PAYLOAD` and `IPC_MAX_READERS` in `native/ipc_shared.h`, then rebuild. The current slot selection uses modulo, so a power-of-two capacity is not required; keeping it at 256 makes it easy to switch to a bit-mask index if profiling justifies that change. Do not remove the lock-free atomic checks or the release/acquire ordering unless replacing them with an equally rigorous cross-process synchronization scheme.

For production use, add authentication/authorization for the Unix socket, explicit subscriber lifecycle/lease recovery, metrics export, a durable overflow strategy, and a protocol version negotiation. This sample intentionally favors compactness and deterministic local behavior over general-purpose broker features.

## Tests

```bash
npm run build
npm test
npm run demo
npm run test:stress
```

- `npm test` checks the JavaScript pipe-frame decoder.
- `npm run demo` waits for all three readers to register, sends 20 records and verifies that the log, SQLite and UDP sinks have flushed all 20.
- `npm run test:stress` intentionally stops consuming one reader's output pipe, confirms ring overflow increments `dropped`, kills that reader, reconnects another reader and verifies that only a new marker (not the old backlog) is delivered.
