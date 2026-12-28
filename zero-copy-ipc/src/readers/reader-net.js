import dgram from 'node:dgram';
import { DirectReader } from '../direct-reader.js';

const host = process.env.IPC_UDP_HOST ?? '127.0.0.1';
const port = Number.parseInt(process.env.IPC_UDP_PORT ?? '19090', 10);
const socket = dgram.createSocket('udp4');
const reader = new DirectReader('net');
let stopping = false;
let socketBound = false;

function send(payload) {
  return new Promise((resolve, reject) => {
    socket.send(payload, port, host, error => error ? reject(error) : resolve());
  });
}

async function run() {
  try {
    await new Promise((resolve, reject) => {
      socket.once('error', reject);
      socket.bind(0, () => { socketBound = true; resolve(); });
    });
    console.error('[ipc-reader:net] READY (direct mmap)');
    while (!stopping) {
      const record = await reader.next();
      if (record === null) break;
      try {
        // Keep the mapped slot pinned until libuv has completed the UDP send.
        await send(record.payload);
      } finally {
        reader.release(record);
      }
    }
  } catch (error) {
    console.error(`[reader-net] ${error.stack ?? error}`);
    process.exitCode = 1;
  } finally {
    reader.close();
    if (socketBound) socket.close();
  }
}

function stop() {
  stopping = true;
  reader.close();
}
process.once('SIGINT', stop);
process.once('SIGTERM', stop);
await run();
