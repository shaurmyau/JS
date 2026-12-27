import fs from 'node:fs';
import path from 'node:path';
import { createRequire } from 'node:module';

const require = createRequire(import.meta.url);
const native = require('../build/fd_receiver.node');

export class FdReceiver {
  constructor(socketPath, onPacket) {
    this.socketPath = socketPath;
    this.onPacket = onPacket;
    this.listenerFd = native.listen(socketPath);
    this.clients = new Set();
    this.pending = new Set();
    this.stopping = false;
    this.loopPromise = this.loop();
  }

  async loop() {
    while (!this.stopping) {
      const fds = [this.listenerFd, ...this.clients];
      let readyFd;
      try {
        readyFd = await native.waitReadable(fds, 1000);
      } catch (error) {
        if (this.stopping) break;
        console.error(`[fd-receiver] epoll wait failed: ${error.message}`);
        continue;
      }
      if (this.stopping || readyFd < 0) continue;
      if (readyFd === this.listenerFd) {
        for (;;) {
          const fd = native.accept(this.listenerFd);
          if (fd < 0) break;
          this.clients.add(fd);
        }
        continue;
      }
      if (!this.clients.has(readyFd)) continue;
      let message;
      try {
        message = native.recv(readyFd);
      } catch (error) {
        console.error(`[fd-receiver] recvmsg failed: ${error.message}`);
      }
      if (!message) {
        this.clients.delete(readyFd);
        try { fs.closeSync(readyFd); } catch {}
        continue;
      }
      const task = Promise.resolve().then(() => this.onPacket(message.fd, message.payload));
      this.pending.add(task);
      task.catch(error => {
        console.error(`[fd-receiver] packet rejected: ${error.stack ?? error}`);
        try { fs.closeSync(message.fd); } catch {}
      }).finally(() => this.pending.delete(task));
    }
  }

  async close() {
    this.stopping = true;
    await this.loopPromise;
    await Promise.allSettled([...this.pending]);
    for (const fd of this.clients) {
      try { fs.closeSync(fd); } catch {}
    }
    this.clients.clear();
    try { fs.closeSync(this.listenerFd); } catch {}
    try { fs.unlinkSync(this.socketPath); } catch {}
  }
}

export function ensureSocketDirectory(socketPath) {
  fs.mkdirSync(path.dirname(socketPath), { recursive: true, mode: 0o700 });
}
