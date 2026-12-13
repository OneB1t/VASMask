# VASMask

A D-PDU API (ISO 22900-2) shim that lets a VAS5054A interface show up as a
VAS6154 to an MVCI server. It forwards every call to the real D-PDU API and
rewrites only identity data: module names, `PDUGetVersion` data, module type
and resource ids.

- **32-bit**: wraps the Softing D-PDU API. At install time the mask MDF/CDF are
  generated from the Softing MDF/CDF already installed on the machine, with the
  VAS5054 module type and the OBD cable renamed.
- **64-bit**: wraps the VW D-PDU API, which reaches the VAS5054A as a J2534
  module. That module is reported as module type VAS6154, using the resource
  map built from the installed VW MDF.

`VAS6154Mask.exe` / `VAS6154Mask64.exe` is a small GUI that tests the shim
against the connected interface, installs it into the D-PDU API root file and
restores the original state.

In the release zip, `VAS6154Mask64.exe` (64-bit, with the HEX-V2 buttons) is in
the top folder and `x86\VAS6154Mask.exe` (32-bit, Softing) is in `x86\`.

## HEX-V2 cable as VAS6154 (64-bit)

A HEX-V2 cable can stand in for the VAS5054A on the 64-bit path.
`hexcan\VASMask_HEXCAN.dll` is a J2534 (04.04, raw CAN) driver that runs the
cable in "dumb" CAN mode. The cable protocol is
in [hexcan/PROTOCOL.md](hexcan/PROTOCOL.md). The VW D-PDU API lists the driver as
a J2534 module and runs ISO-TP, TP2.0 and TP1.6 over it itself. The shim reports
it as a VAS6154A, because `MatchName=VAS5054|HEX-V2`.

In `VAS6154Mask64.exe`:

1. **Use HEX-V2 cable** registers the driver under
   `HKLM\SOFTWARE\WOW6432Node\PassThruSupport.04.04\VASMask HEX-V2` and adds
   `HEX-V2` to `MatchName`.
2. **Switch HEX-V2 to dumb mode** switches the cable now (ping, firmware check,
   MCP2515 setup, session start) and reports what it sees on the bus. The driver
   repeats this switch on every connect; the mode is not stored in the cable.
3. **Detect cable** lists every FTDI device, pings each with the cable's
   frames and writes the one you pick into `hexcan.ini`. Use it when the driver
   does not find your cable: clones report many different USB names and serials.
4. **Run HEX-V2 test** (ignition on) sends TesterPresent to the engine ECU
   (0x7E0) and shows its replies.
5. **Install into ODIS + ContiTool**, then **Run test**.

Limits: CAN only, at 500, 250, 125 or 100 kbit/s, standard 11-bit ids on
receive. Cable firmware 1.96 or newer; it must be on the car (12 V). The battery
voltage is not measured (`BatteryVoltage` in `hexcan.ini`, default 12 V). It needs
FTDI's `ftd2xx.dll`, which the FTDI/Ross-Tech USB driver installs. Close VCDS
first: only one program can open the cable at a time.

`hexcan\hexcan_test.exe` checks the cable on its own: it sends TesterPresent to
0x7E0 (`hexcan_test 710` for the gateway) and prints the replies. The driver
writes `hexcan.log` next to itself (`Log=2` also logs every CAN frame).

## Requirements

- Windows; a VAS5054A with its Softing D-PDU API (32-bit) or the VW D-PDU API (64-bit) installed
- Build: [Zig](https://ziglang.org/) (as C compiler) and [Go](https://go.dev/) 1.27+

## Build

```powershell
.\build.ps1
```

or from a POSIX shell (e.g. Git Bash):

```sh
./build.sh
```

Releases are built by GitHub Actions (`.github/workflows/build.yml`): every
push is built and tested, and a push to `main` publishes release `v<VERSION>`
with a zip of `dist\` when that release does not exist yet. To release a new
version, bump `VERSION`.

The output goes to `dist\` (64-bit, with HEX-V2) and `dist\x86\` (32-bit). Tests:
`cd tester; go test .` (some tests read the real D-PDU API files and are
skipped when those are not installed).

## Configuration

`vas6154shim.ini` next to the DLL; see `shim/vas6154shim.ini` and
`shim/vas6154shim64.ini` for the documented keys. With `Log=1` the shim writes
a call log next to the DLL.

## ContiTool

ContiTool (64-bit) loads the `VW_D_PDU_API_OE` library from `rdf64.xml`, so
it uses the shim once it is installed for ODIS-E. It opens the first ready
module, which is why the shim lists the masked VCI first. ContiTool only
connects without a confirmation to VW driver versions it has verified, so the
64-bit shim DLL carries file version 31.1 (`shim/shim64.rc`), whatever VW
driver it wraps. The VAS5054A behind the shim is not reflashed.

## Legal notice

This repository contains only original code. It ships no files from Softing,
Volkswagen or other vendors: the D-PDU API header is a minimal declaration
written from the ISO 22900-2 interface, and the MDF/CDF are derived locally
from the user's own installation.

You need your own licensed copies of the D-PDU APIs and diagnostic software
you use this with. You are responsible for making sure your use complies with
their license terms. VAS, VAS5054A, VAS6154, ODIS, Ross-Tech, VCDS and HEX-V2 are names and trademarks
of their respective owners, used here only to describe compatibility. This
project is not affiliated with or endorsed by them.

Released under the [MIT License](LICENSE).
