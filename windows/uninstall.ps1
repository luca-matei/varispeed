# Varispeed for Windows: removes what install.ps1 installed. Your recordings are never deleted.
#
#   powershell -ExecutionPolicy Bypass -File windows\uninstall.ps1
#
# (If you used VarispeedSetup.exe, uninstall from Settings > Apps instead.)
$ErrorActionPreference = "Continue"

$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin) {
    Start-Process powershell -Verb RunAs -ArgumentList @("-NoProfile", "-ExecutionPolicy", "Bypass", "-File", "`"$PSCommandPath`"") -Wait
    exit
}

$dest = Join-Path $env:ProgramFiles "Varispeed"
Get-Process Varispeed -ErrorAction SilentlyContinue | Stop-Process -Force
if (Test-Path "$dest\VarispeedASIO.dll") {
    Start-Process regsvr32.exe -ArgumentList "/u", "/s", "`"$dest\VarispeedASIO.dll`"" -Wait
}
Remove-Item "$env:ProgramData\Microsoft\Windows\Start Menu\Programs\Varispeed.lnk" -ErrorAction SilentlyContinue
Remove-Item -Recurse -Force $dest -ErrorAction SilentlyContinue
if (Test-Path $dest) {
    Write-Host "Some files are in use (is a DAW open with the Varispeed driver?). Close it and run this again." -ForegroundColor Yellow
}
Remove-ItemProperty -Path "HKCU:\Software\Microsoft\Windows\CurrentVersion\Run" -Name "Varispeed" -ErrorAction SilentlyContinue
Remove-Item -Path "HKCU:\Software\Varispeed" -Recurse -ErrorAction SilentlyContinue
Write-Host "Varispeed removed. Your recordings were not touched."
Start-Sleep -Seconds 2
