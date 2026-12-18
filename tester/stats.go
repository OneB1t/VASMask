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

// Live statistics panel under the log of the main window, refreshed every second.
// Two kinds of source, each rewriting a <name>.stats file once a second while it
// is in use, and once more when it is closed:
//   - the HEX-V2 and ELM327 J2534 drivers (j2534_core.c): CAN frames;
//   - every copy of the VAS6154 shim (shim.c, kind=dpdu): diagnostic messages
//     (requests and their results) of whatever interface ODIS uses through it,
//     the VAS5054A included. The shim cannot see the CAN frames below them.
//
// "Clear statistics" works on this side: it remembers the totals of each
// source's current session (key "opened") and shows the totals since then, and
// restarts the peaks. A new session of a source starts from zero anyway.

const statsTimerID = 1

var (
	pSetTimer = user32.NewProc("SetTimer")

	statsGroup, statsText, statsClear uintptr
	statsShown                        string
	statViews                         = map[string]*statView{} // by stats file
)

// statView is what the GUI keeps per source: the clear point and the peaks since then.
type statView struct {
	opened   string             // session the base belongs to
	base     map[string]float64 // totals ("*_total") at the last clear
	peak     map[string]float64 // largest value of each key since the clear
	lastTime string             // time of the last file the peaks saw
}

// statSource is one stats file; label is used until the file names its interface.
type statSource struct{ label, file string }

func (d *driver) statsFile() string { return filepath.Join(exeDir, d.dir, d.dir+".stats") }

// statSources gives at most two columns, so they fit the window: the cable
// driver and the shim copy (one per D-PDU API, ODIS-E and ODIS-S) whose stats
// were written last.
func statSources() []statSource {
	var cable, shim []statSource
	for _, d := range []*driver{hexDrv, elmDrv} {
		if d.available() {
			cable = append(cable, statSource{d.label, d.statsFile()})
		}
	}
	files, _ := filepath.Glob(filepath.Join(filepath.Dir(dist.dll), shimName+"*.stats"))
	for _, f := range files {
		shim = append(shim, statSource{"D-PDU API", f})
	}
	var srcs []statSource
	for _, group := range [][]statSource{shim, cable} {
		if s, ok := newest(group); ok {
			srcs = append(srcs, s)
		}
	}
	return srcs
}

// newest is the source whose file was written last; false when none exists.
func newest(srcs []statSource) (statSource, bool) {
	var best statSource
	var bestTime time.Time
	for _, s := range srcs {
		if fi, err := os.Stat(s.file); err == nil && fi.ModTime().After(bestTime) {
			best, bestTime = s, fi.ModTime()
		}
	}
	return best, !bestTime.IsZero()
}

// parseStats reads the key=value lines of a stats file.
func parseStats(text string) map[string]string {
	kv := map[string]string{}
	for _, l := range strings.Split(text, "\n") {
		if k, v, ok := strings.Cut(strings.TrimSpace(l), "="); ok {
			kv[k] = v
		}
	}
	deriveRates(kv)
	return kv
}

// deriveRates adds the kbit/s values the panel shows (so their peaks are kept too):
// data_kbps, the data bytes sent and received together, and for a CAN driver
// bus_kbps, the bits on the bus (frame overhead included, stuff bits not).
func deriveRates(kv map[string]string) {
	tx, rx := "tx_bytes_per_s", "rx_bytes_per_s"
	if kv["kind"] == "dpdu" {
		tx, rx = "req_bytes_per_s", "resp_bytes_per_s"
	}
	if _, ok := kv[tx]; ok {
		kv["data_kbps"] = strconv.FormatFloat((statNum(kv, tx)+statNum(kv, rx))*8/1000, 'f', 2, 64)
	}
	if _, ok := kv["bus_load_pct"]; ok {
		kv["bus_kbps"] = strconv.FormatFloat(statNum(kv, "bus_load_pct")*statNum(kv, "baud")/100/1000, 'f', 1, 64)
	}
}

// sizeText shows a byte count as B, kB or MB.
func sizeText(b float64) string {
	switch {
	case b >= 1e6:
		return fmt.Sprintf("%.2f MB", b/1e6)
	case b >= 1e4:
		return fmt.Sprintf("%.1f kB", b/1e3)
	}
	return fmt.Sprintf("%.0f B", b)
}

func statNum(kv map[string]string, k string) float64 {
	v, _ := strconv.ParseFloat(kv[k], 64)
	return v
}

// clear makes the current totals the new zero and restarts the peaks.
func (v *statView) clear(kv map[string]string) {
	*v = statView{opened: kv["opened"], base: map[string]float64{}, lastTime: kv["time"]}
	for k := range kv {
		if strings.HasSuffix(k, "_total") {
			v.base[k] = statNum(kv, k)
		}
	}
}

// total of key k since the last clear (a new session counts from its start).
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
	if v.peak == nil {
		v.peak = map[string]float64{}
	}
	for k := range kv {
		v.peak[k] = max(v.peak[k], statNum(kv, k))
	}
}

// statRow is one line of a column: name, the key of its last-second value, and its total.
type statRow struct {
	name, rateKey, unit string
	total               func(v *statView, kv map[string]string) string
}

func totalOf(k string) func(*statView, map[string]string) string {
	return func(v *statView, kv map[string]string) string { return strconv.FormatFloat(v.total(kv, k), 'f', 0, 64) }
}

func totalPeak(k, peakKey string) func(*statView, map[string]string) string {
	return func(v *statView, kv map[string]string) string {
		return fmt.Sprintf("%s, peak %.1f/s", totalOf(k)(v, kv), v.peak[peakKey])
	}
}

func totalBytes(bytes, count, per string) func(*statView, map[string]string) string {
	return func(v *statView, kv map[string]string) string {
		s := sizeText(v.total(kv, bytes))
		if n := v.total(kv, count); n > 0 {
			s += fmt.Sprintf(", %.1f B/%s", v.total(kv, bytes)/n, per)
		}
		return s
	}
}

func peakOf(k, format string, scale float64) func(*statView, map[string]string) string {
	return func(v *statView, kv map[string]string) string { return fmt.Sprintf(format, v.peak[k]/scale) }
}

// CAN frames of a J2534 driver.
var canRows = []statRow{
	{"frames sent", "tx_per_s", " /s", totalPeak("tx_total", "tx_per_s")},
	{"frames recv", "rx_per_s", " /s", totalPeak("rx_total", "rx_per_s")},
	{"bytes sent", "tx_bytes_per_s", " B/s", totalBytes("tx_bytes_total", "tx_total", "frame")},
	{"bytes recv", "rx_bytes_per_s", " B/s", totalBytes("rx_bytes_total", "rx_total", "frame")},
	{"data rate", "data_kbps", " kbit/s", peakOf("data_kbps", "peak %.2f kbit/s", 1)},
	{"bus rate", "bus_kbps", " kbit/s", peakOf("bus_kbps", "peak %.1f kbit/s", 1)},
	{"bus load", "bus_load_pct", " %", peakOf("bus_load_pct", "peak %.1f %%", 1)},
	{"not sent", "tx_failed_per_s", " /s", totalOf("tx_failed_total")},
	{"no ack", "tx_noack_per_s", " /s", totalOf("tx_noack_total")},
	{"retries", "retries_per_s", " /s", totalOf("retries_total")},
	{"rx dropped", "rx_dropped_per_s", " /s", totalOf("rx_dropped_total")},
	{"send time", "latency_avg_us", "", peakOf("latency_max_us", "peak %.2f ms", 1000)},
}

// Diagnostic messages through a shim copy (kind=dpdu).
var dpduRows = []statRow{
	{"requests", "req_per_s", " /s", totalPeak("req_total", "req_per_s")},
	{"responses", "resp_per_s", " /s", totalPeak("resp_total", "resp_per_s")},
	{"bytes sent", "req_bytes_per_s", " B/s", totalBytes("req_bytes_total", "req_total", "msg")},
	{"bytes recv", "resp_bytes_per_s", " B/s", totalBytes("resp_bytes_total", "resp_total", "msg")},
	{"data rate", "data_kbps", " kbit/s", peakOf("data_kbps", "peak %.2f kbit/s", 1)},
	{"resp. time", "resp_time_avg_us", "", peakOf("resp_time_max_us", "peak %.1f ms", 1000)},
	{"refused", "refused_per_s", " /s", totalOf("refused_total")},
	{"errors", "errors_per_s", " /s", totalOf("errors_total")},
}

const statLines = 14 // state, header and up to twelve rows

// statsColumn renders one source as statLines lines; now is for the age of the data.
func statsColumn(src statSource, kv map[string]string, v *statView, now time.Time) []string {
	col := make([]string, statLines)
	label, rows, what := src.label, canRows, "CAN frames"
	if kv["kind"] == "dpdu" {
		rows, what = dpduRows, "messages"
		if kv["interface"] != "" {
			label = kv["interface"]
		}
		if api := strings.TrimPrefix(kv["section"], shimName+"_"); api != kv["section"] {
			label += " via " + api
		}
	}
	ms, err := strconv.ParseInt(kv["time"], 10, 64)
	if err != nil {
		col[0] = label + ": no statistics yet"
		return col
	}
	age := now.Sub(time.UnixMilli(ms))
	up := time.Duration(statNum(kv, "uptime_s")) * time.Second
	live := kv["state"] == "open" && age <= 5*time.Second
	switch {
	case live && kv["baud"] != "":
		col[0] = fmt.Sprintf("%s: OPEN %s kbit/s, up %s", label,
			strconv.FormatFloat(statNum(kv, "baud")/1000, 'f', -1, 64), up)
	case live:
		col[0] = fmt.Sprintf("%s: OPEN, up %s", label, up)
	case kv["state"] == "open":
		col[0] = fmt.Sprintf("%s: NOT UPDATED for %s", label, age.Round(time.Second))
	default:
		col[0] = fmt.Sprintf("%s: closed %s ago", label, age.Round(time.Second))
	}
	col[1] = cell(what, "last second", "total / peak")
	for i, r := range rows {
		rate := "-"
		switch {
		case !live:
		case strings.HasSuffix(r.rateKey, "_us"):
			rate = fmt.Sprintf("avg %.2f ms", statNum(kv, r.rateKey)/1000)
		default:
			rate = fmt.Sprintf("%.*f%s", decimals(r.rateKey), statNum(kv, r.rateKey), r.unit)
		}
		col[2+i] = cell(r.name, rate, r.total(v, kv))
	}
	return col
}

// decimals of a last-second value: kbit/s of data are small numbers.
func decimals(key string) int {
	if key == "data_kbps" {
		return 2
	}
	return 1
}

func cell(name, rate, total string) string { return fmt.Sprintf("%-11s %-13s %s", name, rate, total) }

// statsTable puts the columns side by side.
func statsTable(cols [][]string) string {
	if len(cols) == 0 {
		return "No statistics yet: they appear while ODIS, ContiTool or a test uses an interface."
	}
	const width = 50
	var b strings.Builder
	for r := 0; r < statLines; r++ {
		line := ""
		for i, c := range cols {
			if i < len(cols)-1 {
				line += fmt.Sprintf("%-*s", width, c[r])
			} else {
				line += c[r]
			}
		}
		b.WriteString(strings.TrimRight(line, " ") + "\r\n")
	}
	return strings.TrimRight(b.String(), "\r\n")
}

func readStats(file string) map[string]string {
	text, _ := os.ReadFile(file)
	return parseStats(string(text))
}

func statViewOf(file string) *statView {
	if statViews[file] == nil {
		statViews[file] = &statView{}
	}
	return statViews[file]
}

func refreshStats() {
	if statsText == 0 {
		return
	}
	now := time.Now()
	var cols [][]string
	for _, src := range statSources() {
		kv, v := readStats(src.file), statViewOf(src.file)
		v.update(kv)
		cols = append(cols, statsColumn(src, kv, v, now))
	}
	s := statsTable(cols)
	if s != statsShown { // unchanged text is not set again: no flicker
		statsShown = s
		pSetWindowTextW.Call(statsText, uintptr(unsafe.Pointer(u16(s))))
	}
}

func clearStats() {
	for _, src := range statSources() {
		statViewOf(src.file).clear(readStats(src.file))
	}
	refreshStats()
}

// createStatsPanel adds the panel to the main window and starts its timer.
func createStatsPanel(hInst, monoFont uintptr, control func(string, uintptr, uintptr) uintptr) {
	statsClear = control("Clear statistics", 0, idStatsClear)
	title := "Live statistics, every second: diagnostic messages through the VAS6154 shim (VAS5054A)"
	if hexDrv.available() || elmDrv.available() {
		title = "Live statistics, every second: diagnostic messages through the VAS6154 shim (VAS5054A and every interface), " +
			"CAN frames of the HEX-V2 / ELM327 drivers"
	}
	statsGroup = control(title, bsGroupBox|wsClipSiblings, 0)
	statsText, _, _ = pCreateWindowExW.Call(0, uintptr(unsafe.Pointer(u16("EDIT"))), 0,
		wsChild|wsVisible|esMultiline|esReadOnly|0x0080, 0, 0, 0, 0, hwndMain, 0, hInst, 0) // ES_AUTOHSCROLL: no wrapping
	pSendMessageW.Call(statsText, wmSetFont, monoFont, 1)
	pSetTimer.Call(hwndMain, statsTimerID, 1000, 0)
	refreshStats()
}

// statsPanelHeight is the height the panel takes at the bottom of the window.
const statsPanelHeight = 20 + statLines*18 + 12 // lines of the 14 px Consolas font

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
