#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
NODE_INCLUDE="${NODE_INCLUDE:-}"
CC="${CC:-cc}"

if [[ -z "$NODE_INCLUDE" ]]; then
  NODE_BIN="$(readlink -f "$(command -v node)")"
  NODE_ROOT="$(dirname "$(dirname "$NODE_BIN")")"
  NODE_INCLUDE="$NODE_ROOT/include/node"
fi
if [[ ! -f "$NODE_INCLUDE/node_api.h" ]]; then
  echo "Node-API headers not found at $NODE_INCLUDE/node_api.h" >&2
  echo "Install libnode-dev or set NODE_INCLUDE=/path/to/node/headers" >&2
  exit 1
fi
mkdir -p "$ROOT/native/build"
"$CC" -O3 -DNDEBUG -std=c11 -Wall -Wextra -Wpedantic -fPIC -fvisibility=hidden -shared \
  -DNODE_GYP_MODULE_NAME=ipc_reader \
  -I"$NODE_INCLUDE" -I"$ROOT/native" \
  "$ROOT/native/ipc_reader_addon.c" \
  -o "$ROOT/native/build/ipc_reader.node"
echo "Built $ROOT/native/build/ipc_reader.node"
