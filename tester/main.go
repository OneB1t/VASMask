// VAS6154Mask: tests and installs the VAS6154 mask shim for a VAS5054A.
//
// Build one per D-PDU API bitness (see build.sh); each exe tests and installs
// the shim DLL of its own bitness next to it:
//
//	GOARCH=amd64 -> dist\VAS6154Mask64.exe   (VW D-PDU API, 64-bit ODIS, HEX-V2, ELM327, SLCAN)
//	GOARCH=386   -> dist\x86\VAS6154Mask.exe (Softing D-PDU API, 32-bit ODIS)
package main

import (
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strings"
	"sync"
	"syscall"
	"time"
	"unsafe"
)

// version is set at build time from the VERSION file (-ldflags -X main.version=...).
var version = "dev"

var (
	user32   = syscall.NewLazyDLL("user32.dll")
	gdi32    = syscall.NewLazyDLL("gdi32.dll")
	kernel32 = syscall.NewLazyDLL("kernel32.dll")
	shell32  = syscall.NewLazyDLL("shell32.dll")

	pRegisterClassExW = user32.NewProc("RegisterClassExW")
	pCreateWindowExW  = user32.NewProc("CreateWindowExW")
	pDefWindowProcW   = user32.NewProc("DefWindowProcW")
	pGetMessageW      = user32.NewProc("GetMessageW")
	pTranslateMessage = user32.NewProc("TranslateMessage")
	pDispatchMessageW = user32.NewProc("DispatchMessageW")
	pPostQuitMessage  = user32.NewProc("PostQuitMessage")
	pSendMessageW     = user32.NewProc("SendMessageW")
	pSetWindowTextW   = user32.NewProc("SetWindowTextW")
	pMoveWindow       = user32.NewProc("MoveWindow")
	pShowWindow       = user32.NewProc("ShowWindow")
	pLoadCursorW      = user32.NewProc("LoadCursorW")
	pMessageBoxW      = user32.NewProc("MessageBoxW")
	pEnableWindow     = user32.NewProc("EnableWindow")
	pInvalidateRect   = user32.NewProc("InvalidateRect")
	pGetSysColorBrush = user32.NewProc("GetSysColorBrush")
	pCreateFontW      = gdi32.NewProc("CreateFontW")
	pSetTextColor     = gdi32.NewProc("SetTextColor")
	pSetBkMode        = gdi32.NewProc("SetBkMode")
	pGetModuleHandleW = kernel32.NewProc("GetModuleHandleW")
	pWaitForSingleObj = kernel32.NewProc("WaitForSingleObject")
	pCloseHandle      = kernel32.NewProc("CloseHandle")
	pShellExecuteExW  = shell32.NewProc("ShellExecuteExW")
)

const (
	wmDestroy        = 0x0002
	wmSize           = 0x0005
	wmSetFont        = 0x0030
	wmCommand        = 0x0111
	wmCtlColorStatic = 0x0138
	emSetSel         = 0x00B1
	emReplaceSel     = 0x00C2

	wsOverlappedWin = 0x00CF0000
	wsVisible       = 0x10000000
	wsChild         = 0x40000000
	wsVScroll       = 0x00200000
	wsBorder        = 0x00800000
	esMultiline     = 0x0004
	esAutoVScroll   = 0x0040
	esReadOnly      = 0x0800
	bsMultiline     = 0x2000
	bsGroupBox      = 0x0007
	wsClipSiblings  = 0x04000000

	idTest       = 101
	idInstall    = 102
	idUninstall  = 103
	idOpenLog    = 104
	idHexcan     = 105
	idDumbMode   = 106
	idHexcanLog  = 107
	idHexcanRun  = 108
	idDetect     = 109
	idSettings   = 110
	idScan       = 111
	idElm        = 112
	idElmRun     = 113
	idElmLog     = 114
	idElmFind    = 115
	idStatsClear = 116
	idLegend     = 117
	idSlc        = 118
	idSlcRun     = 119
	idSlcLog     = 120
	idSlcFind    = 121
	wmTimer      = 0x0113
)

type wndClassEx struct {
	cbSize, style                    uint32
	lpfnWndProc                      uintptr
	cbClsExtra, cbWndExtra           int32
	hInstance, hIcon, hCursor, hbrBg uintptr
	lpszMenuName, lpszClassName      *uint16
	hIconSm                          uintptr
}

type msg struct {
	hwnd           uintptr
	message        uint32
	wParam, lParam uintptr
	time           uint32
	x, y           int32
}

type shellExecuteInfo struct {
	cbSize, fMask                       uint32
	hwnd                                uintptr
	lpVerb, lpFile, lpParameters, lpDir *uint16
	nShow                               int32
	hInstApp, lpIDList                  uintptr
	lpClass                             *uint16
	hkeyClass                           uintptr
	dwHotKey                            uint32
	hIconOrMonitor, hProcess            uintptr
}

var (
	hwndMain, hwndStatus, hwndLog, hwndLegend uintptr
	// rows[0]: ODIS section (install, test), rows[1]: HEX-V2 section, rows[3]: ELM327
	// section, rows[4]: SLCAN section (cables: 64-bit only), rows[2]: tools for every
	// interface (scan, settings); one group box each, shown in rowOrder: tools,
	// cables, ODIS as the last step.
	rows        [5][]uintptr
	groups      [5]uintptr
	rowOrder    = []int{2, 1, 3, 4, 0}
	hexToggle   uintptr
	elmToggle   uintptr
	slcToggle   uintptr
	guiFont     uintptr // buttons and labels
	guiMono     uintptr // log and device list
	statusColor uintptr = 0x606060
	dist        distFiles
	exeDir      string
	busy        sync.Mutex
)

func u16(s string) *uint16 { p, _ := syscall.UTF16PtrFromString(s); return p }

func setStatus(text string, color uintptr) {
	statusColor = color
	pSetWindowTextW.Call(hwndStatus, uintptr(unsafe.Pointer(u16(text))))
	pInvalidateRect.Call(hwndStatus, 0, 1)
}

func logLine(format string, a ...any) {
	line := time.Now().Format("15:04:05.000 ") + fmt.Sprintf(format, a...) + "\r\n"
	pSendMessageW.Call(hwndLog, emSetSel, 0xFFFFFFFF, 0xFFFFFFFF)
	pSendMessageW.Call(hwndLog, emReplaceSel, 0, uintptr(unsafe.Pointer(u16(line))))
}

func enableButtons(on bool) {
	v := uintptr(0)
	if on {
		v = 1
	}
	for _, row := range rows {
		for _, b := range row {
			pEnableWindow.Call(b, v)
		}
	}
}

// doDriverTool runs the driver's test tool (32-bit, the GUI is 64-bit) with
// arg ("" = full test, "-switch" = HEX-V2 dumb mode only) and shows its output.
// result is the key its outcome is remembered under for the step colours ("" = not remembered).
func doDriverTool(d *driver, arg, result, title, working, ok, failed string) {
	if !busy.TryLock() {
		return
	}
	enableButtons(false)
	go func() {
		defer func() { enableButtons(true); busy.Unlock() }()
		setStatus(working, 0x606060)
		logLine("---- %s (close VCDS and ODIS first) ----", title)
		var args []string
		if arg != "" {
			args = append(args, arg)
		}
		out, err := d.runTool(args...)
		for _, l := range strings.Split(strings.TrimSpace(out), "\n") {
			logLine("%s", strings.TrimRight(l, "\r"))
		}
		logLine("---- %s end ----", title)
		if err != nil {
			setStatus("FAILED - "+failed+" (see log)", 0x2020C0)
			if result != "" {
				setTestResult(result, "failed")
			}
			return
		}
		setStatus(ok, 0x208020)
		if result != "" {
			setTestResult(result, "ok")
		}
	}()
}

// doScan runs "Scan all cables" (scan.go) into the log.
func doScan() {
	if !busy.TryLock() {
		return
	}
	enableButtons(false)
	go func() {
		defer func() { enableButtons(true); busy.Unlock() }()
		setStatus("Scanning J2534 drivers, USB adapters, FTDI cables and COM ports (close ODIS and VCDS first)...", 0x606060)
		logLine("---- scan all cables ----")
		summary := runScan(logLine)
		logLine("---- scan end ----")
		setStatus("Scan done: "+summary+". Details in the log below.", 0x208020)
	}()
}

func doDumbMode() {
	doDriverTool(hexDrv, "-switch", "", "HEX-V2 dumb mode", "Switching the HEX-V2 cable to dumb mode...",
		"HEX-V2 is in dumb CAN mode. The driver repeats this switch on every connect.",
		"HEX-V2 not switched to dumb mode")
}

// doHexcanTest: open, dumb mode, TesterPresent to the engine ECU (0x7E0) ten times.
func doHexcanTest() {
	doDriverTool(hexDrv, "", "hexcan", "HEX-V2 test", "Testing the HEX-V2 cable (TesterPresent to the engine ECU, ignition on)...",
		"WORKS - the HEX-V2 sends and receives CAN frames; the engine ECU answered.",
		"no answer from the engine ECU; is the ignition on and the cable plugged in?")
}

// doElmTest: the same TesterPresent test through the ELM327 driver. Without a
// port yet, it opens "Find ELM327 dongle" (step 1) instead.
func doElmTest() {
	port := iniGet(elmDrv.ini(), "elmcan", "Port", "")
	if port == "" {
		setStatus("First find the dongle: pick it in this window, then run the test again.", 0x2020C0)
		showDetect(elmFinder)
		return
	}
	doDriverTool(elmDrv, "", "elmcan", "ELM327 test", "Testing the ELM327 on "+port+" (TesterPresent to the engine ECU, ignition on)...",
		"WORKS - the ELM327 sends and receives CAN frames; the engine ECU answered. Next: \"3. Use ELM327 dongle as VAS6154\".",
		"no answer from the engine ECU on "+port+"; dongle in the car, ignition on? Try \"1. Find ELM327 dongle\" again")
}

// doSlcTest: the same TesterPresent test through the SLCAN driver. Without a
// port yet, it opens "Find SLCAN adapter" (step 1) instead.
func doSlcTest() {
	port := iniGet(slcDrv.ini(), "slcan", "Port", "")
	if port == "" {
		setStatus("First find the adapter: pick it in this window, then run the test again.", 0x2020C0)
		showDetect(slcFinder)
		return
	}
	doDriverTool(slcDrv, "", "slcan", "SLCAN test", "Testing the SLCAN adapter on "+port+" (TesterPresent to the engine ECU, ignition on)...",
		"WORKS - the SLCAN adapter sends and receives CAN frames; the engine ECU answered. Next: \"3. Use SLCAN adapter as VAS6154\".",
		"no answer from the engine ECU on "+port+"; adapter wired to the OBD CAN pins (6/14), ignition on? Try \"1. Find SLCAN adapter\" again")
}

// toggleButton returns the register/remove button of driver d.
func toggleButton(d *driver) uintptr {
	switch d {
	case elmDrv:
		return elmToggle
	case slcDrv:
		return slcToggle
	}
	return hexToggle
}

func refreshInstallState() {
	for _, d := range allDrivers {
		if !d.available() {
			continue
		}
		if lib := d.registered(); lib != "" {
			logLine("%s: J2534 driver registered (%s); the shim shows it as VAS6154A.", d.label, lib)
		} else {
			logLine("%s: J2534 driver not registered. %q lets the %s act as the VAS6154.", d.label, d.toggleLabel(), d.label)
		}
		pSetWindowTextW.Call(toggleButton(d), uintptr(unsafe.Pointer(u16(d.toggleLabel()))))
	}
	defer refreshSteps()
	root, _ := os.ReadFile(plat.rootFile)
	for _, api := range plat.apis {
		switch lib := apiFile(string(root), api, "LIBRARY_FILE"); {
		case lib == "":
			logLine("ODIS (%s): %s is not on this PC.", plat.name, api)
		case isShim(lib):
			logLine("ODIS (%s): %s currently points to the VAS6154 mask shim (%s).", plat.name, api, lib)
		default:
			logLine("ODIS (%s): %s points to the original %s.", plat.name, api, plat.original)
		}
	}
	if ok, why := installStatus(); ok {
		logLine("ODIS uses this folder's shim: \"1. Install\" is done, again only after a VASMask update.")
	} else {
		logLine("ODIS: press \"1. Install into %s\" (needed: %s).", plat.users, why)
	}
}

// testMDF returns the MDF the MVCI server would use. On 32-bit it generates
// the mask MDF/CDF, on 64-bit it refreshes the shim's resource map from the VW MDFs.
func testMDF(log func(string, ...any)) string {
	mdf := apiMDF(plat, dist, plat.apis[0])
	if plat.ownMDF {
		b, err := os.ReadFile(plat.rootFile)
		if err == nil {
			err = writeMaskDescriptions(string(b), dist)
		}
		if err != nil {
			log("Mask MDF/CDF: %v", err)
		}
	} else {
		if err := writeResourceMap(plat, dist); err != nil {
			log("Resource map: %v", err)
		}
	}
	return mdf
}

func doTest() {
	if !busy.TryLock() {
		return
	}
	enableButtons(false)
	go func() {
		defer func() { enableButtons(true); busy.Unlock() }()
		// The D-PDU API keeps per-thread state; run the whole session on one OS thread.
		runtime.LockOSThread()
		defer runtime.UnlockOSThread()
		setStatus("Testing...", 0x606060)
		logLine("---- test start ----")
		r := runTest(dist.dll, testMDF(logLine), logLine)
		logLine("---- test end ----")
		if r.ok {
			setStatus(r.summary, 0x208020)
			setTestResult("odis", "ok")
		} else {
			setStatus("FAILED - "+r.summary, 0x2020C0)
			setTestResult("odis", "failed")
		}
	}()
}

// runElevated re-runs this exe as administrator with one argument and waits.
func runElevated(arg string) error {
	exe, _ := os.Executable()
	sei := shellExecuteInfo{
		fMask:        0x40, // SEE_MASK_NOCLOSEPROCESS
		hwnd:         hwndMain,
		lpVerb:       u16("runas"),
		lpFile:       u16(exe),
		lpParameters: u16(arg),
		nShow:        0,
	}
	sei.cbSize = uint32(unsafe.Sizeof(sei))
	if r, _, err := pShellExecuteExW.Call(uintptr(unsafe.Pointer(&sei))); r == 0 {
		return err
	}
	pWaitForSingleObj.Call(sei.hProcess, 0xFFFFFFFF)
	pCloseHandle.Call(sei.hProcess)
	return nil
}

func doElevated(arg, what string) {
	if !busy.TryLock() {
		return
	}
	enableButtons(false)
	go func() {
		defer func() { enableButtons(true); busy.Unlock() }()
		logLine("%s (administrator rights needed for %s)...", what, plat.rootFile)
		if err := runElevated(arg); err != nil {
			logLine("%s cancelled: %v", what, err)
			return
		}
		refreshInstallState()
		if d := registerArg(arg); d != nil && d.registered() != "" {
			setStatus(d.label+" "+d.noun+" registered. Now the ODIS section: \"1. Install\" if it is not green yet, then \"2. Run test\".", 0x208020)
		} else if arg == "-install" && len(installedAPIs()) > 0 {
			setStatus("Installed. In ODIS select the diagnostic interface VAS6154, then restart ODIS.", 0x208020)
		} else if arg == "-uninstall" && len(installedAPIs()) == 0 {
			setStatus("Original "+plat.original+" entries restored.", 0x606060)
		}
	}()
}

// registerArg is the driver an elevated "-<dir>-register" argument names.
func registerArg(arg string) *driver {
	for _, d := range allDrivers {
		if arg == "-"+d.dir+"-register" {
			return d
		}
	}
	return nil
}

// toggleDriver registers or removes driver d (elevated).
func toggleDriver(d *driver) {
	if d.registered() != "" {
		doElevated("-"+d.dir+"-unregister", "Removing the "+d.label+" J2534 driver")
	} else {
		doElevated("-"+d.dir+"-register", "Registering the "+d.label+" J2534 driver")
	}
}

func layout(w, h int32) {
	const pad, bh = 10, 48 // three text lines: long labels wrap, a step can add a note
	const caption = 20     // group box title height
	if len(rows[0]) == 0 { // WM_SIZE during CreateWindowEx, before the controls exist
		return
	}
	y := int32(pad)
	pMoveWindow.Call(hwndLegend, pad, uintptr(y), uintptr(w-pad*2), 20, 1)
	y += 20 + pad/2
	for _, r := range rowOrder {
		row := rows[r]
		if len(row) == 0 {
			continue
		}
		gh := int32(caption + bh + pad)
		cols := int32(len(row)) // each section fills the width
		bw := (w - pad*2 - pad*(cols+1)) / cols
		pMoveWindow.Call(groups[r], pad, uintptr(y), uintptr(w-pad*2), uintptr(gh), 1)
		for i, b := range row {
			pMoveWindow.Call(b, uintptr(pad*2+int32(i)*(bw+pad)), uintptr(y+caption), uintptr(bw), bh, 1)
		}
		y += gh + pad
	}
	pMoveWindow.Call(hwndStatus, pad, uintptr(y), uintptr(w-pad*2), 48, 1)
	top := y + 48 + pad
	bottom := h - pad
	if statsText != 0 {
		bottom -= statsPanelHeight + pad
		layoutStats(bottom+pad, w)
	}
	pMoveWindow.Call(hwndLog, pad, uintptr(top), uintptr(w-pad*2), uintptr(bottom-top), 1)
}

func wndProc(hwnd uintptr, m uint32, wp, lp uintptr) uintptr {
	switch m {
	case wmSize:
		layout(int32(lp&0xFFFF), int32((lp>>16)&0xFFFF))
		return 0
	case wmCtlColorStatic:
		if lp == hwndStatus {
			pSetTextColor.Call(wp, statusColor)
			pSetBkMode.Call(wp, 1) // TRANSPARENT
			r, _, _ := pGetSysColorBrush.Call(15)
			return r
		}
	case wmDrawItem:
		di := (*drawItem)(unsafe.Pointer(lp))
		if di.ctlType == odtStatic {
			drawLegend(di)
		} else {
			drawButton(di)
		}
		return 1
	case wmTimer:
		if wp == statsTimerID {
			refreshStats()
		}
		return 0
	case wmCommand:
		switch wp & 0xFFFF {
		case idTest:
			doTest()
		case idInstall:
			doElevated("-install", "Installing into "+plat.users)
		case idUninstall:
			doElevated("-uninstall", "Restoring original")
		case idOpenLog:
			exec.Command("notepad.exe", filepath.Join(exeDir, "vas6154shim.log")).Start()
		case idDumbMode:
			doDumbMode()
		case idHexcanRun:
			doHexcanTest()
		case idDetect:
			showDetect(hexFinder)
		case idElmFind:
			showDetect(elmFinder)
		case idSettings:
			showSettings()
		case idScan:
			doScan()
		case idStatsClear:
			clearStats()
		case idHexcanLog:
			exec.Command("notepad.exe", hexDrv.log()).Start()
		case idHexcan:
			toggleDriver(hexDrv)
		case idElmRun:
			doElmTest()
		case idElmLog:
			exec.Command("notepad.exe", elmDrv.log()).Start()
		case idElm:
			toggleDriver(elmDrv)
		case idSlcFind:
			showDetect(slcFinder)
		case idSlcRun:
			doSlcTest()
		case idSlcLog:
			exec.Command("notepad.exe", slcDrv.log()).Start()
		case idSlc:
			toggleDriver(slcDrv)
		}
		return 0
	case wmDestroy:
		pPostQuitMessage.Call(0)
		return 0
	}
	r, _, _ := pDefWindowProcW.Call(hwnd, uintptr(m), wp, lp)
	return r
}

func msgBox(text string, flags uintptr) {
	pMessageBoxW.Call(0, uintptr(unsafe.Pointer(u16(text))), uintptr(unsafe.Pointer(u16("VAS6154 Mask"))), flags)
}

func main() {
	exe, _ := os.Executable()
	exeDir = filepath.Dir(exe)
	dist = distPaths(exeDir)

	// Elevated helper modes, started by the GUI through "runas".
	if len(os.Args) > 1 {
		var err error
		switch os.Args[1] {
		case "-install":
			err = install(dist)
		case "-uninstall":
			err = uninstall(dist)
		case "-hexcan-register":
			err = hexDrv.enable(exeDir, dist)
		case "-hexcan-unregister":
			err = hexDrv.unregister()
		case "-elmcan-register":
			err = elmDrv.enable(exeDir, dist)
		case "-elmcan-unregister":
			err = elmDrv.unregister()
		case "-slcan-register":
			err = slcDrv.enable(exeDir, dist)
		case "-slcan-unregister":
			err = slcDrv.unregister()
		case "-j2534probe": // helper of "Scan all cables": opens one J2534 driver, prints one line
			if len(os.Args) > 2 {
				fmt.Println(j2534Probe(os.Args[2]))
			}
			return
		case "-scan": // headless "Scan all cables", report written to the file given as next argument
			var out []string
			log := func(f string, a ...any) { out = append(out, fmt.Sprintf(f, a...)) }
			out = append(out, "SUMMARY "+runScan(log))
			if len(os.Args) > 2 {
				os.WriteFile(os.Args[2], []byte(strings.Join(out, "\r\n")+"\r\n"), 0o644)
			}
			return
		case "-selftest": // headless test, log written to the file given as next argument
			var out []string
			log := func(f string, a ...any) { out = append(out, fmt.Sprintf(f, a...)) }
			r := runTest(dist.dll, testMDF(log), log)
			out = append(out, fmt.Sprintf("RESULT ok=%v: %s", r.ok, r.summary))
			if len(os.Args) > 2 {
				os.WriteFile(os.Args[2], []byte(strings.Join(out, "\r\n")+"\r\n"), 0o644)
			}
			if !r.ok {
				os.Exit(2)
			}
			return
		}
		if err != nil {
			msgBox(os.Args[1]+" failed:\n"+err.Error(), 0x10)
			os.Exit(1)
		}
		return
	}

	runtime.LockOSThread()
	hInst, _, _ := pGetModuleHandleW.Call(0)
	cursor, _, _ := pLoadCursorW.Call(0, 32512)
	wc := wndClassEx{
		lpfnWndProc:   syscall.NewCallback(wndProc),
		hInstance:     hInst,
		hCursor:       cursor,
		hbrBg:         16, // COLOR_BTNFACE + 1
		lpszClassName: u16("VAS6154Mask"),
	}
	wc.cbSize = uint32(unsafe.Sizeof(wc))
	pRegisterClassExW.Call(uintptr(unsafe.Pointer(&wc)))

	title := "VAS6154 Mask v" + version + " for VAS5054A (" + plat.name + ")"
	if anyDriver() {
		title = "VAS6154 Mask v" + version + " for VAS5054A, HEX-V2, ELM327 and SLCAN (" + plat.name + ")"
	}
	winH := 1000 // room for the legend, the step notes and the statistics panel
	hwndMain, _, _ = pCreateWindowExW.Call(0, uintptr(unsafe.Pointer(u16("VAS6154Mask"))),
		uintptr(unsafe.Pointer(u16(title))), wsOverlappedWin|wsVisible,
		0x80000000, 0x80000000, 1000, uintptr(winH), 0, 0, hInst, 0)

	// Button font; small enough for "Install into ODIS + ContiTool" on a quarter-width button.
	uiFont, _, _ := pCreateFontW.Call(^uintptr(13), 0, 0, 0, 400, 0, 0, 0, 1, 0, 0, 5, 0, uintptr(unsafe.Pointer(u16("Segoe UI"))))
	boldFont, _, _ := pCreateFontW.Call(^uintptr(19), 0, 0, 0, 700, 0, 0, 0, 1, 0, 0, 5, 0, uintptr(unsafe.Pointer(u16("Segoe UI"))))
	monoFont, _, _ := pCreateFontW.Call(^uintptr(14), 0, 0, 0, 400, 0, 0, 0, 1, 0, 0, 5, 0, uintptr(unsafe.Pointer(u16("Consolas"))))
	guiFont, guiMono = uiFont, monoFont

	control := func(text string, style, id uintptr) uintptr {
		h, _, _ := pCreateWindowExW.Call(0, uintptr(unsafe.Pointer(u16("BUTTON"))),
			uintptr(unsafe.Pointer(u16(text))), wsChild|wsVisible|style, 0, 0, 0, 0, hwndMain, id, hInst, 0)
		pSendMessageW.Call(h, wmSetFont, uiFont, 1)
		return h
	}
	// Owner-drawn: coloured by the state of their step (steps.go).
	button := func(text string, id uintptr) uintptr { return control(text, bsOwnerDraw, id) }
	loadTestResults()
	rows[0] = []uintptr{button("1. Install into "+plat.users, idInstall), button("2. Run test", idTest),
		button("Restore original", idUninstall), button("Open shim log", idOpenLog)}
	stepOfBtn[rows[0][0]], stepOfBtn[rows[0][1]] = "odis1", "odis2"
	hwndLegend, _, _ = pCreateWindowExW.Call(0, uintptr(unsafe.Pointer(u16("STATIC"))), 0,
		wsChild|wsVisible|ssOwnerDraw, 0, 0, 0, 0, hwndMain, idLegend, hInst, 0)
	// Group boxes after the buttons: lower in the z-order, so they never paint over them.
	odisTitle := "ODIS / ContiTool: install the VAS6154 mask and test it"
	if anyDriver() {
		odisTitle = "ODIS / ContiTool, last step for every interface: install the VAS6154 mask and test it (a VAS5054A needs only this)"
	}
	groups[0] = control(odisTitle, bsGroupBox|wsClipSiblings, 0)
	rows[2] = []uintptr{button("Scan all cables: J2534 drivers, FTDI/HEX cables, USB adapters, COM ports", idScan),
		button("Settings / version overrides (shim and cable drivers)", idSettings)}
	groups[2] = control("All interfaces: find what is connected, edit settings", bsGroupBox|wsClipSiblings, 0)
	if hexDrv.available() {
		hexToggle = button(hexDrv.toggleLabel(), idHexcan)
		rows[1] = []uintptr{button("1. Detect HEX-V2 cable", idDetect), button("2. Run HEX-V2 test", idHexcanRun), hexToggle,
			button("Switch HEX-V2 to dumb mode", idDumbMode), button("Open HEX-V2 log", idHexcanLog)}
		stepOfBtn[rows[1][0]], stepOfBtn[rows[1][1]], stepOfBtn[hexToggle] = "hex1", "hex2", "hex3"
		groups[1] = control("HEX-V2 cable (Ross-Tech or clone) as VAS6154: steps 1-3, then the ODIS section below",
			bsGroupBox|wsClipSiblings, 0)
	}
	if elmDrv.available() {
		elmToggle = button(elmDrv.toggleLabel(), idElm)
		rows[3] = []uintptr{button("1. Find ELM327 dongle (pair a Bluetooth one in Windows first)", idElmFind),
			button("2. Run ELM327 test", idElmRun), elmToggle, button("Open ELM327 log", idElmLog)}
		stepOfBtn[rows[3][0]], stepOfBtn[rows[3][1]], stepOfBtn[elmToggle] = "elm1", "elm2", "elm3"
		groups[3] = control("ELM327 dongle (iCar Pro, other Bluetooth or USB ELM327) as VAS6154, EXPERIMENTAL: steps 1-3, then the ODIS section below",
			bsGroupBox|wsClipSiblings, 0)
	}
	if slcDrv.available() {
		slcToggle = button(slcDrv.toggleLabel(), idSlc)
		rows[4] = []uintptr{button("1. Find SLCAN adapter (CANable, USBtin, CANUSB...)", idSlcFind),
			button("2. Run SLCAN test", idSlcRun), slcToggle, button("Open SLCAN log", idSlcLog)}
		stepOfBtn[rows[4][0]], stepOfBtn[rows[4][1]], stepOfBtn[slcToggle] = "slc1", "slc2", "slc3"
		groups[4] = control("SLCAN CAN adapter (CANable / USBtin / Lawicel CANUSB with slcan firmware) as VAS6154: steps 1-3, then the ODIS section below",
			bsGroupBox|wsClipSiblings, 0)
	}
	hint := "Follow the orange buttons: \"1. Install\" once, then \"2. Run test\" (VAS5054A plugged in, ODIS closed)."
	if anyDriver() {
		hint = "Follow the orange buttons. VAS5054A: ODIS section only. HEX-V2 / ELM327 / SLCAN: its steps 1-3 first."
	}
	hwndStatus, _, _ = pCreateWindowExW.Call(0, uintptr(unsafe.Pointer(u16("STATIC"))),
		uintptr(unsafe.Pointer(u16(hint))),
		wsChild|wsVisible, 0, 0, 0, 0, hwndMain, 0, hInst, 0)
	pSendMessageW.Call(hwndStatus, wmSetFont, boldFont, 1)
	hwndLog, _, _ = pCreateWindowExW.Call(0x200, uintptr(unsafe.Pointer(u16("EDIT"))), 0,
		wsChild|wsVisible|wsVScroll|wsBorder|esMultiline|esAutoVScroll|esReadOnly,
		0, 0, 0, 0, hwndMain, 0, hInst, 0)
	pSendMessageW.Call(hwndLog, wmSetFont, monoFont, 1)
	pSendMessageW.Call(hwndLog, 0x00C5, 0, 0) // EM_LIMITTEXT: no limit
	createStatsPanel(hInst, monoFont, control)

	var rc [4]int32
	pGetClientRect.Call(hwndMain, uintptr(unsafe.Pointer(&rc)))
	layout(rc[2], rc[3])
	pShowWindow.Call(hwndMain, 5)

	logLine("Shim: %s", dist.dll)
	for _, p := range []string{dist.dll, filepath.Join(exeDir, "vas6154shim.ini")} {
		if _, err := os.Stat(p); err != nil {
			logLine("MISSING: %s", p)
		}
	}
	refreshInstallState()

	var m msg
	for {
		r, _, _ := pGetMessageW.Call(uintptr(unsafe.Pointer(&m)), 0, 0, 0)
		if int32(r) <= 0 {
			break
		}
		pTranslateMessage.Call(uintptr(unsafe.Pointer(&m)))
		pDispatchMessageW.Call(uintptr(unsafe.Pointer(&m)))
	}
}
