import { spawn } from 'node:child_process';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const DATA = path.join(ROOT, 'data');
fs.mkdirSync(DATA, { recursive: true });
const runtime = fs.mkdtempSync(path.join(os.tmpdir(), 'zero-copy-ipc-'));
const socketPath = path.join(runtime, 'writer.sock');
const env = { ...process.env, IPC_SOCKET: socketPath, IPC_LOG: path.join(DATA, 'log.txt'), IPC_DB: path.join(DATA, 'events.sqlite'), IPC_NET_LOG: path.join(DATA, 'net-events.ndjson'), IPC_UDP_HOST: '127.0.0.1', IPC_UDP_PORT: '19090' };
const children = [];

function launch(script, stdio = 'inherit') {
  const child = spawn(process.execPath, [path.join(ROOT, script)], { cwd: ROOT, env, stdio: script.endsWith('writer.js') ? ['pipe', 'inherit', 'inherit'] : stdio });
  children.push(child);
  child.on('error', error => console.error(error));
  return child;
}

function delay(ms) { return new Promise(resolve => setTimeout(resolve, ms)); }
async function waitForSocket(file, timeout = 5000) {
  const until = Date.now() + timeout;
  while (Date.now() < until) {
    if (fs.existsSync(file)) return;
    await delay(25);
  }
  throw new Error(`writer socket was not created: ${file}`);
}

try {
  const collector = launch('src/udp-collector.js');
  const writer = launch('src/writer.js');
  await waitForSocket(socketPath);
  launch('src/readers/reader-log.js');
  launch('src/readers/reader-db.js');
  launch('src/readers/reader-net.js');
  await delay(600); // allow all three independent readers to register

  for (let i = 1; i <= 20; i++) {
    const event = { id: i, ts: new Date().toISOString(), source: 'demo', message: `record-${i}` };
    if (!writer.stdin.write(`${JSON.stringify(event)}\n`)) await new Promise(resolve => writer.stdin.once('drain', resolve));
    await delay(15);
  }
  writer.stdin.end();
  await new Promise(resolve => writer.once('exit', resolve));
  await delay(500);
  console.log(`\nDemo complete. Outputs are in ${DATA}: log.txt, events.sqlite, net-events.ndjson`);
  collector.kill('SIGTERM');
} catch (error) {
  console.error(`[demo] ${error.stack ?? error}`);
  process.exitCode = 1;
} finally {
  for (const child of children) {
    if (child.exitCode === null && !child.killed) child.kill('SIGTERM');
  }
  await delay(200);
  fs.rmSync(runtime, { recursive: true, force: true });
}
