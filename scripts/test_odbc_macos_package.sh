#!/usr/bin/env bash
set -euo pipefail

if [[ "$(uname -sm)" != 'Darwin arm64' || $# != 1 ]]; then
    echo "Usage on macOS arm64: $0 package-directory" >&2
    exit 2
fi

shopt -s nullglob
packages=("$1"/ydb-odbc-*-macos-arm64.pkg)
test "${#packages[@]}" -eq 1
source_dir="$(cd "$(dirname "$0")/.." && pwd)"
iodbc_root="$(brew --prefix libiodbc)"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT

sudo installer -pkg "${packages[0]}" -target /
pkgutil --pkg-info tech.ydb.odbc
driver=/Library/ODBC/YDB/libydb-odbc.dylib
test "$(lipo -archs "$driver")" = arm64
codesign --verify "$driver"

c++ -std=c++20 -arch arm64 -I"$iodbc_root/include" "$source_dir/odbc/packaging/smoke.cpp" \
    "$iodbc_root/lib/libiodbc.dylib" -o "$tmp/odbc-smoke"
"$tmp/odbc-smoke" 'DSN=YDB' --load-only
"$tmp/odbc-smoke" 'DRIVER={YDB ODBC Driver};Endpoint=grpc://localhost:2136;Database=/local' --load-only
