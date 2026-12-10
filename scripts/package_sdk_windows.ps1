$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $true

$consumer = Join-Path $env:RUNNER_TEMP 'sdk-consumer'
$artifacts = Join-Path $PWD 'artifacts'
$packageName = "ydb-cpp-sdk-$env:YDB_PACKAGE_VERSION-windows-x64"
$package = Join-Path $artifacts "$packageName.zip"

cpack --config build/CPackConfig.cmake -B $artifacts -D "CPACK_PACKAGE_FILE_NAME=$packageName"

$templates = Join-Path $PWD 'packaging/chocolatey'
$stage = Join-Path $env:RUNNER_TEMP 'sdk-chocolatey'
$tools = Join-Path $stage 'tools'
$nuspec = Join-Path $stage 'ydb-cpp-sdk.nuspec'
New-Item -ItemType Directory -Force $tools | Out-Null
Copy-Item "$templates/ydb-cpp-sdk.nuspec" $nuspec
Copy-Item LICENSE "$tools/LICENSE.txt"
$installScript = Get-Content "$templates/chocolateyInstall.ps1.in" -Raw

function New-SdkChocolateyPackage($archive, $version, $outputDirectory) {
    $sha256 = (Get-FileHash -LiteralPath $archive -Algorithm SHA256).Hash
    Copy-Item -LiteralPath $archive -Destination "$tools/ydb-cpp-sdk.zip" -Force
    $installScript.Replace('@ARCHIVE_SHA256@', $sha256) |
        Set-Content -LiteralPath "$tools/chocolateyInstall.ps1"
    @(
        "Official ZIP: https://github.com/ydb-platform/ydb-cpp-sdk/releases/download/v$version/$(Split-Path -Leaf $archive)"
        "SHA-256: $sha256"
        'Use Get-FileHash -Algorithm SHA256 to verify the embedded ZIP against the official download.'
        'Third-party notices and Libidn sources are included in the ZIP.'
    ) | Set-Content -LiteralPath "$tools/VERIFICATION.txt"
    choco pack $nuspec "--version=$version" "--output-directory=$outputDirectory"
}

# Install a small older package to exercise upgrade and stale-file cleanup.
$upgradeFeed = Join-Path $env:RUNNER_TEMP 'sdk-upgrade-feed'
New-Item -ItemType Directory $upgradeFeed | Out-Null
$obsoleteFile = Join-Path $stage 'obsolete-sdk-file.txt'
$oldArchive = Join-Path $stage 'older-sdk.zip'
Set-Content -LiteralPath $obsoleteFile -Value 'obsolete'
Compress-Archive -LiteralPath $obsoleteFile -DestinationPath $oldArchive
New-SdkChocolateyPackage $oldArchive '0.0.1' $upgradeFeed
New-SdkChocolateyPackage $package $env:YDB_PACKAGE_VERSION $artifacts

choco install ydb-cpp-sdk --version=0.0.1 "--source=$upgradeFeed" --yes --no-progress
$installed = Join-Path $env:ChocolateyInstall 'lib/ydb-cpp-sdk/tools/sdk'
$obsoleteInstalled = Join-Path $installed 'obsolete-sdk-file.txt'
if (-not (Test-Path -LiteralPath $obsoleteInstalled -PathType Leaf)) {
    throw 'The older Chocolatey package did not install.'
}
choco upgrade ydb-cpp-sdk "--source=$artifacts" --yes --no-progress
if (Test-Path -LiteralPath $obsoleteInstalled) {
    throw 'The Chocolatey upgrade left an obsolete SDK file.'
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

# A later prefix with zstd.lib must not shadow the SDK's zstd_static.lib.
$externalZstd = Join-Path $env:RUNNER_TEMP 'external-zstd'
New-Item -ItemType Directory -Force "$externalZstd/lib" | Out-Null
Set-Content -LiteralPath "$externalZstd/lib/zstd.lib" -Value 'Unexpected external Zstd library'

cmake -S tests/deb_package/test_project -B $consumer -G Ninja `
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded `
    -DYDB_TEST_BUNDLED_OTEL=ON `
    "-DCMAKE_C_COMPILER=$env:YDB_WINDOWS_COMPILER" "-DCMAKE_CXX_COMPILER=$env:YDB_WINDOWS_COMPILER" `
    "-DCMAKE_PREFIX_PATH=$installed;$externalZstd;$env:YDB_WINDOWS_VCPKG_PREFIX" `
    "-DOPENSSL_ROOT_DIR=$env:YDB_WINDOWS_VCPKG_PREFIX"
cmake --build $consumer --parallel
& "$consumer/test_app.exe"

choco uninstall ydb-cpp-sdk --yes --no-progress
if (Test-Path -LiteralPath $installed) {
    throw 'Chocolatey did not remove the installed SDK.'
}
