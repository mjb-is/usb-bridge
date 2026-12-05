# Build the usb-bridge Windows installers with WiX Toolset 3.14:
# usb-bridge-<version>-x64.msi (usb-bridge itself) and
# usb-bridge-setup-<version>-x64.exe (usbip-win2 when missing, then the MSI).
#   build-msi.ps1 -Version 0.2.0 -BinDir <folder> [-Wix <wix bin folder>] [-Out <folder>]
# BinDir holds usbbridge.exe and usbbridge-gui.exe (cross built on Linux:
# scripts/windows-bin.sh). The usbip-win2 installer is downloaded once into
# BinDir and checked against its pinned SHA-256 (the digest GitHub publishes
# for the release asset); a file that does not match is refused.
param(
    [Parameter(Mandatory = $true)][string]$Version,
    [Parameter(Mandatory = $true)][string]$BinDir,
    [string]$Wix = 'C:\Program Files (x86)\WiX Toolset v3.14\bin',
    [string]$Out = ''
)
$ErrorActionPreference = 'Stop'
$UsbipVersion = '0.9.8.1'
$UsbipUrl = "https://github.com/vadimgrn/usbip-win2/releases/download/v.$UsbipVersion/USBip-$UsbipVersion-x64.exe"
$UsbipSha256 = '38CAD6D4432B52D5BB9409D9AD03B72FDFFC4ADA4CD3A48FBECA1A2752A8518A'

$src = $PSScriptRoot
$repo = (Resolve-Path (Join-Path $src '..\..')).Path
$BinDir = (Resolve-Path $BinDir).Path
if ($Out -eq '') { $Out = Join-Path $repo 'dist' }
New-Item -ItemType Directory -Force -Path $Out | Out-Null
foreach ($f in 'usbbridge.exe', 'usbbridge-gui.exe') {
    if (-not (Test-Path (Join-Path $BinDir $f))) { throw "missing $f in $BinDir" }
}
# MSI versions are three numbers; drop any pre-release part (0.2.0-rc.1 -> 0.2.0).
$msiVersion = ($Version -split '[-+]')[0]

$setup = Join-Path $BinDir "USBip-$UsbipVersion-x64.exe"
if (-not (Test-Path $setup)) {
    [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
    Invoke-WebRequest -Uri $UsbipUrl -OutFile $setup -UseBasicParsing
}
$sum = (Get-FileHash $setup -Algorithm SHA256).Hash
if ($sum -ne $UsbipSha256) {
    Remove-Item $setup -Force
    throw "usbip-win2 installer SHA-256 $sum does not match the pinned $UsbipSha256"
}
Copy-Item (Join-Path $repo 'LICENSE') (Join-Path $BinDir 'LICENSE.txt') -Force
Copy-Item (Join-Path $repo 'README.md') (Join-Path $BinDir 'README.txt') -Force
Copy-Item (Join-Path $src 'LICENSE-usbip-win2.txt') (Join-Path $BinDir 'LICENSE-usbip-win2.txt') -Force

$obj = Join-Path $env:TEMP "usbbridge-msi-obj"
New-Item -ItemType Directory -Force -Path $obj | Out-Null
$defs = @("-dVersion=$msiVersion", "-dBinDir=$BinDir", "-dSrcDir=$src", "-dUsbipSetup=$setup", "-dUsbipVersion=$UsbipVersion")
& (Join-Path $Wix 'candle.exe') -nologo -arch x64 -ext WixUtilExtension -ext WixFirewallExtension -ext WixUIExtension `
    @defs -out "$obj\" (Join-Path $src 'usb-bridge.wxs') (Join-Path $src 'ui.wxs')
if ($LASTEXITCODE -ne 0) { throw "candle failed ($LASTEXITCODE)" }
$msi = Join-Path $Out "usb-bridge-$Version-x64.msi"
# ICE43 and ICE57 flag the Start menu shortcut because the folder could be per
# user; this package is per machine only (ALLUSERS=1), where it is correct.
# ICE61 flags AllowSameVersionUpgrades, which is deliberate (a rebuilt
# package of the same version replaces the installed one).
& (Join-Path $Wix 'light.exe') -nologo -ext WixUtilExtension -ext WixFirewallExtension -ext WixUIExtension `
    -cultures:en-us -spdb -sice:ICE43 -sice:ICE57 -sice:ICE61 -out $msi "$obj\usb-bridge.wixobj" "$obj\ui.wixobj"
if ($LASTEXITCODE -ne 0) { throw "light failed ($LASTEXITCODE)" }
"built $msi"

# The setup program: usbip-win2 first (when missing), then the MSI.
& (Join-Path $Wix 'candle.exe') -nologo -arch x64 -ext WixBalExtension -ext WixUtilExtension `
    @defs "-dMsi=$msi" -out "$obj\" (Join-Path $src 'bundle.wxs')
if ($LASTEXITCODE -ne 0) { throw "candle (bundle) failed ($LASTEXITCODE)" }
$setupExe = Join-Path $Out "usb-bridge-setup-$Version-x64.exe"
& (Join-Path $Wix 'light.exe') -nologo -ext WixBalExtension -ext WixUtilExtension -spdb -out $setupExe "$obj\bundle.wixobj"
if ($LASTEXITCODE -ne 0) { throw "light (bundle) failed ($LASTEXITCODE)" }
"built $setupExe"
Remove-Item $obj -Recurse -Force
foreach ($f in $msi, $setupExe) { "sha256 $((Get-FileHash $f -Algorithm SHA256).Hash)  $(Split-Path $f -Leaf)" }
