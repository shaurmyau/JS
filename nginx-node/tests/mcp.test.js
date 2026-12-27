import test from 'node:test';
import assert from 'node:assert/strict';
import { validateMcpRequest, dispatchMcp, tools } from '../src/mcp.js';

function makeRequest(method = 'tools/call', params = {}) {
  return {
    jsonrpc: '2.0',
    id: 'test-1',
    method,
    params: {
      ...params,
      _meta: {
        'io.modelcontextprotocol/protocolVersion': '2026-07-28',
        'io.modelcontextprotocol/clientCapabilities': {}
      }
    }
  };
}

function makeHeaders(method = 'tools/call', extra = {}) {
  return {
    'mcp-protocol-version': '2026-07-28',
    'mcp-method': method,
    accept: 'application/json, text/event-stream',
    'content-type': 'application/json',
    ...(method === 'tools/call' ? { 'mcp-name': 'echo', 'mcp-param-region': 'eu-west' } : {}),
    ...extra
  };
}

test('accepts a matching tools/call request', () => {
  const request = makeRequest('tools/call', { name: 'echo', arguments: { text: 'hello', region: 'eu-west' } });
  assert.equal(validateMcpRequest({ headers: makeHeaders(), request, routeId: 1 }).status, 200);
});

test('rejects missing and mismatched mandatory headers with HeaderMismatch', () => {
  const request = makeRequest('tools/call', { name: 'echo', arguments: { text: 'hello', region: 'eu-west' } });
  for (const extra of [{ 'mcp-method': undefined }, { 'mcp-protocol-version': undefined }, { 'mcp-method': 'resources/read' }]) {
    const result = validateMcpRequest({ headers: makeHeaders('tools/call', extra), request });
    assert.equal(result.status, 400);
    assert.equal(result.error.error.code, -32020);
  }
});

test('checks metadata mismatch before unsupported versions', () => {
  const mismatched = makeRequest('tools/call', { name: 'echo', arguments: { text: 'hello', region: 'eu-west' } });
  mismatched.params._meta['io.modelcontextprotocol/protocolVersion'] = '2025-11-25';
  assert.equal(validateMcpRequest({ headers: makeHeaders(), request: mismatched }).error.error.code, -32020);

  const unsupported = makeRequest('tools/call', { name: 'echo', arguments: { text: 'hello', region: 'eu-west' } });
  unsupported.params._meta['io.modelcontextprotocol/protocolVersion'] = '1900-01-01';
  const result = validateMcpRequest({
    headers: makeHeaders('tools/call', { 'mcp-protocol-version': '1900-01-01' }), request: unsupported
  });
  assert.equal(result.error.error.code, -32022);
  assert.deepEqual(result.error.error.data.supported, ['2026-07-28']);
});

test('requires a protocol version on notification POSTs but no request-only metadata', () => {
  const notification = { jsonrpc: '2.0', method: 'notifications/custom' };
  const withoutVersion = {
    accept: 'application/json, text/event-stream',
    'content-type': 'application/json'
  };
  assert.equal(validateMcpRequest({ headers: withoutVersion, request: notification }).error.error.code, -32020);
  const withVersion = { ...withoutVersion, 'mcp-protocol-version': '2026-07-28' };
  assert.deepEqual(validateMcpRequest({ headers: withVersion, request: notification }), { status: 202, notification: true });
});

test('validates Base64 sentinel values, including non-ASCII and sentinel literals', () => {
  const request = makeRequest('tools/call', { name: 'echo', arguments: { text: 'hello', region: 'Hello, 世界' } });
  const encoded = makeHeaders('tools/call', { 'mcp-param-region': '=?base64?SGVsbG8sIOS4lueVjA==?=' });
  assert.equal(validateMcpRequest({ headers: encoded, request }).status, 200);
  encoded['mcp-param-region'] = ' padded ';
  assert.equal(validateMcpRequest({ headers: encoded, request }).error.error.code, -32020);
});

test('validates optional x-mcp-header fields and rejects absent-value headers', () => {
  const withRegion = makeRequest('tools/call', { name: 'echo', arguments: { text: 'hello', region: 'eu-west' } });
  assert.equal(validateMcpRequest({ headers: makeHeaders(), request: withRegion }).status, 200);

  const withoutRegion = makeRequest('tools/call', { name: 'echo', arguments: { text: 'hello' } });
  assert.equal(validateMcpRequest({
    headers: makeHeaders('tools/call', { 'mcp-param-region': undefined }), request: withoutRegion
  }).status, 200);
  assert.equal(validateMcpRequest({ headers: makeHeaders(), request: withoutRegion }).error.error.code, -32020);
});

test('validates a boolean mirrored parameter', () => {
  const request = makeRequest('tools/call', { name: 'echo', arguments: { text: 'hello', region: 'eu-west', enabled: true } });
  assert.equal(validateMcpRequest({
    headers: makeHeaders('tools/call', { 'mcp-param-enabled': 'true' }), request
  }).status, 200);
});

test('rejects duplicate name headers and Origin mismatches', () => {
  const request = makeRequest('tools/call', { name: 'echo', arguments: { text: 'hello', region: 'eu-west' } });
  assert.equal(validateMcpRequest({
    headers: makeHeaders('tools/call', { 'mcp-name': ['echo', 'echo'] }), request
  }).error.error.code, -32020);
  assert.equal(validateMcpRequest({
    headers: makeHeaders('tools/call', { origin: 'https://evil.example' }), request
  }).status, 403);
});

test('requires positive Accept quality for both supported response types', () => {
  const request = makeRequest('tools/call', { name: 'echo', arguments: { text: 'hello', region: 'eu-west' } });
  assert.equal(validateMcpRequest({
    headers: makeHeaders('tools/call', { accept: 'application/json, text/event-stream;q=0' }), request
  }).status, 400);
});

test('implements server/discover and cacheable list/read results', () => {
  const discovery = dispatchMcp(makeRequest('server/discover'));
  assert.equal(discovery.result.resultType, 'complete');
  assert.deepEqual(discovery.result.supportedVersions, ['2026-07-28']);
  assert.ok(discovery.result._meta['io.modelcontextprotocol/serverInfo']);
  assert.ok(discovery.result.ttlMs > 0);
  assert.equal(discovery.result.cacheScope, 'public');

  for (const method of ['tools/list', 'resources/list', 'resources/read']) {
    const params = method === 'resources/read' ? { uri: 'demo://hello' } : {};
    const response = dispatchMcp(makeRequest(method, params));
    assert.equal(response.result.resultType, 'complete');
    assert.ok(response.result.ttlMs > 0);
    assert.ok(response.result.cacheScope);
    assert.ok(response.result._meta['io.modelcontextprotocol/serverInfo']);
  }
  assert.equal(dispatchMcp(makeRequest('tools/list')).result.tools[0].name, tools[0].name);
});

test('removes pre-2026 initialize and ping methods', () => {
  assert.equal(dispatchMcp(makeRequest('initialize')).error.code, -32601);
  assert.equal(dispatchMcp(makeRequest('ping')).error.code, -32601);
});

test('unknown resource is Invalid Params; unknown RPC method is Method not found', () => {
  assert.equal(dispatchMcp(makeRequest('resources/read', { uri: 'missing://resource' })).error.code, -32602);
  assert.equal(dispatchMcp(makeRequest('does/not-exist')).error.code, -32601);
});
