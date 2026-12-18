package main

import (
	"strings"
	"testing"
	"time"
)

// As written by j2534_core.c (writeStats) while the device is open.
const openStats = "[stats]\r\ntime=1797590817535\r\nopened=1797590734000\r\npid=13824\r\ninterface=HEX-V2\r\nstate=open\r\n" +
	"uptime_s=83\r\nbaud=500000\r\nchannels=1\r\ntx_per_s=65.4\r\nrx_per_s=65.4\r\ntx_bytes_per_s=523.1\r\n" +
	"rx_bytes_per_s=523.1\r\nbus_load_pct=2.9\r\ntx_failed_per_s=0.0\r\ntx_noack_per_s=1.0\r\nretries_per_s=0.0\r\n" +
	"rx_dropped_per_s=0.0\r\nlatency_avg_us=120\r\nlatency_max_us=465\r\ntx_total=199\r\nrx_total=198\r\n" +
	"tx_bytes_total=1592\r\nrx_bytes_total=1386\r\ntx_failed_total=0\r\ntx_noack_total=3\r\nretries_total=0\r\n" +
	"rx_dropped_total=0\r\n"

// As written by shim.c (writeStats), 64-bit copy for ODIS-E.
const shimStats = "[stats]\r\nkind=dpdu\r\ntime=1797590817535\r\nopened=1797590734000\r\npid=5684\r\n" +
	"interface=VAS5054A#012345678\r\nsection=PDUAPI_VAS6154_Shim_VW_D_PDU_API_OE\r\nstate=open\r\nuptime_s=2\r\n" +
	"req_per_s=31.9\r\nresp_per_s=25.9\r\nreq_bytes_per_s=95.7\r\nresp_bytes_per_s=129.6\r\nrefused_per_s=0.0\r\n" +
	"errors_per_s=7.0\r\nresp_time_avg_us=30215\r\nresp_time_max_us=36849\r\nreq_total=150\r\nresp_total=120\r\n" +
	"req_bytes_total=450\r\nresp_bytes_total=600\r\nrefused_total=0\r\nerrors_total=30\r\n"

var hexSrc = statSource{"HEX-V2", "hexcan.stats"}

func render(src statSource, kv map[string]string, v *statView, now time.Time) string {
	return statsTable([][]string{statsColumn(src, kv, v, now)})
}

func mustContain(t *testing.T, name, got string, want ...string) {
	t.Helper()
	for _, w := range want {
		if !strings.Contains(got, w) {
			t.Errorf("%s: %q missing in\n%s", name, w, got)
		}
	}
}

func TestStatsPanel(t *testing.T) {
	kv := parseStats(openStats)
	at := time.UnixMilli(1797590817535)
	v := &statView{}
	v.update(kv)
	mustContain(t, "open", render(hexSrc, kv, v, at.Add(500*time.Millisecond)),
		"HEX-V2: OPEN 500 kbit/s, up 1m23s", "65.4 /s", "199, peak 65.4/s", "1592 B, 8.0 B/frame",
		"1386 B, 7.0 B/frame", "peak 2.9 %",
		"data rate   8.37 kbit/s", "peak 8.37 kbit/s", "bus rate    14.5 kbit/s", "peak 14.5 kbit/s", "avg 0.12 ms", "peak 0.47 ms")
	mustContain(t, "stale", render(hexSrc, kv, v, at.Add(30*time.Second)), "NOT UPDATED for 30s")
	mustContain(t, "none", render(hexSrc, parseStats(""), &statView{}, at), "HEX-V2: no statistics yet")
	mustContain(t, "no sources", statsTable(nil), "No statistics yet")

	// Clear: totals restart from the clear point, peaks from zero.
	v.clear(kv)
	later := strings.NewReplacer("time=1797590817535", "time=1797590818535", "tx_total=199", "tx_total=209",
		"tx_bytes_total=1592", "tx_bytes_total=1672", "tx_per_s=65.4", "tx_per_s=10.0").Replace(openStats)
	kv2 := parseStats(later)
	v.update(kv2)
	mustContain(t, "cleared", render(hexSrc, kv2, v, at.Add(1500*time.Millisecond)),
		"10, peak 10.0/s", "80 B, 8.0 B/frame", "0, peak 65.4/s")

	// A new session counts from its own start, not from the old clear point.
	kv3 := parseStats(strings.Replace(later, "opened=1797590734000", "opened=1797590818000", 1))
	mustContain(t, "new session", render(hexSrc, kv3, v, at.Add(1500*time.Millisecond)), "209, peak")

	closed := parseStats(strings.Replace(openStats, "state=open", "state=closed", 1))
	mustContain(t, "closed", render(hexSrc, closed, &statView{}, at.Add(2*time.Second)), "closed 2s ago", "199, peak 0.0/s")
}

func TestShimStatsColumn(t *testing.T) {
	kv := parseStats(shimStats)
	at := time.UnixMilli(1797590817535)
	v := &statView{}
	v.update(kv)
	got := statsTable([][]string{
		statsColumn(statSource{"D-PDU API", "x.stats"}, kv, v, at),
		statsColumn(hexSrc, parseStats(openStats), &statView{}, at),
	})
	mustContain(t, "shim", got, "VAS5054A#012345678 via VW_D_PDU_API_OE: OPEN, up 2s", "messages",
		"requests    31.9 /s", "150, peak 31.9/s", "responses   25.9 /s", "120", "450 B, 3.0 B/msg",
		"600 B, 5.0 B/msg", "data rate   1.80 kbit/s", "resp. time  avg 30.21 ms", "peak 36.8 ms", "errors      7.0 /s", "30",
		"HEX-V2: OPEN 500 kbit/s")
	if lines := strings.Split(got, "\r\n"); len(lines) != statLines {
		t.Errorf("%d lines, want %d", len(lines), statLines)
	}
}

func TestSizeText(t *testing.T) {
	for b, want := range map[float64]string{0: "0 B", 9999: "9999 B", 12345: "12.3 kB", 2500000: "2.50 MB"} {
		if got := sizeText(b); got != want {
			t.Errorf("sizeText(%v) = %q, want %q", b, got, want)
		}
	}
}
