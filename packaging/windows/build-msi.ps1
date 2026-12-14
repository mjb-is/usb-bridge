# Build the usb-bridge Windows installers with WiX Toolset 3.14:
# usb-bridge-<version>-<arch>.msi (usb-bridge itself) and
# usb-bridge-setup-<version>-<arch>.exe (usbip-win2 when missing, usbipd-win
# when sharing is chosen, then the MSI).
#   build-msi.ps1 -Version 0.2.0 -BinDir <folder> [-Arch x64|arm64] [-Wix <wix bin folder>] [-Out <folder>]
# BinDir holds usbbridge.exe, usbbridge-gui.exe and usbbridge-tray.exe for that architecture
# (cross built on Linux: scripts/windows-bin.sh VERSION ARCH). The usbip-win2
# and usbipd-win installers are downloaded once into BinDir and checked
# against their pinned SHA-256 (the digests GitHub publishes for the release
# assets); a file that does not match is refused.
param(
    [Parameter(Mandatory = $true)][string]$Version,
    [Parameter(Mandatory = $true)][string]$BinDir,
    [ValidateSet('x64', 'arm64')][string]$Arch = 'x64',
    [string]$Wix = 'C:\Program Files (x86)\WiX Toolset v3.14\bin',
    [string]$Out = ''
)
$ErrorActionPreference = 'Stop'

# Pinned driver installers. To update: change the version and paste the
# digests from https://api.github.com/repos/<owner>/<repo>/releases (field
# "digest" of each asset), then update LICENSE-usbipd-win.txt (source link).
$UsbipVersion = '0.9.8.1'   # https://github.com/vadimgrn/usbip-win2 (BSD-2-Clause)
$UsbipSha256 = @{
    x64   = '38CAD6D4432B52D5BB9409D9AD03B72FDFFC4ADA4CD3A48FBECA1A2752A8518A'
    arm64 = 'CAB7FF97F79275EEB5C5B8BB2EB3111FF6B6C4EEAD07D9BEC9BE5BD1E3A35800'
}
$UsbipdVersion = '5.3.0'    # https://github.com/dorssel/usbipd-win (GPL-3.0-only)
$UsbipdSha256 = @{
    x64   = '1C984914AEC944DE19B64EFF232421439629699F8138E3DDC29301175BC6D938'
    arm64 = 'EFD7C4EB99B144C1623E616064A7B262F83D0994B0D7FDE16C95D4B07528B24D'
}

$src = $PSScriptRoot
$repo = (Resolve-Path (Join-Path $src '..\..')).Path
$BinDir = (Resolve-Path $BinDir).Path
if ($Out -eq '') { $Out = Join-Path $repo 'dist' }
New-Item -ItemType Directory -Force -Path $Out | Out-Null
foreach ($f in 'usbbridge.exe', 'usbbridge-gui.exe', 'usbbridge-tray.exe') {
    if (-not (Test-Path (Join-Path $BinDir $f))) { throw "missing $f in $BinDir" }
}
# MSI versions are three numbers; drop any pre-release part (0.2.0-rc.1 -> 0.2.0).
$msiVersion = ($Version -split '[-+]')[0]

# Download (once) and check a pinned installer.
function Get-Pinned([string]$Url, [string]$File, [string]$Sha256) {
    $path = Join-Path $BinDir $File
    if (-not (Test-Path $path)) {
        [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
        Invoke-WebRequest -Uri $Url -OutFile $path -UseBasicParsing
    }
    $sum = (Get-FileHash $path -Algorithm SHA256).Hash
    if ($sum -ne $Sha256) {
        Remove-Item $path -Force
        throw "$File SHA-256 $sum does not match the pinned $Sha256"
    }
    return $path
}
$setup = Get-Pinned "https://github.com/vadimgrn/usbip-win2/releases/download/v.$UsbipVersion/USBip-$UsbipVersion-$Arch.exe" `
    "USBip-$UsbipVersion-$Arch.exe" $UsbipSha256[$Arch]
$usbipdMsi = Get-Pinned "https://github.com/dorssel/usbipd-win/releases/download/v$UsbipdVersion/usbipd-win_${UsbipdVersion}_$Arch.msi" `
    "usbipd-win_${UsbipdVersion}_$Arch.msi" $UsbipdSha256[$Arch]

Copy-Item (Join-Path $repo 'LICENSE') (Join-Path $BinDir 'LICENSE.txt') -Force
Copy-Item (Join-Path $repo 'README.md') (Join-Path $BinDir 'README.txt') -Force
Copy-Item (Join-Path $src 'LICENSE-usbip-win2.txt') (Join-Path $BinDir 'LICENSE-usbip-win2.txt') -Force
Copy-Item (Join-Path $src 'LICENSE-usbipd-win.txt') (Join-Path $BinDir 'LICENSE-usbipd-win.txt') -Force

# The bootstrapper only finds a broken theme at run time (it exits with
# 0x6e and no window), so check it here.
try { [xml](Get-Content -Raw (Join-Path $src 'theme.xml')) | Out-Null } catch { throw "theme.xml is not valid XML: $_" }

$obj = Join-Path $env:TEMP "usbbridge-msi-obj-$Arch"
New-Item -ItemType Directory -Force -Path $obj | Out-Null
$defs = @("-dVersion=$msiVersion", "-dBinDir=$BinDir", "-dSrcDir=$src", "-dArch=$Arch",
    "-dUsbipSetup=$setup", "-dUsbipVersion=$UsbipVersion", "-dUsbipdMsi=$usbipdMsi", "-dUsbipdVersion=$UsbipdVersion")
& (Join-Path $Wix 'candle.exe') -nologo -arch $Arch -ext WixUtilExtension -ext WixFirewallExtension -ext WixUIExtension `
    @defs -out "$obj\" (Join-Path $src 'usb-bridge.wxs') (Join-Path $src 'ui.wxs')
if ($LASTEXITCODE -ne 0) { throw "candle failed ($LASTEXITCODE)" }
$msi = Join-Path $Out "usb-bridge-$Version-$Arch.msi"
# ICE43 and ICE57 flag the Start menu shortcut because the folder could be per
# user; this package is per machine only (ALLUSERS=1), where it is correct.
# ICE61 flags AllowSameVersionUpgrades, which is deliberate (a rebuilt
# package of the same version replaces the installed one).
& (Join-Path $Wix 'light.exe') -nologo -ext WixUtilExtension -ext WixFirewallExtension -ext WixUIExtension `
    -cultures:en-us -spdb -sice:ICE43 -sice:ICE57 -sice:ICE61 -out $msi "$obj\usb-bridge.wixobj" "$obj\ui.wixobj"
if ($LASTEXITCODE -ne 0) { throw "light failed ($LASTEXITCODE)" }
"built $msi"

# The setup program. The Burn engine is the same x86 program for both
# architectures (it runs under emulation on ARM64); -arch only sets search
# defaults here, so the bundle is compiled as x64 for both. Its packages and
# its architecture check come from -dArch.
& (Join-Path $Wix 'candle.exe') -nologo -arch x64 -ext WixBalExtension -ext WixUtilExtension `
    @defs "-dMsi=$msi" -out "$obj\" (Join-Path $src 'bundle.wxs')
if ($LASTEXITCODE -ne 0) { throw "candle (bundle) failed ($LASTEXITCODE)" }
$setupExe = Join-Path $Out "usb-bridge-setup-$Version-$Arch.exe"
& (Join-Path $Wix 'light.exe') -nologo -ext WixBalExtension -ext WixUtilExtension -spdb -out $setupExe "$obj\bundle.wixobj"
if ($LASTEXITCODE -ne 0) { throw "light (bundle) failed ($LASTEXITCODE)" }
"built $setupExe"
Remove-Item $obj -Recurse -Force
foreach ($f in $msi, $setupExe) { "sha256 $((Get-FileHash $f -Algorithm SHA256).Hash)  $(Split-Path $f -Leaf)" }
