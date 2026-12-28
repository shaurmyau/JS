#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT/.nginx-build}"
DEST="${DEST:-$ROOT/build}"
mkdir -p "$BUILD_DIR" "$DEST"

if [[ -n "${NGINX_SOURCE_DIR:-}" ]]; then
  SOURCE_DIR="$(realpath "$NGINX_SOURCE_DIR")"
else
  command -v nginx >/dev/null 2>&1 || { echo "Install nginx or set NGINX_SOURCE_DIR." >&2; exit 1; }
  command -v curl >/dev/null 2>&1 || { echo "Install curl or set NGINX_SOURCE_DIR." >&2; exit 1; }
  VERSION="${NGINX_VERSION:-$(nginx -v 2>&1 | sed -E 's#.*nginx/([0-9.]+).*#\1#')}"
  [[ -n "$VERSION" && "$VERSION" != "nginx" ]] || { echo "Could not detect nginx version." >&2; exit 1; }
  TARBALL="$BUILD_DIR/nginx-$VERSION.tar.gz"
  [[ -f "$TARBALL" ]] || curl -fsSL "https://nginx.org/download/nginx-$VERSION.tar.gz" -o "$TARBALL"
  [[ -d "$BUILD_DIR/nginx-$VERSION" ]] || tar -xzf "$TARBALL" -C "$BUILD_DIR"
  SOURCE_DIR="$BUILD_DIR/nginx-$VERSION"
fi

[[ -f "$SOURCE_DIR/configure" ]] || { echo "NGINX_SOURCE_DIR is not an Nginx source tree." >&2; exit 1; }
cd "$SOURCE_DIR"

if [[ -n "${NGINX_CONFIGURE_ARGS_FILE:-}" ]]; then
  CONFIGURE_ARGS=()
  while IFS= read -r arg || [[ -n "$arg" ]]; do
    [[ -z "$arg" || "$arg" == \#* ]] && continue
    CONFIGURE_ARGS+=("$arg")
  done < "$NGINX_CONFIGURE_ARGS_FILE"
elif [[ -n "${NGINX_CONFIGURE_ARGS:-}" ]]; then
  read -r -a CONFIGURE_ARGS <<< "$NGINX_CONFIGURE_ARGS"
else
  CONFIGURE_ARGS=(--with-compat)
fi

./configure "${CONFIGURE_ARGS[@]}" --add-dynamic-module="$ROOT/native"
make -j"$(nproc)" modules
install -m 0644 objs/ngx_http_mcp_fd_module.so "$DEST/ngx_http_mcp_fd_module.so"
echo "Built $DEST/ngx_http_mcp_fd_module.so"
