# YDB ODBC driver

Release assets include an Ubuntu 24.04 amd64 `.deb`, a Windows x64 `.zip`, and a macOS arm64 `.pkg`.

## Install and build

The Ubuntu package registers the driver with unixODBC.

```sh
sudo apt install ./ydb-odbc_*.deb
```

On Windows, extract the ZIP to its installation directory and run `.\register.ps1` from an elevated x64 PowerShell. Use `Driver={YDB}` in the connection string. Run the script with `-Unregister` before removing the extracted files.

On macOS, the installer registers the driver with iODBC and creates the `YDB` system DSN.

```sh
sudo installer -pkg ./ydb-odbc-*-macos-arm64.pkg -target /
```

On macOS ARM64, Homebrew can build the driver from `main` and install it for iODBC.

```sh
brew tap ydb-platform/ydb-cpp-sdk https://github.com/ydb-platform/ydb-cpp-sdk.git
brew install --HEAD ydb-platform/ydb-cpp-sdk/ydb-odbc
driver="$(brew --prefix ydb-platform/ydb-cpp-sdk/ydb-odbc)/lib/libydb-odbc.dylib"
"$(brew --prefix libiodbc)/bin/iodbctest" \
  "Driver=$driver;Endpoint=grpc://localhost:2136;Database=/local;AuthMode=Anonymous"
```

On Windows x64, the vcpkg overlay builds the DLL from the SDK checkout. Use Visual Studio 2022 with the C++ and Clang tools and run these commands from the repository root in elevated x64 PowerShell.

```powershell
$root = "$PWD/build/vcpkg-odbc"
vcpkg install ydb-odbc:x64-windows-static --classic `
  "--overlay-ports=$PWD/packaging/vcpkg/ports" "--x-install-root=$root" --binarysource=clear
$prefix = "$root/x64-windows-static"
& "$prefix/share/ydb-odbc/register.ps1" -DriverPath "$prefix/bin/ydb-odbc.dll"
```

Run the registration command with `-Unregister` before removing the port. Use a fresh install directory when switching source versions.

For managed Windows deployment, IT can install the ZIP through an [App Control managed installer](https://learn.microsoft.com/en-us/windows/security/threat-protection/windows-defender-application-control/configure-authorized-apps-deployed-with-a-managed-installer) or create [hash allow rules](https://learn.microsoft.com/en-us/windows/security/threat-protection/windows-defender-application-control/create-path-based-rules) for the extracted DLL and any registration script governed by policy. Regenerate hash rules when the files change.

For a source build, use CMake 3.22+, Ninja and a C11/C++20 compiler. CPM fetches pinned SDK dependencies. On Ubuntu:

```sh
sudo apt install cmake ninja-build clang git pkg-config python3 ragel yasm \
  libssl-dev libidn11-dev unixodbc-dev unixodbc odbcinst
cmake --preset release-clang -DYDB_SDK_ODBC=ON -DYDB_SDK_EXAMPLES=OFF \
  -DCMAKE_INSTALL_PREFIX=/usr/local
cmake --build build --target ydb-odbc --parallel
sudo cmake --install build --component ydb-odbc
sudo odbcinst -i -d -f /usr/local/share/ydb-odbc/odbcinst.ini
```

The build produces `build/odbc/libydb-odbc.so`. Use `release-gcc` for GCC. To build a Debian package instead, run `YDB_DEB_COMPONENTS=ydb-odbc ./scripts/build_cpack_deb_packages.sh` on Ubuntu 24.04; it installs build dependencies and writes packages to `build-deb/packages`.

On macOS, install Xcode command-line tools and the [OpenLink iODBC SDK](https://www.iodbc.org/dataspace/doc/iodbc/wiki/iodbcWiki/Downloads) frameworks in `/Library/Frameworks`. Pin iODBC paths to avoid mixing driver managers, and use static dependencies:

```sh
brew install cmake ninja pkg-config python ragel yasm libidn libiodbc openssl@3
IODBC_ROOT="$(brew --prefix libiodbc)"
IDN_ROOT="$(brew --prefix libidn)"
OPENSSL_ROOT="$(brew --prefix openssl@3)"
cmake --preset release-clang -DYDB_SDK_ODBC=ON -DYDB_SDK_EXAMPLES=OFF \
  -DODBC_CONFIG="${IODBC_ROOT}/bin/iodbc-config" -DODBC_INCLUDE_DIR="${IODBC_ROOT}/include" \
  -DODBC_LIBRARY="${IODBC_ROOT}/lib/libiodbc.dylib" \
  -DYDB_ODBCINST_LIBRARY="${IODBC_ROOT}/lib/libiodbcinst.a" \
  -DIDN_LIBRARIES="${IDN_ROOT}/lib/libidn.a" \
  -DOPENSSL_ROOT_DIR="${OPENSSL_ROOT}" -DOPENSSL_USE_STATIC_LIBS=ON \
  -DYDB_ODBC_INSTALL_LIBDIR=/Library/ODBC/YDB -DYDB_ODBC_INSTALL_DATADIR=/Library/ODBC/YDB
cmake --build build --target ydb-odbc --parallel
sudo cmake --install build --component ydb-odbc
```

This installs `/Library/ODBC/YDB/libydb-odbc.dylib` and registers the driver and a local `YDB` system DSN under `/Library/ODBC`. Check that `otool -L /Library/ODBC/YDB/libydb-odbc.dylib` contains no build-directory or Homebrew paths.

## Connect

For a Linux system DSN, add this to `/etc/odbc.ini` (or `~/.odbc.ini` for one user):

```ini
[YDB]
Driver=YDB
Endpoint=grpc://localhost:2136
Database=/local
AuthMode=Anonymous
```

Run `isql -v YDB`, or call `SQLConnect` with `YDB`. On macOS, the installer creates this DSN with the absolute driver path; connect with `"$(brew --prefix libiodbc)/bin/iodbctest" "DSN=YDB"`.

For `SQLDriverConnect`, pass a full connection string or a DSN with overrides:

```text
Driver=YDB;Endpoint=grpc://localhost:2136;Database=/local;AuthMode=Anonymous
Driver=YDB;Endpoint=grpcs://ydb.example.net:2135;Database=/production;AuthMode=Token;Token=...
DSN=YDB;AuthMode=Token;Token=...
```

On macOS, use `Driver=YDB ODBC Driver` or the absolute `.dylib` path. Connection-string attributes override DSN values. `Server` aliases `Endpoint`; `grpc://` uses plaintext and `grpcs://` enables TLS.

`AuthMode` also accepts `Static` (`UID`/`PWD`), `Metadata`, `ServiceAccount` (`ServiceAccountKeyFile`), `OAuth2` (`OAuth2KeyFile`) and `Environment` (SDK credential environment variables). Without credentials, authentication defaults to `Anonymous`. `RootCertificate` accepts a PEM file path; `ClientCertificate` and `ClientPrivateKey` must be supplied together. Certificates require TLS. Add `AnsiSQL=1` for SQL-generating clients that need the ANSI lexer and Unicode literals.

## Examples

Set `ODBC_CONNECTION_STRING` to a full connection string with `AnsiSQL=1` or `Driver=YDB;DSN=YDB`; each example also accepts it as its first argument. Examples create and remove their own tables, bind values, perform CRUD, inspect metadata, reuse cursors and demonstrate commit, rollback and independent connections. Each directory contains the expected output checked by CI. Use ruby-odbc 0.999993 and the LuaSQL/HDBC-odbc revisions and installation commands in the [Examples workflow](../.github/workflows/examples.yaml).

| Binding | Run from the repository root | Additional coverage |
| --- | --- | --- |
| PHP ext/odbc | `php odbc/examples/php-odbc/main.php` | Unicode, NULL, binary, timestamp, long text, schema discovery, multiple results, diagnostics |
| PHP PDO_ODBC | `php odbc/examples/php-pdo/main.php` | Typed bindings, Unicode, NULL, binary, timestamp, long text, multiple results, diagnostics |
| Ruby ruby-odbc | `ruby odbc/examples/ruby/main.rb` | ANSI/UTF-8 bindings, Unicode, NULL, schema discovery, rebinding, multiple results |
| R DBI/odbc | `Rscript odbc/examples/r/main.R` | Vector binding, Unicode, NULL, schema discovery, partial fetch, rebinding |
| LuaSQL ODBC | `lua5.4 odbc/examples/lua/main.lua` | Unicode, numeric NULL, numeric bindings, partial fetch, rebinding |
| Haskell HDBC/HDBC-odbc | `runghc odbc/examples/haskell/main.hs` | Int64 bounds, Unicode, NULL, binary, date, long text, schema discovery, batch insertion |
| Qt QODBC | `c++ -std=c++17 odbc/examples/qt/main.cpp -o /tmp/ydb-odbc-qt $(pkg-config --cflags --libs Qt6Core Qt6Sql) && /tmp/ydb-odbc-qt` | Int64, Boolean, Decimal, Unicode, NULL, binary, dates before 1970, long text, schema discovery, multiple results, diagnostics |

PHP, Qt, Ruby, R and HDBC retry the **entire transaction**, including commit, up to three times on serialization conflicts. Each example forces a real conflict through a second connection and checks that the retried transaction uses fresh data. Roll back before retrying; propagate unknown commit outcomes and other errors. Keep external side effects outside retryable transactions. [YDB transaction retries](https://ydb.tech/docs/en/concepts/query_execution/execution_process?version=main#retries).

LuaSQL's [commit-error handler](https://github.com/lunarmodules/luasql/blob/491fea76b9d9ee613fcd7de6b8a1c902e3668d11/src/ls_odbc.c#L991) uses the wrong diagnostic handle type and hangs on a failed commit. Its example covers successful commit and rollback; reliable transaction retries require that upstream defect to be fixed.

`?` parameters derive their YDB types from `SQLBindParameter`; native `$pN` parameters also work. Autocommit DML reports affected rows from YDB statistics, summed across executed parameter-array entries. Counts within explicit transactions are `-1`: deferred writes cannot be attributed to individual statements.

Independent connections and autocommit statements can run concurrently; calls on one handle and statements in an explicit transaction execute in order. Cross-thread `SQLCancel` stops further attempts and discards pending results, but an in-flight RPC can still finish and writes can commit. Keep bound buffers alive until calls finish.

## CI coverage

[Release packaging](../.github/workflows/odbc-release.yaml) tests the installed driver on Linux amd64, Windows x64, and macOS arm64. The Linux check runs a query against YDB. The Windows and macOS checks load the installed driver through the platform driver manager and read driver metadata.

[Native tests](../.github/workflows/tests.yaml) build with Clang and GCC and run ODBC integration tests on YDB 25.2–25.4, 26.1–26.3 and trunk. Authentication runs on 26.3 and trunk.

[Consumer integration](../.github/workflows/odbc-integration.yaml) installs the same Debian package in isolated jobs against `ydbplatform/local-ydb:trunk`. It runs upstream Qt, PHP ext/odbc, PDO_ODBC, Ruby, LuaSQL and R/DBItest suites in both DSN and connection-string modes, plus `isql` and package installation, reinstallation, removal and replacement checks. Releases currently lack an older ODBC package for CI to use. Pass `--previous-package` to the package harness to check an upgrade from an older `.deb`. Reports retain raw failures and distinguish documented consumer defects and unsupported cases.

[Examples](../.github/workflows/examples.yaml) runs these programs directly in its own job and checks their exact output through DSNs and full connection strings.
