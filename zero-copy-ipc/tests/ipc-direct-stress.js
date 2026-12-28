import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { setTimeout as delay } from 'node:timers/promises';
import { DirectReader } from '../src/direct-reader.js';

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const WRITER = path.join(ROOT, 'native', 'build', 'ipc-writer');
const runtime = fs.mkdtempSync(path.join(os.tmpdir(), 'ipc-direct-stress-'));
const socketPath = path.join(runtime, 'writer.sock');
const writer = spawn(WRITER, ['--socket', socketPath], {
  stdio: ['pipe', 'ignore', 'pipe']
});
let writerLogs = '';
writer.stderr.setEncoding('utf8');
writer.stderr.on('data', chunk => { writerLogs = (writerLogs + chunk).slice(-32 * 1024); });

async function waitFor(predicate, message, timeoutMs = 7000) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    if (predicate()) return;
    if (writer.exitCode !== null) throw new Error(`writer exited early (${writer.exitCode}): ${writerLogs}`);
    await delay(20);
  }
  throw new Error(`${message}; writer log tail:\n${writerLogs}`);
}

async function sendLine(value) {
  const text = `${typeof value === 'string' ? value : JSON.stringify(value)}\n`;
  if (!writer.stdin.write(text)) await new Promise(resolve => writer.stdin.once('drain', resolve));
}

async function stopWriter() {
  if (writer.exitCode !== null) return;
  writer.stdin.end();
  await new Promise((resolve, reject) => {
    const timer = setTimeout(() => reject(new Error('writer did not stop')), 5000);
    writer.once('exit', code => { clearTimeout(timer); code === 0 ? resolve() : reject(new Error(`writer exit ${code}`)); });
  });
}

let slow;
let fast;
try {
  await waitFor(() => writerLogs.includes('READY') && fs.existsSync(socketPath), 'writer did not become ready');

  // Hold a borrowed mmap view. The writer must not reuse the slot while this
  // Buffer is still owned by the JS consumer.
  slow = new DirectReader('slow', socketPath);
  await sendLine({ kind: 'pinned-slot', id: 1 });
  const held = await slow.next();
  assert.ok(held && Buffer.isBuffer(held.payload), 'payload must be a Node Buffer');
  assert.deepEqual(JSON.parse(held.payload.toString('utf8')), { kind: 'pinned-slot', id: 1 });

  const filler = 'x'.repeat(1400);
  for (let index = 0; index < 700; index++) {
    await sendLine({ index, filler });
  }
  await waitFor(() => /dropped=[1-9][0-9]*/.test(writerLogs), 'ring did not report backpressure drops', 9000);
  console.log('pinned mmap lease / bounded ring backpressure: PASS');

  slow.release(held);
  slow.close();
  await waitFor(() => writerLogs.includes('reader removed:'), 'writer did not reclaim the closed slow reader');
  console.log('reader close / slot reclamation: PASS');

  // A new subscription starts after the current write sequence and therefore
  // receives only newly published records. The native parser skips bad JSON
  // in place and continues to the next valid record.
  fast = new DirectReader('reconnect', socketPath);
  await sendLine('{"broken":}');
  const marker = { kind: 'direct-mmap', ok: true };
  await sendLine(marker);
  const received = await fast.next();
  assert.ok(received && Buffer.isBuffer(received.payload));
  assert.deepEqual(JSON.parse(received.payload.toString('utf8')), marker);
  fast.release(received);
  fast.close();
  console.log('direct Buffer view / in-place JSON validation / reconnect without replay: PASS');

  await stopWriter();
  console.log('direct shared-memory reader stress: PASS');
} finally {
  fast?.close();
  slow?.close();
  if (writer.exitCode === null) {
    writer.stdin.end();
    writer.kill('SIGTERM');
    await new Promise(resolve => writer.once('exit', resolve));
  }
  fs.rmSync(runtime, { recursive: true, force: true });
}
