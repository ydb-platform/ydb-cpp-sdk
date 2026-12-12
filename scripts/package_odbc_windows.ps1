$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $true

$repo = Split-Path -Parent $PSScriptRoot
$version = [regex]::Match((Get-Content "$repo/src/version.h" -Raw),
    'YDB_SDK_VERSION = "([0-9]+\.[0-9]+\.[0-9]+)"').Groups[1].Value
if (-not $version) {
    throw 'Could not read the SDK version.'
}

$work = [IO.Directory]::CreateTempSubdirectory('ydb-odbc-').FullName
$stage = Join-Path $work 'stage'
$artifacts = Join-Path $repo 'artifacts'
$installed = Join-Path $env:ChocolateyInstall 'lib\ydb-odbc\tools\driver'
$driverKey = 'HKLM:\SOFTWARE\ODBC\ODBCINST.INI\YDB'
$name = "YDB ODBC $([guid]::NewGuid().ToString('N').Substring(0, 12))"
$dsnRoot = 'HKCU:\SOFTWARE\ODBC\ODBC.INI'
$dsnKey = Join-Path $dsnRoot $name
$dsnList = Join-Path $dsnRoot 'ODBC Data Sources'
$endpoint = 'grpc://localhost:2136'
$database = '/local'
$originalPath = $env:PATH

try {
    cmake --install "$repo/build" --prefix $stage --component ydb-odbc
    Copy-Item "$repo/LICENSE" $stage
    Copy-Item "$repo/odbc/packaging/register_windows.ps1" "$stage/register.ps1"
    @'
# YDB ODBC driver for Windows x64

Extract the ZIP to a permanent directory. In elevated x64 PowerShell, run
.\register.ps1. Connect from an x64 ODBC application using
Driver={YDB};Endpoint=grpcs://host:2135;Database=/database.
Run .\register.ps1 -Unregister before deleting the extracted directory.

The driver statically links GNU Libidn and libiconv. Their licenses and
sources are in third_party. The source archive attached to this release
contains the driver, SDK and build recipes needed to relink with changes.
'@ | Set-Content "$stage/README.md"

    $thirdParty = Join-Path $stage 'third_party'
    New-Item -ItemType Directory $thirdParty | Out-Null
    foreach ($line in (Get-Content "$repo/build/CMakeCache.txt")) {
        if ($line -match '^CPM_PACKAGE_(.+)_SOURCE_DIR:INTERNAL=(.+)$') {
            $destination = Join-Path $thirdParty $Matches[1]
            $notices = Get-ChildItem -LiteralPath $Matches[2] -File |
                Where-Object { $_.Name -match '^(license|notice|copying|copyright)(\b|_)' }
            if ($notices) {
                New-Item -ItemType Directory $destination | Out-Null
                $notices | Copy-Item -Destination $destination
            }
        }
    }
    Copy-Item -Recurse "$repo/.cache/ydb-libidn/contrib/libs/libidn" $thirdParty
    Copy-Item "$env:YDB_WINDOWS_VCPKG_PREFIX/share/openssl/copyright" "$thirdParty/openssl.txt"
    Copy-Item "$env:YDB_WINDOWS_VCPKG_PREFIX/share/libiconv/copyright" "$thirdParty/libiconv.txt"
    $iconvPort = "$env:VCPKG_INSTALLATION_ROOT/ports/libiconv"
    Copy-Item -Recurse $iconvPort "$thirdParty/libiconv"
    $iconvVersion = (Get-Content "$iconvPort/vcpkg.json" -Raw | ConvertFrom-Json).version
    $iconvFile = "libiconv-$iconvVersion.tar.gz"
    $iconvHash = [regex]::Match((Get-Content "$iconvPort/portfile.cmake" -Raw),
        'SHA512\s+([a-fA-F0-9]{128})').Groups[1].Value
    $iconvSource = Join-Path $thirdParty $iconvFile
    $cachedSource = "$env:VCPKG_INSTALLATION_ROOT/downloads/$iconvFile"
    if (Test-Path -LiteralPath $cachedSource) {
        Copy-Item -LiteralPath $cachedSource -Destination $iconvSource
    } else {
        & "$env:VCPKG_INSTALLATION_ROOT/vcpkg.exe" x-download $iconvSource "--sha512=$iconvHash" `
            "--url=https://ftp.gnu.org/gnu/libiconv/$iconvFile" `
            "--url=https://www.mirrorservice.org/sites/ftp.gnu.org/gnu/libiconv/$iconvFile"
    }
    if ((Get-FileHash -LiteralPath $iconvSource -Algorithm SHA512).Hash -ne $iconvHash) {
        throw 'GNU libiconv source hash did not match the vcpkg recipe.'
    }

    $zip = Join-Path $work "ydb-odbc-$version-windows-x64.zip"
    cmake -S "$repo/odbc/packaging/cpack" -B "$work/cpack" -G Ninja `
        "-DYDB_ODBC_PACKAGE_STAGE=$stage" "-DYDB_ODBC_PACKAGE_VERSION=$version"
    cpack --config "$work/cpack/CPackConfig.cmake" -B $work
    $templates = Join-Path $repo 'odbc/packaging/chocolatey'
    $package = Join-Path $work 'chocolatey'
    $tools = Join-Path $package 'tools'
    New-Item -ItemType Directory $tools -Force | Out-Null
    Copy-Item "$templates/ydb-odbc.nuspec" $package
    Copy-Item "$templates/chocolateyUninstall.ps1" $tools
    Copy-Item "$repo/LICENSE" "$tools/LICENSE.txt"
    Copy-Item -LiteralPath $zip -Destination "$tools/ydb-odbc.zip"
    $sha256 = (Get-FileHash -LiteralPath $zip -Algorithm SHA256).Hash
    (Get-Content "$templates/chocolateyInstall.ps1.in" -Raw).Replace('@ARCHIVE_SHA256@', $sha256) |
        Set-Content -LiteralPath "$tools/chocolateyInstall.ps1"
    @(
        "Embedded ydb-odbc.zip SHA-256: $sha256"
        'Third-party notices and GNU Libidn/libiconv sources are included in the ZIP.'
    ) | Set-Content -LiteralPath "$tools/VERIFICATION.txt"

    $upgradeFeed = Join-Path $work 'upgrade-feed'
    New-Item -ItemType Directory $upgradeFeed | Out-Null
    choco pack "$package/ydb-odbc.nuspec" --version=0.0.1 "--output-directory=$upgradeFeed"
    choco pack "$package/ydb-odbc.nuspec" "--version=$version" "--output-directory=$work"

    $smoke = Join-Path $work 'smoke.exe'
    & $env:YDB_WINDOWS_COMPILER /nologo /EHsc /MT "/Fo$work/smoke.obj" "/Fe$smoke" "$repo/odbc/packaging/smoke.cpp" /link odbc32.lib legacy_stdio_definitions.lib

    choco install ydb-odbc --version=0.0.1 "--source=$upgradeFeed" --yes --no-progress
    try {
        $dll = Join-Path $installed 'bin\ydb-odbc.dll'
        if ((Get-ItemPropertyValue -LiteralPath $driverKey -Name Driver) -ne $dll) {
            throw 'The Chocolatey package did not register the installed driver.'
        }
        $obsolete = Join-Path $installed 'obsolete-driver-file.txt'
        Set-Content -LiteralPath $obsolete -Value 'obsolete'

        $installScript = Join-Path (Split-Path -Parent $installed) 'chocolateyInstall.ps1'
        $installedHash = (Get-FileHash -LiteralPath $dll).Hash
        & {
            function Get-ChecksumValid {}
            function Get-ChocolateyUnzip { throw 'Simulated extraction failure' }
            try {
                & $installScript
                throw 'Expected extraction to fail.'
            } catch {
                if ($_.Exception.Message -ne 'Simulated extraction failure') { throw }
            }
        }
        if ((Get-FileHash -LiteralPath $dll).Hash -ne $installedHash -or
                (Get-ItemPropertyValue -LiteralPath $driverKey -Name Driver) -ne $dll) {
            throw 'The failed upgrade changed the installed driver.'
        }

        New-Item -Path $dsnKey -Force | Out-Null
        if (-not (Test-Path -LiteralPath $dsnList)) {
            New-Item -Path $dsnList | Out-Null
        }
        Set-ItemProperty -LiteralPath $dsnKey -Name Driver -Value $dll
        Set-ItemProperty -LiteralPath $dsnKey -Name Endpoint -Value $endpoint
        Set-ItemProperty -LiteralPath $dsnKey -Name Database -Value $database
        Set-ItemProperty -LiteralPath $dsnList -Name $name -Value 'YDB'

        choco upgrade ydb-odbc "--version=$version" "--source=$work" --yes --no-progress
        if (Test-Path -LiteralPath $obsolete) {
            throw 'The Chocolatey upgrade left an obsolete driver file.'
        }

        # Exercise the installed DLL with only Windows system DLLs on PATH.
        $env:PATH = "$env:SystemRoot\System32;$env:SystemRoot"
        & $smoke "Driver={YDB};Endpoint=$endpoint;Database=$database" --load-only
        & $smoke "DSN=$name" --load-only
    } finally {
        $env:PATH = $originalPath
        choco uninstall ydb-odbc --yes --no-progress
    }
    if ((Test-Path -LiteralPath $driverKey) -or (Test-Path -LiteralPath $installed)) {
        throw 'Chocolatey did not remove the driver registration and files.'
    }
    New-Item -ItemType Directory -Force $artifacts | Out-Null
    Copy-Item -LiteralPath "$work/ydb-odbc.$version.nupkg" -Destination $artifacts
} finally {
    Remove-ItemProperty -LiteralPath $dsnList -Name $name -ErrorAction SilentlyContinue
    Remove-Item -LiteralPath $dsnKey -ErrorAction SilentlyContinue
    Remove-Item -LiteralPath $work -Recurse -Force
}
