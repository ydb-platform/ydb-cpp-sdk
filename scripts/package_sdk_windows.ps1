$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $true

$installed = Join-Path $env:RUNNER_TEMP 'sdk-installed'
$consumer = Join-Path $env:RUNNER_TEMP 'sdk-consumer'
$packageName = "ydb-cpp-sdk-$env:YDB_PACKAGE_VERSION-windows-x64"
$package = Join-Path $PWD "artifacts/$packageName.zip"

cpack --config build/CPackConfig.cmake -B artifacts -D "CPACK_PACKAGE_FILE_NAME=$packageName"

New-Item -ItemType Directory $installed | Out-Null
Push-Location $installed
try {
    cmake -E tar xf $package
} finally {
    Pop-Location
}

foreach ($dependency in 'base64', 'protobuf', 'brotli', 'nayuki-md5') {
    if (-not (Test-Path "$installed/share/licenses/$dependency/LICENSE" -PathType Leaf)) {
        throw "The packaged SDK is missing the $dependency license."
    }
}
if (-not (Test-Path "$installed/share/licenses/nlohmann-json/LICENSE.MIT" -PathType Leaf)) {
    throw 'The packaged SDK is missing the nlohmann/json license.'
}
foreach ($source in 'stpcpy.c', 'strsep.c') {
    if (-not (Test-Path "$installed/share/licenses/libc_compat/$source" -PathType Leaf)) {
        throw "The packaged SDK is missing the notice for $source."
    }
}
if (Test-Path "$installed/bin/curl-config") {
    throw 'The packaged SDK still includes curl-config.'
}
foreach ($file in 'lib/idn.lib', 'lib/idn-source.txt', 'share/licenses/libidn/COPYING.LESSERv3') {
    if (-not (Test-Path "$installed/$file" -PathType Leaf)) {
        throw "The packaged SDK is missing $file."
    }
}
$libidnSource = "$installed/share/sources/libidn"
$libidnBuild = "$env:RUNNER_TEMP/libidn-rebuild"
cmake -S $libidnSource -B $libidnBuild -G Ninja `
    "-DCMAKE_C_COMPILER=$env:YDB_WINDOWS_COMPILER" -DCMAKE_BUILD_TYPE=Release `
    "-DLIBIDN_SOURCE_DIR=$libidnSource"
cmake --build $libidnBuild --parallel

cmake -S tests/deb_package/test_project -B $consumer -G Ninja `
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded `
    -DYDB_TEST_BUNDLED_OTEL=ON `
    "-DCMAKE_C_COMPILER=$env:YDB_WINDOWS_COMPILER" "-DCMAKE_CXX_COMPILER=$env:YDB_WINDOWS_COMPILER" `
    "-DCMAKE_PREFIX_PATH=$installed;$env:YDB_WINDOWS_VCPKG_PREFIX" `
    "-DOPENSSL_ROOT_DIR=$env:YDB_WINDOWS_VCPKG_PREFIX"
cmake --build $consumer --parallel
& "$consumer/test_app.exe"
