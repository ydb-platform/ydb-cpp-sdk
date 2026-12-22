param(
    [Parameter(Mandatory)][ValidatePattern('^[A-Za-z0-9][A-Za-z0-9 ._-]{0,31}$')][string] $Name,
    [Parameter(Mandatory)][string] $Endpoint,
    [Parameter(Mandatory)][string] $Database
)

$ErrorActionPreference = 'Stop'
$dll = Get-ItemPropertyValue -LiteralPath 'HKLM:\SOFTWARE\ODBC\ODBCINST.INI\YDB' -Name Driver
$root = 'HKCU:\SOFTWARE\ODBC\ODBC.INI'
$key = Join-Path $root $Name
$list = Join-Path $root 'ODBC Data Sources'
if ($Name -in 'ODBC Data Sources', 'ODBC' -or (Test-Path -LiteralPath $key)) {
    throw "Invalid or existing DSN: $Name"
}
if (-not (Test-Path -LiteralPath $list)) {
    New-Item -Path $list -Force | Out-Null
}
New-Item -Path $key | Out-Null
try {
    Set-ItemProperty -LiteralPath $key -Name Driver -Value $dll
    Set-ItemProperty -LiteralPath $key -Name Endpoint -Value $Endpoint
    Set-ItemProperty -LiteralPath $key -Name Database -Value $Database
    Set-ItemProperty -LiteralPath $list -Name $Name -Value 'YDB'
} catch {
    Remove-Item -LiteralPath $key
    throw
}
