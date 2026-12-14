package main

import (
	"regexp"
	"sort"
	"strconv"
	"strings"
	"syscall"
	"time"
	"unsafe"
)

// COM-port part of "Scan all cables": every present serial port, and on the
// USB ones (USB or FTDIBUS enumerator) an ELM327 probe. Bluetooth and built-in
// ports are listed but not opened: opening a Bluetooth port can block for a
// long time while Windows tries to connect.

type serialPort struct {
	port, name, via, result string
}

type dcb struct {
	DCBlength, BaudRate, flags uint32
	wReserved, XonLim, XoffLim uint16
	ByteSize, Parity, StopBits byte
	XonChar, XoffChar          byte
	ErrorChar, EofChar         byte
	EvtChar                    byte
	wReserved1                 uint16
}

type commTimeouts struct {
	ReadIntervalTimeout, ReadTotalTimeoutMultiplier, ReadTotalTimeoutConstant uint32
	WriteTotalTimeoutMultiplier, WriteTotalTimeoutConstant                    uint32
}

var (
	pGetCommState    = kernel32.NewProc("GetCommState")
	pSetCommState    = kernel32.NewProc("SetCommState")
	pSetCommTimeouts = kernel32.NewProc("SetCommTimeouts")
	pPurgeComm       = kernel32.NewProc("PurgeComm")
	comNameRe        = regexp.MustCompile(`\((COM\d+)\)`)
)

func scanSerialPorts() []serialPort {
	var out []serialPort
	for _, d := range listDevices(&guidDevclassPorts, "") {
		m := comNameRe.FindStringSubmatch(d.friendly)
		if m == nil {
			continue
		}
		p := serialPort{port: m[1], name: strings.TrimSpace(strings.Replace(d.friendly, m[0], "", 1))}
		enum := strings.ToUpper(strings.SplitN(d.instanceID, `\`, 2)[0])
		if id, ok := parseVidPid(d.hardwareID); ok {
			kind, _, _ := classifyUSB(id, d.busDesc, d.desc, d.friendly, d.mfg)
			p.via = strings.TrimSpace(enum + " " + hex4(id.vid) + ":" + hex4(id.pid) + " " + kind)
		} else {
			p.via = enum
		}
		if enum == "USB" || enum == "FTDIBUS" {
			p.result = probeELM(p.port)
		} else {
			p.result = "not opened (" + enum + " port)"
		}
		out = append(out, p)
	}
	num := func(p string) int { n, _ := strconv.Atoi(strings.TrimPrefix(p, "COM")); return n }
	sort.Slice(out, func(i, j int) bool { return num(out[i].port) < num(out[j].port) })
	return out
}

func hex4(v uint16) string {
	const digits = "0123456789ABCDEF"
	return string([]byte{digits[v>>12], digits[v>>8&15], digits[v>>4&15], digits[v&15]})
}

// probeELM looks for an ELM327 (or compatible, e.g. OBDLink STN) on port at
// the usual baud rates: ATZ (reset, answers "ELM327 vX.Y"), then ATI and AT@1.
func probeELM(port string) string {
	h, err := syscall.CreateFile(u16(`\\.\`+port), syscall.GENERIC_READ|syscall.GENERIC_WRITE, 0, nil,
		syscall.OPEN_EXISTING, 0, 0)
	if err != nil {
		if err == syscall.ERROR_ACCESS_DENIED {
			return "in use by another program"
		}
		return "cannot open: " + err.Error()
	}
	defer syscall.CloseHandle(h)
	to := commTimeouts{ReadIntervalTimeout: 50, ReadTotalTimeoutConstant: 200, WriteTotalTimeoutConstant: 500}
	pSetCommTimeouts.Call(uintptr(h), uintptr(unsafe.Pointer(&to)))
	for _, baud := range []uint32{38400, 115200, 9600} {
		var d dcb
		d.DCBlength = uint32(unsafe.Sizeof(d))
		if r, _, _ := pGetCommState.Call(uintptr(h), uintptr(unsafe.Pointer(&d))); r == 0 {
			return "not a serial port (GetCommState failed)"
		}
		d.BaudRate, d.ByteSize, d.Parity, d.StopBits = baud, 8, 0, 0
		d.flags = 1 | 1<<4 | 1<<12 // fBinary, DTR on, RTS on
		if r, _, _ := pSetCommState.Call(uintptr(h), uintptr(unsafe.Pointer(&d))); r == 0 {
			continue
		}
		pPurgeComm.Call(uintptr(h), 0xF)
		elmCommand(h, "", 300) // flush a half-typed line
		reply := elmCommand(h, "ATZ", 2000)
		if !strings.Contains(strings.ToUpper(reply), "ELM") && !strings.Contains(strings.ToUpper(reply), "STN") {
			continue
		}
		elmCommand(h, "ATE0", 500)
		id := oneLine(elmCommand(h, "ATI", 1000))
		dev := oneLine(elmCommand(h, "AT@1", 1000))
		sti := oneLine(elmCommand(h, "STI", 1000))
		res := "ELM327-compatible at " + itoa(int(baud)) + " baud: " + id
		if sti != "" && sti != "?" {
			res = "OBDLink/STN at " + itoa(int(baud)) + " baud: " + sti + " (" + id + ")"
		}
		if dev != "" && dev != "?" {
			res += ", device \"" + dev + "\""
		}
		return res + "; not usable as VAS6154 (ELM327 is not a J2534/HEX interface)"
	}
	return "no ELM327 answer at 38400/115200/9600 baud (KKL/dumb K-line cable, VCP-mode HEX cable or other device)"
}

// elmCommand sends cmd + CR and reads until the '>' prompt or ms elapse.
func elmCommand(h syscall.Handle, cmd string, ms int) string {
	var n uint32
	b := []byte(cmd + "\r")
	syscall.WriteFile(h, b, &n, nil)
	var out []byte
	buf := make([]byte, 256)
	end := time.Now().Add(time.Duration(ms) * time.Millisecond)
	for time.Now().Before(end) {
		if syscall.ReadFile(h, buf, &n, nil) != nil {
			break
		}
		out = append(out, buf[:n]...)
		if strings.Contains(string(out), ">") {
			break
		}
	}
	return string(out)
}

// oneLine is the reply without the echoed command, prompt and blank lines.
func oneLine(s string) string {
	var parts []string
	lines := strings.FieldsFunc(s, func(r rune) bool { return r == '\r' || r == '\n' || r == '>' })
	for i, l := range lines {
		l = strings.TrimSpace(l)
		if l == "" || (i == 0 && strings.HasPrefix(strings.ToUpper(l), "AT")) || (i == 0 && strings.HasPrefix(strings.ToUpper(l), "STI")) {
			continue
		}
		parts = append(parts, l)
	}
	return strings.Join(parts, " ")
}
