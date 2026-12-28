import dgram from 'node:dgram';
import { startNativeReader } from '../reader-process.js';

const host = process.env.IPC_UDP_HOST ?? '127.0.0.1';
const port = Number.parseInt(process.env.IPC_UDP_PORT ?? '19090', 10);
const socket = dgram.createSocket('udp4');
let inFlight = 0;
let child;
const HIGH_WATER = 256;
const LOW_WATER = 96;

child = startNativeReader('net', payload => {
  inFlight++;
  if (inFlight >= HIGH_WATER) child.stdout.pause();
  socket.send(payload, port, host, error => {
    inFlight--;
    if (error) console.error(`[reader-net] ${error.message}`);
    if (inFlight <= LOW_WATER) child.stdout.resume();
  });
});
child.once('exit', () => socket.close());
function stop() {
  child.kill('SIGTERM');
  socket.close();
}
process.once('SIGINT', stop);
process.once('SIGTERM', stop);
