/*
 * ELM327 transport of the VASMask J2534 driver (VASMask_ELMCAN.dll), for a
 * Vgate iCar Pro Bluetooth (or another ELM327 v1.4b+ dongle) on a COM port.
 * EXPERIMENTAL: an ELM327 is a command/response device, not a CAN adapter.
 * Raw CAN is emulated with AT commands (README.md, "ELM327"):
 *
 *  - idle: ATMA (monitor all) prints every frame on the bus;
 *  - send: a space stops ATMA, ATSH sets the id (only when it changes), then
 *    the data bytes are sent as hex; the ELM sends the frame and prints the
 *    frames that follow for ResponseTimeout, then ATMA starts again.
 *
 * ATCAF0 (no ISO-TP formatting by the ELM: the VW D-PDU API does ISO-TP and
 * TP2.0 itself), ATCFC0 (no automatic flow control) and ATCSM0 (the ELM
 * acknowledges frames while monitoring: on the diagnostic CAN the gateway and
 * the tester are the only nodes).
 *
 * Configuration: elmcan.ini next to the DLL, section [elmcan].
 */
#include "../j2534/j2534_core.h"

const char tpName[] = "ELM327";
const char tpSection[] = "elmcan";

static char cfgPort[32];
static int cfgBaud, cfgCmdTimeout, cfgResponseTimeout;

static HANDLE port, rxThread, stopEvent, promptEvent, writeEvent;
static CRITICAL_SECTION txLock;    /* one conversation with the ELM at a time */
static CRITICAL_SECTION writeLock; /* the overlapped write */
static CRITICAL_SECTION elmLock;   /* the fields below */
static int busy;       /* the ELM is not at its '>' prompt */
static int txWaiting;  /* a sender wants the prompt: do not restart ATMA */
static int monitor;    /* CAN is configured: ATMA whenever the ELM is idle */
static int monitoring; /* the running command is ATMA */
static int collecting; /* status lines go to replyBuf */
static DWORD monitorStart;
static char replyBuf[256];

static char line[256];
static int lineLen;
static int alive; /* the ELM answered since tpOpen */
static unsigned long hwBaud, curHeader;
static int curExt;
static char fwText[64];
static unsigned long vbattMv;
static DWORD vbattTick;

void tpInit(const char *ini)
{
	const char *s = tpSection;
	GetPrivateProfileStringA(s, "Port", "", cfgPort, sizeof cfgPort, ini);
	cfgBaud = GetPrivateProfileIntA(s, "Baud", 38400, ini);
	cfgCmdTimeout = GetPrivateProfileIntA(s, "CommandTimeout", 1000, ini);
	cfgResponseTimeout = GetPrivateProfileIntA(s, "ResponseTimeout", 1000, ini);
	InitializeCriticalSection(&txLock);
	InitializeCriticalSection(&writeLock);
	InitializeCriticalSection(&elmLock);
	logMsg("port %s, %d baud", cfgPort[0] ? cfgPort : "(not set)", cfgBaud);
}

/* ---------------- serial port ---------------- */

static int writeRaw(const char *s)
{
	OVERLAPPED ov = {0};
	DWORD w = 0, n = (DWORD)strlen(s);
	EnterCriticalSection(&writeLock);
	ov.hEvent = writeEvent;
	BOOL ok = WriteFile(port, s, n, &w, &ov);
	if (!ok && GetLastError() == ERROR_IO_PENDING)
		ok = GetOverlappedResult(port, &ov, &w, TRUE);
	LeaveCriticalSection(&writeLock);
	if (!ok || w != n) {
		logMsg("write to %s failed (error %lu): dongle out of range or unpaired?", cfgPort, GetLastError());
		return 0;
	}
	return 1;
}

/* Caller holds elmLock. */
static void startMonitor(void)
{
	if (!writeRaw("ATMA\r"))
		return;
	busy = monitoring = 1;
	monitorStart = GetTickCount();
	if (cfgLog > 1)
		logMsg("monitor on");
}

/* ---------------- receive path ---------------- */

static int hexDigit(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	return -1;
}

/* A frame line with ATH1 ATS1 ATCAF0: "7E8 03 7F 3E 11" (11-bit id) or
 * "18 DA F1 10 03 7F 3E 11" (29-bit id). Anything else is a status line. */
static int parseFrame(const char *s, canmsg *m)
{
	unsigned long v[16];
	int len[16], n = 0;
	while (*s) {
		while (*s == ' ')
			s++;
		if (!*s)
			break;
		if (n == 16)
			return 0;
		v[n] = 0;
		len[n] = 0;
		for (; *s && *s != ' '; s++) {
			int d = hexDigit(*s);
			if (d < 0 || len[n] == 8)
				return 0;
			v[n] = v[n] << 4 | d;
			len[n]++;
		}
		n++;
	}
	int hdr;
	if (n >= 1 && len[0] == 3) {
		hdr = 1;
		m->id = v[0];
		m->rxStatus = 0;
	} else if (n >= 4 && len[0] == 2 && len[1] == 2 && len[2] == 2 && len[3] == 2) {
		hdr = 4;
		m->id = v[0] << 24 | v[1] << 16 | v[2] << 8 | v[3];
		m->rxStatus = CAN_29BIT_ID;
	} else {
		return 0;
	}
	if (n - hdr > 8)
		return 0;
	for (int i = hdr; i < n; i++) {
		if (len[i] != 2)
			return 0;
		m->data[i - hdr] = (unsigned char)v[i];
	}
	m->len = (unsigned char)(n - hdr);
	return 1;
}

static int quiet(const char *s)
{
	return !strcmp(s, "OK") || !strcmp(s, "NO DATA") || !strcmp(s, "STOPPED") || !strcmp(s, "?");
}

static void onLine(const char *s)
{
	canmsg m = {0};
	if (parseFrame(s, &m)) {
		canDeliver(&m);
		return;
	}
	EnterCriticalSection(&elmLock);
	int col = collecting;
	if (col && strlen(replyBuf) + strlen(s) + 2 < sizeof replyBuf) {
		if (replyBuf[0])
			strcat(replyBuf, " ");
		strcat(replyBuf, s);
	}
	LeaveCriticalSection(&elmLock);
	if (cfgLog > 1 || (!col && !quiet(s)))
		logMsg("ELM: %s", s);
}

static void onPrompt(void)
{
	EnterCriticalSection(&elmLock);
	int wasMonitor = monitoring;
	DWORD ran = GetTickCount() - monitorStart;
	busy = monitoring = 0;
	alive = 1;
	if (txWaiting || !monitor) {
		if (txWaiting)
			SetEvent(promptEvent);
		LeaveCriticalSection(&elmLock);
		return;
	}
	LeaveCriticalSection(&elmLock);
	/* ATMA that ends at once (CAN ERROR, BUFFER FULL, no car) is restarted
	 * at most five times a second. */
	if (wasMonitor && ran < 200)
		Sleep(200);
	EnterCriticalSection(&elmLock);
	if (!busy && !txWaiting && monitor)
		startMonitor();
	LeaveCriticalSection(&elmLock);
}

static void received(char c)
{
	if (c == '\r' || c == '\n' || c == '>') {
		if (lineLen) {
			line[lineLen] = 0;
			lineLen = 0;
			onLine(line);
		}
		if (c == '>')
			onPrompt();
	} else if (c && lineLen < (int)sizeof line - 1) {
		line[lineLen++] = c;
	}
}

static DWORD WINAPI rxLoop(LPVOID arg)
{
	OVERLAPPED ov = {0};
	char buf[512];
	(void)arg;
	ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
	HANDLE waits[2] = {ov.hEvent, stopEvent};
	for (;;) {
		DWORD got = 0;
		BOOL ok = ReadFile(port, buf, sizeof buf, &got, &ov);
		if (!ok && GetLastError() == ERROR_IO_PENDING) {
			if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) != WAIT_OBJECT_0) {
				CancelIo(port);
				GetOverlappedResult(port, &ov, &got, TRUE);
				break;
			}
			ok = GetOverlappedResult(port, &ov, &got, FALSE);
		}
		if (!ok) {
			logMsg("read from %s failed (error %lu): dongle out of range?", cfgPort, GetLastError());
			if (WaitForSingleObject(stopEvent, 500) == WAIT_OBJECT_0)
				break;
			continue;
		}
		for (DWORD i = 0; i < got; i++)
			received(buf[i]);
		if (WaitForSingleObject(stopEvent, 0) == WAIT_OBJECT_0)
			break;
	}
	CloseHandle(ov.hEvent);
	return 0;
}

/* ---------------- commands ---------------- */

/* Takes the ELM to its prompt so commands can be sent: stops ATMA or the
 * listening after a frame. The caller holds txLock and calls releasePrompt
 * when it returns 1. */
static int acquirePrompt(void)
{
	EnterCriticalSection(&elmLock);
	txWaiting++;
	int b = busy;
	if (b)
		ResetEvent(promptEvent);
	LeaveCriticalSection(&elmLock);
	if (!b)
		return 1;
	DWORD start = GetTickCount();
	int tries = 0;
	do {
		/* Any character stops the ELM; at the prompt it ignores a space. */
		if (tries++)
			statRetry();
		if (!writeRaw(" "))
			break;
		if (WaitForSingleObject(promptEvent, 100) == WAIT_OBJECT_0)
			return 1;
	} while (GetTickCount() - start < (DWORD)cfgCmdTimeout);
	EnterCriticalSection(&elmLock);
	txWaiting--;
	LeaveCriticalSection(&elmLock);
	logMsg("no prompt from the ELM327 within %d ms", cfgCmdTimeout);
	return 0;
}

static void releasePrompt(void)
{
	EnterCriticalSection(&elmLock);
	txWaiting--;
	if (!busy && !txWaiting && monitor)
		startMonitor();
	LeaveCriticalSection(&elmLock);
}

/* At the prompt: sends cmd and waits for the next prompt (with expect: for a
 * prompt after a reply that contains expect). The reply lines, joined by
 * spaces, go to out. */
static int atCommand(const char *cmd, const char *expect, int timeout, char *out, size_t cap)
{
	char buf[64], r[sizeof replyBuf];
	snprintf(buf, sizeof buf, "%s\r", cmd);
	EnterCriticalSection(&elmLock);
	busy = 1;
	collecting = 1;
	replyBuf[0] = 0;
	ResetEvent(promptEvent);
	LeaveCriticalSection(&elmLock);
	int ok = writeRaw(buf);
	DWORD start = GetTickCount();
	while (ok) {
		DWORD el = GetTickCount() - start;
		if (el >= (DWORD)timeout || WaitForSingleObject(promptEvent, timeout - el) != WAIT_OBJECT_0) {
			ok = 0;
			break;
		}
		if (!expect)
			break;
		EnterCriticalSection(&elmLock);
		int hit = strstr(replyBuf, expect) != NULL;
		LeaveCriticalSection(&elmLock);
		if (hit)
			break;
	}
	EnterCriticalSection(&elmLock);
	collecting = 0;
	strcpy(r, replyBuf);
	LeaveCriticalSection(&elmLock);
	logMsg("%s -> %s%s", cmd, r, ok ? "" : " (no prompt)");
	if (out)
		snprintf(out, cap, "%s", r);
	return ok;
}

/* An AT command that answers OK. */
static int okCommand(const char *cmd)
{
	char r[64];
	return atCommand(cmd, NULL, cfgCmdTimeout, r, sizeof r) && strstr(r, "OK");
}

/* At the prompt. */
static long setProtocol(unsigned long baud, int ext)
{
	int div;
	switch (baud) {
	case 500000: div = 1; break;
	case 250000: div = 2; break;
	case 125000: div = 4; break;
	case 100000: div = 5; break;
	default: return fail(ERR_INVALID_BAUDRATE, "baud rate %lu not supported (500k, 250k, 125k, 100k)", baud);
	}
	char c[32];
	/* User protocol B: b7 = 11-bit transmit id, b5 = receive both id lengths,
	 * variable DLC, ISO 15765 format (raw with ATCAF0); 500 kbit/s / div. */
	snprintf(c, sizeof c, "ATPB%02X%02X", ext ? 0x20 : 0xA0, div);
	int ok = okCommand(c) && okCommand("ATSPB");
	if (!ok && (baud == 500000 || baud == 250000)) {
		/* Firmware without ATPB: the preset ISO 15765 protocols 6 to 9. */
		snprintf(c, sizeof c, "ATSP%d", baud == 500000 ? (ext ? 7 : 6) : (ext ? 9 : 8));
		ok = okCommand(c);
	}
	if (!ok)
		return fail(ERR_FAILED, "the ELM327 does not accept CAN at %lu bit/s", baud);
	/* Receive every id: the J2534 filters are applied by the core. */
	if (!okCommand(ext ? "ATCF00000000" : "ATCF000") || !okCommand(ext ? "ATCM00000000" : "ATCM000"))
		logMsg("receive filter not accepted: the dongle may hide some ids");
	curExt = ext;
	curHeader = ~0UL;
	return STATUS_NOERROR;
}

/* At the prompt. */
static int setHeader(unsigned long id, int ext)
{
	char c[32];
	int ok;
	if (ext) {
		snprintf(c, sizeof c, "ATCP%02lX", (id >> 24) & 0x1F);
		ok = okCommand(c);
		snprintf(c, sizeof c, "ATSH%06lX", id & 0xFFFFFF);
	} else {
		ok = 1;
		snprintf(c, sizeof c, "ATSH%03lX", id & 0x7FF);
	}
	ok = ok && okCommand(c);
	curHeader = ok ? id : ~0UL;
	return ok;
}

/* ---------------- transport API ---------------- */

int tpSend(unsigned long id, int ext, const unsigned char *data, int len, sentHook sent, void *sentArg)
{
	char cmd[24];
	if (len < 1) {
		logMsg("TX %03lX: an ELM327 cannot send a frame without data bytes", id);
		return 0;
	}
	for (int i = 0; i < len; i++)
		sprintf(cmd + 2 * i, "%02X", data[i]);
	strcpy(cmd + 2 * len, "\r");
	EnterCriticalSection(&txLock);
	int ok = acquirePrompt();
	if (ok) {
		if (ext != curExt)
			ok = setProtocol(hwBaud, ext) == STATUS_NOERROR;
		if (ok && id != curHeader)
			ok = setHeader(id, ext);
		if (ok) {
			/* The ELM sends the frame, then prints what follows for
			 * ResponseTimeout; ATMA starts again after that. */
			EnterCriticalSection(&elmLock);
			busy = 1;
			LeaveCriticalSection(&elmLock);
			ok = writeRaw(cmd);
			if (!ok) {
				EnterCriticalSection(&elmLock);
				busy = 0;
				LeaveCriticalSection(&elmLock);
			} else if (sent) {
				sent(sentArg);
			}
		}
		releasePrompt();
	}
	LeaveCriticalSection(&txLock);
	if (cfgLog > 1 || !ok) {
		char h[40];
		hexs(h, sizeof h, data, len);
		logMsg("TX %03lX [%d] %s%s", id, len, h, ok ? "" : " (not sent)");
	}
	return ok;
}

long tpSetBaud(unsigned long baud)
{
	if (hwBaud == baud)
		return STATUS_NOERROR;
	EnterCriticalSection(&txLock);
	if (!acquirePrompt()) {
		LeaveCriticalSection(&txLock);
		return fail(ERR_DEVICE_NOT_CONNECTED, "the ELM327 on %s does not answer", cfgPort);
	}
	EnterCriticalSection(&elmLock);
	monitor = 0;
	LeaveCriticalSection(&elmLock);
	long e = setProtocol(baud, 0);
	if (e == STATUS_NOERROR) {
		hwBaud = baud;
		logMsg("CAN running at %lu bit/s", baud);
	} else if (hwBaud && setProtocol(hwBaud, 0) != STATUS_NOERROR) {
		/* The ELM may be half switched: CAN stays off until a rate is accepted. */
		hwBaud = 0;
	}
	/* A rejected rate keeps the channel running at its old one. */
	EnterCriticalSection(&elmLock);
	monitor = hwBaud != 0;
	LeaveCriticalSection(&elmLock);
	releasePrompt();
	LeaveCriticalSection(&txLock);
	return e;
}

/* Measuring stops the monitor for a moment, so a reading is reused for 5 s. */
long tpVoltage(unsigned long *mV)
{
	if (vbattTick && GetTickCount() - vbattTick < 5000) {
		*mV = vbattMv;
		return STATUS_NOERROR;
	}
	char r[64] = "";
	EnterCriticalSection(&txLock);
	int ok = acquirePrompt();
	if (ok) {
		ok = atCommand("ATRV", NULL, cfgCmdTimeout, r, sizeof r);
		releasePrompt();
	}
	LeaveCriticalSection(&txLock);
	double v = 0;
	if (!ok || sscanf(r, "%lf", &v) != 1 || v <= 0)
		return fail(ERR_FAILED, "the ELM327 did not report the voltage (%s)", r);
	vbattMv = (unsigned long)(v * 1000 + 0.5);
	vbattTick = GetTickCount();
	*mV = vbattMv;
	return STATUS_NOERROR;
}

void tpFirmware(char *out, size_t cap)
{
	snprintf(out, cap, "%s", fwText[0] ? fwText : "?");
}

long tpOpen(void)
{
	char path[48];
	if (!cfgPort[0])
		return fail(ERR_DEVICE_NOT_CONNECTED, "no Port in elmcan.ini: use \"Find ELM327 dongle\" in VAS6154Mask64");
	/* A full path (\\.\pipe\... of an ELM327 simulator) is used as it is. */
	snprintf(path, sizeof path, cfgPort[0] == '\\' ? "%s" : "\\\\.\\%s", cfgPort);
	/* For a Bluetooth port this connects to the dongle and can take seconds. */
	port = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
	if (port == INVALID_HANDLE_VALUE) {
		DWORD e = GetLastError();
		port = NULL;
		if (e == ERROR_ACCESS_DENIED)
			return fail(ERR_DEVICE_IN_USE, "%s is in use by another program", cfgPort);
		return fail(ERR_DEVICE_NOT_CONNECTED, "cannot open %s (error %lu): paired and in range?", cfgPort, e);
	}
	DCB d = {0};
	d.DCBlength = sizeof d;
	GetCommState(port, &d);
	d.BaudRate = cfgBaud;
	d.ByteSize = 8;
	d.Parity = NOPARITY;
	d.StopBits = ONESTOPBIT;
	d.fBinary = 1;
	d.fDtrControl = DTR_CONTROL_ENABLE;
	d.fRtsControl = RTS_CONTROL_ENABLE;
	d.fOutxCtsFlow = d.fOutxDsrFlow = d.fOutX = d.fInX = d.fDsrSensitivity = 0;
	if (!SetCommState(port, &d))
		logMsg("SetCommState(%d baud) failed (error %lu)", cfgBaud, GetLastError());
	/* A read returns as soon as a byte arrives, or after 50 ms. */
	COMMTIMEOUTS t = {MAXDWORD, MAXDWORD, 50, 0, 2000};
	SetCommTimeouts(port, &t);
	PurgeComm(port, PURGE_RXCLEAR | PURGE_TXCLEAR);

	stopEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
	promptEvent = CreateEventA(NULL, FALSE, FALSE, NULL);
	writeEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
	busy = 1;
	txWaiting = monitor = monitoring = collecting = alive = 0;
	lineLen = 0;
	hwBaud = 0;
	curHeader = ~0UL;
	curExt = 0;
	fwText[0] = 0;
	vbattTick = 0;
	rxThread = CreateThread(NULL, 0, rxLoop, NULL, 0, NULL);
	SetThreadPriority(rxThread, THREAD_PRIORITY_TIME_CRITICAL);

	int reset = cfgCmdTimeout > 3000 ? cfgCmdTimeout : 3000;
	char r[sizeof replyBuf];
	long e = STATUS_NOERROR;
	EnterCriticalSection(&txLock);
	EnterCriticalSection(&elmLock);
	txWaiting = 1;
	LeaveCriticalSection(&elmLock);
	/* A prompt whatever state the ELM is in: the 'A' stops a running ATMA, at
	 * the prompt ATI just answers. Then a reset to the defaults. */
	if (!atCommand("ATI", NULL, reset, NULL, 0) || !atCommand("ATZ", "ELM", reset, r, sizeof r)) {
		e = fail(ERR_DEVICE_NOT_CONNECTED, "no ELM327 answer on %s: is the dongle plugged into the car and paired?", cfgPort);
		goto out;
	}
	/* Needed for raw CAN frames. */
	static const char *const need[] = {"ATE0", "ATS1", "ATH1", "ATCAF0"};
	for (int i = 0; i < 4; i++) {
		if (!okCommand(need[i])) {
			e = fail(ERR_FAILED, "the ELM327 rejects %s (clone firmware?)", need[i]);
			goto out;
		}
	}
	static const char *const want[] = {"ATL0", "ATD0", "ATCFC0", "ATAT0", "ATCSM0"};
	for (int i = 0; i < 5; i++)
		if (!okCommand(want[i]))
			logMsg("warning: %s not accepted%s", want[i],
				!strcmp(want[i], "ATCSM0") ? "; the dongle may not acknowledge frames while monitoring" : "");
	char c[16];
	int st = cfgResponseTimeout / 4;
	snprintf(c, sizeof c, "ATST%02X", st < 1 ? 1 : st > 255 ? 255 : st);
	if (!okCommand(c))
		logMsg("warning: %s not accepted", c);
	atCommand("ATI", NULL, cfgCmdTimeout, fwText, sizeof fwText);
	atCommand("AT@1", NULL, cfgCmdTimeout, NULL, 0);
	double v = 0;
	if (atCommand("ATRV", NULL, cfgCmdTimeout, r, sizeof r) && sscanf(r, "%lf", &v) == 1 && v > 0) {
		vbattMv = (unsigned long)(v * 1000 + 0.5);
		vbattTick = GetTickCount();
	}
	logMsg("%s on %s, %.1f V", fwText, cfgPort, v);
out:
	EnterCriticalSection(&elmLock);
	txWaiting = 0;
	LeaveCriticalSection(&elmLock);
	LeaveCriticalSection(&txLock);
	return e;
}

void tpClose(void)
{
	if (rxThread) {
		EnterCriticalSection(&txLock);
		EnterCriticalSection(&elmLock);
		monitor = 0;
		LeaveCriticalSection(&elmLock);
		/* Leave the ELM idle at its prompt, CAN closed. */
		if (alive && acquirePrompt()) {
			atCommand("ATPC", NULL, cfgCmdTimeout, NULL, 0);
			releasePrompt();
		}
		LeaveCriticalSection(&txLock);
		SetEvent(stopEvent);
		WaitForSingleObject(rxThread, 2000);
		CloseHandle(rxThread);
		rxThread = NULL;
	}
	if (port) {
		CloseHandle(port);
		port = NULL;
	}
	HANDLE *ev[] = {&stopEvent, &promptEvent, &writeEvent};
	for (int i = 0; i < 3; i++) {
		if (*ev[i])
			CloseHandle(*ev[i]);
		*ev[i] = NULL;
	}
	hwBaud = 0;
}
