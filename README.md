# YDB C++ SDK: driver for [YDB](https://github.com/ydb-platform/ydb)

[![Codecov](https://codecov.io/gh/ydb-platform/ydb-cpp-sdk/branch/main/graph/badge.svg)](https://app.codecov.io/gh/ydb-platform/ydb-cpp-sdk)
[![Documentation](https://img.shields.io/badge/docs-API%20reference-blue)](https://ydb-platform.github.io/ydb-cpp-sdk/api/)

See the [ODBC driver guide](odbc/README.md) for packages, build instructions, and examples.

## API reference

Browse the [C++ API reference](https://ydb-platform.github.io/ydb-cpp-sdk/api/).
The reference is generated from public headers in `include/ydb-cpp-sdk` on each
update to `main`. Use `//!` above a declaration for the summary,
`//! @param name description` for each parameter, and `//! @return description`
for the return value.

With Doxygen, `awk`, and Python 3 installed, run
`python3 scripts/build_doxygen.py` from the repository root
and open `build-doxygen/html/index.html`. The first build downloads and caches
the [Doxygen Awesome](https://github.com/jothepro/doxygen-awesome-css) stylesheets
and license. The generated reference works offline.

## Building YDB C++ SDK from sources

### Prerequisites

- cmake 3.22+
- a current C++20 compiler (GCC or Clang)
- git 2.20+
- ninja 1.10+
- ragel
- yasm
- OpenSSL
- Iconv
- IDN

### Install dependencies

CPM fetches the pinned library dependencies during CMake configure. The only
packages to install manually are the tools and platform prerequisites above.
The authoritative pins are in `cmake/dependencies.cmake`.

Ubuntu 24.04:

```bash
sudo apt-get -y update
sudo apt-get -y install build-essential ca-certificates ccache clang cmake git \
  libidn11-dev libssl-dev lld ninja-build pkg-config python3 ragel unixodbc-dev yasm
```

Fedora 43:

```bash
sudo dnf install -y ccache cmake gcc gcc-c++ git libidn-devel \
  ninja-build openssl-devel openssl-devel-engine pkgconf-pkg-config python3 ragel unixODBC-devel yasm
```

macOS 14:

```bash
xcode-select --install # if the Command Line Tools are not installed yet
brew install ccache cmake git libidn libiodbc ninja openssl@3 python ragel yasm
```

Windows x64:

Use OpenSSL 3.x, GNU Libidn (the `idna.h` API), and Iconv compatible with the
MSVC static runtime (`/MT`). Put Python, Ragel, Yasm, Ninja, and any dependency
DLLs on `PATH`. Run from a Visual Studio 2022 Developer PowerShell:

```powershell
cmake -S . -B build-clang-cl -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl -DCMAKE_PREFIX_PATH=C:/deps/msvc
cmake --build build-clang-cl --parallel
```

### Clone the ydb-cpp-sdk repository

```bash
git clone https://github.com/ydb-platform/ydb-cpp-sdk.git
```

### Configure

Generate build configuration using a configure preset (e.g. `release-test-clang`). `ccache` is located automatically, but if you get the warning that it's not been found, specify its location by passing `-DCCACHE_PATH=path/to/bin`

```bash
cd ydb-cpp-sdk
cmake --preset $sdk_configure_preset
```

`YDB_SDK_DEPENDENCY_MODE` defaults to `CPM`. Set `CPM_SOURCE_CACHE` to a
reusable directory before configuring; a fully populated cache can be reused
offline with `FETCHCONTENT_FULLY_DISCONNECTED=ON`. `SYSTEM` mode is intended
only for Ubuntu DEB builds.

With the Dev Container CLI, `devcontainer up --workspace-folder .` creates the
development container and configures the test build through the same CPM path.

### Build

```bash
cmake --build build --parallel
```

### Build `.deb` packages

The SDK can be packaged as Debian development packages with CPack. The complete packaging flow uses static libraries and produces the following packages:

- `yandex-googleapis-api-common-protos` — generated API Common Protos headers and static library, required by `libydb-cpp-dev`;
- `libydb-cpp-dev` — core SDK static library, public headers and CMake package files;
- `libydb-cpp-iam-dev` — IAM credentials plugin;
- `libydb-cpp-otel-metrics-dev` — OpenTelemetry metrics plugin;
- `libydb-cpp-otel-tracing-dev` — OpenTelemetry tracing plugin (requires `libydb-cpp-otel-metrics-dev` for OTel headers/libs).

On Ubuntu 24.04, build the five SDK packages with CPack. The script installs
Google common-protos first so all packages use the distro protobuf ABI.

```bash
./scripts/build_cpack_deb_packages.sh build-deb/packages
```

Build the ODBC driver separately with the same script.

```bash
YDB_DEB_COMPONENTS=ydb-odbc ./scripts/build_cpack_deb_packages.sh build-deb/packages
```

The SDK packages install under `/usr/share/yandex`. IAM and OTel require the
matching core version. Tracing also requires the matching metrics package.

To smoke-test generated `.deb` packages with the sample consumer project:

```bash
./scripts/test_deb_packages.sh build-deb/packages
```

### Install from GitHub releases

Pre-built `.deb` packages for Ubuntu 24.04 (Noble) are attached to each
GitHub release. Download the assets and install them with APT:

```bash
# Replace <TAG> with the desired release tag (e.g. v1.2.3)
TAG=<TAG>
BASE="https://github.com/ydb-platform/ydb-cpp-sdk/releases/download/${TAG}"

wget "${BASE}/yandex-googleapis-api-common-protos_1.0.0_amd64.deb"
wget "${BASE}/libydb-cpp-dev_${TAG#v}_amd64.deb"
# Optional plugins:
wget "${BASE}/libydb-cpp-iam-dev_${TAG#v}_amd64.deb"
wget "${BASE}/libydb-cpp-otel-metrics-dev_${TAG#v}_amd64.deb"
wget "${BASE}/libydb-cpp-otel-tracing-dev_${TAG#v}_amd64.deb"

sudo apt-get update
sudo apt-get install -y \
    ./yandex-googleapis-api-common-protos_*.deb \
    ./libydb-cpp-dev_*.deb ./libydb-cpp-iam-dev_*.deb \
    ./libydb-cpp-otel-metrics-dev_*.deb ./libydb-cpp-otel-tracing-dev_*.deb
```

After installation, use the SDK in your CMake project:

```cmake
find_package(ydb-cpp-sdk REQUIRED COMPONENTS Driver Table Topic)
target_link_libraries(myapp PRIVATE YDB-CPP-SDK::Driver YDB-CPP-SDK::Table)
```

Pass `-DCMAKE_PREFIX_PATH=/usr/share/yandex` for the Debian packages.

On Windows x64, extract the SDK ZIP. Use clang-cl with the Visual Studio
2022 x64 toolchain and `-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded`. Build in
Release mode with `-DCMAKE_BUILD_TYPE=Release` for single-config generators
or `cmake --build <build-dir> --config Release` for multi-config generators.
Pass `-DCMAKE_PREFIX_PATH="<sdk>;<dependency-prefix>"` with compatible
Windows x64 static Release builds of OpenSSL and GNU libiconv.

On Apple Silicon with macOS 26.0 or later, extract the SDK `.tar.gz` into a
directory of your choice. Install the Homebrew prerequisites
`libidn libidn2 libnghttp2 openssl@3` and add the extraction directory and
the dependency prefixes to `CMAKE_PREFIX_PATH`.

Use the installed CMake package configs for the bundled libraries in the
Windows and macOS archives. Use the SDK's Abseil targets in the same project.

### Install with package managers

On Apple Silicon with macOS 26 or later, Homebrew downloads the prebuilt
SDK and prints the CMake prefix paths for the SDK and its dependencies.

```bash
tap=ydb-platform/ydb-cpp-sdk
brew tap "$tap" https://github.com/ydb-platform/ydb-cpp-sdk.git
brew install "$tap/ydb-cpp-sdk"
# Optional plugins
brew install "$tap/ydb-cpp-iam" "$tap/ydb-cpp-otel-metrics" "$tap/ydb-cpp-otel-tracing"
# Upgrade the SDK and installed plugins together
brew upgrade "$tap/ydb-cpp-sdk" "$tap/ydb-cpp-iam" "$tap/ydb-cpp-otel-metrics" "$tap/ydb-cpp-otel-tracing"
```

To build from `main`, including on older macOS releases, install the SDK
first with `brew install --HEAD "$tap/ydb-cpp-sdk"`. Use `--HEAD` for each
plugin too and `brew upgrade --fetch-HEAD` for updates. The SDK and plugins
must come from the same release archive or the same Git commit.

On Windows x64, download the SDK and any optional plugin `.nupkg` files from the
same GitHub release into one folder. [ODBC](odbc/README.md) installs independently.

```powershell
choco install ydb-cpp-sdk --source="$PWD"
# Optional plugins
choco install ydb-cpp-iam ydb-cpp-otel-metrics ydb-cpp-otel-tracing --source="$PWD"
# Download matching packages and upgrade the installed plugins with the SDK
choco upgrade ydb-cpp-sdk ydb-cpp-iam ydb-cpp-otel-metrics ydb-cpp-otel-tracing --source="$PWD"
```

Use `$env:ChocolateyInstall/lib/ydb-cpp-sdk/tools/sdk` as the SDK prefix
in the Windows CMake instructions above.

### Test

Specify a level of parallelism by passing the `-j<level>` option into the command below (e.g. `-j$(nproc)`)

Running all tests:

```bash
ctest -j$(nproc) --preset all
```

Running unit tests only:

```bash
ctest -j$(nproc) --preset unit
```

Running integration tests only:

```bash
ctest -j$(nproc) --preset integration
```

### Presets

#### Configure presets

| Preset | Build type | Compiler | Tests & examples |
|---|---|---|---|
| `release-clang` | Release | Clang | No |
| `release-gcc` | Release | GCC | No |
| `release-test-clang` | Release | Clang | Yes |
| `release-test-gcc` | Release | GCC | Yes |
| `debug-clang` | Debug | Clang | No |
| `debug-gcc` | Debug | GCC | No |
| `debug-test-clang` | Debug | Clang | Yes |
| `debug-test-gcc` | Debug | GCC | Yes |

#### Test presets

| Preset | Tests included | Requires YDB server |
|---|---|---|
| `all` | Unit + Integration | Yes |
| `unit` | Unit only | No |
| `integration` | Integration only | Yes |

Note that some tests use a legacy test library instead of GoogleTest, see `./<test_target> --help` for details. If you need to run only certain test cases, here is an alternative for `--gtest_filter` option:

```bash
cat <<EOF | ./<test_target> --filter-file /dev/fd/0
-ExcludedTestCase
+IncludedTestCase
+IncludedTestCase::TestName
EOF
```
