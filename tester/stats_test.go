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

func render(kv map[string]string, v *statView, now time.Time) string {
	return statsTable([][]string{statsColumn("HEX-V2", kv, v, now)})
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
	mustContain(t, "open", render(kv, v, at.Add(500*time.Millisecond)),
		"HEX-V2: OPEN 500 kbit/s, up 1m23s", "65.4 /s", "199, peak 65.4/s", "1592 B",
		"1592 B, 8.0 B/frame", "1386 B, 7.0 B/frame", "peak 2.9 %", "avg 0.12 ms", "peak 0.47 ms")
	mustContain(t, "stale", render(kv, v, at.Add(30*time.Second)), "NOT UPDATED for 30s")
	mustContain(t, "none", render(parseStats(""), &statView{}, at), "no statistics yet")

	// Clear: totals restart from the clear point, peaks from zero.
	v.clear(kv)
	later := strings.NewReplacer("time=1797590817535", "time=1797590818535", "tx_total=199", "tx_total=209",
		"tx_bytes_total=1592", "tx_bytes_total=1672", "tx_per_s=65.4", "tx_per_s=10.0").Replace(openStats)
	kv2 := parseStats(later)
	v.update(kv2)
	got := render(kv2, v, at.Add(1500*time.Millisecond))
	mustContain(t, "cleared", got, "10, peak 10.0/s", "80 B, 8.0 B/frame", "0, peak 65.4/s")

	// A new driver session counts from its own start, not from the old clear point.
	kv3 := parseStats(strings.Replace(later, "opened=1797590734000", "opened=1797590818000", 1))
	mustContain(t, "new session", render(kv3, v, at.Add(1500*time.Millisecond)), "209, peak")

	closed := parseStats(strings.Replace(openStats, "state=open", "state=closed", 1))
	mustContain(t, "closed", render(closed, &statView{}, at.Add(2*time.Second)), "closed 2s ago", "199, peak 0.0/s")
}
