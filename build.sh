#!/bin/sh
# Builds the shim DLL (zig cc) and the Go tester into dist/ (64-bit, VW D-PDU
# API, HEX-V2) and dist/x86/ (32-bit, Softing D-PDU API). The mask MDF/CDF are
# not built: the installer generates them from the installed Softing MDF/CDF.
set -e
cd "$(dirname "$0")"
ZIG="${ZIG:-zig}"
mkdir -p dist dist/x86 build

"$ZIG" cc -target x86-windows-gnu -O2 -shared -Wall \
	-o dist/x86/PDUAPI_VAS6154_Shim.dll shim/shim.c shim/shim.def
# x64 has no stdcall name decoration: export the plain names.
sed -e 's/ = .*//' shim/shim.def > build/shim64.def
"$ZIG" cc -target x86_64-windows-gnu -O2 -shared -Wall \
	-o dist/PDUAPI_VAS6154_Shim.dll shim/shim.c build/shim64.def shim/shim64.rc
rm -f dist/x86/*.lib dist/x86/*.pdb dist/*.lib dist/*.pdb

# HEX-V2 J2534 driver (32-bit: the VW D-PDU API loads J2534 drivers in its
# 32-bit protocol layer) for the 64-bit VW D-PDU API path.
mkdir -p dist/hexcan
"$ZIG" cc -target x86-windows-gnu -O2 -shared -Wall \
	-o dist/hexcan/VASMask_HEXCAN.dll hexcan/hexcan_j2534.c j2534/j2534_core.c hexcan/hexcan.def
"$ZIG" cc -target x86-windows-gnu -O2 -Wall \
	-o dist/hexcan/hexcan_test.exe hexcan/test/hexcan_test.c
rm -f dist/hexcan/*.lib dist/hexcan/*.pdb
cp hexcan/PROTOCOL.md dist/hexcan/
[ -f dist/hexcan/hexcan.ini ] || cp hexcan/hexcan.ini dist/hexcan/

# iCar / ELM327 J2534 driver (experimental), same core, 32-bit for the same reason.
mkdir -p dist/elmcan
"$ZIG" cc -target x86-windows-gnu -O2 -shared -Wall \
	-o dist/elmcan/VASMask_ELMCAN.dll elmcan/elmcan_j2534.c j2534/j2534_core.c elmcan/elmcan.def
"$ZIG" cc -target x86-windows-gnu -O2 -Wall -DELMCAN \
	-o dist/elmcan/elmcan_test.exe hexcan/test/hexcan_test.c
rm -f dist/elmcan/*.lib dist/elmcan/*.pdb
[ -f dist/elmcan/elmcan.ini ] || cp elmcan/elmcan.ini dist/elmcan/

# SLCAN (CANable, USBtin, Lawicel CANUSB...) J2534 driver, same core, 32-bit for the same reason.
mkdir -p dist/slcan
"$ZIG" cc -target x86-windows-gnu -O2 -shared -Wall \
	-o dist/slcan/VASMask_SLCAN.dll slcan/slcan_j2534.c j2534/j2534_core.c slcan/slcan.def
"$ZIG" cc -target x86-windows-gnu -O2 -Wall -DSLCAN \
	-o dist/slcan/slcan_test.exe hexcan/test/hexcan_test.c
rm -f dist/slcan/*.lib dist/slcan/*.pdb
[ -f dist/slcan/slcan.ini ] || cp slcan/slcan.ini dist/slcan/

[ -f dist/x86/vas6154shim.ini ] || cp shim/vas6154shim.ini dist/x86/
[ -f dist/vas6154shim.ini ] || cp shim/vas6154shim64.ini dist/vas6154shim.ini

VERSION=$(tr -d ' \r\n' < VERSION)
(cd tester && GOARCH=386 CGO_ENABLED=0 go build -ldflags "-H windowsgui -X main.version=$VERSION" -o ../dist/x86/VAS6154Mask.exe .)
(cd tester && GOARCH=amd64 CGO_ENABLED=0 go build -ldflags "-H windowsgui -X main.version=$VERSION" -o ../dist/VAS6154Mask64.exe .)
ls -la dist dist/x86
