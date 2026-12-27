import test from 'node:test';
import assert from 'node:assert/strict';
import { validateMcpRequest, dispatchMcp } from '../src/mcp.js';

function makeRequest(overrides = {}) {
  return {
    jsonrpc: '2.0', id: 7, method: 'tools/call',
    params: {
      name: 'echo', arguments: { text: 'hello', region: 'eu-west' },
      _meta: {
        'io.modelcontextprotocol/protocolVersion': '2026-07-28',
        'io.modelcontextprotocol/clientCapabilities': {},
        'io.modelcontextprotocol/clientInfo': { name: 'test', version: '1' }
      }
    },
    ...overrides
  };
}

function makeHeaders(overrides = {}) {
  return {
    'mcp-protocol-version': '2026-07-28',
    'mcp-method': 'tools/call',
    'mcp-name': 'echo',
    'mcp-param-region': 'eu-west',
    accept: 'application/json, text/event-stream',
    'content-type': 'application/json',
    ...overrides
  };
}

test('accepts a matching MCP 2026-07-28 request', () => {
  const result = validateMcpRequest({ headers: makeHeaders(), request: makeRequest(), routeId: 1 });
  assert.equal(result.status, 200);
  assert.equal(result.error, undefined);
});

test('rejects body/header method and _meta version mismatches with -32020', () => {
  const method = validateMcpRequest({ headers: makeHeaders({ 'mcp-method': 'resources/read' }), request: makeRequest() });
  assert.equal(method.error.error.code, -32020);
  const request = makeRequest();
  request.params._meta['io.modelcontextprotocol/protocolVersion'] = '2025-11-25';
  const version = validateMcpRequest({ headers: makeHeaders(), request });
  assert.equal(version.error.error.code, -32020);
});

test('reports unsupported protocol versions as -32022', () => {
  const result = validateMcpRequest({ headers: makeHeaders({ 'mcp-protocol-version': '1900-01-01' }), request: makeRequest() });
  assert.equal(result.error.error.code, -32022);
  assert.deepEqual(result.error.error.data.supported, ['2026-07-28']);
});

test('validates Base64 sentinel custom mirrored values', () => {
  const request = makeRequest();
  request.params.arguments.region = 'Hello, 世界';
  const headers = makeHeaders({ 'mcp-param-region': '=?base64?SGVsbG8sIOS4lueVjA==?=' });
  assert.equal(validateMcpRequest({ headers, request }).status, 200);
  headers['mcp-param-region'] = 'wrong';
  assert.equal(validateMcpRequest({ headers, request }).error.error.code, -32020);
});

test('requires known x-mcp-header values and rejects headers for absent arguments', () => {
  const request = makeRequest();
  const headers = makeHeaders();
  delete headers['mcp-param-region'];
  assert.equal(validateMcpRequest({ headers, request }).error.error.code, -32020);

  delete request.params.arguments.region;
  headers['mcp-param-region'] = 'eu-west';
  assert.equal(validateMcpRequest({ headers, request }).error.error.code, -32020);
});

test('encodes an unsafe Mcp-Name using the specification sentinel', () => {
  const request = makeRequest();
  request.params.name = 'данные';
  const headers = makeHeaders({ 'mcp-name': '=?base64?0LTQsNC90L3Ri9C1?=' });
  assert.equal(validateMcpRequest({ headers, request }).status, 200);
});

test('accepts transport notifications without request-only metadata headers', () => {
  const request = { jsonrpc: '2.0', method: 'notifications/example' };
  const headers = {
    accept: 'application/json, text/event-stream',
    'content-type': 'application/json'
  };
  assert.equal(validateMcpRequest({ headers, request }).status, 202);
});

test('dispatches the demo echo tool and initialize method', async () => {
  const response = await dispatchMcp(makeRequest());
  assert.equal(response.result.content[0].text, 'hello (region=eu-west, enabled=false)');
  const initialized = await dispatchMcp({ id: 8, method: 'initialize', params: {} });
  assert.equal(initialized.result.protocolVersion, '2026-07-28');
});

test('requires both response media types to have a positive Accept quality', () => {
  const rejected = validateMcpRequest({
    headers: makeHeaders({ accept: 'application/json, text/event-stream;q=0' }),
    request: makeRequest()
  });
  assert.equal(rejected.status, 400);
  assert.match(rejected.error.error.message, /Accept/);

  const accepted = validateMcpRequest({
    headers: makeHeaders({ accept: 'application/json;q=0.8, text/event-stream;q=0.4' }),
    request: makeRequest()
  });
  assert.equal(accepted.status, 200);
});
