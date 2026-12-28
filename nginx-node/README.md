# Nginx → Node.js MCP descriptor handoff

A Linux demonstration of an Nginx HTTP module that inspects the parsed **request headers only**, chooses a route from `Mcp-Method`, and passes the accepted TCP socket to an independent Node.js process with `SCM_RIGHTS` over a Unix `SOCK_SEQPACKET` channel.

Two Node-side receive strategies are implemented:

- **A — HTTP parser reconstruction.** The original raw header block and any body bytes already read by Nginx are pushed back into Node's HTTP socket stream. Node's HTTP parser then consumes headers and body as one stream.
- **B — header payload (preferred).** Node parses the header block separately. Only the preread body `leftover` plus future bytes read from the received TCP descriptor are used to reconstruct the body. The built-in HTTP parser is bypassed.

The worker keeps one persistent Unix channel for the configured socket path; use one `mcp_fd_pass` path per Nginx worker in this compact sample. The Nginx module never calls an Nginx request-body reader and never forwards the body through the Unix control socket. Only the raw header block and already-preread bytes are carried in the `SOCK_SEQPACKET` payload; the TCP descriptor refers to the same client connection.

## Requirements (Ubuntu)

- Ubuntu 24.04+ (or a recent Linux with Unix `SCM_RIGHTS`, epoll and Nginx).
- Node.js **22.16+** and matching Node headers for the N-API addon.
- GCC, make, Python 3 for smoke tests.
- Nginx source and build dependencies matching the installed Nginx binary for the dynamic module.

Install common packages:

```bash
sudo apt update
sudo apt install -y build-essential python3 nginx curl libpcre2-dev zlib1g-dev libssl-dev
```

Install Node.js 22.16+ using your preferred source. When using nvm, build the N-API addon with:

```bash
cd nginx-node
NODE_INCLUDE="$(dirname "$(dirname "$(readlink -f "$(command -v node)")")")/include/node" \
  npm run build:addon
```

If Node was installed from Ubuntu packages, `NODE_INCLUDE=/usr/include/node` may be sufficient.

## Build the Nginx module

The module must be built against the same Nginx source release and compatible configure arguments as the running Nginx binary. Do **not** load a module compiled against an unrelated Nginx build.

Default build downloads the upstream source matching `nginx -v`:

```bash
npm run build:nginx
```

For a distro-patched or custom Nginx build, use a matching source tree and pass the configure arguments required by that build. The environment-string form is convenient for arguments without embedded spaces:

```bash
NGINX_SOURCE_DIR=/path/to/matching/nginx-source \
NGINX_CONFIGURE_ARGS='--with-compat --with-http_ssl_module --with-http_v2_module' \
  npm run build:nginx
```

For exact arguments containing spaces (for example `--with-cc-opt=...`), write one complete configure argument per line in a text file and pass `NGINX_CONFIGURE_ARGS_FILE=/path/to/nginx-configure-args.txt`. Compare the target machine's `nginx -V` output and the matching package source before building. The script also accepts `NGINX_VERSION`, `BUILD_DIR` and `DEST`.

## Run

The Nginx worker and Node receiver must be able to access the Unix socket. The addon creates that socket with mode `0600`; the simplest secure setup is to run the receiver as the same user as the Nginx worker (commonly `www-data`). Create a private runtime directory owned by that user:

```bash
sudo install -d -o www-data -g www-data -m 0750 /run/mcp-fd
sudo -u www-data env MCP_FD_SOCKET=/run/mcp-fd/receiver.sock \
  node "$PWD/src/main.js"
```

In another terminal, copy `nginx/mcp-fd.conf` into your Nginx configuration (or adapt its `load_module` directive at the top level and its `http` block to your existing configuration). Change the socket path to `/run/mcp-fd/receiver.sock`, verify route IDs, then:

```bash
sudo nginx -t
sudo systemctl reload nginx
```

The example binds to `127.0.0.1:8080`. It intentionally does not expose a public listener by default. Install the built `.so` into the directory used by your Nginx `load_module` path (Ubuntu packages commonly use `/usr/lib/nginx/modules`):

```bash
sudo install -m 0644 build/ngx_http_mcp_fd_module.so /usr/lib/nginx/modules/
```

The sample `load_module modules/ngx_http_mcp_fd_module.so;` assumes that module directory is configured in Nginx's prefix/modules path; use an absolute path when yours differs.

### Example request

```bash
curl --http1.1 -i http://127.0.0.1:8080/mcp \
  -H 'Content-Type: application/json' \
  -H 'Accept: application/json, text/event-stream' \
  -H 'MCP-Protocol-Version: 2026-07-28' \
  -H 'Mcp-Method: tools/call' \
  -H 'Mcp-Name: echo' \
  -H 'Mcp-Param-Region: eu-west' \
  --data '{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"echo","arguments":{"text":"hello","region":"eu-west"},"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28","io.modelcontextprotocol/clientCapabilities":{}}}}'
```

For `tools/call`, `resources/read` and `prompts/get`, `Mcp-Name` mirrors `params.name` (or `params.uri` for `resources/read`). For the example `echo` tool, `Mcp-Param-Region` and `Mcp-Param-Enabled` mirror the corresponding tool arguments as described by its `x-mcp-header` schema. The implementation validates required/missing headers, duplicate headers, values and Base64 sentinel encoding.

`MCP_ALLOWED_ORIGINS` is a comma-separated exact allowlist. Requests without `Origin` are accepted; requests containing an Origin are rejected unless it is explicitly allowed (or `*` is configured). This is intentional for local/DNS-rebinding safety. Other useful environment variables:

- `MCP_FD_SOCKET` — Unix socket path (default `/tmp/mcp-fd.sock`).
- `MCP_PATH` — HTTP path (default `/mcp`).
- `MCP_MAX_BODY` — body-size limit in bytes (default 1 MiB).
- `MCP_REQUEST_TIMEOUT` — B-mode socket timeout in ms (default 30000).
- `MCP_ALLOWED_ORIGINS` — comma-separated allowlist.

## Tests

```bash
npm test
npm run build:addon
npm run test:handoff
NGINX_BIN=/path/to/matching/nginx npm run test:nginx
```

- `test:handoff` transfers two real TCP descriptors over one persistent Unix `SOCK_SEQPACKET` channel for each A/B mode. It checks packet boundaries, preread body bytes and complete responses.
- `test:nginx` starts the built Nginx binary with this dynamic module, sends two HTTP requests through the same worker channel, and checks the response for both A and B. Build the module and Nginx binary from a compatible source/configuration before running it.

## Scope and limitations

- This is a compact **reference/demo endpoint**, not a complete MCP server. It implements `server/discover`, `tools/list`, one `tools/call` tool (`echo`), `resources/list` and `resources/read`. The 2026-07-28 `initialize` handshake and `ping` method are intentionally absent.
- It validates `MCP-Protocol-Version` on every POST, the request `Mcp-Method` and applicable `Mcp-Name`, request `params._meta`, supported `Accept` values, Origin allowlisting and the demo tool's `x-mcp-header` mirrors. Accepted notification POSTs receive `202` with no body; the revision does not define their request-only mirror-header requirements.
- Responses are JSON only. SSE responses, `subscriptions/listen`, authentication and long-running task support are outside this demonstration.
- The transport accepts plain HTTP/1.0 and HTTP/1.1 only. HTTP/2 is rejected because a multiplexed HTTP/2 stream cannot be transferred as a standalone TCP descriptor.
- TLS is rejected: after Nginx terminates TLS, the handed-off raw TCP descriptor contains encrypted TLS records rather than the decoded HTTP stream.
- Variant A uses Node's private `socket._handle._consumed` switch to replay the original bytes into the HTTP parser. This is version-sensitive; variant B avoids that private API and is preferred.
- Variant B requires `Content-Length` or `Transfer-Encoding: chunked`, rejects `Expect: 100-continue` and ambiguous framing, and enforces `MCP_MAX_BODY`.
- Nginx builds a canonical header block from the parsed request metadata and passes it with bytes already prefetched into the body buffer. Further body bytes remain on the handed-off client TCP socket. The Node addon uses `MSG_PEEK | MSG_TRUNC` to size the next seqpacket message and receives exactly one SCM_RIGHTS descriptor.

## Specification

The request-header rules are based on the [MCP Streamable HTTP specification, revision 2026-07-28](https://modelcontextprotocol.org/specification/2026-07-28/basic/transports/streamable-http). The supported RPC surface is intentionally smaller than the full specification.
