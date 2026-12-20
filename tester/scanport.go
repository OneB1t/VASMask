package main

import (
	"regexp"
	"sort"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"time"
	"unsafe"
)

// COM-port part of "Scan all cables": every present serial port, and on the
// USB ones (USB or FTDIBUS enumerator) an ELM327 probe, then an SLCAN probe.
// Bluetooth and built-in ports are listed but not opened: opening a Bluetooth
// port can block for a long time while Windows tries to connect ("Find ELM327
// dongle" and "Find SLCAN adapter" probe them too).

type serialPort struct {
	port, name, via, result string
	enum                    string // USB, FTDIBUS, BTHENUM, ACPI...
	baud                    uint32 // an ELM327 or SLCAN adapter answered at this rate (0 = none)
	rawCAN                  bool   // it accepts what the ELM327 driver needs
	slcan                   bool   // a Lawicel/SLCAN adapter answered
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

// comPorts lists the present serial ports, sorted by number, without opening them.
func comPorts() []serialPort {
	var out []serialPort
	for _, d := range listDevices(&guidDevclassPorts, "") {
		m := comNameRe.FindStringSubmatch(d.friendly)
		if m == nil {
			continue
		}
		p := serialPort{port: m[1], name: strings.TrimSpace(strings.Replace(d.friendly, m[0], "", 1))}
		p.enum = strings.ToUpper(strings.SplitN(d.instanceID, `\`, 2)[0])
		if id, ok := parseVidPid(d.hardwareID); ok {
			kind, _, _ := classifyUSB(id, d.busDesc, d.desc, d.friendly, d.mfg)
			p.via = strings.TrimSpace(p.enum + " " + hex4(id.vid) + ":" + hex4(id.pid) + " " + kind)
		} else {
			p.via = p.enum
		}
		out = append(out, p)
	}
	num := func(p string) int { n, _ := strconv.Atoi(strings.TrimPrefix(p, "COM")); return n }
	sort.Slice(out, func(i, j int) bool { return num(out[i].port) < num(out[j].port) })
	return out
}

func (p serialPort) usb() bool { return p.enum == "USB" || p.enum == "FTDIBUS" }

func scanSerialPorts() []serialPort {
	out := comPorts()
	for i := range out {
		p := &out[i]
		if p.usb() {
			probeELM(p)
			if p.baud != 0 {
				p.result += `; "Find ELM327 dongle" can set it up for the ELM327 driver`
				continue
			}
			elm := p.result
			probeSLCAN(p)
			if p.slcan {
				p.result += `; "Find SLCAN adapter" can set it up for the SLCAN driver`
			} else {
				p.result = elm + "; " + p.result
			}
		} else {
			p.result = "not opened (" + p.enum + " port)"
			if p.enum == "BTHENUM" {
				p.result += `; for a Bluetooth ELM327 (iCar...) use "Find ELM327 dongle"`
			}
		}
	}
	return out
}

// findELMPorts probes every COM port, Bluetooth ones too, for an ELM327.
func findELMPorts() []serialPort { return probePorts(probeELM) }

// probePorts runs probe on every COM port, Bluetooth ones too, at the same time:
// opening a Bluetooth port connects to the device, which takes seconds and
// blocks for long when it is off or out of range.
func probePorts(probe func(*serialPort)) []serialPort {
	ports := comPorts()
	var wg sync.WaitGroup
	for i := range ports {
		wg.Add(1)
		go func(p *serialPort) {
			defer wg.Done()
			done := make(chan serialPort, 1)
			go func(q serialPort) { probe(&q); done <- q }(*p)
			select {
			case q := <-done:
				*p = q
			case <-time.After(25 * time.Second):
				p.result = "no answer within 25 s (Bluetooth device off or out of range?)"
			}
		}(&ports[i])
	}
	wg.Wait()
	return ports
}

func hex4(v uint16) string {
	const digits = "0123456789ABCDEF"
	return string([]byte{digits[v>>12], digits[v>>8&15], digits[v>>4&15], digits[v&15]})
}

// probeELM looks for an ELM327 (or compatible, e.g. OBDLink STN) on p at the
// usual baud rates: ATZ (reset, answers "ELM327 vX.Y"), then ATI and AT@1, and
// whether it takes the commands the ELM327 driver needs. Sets p.result, p.baud, p.rawCAN.
func probeELM(p *serialPort) {
	p.result = elmProbe(p)
}

// openProbe opens a COM port for a probe; on failure it returns the result text.
func openProbe(p *serialPort) (syscall.Handle, string) {
	h, err := syscall.CreateFile(u16(`\\.\`+p.port), syscall.GENERIC_READ|syscall.GENERIC_WRITE, 0, nil,
		syscall.OPEN_EXISTING, 0, 0)
	if err != nil {
		if err == syscall.ERROR_ACCESS_DENIED {
			return 0, "in use by another program"
		}
		return 0, "cannot open: " + err.Error()
	}
	to := commTimeouts{ReadIntervalTimeout: 50, ReadTotalTimeoutConstant: 200, WriteTotalTimeoutConstant: 500}
	pSetCommTimeouts.Call(uintptr(h), uintptr(unsafe.Pointer(&to)))
	return h, ""
}

// setBaud sets 8N1 at baud with DTR and RTS on and empties the buffers.
// ok is false when the port is not a serial port at all (fatal) or does not take the rate.
func setBaud(h syscall.Handle, baud uint32) (ok bool, fatal string) {
	var d dcb
	d.DCBlength = uint32(unsafe.Sizeof(d))
	if r, _, _ := pGetCommState.Call(uintptr(h), uintptr(unsafe.Pointer(&d))); r == 0 {
		return false, "not a serial port (GetCommState failed)"
	}
	d.BaudRate, d.ByteSize, d.Parity, d.StopBits = baud, 8, 0, 0
	d.flags = 1 | 1<<4 | 1<<12 // fBinary, DTR on, RTS on
	if r, _, _ := pSetCommState.Call(uintptr(h), uintptr(unsafe.Pointer(&d))); r == 0 {
		return false, ""
	}
	pPurgeComm.Call(uintptr(h), 0xF)
	return true, ""
}

func elmProbe(p *serialPort) string {
	h, why := openProbe(p)
	if why != "" {
		return why
	}
	defer syscall.CloseHandle(h)
	for _, baud := range []uint32{38400, 115200, 9600} {
		if ok, fatal := setBaud(h, baud); fatal != "" {
			return fatal
		} else if !ok {
			continue
		}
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
		// The commands the driver cannot do without (elmcan_j2534.c), plus ATCSM0.
		var missing []string
		for _, c := range []string{"ATS1", "ATH1", "ATCAF0", "ATCSM0"} {
			if !strings.Contains(strings.ToUpper(elmCommand(h, c, 1000)), "OK") {
				missing = append(missing, c)
			}
		}
		elmCommand(h, "ATD", 1000) // back to the defaults
		p.baud = baud
		p.rawCAN = len(missing) == 0 || (len(missing) == 1 && missing[0] == "ATCSM0")
		switch {
		case len(missing) == 0:
			res += "; raw CAN OK"
		case p.rawCAN:
			res += "; raw CAN OK, but no ATCSM0 (may not acknowledge frames while monitoring)"
		default:
			res += "; NOT usable: rejects " + strings.Join(missing, " ") + " (clone firmware)"
		}
		return res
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

// probeSLCAN looks for a Lawicel/SLCAN adapter (CANable slcan firmware, USBtin,
// CANUSB...) on p: C (close the channel, answered with CR or BEL by
// Lawicel-style firmware), V (version) and N (serial). CANable-style firmware
// answers only V. The CAN channel is never opened. Sets p.result, p.baud, p.slcan.
func probeSLCAN(p *serialPort) {
	p.result = slcanProbe(p)
}

func slcanProbe(p *serialPort) string {
	h, why := openProbe(p)
	if why != "" {
		return why
	}
	defer syscall.CloseHandle(h)
	// USB CDC adapters (CANable, USBtin) take any rate; FTDI-based ones need theirs.
	for _, baud := range []uint32{115200, 1000000, 3000000} {
		if ok, fatal := setBaud(h, baud); fatal != "" {
			return fatal
		} else if !ok {
			continue
		}
		slcanCommand(h, "\r", 200) // end a half-typed command
		c := slcanCommand(h, "C", 300)
		v := slcanCommand(h, "V", 500)
		if strings.Contains(c+v, ">") || strings.Contains(strings.ToUpper(c+v), "ELM") {
			return `answers as an ELM327, not SLCAN (use "Find ELM327 dongle")`
		}
		ver := slcanLine(v)
		if ver == "?" || ver == "V" {
			ver = ""
		}
		// Lawicel-style firmware answers C with CR or BEL (the channel was not open).
		answered := c != "" && strings.Trim(c, "\r\a") == ""
		if ver == "" && !answered {
			continue
		}
		serial := slcanLine(slcanCommand(h, "N", 300))
		p.baud, p.slcan = baud, true
		res := "SLCAN adapter at " + itoa(int(baud)) + " baud"
		if ver != "" {
			res += ": version " + ver
		}
		if serial != "" && serial != "?" {
			res += ", serial " + serial
		}
		if !answered {
			res += " (CANable-style firmware: answers only V)"
		}
		return res
	}
	return "no SLCAN answer at 115200/1000000/3000000 baud"
}

// slcanCommand sends cmd + CR and reads until a reply ends (CR or BEL) or ms elapse.
func slcanCommand(h syscall.Handle, cmd string, ms int) string {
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
		if len(out) > 0 && (out[len(out)-1] == '\r' || out[len(out)-1] == '\a') {
			break
		}
	}
	return string(out)
}

// slcanLine is the first line of an SLCAN reply, "" when it has none or holds
// anything but printable ASCII (noise at a wrong baud rate).
func slcanLine(s string) string {
	for _, l := range strings.FieldsFunc(s, func(r rune) bool { return r == '\r' || r == '\n' || r == '\a' }) {
		l = strings.TrimSpace(l)
		if l == "" {
			continue
		}
		for _, r := range l {
			if r < 0x20 || r > 0x7E {
				return ""
			}
		}
		return l
	}
	return ""
}
