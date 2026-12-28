import dgram from 'node:dgram';
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const output = process.env.IPC_NET_LOG ?? path.join(ROOT, 'data', 'net-events.ndjson');
fs.mkdirSync(path.dirname(output), { recursive: true });
const stream = fs.createWriteStream(output, { flags: 'a' });
const socket = dgram.createSocket('udp4');
socket.on('message', message => stream.write(`${message.toString('utf8')}\n`));
socket.on('listening', () => console.error('[UDP_COLLECTOR_READY]'));
socket.bind(Number.parseInt(process.env.IPC_UDP_PORT ?? '19090', 10), '127.0.0.1');
process.once('SIGINT', () => { socket.close(); stream.end(); });
process.once('SIGTERM', () => { socket.close(); stream.end(); });
