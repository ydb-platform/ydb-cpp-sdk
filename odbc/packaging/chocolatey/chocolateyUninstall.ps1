$ErrorActionPreference = 'Stop'
& (Join-Path $PSScriptRoot 'driver\register.ps1') -Unregister
