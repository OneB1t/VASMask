package main

import (
	"os"
	"strings"
	"testing"
)

func TestParseVersionNum(t *testing.T) {
	for _, c := range []struct {
		in   string
		want uint32
		ok   bool
	}{
		{"31.1.0", 0x1F010000, true},
		{"2.2.0.1", 0x02020001, true},
		{"1", 1, true},
		{"0x01020300", 0x01020300, true},
		{"", 0, false},
		{"1.256", 0, false},
		{"1.2.3.4.5", 0, false},
		{"abc", 0, false},
	} {
		got, ok := parseVersionNum(c.in)
		if ok != c.ok || (ok && got != c.want) {
			t.Errorf("parseVersionNum(%q) = 0x%X %v, want 0x%X %v", c.in, got, ok, c.want, c.ok)
		}
	}
}

func TestFieldValidate(t *testing.T) {
	if (settingField{key: "X", kind: kNum}).validate("12x") == "" {
		t.Error("12x accepted as number")
	}
	if (settingField{key: "X", kind: kBool}).validate("2") == "" {
		t.Error("2 accepted as bool")
	}
	if m := (settingField{key: "X", kind: kVer}).validate("31.1.0"); m != "" {
		t.Error(m)
	}
	if m := (settingField{key: "X", kind: kNum}).validate(""); m != "" {
		t.Error("empty must mean default:", m)
	}
}

func TestClassifyUSB(t *testing.T) {
	for _, c := range []struct {
		id    usbID
		texts []string
		kind  string
		rel   bool
	}{
		{usbID{0x1A86, 0x7523}, []string{"USB-SERIAL CH340"}, "WCH CH340 USB-serial", true},
		{usbID{0x0403, 0x6001}, []string{"Ross-Tech HEX-V2"}, "Ross-Tech cable", true},
		{usbID{0x0403, 0xCC4C}, []string{"OpenPort 2.0 J2534 ECU Flash"}, "Tactrix OpenPort", true},
		{usbID{0x1234, 0x5678}, []string{"Softing VAS5054A"}, "VAS5054A", true},
		{usbID{0x1234, 0x5678}, []string{"TEXA Dataplug"}, "TEXA (proprietary protocol)", true},
		{usbID{0x046D, 0xC52B}, []string{"USB Receiver", "Logitech"}, "", false},
	} {
		kind, _, rel := classifyUSB(c.id, c.texts...)
		if kind != c.kind || rel != c.rel {
			t.Errorf("classifyUSB(%04X:%04X %v) = %q %v, want %q %v", c.id.vid, c.id.pid, c.texts, kind, rel, c.kind, c.rel)
		}
	}
	if id, ok := parseVidPid(`FTDIBUS\COMPORT&VID_0403&PID_6001`); !ok || id != (usbID{0x0403, 0x6001}) {
		t.Errorf("parseVidPid FTDIBUS = %v %v", id, ok)
	}
	if id, ok := parseVidPid(`USB\VID_1a86&PID_7523&REV_0264`); !ok || id != (usbID{0x1A86, 0x7523}) {
		t.Errorf("parseVidPid USB = %v %v", id, ok)
	}
}

func TestRossTechModel(t *testing.T) {
	for _, c := range []struct {
		d            ftdiDevice
		model, verdt string
	}{
		{ftdiDevice{description: "Ross-Tech HEX-V2", result: "HEX 1.97"}, "HEX-V2", "yes"},
		{ftdiDevice{description: "Ross-Tech HEX-USB", result: "HEX 1.90"}, "HEX-USB+CAN", "firmware 1.90 too old"},
		{ftdiDevice{description: "Ross-Tech KII-USB", result: "no answer"}, "KII-USB", "no: the HEX-V2 driver needs a CAN cable"},
		{ftdiDevice{description: "USB <-> Serial", result: "HEX 1.96"}, "clone", "yes"},
		{ftdiDevice{description: "FT232R USB UART", vidPid: "0403:6001", result: "no answer"}, "KKL", "no answer"},
		{ftdiDevice{description: "Ross-Tech HEX-V2", result: "in use by another program (VCDS, ODIS?)"}, "HEX-V2", "unknown: in use"},
	} {
		m, v := rossTechModel(c.d, 196)
		if !strings.Contains(m, c.model) || !strings.HasPrefix(v, c.verdt) {
			t.Errorf("rossTechModel(%+v) = %q / %q, want *%s* / %s*", c.d, m, v, c.model, c.verdt)
		}
	}
}

func TestParseJ2534Probe(t *testing.T) {
	if r := parseJ2534Probe("OK\t1.96\tVASMask HEX-V2 1.1.2\t04.04\r\n"); !strings.Contains(r, `J2534 API "04.04"`) {
		t.Error(r)
	}
	if r := parseJ2534Probe("ERROR\tPassThruOpen ERR_DEVICE_NOT_CONNECTED: no cable\n"); r != "PassThruOpen ERR_DEVICE_NOT_CONNECTED: no cable" {
		t.Error(r)
	}
	if r := parseJ2534Probe(""); r != "no result from the probe" {
		t.Error(r)
	}
}

func TestMatchesShim(t *testing.T) {
	if !matchesShim("VAS5054|HEX-V2", "HEX-V2") || !matchesShim("VAS5054|HEX-V2", "VAS5054A#123") || matchesShim("VAS5054|", "Tactrix") {
		t.Error("matchesShim")
	}
}

func TestOneLine(t *testing.T) {
	if s := oneLine("ATI\rELM327 v1.5\r\r>"); s != "ELM327 v1.5" {
		t.Errorf("%q", s)
	}
	if s := oneLine("OBDLink SX r4.2\r\r>"); s != "OBDLink SX r4.2" {
		t.Errorf("%q", s)
	}
}

func TestPeMachineOfSelf(t *testing.T) {
	// The test binary itself is a PE file of the build's architecture.
	if m := peMachine(testExe(t)); m != "x86" && m != "x64" {
		t.Errorf("peMachine(test exe) = %q", m)
	}
	if m := peMachine(`C:\does\not\exist.dll`); m != "" {
		t.Errorf("missing file = %q", m)
	}
}

func testExe(t *testing.T) string {
	exe, err := os.Executable()
	if err != nil {
		t.Skip(err)
	}
	return exe
}

func TestRealDisplay(t *testing.T) {
	ver := settingField{key: "FwVersion", kind: kVer}
	if s := realDisplay(ver, "0x1F010000"); s != "31.1.0.0" {
		t.Errorf("version = %q", s)
	}
	if s := realDisplay(settingField{key: "HwDate", kind: kNum}, "0x07E80C0E"); s != "0x07E80C0E" {
		t.Errorf("date = %q", s)
	}
	if s := realDisplay(ver, ""); s != "" {
		t.Errorf("unknown = %q", s)
	}
}

func TestSlcanLine(t *testing.T) {
	for in, want := range map[string]string{
		"V1013\r":        "V1013",
		"\r\aV0107\r":    "V0107",
		"NA123\r":        "NA123",
		"\r":             "",
		"\a":             "",
		"b1a2c3d main\r": "b1a2c3d main",
		"\x8f\x03\xfe\r": "",
		"":               "",
	} {
		if got := slcanLine(in); got != want {
			t.Errorf("slcanLine(%q) = %q, want %q", in, got, want)
		}
	}
}
