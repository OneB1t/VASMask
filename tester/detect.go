package main

import (
	"path/filepath"
	"strings"
	"syscall"
	"unsafe"
)

// "Detect cable" window: lists every FTDI device (through the 32-bit test tool,
// which uses the same FTD2XX library as the driver), pings each with the cable's
// A0/02 frames and writes the chosen one into hexcan.ini, so the driver opens
// exactly that device. HEX-V2 clones report many different names and serials.

const (
	idDetAgain = 201
	idDetUse   = 202
	idDetClose = 203

	lbsNotify           = 0x0001
	lbsNoIntegralHeight = 0x0100
	lbAddString         = 0x0180
	lbResetContent      = 0x0184
	lbSetCurSel         = 0x0186
	lbGetCurSel         = 0x0188
	wmClose             = 0x0010
	wsPopupWindow       = 0x80880000
	wsCaption           = 0x00C00000
	wsThickFrame        = 0x00040000
	detectClass         = "VAS6154MaskDetect"
	detectWindowW       = 760
	detectWindowH       = 420
)

type ftdiDevice struct {
	index, description, serial, result string
	// From newer hexcan_test builds: FT_DEVICE type number, "VVVV:PPPP" and the
	// raw reply to the version command (hex), empty when absent.
	ftdiType, vidPid, reply string
}

var (
	pDestroyWindow  = user32.NewProc("DestroyWindow")
	pGetClientRect  = user32.NewProc("GetClientRect")
	detWnd, detInfo uintptr
	detList         uintptr
	detButtons      [3]uintptr
	detDevices      []ftdiDevice
	detClassOK      bool
)

func hexcanIni() string { return filepath.Join(exeDir, "hexcan", "hexcan.ini") }

// parseDetect reads the "-detect" output of hexcan_test.exe.
func parseDetect(out string) (devs []ftdiDevice, errText string) {
	for _, l := range strings.Split(out, "\n") {
		f := strings.Split(strings.TrimRight(l, "\r"), "\t")
		switch {
		case len(f) >= 5 && f[0] == "DEVICE":
			d := ftdiDevice{index: f[1], description: f[2], serial: f[3], result: f[4]}
			if len(f) >= 8 {
				d.ftdiType, d.vidPid, d.reply = f[5], f[6], strings.TrimSpace(f[7])
			}
			devs = append(devs, d)
		case len(f) >= 2 && f[0] == "ERROR":
			errText = f[1]
		}
	}
	return devs, errText
}

// isCurrent: the device the driver opens with the current hexcan.ini.
func (d ftdiDevice) isCurrent() bool {
	ini := hexcanIni()
	desc := iniGet(ini, "hexcan", "Description", "Ross-Tech HEX-USB")
	serial := iniGet(ini, "hexcan", "Serial", "RT000001")
	return (desc != "" && d.description == desc) || (serial != "" && d.serial == serial)
}

func detInfoText(s string) {
	pSetWindowTextW.Call(detInfo, uintptr(unsafe.Pointer(u16(s))))
}

func detEnable(on bool) {
	v := uintptr(0)
	if on {
		v = 1
	}
	for _, b := range detButtons[:2] {
		pEnableWindow.Call(b, v)
	}
}

func runDetect() {
	if !busy.TryLock() {
		return
	}
	detEnable(false)
	enableButtons(false)
	pSendMessageW.Call(detList, lbResetContent, 0, 0)
	detInfoText("Detecting: each FTDI device gets the HEX cable's ping (close VCDS and ODIS first)...")
	go func() {
		defer func() { detEnable(true); enableButtons(true); busy.Unlock() }()
		out, _ := runHexcanTool("-detect")
		devs, errText := parseDetect(out)
		detDevices = devs
		pick := -1
		for i, d := range devs {
			mark := "  "
			if d.isCurrent() {
				mark = "> "
				if pick < 0 {
					pick = i
				}
			}
			line := mark + d.description + "   serial " + d.serial + "   -> " + d.result
			pSendMessageW.Call(detList, lbAddString, 0, uintptr(unsafe.Pointer(u16(line))))
		}
		for i, d := range devs { // a cable that answered beats the configured one
			if strings.HasPrefix(d.result, "HEX") {
				pick = i
				break
			}
		}
		if pick >= 0 {
			pSendMessageW.Call(detList, lbSetCurSel, uintptr(pick), 0)
		}
		switch {
		case errText != "":
			detInfoText(errText)
		case len(devs) == 0:
			detInfoText("No FTDI device found. Plug in the cable and press \"Detect again\".")
		default:
			n := 0
			for _, d := range devs {
				if strings.HasPrefix(d.result, "HEX") {
					n++
				}
			}
			detInfoText("Found " + itoa(len(devs)) + " FTDI device(s), " + itoa(n) + " answered as HEX cable. " +
				"\"> \" = the one the driver uses now. A cable answers only on the car (12 V).")
		}
		logLine("Detect cable: %d FTDI device(s)%s", len(devs), map[bool]string{true: ": " + errText, false: ""}[errText != ""])
		for _, d := range devs {
			logLine("  [%s] %q serial %q: %s", d.index, d.description, d.serial, d.result)
		}
	}()
}

func itoa(n int) string {
	if n == 0 {
		return "0"
	}
	var b []byte
	for ; n > 0; n /= 10 {
		b = append([]byte{byte('0' + n%10)}, b...)
	}
	return string(b)
}

// useSelected writes the selected device into hexcan.ini: by serial number when it
// has one (unique), else by description.
func useSelected() {
	sel, _, _ := pSendMessageW.Call(detList, lbGetCurSel, 0, 0)
	i := int(int32(sel))
	if i < 0 || i >= len(detDevices) {
		detInfoText("Select a device first.")
		return
	}
	d := detDevices[i]
	desc, serial := "", d.serial
	if serial == "" {
		desc = d.description
	}
	ini := hexcanIni()
	err := iniSet(ini, "hexcan", "Description", desc)
	if err == nil {
		err = iniSet(ini, "hexcan", "Serial", serial)
	}
	if err != nil {
		detInfoText("Cannot write " + ini + ": " + err.Error())
		return
	}
	what := "serial " + serial
	if serial == "" {
		what = "description " + desc
	}
	logLine("HEX-V2: driver now uses the FTDI device with %s (%s).", what, ini)
	setStatus("HEX-V2 cable set: "+d.description+" ("+what+"). Press \"Run HEX-V2 test\".", 0x208020)
	pDestroyWindow.Call(detWnd)
}

func detLayout(w, h int32) {
	const pad, bh, bw = 10, 30, 150
	pMoveWindow.Call(detInfo, pad, pad, uintptr(w-pad*2), 40, 1)
	pMoveWindow.Call(detList, pad, pad+44, uintptr(w-pad*2), uintptr(h-pad*3-44-bh), 1)
	for i, b := range detButtons {
		pMoveWindow.Call(b, uintptr(pad+int32(i)*(bw+pad)), uintptr(h-pad-bh), bw, bh, 1)
	}
}

func detWndProc(hwnd uintptr, m uint32, wp, lp uintptr) uintptr {
	switch m {
	case wmSize:
		if detList != 0 {
			detLayout(int32(lp&0xFFFF), int32((lp>>16)&0xFFFF))
		}
		return 0
	case wmCommand:
		switch wp & 0xFFFF {
		case idDetAgain:
			runDetect()
		case idDetUse:
			useSelected()
		case idDetClose:
			pDestroyWindow.Call(hwnd)
		}
		return 0
	case wmClose:
		pDestroyWindow.Call(hwnd)
		return 0
	case wmDestroy:
		detWnd, detList = 0, 0
		return 0
	}
	r, _, _ := pDefWindowProcW.Call(hwnd, uintptr(m), wp, lp)
	return r
}

// showDetect opens the "Detect cable" window (or brings it up) and starts a detection.
func showDetect() {
	uiFont, monoFont := guiFont, guiMono
	if detWnd != 0 {
		return
	}
	hInst, _, _ := pGetModuleHandleW.Call(0)
	if !detClassOK {
		cursor, _, _ := pLoadCursorW.Call(0, 32512)
		wc := wndClassEx{
			lpfnWndProc:   syscall.NewCallback(detWndProc),
			hInstance:     hInst,
			hCursor:       cursor,
			hbrBg:         16,
			lpszClassName: u16(detectClass),
		}
		wc.cbSize = uint32(unsafe.Sizeof(wc))
		pRegisterClassExW.Call(uintptr(unsafe.Pointer(&wc)))
		detClassOK = true
	}
	detWnd, _, _ = pCreateWindowExW.Call(0, uintptr(unsafe.Pointer(u16(detectClass))),
		uintptr(unsafe.Pointer(u16("Detect HEX-V2 cable"))), wsPopupWindow|wsCaption|wsThickFrame|wsVisible,
		0x80000000, 0x80000000, detectWindowW, detectWindowH, hwndMain, 0, hInst, 0)
	detInfo, _, _ = pCreateWindowExW.Call(0, uintptr(unsafe.Pointer(u16("STATIC"))), 0,
		wsChild|wsVisible, 0, 0, 0, 0, detWnd, 0, hInst, 0)
	pSendMessageW.Call(detInfo, wmSetFont, uiFont, 1)
	detList, _, _ = pCreateWindowExW.Call(0x200, uintptr(unsafe.Pointer(u16("LISTBOX"))), 0,
		wsChild|wsVisible|wsVScroll|lbsNotify|lbsNoIntegralHeight, 0, 0, 0, 0, detWnd, 0, hInst, 0)
	pSendMessageW.Call(detList, wmSetFont, monoFont, 1)
	for i, l := range []string{"Detect again", "Use selected", "Close"} {
		detButtons[i], _, _ = pCreateWindowExW.Call(0, uintptr(unsafe.Pointer(u16("BUTTON"))),
			uintptr(unsafe.Pointer(u16(l))), wsChild|wsVisible, 0, 0, 0, 0, detWnd, uintptr(idDetAgain+i), hInst, 0)
		pSendMessageW.Call(detButtons[i], wmSetFont, uiFont, 1)
	}
	var rc [4]int32
	pGetClientRect.Call(detWnd, uintptr(unsafe.Pointer(&rc)))
	detLayout(rc[2], rc[3])
	runDetect()
}
