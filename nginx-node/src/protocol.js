export const MCP_VERSION = '2026-07-28';
export const MCPFD_MAGIC = 0x4d435046;
export const MCPFD_FRAME_SIZE = 20;
export const MODE_A = 1;
export const MODE_B = 2;

export function decodeEnvelope(packet) {
  if (!Buffer.isBuffer(packet) || packet.length < MCPFD_FRAME_SIZE) {
    throw new Error('truncated MCP-FD envelope');
  }
  if (packet.readUInt32BE(0) !== MCPFD_MAGIC) throw new Error('invalid MCP-FD magic');
  const version = packet.readUInt16BE(4);
  const mode = packet.readUInt16BE(6);
  const headerLength = packet.readUInt32BE(8);
  const leftoverLength = packet.readUInt32BE(12);
  const routeId = packet.readUInt32BE(16);
  if (version !== 1 || (mode !== MODE_A && mode !== MODE_B)) {
    throw new Error('unsupported MCP-FD envelope version or mode');
  }
  const end = MCPFD_FRAME_SIZE + headerLength + leftoverLength;
  if (end !== packet.length || headerLength === 0) {
    throw new Error('invalid MCP-FD envelope lengths');
  }
  return {
    mode,
    routeId,
    headerBlock: packet.subarray(MCPFD_FRAME_SIZE, MCPFD_FRAME_SIZE + headerLength),
    leftover: packet.subarray(MCPFD_FRAME_SIZE + headerLength, end)
  };
}

export function parseRawRequestHeaders(headerBlock) {
  const end = headerBlock.indexOf('\r\n\r\n');
  if (end < 0) throw new Error('incomplete HTTP header block');
  const text = headerBlock.subarray(0, end).toString('latin1');
  const lines = text.split('\r\n');
  const requestLine = lines.shift();
  const match = /^(\S+)\s+(\S+)\s+HTTP\/(1\.[01])$/.exec(requestLine ?? '');
  if (!match) throw new Error('invalid HTTP request line');

  const headers = Object.create(null);
  const rawHeaders = [];
  for (const line of lines) {
    if (!line || /^[ \t]/.test(line)) throw new Error('obsolete folded or empty HTTP header line');
    const colon = line.indexOf(':');
    if (colon <= 0) throw new Error('malformed HTTP header');
    const name = line.slice(0, colon);
    if (!/^[!#$%&'*+.^_`|~0-9A-Za-z-]+$/.test(name)) throw new Error('invalid HTTP header name');
    const value = line.slice(colon + 1).replace(/^[\t ]+|[\t ]+$/g, '');
    const key = name.toLowerCase();
    rawHeaders.push(name, value);
    if (headers[key] === undefined) headers[key] = value;
    else if (Array.isArray(headers[key])) headers[key].push(value);
    else headers[key] = [headers[key], value];
  }
  return {
    method: match[1],
    url: match[2],
    httpVersion: match[3],
    headers,
    rawHeaders,
    bodyOffset: end + 4
  };
}

export function headerOne(headers, name) {
  const value = headers[name.toLowerCase()];
  if (Array.isArray(value)) return value.length === 1 ? value[0] : null;
  return value ?? null;
}
