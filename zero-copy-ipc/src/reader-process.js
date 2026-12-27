import { spawn } from 'node:child_process';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const NATIVE = path.join(ROOT, 'native', 'build', 'ipc-reader');
const MAX_FRAME = 2048;

export class FrameDecoder {
  constructor(onFrame) {
    this.onFrame = onFrame;
    this.pending = Buffer.alloc(0);
  }

  push(chunk) {
    this.pending = this.pending.length ? Buffer.concat([this.pending, chunk]) : chunk;
    while (this.pending.length >= 4) {
      const length = this.pending.readUInt32BE(0);
      if (length > MAX_FRAME) throw new Error(`native reader emitted oversized frame: ${length}`);
      if (this.pending.length < 4 + length) return;
      const payload = this.pending.subarray(4, 4 + length);
      this.pending = this.pending.subarray(4 + length);
      this.onFrame(payload);
    }
  }
}

export function startNativeReader(role, onFrame) {
  const socketPath = process.env.IPC_SOCKET ?? '/tmp/zero-copy-ipc.sock';
  const child = spawn(NATIVE, ['--socket', socketPath, '--role', role], {
    stdio: ['ignore', 'pipe', 'inherit'],
    env: process.env
  });
  const decoder = new FrameDecoder(onFrame);
  child.stdout.on('data', chunk => {
    try { decoder.push(chunk); }
    catch (error) {
      console.error(`[${role}] ${error.message}`);
      child.kill('SIGTERM');
    }
  });
  child.once('error', error => console.error(`[${role}] native reader: ${error.message}`));
  child.once('exit', code => {
    if (code !== 0 && code !== null) console.error(`[${role}] native reader exited with ${code}`);
  });
  return child;
}
