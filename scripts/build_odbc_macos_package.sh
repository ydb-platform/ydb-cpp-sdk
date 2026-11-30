#!/usr/bin/env bash
set -euo pipefail

if [[ "$(uname -sm)" != 'Darwin arm64' || $# != 1 ]]; then
    echo "Usage on macOS arm64: $0 output-directory" >&2
    exit 2
fi

source_dir="$(cd "$(dirname "$0")/.." && pwd)"
build_dir="${YDB_ODBC_MACOS_BUILD_DIR:-$source_dir/build-odbc-macos}"
mkdir -p "$1"
output_dir="$(cd "$1" && pwd)"
version="$(sed -nE 's/.*YDB_SDK_VERSION = "([0-9]+\.[0-9]+\.[0-9]+)".*/\1/p' "$source_dir/src/version.h")"
test -n "$version"

iodbc_root="$(brew --prefix libiodbc)"
idn_root="$(brew --prefix libidn)"
openssl_root="$(brew --prefix openssl@3)"
idn_library="$idn_root/lib/libidn.dylib"
install_dir=/Library/ODBC/YDB
stage="$(mktemp -d)"
trap 'rm -rf "$stage"' EXIT

cmake --preset release-clang -S "$source_dir" -B "$build_dir" \
    -DCMAKE_OSX_ARCHITECTURES=arm64 \
    -DYDB_SDK_ODBC=ON -DYDB_SDK_EXAMPLES=OFF \
    -DCMAKE_PREFIX_PATH="$idn_root;$(brew --prefix libidn2);$(brew --prefix libnghttp2);$openssl_root" \
    -DCURL_USE_PKGCONFIG=OFF \
    -DODBC_CONFIG="$iodbc_root/bin/iodbc-config" \
    -DODBC_INCLUDE_DIR="$iodbc_root/include" \
    -DODBC_LIBRARY="$iodbc_root/lib/libiodbc.dylib" \
    -DYDB_ODBCINST_LIBRARY="$iodbc_root/lib/libiodbcinst.a" \
    -DIDN_INCLUDE_DIR="$idn_root/include" -DIDN_LIBRARIES="$idn_library" \
    -DOPENSSL_ROOT_DIR="$openssl_root" -DOPENSSL_USE_STATIC_LIBS=ON \
    -DYDB_ODBC_INSTALL_LIBDIR="$install_dir" -DYDB_ODBC_INSTALL_DATADIR="$install_dir"
cmake --build "$build_dir" --target ydb-odbc --parallel 3
DESTDIR="$stage/root" cmake --install "$build_dir" --component ydb-odbc

payload="$stage/root$install_dir"
driver="$payload/libydb-odbc.dylib"
register="$payload/ydb-odbc-register-macos"
install -m 755 "$build_dir/odbc/ydb-odbc-register-macos" "$register"

# Keep libidn replaceable and load it from beside the driver.
idn_install_name="$(otool -D "$idn_library" | sed -n '2p')"
idn_name="${idn_install_name##*/}"
install -m 755 "$idn_library" "$payload/$idn_name"
install_name_tool -id "@loader_path/$idn_name" "$payload/$idn_name"
install_name_tool -change "$idn_install_name" "@loader_path/$idn_name" "$driver"
for binary in "$driver" "$payload/$idn_name" "$register"; do
    test "$(lipo -archs "$binary")" = arm64
    otool -L "$binary" | awk -v idn="@loader_path/$idn_name" '
        NR > 1 && $1 !~ /^\/(usr\/lib|System\/Library)\// &&
        $1 != idn && $1 != "@rpath/libydb-odbc.dylib" {
            print "Unexpected dependency: " $1 > "/dev/stderr"
            failed = 1
        }
        END { exit failed }
    '
    codesign --force --sign - "$binary"
done

licenses="$payload/licenses"
mkdir -p "$licenses"
cp "$source_dir/LICENSE" "$licenses/YDB-LICENSE"
while IFS='=' read -r key directory; do
    case "$key" in
        CPM_PACKAGE_*_SOURCE_DIR:INTERNAL) ;;
        *) continue ;;
    esac
    package="${key#CPM_PACKAGE_}"
    package="${package%_SOURCE_DIR:INTERNAL}"
    for notice in "$directory"/LICENSE* "$directory"/COPYING* "$directory"/COPYRIGHT* "$directory"/NOTICE*; do
        if [[ -f "$notice" ]]; then
            cp "$notice" "$licenses/$package-${notice##*/}"
        fi
    done
done < "$build_dir/CMakeCache.txt"

brew fetch --retry --build-from-source libidn libiodbc openssl@3
for formula in libidn libiodbc openssl@3; do
    archive="$(brew --cache --build-from-source "$formula")"
    python3 - "$formula" "$archive" "$licenses" <<'PY'
from pathlib import Path, PurePosixPath
import sys
import tarfile

formula, archive, destination = sys.argv[1:]
with tarfile.open(archive) as source:
    for entry in source:
        path = PurePosixPath(entry.name)
        if entry.isfile() and len(path.parts) == 2 and path.name.startswith(("LICENSE", "COPYING", "COPYRIGHT", "NOTICE")):
            (Path(destination) / f"{formula}-{path.name}").write_bytes(source.extractfile(entry).read())
PY
done
idn_version="$(cd "$idn_root" && basename "$(pwd -P)")"
cp "$(brew --cache --build-from-source libidn)" "$payload/libidn-${idn_version%%_*}-source.tar.gz"

mkdir -p "$stage/scripts"
cat > "$stage/scripts/postinstall" <<'SH'
#!/bin/sh
set -eu
if [ "$3" = / ]; then
    /Library/ODBC/YDB/ydb-odbc-register-macos /Library/ODBC/YDB/libydb-odbc.dylib
fi
SH
chmod 755 "$stage/scripts/postinstall"
pkgbuild --root "$stage/root" --scripts "$stage/scripts" --install-location / \
    --identifier tech.ydb.odbc --version "$version" "$output_dir/ydb-odbc-$version-macos-arm64.pkg"
