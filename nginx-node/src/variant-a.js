import http from 'node:http';
import { Socket } from 'node:net';
import { jsonRpcError, validateMcpRequest, dispatchMcp } from './mcp.js';

const MAX_BODY = Number(process.env.MCP_MAX_BODY ?? 1048576);
if (!Number.isSafeInteger(MAX_BODY) || MAX_BODY < 1) throw new Error('MCP_MAX_BODY must be a positive safe integer');
const allowedOrigins = (process.env.MCP_ALLOWED_ORIGINS ?? '').split(',').map(x => x.trim()).filter(Boolean);

function normalizedHeaders(req) {
  const result = Object.create(null);
  const source = req.headersDistinct ?? {};
  for (const [name, values] of Object.entries(source)) {
    result[name.toLowerCase()] = values.length === 1 ? values[0] : values;
  }
  if (Object.keys(result).length === 0) {
    for (const [name, value] of Object.entries(req.headers)) result[name.toLowerCase()] = value;
  }
  return result;
}

function reply(res, status, value) {
  res.shouldKeepAlive = false;
  res.statusCode = status;
  res.setHeader('Connection', 'close');
  res.setHeader('Cache-Control', 'no-store');
  if (value === null) {
    res.end();
    return;
  }
  const payload = Buffer.from(JSON.stringify(value));
  res.setHeader('Content-Type', 'application/json');
  res.setHeader('Content-Length', payload.length);
  res.end(payload);
}

async function collectBody(req) {
  const chunks = [];
  let length = 0;
  for await (const chunk of req) {
    length += chunk.length;
    if (length > MAX_BODY) throw new Error('request body exceeds configured limit');
    chunks.push(chunk);
  }
  return Buffer.concat(chunks, length);
}

export function createVariantAServer() {
  const server = http.createServer(async (req, res) => {
    if (req.method !== 'POST' || req.url !== (process.env.MCP_PATH ?? '/mcp')) {
      reply(res, req.method === 'POST' ? 404 : 405,
        jsonRpcError(undefined, req.method === 'POST' ? -32601 : -32600, 'Only POST /mcp is supported'));
      return;
    }

    let body;
    try {
      body = JSON.parse(new TextDecoder('utf-8', { fatal: true }).decode(await collectBody(req)));
    } catch (error) {
      reply(res, 400, jsonRpcError(undefined, -32700, error.message.includes('limit') ? error.message : 'Parse error'));
      return;
    }

    const validation = validateMcpRequest({
      headers: normalizedHeaders(req), request: body, allowedOrigins,
      routeId: Number(req.socket.__mcpRouteId ?? 0)
    });
    if (validation.error) {
      reply(res, validation.status, validation.error);
      return;
    }
    if (body.id === undefined) {
      reply(res, 202, null);
      return;
    }
    const response = await dispatchMcp(body);
    reply(res, response.error?.code === -32601 ? 404 : 200, response);
  });

  server.on('clientError', (error, socket) => {
    console.error(`[mcp-a] HTTP parser error: ${error.code ?? error.message}`);
    socket.end('HTTP/1.1 400 Bad Request\r\nConnection: close\r\nContent-Length: 0\r\n\r\n');
  });
  server.headersTimeout = 10_000;
  server.requestTimeout = 30_000;
  server.keepAliveTimeout = 1_000;
  return server;
}

export function handoffToHttpParser(server, fd, headerBlock, leftover, routeId) {
  const socket = new Socket({ fd, readable: true, writable: true });
  // Use the Readable stream path so unshifted preread bytes reach the parser first.
  if (socket._handle) socket._handle._consumed = true;
  socket.__mcpRouteId = routeId;
  socket.setNoDelay(true);
  socket.pause();
  socket.unshift(leftover.length ? Buffer.concat([headerBlock, leftover]) : headerBlock);
  server.emit('connection', socket);
  socket.resume();
  return socket;
}
