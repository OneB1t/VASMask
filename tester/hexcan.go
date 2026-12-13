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

// HEX-CAN: a HEX-USB+CAN cable used as a plain CAN adapter through the VASMask
// J2534 driver (hexcan\VASMask_HEXCAN.dll, 32-bit). The VW D-PDU API lists every
// J2534 device of the 32-bit registry view as a J2534 module, and the 64-bit shim
// masks the one whose name contains "HEX-CAN" (MatchName) as a VAS6154A.

const (
	hexcanKey  = `SOFTWARE\PassThruSupport.04.04\VASMask HEX-CAN`
	hexcanName = "HEX-CAN"
	hexcanDLL  = "VASMask_HEXCAN.dll"
)

func hexcanPath(dir string) string { return filepath.Join(dir, "hexcan", hexcanDLL) }

// hexcanAvailable: only the 64-bit VW D-PDU API can use J2534 modules, and the
// driver must have been shipped next to the exe.
func hexcanAvailable() bool {
	if plat.ownMDF {
		return false
	}
	_, err := os.Stat(hexcanPath(exeDir))
	return err == nil
}

// runHexcanTool runs hexcan\hexcan_test.exe with arg and returns its output.
func runHexcanTool(arg string) (string, error) {
	cmd := exec.Command(filepath.Join(exeDir, "hexcan", "hexcan_test.exe"), arg)
	cmd.SysProcAttr = &syscall.SysProcAttr{HideWindow: true, CreationFlags: 0x08000000} // CREATE_NO_WINDOW
	out, err := cmd.CombinedOutput()
	return string(out), err
}

// enableHexcan registers the driver and makes sure the shim masks it.
func enableHexcan(dir string, f distFiles) error {
	if err := registerHexcan(hexcanPath(dir)); err != nil {
		return err
	}
	m := iniGet(f.ini, "shim", "MatchName", "")
	for _, part := range strings.Split(m, "|") {
		if part != "" && strings.Contains(hexcanName, part) {
			return nil
		}
	}
	if m != "" {
		m += "|"
	}
	return iniSet(f.ini, "shim", "MatchName", m+hexcanName)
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

// registerHexcan writes the J2534 registration of the HEX-CAN driver.
func registerHexcan(dll string) error {
	if _, err := os.Stat(dll); err != nil {
		return fmt.Errorf("missing %s", dll)
	}
	var k uintptr
	r, _, _ := pRegCreateKeyExW.Call(hkeyLocalMachine, uintptr(unsafe.Pointer(u16(hexcanKey))), 0, 0, 0,
		keyAllAccess|keyWow6432, 0, uintptr(unsafe.Pointer(&k)), 0)
	if err := regErr(r, `HKLM\`+hexcanKey); err != nil {
		return err
	}
	defer pRegCloseKey.Call(k)
	str := map[string]string{
		"Vendor":             "VASMask HEX-CAN",
		"Name":               hexcanName,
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

func unregisterHexcan() error {
	r, _, _ := pRegDeleteKeyExW.Call(hkeyLocalMachine, uintptr(unsafe.Pointer(u16(hexcanKey))), keyWow6432, 0)
	if r == 2 { // ERROR_FILE_NOT_FOUND
		return nil
	}
	return regErr(r, `HKLM\`+hexcanKey)
}

// hexcanRegistered returns the registered driver path, "" when not registered.
func hexcanRegistered() string {
	var k uintptr
	r, _, _ := pRegOpenKeyExW.Call(hkeyLocalMachine, uintptr(unsafe.Pointer(u16(hexcanKey))), 0,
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
