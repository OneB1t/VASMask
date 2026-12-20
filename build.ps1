# Builds the shim DLL (zig cc) and the Go tester into dist\ (64-bit, VW D-PDU
# API, HEX-V2) and dist\x86\ (32-bit, Softing D-PDU API). Same steps as build.sh.
# Requires zig and go on PATH (or $env:ZIG pointing to zig.exe).
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot
$zig = if ($env:ZIG) { $env:ZIG } else { 'zig' }

function Run([string]$exe, [string[]]$argv) {
	& $exe @argv
	if ($LASTEXITCODE -ne 0) { throw "$exe failed with exit code $LASTEXITCODE" }
}

New-Item -ItemType Directory -Force dist, dist\x86, build | Out-Null

Run $zig @('cc', '-target', 'x86-windows-gnu', '-O2', '-shared', '-Wall',
	'-o', 'dist\x86\PDUAPI_VAS6154_Shim.dll', 'shim\shim.c', 'shim\shim.def')
# x64 has no stdcall name decoration: export the plain names.
(Get-Content shim\shim.def) -replace ' = .*', '' | Set-Content -Encoding ascii build\shim64.def
Run $zig @('cc', '-target', 'x86_64-windows-gnu', '-O2', '-shared', '-Wall',
	'-o', 'dist\PDUAPI_VAS6154_Shim.dll', 'shim\shim.c', 'build\shim64.def', 'shim\shim64.rc')
Remove-Item dist\x86\*.lib, dist\x86\*.pdb, dist\*.lib, dist\*.pdb -ErrorAction SilentlyContinue

# HEX-V2 J2534 driver (32-bit: the VW D-PDU API loads J2534 drivers in its
# 32-bit protocol layer) for the 64-bit VW D-PDU API path.
New-Item -ItemType Directory -Force dist\hexcan | Out-Null
Run $zig @('cc', '-target', 'x86-windows-gnu', '-O2', '-shared', '-Wall',
	'-o', 'dist\hexcan\VASMask_HEXCAN.dll', 'hexcan\hexcan_j2534.c', 'j2534\j2534_core.c', 'hexcan\hexcan.def')
Run $zig @('cc', '-target', 'x86-windows-gnu', '-O2', '-Wall',
	'-o', 'dist\hexcan\hexcan_test.exe', 'hexcan\test\hexcan_test.c')
Remove-Item dist\hexcan\*.lib, dist\hexcan\*.pdb -ErrorAction SilentlyContinue
Copy-Item hexcan\PROTOCOL.md dist\hexcan\
if (-not (Test-Path dist\hexcan\hexcan.ini)) { Copy-Item hexcan\hexcan.ini dist\hexcan\ }

# iCar / ELM327 J2534 driver (experimental), same core, 32-bit for the same reason.
New-Item -ItemType Directory -Force dist\elmcan | Out-Null
Run $zig @('cc', '-target', 'x86-windows-gnu', '-O2', '-shared', '-Wall',
	'-o', 'dist\elmcan\VASMask_ELMCAN.dll', 'elmcan\elmcan_j2534.c', 'j2534\j2534_core.c', 'elmcan\elmcan.def')
Run $zig @('cc', '-target', 'x86-windows-gnu', '-O2', '-Wall', '-DELMCAN',
	'-o', 'dist\elmcan\elmcan_test.exe', 'hexcan\test\hexcan_test.c')
Remove-Item dist\elmcan\*.lib, dist\elmcan\*.pdb -ErrorAction SilentlyContinue
if (-not (Test-Path dist\elmcan\elmcan.ini)) { Copy-Item elmcan\elmcan.ini dist\elmcan\ }

# SLCAN (CANable, USBtin, Lawicel CANUSB...) J2534 driver, same core, 32-bit for the same reason.
New-Item -ItemType Directory -Force dist\slcan | Out-Null
Run $zig @('cc', '-target', 'x86-windows-gnu', '-O2', '-shared', '-Wall',
	'-o', 'dist\slcan\VASMask_SLCAN.dll', 'slcan\slcan_j2534.c', 'j2534\j2534_core.c', 'slcan\slcan.def')
Run $zig @('cc', '-target', 'x86-windows-gnu', '-O2', '-Wall', '-DSLCAN',
	'-o', 'dist\slcan\slcan_test.exe', 'hexcan\test\hexcan_test.c')
Remove-Item dist\slcan\*.lib, dist\slcan\*.pdb -ErrorAction SilentlyContinue
if (-not (Test-Path dist\slcan\slcan.ini)) { Copy-Item slcan\slcan.ini dist\slcan\ }

if (-not (Test-Path dist\x86\vas6154shim.ini)) { Copy-Item shim\vas6154shim.ini dist\x86\ }
if (-not (Test-Path dist\vas6154shim.ini)) { Copy-Item shim\vas6154shim64.ini dist\vas6154shim.ini }

$version = (Get-Content VERSION -Raw).Trim()
$ldflags = "-H windowsgui -X main.version=$version"
$env:CGO_ENABLED = '0'
Push-Location tester
try {
	$env:GOARCH = '386'
	Run go @('build', '-ldflags', $ldflags, '-o', '..\dist\x86\VAS6154Mask.exe', '.')
	$env:GOARCH = 'amd64'
	Run go @('build', '-ldflags', $ldflags, '-o', '..\dist\VAS6154Mask64.exe', '.')
} finally {
	Pop-Location
	Remove-Item Env:GOARCH, Env:CGO_ENABLED -ErrorAction SilentlyContinue
}
Get-ChildItem dist, dist\x86 -File | Format-Table Name, Length -AutoSize
