#!/usr/bin/env bash
set -euo pipefail

if [[ "$(uname -sm)" != 'Darwin arm64' || $# != 1 ]]; then
    echo "Usage on macOS arm64: $0 package-directory" >&2
    exit 2
fi

shopt -s nullglob
packages=("$(cd "$1" && pwd)"/ydb-odbc-*-macos-arm64.tar.gz)
test "${#packages[@]}" -eq 1
source_dir="$(cd "$(dirname "$0")/.." && pwd)"
iodbc_root="$(brew --prefix libiodbc)"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT

cask=ydb-platform/odbc/ydb-odbc
brew tap-new --no-git ydb-platform/odbc
descriptor="$(brew --repository ydb-platform/odbc)/Casks/ydb-odbc.rb"
# Use the built archive while the release URL is still unavailable.
sed -E "s|^  url .*|  url \"file://${packages[0]}\"|" "$1/ydb-odbc.rb" > "$tmp/ydb-odbc.rb"
sed -E 's/^  version .*/  version "0.0.1"/' "$tmp/ydb-odbc.rb" > "$descriptor"
brew install --cask "$cask"
driver_dir="$(brew --prefix)/lib/ydb-odbc"
touch "$driver_dir/obsolete"
cp "$tmp/ydb-odbc.rb" "$descriptor"
brew upgrade --cask "$cask"
test ! -e "$driver_dir/obsolete"
test -s "$driver_dir/licenses/RapidJSON-license.txt"
test -s "$driver_dir/licenses/lz4-lib-LICENSE"
test -s "$driver_dir/licenses/Protobuf-third_party-utf8_range-LICENSE"

driver="$driver_dir/libydb-odbc.dylib"
test "$(lipo -archs "$driver")" = arm64
codesign --verify "$driver"

c++ -std=c++20 -arch arm64 -I"$iodbc_root/include" "$source_dir/odbc/packaging/smoke.cpp" \
    "$iodbc_root/lib/libiodbc.dylib" -o "$tmp/odbc-smoke"
"$tmp/odbc-smoke" "Driver=$driver;Endpoint=grpc://localhost:2136;Database=/local" --load-only
# The incomplete user login must not inherit credentials from a same-name system DSN.
printf '[profile_test]\nDriver=%s\nEndpoint=grpc://localhost:2136\nDatabase=/local\nUID=test\n' "$driver" > "$tmp/user.ini"
printf '[profile_test]\nDriver=%s\nEndpoint=grpc://localhost:2137\nDatabase=/other\nToken=dummy\n' "$driver" > "$tmp/system.ini"
ODBCINI="$tmp/user.ini" SYSODBCINI="$tmp/system.ini" "$tmp/odbc-smoke" "Driver=$driver;DSN=profile_test" --check-dsn
brew uninstall --cask "$cask"
test ! -e "$driver_dir"
