import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { DirectReader } from '../direct-reader.js';

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '../..');
const output = process.env.IPC_LOG ?? path.join(ROOT, 'data', 'log.txt');
fs.mkdirSync(path.dirname(output), { recursive: true });
const stream = fs.createWriteStream(output, { flags: 'a', highWaterMark: 64 * 1024 });
const reader = new DirectReader('log');
let stopping = false;

function writeChunk(chunk) {
  return new Promise((resolve, reject) => {
    stream.write(chunk, error => error ? reject(error) : resolve());
  });
}

async function run() {
  try {
    console.error('[ipc-reader:log] READY (direct mmap)');
    while (!stopping) {
      const record = await reader.next();
      if (record === null) break;
      try {
        await writeChunk(record.payload);
        await writeChunk('\n');
      } finally {
        reader.release(record);
      }
    }
  } catch (error) {
    console.error(`[reader-log] ${error.stack ?? error}`);
    process.exitCode = 1;
  } finally {
    reader.close();
    await new Promise(resolve => stream.end(resolve));
  }
}

function stop() {
  stopping = true;
  reader.close();
}
process.once('SIGINT', stop);
process.once('SIGTERM', stop);
await run();
