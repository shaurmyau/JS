#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
MODULE="$ROOT/native"
BUILD_DIR="${BUILD_DIR:-$ROOT/.nginx-build}"
DEST="${DEST:-$ROOT/build}"

command -v make >/dev/null 2>&1 || { echo "Install make and build-essential." >&2; exit 1; }
mkdir -p "$BUILD_DIR" "$DEST"

if [[ -n "${NGINX_SOURCE_DIR:-}" ]]; then
  SOURCE_DIR="$(realpath "$NGINX_SOURCE_DIR")"
  [[ -f "$SOURCE_DIR/configure" ]] || { echo "NGINX_SOURCE_DIR must point to an unpacked Nginx source tree." >&2; exit 1; }
else
  command -v nginx >/dev/null 2>&1 || { echo "nginx is not installed; set NGINX_SOURCE_DIR or install nginx first." >&2; exit 1; }
  command -v curl >/dev/null 2>&1 || { echo "Install curl or set NGINX_SOURCE_DIR." >&2; exit 1; }
  VERSION="${NGINX_VERSION:-$(nginx -v 2>&1 | sed -E 's#.*nginx/([0-9.]+).*#\1#')}"
  if [[ -z "$VERSION" || "$VERSION" == "nginx" ]]; then
    echo "Could not detect Nginx version; set NGINX_VERSION explicitly." >&2
    exit 1
  fi
  TARBALL="$BUILD_DIR/nginx-$VERSION.tar.gz"
  if [[ ! -f "$TARBALL" ]]; then
    curl -fL "https://nginx.org/download/nginx-$VERSION.tar.gz" -o "$TARBALL"
  fi
  if [[ ! -d "$BUILD_DIR/nginx-$VERSION" ]]; then
    tar -xzf "$TARBALL" -C "$BUILD_DIR"
  fi
  SOURCE_DIR="$BUILD_DIR/nginx-$VERSION"
fi

cd "$SOURCE_DIR"
# Prefer one argument per line in NGINX_CONFIGURE_ARGS_FILE. This supports
# configure options whose value itself contains spaces (e.g. --with-cc-opt=...).
# The environment-string fallback is whitespace-split and never eval'd.
if [[ -n "${NGINX_CONFIGURE_ARGS_FILE:-}" ]]; then
  [[ -f "$NGINX_CONFIGURE_ARGS_FILE" ]] || { echo "NGINX_CONFIGURE_ARGS_FILE not found." >&2; exit 1; }
  CONFIGURE_ARGS=()
  while IFS= read -r argument || [[ -n "$argument" ]]; do
    [[ -z "$argument" || "$argument" == \#* ]] && continue
    CONFIGURE_ARGS+=("$argument")
  done < "$NGINX_CONFIGURE_ARGS_FILE"
elif [[ -n "${NGINX_CONFIGURE_ARGS:-}" ]]; then
  read -r -a CONFIGURE_ARGS <<< "$NGINX_CONFIGURE_ARGS"
else
  CONFIGURE_ARGS=(--with-compat)
fi
./configure "${CONFIGURE_ARGS[@]}" --add-dynamic-module="$MODULE"
make -j"$(nproc)" modules
install -m 0644 objs/ngx_http_mcp_fd_module.so "$DEST/ngx_http_mcp_fd_module.so"
echo "Built $DEST/ngx_http_mcp_fd_module.so"
echo "Before loading, verify this module matches the target nginx -V build options."
