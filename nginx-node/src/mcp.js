import { MCP_VERSION } from './protocol.js';

const HEADER_MISMATCH = -32020;
const UNSUPPORTED_VERSION = -32022;
const INVALID_REQUEST = -32600;
const INVALID_PARAMS = -32602;
const METHOD_NOT_FOUND = -32601;
const META_VERSION = 'io.modelcontextprotocol/protocolVersion';
const META_CAPABILITIES = 'io.modelcontextprotocol/clientCapabilities';
const SERVER_META = {
  'io.modelcontextprotocol/serverInfo': { name: 'nginx-node-fd-demo', version: '0.2.0' }
};
const TOKEN = /^[!#$%&'*+.^_`|~0-9A-Za-z-]+$/;

export const tools = Object.freeze([{
  name: 'echo',
  description: 'Return the supplied text; region and enabled are mirrored into MCP parameter headers.',
  inputSchema: {
    type: 'object',
    properties: {
      text: { type: 'string' },
      region: { type: 'string', 'x-mcp-header': 'Region' },
      enabled: { type: 'boolean', 'x-mcp-header': 'Enabled' }
    },
    required: ['text']
  }
}]);

export const routeIds = new Map([
  ['tools/call', 1], ['resources/read', 2], ['tools/list', 3],
  ['resources/list', 4], ['server/discover', 5]
]);

const NAME_METHODS = new Set(['tools/call', 'resources/read', 'prompts/get']);
const RESOURCE_URI = 'demo://hello';

function rpcError(id, code, message, data) {
  const error = { code, message };
  if (data !== undefined) error.data = data;
  return { jsonrpc: '2.0', id: id ?? null, error };
}

export function jsonRpcError(id, code, message) {
  return rpcError(id, code, message);
}

function isObject(value) {
  return value !== null && typeof value === 'object' && !Array.isArray(value);
}

function singleHeader(headers, name) {
  const value = headers[name.toLowerCase()];
  if (Array.isArray(value)) return { value: null, duplicate: true };
  return { value: value ?? null, duplicate: false };
}

function decodeHeaderValue(value) {
  if (value.startsWith('=?base64?') && value.endsWith('?=')) {
    const encoded = value.slice(9, -2);
    if (!/^(?:[A-Za-z0-9+/]{4})*(?:[A-Za-z0-9+/]{2}==|[A-Za-z0-9+/]{3}=)?$/.test(encoded)) return { error: 'invalid Base64 sentinel' };
    const bytes = Buffer.from(encoded, 'base64');
    if (bytes.toString('base64') !== encoded) return { error: 'non-canonical Base64 sentinel' };
    try { return { value: new TextDecoder('utf-8', { fatal: true }).decode(bytes) }; }
    catch { return { error: 'Base64 sentinel is not valid UTF-8' }; }
  }
  if (value.trim() !== value || /[^\x20-\x7e\x09]/.test(value)) return { error: 'unsafe plain header value' };
  return { value };
}

function primitiveString(value, type) {
  if (type === 'string' && typeof value === 'string') return value;
  if (type === 'integer' && Number.isSafeInteger(value)) return String(value);
  if (type === 'boolean' && typeof value === 'boolean') return value ? 'true' : 'false';
  return null;
}

function collectMirrors(schema, value, output = [], names = new Set()) {
  if (!schema?.properties || !isObject(value)) return output;
  for (const [key, property] of Object.entries(schema.properties)) {
    const annotation = property?.['x-mcp-header'];
    const current = value[key];
    if (annotation !== undefined) {
      if (typeof annotation !== 'string' || !TOKEN.test(annotation)
          || !['string', 'integer', 'boolean'].includes(property.type)) throw new Error('invalid x-mcp-header annotation in tool schema');
      const header = `mcp-param-${annotation}`.toLowerCase();
      if (names.has(header)) throw new Error('duplicate x-mcp-header name in tool schema');
      names.add(header);
      output.push({ header, type: property.type, value: current });
    }
    if (property?.type === 'object') collectMirrors(property, isObject(current) ? current : {}, output, names);
  }
  return output;
}

function validateCustomHeaders(headers, request) {
  if (request.method !== 'tools/call' || request.params?.name !== 'echo') return null;
  const args = isObject(request.params.arguments) ? request.params.arguments : {};
  let mirrors;
  try { mirrors = collectMirrors(tools[0].inputSchema, args); }
  catch (error) { return { code: INVALID_PARAMS, message: error.message }; }

  for (const item of mirrors) {
    const found = singleHeader(headers, item.header);
    if (found.duplicate) return { code: HEADER_MISMATCH, message: `duplicated ${item.header}` };
    if (item.value === undefined || item.value === null) {
      if (found.value !== null) return { code: HEADER_MISMATCH, message: `${item.header} must be omitted when its body value is absent or null` };
      continue;
    }
    const expected = primitiveString(item.value, item.type);
    if (expected === null || found.value === null) return { code: HEADER_MISMATCH, message: `missing or invalid ${item.header}` };
    const decoded = decodeHeaderValue(found.value);
    if (decoded.error) return { code: HEADER_MISMATCH, message: `${item.header}: ${decoded.error}` };
    const matches = item.type === 'integer'
      ? Number.isSafeInteger(Number(decoded.value)) && Number(decoded.value) === item.value
      : decoded.value === expected;
    if (!matches) return { code: HEADER_MISMATCH, message: `${item.header} does not match request arguments` };
  }
  return null;
}

function acceptsBothTypes(value) {
  if (!value) return false;
  const quality = new Map();
  for (const part of value.split(',')) {
    const [mediaType, ...parameters] = part.trim().split(';');
    let q = 1;
    for (const parameter of parameters) {
      const field = parameter.trim();
      if (/^q\s*=/i.test(field)) {
        const match = /^q\s*=\s*(0(?:\.\d{0,3})?|1(?:\.0{0,3})?)$/i.exec(field);
        q = match ? Number(match[1]) : 0;
      }
    }
    const type = mediaType.trim().toLowerCase();
    if (type) quality.set(type, Math.max(quality.get(type) ?? 0, q));
  }
  return (quality.get('application/json') ?? 0) > 0 && (quality.get('text/event-stream') ?? 0) > 0;
}

function validateHttpHeaders(headers) {
  const accept = singleHeader(headers, 'accept');
  if (accept.duplicate || !acceptsBothTypes(accept.value)) return 'Accept must list application/json and text/event-stream with positive quality';
  const contentType = singleHeader(headers, 'content-type');
  if (contentType.duplicate || !contentType.value || !/^application\/json(?:\s*;|$)/i.test(contentType.value)) {
    return 'Content-Type must be application/json';
  }
  return null;
}

function validateOrigin(headers, allowedOrigins) {
  const origin = singleHeader(headers, 'origin');
  return !origin.duplicate && (origin.value === null || allowedOrigins.includes('*') || allowedOrigins.includes(origin.value));
}

export function validateMcpRequest({ headers, request, routeId = 0, allowedOrigins = [] }) {
  if (!isObject(request) || request.jsonrpc !== '2.0' || typeof request.method !== 'string'
      || Object.hasOwn(request, 'result') || Object.hasOwn(request, 'error')
      || (Object.hasOwn(request, 'id') && !['string', 'number'].includes(typeof request.id))) {
    return { status: 400, error: rpcError(request?.id, INVALID_REQUEST, 'Invalid JSON-RPC request') };
  }
  const id = request.id;
  const notification = id === undefined;
  const params = request.params === undefined ? {} : request.params;
  if (!isObject(params)) return { status: 400, error: rpcError(id, INVALID_PARAMS, 'params must be an object') };
  if (!validateOrigin(headers, allowedOrigins)) return { status: 403, error: rpcError(id, INVALID_REQUEST, 'Origin is not allowed') };
  const httpError = validateHttpHeaders(headers);
  if (httpError) return { status: 400, error: rpcError(id, INVALID_PARAMS, httpError) };

  // MCP-Protocol-Version is defined for every POST. Other metadata-header
  // requirements for notification POSTs are deliberately unspecified by this revision.
  const version = singleHeader(headers, 'mcp-protocol-version');
  if (version.duplicate || !version.value) return { status: 400, error: rpcError(id, HEADER_MISMATCH, 'MCP-Protocol-Version is required exactly once') };
  const meta = params._meta;
  if (!notification) {
    if (!isObject(meta) || typeof meta[META_VERSION] !== 'string' || !isObject(meta[META_CAPABILITIES])) {
      return { status: 400, error: rpcError(id, INVALID_PARAMS, 'params._meta must include protocolVersion and clientCapabilities') };
    }
    if (meta[META_VERSION] !== version.value) {
      return { status: 400, error: rpcError(id, HEADER_MISMATCH, 'MCP-Protocol-Version does not match _meta protocolVersion') };
    }
  } else if (isObject(meta) && typeof meta[META_VERSION] === 'string' && meta[META_VERSION] !== version.value) {
    return { status: 400, error: rpcError(null, HEADER_MISMATCH, 'MCP-Protocol-Version does not match notification metadata') };
  }

  if (version.value !== MCP_VERSION) {
    return { status: 400, error: rpcError(id, UNSUPPORTED_VERSION, 'Unsupported protocol version', { supported: [MCP_VERSION], requested: version.value }) };
  }
  if (notification) return { status: 202, notification: true };

  const method = singleHeader(headers, 'mcp-method');
  const name = singleHeader(headers, 'mcp-name');
  if (method.duplicate || !method.value || method.value !== request.method) {
    return { status: 400, error: rpcError(id, HEADER_MISMATCH, 'Mcp-Method is required and must match JSON-RPC method') };
  }
  if (NAME_METHODS.has(request.method)) {
    const source = request.method === 'resources/read' ? params.uri : params.name;
    if (name.duplicate || typeof source !== 'string' || name.value === null) {
      return { status: 400, error: rpcError(id, HEADER_MISMATCH, 'Mcp-Name is required exactly once for this method') };
    }
    const decoded = decodeHeaderValue(name.value);
    if (decoded.error || decoded.value !== source) {
      return { status: 400, error: rpcError(id, HEADER_MISMATCH, 'Mcp-Name does not match the request parameters') };
    }
  } else if (name.value !== null || name.duplicate) {
    return { status: 400, error: rpcError(id, HEADER_MISMATCH, 'Mcp-Name is not expected for this method') };
  }

  const customError = validateCustomHeaders(headers, request);
  if (customError) return { status: 400, error: rpcError(id, customError.code, customError.message) };
  if (routeId !== 0 && routeIds.has(request.method) && routeIds.get(request.method) !== routeId) {
    return { status: 400, error: rpcError(id, HEADER_MISMATCH, 'Nginx route id does not match Mcp-Method') };
  }
  return { status: 200, request };
}

function resultResponse(id, result) {
  return { jsonrpc: '2.0', id, result: { resultType: 'complete', _meta: SERVER_META, ...result } };
}

export function dispatchMcp(request) {
  const id = request.id;
  const params = request.params ?? {};
  switch (request.method) {
    case 'server/discover':
      return resultResponse(id, {
        supportedVersions: [MCP_VERSION],
        capabilities: { tools: { listChanged: false }, resources: { listChanged: false } },
        instructions: 'Minimal stateless demonstration server with one echo tool and one static resource.',
        ttlMs: 300_000,
        cacheScope: 'public'
      });
    case 'tools/list':
      return resultResponse(id, { tools, ttlMs: 60_000, cacheScope: 'public' });
    case 'tools/call': {
      if (params.name !== 'echo' || !isObject(params.arguments) || typeof params.arguments.text !== 'string') {
        return rpcError(id, INVALID_PARAMS, 'echo requires a string text argument');
      }
      const text = params.arguments.text;
      const region = params.arguments.region === undefined ? '' : params.arguments.region;
      const enabled = params.arguments.enabled === undefined ? false : params.arguments.enabled;
      if (typeof region !== 'string' || typeof enabled !== 'boolean') return rpcError(id, INVALID_PARAMS, 'echo expects region:string and enabled:boolean');
      return resultResponse(id, { content: [{ type: 'text', text: `${text} (region=${region || 'n/a'}, enabled=${enabled})` }] });
    }
    case 'resources/list':
      return resultResponse(id, {
        resources: [{ uri: RESOURCE_URI, name: 'hello', description: 'Static demonstration resource', mimeType: 'text/plain' }],
        ttlMs: 60_000,
        cacheScope: 'public'
      });
    case 'resources/read':
      if (params.uri !== RESOURCE_URI) return rpcError(id, INVALID_PARAMS, `Unknown resource: ${String(params.uri)}`);
      return resultResponse(id, {
        contents: [{ uri: RESOURCE_URI, mimeType: 'text/plain', text: 'Hello from the MCP descriptor handoff demo.' }],
        ttlMs: 60_000,
        cacheScope: 'public'
      });
    default:
      return rpcError(id, METHOD_NOT_FOUND, `Method not found: ${request.method}`);
  }
}
