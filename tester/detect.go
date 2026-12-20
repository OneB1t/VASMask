package main

import (
	"errors"
	"strings"
	"syscall"
	"unsafe"
)

// Finder window, one per driver:
//   - "Detect cable" (HEX-V2) lists every FTDI device (through the 32-bit test tool,
//     which uses the same FTD2XX library as the driver), pings each with the cable's
//     A0/02 frames and writes the chosen one into hexcan.ini. HEX-V2 clones report
//     many different names and serials.
//   - "Find ELM327 dongle" probes every COM port, Bluetooth ones too, for an ELM327
//     that takes raw CAN and writes the chosen port into elmcan.ini.
//   - "Find SLCAN adapter" probes every COM port for a Lawicel/SLCAN adapter
//     (CANable, USBtin...) and writes the chosen port into slcan.ini.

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
	detectWindowW       = 860
	detectWindowH       = 420
)

// detItem is one line of the finder's list.
type detItem struct {
	line    string
	current bool // what the driver uses now
	good    bool // answered as the right device: selected over current
}

type finder struct {
	drv            *driver // its test result is forgotten when another device is chosen
	title, working string
	find           func() (items []detItem, info string) // runs off the GUI thread
	use            func(i int) (status string, err error)
}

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
	detClassOK      bool
	detFinder       *finder
)

// ---------------- HEX-V2 cable ----------------

var hexFinder = &finder{
	drv:     hexDrv,
	title:   "Detect HEX-V2 cable",
	working: "Detecting: each FTDI device gets the HEX cable's ping (close VCDS and ODIS first)...",
	find:    findHex,
	use:     useHex,
}

var hexDevices []ftdiDevice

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
	ini := hexDrv.ini()
	desc := iniGet(ini, "hexcan", "Description", "Ross-Tech HEX-USB")
	serial := iniGet(ini, "hexcan", "Serial", "RT000001")
	return (desc != "" && d.description == desc) || (serial != "" && d.serial == serial)
}

func findHex() ([]detItem, string) {
	out, _ := hexDrv.runTool("-detect")
	devs, errText := parseDetect(out)
	hexDevices = devs
	var items []detItem
	n := 0
	for _, d := range devs {
		good := strings.HasPrefix(d.result, "HEX")
		if good {
			n++
		}
		items = append(items, detItem{line: d.description + "   serial " + d.serial + "   -> " + d.result,
			current: d.isCurrent(), good: good})
	}
	logLine("Detect cable: %d FTDI device(s)%s", len(devs), map[bool]string{true: ": " + errText, false: ""}[errText != ""])
	for _, d := range devs {
		logLine("  [%s] %q serial %q: %s", d.index, d.description, d.serial, d.result)
	}
	switch {
	case errText != "":
		return items, errText
	case len(devs) == 0:
		return items, "No FTDI device found. Plug in the cable and press \"Search again\"."
	}
	return items, "Found " + itoa(len(devs)) + " FTDI device(s), " + itoa(n) + " answered as HEX cable. " +
		"\"> \" = the one the driver uses now. A cable answers only on the car (12 V)."
}

// useHex writes the device into hexcan.ini: by serial number when it has one
// (unique), else by description.
func useHex(i int) (string, error) {
	d := hexDevices[i]
	desc, serial := "", d.serial
	if serial == "" {
		desc = d.description
	}
	ini := hexDrv.ini()
	err := iniSet(ini, "hexcan", "Description", desc)
	if err == nil {
		err = iniSet(ini, "hexcan", "Serial", serial)
	}
	if err != nil {
		return "", err
	}
	what := "serial " + serial
	if serial == "" {
		what = "description " + desc
	}
	logLine("HEX-V2: driver now uses the FTDI device with %s (%s).", what, ini)
	return "HEX-V2 cable set: " + d.description + " (" + what + "). Next: \"Run HEX-V2 test\".", nil
}

// ---------------- ELM327 dongle ----------------

var elmFinder = &finder{
	drv:   elmDrv,
	title: "Find ELM327 dongle",
	working: "Searching every COM port for an ELM327 (Bluetooth ports connect to the device: up to 25 s). " +
		"Pair the dongle in Windows first, plug it into the car, close other OBD programs...",
	find: findELM,
	use:  useELM,
}

var elmPorts []serialPort

func findELM() ([]detItem, string) {
	ports := findELMPorts()
	elmPorts = ports
	cur := iniGet(elmDrv.ini(), "elmcan", "Port", "")
	var items []detItem
	found, usable := 0, 0
	logLine("Find ELM327 dongle: %d COM port(s)", len(ports))
	for _, p := range ports {
		if p.baud != 0 {
			found++
		}
		if p.rawCAN {
			usable++
		}
		name := p.name
		if p.enum == "BTHENUM" {
			name = "Bluetooth: " + name
		}
		items = append(items, detItem{line: p.port + "  " + name + "   -> " + p.result,
			current: strings.EqualFold(p.port, cur), good: p.rawCAN})
		logLine("  %s  %s  %s: %s", p.port, p.name, p.via, p.result)
	}
	switch {
	case len(ports) == 0:
		return items, "No COM port. Pair the dongle in Windows (Bluetooth, PIN usually 1234 or 0000) or plug in the USB one, then \"Search again\"."
	case found == 0:
		return items, "No ELM327 answered. Is it plugged into the car (it needs 12 V) and paired? " +
			"A Bluetooth dongle has two COM ports: only the Outgoing one answers."
	case usable == 0:
		return items, "An ELM327 answered but rejects commands the driver needs (clone firmware): it cannot work as VAS6154."
	}
	return items, "Found " + itoa(found) + " ELM327, " + itoa(usable) + " usable. Select it and press \"Use selected\". " +
		"\"> \" = the port the driver uses now."
}

func useELM(i int) (string, error) {
	p := elmPorts[i]
	if p.baud == 0 {
		return "", errors.New("No ELM327 answered on " + p.port + ": select a line that says ELM327.")
	}
	ini := elmDrv.ini()
	err := iniSet(ini, "elmcan", "Port", p.port)
	if err == nil {
		err = iniSet(ini, "elmcan", "Baud", itoa(int(p.baud)))
	}
	if err != nil {
		return "", err
	}
	logLine("ELM327: driver now uses %s at %d baud (%s).", p.port, p.baud, ini)
	if !p.rawCAN {
		return "ELM327 set to " + p.port + ", but it rejects commands the driver needs; the test will likely fail.", nil
	}
	return "ELM327 set to " + p.port + ". Next: \"2. Run ELM327 test\" (in the car, ignition on).", nil
}

// ---------------- SLCAN adapter ----------------

var slcFinder = &finder{
	drv:   slcDrv,
	title: "Find SLCAN adapter",
	working: "Searching every COM port for an SLCAN adapter (CANable, USBtin, CANUSB...; Bluetooth ports connect " +
		"to the device: up to 25 s). Close other CAN programs (SavvyCAN, cangaroo...)...",
	find: findSLCAN,
	use:  useSLCAN,
}

var slcPorts []serialPort

func findSLCAN() ([]detItem, string) {
	ports := probePorts(probeSLCAN)
	slcPorts = ports
	cur := iniGet(slcDrv.ini(), "slcan", "Port", "")
	var items []detItem
	found := 0
	logLine("Find SLCAN adapter: %d COM port(s)", len(ports))
	for _, p := range ports {
		if p.slcan {
			found++
		}
		name := p.name
		if p.enum == "BTHENUM" {
			name = "Bluetooth: " + name
		}
		items = append(items, detItem{line: p.port + "  " + name + "   -> " + p.result,
			current: strings.EqualFold(p.port, cur), good: p.slcan})
		logLine("  %s  %s  %s: %s", p.port, p.name, p.via, p.result)
	}
	switch {
	case len(ports) == 0:
		return items, "No COM port. Plug in the adapter (a CANable needs its slcan firmware, not candleLight), then \"Search again\"."
	case found == 0:
		return items, "No SLCAN adapter answered. A CANable with candleLight (gs_usb) firmware has no COM port: " +
			"flash the slcan firmware. Close other programs that use the port."
	}
	return items, "Found " + itoa(found) + " SLCAN adapter(s). Select it and press \"Use selected\". " +
		"\"> \" = the port the driver uses now."
}

func useSLCAN(i int) (string, error) {
	p := slcPorts[i]
	if !p.slcan {
		return "", errors.New("No SLCAN adapter answered on " + p.port + ": select a line that says SLCAN.")
	}
	ini := slcDrv.ini()
	err := iniSet(ini, "slcan", "Port", p.port)
	if err == nil {
		err = iniSet(ini, "slcan", "Baud", itoa(int(p.baud)))
	}
	if err != nil {
		return "", err
	}
	logLine("SLCAN: driver now uses %s at %d baud (%s).", p.port, p.baud, ini)
	return "SLCAN adapter set to " + p.port + ". Next: \"2. Run SLCAN test\" (in the car, ignition on).", nil
}

// ---------------- window ----------------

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
	f := detFinder
	detEnable(false)
	enableButtons(false)
	pSendMessageW.Call(detList, lbResetContent, 0, 0)
	detInfoText(f.working)
	go func() {
		defer func() { detEnable(true); enableButtons(true); busy.Unlock() }()
		items, info := f.find()
		pick := -1
		for i, it := range items {
			mark := "  "
			if it.current {
				mark = "> "
				if pick < 0 {
					pick = i
				}
			}
			pSendMessageW.Call(detList, lbAddString, 0, uintptr(unsafe.Pointer(u16(mark+it.line))))
		}
		for i, it := range items { // a device that answered beats the configured one
			if it.good {
				pick = i
				break
			}
		}
		if pick >= 0 {
			pSendMessageW.Call(detList, lbSetCurSel, uintptr(pick), 0)
		}
		detInfoText(info)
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

func useSelected() {
	sel, _, _ := pSendMessageW.Call(detList, lbGetCurSel, 0, 0)
	i := int(int32(sel))
	n, _, _ := pSendMessageW.Call(detList, 0x018B, 0, 0) // LB_GETCOUNT
	if i < 0 || i >= int(n) {
		detInfoText("Select a device first.")
		return
	}
	status, err := detFinder.use(i)
	if err != nil {
		detInfoText(err.Error())
		return
	}
	setStatus(status, 0x208020)
	// Another cable or port: its test has to be run again.
	setTestResult(detFinder.drv.dir, "")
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

// showDetect opens the finder window of f and starts a search.
func showDetect(f *finder) {
	uiFont, monoFont := guiFont, guiMono
	if detWnd != 0 {
		return
	}
	detFinder = f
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
		uintptr(unsafe.Pointer(u16(f.title))), wsPopupWindow|wsCaption|wsThickFrame|wsVisible,
		0x80000000, 0x80000000, detectWindowW, detectWindowH, hwndMain, 0, hInst, 0)
	detInfo, _, _ = pCreateWindowExW.Call(0, uintptr(unsafe.Pointer(u16("STATIC"))), 0,
		wsChild|wsVisible, 0, 0, 0, 0, detWnd, 0, hInst, 0)
	pSendMessageW.Call(detInfo, wmSetFont, uiFont, 1)
	detList, _, _ = pCreateWindowExW.Call(0x200, uintptr(unsafe.Pointer(u16("LISTBOX"))), 0,
		wsChild|wsVisible|wsVScroll|lbsNotify|lbsNoIntegralHeight, 0, 0, 0, 0, detWnd, 0, hInst, 0)
	pSendMessageW.Call(detList, wmSetFont, monoFont, 1)
	for i, l := range []string{"Search again", "Use selected", "Close"} {
		detButtons[i], _, _ = pCreateWindowExW.Call(0, uintptr(unsafe.Pointer(u16("BUTTON"))),
			uintptr(unsafe.Pointer(u16(l))), wsChild|wsVisible, 0, 0, 0, 0, detWnd, uintptr(idDetAgain+i), hInst, 0)
		pSendMessageW.Call(detButtons[i], wmSetFont, uiFont, 1)
	}
	var rc [4]int32
	pGetClientRect.Call(detWnd, uintptr(unsafe.Pointer(&rc)))
	detLayout(rc[2], rc[3])
	runDetect()
}
