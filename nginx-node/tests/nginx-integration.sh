#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
NGINX_BIN="${NGINX_BIN:-}"
[[ -x "$NGINX_BIN" ]] || { echo "Set NGINX_BIN to the binary built with this module." >&2; exit 1; }
[[ -f "$ROOT/build/ngx_http_mcp_fd_module.so" ]] || { echo "Build the module first: npm run build:nginx" >&2; exit 1; }
[[ -f "$ROOT/build/fd_receiver.node" ]] || { echo "Build the N-API addon first: npm run build:addon" >&2; exit 1; }
command -v curl >/dev/null 2>&1 || { echo "curl is required." >&2; exit 1; }

TMP="$(mktemp -d)"
mkdir -p "$TMP/logs"
PORT="$(python3 -c 'import socket;s=socket.socket();s.bind(("127.0.0.1",0));print(s.getsockname()[1]);s.close()')"
NODE_PID=""
NGINX_PID=""
cleanup() {
  [[ -n "$NGINX_PID" ]] && kill "$NGINX_PID" 2>/dev/null || true
  [[ -n "$NODE_PID" ]] && kill "$NODE_PID" 2>/dev/null || true
  [[ -n "$NGINX_PID" ]] && wait "$NGINX_PID" 2>/dev/null || true
  [[ -n "$NODE_PID" ]] && wait "$NODE_PID" 2>/dev/null || true
  rm -rf "$TMP"
}
trap cleanup EXIT

for mode in a b; do
  SOCKET="$TMP/receiver-$mode.sock"
  MCP_FD_SOCKET="$SOCKET" node "$ROOT/src/main.js" >"$TMP/node-$mode.log" 2>&1 &
  NODE_PID=$!
  for _ in $(seq 1 100); do
    [[ -S "$SOCKET" ]] && break
    kill -0 "$NODE_PID" 2>/dev/null || { cat "$TMP/node-$mode.log"; exit 1; }
    sleep 0.02
  done
  [[ -S "$SOCKET" ]] || { echo "Node receiver did not start"; exit 1; }

  cat >"$TMP/nginx-$mode.conf" <<EOF
load_module $ROOT/build/ngx_http_mcp_fd_module.so;
daemon off;
master_process off;
pid $TMP/nginx-$mode.pid;
error_log stderr info;
events { worker_connections 128; }
http {
  access_log off;
  server {
    listen 127.0.0.1:$PORT;
    location = /mcp {
      mcp_fd_pass unix:$SOCKET;
      mcp_fd_variant $mode;
      mcp_fd_route_method tools/call 1;
      mcp_fd_route_method resources/read 2;
      mcp_fd_route_method tools/list 3;
      mcp_fd_route_method resources/list 4;
      mcp_fd_route_method server/discover 5;
    }
    location / { return 404; }
  }
}
EOF

  "$NGINX_BIN" -t -p "$TMP/" -c "$TMP/nginx-$mode.conf" >/dev/null
  "$NGINX_BIN" -p "$TMP/" -c "$TMP/nginx-$mode.conf" >"$TMP/nginx-$mode.log" 2>&1 &
  NGINX_PID=$!

  READY=0
  for _ in $(seq 1 100); do
    CODE="$(curl -sS -o /dev/null -w '%{http_code}' --max-time 0.2 "http://127.0.0.1:$PORT/not-mcp" 2>/dev/null || true)"
    if [[ -n "$CODE" && "$CODE" != "000" ]]; then READY=1; break; fi
    kill -0 "$NGINX_PID" 2>/dev/null || { cat "$TMP/nginx-$mode.log"; cat "$TMP/node-$mode.log"; exit 1; }
    sleep 0.02
  done
  [[ "$READY" -eq 1 ]] || { echo "Nginx did not start"; cat "$TMP/nginx-$mode.log"; exit 1; }

  for request_no in 1 2; do
    BODY="{\"jsonrpc\":\"2.0\",\"id\":$request_no,\"method\":\"tools/call\",\"params\":{\"name\":\"echo\",\"arguments\":{\"text\":\"nginx-$mode-$request_no\",\"region\":\"eu-west\"},\"_meta\":{\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\",\"io.modelcontextprotocol/clientCapabilities\":{}}}}"
    RESPONSE="$(curl --http1.1 -sS --max-time 5 "http://127.0.0.1:$PORT/mcp" \
      -H 'Content-Type: application/json' \
      -H 'Accept: application/json, text/event-stream' \
      -H 'MCP-Protocol-Version: 2026-07-28' \
      -H 'Mcp-Method: tools/call' \
      -H 'Mcp-Name: echo' \
      -H 'Mcp-Param-Region: eu-west' \
      --data-binary "$BODY" -v 2>"$TMP/curl-$mode-$request_no.log")" || {
        echo "Nginx variant $mode request $request_no failed" >&2
        cat "$TMP/curl-$mode-$request_no.log" "$TMP/nginx-$mode.log" "$TMP/node-$mode.log" >&2
        exit 1
      }
    [[ "$RESPONSE" == *"nginx-$mode-$request_no (region=eu-west, enabled=false)"* ]] || {
      echo "Nginx variant $mode returned an unexpected response: $RESPONSE" >&2
      cat "$TMP/curl-$mode-$request_no.log" "$TMP/nginx-$mode.log" "$TMP/node-$mode.log" >&2
      exit 1
    }
  done
  echo "real Nginx → Node variant $mode (two requests per worker channel): PASS"

  kill "$NGINX_PID" 2>/dev/null || true
  wait "$NGINX_PID" 2>/dev/null || true
  NGINX_PID=""
  kill "$NODE_PID" 2>/dev/null || true
  wait "$NODE_PID" 2>/dev/null || true
  NODE_PID=""
  sleep 0.05
done
