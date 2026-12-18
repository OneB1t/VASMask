package main

import (
	"fmt"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"time"
	"unsafe"
)

// Live CAN statistics panel under the log of the main window (64-bit, where the
// HEX-V2 and ELM327 drivers exist). Each driver (j2534_core.c, writeStats)
// rewrites <dir>.stats once a second while the VW D-PDU API has it open, and
// once more when it is closed; the panel reads them every second.
//
// "Clear statistics" works on this side: it remembers the totals of the
// driver's current session (key "opened") and shows the totals since then,
// and restarts the peaks. A new session of the driver starts from zero anyway.

const statsTimerID = 1

var (
	pSetTimer = user32.NewProc("SetTimer")

	statsGroup, statsText, statsClear uintptr
	statsShown                        string
	statViews                         = map[*driver]*statView{}
)

// statView is what the GUI keeps per driver: the clear point and the peaks since then.
type statView struct {
	opened                            string             // session the base belongs to
	base                              map[string]float64 // totals at the last clear
	peakTx, peakRx, peakLoad, peakLat float64
	lastTime                          string // time of the last file the peaks saw
}

var totalKeys = []string{"tx_total", "rx_total", "tx_bytes_total", "rx_bytes_total", "tx_failed_total",
	"tx_noack_total", "retries_total", "rx_dropped_total"}

func (d *driver) statsFile() string { return filepath.Join(exeDir, d.dir, d.dir+".stats") }

// parseStats reads the key=value lines of a stats file.
func parseStats(text string) map[string]string {
	kv := map[string]string{}
	for _, l := range strings.Split(text, "\n") {
		if k, v, ok := strings.Cut(strings.TrimSpace(l), "="); ok {
			kv[k] = v
		}
	}
	return kv
}

func statNum(kv map[string]string, k string) float64 {
	v, _ := strconv.ParseFloat(kv[k], 64)
	return v
}

// clear makes the current totals the new zero and restarts the peaks.
func (v *statView) clear(kv map[string]string) {
	*v = statView{opened: kv["opened"], base: map[string]float64{}, lastTime: kv["time"]}
	for _, k := range totalKeys {
		v.base[k] = statNum(kv, k)
	}
}

// total of key k since the last clear (a new driver session counts from its start).
func (v *statView) total(kv map[string]string, k string) float64 {
	t := statNum(kv, k)
	if v.base != nil && kv["opened"] == v.opened {
		t -= v.base[k]
	}
	return t
}

// update takes the peaks of a new live file.
func (v *statView) update(kv map[string]string) {
	if kv["state"] != "open" || kv["time"] == v.lastTime {
		return
	}
	v.lastTime = kv["time"]
	v.peakTx = max(v.peakTx, statNum(kv, "tx_per_s"))
	v.peakRx = max(v.peakRx, statNum(kv, "rx_per_s"))
	v.peakLoad = max(v.peakLoad, statNum(kv, "bus_load_pct"))
	v.peakLat = max(v.peakLat, statNum(kv, "latency_max_us"))
}

var statRows = []string{"", "", "frames sent", "frames received", "bytes sent", "bytes received", "bus load",
	"not sent", "no ack", "retries", "rx dropped", "send time"}

// statsColumn renders one driver as one cell per statRows entry; now is for the age of the data.
func statsColumn(label string, kv map[string]string, v *statView, now time.Time) []string {
	col := make([]string, len(statRows))
	ms, err := strconv.ParseInt(kv["time"], 10, 64)
	if err != nil {
		col[0] = label + ": no statistics yet"
		col[1] = "(while ODIS or a test uses it)"
		return col
	}
	age := now.Sub(time.UnixMilli(ms))
	up := time.Duration(statNum(kv, "uptime_s")) * time.Second
	live := kv["state"] == "open" && age <= 5*time.Second
	switch {
	case live:
		col[0] = fmt.Sprintf("%s: OPEN %s kbit/s, up %s", label,
			strconv.FormatFloat(statNum(kv, "baud")/1000, 'f', -1, 64), up)
	case kv["state"] == "open":
		col[0] = fmt.Sprintf("%s: NOT UPDATED for %s", label, age.Round(time.Second))
	default:
		col[0] = fmt.Sprintf("%s: closed %s ago", label, age.Round(time.Second))
	}
	col[1] = cell("last second", "total / peak")
	rate := func(k, unit string) string {
		if !live {
			return "-"
		}
		return fmt.Sprintf("%.1f%s", statNum(kv, k), unit)
	}
	tot := func(k string) string { return strconv.FormatFloat(v.total(kv, k), 'f', 0, 64) }
	avg := func(bytes, frames string) string {
		if f := v.total(kv, frames); f > 0 {
			return fmt.Sprintf(", %.1f B/frame", v.total(kv, bytes)/f)
		}
		return ""
	}
	col[2] = cell(rate("tx_per_s", " /s"), fmt.Sprintf("%s, peak %.1f/s", tot("tx_total"), v.peakTx))
	col[3] = cell(rate("rx_per_s", " /s"), fmt.Sprintf("%s, peak %.1f/s", tot("rx_total"), v.peakRx))
	col[4] = cell(rate("tx_bytes_per_s", " B/s"), tot("tx_bytes_total")+" B"+avg("tx_bytes_total", "tx_total"))
	col[5] = cell(rate("rx_bytes_per_s", " B/s"), tot("rx_bytes_total")+" B"+avg("rx_bytes_total", "rx_total"))
	col[6] = cell(rate("bus_load_pct", " %"), fmt.Sprintf("peak %.1f %%", v.peakLoad))
	col[7] = cell(rate("tx_failed_per_s", " /s"), tot("tx_failed_total"))
	col[8] = cell(rate("tx_noack_per_s", " /s"), tot("tx_noack_total"))
	col[9] = cell(rate("retries_per_s", " /s"), tot("retries_total"))
	col[10] = cell(rate("rx_dropped_per_s", " /s"), tot("rx_dropped_total"))
	lat := "-"
	if live {
		lat = fmt.Sprintf("avg %.2f ms", statNum(kv, "latency_avg_us")/1000)
	}
	col[11] = cell(lat, fmt.Sprintf("peak %.2f ms", v.peakLat/1000))
	return col
}

func cell(a, b string) string { return fmt.Sprintf("%-14s %s", a, b) }

// statsTable puts the drivers' columns side by side behind the row names.
func statsTable(cols [][]string) string {
	const width = 40
	var b strings.Builder
	for r, name := range statRows {
		line := fmt.Sprintf("%-16s", name)
		for i, c := range cols {
			if i < len(cols)-1 {
				line += fmt.Sprintf("%-*s", width, c[r])
			} else {
				line += c[r]
			}
		}
		b.WriteString(strings.TrimRight(line, " ") + "\r\n")
	}
	return strings.TrimSuffix(b.String(), "\r\n")
}

func statsDrivers() []*driver {
	var ds []*driver
	for _, d := range []*driver{hexDrv, elmDrv} {
		if d.available() {
			ds = append(ds, d)
		}
	}
	return ds
}

func readStats(d *driver) map[string]string {
	text, _ := os.ReadFile(d.statsFile())
	return parseStats(string(text))
}

func statViewOf(d *driver) *statView {
	if statViews[d] == nil {
		statViews[d] = &statView{}
	}
	return statViews[d]
}

func refreshStats() {
	if statsText == 0 {
		return
	}
	now := time.Now()
	var cols [][]string
	for _, d := range statsDrivers() {
		kv, v := readStats(d), statViewOf(d)
		v.update(kv)
		cols = append(cols, statsColumn(d.label, kv, v, now))
	}
	s := statsTable(cols)
	if s != statsShown { // unchanged text is not set again: no flicker
		statsShown = s
		pSetWindowTextW.Call(statsText, uintptr(unsafe.Pointer(u16(s))))
	}
}

func clearStats() {
	for _, d := range statsDrivers() {
		statViewOf(d).clear(readStats(d))
	}
	refreshStats()
}

// createStatsPanel adds the panel to the main window and starts its timer.
func createStatsPanel(hInst, uiFont, monoFont uintptr, control func(string, uintptr, uintptr) uintptr) {
	if len(statsDrivers()) == 0 {
		return
	}
	statsClear = control("Clear statistics", 0, idStatsClear)
	statsGroup = control("Live CAN statistics of the HEX-V2 / ELM327 driver, every second (bus load: estimate without stuff bits)",
		bsGroupBox|wsClipSiblings, 0)
	statsText, _, _ = pCreateWindowExW.Call(0, uintptr(unsafe.Pointer(u16("EDIT"))), 0,
		wsChild|wsVisible|esMultiline|esReadOnly|0x0080, 0, 0, 0, 0, hwndMain, 0, hInst, 0) // ES_AUTOHSCROLL: no wrapping
	pSendMessageW.Call(statsText, wmSetFont, monoFont, 1)
	pSetTimer.Call(hwndMain, statsTimerID, 1000, 0)
	refreshStats()
}

// statsPanelHeight is the height the panel takes at the bottom of the window.
const statsPanelHeight = 20 + 12*18 + 12 // 12 rows of the 14 px Consolas font

// layoutStats places the panel at y, w wide.
func layoutStats(y, w int32) {
	if statsText == 0 {
		return
	}
	const pad, bw, bh = 10, 140, 26
	pMoveWindow.Call(statsGroup, pad, uintptr(y), uintptr(w-pad*2), statsPanelHeight, 1)
	pMoveWindow.Call(statsText, pad*2, uintptr(y+20), uintptr(w-pad*5-bw), statsPanelHeight-26, 1)
	pMoveWindow.Call(statsClear, uintptr(w-pad*2-bw), uintptr(y+20), bw, bh, 1)
}
