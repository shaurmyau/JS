import { createRequire } from 'node:module';

const require = createRequire(import.meta.url);
const native = require('../native/build/ipc_reader.node');

/**
 * A direct view over one memfd-backed shared-memory reader slot.
 * `record.payload` is a borrowed Buffer: do not retain or mutate it after release().
 */
export class DirectReader {
  constructor(role, socketPath = process.env.IPC_SOCKET ?? '/tmp/zero-copy-ipc.sock') {
    this.handle = native.openReader(socketPath, role);
    this.closed = false;
    this.outstanding = null;
  }

  async next() {
    if (this.closed) return null;
    if (this.outstanding !== null) {
      throw new Error('release the previous shared-memory record before calling next()');
    }
    const record = await native.next(this.handle);
    if (record !== null) this.outstanding = record;
    return record;
  }

  release(record) {
    if (record === null || record !== this.outstanding) {
      throw new Error('record does not belong to this reader or was already released');
    }
    native.release(record.token);
    this.outstanding = null;
  }

  close() {
    if (this.closed) return;
    this.closed = true;
    native.close(this.handle);
  }
}
