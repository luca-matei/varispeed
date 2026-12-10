# Varispeed for Windows: installs a build of Varispeed (no installer needed).
#
#   powershell -ExecutionPolicy Bypass -File windows\install.ps1 [-From <folder with the built files>]
#
# Copies the driver and the app to C:\Program Files\Varispeed, registers the ASIO driver, adds
# a Start menu shortcut, and opens the app. Asks for administrator rights (to register the
# driver). It never changes your default audio devices or touches any other driver.
param([string]$From = "")
$ErrorActionPreference = "Stop"

$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin) {
    $argList = @("-NoProfile", "-ExecutionPolicy", "Bypass", "-File", "`"$PSCommandPath`"")
    if ($From) { $argList += @("-From", "`"$From`"") }
    Start-Process powershell -Verb RunAs -ArgumentList $argList -Wait
    exit
}

# Where are the built files?
$root = Split-Path -Parent $PSScriptRoot
$candidates = @($From, $PSScriptRoot, "$root\build\windows\Release", "$root\build\windows-mingw") | Where-Object { $_ }
$src = $candidates | Where-Object { Test-Path (Join-Path $_ "VarispeedASIO.dll") } | Select-Object -First 1
if (-not $src) {
    Write-Host "Couldn't find VarispeedASIO.dll. Build first (windows\build.ps1), or pass -From <folder>." -ForegroundColor Red
    Read-Host "Press Return to close"
    exit 1
}

$dest = Join-Path $env:ProgramFiles "Varispeed"
Write-Host "==> Installing Varispeed from $src to $dest"
Get-Process Varispeed -ErrorAction SilentlyContinue | Stop-Process -Force
Start-Sleep -Milliseconds 500
New-Item -ItemType Directory -Force -Path $dest | Out-Null
try {
    foreach ($f in @("VarispeedASIO.dll", "Varispeed.exe", "vsasiohost.exe")) {
        if (Test-Path (Join-Path $src $f)) { Copy-Item (Join-Path $src $f) $dest -Force }
    }
} catch {
    Write-Host "Couldn't replace the files: is your DAW still open with the Varispeed driver? Close it and run this again." -ForegroundColor Red
    Read-Host "Press Return to close"
    exit 1
}

Write-Host "==> Registering the ASIO driver"
$p = Start-Process regsvr32.exe -ArgumentList "/s", "`"$dest\VarispeedASIO.dll`"" -Wait -PassThru
if ($p.ExitCode -ne 0) {
    Write-Host "Registering the driver failed (regsvr32 exit code $($p.ExitCode))." -ForegroundColor Red
    Read-Host "Press Return to close"
    exit 1
}

$shortcut = Join-Path $env:ProgramData "Microsoft\Windows\Start Menu\Programs\Varispeed.lnk"
$shell = New-Object -ComObject WScript.Shell
$lnk = $shell.CreateShortcut($shortcut)
$lnk.TargetPath = "$dest\Varispeed.exe"
$lnk.WorkingDirectory = $dest
$lnk.Description = "Tape-style varispeed for your DAW"
$lnk.Save()

Write-Host ""
Write-Host "==> Done. Opening Varispeed (look for the dial icon in the notification area, by the clock)."
Write-Host "    In your DAW's audio settings, choose the 'Varispeed' ASIO driver."
# Start it as you, not as administrator (drag and drop into your DAW needs that).
Start-Process explorer.exe "`"$dest\Varispeed.exe`""
Start-Sleep -Seconds 2
