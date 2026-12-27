import { MCP_VERSION } from './protocol.js';

const HEADER_MISMATCH = -32020;
const UNSUPPORTED_VERSION = -32022;
const INVALID_REQUEST = -32600;
const INVALID_PARAMS = -32602;
const METHOD_NOT_FOUND = -32601;
const META_VERSION = 'io.modelcontextprotocol/protocolVersion';
const META_CAPABILITIES = 'io.modelcontextprotocol/clientCapabilities';

const tools = [
  {
    name: 'echo',
    description: 'Return the supplied text; region and enabled are mirrored to MCP parameter headers.',
    inputSchema: {
      type: 'object',
      properties: {
        text: { type: 'string' },
        region: { type: 'string', 'x-mcp-header': 'Region' },
        enabled: { type: 'boolean', 'x-mcp-header': 'Enabled' }
      },
      required: ['text']
    }
  }
];

const routeIds = new Map([
  ['tools/call', 1],
  ['resources/read', 2],
  ['prompts/get', 3],
  ['tools/list', 4],
  ['initialize', 5]
]);

function rpcError(id, code, message, data) {
  const error = { code, message };
  if (data !== undefined) error.data = data;
  return { jsonrpc: '2.0', ...(id !== undefined ? { id } : {}), error };
}

function isObject(value) {
  return value !== null && typeof value === 'object' && !Array.isArray(value);
}

function singleHeader(headers, name) {
  const value = headers[name.toLowerCase()];
  if (Array.isArray(value)) return { value: null, duplicate: true };
  return { value: value ?? null, duplicate: false };
}

function decodeSentinel(value) {
  if (!value.startsWith('=?base64?') || !value.endsWith('?=')) return value;
  const encoded = value.slice(9, -2);
  if (!/^(?:[A-Za-z0-9+/]{4})*(?:[A-Za-z0-9+/]{2}==|[A-Za-z0-9+/]{3}=)?$/.test(encoded)) {
    throw new Error('invalid Base64 sentinel');
  }
  const bytes = Buffer.from(encoded, 'base64');
  if (bytes.toString('base64') !== encoded) throw new Error('non-canonical Base64 sentinel');
  return new TextDecoder('utf-8', { fatal: true }).decode(bytes);
}

function plainHeaderValueIsSafe(value) {
  if (value.length === 0) return true;
  if (value.trim() !== value) return false;
  for (let i = 0; i < value.length; i++) {
    const code = value.charCodeAt(i);
    if (!(code === 0x20 || code === 0x09 || (code >= 0x21 && code <= 0x7e))) return false;
  }
  return !(value.startsWith('=?base64?') && value.endsWith('?='));
}

function decodeHeaderValue(headerValue) {
  let decoded;
  try { decoded = decodeSentinel(headerValue); }
  catch { return { error: 'invalid Base64 sentinel' }; }
  if (!plainHeaderValueIsSafe(headerValue) && decoded === headerValue) {
    return { error: 'unsafe value must use the Base64 sentinel encoding' };
  }
  return { value: decoded };
}

function primitiveString(value, type) {
  if (type === 'string' && typeof value === 'string') return value;
  if (type === 'integer' && Number.isSafeInteger(value)) return String(value);
  if (type === 'boolean' && typeof value === 'boolean') return value ? 'true' : 'false';
  return null;
}

function mirroredProperties(schema, args, prefix = '', output = []) {
  if (!schema?.properties || !isObject(args)) return output;
  for (const [property, childSchema] of Object.entries(schema.properties)) {
    const value = args[property];
    if (typeof childSchema?.['x-mcp-header'] === 'string') {
      output.push({
        header: `mcp-param-${childSchema['x-mcp-header']}`.toLowerCase(),
        type: childSchema.type,
        value: value === undefined || value === null ? null : primitiveString(value, childSchema.type)
      });
    }
    if (childSchema?.type === 'object') {
      mirroredProperties(childSchema, isObject(value) ? value : {}, `${prefix}${property}.`, output);
    }
  }
  return output;
}

function validateCustomHeaders(headers, request) {
  if (request.method !== 'tools/call' || request.params?.name !== 'echo') return null;
  const tool = tools.find(item => item.name === request.params.name);
  const args = isObject(request.params.arguments) ? request.params.arguments : {};
  for (const item of mirroredProperties(tool.inputSchema, args)) {
    const found = singleHeader(headers, item.header);
    if (found.duplicate) return `duplicated ${item.header}`;
    if (item.value === null) {
      if (found.value !== null) return `${item.header} must be omitted when its body parameter is absent or null`;
      continue;
    }
    if (item.value === null || found.value === null) return `missing or invalid ${item.header}`;
    const decoded = decodeHeaderValue(found.value);
    if (decoded.error) return `${item.header}: ${decoded.error}`;
    const matches = item.type === 'integer'
      ? /^-?(?:0|[1-9][0-9]*)(?:\.0+)?$/.test(decoded.value)
        && Number(decoded.value) === Number(item.value)
      : decoded.value === item.value;
    if (!matches) return `${item.header} does not match request arguments`;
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
      const trimmed = parameter.trim();
      if (/^q\s*=/i.test(trimmed)) {
        const match = /^q\s*=\s*(0(?:\.\d{0,3})?|1(?:\.0{0,3})?)$/i.exec(trimmed);
        q = match ? Number(match[1]) : 0;
      }
    }
    const type = mediaType.trim().toLowerCase();
    if (type) quality.set(type, Math.max(quality.get(type) ?? 0, q));
  }
  return (quality.get('application/json') ?? 0) > 0
    && (quality.get('text/event-stream') ?? 0) > 0;
}

function validateOrigin(headers, allowedOrigins) {
  const origin = singleHeader(headers, 'origin');
  if (origin.duplicate) return false;
  return origin.value === null || allowedOrigins.includes('*') || allowedOrigins.includes(origin.value);
}

function validateHttpHeaders(headers) {
  const accept = singleHeader(headers, 'accept');
  if (accept.duplicate || !acceptsBothTypes(accept.value)) {
    return 'Accept must include application/json and text/event-stream';
  }
  const contentType = singleHeader(headers, 'content-type');
  if (contentType.duplicate || !contentType.value
      || !/^application\/json(?:\s*;|$)/i.test(contentType.value)) {
    return 'Content-Type must be application/json';
  }
  return null;
}

export function validateMcpRequest({ headers, request, routeId = 0, allowedOrigins = [] }) {
  if (!isObject(request) || request.jsonrpc !== '2.0' || typeof request.method !== 'string'
      || (Object.hasOwn(request, 'id') && request.id !== null
        && !['string', 'number'].includes(typeof request.id))) {
    return { status: 400, error: rpcError(request?.id, INVALID_REQUEST, 'Invalid JSON-RPC message') };
  }
  const id = request.id;
  const params = request.params === undefined ? {} : request.params;
  if (!isObject(params)) {
    return { status: 400, error: rpcError(id, INVALID_PARAMS, 'params must be an object') };
  }

  if (!validateOrigin(headers, allowedOrigins)) {
    return { status: 403, error: rpcError(id, INVALID_REQUEST, 'Origin is not allowed') };
  }
  const httpHeaderError = validateHttpHeaders(headers);
  if (httpHeaderError) return { status: 400, error: rpcError(id, INVALID_PARAMS, httpHeaderError) };

  // 2026-07-28 defines no client-to-server notification methods for Streamable HTTP.
  // The transport still permits a notification POST; metadata-header requirements are
  // intentionally not imposed because the revision leaves them undefined for notifications.
  if (id === undefined) return { status: 202, notification: true };

  const version = singleHeader(headers, 'mcp-protocol-version');
  const method = singleHeader(headers, 'mcp-method');
  const name = singleHeader(headers, 'mcp-name');
  if (version.duplicate || method.duplicate || name.duplicate || !version.value || !method.value) {
    return { status: 400, error: rpcError(id, HEADER_MISMATCH, 'Required MCP request headers are missing or duplicated') };
  }
  if (version.value !== MCP_VERSION) {
    return {
      status: 400,
      error: rpcError(id, UNSUPPORTED_VERSION, 'Unsupported protocol version', {
        supported: [MCP_VERSION], requested: version.value
      })
    };
  }
  if (method.value !== request.method) {
    return { status: 400, error: rpcError(id, HEADER_MISMATCH, 'Mcp-Method does not match JSON-RPC method') };
  }

  const meta = params._meta;
  if (!isObject(meta)
      || typeof meta[META_VERSION] !== 'string'
      || !isObject(meta[META_CAPABILITIES])) {
    return { status: 400, error: rpcError(id, INVALID_PARAMS, 'params._meta must include protocolVersion and clientCapabilities') };
  }
  if (meta[META_VERSION] !== version.value) {
    return { status: 400, error: rpcError(id, HEADER_MISMATCH, 'MCP-Protocol-Version does not match _meta protocolVersion') };
  }

  const nameMethod = request.method === 'tools/call'
    || request.method === 'resources/read' || request.method === 'prompts/get';
  const sourceName = request.method === 'resources/read' ? params.uri : params.name;
  if (nameMethod) {
    if (typeof sourceName !== 'string' || name.value === null) {
      return { status: 400, error: rpcError(id, HEADER_MISMATCH, 'Mcp-Name is required for this method') };
    }
    const decoded = decodeHeaderValue(name.value);
    if (decoded.error || decoded.value !== sourceName) {
      return { status: 400, error: rpcError(id, HEADER_MISMATCH, 'Mcp-Name does not match request params or is incorrectly encoded') };
    }
  } else if (name.value !== null) {
    return { status: 400, error: rpcError(id, HEADER_MISMATCH, 'Mcp-Name is not expected for this method') };
  }

  const customError = validateCustomHeaders(headers, request);
  if (customError) return { status: 400, error: rpcError(id, HEADER_MISMATCH, customError) };

  if (routeId !== 0 && routeIds.has(request.method) && routeIds.get(request.method) !== routeId) {
    return { status: 400, error: rpcError(id, HEADER_MISMATCH, 'Nginx route id does not match Mcp-Method') };
  }
  return { status: 200, request };
}

export async function dispatchMcp(request) {
  const id = request.id;
  const params = request.params ?? {};
  switch (request.method) {
    case 'initialize':
      return {
        jsonrpc: '2.0', id,
        result: {
          protocolVersion: MCP_VERSION,
          capabilities: { tools: { listChanged: false }, resources: { listChanged: false }, prompts: { listChanged: false } },
          serverInfo: { name: 'nginx-node-mcp-fd', version: '0.1.0' }
        }
      };
    case 'tools/list':
      return { jsonrpc: '2.0', id, result: { tools } };
    case 'tools/call': {
      if (params.name !== 'echo' || !isObject(params.arguments)) {
        return rpcError(id, INVALID_PARAMS, 'Unknown tool or invalid arguments');
      }
      const { text = '', region = '', enabled = false } = params.arguments;
      if (typeof text !== 'string' || typeof region !== 'string' || typeof enabled !== 'boolean') {
        return rpcError(id, INVALID_PARAMS, 'echo expects text/region strings and enabled boolean');
      }
      return { jsonrpc: '2.0', id, result: { content: [{ type: 'text', text: `${text} (region=${region || 'n/a'}, enabled=${enabled})` }] } };
    }
    case 'resources/read':
      return { jsonrpc: '2.0', id, result: { contents: [{ uri: params.uri, mimeType: 'text/plain', text: `Demo resource: ${params.uri}` }] } };
    case 'prompts/get':
      return { jsonrpc: '2.0', id, result: { description: 'Demo prompt', messages: [{ role: 'user', content: { type: 'text', text: `Prompt: ${params.name}` } }] } };
    case 'ping':
      return { jsonrpc: '2.0', id, result: {} };
    default:
      return rpcError(id, METHOD_NOT_FOUND, `Method not found: ${request.method}`);
  }
}

export function jsonRpcError(id, code, message) {
  return rpcError(id, code, message);
}
