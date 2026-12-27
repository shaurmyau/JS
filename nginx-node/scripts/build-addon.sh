#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
NODE_INCLUDE="${NODE_INCLUDE:-/usr/include/node}"
CC="${CC:-cc}"

if [[ ! -f "$NODE_INCLUDE/node_api.h" ]]; then
  echo "Node-API headers not found at $NODE_INCLUDE/node_api.h" >&2
  echo "Install them on Ubuntu with: sudo apt install libnode-dev" >&2
  echo "Or set NODE_INCLUDE=/path/to/node/headers" >&2
  exit 1
fi
mkdir -p "$ROOT/build"
"$CC" -O3 -DNDEBUG -fPIC -fvisibility=hidden -shared \
  -DNODE_GYP_MODULE_NAME=fd_receiver \
  -I"$NODE_INCLUDE" \
  "$ROOT/native/fd_receiver.c" \
  -o "$ROOT/build/fd_receiver.node"
echo "Built $ROOT/build/fd_receiver.node"
