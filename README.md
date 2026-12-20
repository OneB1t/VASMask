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

## Button colours: what to press

The setup buttons show the state of their step (legend at the top of the window):

- orange (►): do this next;
- green (✓): done;
- red (✗): failed, do it again;
- white: not done yet;
- grey: tools, only when needed.

The state is read from the PC itself (cable chosen, driver registered, ODIS pointing to the
shim of this folder) and from the last test results, kept in `vas6154mask.state`. A cable
section shows an orange step only once you started it, so a VAS5054A user only sees the
ODIS section asking for something.

**1. Install into ODIS + ContiTool** is needed once, for every interface; registering a
HEX-V2, ELM327 or SLCAN adapter later does not need it again. It is needed again (the button turns orange
and says why) after an update of VASMask, when VASMask is moved to another folder, or when
ODIS or **Restore original** reset the D-PDU API entries.

## HEX-V2 cable as VAS6154 (64-bit)

A HEX-V2 cable can stand in for the VAS5054A on the 64-bit path.
`hexcan\VASMask_HEXCAN.dll` is a J2534 (04.04, raw CAN) driver that runs the
cable in "dumb" CAN mode. The cable protocol is
in [hexcan/PROTOCOL.md](hexcan/PROTOCOL.md). The VW D-PDU API lists the driver as
a J2534 module and runs ISO-TP, TP2.0 and TP1.6 over it itself. The shim reports
it as a VAS6154A, because `MatchName=VAS5054|HEX-V2`.

In `VAS6154Mask64.exe`, section "HEX-V2 cable":

1. **Detect HEX-V2 cable** lists every FTDI device, pings each with the cable's
   frames and writes the one you pick into `hexcan.ini`. Clones report many
   different USB names and serials.
2. **Run HEX-V2 test** (ignition on) sends TesterPresent to the engine ECU
   (0x7E0) and shows its replies.
3. **Use HEX-V2 cable as VAS6154** registers the driver under
   `HKLM\SOFTWARE\WOW6432Node\PassThruSupport.04.04\VASMask HEX-V2` and adds
   `HEX-V2` to `MatchName`.
4. In the ODIS section: **1. Install into ODIS + ContiTool** (if it is not green yet), then **2. Run test**.

**Switch HEX-V2 to dumb mode** switches the cable now (ping, firmware check,
MCP2515 setup, session start) and reports what it sees on the bus. The driver
repeats this switch on every connect; the mode is not stored in the cable.

Limits: CAN only, at 500, 250, 125 or 100 kbit/s, standard 11-bit ids on
receive. Cable firmware 1.96 or newer; it must be on the car (12 V). The battery
voltage is not measured (`BatteryVoltage` in `hexcan.ini`, default 12 V). It needs
FTDI's `ftd2xx.dll`, which the FTDI/Ross-Tech USB driver installs. Close VCDS
first: only one program can open the cable at a time.

`hexcan\hexcan_test.exe` checks the cable on its own: it sends TesterPresent to
0x7E0 (`hexcan_test 710` for the gateway) and prints the replies. The driver
writes `hexcan.log` next to itself (`Log=2` also logs every CAN frame).

## ELM327 dongle as VAS6154 (64-bit, experimental)

An ELM327 dongle on a COM port can stand in the same way: a Vgate iCar Pro Bluetooth,
another Bluetooth or USB ELM327 (v1.4b or newer), or an OBDLink. WiFi and BLE-only
dongles are not supported (no COM port). `elmcan\VASMask_ELMCAN.dll` is a J2534 (04.04,
raw CAN) driver that shares the HEX-V2 driver's J2534 layer (`j2534\`) and drives the
dongle with AT commands:

- idle: `ATMA` (monitor all) reports every frame on the bus;
- send: a space stops `ATMA`, `ATSH` sets the id when it changes, the data bytes are
  sent as hex, the dongle prints the replies for `ResponseTimeout`, then `ATMA` runs again;
- setup: `ATCAF0` (raw frames: the VW D-PDU API does ISO-TP/TP2.0 itself), `ATCFC0`,
  `ATCSM0` (the dongle acknowledges frames while monitoring), `ATPB`/`ATSPB` for the bit rate.

In `VAS6154Mask64.exe`, section "ELM327 dongle" (dongle in the car, ignition on):

1. **Find ELM327 dongle**: pair a Bluetooth dongle in Windows first (PIN usually 1234
   or 0000). It probes every COM port, shows which one answers as ELM327 and whether it
   takes the commands the driver needs (many clones do not), and writes the port you
   pick into `elmcan.ini`.
2. **Run ELM327 test** sends TesterPresent to 0x7E0 and shows the replies.
3. **Use ELM327 dongle as VAS6154** registers the driver under
   `HKLM\SOFTWARE\WOW6432Node\PassThruSupport.04.04\VASMask ELM327` and adds
   `VASMask ELM327` to `MatchName`.
4. In the ODIS section: **1. Install into ODIS + ContiTool** (if it is not green yet), then **2. Run test**.

Limits: an ELM327 is a command/response device, not a CAN adapter. Every frame sent
costs a few Bluetooth round trips (tens of ms), frames that arrive while the dongle
switches between sending and monitoring can be lost, and an `ATMA` buffer overflow
drops frames. UDS over ISO-TP is the best case; TP2.0 (older VAG ECUs) and long
transfers may time out. CAN only, 500/250/125/100 kbit/s. The battery voltage is
measured (`ATRV`, cached 5 s). `elmcan\elmcan.log` next to the driver (`Log=2` also
logs every frame and dongle line); `elmcan\elmcan_test.exe` runs the test without the GUI.

## SLCAN CAN adapter as VAS6154 (64-bit)

A CAN adapter that speaks the Lawicel ASCII protocol ("SLCAN") on a COM port can stand in
the same way: a CANable / CANable 2 with its slcan firmware, a USBtin, a Lawicel CANUSB
(VCP driver), a Korlan, or an ESP32/STM32/Arduino SLCAN bridge. A CANable with the
candleLight (gs_usb) firmware has no COM port: flash the slcan firmware first.
`slcan\VASMask_SLCAN.dll` is a J2534 (04.04, raw CAN) driver that shares the HEX-V2
driver's J2534 layer (`j2534\`):

- setup: `C` (close), `Sn` (bit rate), `Z0` (no timestamps), `O` (open the channel);
- receive: the adapter prints every frame on the bus, `tIIILDD..` / `TIIIIIIIILDD..`;
- send: the same line. Lawicel-style firmware (USBtin, CANUSB) confirms each frame with
  `z`/`Z` and refuses one with BEL (the driver tries twice more); CANable-style firmware
  confirms nothing, which the driver notices on the first frame and stops waiting for.

The adapter is wired to the OBD socket's CAN pins (6 = CAN-H, 14 = CAN-L, 4/5 = ground);
most bare boards need an OBD cable for that.

In `VAS6154Mask64.exe`, section "SLCAN CAN adapter":

1. **Find SLCAN adapter** probes every COM port (`C`, `V`, `N`; the CAN channel is not
   opened) and writes the port you pick into `slcan.ini`.
2. **Run SLCAN test** (ignition on) sends TesterPresent to 0x7E0 and shows the replies.
3. **Use SLCAN adapter as VAS6154** registers the driver under
   `HKLM\SOFTWARE\WOW6432Node\PassThruSupport.04.04\VASMask SLCAN` and adds
   `VASMask SLCAN` to `MatchName`.
4. In the ODIS section: **1. Install into ODIS + ContiTool** (if it is not green yet), then **2. Run test**.

Limits: CAN only, at 1000, 800, 500, 250, 125, 100, 50, 20 or 10 kbit/s; 11- and 29-bit ids;
no remote or CAN FD frames. The battery voltage is not measured (`BatteryVoltage` in
`slcan.ini`, default 12 V). Close other CAN programs (SavvyCAN, cangaroo...) first: only one
program can open the COM port. `slcan\slcan.log` next to the driver (`Log=2` also logs every
frame); `slcan\slcan_test.exe` runs the test without the GUI.

## Settings and version overrides

**Settings / version overrides** in `VAS6154Mask.exe` / `VAS6154Mask64.exe` edits every
key of `vas6154shim.ini` (and of `hexcan\hexcan.ini`, `elmcan\elmcan.ini` and `slcan\slcan.ini`
when those drivers are shipped).
Click a field to see what it does. Empty means the default. Restart ODIS/ContiTool after **Save**.

`PDUGetVersion` passes the real VCI's data through. These keys replace single fields:

| Key | Field | Format |
|---|---|---|
| `HwName`, `FwName`, `VendorName`, `PDUApiSwName` | strings | text |
| `MVCIPart1Version`, `MVCIPart2Version` | ISO 22900-1/-2 standard versions | `a.b.c[.d]` (packed one byte per part from the top: `31.1.0` = `0x1F010000`) or a number |
| `HwVersion`, `FwVersion`, `PDUApiSwVersion` | versions | as above |
| `HwSerialNumber`, `HwDate`, `FwDate`, `PDUApiSwDate`, `HwInterface` | numbers | decimal or `0x` hex |

Next to each override, the settings window shows the **real value** the VCI reported. The shim writes
these to `vas6154real.ini` next to the DLL on every `PDUGetVersion` of the masked
module, before applying the overrides. Press **2. Run test** (or open the VCI in ODIS) once to fill
them in. The shim log (`Log=1`) also shows the real and the masked values of every field. The file
version of the 64-bit shim DLL (31.1, for ContiTool) is set at build time in `shim/shim64.rc`.

## Scan all cables

**Scan all cables** (top section "All interfaces" of the window) writes an inventory to the log:

1. J2534 drivers registered under `PassThruSupport.04.04` (32- and 64-bit view): DLL
   bitness, protocols, whether `MatchName` makes the shim show it as a VAS6154A. Each one
   is opened once (`PassThruOpen` + `PassThruReadVersion`) in a helper process of the DLL's
   bitness (`x86\VAS6154Mask.exe` for 32-bit drivers), so a bad driver cannot crash the GUI.
2. USB diagnostic adapters and USB-serial chips (FTDI, CH340/CH341/CH9102, CP210x,
   PL2303, Tactrix OpenPort, Ross-Tech, VAS5054A/VAS6154, OBDLink, TEXA...), by VID:PID and
   by the names the devices report.
3. FTDI devices pinged with the HEX protocol: Ross-Tech model (HEX-V2, HEX-USB+CAN, HEX-NET,
   KII-USB, Micro-CAN, clones), firmware and whether the HEX-V2 driver can use it.
4. COM ports: USB serial ports are probed for an ELM327/OBDLink (`ATZ`, `ATI`, `AT@1`,
   `STI` at 38400/115200/9600 baud), then for an SLCAN adapter (`C`, `V`, `N`). Bluetooth
   and built-in ports are listed, not opened.

Only HEX cables can be driven by the HEX-V2 driver, ELM327 dongles by the experimental
ELM327 driver, SLCAN adapters by the SLCAN driver, and J2534 interfaces by the VW D-PDU API. Everything else is only reported. `VAS6154Mask64.exe -scan report.txt` runs the scan without the GUI.

## Live statistics

Under the log, a panel shows what the interfaces are doing while ODIS, ContiTool or a test
uses them, refreshed every second: for the last second, and in total with the peaks since
the interface was opened or since **Clear statistics**.

**Every interface, the VAS5054A included** (32- and 64-bit): the VAS6154 shim counts the
diagnostic messages that pass through the D-PDU API. It sees whole requests and their
results, not the CAN frames below them (those stay inside the Softing or VW driver):

- requests and responses, and their bytes with the average message size;
- data rate: the message bytes sent and received together, in kbit/s;
- response time: from the request to its first result, average and peak;
- refused requests (the D-PDU API did not take them) and error events (for example timeouts).

**HEX-V2, ELM327 and SLCAN** (64-bit), in addition, per CAN frame from their J2534 driver:

- frames sent and received, and bytes sent and received with the average frame size
  (data bytes per frame);
- data rate: the data bytes sent and received together, in kbit/s;
- bus rate and bus load: the bits on the bus in kbit/s, frame overhead included, and as a
  share of the bit rate (an estimate from the frame lengths, without stuff bits; sent and
  received frames together);
- frames that could not be sent, frames sent that the cable did not confirm (HEX-V2, and
  SLCAN adapters that confirm frames), and retries (ELM327: extra tries to get the dongle
  back to its prompt; SLCAN: frames repeated after the adapter refused them);
- received frames dropped because a receive queue was full;
- send time: how long a `PassThruWriteMsgs` frame takes, average and peak (an ELM327
  needs several AT commands per frame, so this is where it is slow).

**Clear statistics** restarts the totals and peaks in the window; the interfaces keep counting.
Each shim copy writes `<its DLL name>.stats` next to itself, the drivers
`hexcan\hexcan.stats` / `elmcan\elmcan.stats` / `slcan\slcan.stats`, once a second while in use and once more when
closed. The panel shows the shim copy and the cable driver that wrote last, and marks their
numbers as not updated when the program using them has ended.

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
