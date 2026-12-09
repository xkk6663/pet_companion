$ErrorActionPreference = 'Continue'
Set-Location 'C:\Users\xiao1\Desktop\esp32\pet_companion'
. 'C:\Espressif\tools\Microsoft.v6.1.PowerShell_profile.ps1'
if (Test-Path '.\tools\idf_env.local.ps1') { . '.\tools\idf_env.local.ps1' }
Remove-Item -Force '.\build_now.log' -ErrorAction SilentlyContinue
$sw = [Diagnostics.Stopwatch]::StartNew()
idf.py build *> build_now.log
$rc = $LASTEXITCODE
"EXIT=$rc ELAPSED=$([int]$sw.Elapsed.TotalSeconds)s" | Out-File -Append -Encoding utf8 build_now.log
