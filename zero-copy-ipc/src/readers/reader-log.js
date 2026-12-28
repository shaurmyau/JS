import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { startNativeReader } from '../reader-process.js';

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '../..');
const output = process.env.IPC_LOG ?? path.join(ROOT, 'data', 'log.txt');
fs.mkdirSync(path.dirname(output), { recursive: true });
const stream = fs.createWriteStream(output, { flags: 'a', highWaterMark: 64 * 1024 });
const child = startNativeReader('log', payload => {
  const line = payload.length && payload[payload.length - 1] === 0x0a
    ? payload
    : Buffer.concat([payload, Buffer.from('\n')]);
  if (!stream.write(line)) child.stdout.pause();
});
stream.on('drain', () => child.stdout.resume());
child.once('exit', () => stream.end());
function stop() {
  child.kill('SIGTERM');
  stream.end();
}
process.once('SIGINT', stop);
process.once('SIGTERM', stop);
