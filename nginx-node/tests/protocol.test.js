import test from 'node:test';
import assert from 'node:assert/strict';
import { decodeEnvelope, parseRawRequestHeaders, MODE_A, MODE_B, MCPFD_MAGIC } from '../src/protocol.js';

function packet(mode, header, leftover = Buffer.alloc(0), routeId = 0) {
  const frame = Buffer.alloc(20);
  frame.writeUInt32BE(MCPFD_MAGIC, 0);
  frame.writeUInt16BE(1, 4);
  frame.writeUInt16BE(mode, 6);
  frame.writeUInt32BE(header.length, 8);
  frame.writeUInt32BE(leftover.length, 12);
  frame.writeUInt32BE(routeId, 16);
  return Buffer.concat([frame, header, leftover]);
}

test('decodes an A/B transfer envelope and preserves body leftover', () => {
  const header = Buffer.from('POST /mcp HTTP/1.1\r\nHost: localhost\r\n\r\n');
  const body = Buffer.from('{"x":1}');
  for (const mode of [MODE_A, MODE_B]) {
    const decoded = decodeEnvelope(packet(mode, header, body, 1));
    assert.equal(decoded.mode, mode);
    assert.equal(decoded.routeId, 1);
    assert.deepEqual(decoded.headerBlock, header);
    assert.deepEqual(decoded.leftover, body);
  }
});

test('rejects malformed length and magic', () => {
  const header = Buffer.from('x');
  const raw = packet(MODE_A, header);
  raw[0] = 0;
  assert.throws(() => decodeEnvelope(raw), /magic/);
  const invalid = packet(MODE_A, header);
  invalid.writeUInt32BE(999, 8);
  assert.throws(() => decodeEnvelope(invalid), /lengths/);
});

test('parses request line and case-insensitive header names', () => {
  const parsed = parseRawRequestHeaders(Buffer.from(
    'POST /mcp HTTP/1.1\r\nMCP-Protocol-Version: 2026-07-28\r\nHost: localhost\r\n\r\n'
  ));
  assert.equal(parsed.method, 'POST');
  assert.equal(parsed.url, '/mcp');
  assert.equal(parsed.headers['mcp-protocol-version'], '2026-07-28');
  assert.equal(parsed.bodyOffset, 73);
});
