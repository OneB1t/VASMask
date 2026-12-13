package main

import "testing"

func TestParseDetect(t *testing.T) {
	out := "DEVICE\t0\tSome other FTDI\tA1234567\tno answer\r\n" +
		"DEVICE\t1\tRoss-Tech HEX-USB\tRT000001\tHEX 1.96\r\n"
	devs, errText := parseDetect(out)
	if errText != "" || len(devs) != 2 {
		t.Fatalf("got %d devices, error %q", len(devs), errText)
	}
	if d := devs[1]; d.index != "1" || d.description != "Ross-Tech HEX-USB" || d.serial != "RT000001" || d.result != "HEX 1.96" {
		t.Errorf("device 1 = %+v", d)
	}
	if _, e := parseDetect("ERROR\tno FTDI device found\n"); e != "no FTDI device found" {
		t.Errorf("error = %q", e)
	}
}
