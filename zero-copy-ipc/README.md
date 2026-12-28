# Zero-copy multi-reader IPC

A Linux-only publish/subscribe demo built around a `memfd`-backed shared-memory ring. The Writer publishes each JSON payload once. Each independent Node.js Reader receives the `memfd` and its own `eventfd` with Unix `SCM_RIGHTS`, maps the same pages with `mmap()`, and exposes the record as an external Node.js `Buffer` that points directly into the ring slot.

The Reader payload path contains **no Pipe, stdout framing, intermediate C payload buffer, or per-record copy between the shared mapping and JavaScript**. The C Node-API addon handles descriptor transfer, memory mapping, waiting, in-place JSON validation and lease/cursor management.

```text
                           Writer (C)
                               |
                     one write into memfd ring
                               |
                        Shared Memory
                    (memfd + mmap-backed ring)
                        /      |      \
                   SCM_RIGHTS SCM_RIGHTS SCM_RIGHTS
                      /         |         \
               Node Reader Node Reader Node Reader
                 (N-API)     (N-API)     (N-API)
                   |           |           |
            external Buffer external Buffer external Buffer
             mmap view        mmap view      mmap view
                   |           |           |
                  Log        SQLite         UDP
```

## Borrowed Buffer lifetime

`record.payload` is a borrowed view, not an owned copy. A Reader holds at most one record at a time. JavaScript must call `reader.release(record)` only after the sink has finished using the Buffer. Release advances that Reader's shared cursor; until then the Writer cannot reuse the slot. A GC finalizer is only a safety fallback. Do not retain or mutate a payload after releasing its record.

The log sink waits for its file-stream callback, the UDP sink waits for the datagram callback, and the SQLite sink converts the borrowed bytes to its TEXT value synchronously before releasing. The SQLite string conversion and the eventual kernel/file/network I/O are separate copy boundaries.

## Requirements

- Linux with `memfd_create`, `eventfd`, `epoll` and Unix `SCM_RIGHTS`.
- GCC or Clang with C11 atomics and `make`.
- Node.js 22.16+ (the SQLite sink uses the built-in `node:sqlite` API).
- Node-API headers matching the active Node.js binary (on Ubuntu, install `libnode-dev`).

```bash
sudo apt update
sudo apt install -y build-essential make libnode-dev
cd zero-copy-ipc
npm run build
npm test
npm run test:stress
npm run demo
```

There are no third-party npm runtime dependencies.

## Shared-memory layout

The fixed-size layout is defined in `native/ipc_shared.h`:

- one `memfd` containing the header, reader table and ring slots;
- 256 ring slots with payloads up to 2048 bytes;
- up to 16 independent Reader cursors, each with its own `eventfd`;
- lock-free 64-bit atomics for publication sequence, reader cursors and drop counters.

The Writer writes payload and metadata before release-publishing the slot sequence. Each Node.js Reader receives the shared-memory descriptor and its event descriptor, maps the same pages, then acquire-loads the sequence. The allocation-free JSON validator walks the original bytes in place. The addon creates an external Node.js Buffer whose data pointer is `record->payload` inside the mapping.

## Backpressure and shutdown

A slot stays pinned until JavaScript releases its borrowed Buffer. The Writer checks every active Reader cursor before reusing a slot. If a slow Reader pins the bounded ring, the Writer drops new records and increments `dropped` rather than overwriting memory still referenced by a Buffer.

A new subscription starts at `write_sequence + 1`; old records are not replayed. A Reader control-socket hangup lets the Writer reclaim that Reader slot. When the Writer closes its control connection, the addon drains the final published range and then resolves `next()` with `null`.

## Components

| File | Responsibility |
|---|---|
| `native/ipc_writer.c` | Creates the memfd ring, publishes records, manages Reader slots and sends descriptors. |
| `native/ipc_shared.h` | Shared ring layout, protocol structures and constants. |
| `native/json_view.h` | Allocation-free JSON validation over a byte view. |
| `native/ipc_reader_addon.c` | Node-API entry point; composes the internal native implementation. |
| `native/ipc_reader_addon/*.inc` | Descriptor/mmap lifecycle, async read loop and N-API Buffer/lease bindings. |
| `src/direct-reader.js` | JS wrapper for `next()`, borrowed Buffer and explicit `release()`. |
| `src/readers/reader-*.js` | Independent log, SQLite and UDP sinks. |
| `tests/direct-addon-smoke.js` | Proves the JavaScript Buffer and Writer see the same mapped bytes. |
| `tests/ipc-direct-stress.js` | Tests pinned-slot backpressure, Reader reclamation and reconnect behavior. |

## Copying boundary

The Writer copies each input payload once into the shared ring. From that point, every Reader maps the same memfd pages; the native addon validates JSON in place and returns a borrowed Buffer pointing to those bytes. There is no Reader-to-JavaScript Pipe and no intermediate payload copy. Ordinary file, SQLite and UDP I/O can still copy data inside Node.js or the kernel: this is direct zero-copy handoff from shared memory to the JavaScript Buffer, not end-to-end zero-copy storage or networking.
