import { spawn } from 'node:child_process';
import { DatabaseSync } from 'node:sqlite';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { setTimeout as delay } from 'node:timers/promises';

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const DATA = path.join(ROOT, 'data');
fs.mkdirSync(DATA, { recursive: true });
for (const name of ['log.txt', 'events.sqlite', 'events.sqlite-shm', 'events.sqlite-wal', 'net-events.ndjson']) {
  fs.rmSync(path.join(DATA, name), { force: true });
}

const runtime = fs.mkdtempSync(path.join(os.tmpdir(), 'zero-copy-ipc-'));
const socketPath = path.join(runtime, 'writer.sock');
const env = {
  ...process.env,
  IPC_SOCKET: socketPath,
  IPC_LOG: path.join(DATA, 'log.txt'),
  IPC_DB: path.join(DATA, 'events.sqlite'),
  IPC_NET_LOG: path.join(DATA, 'net-events.ndjson'),
  IPC_UDP_HOST: '127.0.0.1',
  IPC_UDP_PORT: '19090'
};
const children = [];
let writerLogs = '';

function launch(script, stdio, readyPattern) {
  const child = spawn(process.execPath, [path.join(ROOT, script)], { cwd: ROOT, env, stdio });
  children.push(child);
  let stderrText = '';
  let resolveReady;
  const ready = new Promise(resolve => { resolveReady = resolve; });
  child.stderr?.on('data', chunk => {
    const text = chunk.toString();
    process.stderr.write(text);
    stderrText = (stderrText + text).slice(-8192);
    if (readyPattern && readyPattern.test(stderrText)) resolveReady(true);
    if (script === 'src/writer.js') writerLogs = (writerLogs + text).slice(-32768);
  });
  child.once('error', error => {
    console.error(`[demo] ${script}: ${error.message}`);
    resolveReady(false);
  });
  child.once('exit', () => resolveReady(false));
  return { child, ready };
}

function waitExit(child) {
  return child.exitCode !== null ? Promise.resolve(child.exitCode)
    : new Promise(resolve => child.once('exit', code => resolve(code)));
}

async function waitForSocket(file) {
  for (let i = 0; i < 200; i++) {
    if (fs.existsSync(file)) return;
    await delay(25);
  }
  throw new Error('writer Unix socket was not created');
}

async function waitForReaders(expected) {
  for (let i = 0; i < 200; i++) {
    const count = (writerLogs.match(/reader registered:/g) ?? []).length;
    if (count >= expected) return;
    await delay(25);
  }
  throw new Error(`expected ${expected} direct mmap readers; writer log:\n${writerLogs}`);
}

function lineCount(file) {
  if (!fs.existsSync(file)) return 0;
  return fs.readFileSync(file, 'utf8').split('\n').filter(Boolean).length;
}

function databaseCount() {
  const file = path.join(DATA, 'events.sqlite');
  if (!fs.existsSync(file)) return 0;
  const db = new DatabaseSync(file, { readOnly: true });
  try { return Number(db.prepare('SELECT count(*) AS n FROM events').get().n); }
  finally { db.close(); }
}

async function waitForSinks(expected) {
  for (let i = 0; i < 200; i++) {
    if (lineCount(env.IPC_LOG) === expected
        && databaseCount() === expected
        && lineCount(env.IPC_NET_LOG) === expected) return;
    await delay(25);
  }
  throw new Error('one or more direct mmap sinks did not persist every record');
}

try {
  const collector = launch('src/udp-collector.js', ['ignore', 'ignore', 'pipe'], /UDP_COLLECTOR_READY/);
  const writer = launch('src/writer.js', ['pipe', 'ignore', 'pipe'], /\[ipc-writer\] READY/);
  const startup = await Promise.all([collector.ready, writer.ready, waitForSocket(socketPath)]);
  if (startup[0] !== true || startup[1] !== true) throw new Error('collector or writer failed to start');

  const readerScripts = [
    'src/readers/reader-log.js',
    'src/readers/reader-db.js',
    'src/readers/reader-net.js'
  ];
  const readers = readerScripts.map(script => {
    const child = spawn(process.execPath, [path.join(ROOT, script)], {
      cwd: ROOT, env, stdio: ['ignore', 'ignore', 'inherit']
    });
    children.push(child);
    return child;
  });
  await waitForReaders(3);

  for (let i = 1; i <= 20; i++) {
    const event = { id: i, ts: new Date().toISOString(), source: 'demo', message: `record-${i}` };
    if (!writer.child.stdin.write(`${JSON.stringify(event)}\n`)) {
      await new Promise(resolve => writer.child.stdin.once('drain', resolve));
    }
  }

  writer.child.stdin.end();
  const writerCode = await waitExit(writer.child);
  if (writerCode !== 0) throw new Error(`writer exited with code ${writerCode}`);

  const readerCodes = await Promise.all(readers.map(waitExit));
  if (readerCodes.some(code => code !== 0 && code !== null)) {
    throw new Error(`reader exited unexpectedly: ${readerCodes.join(', ')}`);
  }

  // The UDP sender callback only confirms that the packet was queued by the
  // sender. Wait until the collector has persisted all records before stopping it.
  await waitForSinks(20);
  collector.child.kill('SIGTERM');
  const collectorCode = await waitExit(collector.child);
  if (collectorCode !== 0 && collectorCode !== null) throw new Error(`UDP collector exited with ${collectorCode}`);

  if (lineCount(env.IPC_LOG) !== 20 || databaseCount() !== 20 || lineCount(env.IPC_NET_LOG) !== 20) {
    throw new Error('one or more sinks did not persist exactly 20 records');
  }
  console.log(`Demo complete: 20 records delivered through direct mmap views to log, SQLite and UDP outputs in ${DATA}`);
} catch (error) {
  console.error(`[demo] ${error.stack ?? error}`);
  process.exitCode = 1;
} finally {
  for (const child of children) {
    if (child.exitCode === null) child.kill('SIGTERM');
  }
  await delay(150);
  fs.rmSync(runtime, { recursive: true, force: true });
}
