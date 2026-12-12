param(
    [ValidatePattern('^[A-Za-z0-9 ._-]+$')]
    [string] $DriverName = 'YDB',
    [switch] $Unregister,
    [string] $DriverPath = (Join-Path $PSScriptRoot 'bin\ydb-odbc.dll')
)

$ErrorActionPreference = 'Stop'
if ([Runtime.InteropServices.RuntimeInformation]::ProcessArchitecture -ne 'X64') {
    throw 'Use an elevated x64 PowerShell.'
}

$driverRoot = 'HKLM:\SOFTWARE\ODBC\ODBCINST.INI'
$driverKey = Join-Path $driverRoot $DriverName
$driverList = Join-Path $driverRoot 'ODBC Drivers'
$dll = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($DriverPath)

if ($Unregister) {
    if (Test-Path -LiteralPath $driverKey) {
        if ((Get-ItemPropertyValue -LiteralPath $driverKey -Name Driver) -ne $dll) {
            throw "The registered driver belongs to a different installation: $DriverName"
        }
        Remove-ItemProperty -LiteralPath $driverList -Name $DriverName
        Remove-Item -LiteralPath $driverKey
    }
    return
}

if (-not (Test-Path -LiteralPath $dll -PathType Leaf)) {
    throw "Missing driver DLL: $dll"
}

if (-not (Test-Path -LiteralPath $driverKey)) {
    New-Item -Path $driverKey | Out-Null
}
if (-not (Test-Path -LiteralPath $driverList)) {
    New-Item -Path $driverList | Out-Null
}
Set-ItemProperty -LiteralPath $driverKey -Name Driver -Value $dll
Set-ItemProperty -LiteralPath $driverKey -Name DriverODBCVer -Value '03.00'
Set-ItemProperty -LiteralPath $driverKey -Name ConnectFunctions -Value 'YYN'
Set-ItemProperty -LiteralPath $driverList -Name $DriverName -Value 'Installed'
