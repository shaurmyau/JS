import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import os from 'node:os';
import path from 'node:path';
import fs from 'node:fs';
import { fileURLToPath } from 'node:url';
import { setTimeout as delay } from 'node:timers/promises';
import { DirectReader } from '../src/direct-reader.js';
const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const runtime = fs.mkdtempSync(path.join(os.tmpdir(), 'ipc-addon-smoke-'));
const socketPath = path.join(runtime, 'test.sock');
const server = spawn(path.join(ROOT, 'native/build/test-writer'), [socketPath], { stdio: ['ignore', 'ignore', 'pipe'] });
let logs=''; server.stderr.setEncoding('utf8'); server.stderr.on('data', x=>logs+=x);
let reader;
try {
  for(let i=0;i<200&&!logs.includes('READY');i++) await delay(10);
  assert.ok(logs.includes('READY'), logs);
  reader = new DirectReader('smoke', socketPath);
  const one = await reader.next();
  assert.ok(Buffer.isBuffer(one.payload));
  assert.equal(one.sequence, 2n, 'invalid first JSON record must be skipped');
  assert.deepEqual(JSON.parse(one.payload.toString('utf8')), { value: 42 });
  assert.rejects(reader.next(), /release the previous/);
  one.payload[2] = 'V'.charCodeAt(0);
  reader.release(one);
  const two = await reader.next();
  assert.deepEqual(JSON.parse(two.payload.toString('utf8')), { shared: true }, 'writer must observe the JS mutation in the shared mapping');
  reader.release(two);
  assert.equal(await reader.next(), null, 'reader must observe writer shutdown');
  reader.close();
  const code = await new Promise(resolve=>server.once('exit',resolve));
  assert.equal(code,0,logs);
  console.log('N-API direct mmap smoke: PASS');
} finally {
  reader?.close();
  if(server.exitCode===null){server.kill('SIGTERM'); await new Promise(r=>server.once('exit',r));}
  fs.rmSync(runtime,{recursive:true,force:true});
}
