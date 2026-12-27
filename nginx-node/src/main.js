import fs from 'node:fs';
import { decodeEnvelope, MODE_A, MODE_B } from './protocol.js';
import { FdReceiver, ensureSocketDirectory } from './receiver.js';
import { createVariantAServer, handoffToHttpParser } from './variant-a.js';
import { handleVariantB } from './variant-b.js';

const socketPath = process.env.MCP_FD_SOCKET ?? '/tmp/mcp-fd.sock';
const httpParser = createVariantAServer();
ensureSocketDirectory(socketPath);

const activeSockets = new Set();
const trackSocket = socket => {
  activeSockets.add(socket);
  socket.once('close', () => activeSockets.delete(socket));
  return socket;
};

const receiver = new FdReceiver(socketPath, async (fd, packet) => {
  let envelope;
  try {
    envelope = decodeEnvelope(packet);
  } catch (error) {
    fs.closeSync(fd);
    throw error;
  }
  if (envelope.mode === MODE_A) {
    trackSocket(handoffToHttpParser(httpParser, fd, envelope.headerBlock, envelope.leftover, envelope.routeId));
  } else if (envelope.mode === MODE_B) {
    await handleVariantB(fd, envelope.headerBlock, envelope.leftover, envelope.routeId, trackSocket);
  } else {
    fs.closeSync(fd);
    throw new Error(`unknown transfer mode ${envelope.mode}`);
  }
});

console.log(`[mcp-fd] listening on ${socketPath}; modes A and B enabled`);

let stopping = false;
async function stop() {
  if (stopping) return;
  stopping = true;
  for (const socket of activeSockets) socket.destroy();
  await receiver.close();
}
process.once('SIGINT', () => stop().finally(() => process.exit(0)));
process.once('SIGTERM', () => stop().finally(() => process.exit(0)));
