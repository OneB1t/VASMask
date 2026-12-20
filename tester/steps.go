package main

import (
	"bytes"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"syscall"
	"unsafe"
)

// Coloured step buttons: each setup step of the main window shows whether it is
// done (green), the one to do next (orange), failed (red) or not done yet
// (white); the other buttons are tools (grey). A legend at the top explains
// the colours. The states come from the system itself (cable chosen in the
// driver ini, driver registered, ODIS pointing to this folder's shim) and from
// the last test results, kept in vas6154mask.state next to the exe.

type stepState int

const (
	stTool   stepState = iota // not a setup step
	stTodo                    // not done yet
	stNext                    // the step to do now
	stDone                    // done
	stFailed                  // done, but it failed: do it again
)

// Colours (COLORREF 0x00BBGGRR) and legend texts of the states.
var stepLook = map[stepState]struct {
	color uintptr
	mark  string
	text  string
}{
	stNext:   {0x60D0FF, "\u25BA ", "do this next"},
	stDone:   {0xB8ECB8, "\u2713 ", "done"},
	stFailed: {0xB4B4FF, "\u2717 ", "failed - do it again"},
	stTodo:   {0xFAFAFA, "", "not done yet"},
	stTool:   {0xDCDCDC, "", "tool, only when needed"},
}

// stepInfo is a step's state and an optional second line for its button.
type stepInfo struct {
	state stepState
	note  string
}

var (
	stepsMu     sync.Mutex
	stepOfBtn   = map[uintptr]string{}  // button -> step key ("hex1", "odis2"...)
	stepInfos   = map[string]stepInfo{} // step key -> state
	stepBrushes = map[uintptr]uintptr{} // colour -> GDI brush
	testResults = map[string]string{}   // "hexcan", "elmcan", "slcan", "odis" -> "ok" / "failed"
	stateFile   string
)

func loadTestResults() {
	stateFile = filepath.Join(exeDir, "vas6154mask.state")
	for _, k := range []string{"hexcan", "elmcan", "slcan", "odis"} {
		if v := iniGet(stateFile, "tests", k, ""); v != "" {
			testResults[k] = v
		}
	}
}

// setTestResult records a test ("" forgets it, e.g. when another cable is chosen).
func setTestResult(key, result string) {
	stepsMu.Lock()
	if result == "" {
		delete(testResults, key)
	} else {
		testResults[key] = result
	}
	stepsMu.Unlock()
	iniSet(stateFile, "tests", key, result) // best effort: the folder may be read-only
	refreshSteps()
}

func lastTest(key string) string {
	stepsMu.Lock()
	defer stepsMu.Unlock()
	return testResults[key]
}

// installStatus tells whether every D-PDU API of ODIS on this PC points to this
// folder's current shim; when not, why (shown under the Install button).
func installStatus() (bool, string) {
	b, err := os.ReadFile(plat.rootFile)
	if err != nil {
		return false, "ODIS not found"
	}
	shim, _ := os.ReadFile(dist.dll)
	n := 0
	for _, api := range plat.apis {
		lib := apiFile(string(b), api, "LIBRARY_FILE")
		if lib == "" {
			continue // this API is not installed on the PC
		}
		n++
		switch {
		case !isShim(lib):
			return false, "not installed"
		case !strings.EqualFold(filepath.Clean(lib), filepath.Clean(dist.apiDLL(plat, api))):
			return false, "other VASMask folder"
		}
		if got, _ := os.ReadFile(lib); !bytes.Equal(got, shim) {
			return false, "older VASMask version"
		}
	}
	if n == 0 {
		return false, "ODIS not found"
	}
	return true, ""
}

// chain sets the states of one section's steps, in order: the first step not
// done is the next one, but only once the section was started (any step done
// or tried), so an interface nobody uses does not ask for attention.
func chain(st map[string]stepInfo, keys []string, done []bool, failed []bool, alwaysStarted bool) {
	started := alwaysStarted
	for i := range keys {
		started = started || done[i] || failed[i]
	}
	nextGiven := false
	for i, k := range keys {
		info := st[k]
		switch {
		case failed[i]:
			info.state, nextGiven = stFailed, true
		case done[i]:
			info.state = stDone
		case started && !nextGiven:
			info.state, nextGiven = stNext, true
		default:
			info.state = stTodo
		}
		st[k] = info
	}
}

// computeSteps reads the state of every setup step.
func computeSteps() map[string]stepInfo {
	st := map[string]stepInfo{}
	cable := func(d *driver, prefix string, chosen bool) {
		if !d.available() {
			return
		}
		t := lastTest(d.dir)
		chain(st, []string{prefix + "1", prefix + "2", prefix + "3"},
			[]bool{chosen || t == "ok", t == "ok", d.registered() != ""},
			[]bool{false, t == "failed", false}, false)
	}
	hexIni := hexDrv.ini()
	cable(hexDrv, "hex", iniGet(hexIni, "hexcan", "Serial", "") != "" || iniGet(hexIni, "hexcan", "Description", "") != "")
	cable(elmDrv, "elm", iniGet(elmDrv.ini(), "elmcan", "Port", "") != "")
	cable(slcDrv, "slc", iniGet(slcDrv.ini(), "slcan", "Port", "") != "")

	installed, why := installStatus()
	t := lastTest("odis")
	chain(st, []string{"odis1", "odis2"}, []bool{installed, installed && t == "ok"},
		[]bool{false, installed && t == "failed"}, true)
	if installed {
		st["odis1"] = stepInfo{st["odis1"].state, "(again only after an update)"}
	} else {
		st["odis1"] = stepInfo{st["odis1"].state, "(needed: " + why + ")"}
	}
	return st
}

// refreshSteps recomputes the states and repaints the buttons. Any goroutine.
func refreshSteps() {
	st := computeSteps()
	stepsMu.Lock()
	stepInfos = st
	stepsMu.Unlock()
	for _, row := range rows {
		for _, b := range row {
			pInvalidateRect.Call(b, 0, 1)
		}
	}
}

// ---------------- drawing ----------------

var (
	pFillRect         = user32.NewProc("FillRect")
	pDrawTextW        = user32.NewProc("DrawTextW")
	pDrawEdge         = user32.NewProc("DrawEdge")
	pDrawFocusRect    = user32.NewProc("DrawFocusRect")
	pCreateSolidBrush = gdi32.NewProc("CreateSolidBrush")
	pSelectObject     = gdi32.NewProc("SelectObject")
)

const (
	wmDrawItem   = 0x002B
	bsOwnerDraw  = 0x000B
	ssOwnerDraw  = 0x000D
	odtStatic    = 5
	odsSelected  = 0x0001
	odsDisabled  = 0x0004
	odsFocus     = 0x0010
	dtCenter     = 0x0001
	dtVCenter    = 0x0004
	dtWordBreak  = 0x0010
	dtSingleLine = 0x0020
	dtCalcRect   = 0x0400
	dtNoPrefix   = 0x0800
)

type rect struct{ l, t, r, b int32 }

type drawItem struct {
	ctlType, ctlID, itemID, itemAction, itemState uint32
	hwnd, hdc                                     uintptr
	rc                                            rect
	itemData                                      uintptr
}

func brush(color uintptr) uintptr {
	if b, ok := stepBrushes[color]; ok {
		return b
	}
	b, _, _ := pCreateSolidBrush.Call(color)
	stepBrushes[color] = b
	return b
}

func drawText(hdc uintptr, s string, r *rect, flags uintptr) {
	p, _ := syscall.UTF16FromString(s)
	pDrawTextW.Call(hdc, uintptr(unsafe.Pointer(&p[0])), uintptr(len(p)-1), uintptr(unsafe.Pointer(r)), flags)
}

// drawButton paints an owner-drawn button in the colour of its step.
func drawButton(di *drawItem) {
	stepsMu.Lock()
	info := stepInfo{state: stTool}
	if k, ok := stepOfBtn[di.hwnd]; ok {
		info = stepInfos[k]
	}
	stepsMu.Unlock()
	look := stepLook[info.state]
	r := di.rc
	pFillRect.Call(di.hdc, uintptr(unsafe.Pointer(&r)), brush(look.color))
	edge := uintptr(0x5) // EDGE_RAISED
	if di.itemState&odsSelected != 0 {
		edge = 0xA // EDGE_SUNKEN
	}
	pDrawEdge.Call(di.hdc, uintptr(unsafe.Pointer(&r)), edge, 0xF)
	pSelectObject.Call(di.hdc, guiFont)
	pSetBkMode.Call(di.hdc, 1)
	color := uintptr(0)
	if di.itemState&odsDisabled != 0 {
		color = 0x909090
	}
	pSetTextColor.Call(di.hdc, color)
	text := look.mark + getText(di.hwnd)
	if info.note != "" {
		text += "\n" + info.note
	}
	// Centre the wrapped text vertically: measure it first.
	in := rect{r.l + 6, r.t + 2, r.r - 6, r.b - 2}
	m := in
	drawText(di.hdc, text, &m, dtCenter|dtWordBreak|dtNoPrefix|dtCalcRect)
	if h := m.b - m.t; h < in.b-in.t {
		in.t += (in.b - in.t - h) / 2
	}
	drawText(di.hdc, text, &in, dtCenter|dtWordBreak|dtNoPrefix)
	if di.itemState&odsFocus != 0 {
		f := rect{r.l + 3, r.t + 3, r.r - 3, r.b - 3}
		pDrawFocusRect.Call(di.hdc, uintptr(unsafe.Pointer(&f)))
	}
}

// drawLegend paints the colour legend: a swatch and a text per state.
func drawLegend(di *drawItem) {
	r := di.rc
	face, _, _ := pGetSysColorBrush.Call(15)
	pFillRect.Call(di.hdc, uintptr(unsafe.Pointer(&r)), face)
	pSelectObject.Call(di.hdc, guiFont)
	pSetBkMode.Call(di.hdc, 1)
	pSetTextColor.Call(di.hdc, 0)
	x := r.l
	put := func(s string) {
		t := rect{x, r.t, r.r, r.b}
		m := t
		drawText(di.hdc, s, &m, dtSingleLine|dtNoPrefix|dtCalcRect)
		drawText(di.hdc, s, &t, dtSingleLine|dtVCenter|dtNoPrefix)
		x += m.r - m.l
	}
	put("Buttons:  ")
	for _, s := range []stepState{stNext, stDone, stFailed, stTodo, stTool} {
		look := stepLook[s]
		h := r.b - r.t
		sw := rect{x, r.t + (h-14)/2, x + 22, r.t + (h-14)/2 + 14}
		pFillRect.Call(di.hdc, uintptr(unsafe.Pointer(&sw)), brush(look.color))
		pDrawEdge.Call(di.hdc, uintptr(unsafe.Pointer(&sw)), 0x5, 0xF)
		x += 26
		put(look.text + "     ")
	}
}
