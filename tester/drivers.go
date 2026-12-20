package main

import (
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"syscall"
	"unsafe"
)

// VASMask J2534 drivers: a cable used as a plain CAN adapter through a 32-bit
// J2534 DLL shipped in its own folder next to the exe. The VW D-PDU API lists
// every J2534 device of the 32-bit registry view as a J2534 module, and the
// 64-bit shim masks the one whose name contains an entry of MatchName as a VAS6154A.
type driver struct {
	label  string // GUI name: "HEX-V2", "ELM327", "SLCAN"
	noun   string // "cable", "dongle", "adapter"
	dir    string // folder next to the exe, also the base name of its ini and log
	dll    string
	tool   string // test tool in dir (hexcan_test.c)
	key    string // registry key, HKLM 32-bit view
	name   string // J2534 device name
	match  string // MatchName entry that selects name
	vendor string
}

var (
	hexDrv = &driver{label: "HEX-V2", noun: "cable", dir: "hexcan", dll: "VASMask_HEXCAN.dll", tool: "hexcan_test.exe",
		key: `SOFTWARE\PassThruSupport.04.04\VASMask HEX-V2`, name: "HEX-V2", match: "HEX-V2", vendor: "VASMask HEX-V2"}
	// Any ELM327 on a COM port (iCar Pro Bluetooth, USB ELM327, OBDLink). The name is
	// specific so MatchName does not mask other vendors' "ELM327" J2534 drivers.
	elmDrv = &driver{label: "ELM327", noun: "dongle", dir: "elmcan", dll: "VASMask_ELMCAN.dll", tool: "elmcan_test.exe",
		key: `SOFTWARE\PassThruSupport.04.04\VASMask ELM327`, name: "VASMask ELM327", match: "VASMask ELM327", vendor: "VASMask"}
	// Any Lawicel/SLCAN adapter on a COM port (CANable, USBtin, Lawicel CANUSB...).
	slcDrv = &driver{label: "SLCAN", noun: "adapter", dir: "slcan", dll: "VASMask_SLCAN.dll", tool: "slcan_test.exe",
		key: `SOFTWARE\PassThruSupport.04.04\VASMask SLCAN`, name: "VASMask SLCAN", match: "VASMask SLCAN", vendor: "VASMask"}
	// Every VASMask J2534 driver, in the order of the main window's sections.
	allDrivers = []*driver{hexDrv, elmDrv, slcDrv}
)

// anyDriver: at least one cable driver is shipped and usable.
func anyDriver() bool {
	for _, d := range allDrivers {
		if d.available() {
			return true
		}
	}
	return false
}

func (d *driver) path(dir string) string { return filepath.Join(dir, d.dir, d.dll) }
func (d *driver) ini() string            { return filepath.Join(exeDir, d.dir, d.dir+".ini") }
func (d *driver) log() string            { return filepath.Join(exeDir, d.dir, d.dir+".log") }

// available: only the 64-bit VW D-PDU API can use J2534 modules, and the
// driver must have been shipped next to the exe.
func (d *driver) available() bool {
	if plat.ownMDF {
		return false
	}
	_, err := os.Stat(d.path(exeDir))
	return err == nil
}

// runTool runs the driver's test tool with args and returns its output.
func (d *driver) runTool(args ...string) (string, error) {
	cmd := exec.Command(filepath.Join(exeDir, d.dir, d.tool), args...)
	cmd.SysProcAttr = &syscall.SysProcAttr{HideWindow: true, CreationFlags: 0x08000000} // CREATE_NO_WINDOW
	out, err := cmd.CombinedOutput()
	return string(out), err
}

// enable registers the driver and makes sure the shim masks it.
func (d *driver) enable(dir string, f distFiles) error {
	if err := d.register(d.path(dir)); err != nil {
		return err
	}
	m := iniGet(f.ini, "shim", "MatchName", "")
	for _, part := range strings.Split(m, "|") {
		if part != "" && strings.Contains(d.name, part) {
			return nil
		}
	}
	if m != "" {
		m += "|"
	}
	return iniSet(f.ini, "shim", "MatchName", m+d.match)
}

var (
	advapi32          = syscall.NewLazyDLL("advapi32.dll")
	pRegCreateKeyExW  = advapi32.NewProc("RegCreateKeyExW")
	pRegOpenKeyExW    = advapi32.NewProc("RegOpenKeyExW")
	pRegSetValueExW   = advapi32.NewProc("RegSetValueExW")
	pRegQueryValueExW = advapi32.NewProc("RegQueryValueExW")
	pRegDeleteKeyExW  = advapi32.NewProc("RegDeleteKeyExW")
	pRegCloseKey      = advapi32.NewProc("RegCloseKey")
)

const (
	hkeyLocalMachine = 0x80000002
	keyWow6432       = 0x0200 // KEY_WOW64_32KEY: J2534 drivers are 32-bit
	keyAllAccess     = 0xF003F
	keyRead          = 0x20019
	regSz            = 1
	regDword         = 4
)

func regErr(r uintptr, what string) error {
	if r == 0 {
		return nil
	}
	return fmt.Errorf("%s: %w", what, syscall.Errno(r))
}

// register writes the J2534 registration of the driver.
func (d *driver) register(dll string) error {
	if _, err := os.Stat(dll); err != nil {
		return fmt.Errorf("missing %s", dll)
	}
	var k uintptr
	r, _, _ := pRegCreateKeyExW.Call(hkeyLocalMachine, uintptr(unsafe.Pointer(u16(d.key))), 0, 0, 0,
		keyAllAccess|keyWow6432, 0, uintptr(unsafe.Pointer(&k)), 0)
	if err := regErr(r, `HKLM\`+d.key); err != nil {
		return err
	}
	defer pRegCloseKey.Call(k)
	str := map[string]string{
		"Vendor":             d.vendor,
		"Name":               d.name,
		"FunctionLibrary":    dll,
		"ProtocolsSupported": "CAN",
		"ConfigApplication":  "",
	}
	for name, v := range str {
		s := syscall.StringToUTF16(v)
		r, _, _ := pRegSetValueExW.Call(k, uintptr(unsafe.Pointer(u16(name))), 0, regSz,
			uintptr(unsafe.Pointer(&s[0])), uintptr(len(s)*2))
		if err := regErr(r, name); err != nil {
			return err
		}
	}
	for name, v := range map[string]uint32{"CAN": 1, "ISO15765": 0, "ISO9141": 0, "ISO14230": 0, "J1850VPW": 0, "J1850PWM": 0, "SCI_A_ENGINE": 0} {
		r, _, _ := pRegSetValueExW.Call(k, uintptr(unsafe.Pointer(u16(name))), 0, regDword,
			uintptr(unsafe.Pointer(&v)), 4)
		if err := regErr(r, name); err != nil {
			return err
		}
	}
	return nil
}

func (d *driver) unregister() error {
	r, _, _ := pRegDeleteKeyExW.Call(hkeyLocalMachine, uintptr(unsafe.Pointer(u16(d.key))), keyWow6432, 0)
	if r == 2 { // ERROR_FILE_NOT_FOUND
		return nil
	}
	return regErr(r, `HKLM\`+d.key)
}

// registered returns the registered driver path, "" when not registered.
func (d *driver) registered() string {
	var k uintptr
	r, _, _ := pRegOpenKeyExW.Call(hkeyLocalMachine, uintptr(unsafe.Pointer(u16(d.key))), 0,
		keyRead|keyWow6432, uintptr(unsafe.Pointer(&k)))
	if r != 0 {
		return ""
	}
	defer pRegCloseKey.Call(k)
	buf := make([]uint16, 1024)
	n := uint32(len(buf) * 2)
	r, _, _ = pRegQueryValueExW.Call(k, uintptr(unsafe.Pointer(u16("FunctionLibrary"))), 0, 0,
		uintptr(unsafe.Pointer(&buf[0])), uintptr(unsafe.Pointer(&n)))
	if r != 0 {
		return ""
	}
	return syscall.UTF16ToString(buf)
}

// toggleLabel is the text of the driver's register/remove button (step 3 of its section).
func (d *driver) toggleLabel() string {
	if d.registered() != "" {
		return "Registered - press to remove the " + d.label + " " + d.noun
	}
	return "3. Use " + d.label + " " + d.noun + " as VAS6154"
}
