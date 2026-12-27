import net from 'node:net';
import { parseRawRequestHeaders, headerOne } from './protocol.js';
import { jsonRpcError, validateMcpRequest, dispatchMcp } from './mcp.js';

const MAX_BODY = Number(process.env.MCP_MAX_BODY ?? 1048576);
if (!Number.isSafeInteger(MAX_BODY) || MAX_BODY < 1) throw new Error('MCP_MAX_BODY must be a positive safe integer');
const MAX_LINE = 8192;
const allowedOrigins = (process.env.MCP_ALLOWED_ORIGINS ?? '').split(',').map(x => x.trim()).filter(Boolean);

class BufferedSocketReader {
  constructor(socket, initial) {
    this.socket = socket;
    this.buffer = initial;
    this.offset = 0;
    this.ended = false;
    this.error = null;
    this.waiters = [];
    socket.on('data', chunk => {
      const remaining = this.buffer.subarray(this.offset);
      this.buffer = remaining.length ? Buffer.concat([remaining, chunk]) : chunk;
      this.offset = 0;
      this.wake();
    });
    socket.once('end', () => { this.ended = true; this.wake(); });
    socket.once('error', error => { this.error = error; this.wake(); });
    socket.resume();
  }

  wake() {
    for (const resolve of this.waiters.splice(0)) resolve();
  }

  async ensure(count) {
    while (this.buffer.length - this.offset < count) {
      if (this.error) throw this.error;
      if (this.ended) throw new Error('client closed before request body completed');
      await new Promise(resolve => this.waiters.push(resolve));
    }
  }

  async take(count) {
    if (count < 0 || count > MAX_BODY) throw new Error('invalid or oversized body length');
    await this.ensure(count);
    const result = Buffer.from(this.buffer.subarray(this.offset, this.offset + count));
    this.offset += count;
    return result;
  }

  async line(limit = MAX_LINE) {
    while (true) {
      const end = this.buffer.indexOf('\r\n', this.offset);
      if (end !== -1) {
        if (end - this.offset > limit) throw new Error('chunk line too long');
        const line = this.buffer.toString('latin1', this.offset, end);
        this.offset = end + 2;
        return line;
      }
      if (this.buffer.length - this.offset > limit) throw new Error('chunk line too long');
      await this.ensure(this.buffer.length - this.offset + 1);
    }
  }
}

async function readChunked(reader) {
  const chunks = [];
  let total = 0;
  for (;;) {
    const line = await reader.line();
    const token = line.split(';', 1)[0].trim();
    if (!/^[0-9a-fA-F]+$/.test(token)) throw new Error('invalid chunk size');
    const length = Number.parseInt(token, 16);
    if (!Number.isSafeInteger(length) || length < 0 || total + length > MAX_BODY) {
      throw new Error('request body exceeds configured limit');
    }
    if (length === 0) {
      for (;;) if ((await reader.line()) === '') break;
      return Buffer.concat(chunks, total);
    }
    chunks.push(await reader.take(length));
    total += length;
    if ((await reader.take(2)).toString('latin1') !== '\r\n') throw new Error('invalid chunk terminator');
  }
}

async function readBody(reader, headers) {
  const lengthHeader = headerOne(headers, 'content-length');
  const transferEncoding = headerOne(headers, 'transfer-encoding');
  if (Array.isArray(headers['content-length']) || Array.isArray(headers['transfer-encoding'])) {
    throw new Error('duplicated body framing header');
  }
  if (lengthHeader !== null && transferEncoding !== null) throw new Error('Content-Length and Transfer-Encoding cannot coexist');
  if (transferEncoding !== null) {
    if (transferEncoding.toLowerCase() !== 'chunked') throw new Error('unsupported transfer encoding');
    return readChunked(reader);
  }
  if (lengthHeader === null || !/^(0|[1-9][0-9]*)$/.test(lengthHeader)) throw new Error('Content-Length is required');
  const length = Number(lengthHeader);
  if (!Number.isSafeInteger(length) || length > MAX_BODY) throw new Error('request body exceeds configured limit');
  return reader.take(length);
}

function writeResponse(socket, status, value) {
  const reasons = { 200: 'OK', 202: 'Accepted', 400: 'Bad Request', 403: 'Forbidden', 404: 'Not Found', 405: 'Method Not Allowed', 413: 'Payload Too Large', 417: 'Expectation Failed', 500: 'Internal Server Error' };
  const body = value === null ? Buffer.alloc(0) : Buffer.from(JSON.stringify(value));
  const headers = [
    `HTTP/1.1 ${status} ${reasons[status] ?? 'Error'}`,
    'Connection: close',
    'Cache-Control: no-store',
    ...(value === null ? [] : ['Content-Type: application/json']),
    `Content-Length: ${body.length}`,
    '', ''
  ].join('\r\n');
  socket.end(body.length ? Buffer.concat([Buffer.from(headers), body]) : Buffer.from(headers));
}

export async function handleVariantB(fd, headerBlock, leftover, routeId = 0, onSocket = () => {}) {
  const socket = new net.Socket({ fd, readable: true, writable: true });
  onSocket(socket);
  socket.setNoDelay(true);
  socket.setTimeout(Number.parseInt(process.env.MCP_REQUEST_TIMEOUT ?? '30000', 10), () =>
    socket.destroy(new Error('request timeout')));
  socket.pause();
  try {
    const requestHeaders = parseRawRequestHeaders(headerBlock);
    if (requestHeaders.method !== 'POST' || requestHeaders.url !== (process.env.MCP_PATH ?? '/mcp')) {
      writeResponse(socket, requestHeaders.method === 'POST' ? 404 : 405,
        jsonRpcError(undefined, requestHeaders.method === 'POST' ? -32601 : -32600, 'Only POST /mcp is supported'));
      return;
    }
    if (headerOne(requestHeaders.headers, 'expect') !== null) {
      writeResponse(socket, 417, jsonRpcError(undefined, -32600, 'Expect: 100-continue is not supported by this demo'));
      return;
    }
    const reader = new BufferedSocketReader(socket, leftover);
    let body;
    try {
      body = JSON.parse(new TextDecoder('utf-8', { fatal: true }).decode(await readBody(reader, requestHeaders.headers)));
    } catch (error) {
      const status = /configured limit|oversized/.test(error.message) ? 413 : 400;
      writeResponse(socket, status, jsonRpcError(undefined, -32700, error.message));
      return;
    }

    const validation = validateMcpRequest({
      headers: requestHeaders.headers, request: body, routeId, allowedOrigins
    });
    if (validation.error) {
      writeResponse(socket, validation.status, validation.error);
      return;
    }
    if (body.id === undefined) {
      writeResponse(socket, 202, null);
      return;
    }
    const response = await dispatchMcp(body);
    writeResponse(socket, response.error?.code === -32601 ? 404 : 200, response);
  } catch (error) {
    try { writeResponse(socket, 400, jsonRpcError(undefined, -32700, error.message)); }
    catch { socket.destroy(); }
  }
}
