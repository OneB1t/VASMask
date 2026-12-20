package main

import (
	"fmt"
	"path/filepath"
	"strconv"
	"strings"
	"syscall"
	"unsafe"
)

// "Settings" window: every key of vas6154shim.ini ([shim]) and, with the HEX-V2
// ELM327 and SLCAN drivers, of hexcan.ini ([hexcan]), elmcan.ini ([elmcan]) and slcan.ini ([slcan]) as a text field. Empty = the default (for the
// PDUGetVersion overrides: the real value of the VCI). The shim and the driver
// read their ini when they are loaded, so ODIS has to be restarted after Save.

type fieldKind int

const (
	kText fieldKind = iota
	kNum            // decimal or 0x hex
	kVer            // a.b.c[.d] or a number, see parseVersionNum
	kBool           // 0 or 1
)

type settingField struct {
	key, hint string
	kind      fieldKind
}

type settingColumn struct {
	title, section string
	ini            func() string
	fields         []settingField
	showReal       bool // a "Real value" column from vas6154real.ini
	below          bool // placed under the previous column instead of beside it
}

// realIni is written by the shim on every PDUGetVersion of the masked module:
// the values the VCI reported, before the overrides.
func realIni() string { return filepath.Join(filepath.Dir(dist.ini), "vas6154real.ini") }

// realDisplay formats a [real] value of vas6154real.ini for field f.
func realDisplay(f settingField, raw string) string {
	if raw == "" {
		return ""
	}
	if f.kind == kVer {
		if v, ok := parseNum(raw); ok {
			return fmt.Sprintf("%d.%d.%d.%d", v>>24, v>>16&0xFF, v>>8&0xFF, v&0xFF)
		}
	}
	return raw
}

func shimColumns() []settingColumn {
	ini := func() string { return dist.ini }
	mask := settingColumn{title: "Shim: target and mask (vas6154shim.ini)", section: "shim", ini: ini}
	mask.fields = []settingField{
		{"Target", "Real D-PDU API DLL. After Install each API copy has its own Target in its [PDUAPI_VAS6154_Shim_<api>] section, which wins.", kText},
	}
	if plat.ownMDF {
		mask.fields = append(mask.fields,
			settingField{"MaskModuleTypeId", "Softing MDF module type whose names are masked (0 = all modules). Default 531.", kNum})
	} else {
		mask.fields = append(mask.fields,
			settingField{"FromTypeId", "MDF_VW module type of the real VCI: 12 = J2534 module.", kNum},
			settingField{"ToTypeId", "Module type reported instead: 14 = VAS6154A, 3 = VAS6154.", kNum},
			settingField{"MatchName", "'|' list: a module whose name contains one entry is masked, e.g. VAS5054|HEX-V2.", kText},
			settingField{"HideDuplicates", "1 = show a VCI registered twice for J2534 only once.", kBool},
			settingField{"ModuleName", "Name reported for the masked module; {serial} = serial from the real name. ODIS binds by ModuleName='VAS6154A'.", kText},
		)
	}
	mask.fields = append(mask.fields,
		settingField{"FromName", "Text replaced in names (when ModuleName is empty) and in HwName.", kText},
		settingField{"ToName", "Replacement for FromName.", kText},
		settingField{"Log", "1 = write vas6154shim.log next to the DLL.", kBool},
		settingField{"LogFile", "Other path for the shim log (empty = next to the DLL).", kText},
	)
	ver := settingColumn{title: "Shim: PDUGetVersion overrides (empty = real value)", section: "shim", ini: ini, showReal: true,
		fields: []settingField{
			{"HwName", "Hardware name string, e.g. VAS6154A.", kText},
			{"FwName", "Firmware name string.", kText},
			{"VendorName", "Vendor string, e.g. Volkswagen AG.", kText},
			{"PDUApiSwName", "D-PDU API software name string.", kText},
			{"MVCIPart1Version", "ISO 22900-1 version, a.b.c (packed 0xAABBCC00) or a number.", kVer},
			{"MVCIPart2Version", "ISO 22900-2 (D-PDU API) version, a.b.c or a number.", kVer},
			{"HwVersion", "Hardware version, a.b.c or a number.", kVer},
			{"FwVersion", "Firmware version, a.b.c or a number.", kVer},
			{"PDUApiSwVersion", "D-PDU API software version, a.b.c or a number.", kVer},
			{"HwSerialNumber", "Hardware serial number (decimal or 0x hex).", kNum},
			{"HwDate", "Hardware date, as the VCI encodes it (decimal or 0x hex; see the Run test log for the real value).", kNum},
			{"FwDate", "Firmware date (decimal or 0x hex).", kNum},
			{"PDUApiSwDate", "D-PDU API software date (decimal or 0x hex).", kNum},
			{"HwInterface", "Hardware interface id (decimal or 0x hex).", kNum},
		}}
	cols := []settingColumn{mask, ver}
	if hexDrv.available() {
		cols = append(cols, settingColumn{title: "HEX-V2 driver (hexcan\\hexcan.ini)", section: "hexcan", ini: hexDrv.ini,
			fields: []settingField{
				{"Description", "FTDI description of the cable (empty = match by serial only). \"Detect cable\" fills this.", kText},
				{"Serial", "FTDI serial number of the cable (empty = match by description only).", kText},
				{"FtdiLibrary", "FTDI D2XX library, default ftd2xx.dll.", kText},
				{"MinFirmware", "Lowest cable firmware accepted, major*100+minor: 196 = 1.96.", kNum},
				{"LatencyTimer", "FTDI latency timer in ms (2 = fast replies).", kNum},
				{"AckTimeout", "ms to wait for the cable's ack of a CAN frame.", kNum},
				{"CommandTimeout", "ms to wait for the reply to a setup command.", kNum},
				{"BatteryVoltage", "mV reported by READ_VBATT (the cable cannot measure it).", kNum},
				{"Log", "0 = off, 1 = calls and setup, 2 = also every CAN frame.", kNum},
				{"LogFile", "Other path for hexcan.log (empty = next to the DLL).", kText},
			}})
	}
	if elmDrv.available() {
		cols = append(cols, settingColumn{title: "ELM327 driver (elmcan\\elmcan.ini)", section: "elmcan", ini: elmDrv.ini,
			below: hexDrv.available(),
			fields: []settingField{
				{"Port", "COM port of the dongle, e.g. COM5. \"1. Find ELM327 dongle\" fills this and Baud.", kText},
				{"Baud", "Serial speed of a USB ELM327 (Bluetooth ports ignore it). Default 38400.", kNum},
				{"CommandTimeout", "ms to wait for the answer to an AT command. Default 1000.", kNum},
				{"ResponseTimeout", "ms the dongle listens for replies after sending a frame (ATST, max 1020). Default 1000.", kNum},
				{"Log", "0 = off, 1 = calls and setup, 2 = also every CAN frame and ELM line.", kNum},
				{"LogFile", "Other path for elmcan.log (empty = next to the DLL).", kText},
			}})
	}
	if slcDrv.available() {
		cols = append(cols, settingColumn{title: "SLCAN driver (slcan\\slcan.ini)", section: "slcan", ini: slcDrv.ini,
			below: hexDrv.available() || elmDrv.available(),
			fields: []settingField{
				{"Port", "COM port of the adapter, e.g. COM7. \"1. Find SLCAN adapter\" fills this and Baud.", kText},
				{"Baud", "Serial speed (USB CDC adapters such as the CANable ignore it). Default 115200.", kNum},
				{"CommandTimeout", "ms to wait for the answer to a command (C, Sn, O, V, N). Default 500.", kNum},
				{"AckTimeout", "ms to wait for the adapter to confirm a frame (z/Z). Default 100.", kNum},
				{"BatteryVoltage", "mV reported by READ_VBATT (an SLCAN adapter cannot measure it). Default 12000.", kNum},
				{"Log", "0 = off, 1 = calls and setup, 2 = also every CAN frame and adapter line.", kNum},
				{"LogFile", "Other path for slcan.log (empty = next to the DLL).", kText},
			}})
	}
	return cols
}

// parseVersionNum reads a version override the way the shim does (parseNum in
// shim.c): "a.b.c[.d]" packed one byte per part from the top, else a decimal
// or 0x number.
func parseVersionNum(s string) (uint32, bool) {
	s = strings.TrimSpace(s)
	if s == "" {
		return 0, false
	}
	if strings.Contains(s, ".") {
		parts := strings.Split(s, ".")
		if len(parts) > 4 {
			return 0, false
		}
		var v uint32
		for i, p := range parts {
			n, err := strconv.ParseUint(p, 10, 8)
			if err != nil {
				return 0, false
			}
			v |= uint32(n) << (24 - 8*i)
		}
		return v, true
	}
	return parseNum(s)
}

func parseNum(s string) (uint32, bool) {
	n, err := strconv.ParseUint(strings.TrimSpace(s), 0, 32)
	return uint32(n), err == nil
}

// validate returns "" when value suits the field.
func (f settingField) validate(value string) string {
	v := strings.TrimSpace(value)
	if v == "" {
		return ""
	}
	switch f.kind {
	case kNum:
		if _, ok := parseNum(v); !ok {
			return f.key + ": not a number (decimal or 0x hex)"
		}
	case kVer:
		if _, ok := parseVersionNum(v); !ok {
			return f.key + ": use a.b.c (each 0-255) or a number"
		}
	case kBool:
		if v != "0" && v != "1" {
			return f.key + ": 0 or 1"
		}
	}
	return ""
}

const (
	idSetSave   = 301
	idSetReload = 302
	idSetClear  = 303
	idSetClose  = 304
	idSetField  = 1000
	enSetFocus  = 0x0100
	settingsCls = "VAS6154MaskSettings"
)

var (
	pGetWindowTextW   = user32.NewProc("GetWindowTextW")
	pAdjustWindowRect = user32.NewProc("AdjustWindowRect")

	setWnd, setHint uintptr
	setCols         []settingColumn
	setEdits        [][]uintptr
	setReals        [][]uintptr // 0 where the column has no real value
	setLoaded       [][]string
	setClassOK      bool
)

func setHintText(s string) { pSetWindowTextW.Call(setHint, uintptr(unsafe.Pointer(u16(s)))) }

func getText(h uintptr) string {
	buf := make([]uint16, 1024)
	pGetWindowTextW.Call(h, uintptr(unsafe.Pointer(&buf[0])), uintptr(len(buf)))
	return syscall.UTF16ToString(buf)
}

// realNote says where the real values come from, or how to get them.
func realNote() string {
	t := iniGet(realIni(), "real", "Time", "")
	if t == "" {
		return "Real values not known yet: press \"Run test\" with the VCI connected (or open it in ODIS), then Reload."
	}
	return "Real values as the VCI reported them at " + t + " (" + iniGet(realIni(), "real", "Section", "") + ")."
}

func loadSettings() {
	setLoaded = make([][]string, len(setCols))
	for c, col := range setCols {
		setLoaded[c] = make([]string, len(col.fields))
		for i, f := range col.fields {
			v := iniGet(col.ini(), col.section, f.key, "")
			setLoaded[c][i] = v
			pSetWindowTextW.Call(setEdits[c][i], uintptr(unsafe.Pointer(u16(v))))
			if h := setReals[c][i]; h != 0 {
				pSetWindowTextW.Call(h, uintptr(unsafe.Pointer(u16(realDisplay(f, iniGet(realIni(), "real", f.key, ""))))))
			}
		}
	}
	setHintText("Click a field for its meaning. Empty = default / real value. " + realNote())
}

func saveSettings() {
	for c, col := range setCols {
		for i, f := range col.fields {
			if msg := f.validate(getText(setEdits[c][i])); msg != "" {
				setHintText("Not saved. " + msg)
				return
			}
		}
	}
	changed := 0
	for c, col := range setCols {
		for i, f := range col.fields {
			v := strings.TrimSpace(getText(setEdits[c][i]))
			if v == setLoaded[c][i] {
				continue
			}
			if err := iniSet(col.ini(), col.section, f.key, v); err != nil {
				setHintText("Cannot write " + col.ini() + ": " + err.Error() +
					". Move the folder somewhere writable or start VAS6154Mask as administrator.")
				return
			}
			logLine("Settings: [%s] %s=%s (%s)", col.section, f.key, v, col.ini())
			setLoaded[c][i] = v
			changed++
		}
	}
	setHintText("Saved " + itoa(changed) + " change(s). Restart ODIS / ContiTool so the shim and the driver read them.")
}

// clearVersionOverrides empties the PDUGetVersion column (not saved yet).
func clearVersionOverrides() {
	for c, col := range setCols {
		if strings.Contains(col.title, "PDUGetVersion") {
			for _, e := range setEdits[c] {
				pSetWindowTextW.Call(e, uintptr(unsafe.Pointer(u16(""))))
			}
		}
	}
	setHintText("Version overrides cleared: press Save to use the real VCI values again.")
}

func setWndProc(hwnd uintptr, m uint32, wp, lp uintptr) uintptr {
	switch m {
	case wmCommand:
		id := int(wp & 0xFFFF)
		switch {
		case id == idSetSave:
			saveSettings()
		case id == idSetReload:
			loadSettings()
		case id == idSetClear:
			clearVersionOverrides()
		case id == idSetClose:
			pDestroyWindow.Call(hwnd)
		case id >= idSetField && (wp>>16)&0xFFFF == enSetFocus:
			n := id - idSetField
			for _, col := range setCols {
				if n < len(col.fields) {
					f := col.fields[n]
					setHintText("[" + col.section + "] " + f.key + ": " + f.hint)
					break
				}
				n -= len(col.fields)
			}
		}
		return 0
	case wmClose:
		pDestroyWindow.Call(hwnd)
		return 0
	case wmDestroy:
		setWnd = 0
		return 0
	}
	r, _, _ := pDefWindowProcW.Call(hwnd, uintptr(m), wp, lp)
	return r
}

// showSettings opens the settings window.
func showSettings() {
	if setWnd != 0 {
		return
	}
	const pad, rowH, labelW, editW, realW, headH = 10, 26, 130, 210, 150, 24
	setCols = shimColumns()
	colW := func(c settingColumn) int {
		if c.showReal {
			return labelW + editW + pad + realW + pad*2
		}
		return labelW + editW + pad*2
	}
	// Top-left corner of each column.
	colX, colY := make([]int, len(setCols)), make([]int, len(setCols))
	clientW, bottom := 0, 0
	for c, col := range setCols {
		switch {
		case c == 0:
			colX[c], colY[c] = pad, pad
		case col.below:
			colX[c], colY[c] = colX[c-1], colY[c-1]+headH+len(setCols[c-1].fields)*rowH+pad
		default:
			colX[c], colY[c] = clientW, pad
		}
		clientW = max(clientW, colX[c]+colW(col))
		bottom = max(bottom, colY[c]+headH+len(col.fields)*rowH)
	}
	clientW += pad
	hintY := bottom + pad
	btnY := hintY + 44 + pad
	clientH := btnY + 30 + pad

	hInst, _, _ := pGetModuleHandleW.Call(0)
	if !setClassOK {
		cursor, _, _ := pLoadCursorW.Call(0, 32512)
		wc := wndClassEx{lpfnWndProc: syscall.NewCallback(setWndProc), hInstance: hInst, hCursor: cursor,
			hbrBg: 16, lpszClassName: u16(settingsCls)}
		wc.cbSize = uint32(unsafe.Sizeof(wc))
		pRegisterClassExW.Call(uintptr(unsafe.Pointer(&wc)))
		setClassOK = true
	}
	// Window size for the client area wanted (caption and frame added).
	rc := [4]int32{0, 0, int32(clientW), int32(clientH)}
	pAdjustWindowRect.Call(uintptr(unsafe.Pointer(&rc)), wsPopupWindow|wsCaption, 0)
	setWnd, _, _ = pCreateWindowExW.Call(0, uintptr(unsafe.Pointer(u16(settingsCls))),
		uintptr(unsafe.Pointer(u16("VAS6154 Mask settings"))), wsPopupWindow|wsCaption|wsVisible,
		0x80000000, 0x80000000, uintptr(rc[2]-rc[0]), uintptr(rc[3]-rc[1]), hwndMain, 0, hInst, 0)

	static := func(text string, x, y, w, h int, font uintptr) uintptr {
		s, _, _ := pCreateWindowExW.Call(0, uintptr(unsafe.Pointer(u16("STATIC"))), uintptr(unsafe.Pointer(u16(text))),
			wsChild|wsVisible, uintptr(x), uintptr(y), uintptr(w), uintptr(h), setWnd, 0, hInst, 0)
		pSendMessageW.Call(s, wmSetFont, font, 1)
		return s
	}
	setEdits = make([][]uintptr, len(setCols))
	setReals = make([][]uintptr, len(setCols))
	id := idSetField
	for c, col := range setCols {
		x, top := colX[c], colY[c]
		static(col.title, x, top, labelW+editW, headH-4, guiFont)
		if col.showReal {
			static("Real value", x+labelW+editW+pad, top, realW, headH-4, guiFont)
		}
		setEdits[c] = make([]uintptr, len(col.fields))
		setReals[c] = make([]uintptr, len(col.fields))
		for i, f := range col.fields {
			y := top + headH + i*rowH
			static(f.key, x, y+3, labelW, rowH-6, guiFont)
			e, _, _ := pCreateWindowExW.Call(0x200, uintptr(unsafe.Pointer(u16("EDIT"))), 0,
				wsChild|wsVisible|0x0080|0x00010000, // ES_AUTOHSCROLL, WS_TABSTOP
				uintptr(x+labelW), uintptr(y), uintptr(editW), uintptr(rowH-4), setWnd, uintptr(id), hInst, 0)
			pSendMessageW.Call(e, wmSetFont, guiMono, 1)
			setEdits[c][i] = e
			if col.showReal {
				setReals[c][i] = static("", x+labelW+editW+pad, y+3, realW, rowH-6, guiMono)
			}
			id++
		}
	}
	setHint = static("Click a field for its meaning. Empty = default / real value.", pad, hintY, clientW-pad*2, 44, guiFont)
	for i, l := range []string{"Save", "Reload", "Clear version overrides", "Close"} {
		b, _, _ := pCreateWindowExW.Call(0, uintptr(unsafe.Pointer(u16("BUTTON"))), uintptr(unsafe.Pointer(u16(l))),
			wsChild|wsVisible|0x00010000, uintptr(pad+i*(170+pad)), uintptr(btnY), 170, 30, setWnd, uintptr(idSetSave+i), hInst, 0)
		pSendMessageW.Call(b, wmSetFont, guiFont, 1)
	}
	loadSettings()
}
