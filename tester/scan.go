package main

import (
	"context"
	"encoding/binary"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"sort"
	"strconv"
	"strings"
	"syscall"
	"time"
	"unsafe"
)

// "Scan all cables": a read-mostly inventory of everything on this PC that
// could be a diagnostic interface, written to the main log:
//
//  1. J2534 drivers registered under PassThruSupport.04.04 (32- and 64-bit
//     registry view); each is opened once (PassThruOpen + ReadVersion) in a
//     helper process of the DLL's bitness, and checked against the shim's MatchName.
//  2. USB devices that are known diagnostic adapters or USB-serial chips
//     (VID:PID table plus the names the devices report).
//  3. FTDI devices pinged with the HEX protocol (hexcan_test.exe -detect), with
//     the Ross-Tech model guessed from the USB name and the firmware it reports.
//  4. USB COM ports probed for an ELM327-compatible adapter (ATZ / ATI), then
//     for a Lawicel/SLCAN CAN adapter (C / V / N).
//
// The VASMask HEX-V2 driver can only drive HEX cables, the ELM327 and SLCAN
// drivers adapters on a COM port. The other adapters
// are only reported, apart from J2534 ones, which the VW D-PDU API can use itself.

const j2534Key = `SOFTWARE\PassThruSupport.04.04`

var j2534Errors = map[uintptr]string{
	0x00: "STATUS_NOERROR", 0x01: "ERR_NOT_SUPPORTED", 0x02: "ERR_INVALID_CHANNEL_ID",
	0x03: "ERR_INVALID_PROTOCOL_ID", 0x04: "ERR_NULL_PARAMETER", 0x05: "ERR_INVALID_IOCTL_VALUE",
	0x06: "ERR_INVALID_FLAGS", 0x07: "ERR_FAILED", 0x08: "ERR_DEVICE_NOT_CONNECTED",
	0x09: "ERR_TIMEOUT", 0x0A: "ERR_INVALID_MSG", 0x0B: "ERR_INVALID_TIME_INTERVAL",
	0x0C: "ERR_EXCEEDED_LIMIT", 0x0D: "ERR_INVALID_MSG_ID", 0x0E: "ERR_DEVICE_IN_USE",
	0x0F: "ERR_INVALID_IOCTL_ID", 0x10: "ERR_BUFFER_EMPTY", 0x11: "ERR_BUFFER_FULL",
	0x14: "ERR_CHANNEL_IN_USE", 0x15: "ERR_MSG_PROTOCOL_ID", 0x16: "ERR_INVALID_FILTER_ID",
	0x19: "ERR_INVALID_BAUDRATE", 0x1A: "ERR_INVALID_DEVICE_ID",
}

func j2534Err(r uintptr) string {
	if n, ok := j2534Errors[r]; ok {
		return n
	}
	return fmt.Sprintf("0x%X", r)
}

// ---------------- J2534 registry ----------------

type j2534Device struct {
	view      string // "32-bit" or "64-bit" registry view
	key       string
	name      string
	vendor    string
	library   string
	protocols []string // protocols flagged 1 in the registration
	machine   string   // "x86", "x64", "" = file missing/unreadable
}

var j2534Protocols = []string{"CAN", "ISO15765", "ISO9141", "ISO14230", "J1850VPW", "J1850PWM", "SCI_A_ENGINE",
	"SCI_A_TRANS", "SCI_B_ENGINE", "SCI_B_TRANS"}

func regOpen(path string, view uint32) (syscall.Handle, bool) {
	var k syscall.Handle
	if syscall.RegOpenKeyEx(syscall.HKEY_LOCAL_MACHINE, u16(path), 0, keyRead|view, &k) != nil {
		return 0, false
	}
	return k, true
}

func regString(k syscall.Handle, name string) string {
	buf := make([]uint16, 1024)
	n := uint32(len(buf) * 2)
	var typ uint32
	if syscall.RegQueryValueEx(k, u16(name), nil, &typ, (*byte)(unsafe.Pointer(&buf[0])), &n) != nil ||
		(typ != syscall.REG_SZ && typ != syscall.REG_EXPAND_SZ) {
		return ""
	}
	return syscall.UTF16ToString(buf)
}

func regDWORD(k syscall.Handle, name string) (uint32, bool) {
	var v, typ uint32
	n := uint32(4)
	if syscall.RegQueryValueEx(k, u16(name), nil, &typ, (*byte)(unsafe.Pointer(&v)), &n) != nil || typ != regDword {
		return 0, false
	}
	return v, true
}

func regSubkeys(k syscall.Handle) []string {
	var out []string
	for i := uint32(0); ; i++ {
		buf := make([]uint16, 256)
		n := uint32(len(buf))
		if syscall.RegEnumKeyEx(k, i, &buf[0], &n, nil, nil, nil, nil) != nil {
			return out
		}
		out = append(out, syscall.UTF16ToString(buf[:n]))
	}
}

// scanJ2534 lists the J2534 registrations of both registry views. On 32-bit
// Windows both views are the same key; duplicates are dropped.
func scanJ2534() []j2534Device {
	var out []j2534Device
	seen := map[string]bool{}
	for _, v := range []struct {
		name string
		flag uint32
	}{{"32-bit", keyWow6432}, {"64-bit", 0x0100}} { // KEY_WOW64_64KEY
		root, ok := regOpen(j2534Key, v.flag)
		if !ok {
			continue
		}
		for _, sub := range regSubkeys(root) {
			k, ok := regOpen(j2534Key+`\`+sub, v.flag)
			if !ok {
				continue
			}
			d := j2534Device{view: v.name, key: sub, name: regString(k, "Name"), vendor: regString(k, "Vendor"),
				library: regString(k, "FunctionLibrary")}
			for _, p := range j2534Protocols {
				if n, ok := regDWORD(k, p); ok && n != 0 {
					d.protocols = append(d.protocols, p)
				}
			}
			syscall.RegCloseKey(k)
			id := strings.ToLower(sub + "|" + d.library)
			if seen[id] {
				continue
			}
			seen[id] = true
			d.machine = peMachine(d.library)
			out = append(out, d)
		}
		syscall.RegCloseKey(root)
	}
	return out
}

// peMachine returns "x86" or "x64" for a DLL, "" when it cannot be read.
func peMachine(path string) string {
	f, err := os.Open(path)
	if err != nil {
		return ""
	}
	defer f.Close()
	var hdr [0x40]byte
	if _, err := f.ReadAt(hdr[:], 0); err != nil || hdr[0] != 'M' || hdr[1] != 'Z' {
		return ""
	}
	var pe [6]byte
	if _, err := f.ReadAt(pe[:], int64(binary.LittleEndian.Uint32(hdr[0x3C:]))); err != nil || string(pe[:4]) != "PE\x00\x00" {
		return ""
	}
	switch binary.LittleEndian.Uint16(pe[4:]) {
	case 0x014C:
		return "x86"
	case 0x8664:
		return "x64"
	case 0xAA64:
		return "arm64"
	}
	return "other"
}

// matchesShim tells whether the shim's MatchName ('|' list, substring match,
// as nameMatches in shim.c) selects a module of this name.
func matchesShim(matchName, name string) bool {
	for _, part := range strings.Split(matchName, "|") {
		if part != "" && strings.Contains(name, part) {
			return true
		}
	}
	return false
}

// j2534Probe opens the J2534 device of dll once (run in a helper process
// "-j2534probe <dll>" of the DLL's bitness). One line: OK<TAB>fw<TAB>dll<TAB>api or ERROR<TAB>text.
func j2534Probe(dll string) string {
	d, err := syscall.LoadDLL(dll)
	if err != nil {
		return "ERROR\tcannot load: " + err.Error()
	}
	defer d.Release()
	proc := func(n string) *syscall.Proc { p, _ := d.FindProc(n); return p }
	open, closeDev, readVer, lastErr := proc("PassThruOpen"), proc("PassThruClose"), proc("PassThruReadVersion"), proc("PassThruGetLastError")
	if open == nil || closeDev == nil {
		return "ERROR\tnot a J2534 driver (no PassThruOpen/PassThruClose)"
	}
	errText := func(r uintptr) string {
		s := j2534Err(r)
		if lastErr != nil {
			var b [256]byte
			lastErr.Call(uintptr(unsafe.Pointer(&b[0])))
			if t := fixedStr(b[:]); t != "" {
				s += ": " + t
			}
		}
		return s
	}
	var id uint32
	if r, _, _ := open.Call(0, uintptr(unsafe.Pointer(&id))); r != 0 {
		return "ERROR\tPassThruOpen " + errText(r)
	}
	defer closeDev.Call(uintptr(id))
	if readVer == nil {
		return "OK\t?\t?\t?"
	}
	var fw, dv, av [256]byte
	if r, _, _ := readVer.Call(uintptr(id), uintptr(unsafe.Pointer(&fw[0])), uintptr(unsafe.Pointer(&dv[0])),
		uintptr(unsafe.Pointer(&av[0]))); r != 0 {
		return "OK\t?\t?\t?\tPassThruReadVersion " + errText(r)
	}
	return "OK\t" + fixedStr(fw[:]) + "\t" + fixedStr(dv[:]) + "\t" + fixedStr(av[:])
}

// probeExe is the VAS6154Mask build that can load a DLL of machine m: this exe
// or the other bitness, shipped next to it (x86\ below the 64-bit one).
func probeExe(m string) string {
	self, _ := os.Executable()
	is64 := unsafe.Sizeof(uintptr(0)) == 8
	switch {
	case m == "x64" && is64, m == "x86" && !is64:
		return self
	case m == "x86":
		return filepath.Join(exeDir, "x86", "VAS6154Mask.exe")
	case m == "x64":
		return filepath.Join(exeDir, "..", "VAS6154Mask64.exe")
	}
	return ""
}

// runJ2534Probe runs j2534Probe in a helper process, so a driver that crashes
// or hangs cannot take the GUI down.
func runJ2534Probe(d j2534Device) string {
	exe := probeExe(d.machine)
	if exe == "" {
		return "not opened: " + d.machine + " DLL"
	}
	if _, err := os.Stat(exe); err != nil {
		return "not opened: needs " + exe + " for a " + d.machine + " driver"
	}
	ctx, cancel := context.WithTimeout(context.Background(), 15*time.Second)
	defer cancel()
	cmd := exec.CommandContext(ctx, exe, "-j2534probe", d.library)
	cmd.SysProcAttr = &syscall.SysProcAttr{HideWindow: true, CreationFlags: 0x08000000}
	out, _ := cmd.Output()
	if ctx.Err() != nil {
		return "no answer within 15 s (driver hangs or shows a dialog)"
	}
	return parseJ2534Probe(string(out))
}

func parseJ2534Probe(out string) string {
	f := strings.Split(strings.TrimSpace(out), "\t")
	switch {
	case len(f) >= 4 && f[0] == "OK":
		s := fmt.Sprintf("opens OK: firmware %q, DLL %q, J2534 API %q", f[1], f[2], f[3])
		if len(f) > 4 {
			s += " (" + f[4] + ")"
		}
		return s
	case len(f) >= 2 && f[0] == "ERROR":
		return f[1]
	}
	return "no result from the probe"
}

// ---------------- USB devices ----------------

type usbID struct{ vid, pid uint16 }

// knownUSB: VID:PID of adapters and USB-serial chips found in diagnostic cables.
// The device names (descriptor product string, driver description) refine this.
var knownUSB = map[usbID]struct{ kind, note string }{
	{0x0403, 0x6001}: {"FTDI FT232R/FT232BM USB-serial", "HEX/KII cables, KKL (dumb K-line) cables, many clones"},
	{0x0403, 0x6010}: {"FTDI FT2232 USB-serial", "dual-channel FTDI; some J2534/K-line interfaces"},
	{0x0403, 0x6011}: {"FTDI FT4232 USB-serial", ""},
	{0x0403, 0x6014}: {"FTDI FT232H USB-serial", ""},
	{0x0403, 0x6015}: {"FTDI FT-X USB-serial", "newer KKL and OBD cables"},
	{0x0403, 0xCC4C}: {"Tactrix OpenPort 2.0", "J2534 interface"},
	{0x1A86, 0x7523}: {"WCH CH340 USB-serial", "typical of ELM327 USB clones and cheap KKL cables"},
	{0x1A86, 0x5523}: {"WCH CH341 USB-serial", "typical of ELM327 USB clones"},
	{0x1A86, 0x55D4}: {"WCH CH9102 USB-serial", "newer ELM327 clones"},
	{0x10C4, 0xEA60}: {"Silicon Labs CP210x USB-serial", "some ELM327 and K-line cables"},
	{0x067B, 0x2303}: {"Prolific PL2303 USB-serial", "older ELM327 and KKL cables"},
	{0x0483, 0x5740}: {"STM32 virtual COM port", "some OBD adapters and SLCAN CAN adapters (generic STM32 firmware)"},
	{0x16D0, 0x117E}: {"CANable (slcan firmware)", "SLCAN CAN adapter: the SLCAN driver can use it"},
	{0x1D50, 0x606F}: {"candleLight / CANable (gs_usb firmware)", "no COM port: flash the slcan firmware for the SLCAN driver"},
	{0x04D8, 0x000A}: {"Microchip CDC serial (USBtin...)", "USBtin is an SLCAN CAN adapter"},
}

// diagKeywords: names in USB strings that mark a diagnostic adapter.
var diagKeywords = []struct{ re, kind string }{
	{`(?i)ross-?tech|\bHEX-(V2|USB|NET)|\bKII-USB|micro-?can`, "Ross-Tech cable"},
	{`(?i)VAS ?5054`, "VAS5054A"},
	{`(?i)VAS ?6154`, "VAS6154"},
	{`(?i)softing|EDIC|VCI ?\d`, "Softing VCI"},
	{`(?i)tactrix|openport`, "Tactrix OpenPort"},
	{`(?i)mongoose|drew tech`, "Drew Technologies Mongoose"},
	{`(?i)vxdiag|VCX`, "VXDIAG / VCX"},
	{`(?i)scanmatik`, "Scanmatik"},
	{`(?i)obdlink|scantool\.net|\bSTN\d{4}`, "OBDLink (STN)"},
	{`(?i)\bELM ?327|\bELM\b`, "ELM327"},
	{`(?i)canable|candlelight|usbtin|\bCANUSB\b|\bslcan\b|lawicel|korlan`, "SLCAN / CAN adapter"},
	{`(?i)\bKKL\b|K-?line|409\.1`, "KKL / K-line cable"},
	{`(?i)actia|multi-?diag`, "Actia"},
	{`(?i)\btexa\b|dataplug|navigator ?(txt|nano)`, "TEXA (proprietary protocol)"},
	{`(?i)bosch|\bKTS\b`, "Bosch KTS"},
	{`(?i)J2534|passthru|MVCI|D-PDU`, "J2534/MVCI interface"},
	{`(?i)\bOBD`, "OBD adapter"},
}

var compiledKeywords = func() []*regexp.Regexp {
	r := make([]*regexp.Regexp, len(diagKeywords))
	for i, k := range diagKeywords {
		r[i] = regexp.MustCompile(k.re)
	}
	return r
}()

// classifyUSB returns what the device is, a note, and whether it is relevant
// (a known adapter or a USB-serial chip). texts are the device's names.
func classifyUSB(id usbID, texts ...string) (kind, note string, relevant bool) {
	all := strings.Join(texts, " | ")
	for i, re := range compiledKeywords {
		if re.MatchString(all) {
			kind, relevant = diagKeywords[i].kind, true
			break
		}
	}
	if k, ok := knownUSB[id]; ok {
		if kind == "" {
			return k.kind, k.note, true
		}
		return kind, k.kind, true
	}
	return kind, "", relevant
}

var vidPidRe = regexp.MustCompile(`(?i)VID_([0-9A-F]{4}).PID_([0-9A-F]{4})`)

func parseVidPid(s string) (usbID, bool) {
	m := vidPidRe.FindStringSubmatch(s)
	if m == nil {
		return usbID{}, false
	}
	v, _ := strconv.ParseUint(m[1], 16, 16)
	p, _ := strconv.ParseUint(m[2], 16, 16)
	return usbID{uint16(v), uint16(p)}, true
}

var (
	setupapi                    = syscall.NewLazyDLL("setupapi.dll")
	pSetupDiGetClassDevsW       = setupapi.NewProc("SetupDiGetClassDevsW")
	pSetupDiEnumDeviceInfo      = setupapi.NewProc("SetupDiEnumDeviceInfo")
	pSetupDiGetDeviceRegProp    = setupapi.NewProc("SetupDiGetDeviceRegistryPropertyW")
	pSetupDiGetDeviceInstanceId = setupapi.NewProc("SetupDiGetDeviceInstanceIdW")
	pSetupDiGetDevicePropertyW  = setupapi.NewProc("SetupDiGetDevicePropertyW")
	pSetupDiDestroyDevInfoList  = setupapi.NewProc("SetupDiDestroyDeviceInfoList")
)

type guid struct {
	Data1        uint32
	Data2, Data3 uint16
	Data4        [8]byte
}

type spDevinfoData struct {
	cbSize    uint32
	classGuid guid
	devInst   uint32
	reserved  uintptr
}

type devPropKey struct {
	fmtid guid
	pid   uint32
}

const (
	digcfPresent    = 0x2
	digcfAllClasses = 0x4
	spdrpDeviceDesc = 0x0
	spdrpHardwareID = 0x1
	spdrpService    = 0x4
	spdrpMfg        = 0xB
	spdrpFriendly   = 0xC
)

var (
	guidDevclassPorts = guid{0x4D36E978, 0xE325, 0x11CE, [8]byte{0xBF, 0xC1, 0x08, 0x00, 0x2B, 0xE1, 0x03, 0x18}}
	// DEVPKEY_Device_BusReportedDeviceDesc: the product string of the USB descriptor.
	devpkeyBusReportedDesc = devPropKey{guid{0x540B947E, 0x8B40, 0x45BC, [8]byte{0xA8, 0xA2, 0x6A, 0x0B, 0x89, 0x4C, 0xBD, 0xA2}}, 4}
)

type pnpDevice struct {
	instanceID, hardwareID, desc, friendly, mfg, busDesc, service string
}

// listDevices returns the present devices of a setup class (nil = all) and
// enumerator ("" = all).
func listDevices(class *guid, enumerator string) []pnpDevice {
	flags := uintptr(digcfPresent)
	if class == nil {
		flags |= digcfAllClasses
	}
	var en uintptr
	if enumerator != "" {
		en = uintptr(unsafe.Pointer(u16(enumerator)))
	}
	set, _, _ := pSetupDiGetClassDevsW.Call(uintptr(unsafe.Pointer(class)), en, 0, flags)
	if set == ^uintptr(0) || set == 0 {
		return nil
	}
	defer pSetupDiDestroyDevInfoList.Call(set)
	var out []pnpDevice
	buf := make([]uint16, 2048)
	for i := uintptr(0); ; i++ {
		var d spDevinfoData
		d.cbSize = uint32(unsafe.Sizeof(d))
		if r, _, _ := pSetupDiEnumDeviceInfo.Call(set, i, uintptr(unsafe.Pointer(&d))); r == 0 {
			break
		}
		prop := func(p uintptr) string {
			clear(buf)
			r, _, _ := pSetupDiGetDeviceRegProp.Call(set, uintptr(unsafe.Pointer(&d)), p, 0,
				uintptr(unsafe.Pointer(&buf[0])), uintptr(len(buf)*2), 0)
			if r == 0 {
				return ""
			}
			return syscall.UTF16ToString(buf) // REG_MULTI_SZ: the first entry
		}
		dev := pnpDevice{hardwareID: prop(spdrpHardwareID), desc: prop(spdrpDeviceDesc),
			friendly: prop(spdrpFriendly), mfg: prop(spdrpMfg), service: prop(spdrpService)}
		clear(buf)
		if r, _, _ := pSetupDiGetDeviceInstanceId.Call(set, uintptr(unsafe.Pointer(&d)),
			uintptr(unsafe.Pointer(&buf[0])), uintptr(len(buf)), 0); r != 0 {
			dev.instanceID = syscall.UTF16ToString(buf)
		}
		clear(buf)
		var typ uint32
		if r, _, _ := pSetupDiGetDevicePropertyW.Call(set, uintptr(unsafe.Pointer(&d)),
			uintptr(unsafe.Pointer(&devpkeyBusReportedDesc)), uintptr(unsafe.Pointer(&typ)),
			uintptr(unsafe.Pointer(&buf[0])), uintptr(len(buf)*2), 0, 0); r != 0 {
			dev.busDesc = syscall.UTF16ToString(buf)
		}
		out = append(out, dev)
	}
	return out
}

type usbAdapter struct {
	id                usbID
	name, kind, note  string
	instanceID, extra string
}

// scanUSB lists the present USB devices that classifyUSB finds relevant, and
// how many others were skipped.
func scanUSB() (found []usbAdapter, others int) {
	for _, d := range listDevices(nil, "USB") {
		id, ok := parseVidPid(d.hardwareID)
		if !ok || strings.Contains(strings.ToUpper(d.instanceID), "&MI_") { // interfaces of composite devices
			continue
		}
		kind, note, relevant := classifyUSB(id, d.busDesc, d.desc, d.friendly, d.mfg)
		if !relevant {
			others++
			continue
		}
		name := d.busDesc
		if name == "" {
			name = d.desc
		}
		extra := d.friendly
		if extra == "" {
			extra = d.desc
		}
		if d.mfg != "" {
			extra += ", by " + d.mfg
		}
		if d.service != "" {
			extra += ", driver " + d.service
		}
		found = append(found, usbAdapter{id: id, name: name, kind: kind, note: note, instanceID: d.instanceID, extra: extra})
	}
	sort.Slice(found, func(i, j int) bool { return found[i].instanceID < found[j].instanceID })
	return found, others
}

// ---------------- Ross-Tech models (FTDI detect) ----------------

// rossTechModel names the cable from its FTDI description and the HEX
// protocol answer, and whether the HEX-V2 driver can use it.
func rossTechModel(d ftdiDevice, minFirmware int) (model, verdict string) {
	desc := strings.ToUpper(d.description)
	answered := strings.HasPrefix(d.result, "HEX")
	switch {
	case strings.Contains(desc, "HEX-V2"):
		model = "Ross-Tech HEX-V2"
	case strings.Contains(desc, "HEX-NET"):
		model = "Ross-Tech HEX-NET (USB)"
	case strings.Contains(desc, "HEX-USB"):
		model = "Ross-Tech HEX-USB+CAN or HEX-V2 (both report HEX-USB)"
	case strings.Contains(desc, "KII"):
		model = "Ross-Tech KII-USB (K-line only)"
	case strings.Contains(desc, "MICRO-CAN") || strings.Contains(desc, "MICROCAN"):
		model = "Ross-Tech Micro-CAN"
	case strings.Contains(desc, "ROSS-TECH"):
		model = "Ross-Tech cable (unknown model)"
	case answered:
		model = "HEX-compatible cable (clone, non Ross-Tech name)"
	case d.vidPid == "0403:CC4C":
		model = "Tactrix OpenPort 2.0 (use its own J2534 driver)"
	case strings.HasPrefix(d.vidPid, "0403:"):
		model = "FTDI device (KKL/dumb K-line cable or other FTDI device)"
	default:
		model = "FTDI device"
	}
	switch {
	case strings.Contains(model, "KII"):
		verdict = "no: the HEX-V2 driver needs a CAN cable"
	case !answered && strings.HasPrefix(d.result, "in use"):
		verdict = "unknown: " + d.result
	case !answered:
		verdict = "no answer to the HEX ping (needs 12 V from the car)"
	default:
		var maj, min int
		if _, err := fmt.Sscanf(d.result, "HEX %d.%d", &maj, &min); err != nil {
			verdict = "answers the HEX protocol, firmware unknown: may work"
		} else if maj*100+min < minFirmware {
			verdict = fmt.Sprintf("firmware %d.%02d too old for the HEX-V2 driver (needs %d.%02d)", maj, min, minFirmware/100, minFirmware%100)
		} else {
			verdict = fmt.Sprintf("yes: firmware %d.%02d, use \"Detect cable\" to select it", maj, min)
		}
	}
	return model, verdict
}

// ---------------- whole scan ----------------

// runScan writes the scan report with log and returns a one-line summary.
func runScan(log func(string, ...any)) string {
	matchName := iniGet(dist.ini, "shim", "MatchName", "")
	var summary []string

	log("== J2534 drivers (HKLM\\%s) ==", j2534Key)
	devs := scanJ2534()
	if len(devs) == 0 {
		log("  none registered")
	}
	opened := 0
	for _, d := range devs {
		log("  [%s] %q  vendor %q", d.view, d.name, d.vendor)
		log("      library %s (%s)", d.library, map[bool]string{true: d.machine, false: "FILE MISSING"}[d.machine != ""])
		log("      protocols %s", strings.Join(d.protocols, " "))
		if !plat.ownMDF && matchesShim(matchName, d.name) {
			log("      MatchName %q selects it: the 64-bit shim shows it as %s", matchName,
				iniGet(dist.ini, "shim", "ToName", "VAS6154A"))
		}
		if d.machine == "" {
			continue
		}
		r := runJ2534Probe(d)
		if strings.HasPrefix(r, "opens OK") {
			opened++
		}
		log("      %s", r)
	}
	summary = append(summary, fmt.Sprintf("%d J2534 (%d open)", len(devs), opened))

	log("== USB diagnostic adapters and USB-serial chips ==")
	usb, others := scanUSB()
	for _, u := range usb {
		log("  %04X:%04X  %s  [%s]", u.id.vid, u.id.pid, u.name, u.kind)
		if u.note != "" {
			log("      %s", u.note)
		}
		log("      %s", u.extra)
	}
	if len(usb) == 0 {
		log("  none")
	}
	log("  (%d other USB device(s) skipped)", others)
	summary = append(summary, fmt.Sprintf("%d USB", len(usb)))

	if _, err := os.Stat(filepath.Join(exeDir, hexDrv.dir, hexDrv.tool)); err == nil {
		log("== FTDI devices, HEX protocol ping (Ross-Tech cables) ==")
		out, _ := hexDrv.runTool("-detect")
		ftdi, errText := parseDetect(out)
		if errText != "" {
			log("  %s", errText)
		}
		minFw, _ := strconv.Atoi(iniGet(hexDrv.ini(), "hexcan", "MinFirmware", "196"))
		hex := 0
		for _, d := range ftdi {
			model, verdict := rossTechModel(d, minFw)
			if strings.HasPrefix(d.result, "HEX") {
				hex++
			}
			log("  [%s] %q serial %q %s  -> %s", d.index, d.description, d.serial, d.vidPid, d.result)
			log("      %s; HEX-V2 driver: %s", model, verdict)
			if d.reply != "" {
				log("      version reply %s", d.reply)
			}
		}
		summary = append(summary, fmt.Sprintf("%d FTDI (%d HEX)", len(ftdi), hex))
	}

	log("== COM ports (ELM327 probe: ATZ/ATI, then SLCAN probe: C/V/N on USB serial ports) ==")
	ports := scanSerialPorts()
	elm, slc := 0, 0
	for _, p := range ports {
		log("  %s  %s  %s", p.port, p.name, p.via)
		log("      %s", p.result)
		switch {
		case p.slcan:
			slc++
		case p.baud != 0:
			elm++
		}
	}
	if len(ports) == 0 {
		log("  none")
	}
	summary = append(summary, fmt.Sprintf("%d COM (%d ELM327, %d SLCAN)", len(ports), elm, slc))
	return strings.Join(summary, ", ")
}
