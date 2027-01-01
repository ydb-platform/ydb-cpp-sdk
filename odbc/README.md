# YDB ODBC driver

GitHub Releases provide an Ubuntu 24.04 amd64 `.deb`, a Windows x64 Chocolatey `.nupkg`, and a Homebrew cask for macOS 26+ on Apple Silicon.

## Install and build

The Ubuntu package registers the driver with unixODBC and preserves any existing YDB driver registration.

```sh
sudo apt install unixodbc ./ydb-odbc_*.deb
```

On Windows x64, download the `.nupkg` from GitHub Releases. Run these commands from its directory in elevated x64 PowerShell.

```powershell
choco install ydb-odbc --source="$PWD"
# After downloading a newer .nupkg:
choco upgrade ydb-odbc --source="$PWD"
choco uninstall ydb-odbc
```

Chocolatey registers the driver as `YDB`. The Windows driver uses the ANSI ODBC interface. Use UTF-8 bytes with `SQL_C_CHAR` for text and keep connection attributes within the Windows code page.

To create a Windows user DSN, run this in x64 PowerShell after installation.

```powershell
& "$env:ChocolateyInstall\lib\ydb-odbc\tools\driver\add-dsn.ps1" -Name YDB -Endpoint grpc://localhost:2136 -Database /local
```

On Apple Silicon with macOS 26 or later, Homebrew downloads the prebuilt
driver and installs iODBC. The driver works without the C++ SDK.

```sh
brew tap ydb-platform/ydb-cpp-sdk https://github.com/ydb-platform/ydb-cpp-sdk.git && brew install ydb-platform/ydb-cpp-sdk/ydb-odbc
```

Use `brew upgrade ydb-platform/ydb-cpp-sdk/ydb-odbc` for updates.
To build from `main`, add `--HEAD` to `brew install` and use `brew upgrade --fetch-HEAD`.

The standalone cask is also available for users managing a local tap. It uses
the same driver path, so install only one of the two packages. To use the cask,
download `ydb-odbc.rb` from GitHub Releases.

```sh
brew tap-new --no-git ydb-platform/odbc
cp ydb-odbc.rb "$(brew --repository ydb-platform/odbc)/Casks/"
brew install --cask ydb-platform/odbc/ydb-odbc
```

To upgrade, replace the cask file with the new release's file and run `brew upgrade --cask ydb-platform/odbc/ydb-odbc`.

Connect through iODBC using the installed driver path.

```sh
driver="$(brew --prefix)/lib/ydb-odbc/libydb-odbc.dylib"
"$(brew --prefix libiodbc)/bin/iodbctest" \
  "Driver=$driver;Endpoint=grpc://localhost:2136;Database=/local;AuthMode=Anonymous"
```

With iODBC 3.52, bind UTF-8 values as `SQL_C_CHAR`. Its ANSI-driver conversion can corrupt `SQL_C_WCHAR` parameters. [iODBC parameter conversion](https://github.com/openlink/iODBC/blob/v3.52.16/iodbc/execute.c).

For managed Windows deployment, IT can use an [App Control managed installer](https://learn.microsoft.com/en-us/windows/security/threat-protection/windows-defender-application-control/configure-authorized-apps-deployed-with-a-managed-installer) or create [hash allow rules](https://learn.microsoft.com/en-us/windows/security/threat-protection/windows-defender-application-control/create-path-based-rules) for the installed DLL and any scripts governed by policy.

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

On macOS, install Xcode command-line tools. Pin Homebrew's iODBC paths to avoid mixing driver managers, and use static dependencies:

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
sudo ./build/odbc/ydb-odbc-register-macos /Library/ODBC/YDB/libydb-odbc.dylib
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

Run `isql -v YDB`, or call `SQLConnect` with `YDB`.

For `SQLDriverConnect`, pass a full connection string or a DSN with overrides:

```text
Driver=YDB;Endpoint=grpc://localhost:2136;Database=/local;AuthMode=Anonymous
Driver=YDB;Endpoint=grpcs://ydb.example.net:2135;Database=/production;AuthMode=Token;Token=...
DSN=YDB;AuthMode=Token;Token=...
```

On macOS, use the absolute `.dylib` path or a driver name you registered with iODBC. Connection-string attributes override DSN values. `Server` aliases `Endpoint`; `grpc://` uses plaintext and `grpcs://` enables TLS.

`AuthMode` also accepts `Static` (`UID`/`PWD`), `Metadata`, `ServiceAccount` (`ServiceAccountKeyFile`), `OAuth2` (`OAuth2KeyFile`) and `Environment` (SDK credential environment variables). Without credentials, authentication defaults to `Anonymous`. Authenticated endpoints without a scheme use TLS. Use `grpc://` to explicitly select plaintext. `RootCertificate` accepts a PEM file path; `ClientCertificate` and `ClientPrivateKey` must be supplied together. Certificates require TLS. Add `AnsiSQL=1` for SQL-generating clients that need the ANSI lexer and Unicode literals.

On unixODBC, pass long tokens in the connection string or set `AuthMode=Environment` and export `YDB_ACCESS_TOKEN_CREDENTIALS`. The unixODBC INI parser limits DSN line length.

## Examples

Set `ODBC_CONNECTION_STRING` to a full connection string with `AnsiSQL=1` or `Driver=YDB;DSN=YDB;AnsiSQL=1`. The binding examples also accept it as their first argument. They create and remove their own tables, bind values, perform CRUD, inspect metadata, reuse cursors and demonstrate commit, rollback and independent connections. Each directory contains the expected output checked by CI. Use ruby-odbc 0.999993 and the LuaSQL/HDBC-odbc revisions and installation commands in the [Examples workflow](../.github/workflows/examples.yaml).

| Binding | Run from the repository root | Additional coverage |
| --- | --- | --- |
| PHP ext/odbc | `php odbc/examples/php-odbc/main.php` | Unicode, NULL, binary, timestamp, long text, schema discovery, multiple results, diagnostics |
| PHP PDO_ODBC | `php odbc/examples/php-pdo/main.php` | Typed bindings, Unicode, NULL, binary, timestamp, long text, multiple results, diagnostics |
| Ruby ruby-odbc | `ruby odbc/examples/ruby/main.rb` | ANSI/UTF-8 bindings, Unicode, NULL, schema discovery, rebinding, multiple results |
| R DBI/odbc | `Rscript odbc/examples/r/main.R` | Vector binding, Unicode, NULL, schema discovery, partial fetch, rebinding |
| LuaSQL ODBC | `lua5.4 odbc/examples/lua/main.lua` | Unicode, numeric NULL, numeric bindings, partial fetch, rebinding |
| Haskell HDBC/HDBC-odbc | `runghc odbc/examples/haskell/main.hs` | Int64 bounds, Unicode, NULL, binary, date, long text, schema discovery, batch insertion |
| Qt QODBC | `c++ -std=c++17 odbc/examples/qt/main.cpp -o /tmp/ydb-odbc-qt $(pkg-config --cflags --libs Qt6Core Qt6Sql) && /tmp/ydb-odbc-qt` | Int64, Boolean, Decimal, Unicode, NULL, binary, dates before 1970, long text, schema discovery, multiple results, diagnostics |

Build the native C++ examples with `cmake --build build --target odbc_basic odbc_scheme` after enabling ODBC and examples. Both connect to `/local` at `localhost:2136`. `odbc_basic` reads row `id = 1` from `test_table` with columns `id Int64` and `data Utf8`. `odbc_scheme` lists tables in the database.

PHP, Qt, Ruby, R and HDBC retry the **entire transaction**, including commit, up to three times on serialization conflicts. Each example forces a real conflict through a second connection and checks that the retried transaction uses fresh data. Roll back before retrying; propagate unknown commit outcomes and other errors. Keep external side effects outside retryable transactions. [YDB transaction retries](https://ydb.tech/docs/en/concepts/query_execution/execution_process?version=main#retries).

LuaSQL's [commit-error handler](https://github.com/lunarmodules/luasql/blob/491fea76b9d9ee613fcd7de6b8a1c902e3668d11/src/ls_odbc.c#L991) uses the wrong diagnostic handle type and hangs on a failed commit. Its example covers successful commit and rollback; reliable transaction retries require that upstream defect to be fixed.

`?` parameters derive their YDB types from `SQLBindParameter`. Native `$pN` parameters also work. Autocommit DML commits each parameter set independently and reports the sum of affected rows, or `-1` if the server omits the count. Earlier sets can remain committed after a later set fails. Use an explicit transaction for atomic execution. Its affected-row count is `-1` because deferred writes cannot be attributed to one statement.

Results are buffered before fetching. Use a SQL `LIMIT` to reduce transfer. `SQL_ATTR_MAX_ROWS` limits the rows retained per result. Wide text bindings accept a final NUL as a terminator even when counted. Use binary bindings for byte-exact data.

Independent connections and autocommit statements can run concurrently. Calls on one handle and statements in an explicit transaction execute in order. With a nonzero `SQL_ATTR_QUERY_TIMEOUT`, the driver makes one attempt so SDK retry backoff cannot exceed the deadline. Cross-thread `SQLCancel` stops further attempts. An in-flight query can still succeed, return rows, or commit writes. The driver manager may affect cursor handling. Keep bound buffers alive until calls finish.

## CI coverage

[Release packaging](../.github/workflows/odbc-release.yaml) runs a YDB query with the installed Debian driver. Windows and macOS CI verify package install, upgrade, driver loading, and uninstall.

[Native tests](../.github/workflows/tests.yaml) build with Clang and GCC and run ODBC integration tests on YDB 25.2–25.4, 26.1–26.3 and trunk. Authentication runs on 26.3 and trunk.

[Consumer integration](../.github/workflows/odbc-integration.yaml) installs the same Debian package in isolated jobs against `ydbplatform/local-ydb:trunk`. It runs upstream Qt, PHP ext/odbc, PDO_ODBC, Ruby, LuaSQL and R/DBItest suites in both DSN and connection-string modes, plus `isql` and package installation, reinstallation, removal and replacement checks. Releases currently lack an older ODBC package for CI to use. Pass `--previous-package` to the package harness to check an upgrade from an older `.deb`. Reports retain raw failures and distinguish documented consumer defects and unsupported cases.

[Examples](../.github/workflows/examples.yaml) checks query results and table metadata from the native C++ examples. It checks the exact output from the binding examples through DSNs and full connection strings.
