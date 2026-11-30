$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $true

$stage = Join-Path $env:RUNNER_TEMP 'sdk-stage'
$installed = Join-Path $env:RUNNER_TEMP 'sdk-installed'
$consumer = Join-Path $env:RUNNER_TEMP 'sdk-consumer'
$artifacts = New-Item -ItemType Directory -Force artifacts
$package = Join-Path $artifacts.FullName "ydb-cpp-sdk-$env:YDB_PACKAGE_VERSION-windows-x64.zip"

cmake --install build --prefix $stage
New-Item -ItemType Directory -Force "$stage/share/licenses/ydb-cpp-sdk" | Out-Null
Copy-Item LICENSE "$stage/share/licenses/ydb-cpp-sdk"
Copy-Item $env:YDB_WINDOWS_LIBIDN_LIBRARY "$stage/lib"
foreach ($header in @('idna.h', 'idn-int.h')) {
    Copy-Item "$env:YDB_WINDOWS_LIBIDN_INCLUDE_DIR/$header" "$stage/include"
}
New-Item -ItemType Directory -Force "$stage/share/licenses/libidn" | Out-Null
Copy-Item "$env:YDB_WINDOWS_LIBIDN_INCLUDE_DIR/../COPYING*" "$stage/share/licenses/libidn"

Push-Location $stage
try {
    cmake -E tar cf $package --format=zip .
} finally {
    Pop-Location
}

New-Item -ItemType Directory $installed | Out-Null
Push-Location $installed
try {
    cmake -E tar xf $package
} finally {
    Pop-Location
}

cmake -S tests/deb_package/test_project -B $consumer -G Ninja `
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded `
    "-DCMAKE_C_COMPILER=$env:YDB_WINDOWS_COMPILER" "-DCMAKE_CXX_COMPILER=$env:YDB_WINDOWS_COMPILER" `
    "-DCMAKE_PREFIX_PATH=$installed;$env:YDB_WINDOWS_VCPKG_PREFIX" `
    "-DOPENSSL_ROOT_DIR=$env:YDB_WINDOWS_VCPKG_PREFIX"
cmake --build $consumer --parallel
& "$consumer/test_app.exe"
