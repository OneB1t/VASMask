/*
 * SLCAN transport of the VASMask J2534 driver (VASMask_SLCAN.dll), for a CAN
 * adapter that speaks the Lawicel ASCII protocol ("SLCAN") on a COM port:
 * CANable / CANable 2 (slcan firmware), USBtin, Lawicel CANUSB (VCP), Korlan,
 * ESP32/STM32/Arduino SLCAN bridges...
 *
 * Unlike an ELM327, an SLCAN adapter is a real CAN adapter: once the channel
 * is open (O) it prints every frame on the bus and sends whatever it is given.
 *
 *  - setup: C (close), Sn (bit rate), Z0 (no timestamps), O (open);
 *  - receive: "tIIILDD..\r" (11-bit), "TIIIIIIIILDD..\r" (29-bit);
 *  - send: the same line; Lawicel-style firmware answers "z\r" / "Z\r" (or a
 *    bare CR), BEL (0x07) when it cannot take the frame. CANable-style
 *    firmware answers nothing: the driver notices on the first frame and stops
 *    waiting for confirmations.
 *
 * Configuration: slcan.ini next to the DLL, section [slcan].
 */
#include "../j2534/j2534_core.h"

const char tpName[] = "SLCAN";
const char tpSection[] = "slcan";

static char cfgPort[32];
static int cfgBaud, cfgCmdTimeout, cfgAckTimeout, cfgVoltage;

static HANDLE port, rxThread, stopEvent, replyEvent, writeEvent;
static CRITICAL_SECTION txLock;    /* one command or frame at a time */
static CRITICAL_SECTION writeLock; /* the overlapped write */
static CRITICAL_SECTION replyLock; /* the reply queue */

/* Replies of the adapter, in the order they arrive. */
enum { R_OK, R_ERR, R_ACK, R_TEXT };
typedef struct {
	int kind;
	char text[64];
} reply;
#define NREPLY 16
static reply replies[NREPLY];
static int replyHead, replyCount;

static char line[64];
static int lineLen;
static int alive;   /* the adapter answered since tpOpen */
static int ackMode; /* -1 = not known yet, 1 = confirms frames, 0 = never does */
static unsigned long hwBaud;
static char fwText[96];

void tpInit(const char *ini)
{
	const char *s = tpSection;
	GetPrivateProfileStringA(s, "Port", "", cfgPort, sizeof cfgPort, ini);
	cfgBaud = GetPrivateProfileIntA(s, "Baud", 115200, ini);
	cfgCmdTimeout = GetPrivateProfileIntA(s, "CommandTimeout", 500, ini);
	cfgAckTimeout = GetPrivateProfileIntA(s, "AckTimeout", 100, ini);
	cfgVoltage = GetPrivateProfileIntA(s, "BatteryVoltage", 12000, ini);
	InitializeCriticalSection(&txLock);
	InitializeCriticalSection(&writeLock);
	InitializeCriticalSection(&replyLock);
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
		logMsg("write to %s failed (error %lu): adapter unplugged?", cfgPort, GetLastError());
		return 0;
	}
	return 1;
}

/* ---------------- replies ---------------- */

static void pushReply(int kind, const char *text)
{
	EnterCriticalSection(&replyLock);
	if (replyCount == NREPLY) { /* nobody waits for the oldest */
		replyHead = (replyHead + 1) % NREPLY;
		replyCount--;
	}
	reply *r = &replies[(replyHead + replyCount) % NREPLY];
	r->kind = kind;
	snprintf(r->text, sizeof r->text, "%s", text);
	replyCount++;
	alive = 1;
	SetEvent(replyEvent);
	LeaveCriticalSection(&replyLock);
}

/* Forgets late replies to earlier commands. Caller holds txLock. */
static void purgeReplies(void)
{
	EnterCriticalSection(&replyLock);
	replyHead = replyCount = 0;
	ResetEvent(replyEvent);
	LeaveCriticalSection(&replyLock);
}

/* The next reply within timeout ms: 1 = got one in *r, 0 = none. */
static int nextReply(DWORD start, int timeout, reply *r)
{
	for (;;) {
		EnterCriticalSection(&replyLock);
		if (replyCount) {
			*r = replies[replyHead];
			replyHead = (replyHead + 1) % NREPLY;
			replyCount--;
			LeaveCriticalSection(&replyLock);
			return 1;
		}
		ResetEvent(replyEvent);
		LeaveCriticalSection(&replyLock);
		DWORD el = GetTickCount() - start;
		if (el >= (DWORD)timeout || WaitForSingleObject(replyEvent, timeout - el) != WAIT_OBJECT_0)
			return 0;
	}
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

/* "tIIILDD.." or "TIIIIIIIILDD..", optionally followed by a 4-digit
 * timestamp (an adapter left in Z1 mode). */
static int parseFrame(const char *s, canmsg *m)
{
	int ext = s[0] == 'T', idLen = ext ? 8 : 3;
	unsigned long id = 0;
	const char *p = s + 1;
	for (int i = 0; i < idLen; i++, p++) {
		int d = hexDigit(*p);
		if (d < 0)
			return 0;
		id = id << 4 | d;
	}
	if (id > (ext ? 0x1FFFFFFFUL : 0x7FFUL))
		return 0;
	int len = hexDigit(*p++);
	if (len < 0 || len > 8)
		return 0;
	for (int i = 0; i < len; i++, p += 2) {
		int h = hexDigit(p[0]), l = h < 0 ? -1 : hexDigit(p[1]);
		if (l < 0)
			return 0;
		m->data[i] = (unsigned char)(h << 4 | l);
	}
	size_t rest = strlen(p);
	if (rest != 0 && rest != 4)
		return 0;
	for (size_t i = 0; i < rest; i++)
		if (hexDigit(p[i]) < 0)
			return 0;
	m->id = id;
	m->rxStatus = ext ? CAN_29BIT_ID : 0;
	m->len = (unsigned char)len;
	return 1;
}

static void onLine(const char *s)
{
	canmsg m = {0};
	if ((s[0] == 't' || s[0] == 'T') && parseFrame(s, &m)) {
		canDeliver(&m);
		return;
	}
	if (!s[0]) {
		pushReply(R_OK, "");
	} else if ((s[0] == 'z' || s[0] == 'Z') && !s[1]) {
		pushReply(R_ACK, s);
	} else if (s[0] == 'r' || s[0] == 'R' || s[0] == 'd' || s[0] == 'D' || s[0] == 'b' || s[0] == 'B') {
		/* remote and CAN FD frames: not passed on */
		if (cfgLog > 1)
			logMsg("SLCAN: %s (not passed on)", s);
	} else {
		pushReply(R_TEXT, s);
		if (cfgLog > 1)
			logMsg("SLCAN: %s", s);
	}
}

static void received(char c)
{
	if (c == '\r') {
		line[lineLen] = 0;
		lineLen = 0;
		onLine(line);
	} else if (c == '\a') {
		/* BEL stands for a reply line: the command was refused. */
		lineLen = 0;
		pushReply(R_ERR, "");
	} else if (c && c != '\n' && lineLen < (int)sizeof line - 1) {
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
			logMsg("read from %s failed (error %lu): adapter unplugged?", cfgPort, GetLastError());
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

/* Sends cmd and waits for its reply. Returns 1 = accepted (CR or a text
 * line, copied to out), 0 = refused (BEL), -1 = no answer. Caller holds txLock. */
static int command(const char *cmd, int timeout, char *out, size_t cap)
{
	char buf[32];
	reply r;
	int res = -1;
	snprintf(buf, sizeof buf, "%s\r", cmd);
	if (out && cap)
		out[0] = 0;
	purgeReplies();
	if (!writeRaw(buf))
		return -1;
	DWORD start = GetTickCount();
	while (nextReply(start, timeout, &r)) {
		if (r.kind == R_ACK)
			continue; /* a late frame confirmation */
		res = r.kind != R_ERR;
		if (r.kind == R_TEXT && out)
			snprintf(out, cap, "%s", r.text);
		break;
	}
	logMsg("%s -> %s", cmd, res < 0 ? "(no answer)" : !res ? "refused" : r.kind == R_TEXT ? r.text : "OK");
	return res;
}

static char rateCode(unsigned long baud)
{
	switch (baud) {
	case 10000: return '0';
	case 20000: return '1';
	case 50000: return '2';
	case 100000: return '3';
	case 125000: return '4';
	case 250000: return '5';
	case 500000: return '6';
	case 800000: return '7';
	case 1000000: return '8';
	}
	return 0;
}

/* Closes the channel and opens it at baud. Caller holds txLock. A command
 * without an answer counts as accepted: CANable-style firmware stays silent. */
static int openChannel(unsigned long baud)
{
	char c[4] = {'S', rateCode(baud), 0};
	command("C", cfgCmdTimeout, NULL, 0);
	if (!command(c, cfgCmdTimeout, NULL, 0))
		return 0;
	command("Z0", cfgCmdTimeout, NULL, 0); /* not every firmware knows it: frames parse either way */
	return command("O", cfgCmdTimeout, NULL, 0) != 0;
}

/* ---------------- transport API ---------------- */

int tpSend(unsigned long id, int ext, const unsigned char *data, int len, sentHook sent, void *sentArg)
{
	char cmd[40];
	int n = ext ? snprintf(cmd, sizeof cmd, "T%08lX%d", id & 0x1FFFFFFF, len)
		    : snprintf(cmd, sizeof cmd, "t%03lX%d", id & 0x7FF, len);
	for (int i = 0; i < len; i++)
		n += sprintf(cmd + n, "%02X", data[i]);
	strcpy(cmd + n, "\r");
	int r = 0, echoed = 0;
	EnterCriticalSection(&txLock);
	for (int tries = 0; tries < 3; tries++) {
		if (tries) {
			statRetry();
			Sleep(2);
		}
		purgeReplies();
		if (!writeRaw(cmd))
			break;
		/* Before the confirmation, so a loopback echo is queued ahead of
		 * any ECU reply (and only once, also when the frame is repeated). */
		if (sent && !echoed) {
			sent(sentArg);
			echoed = 1;
		}
		if (ackMode == 0) {
			r = 1;
			break;
		}
		reply rep;
		int got = nextReply(GetTickCount(), cfgAckTimeout, &rep);
		while (got && rep.kind == R_TEXT) /* a status line, not the answer */
			got = nextReply(GetTickCount(), cfgAckTimeout, &rep);
		if (got && rep.kind == R_ERR)
			continue; /* transmit buffer full or bus off: try again */
		if (got) {
			if (ackMode < 0)
				logMsg("the adapter confirms every frame");
			ackMode = 1;
			r = 1;
		} else if (ackMode < 0) {
			ackMode = 0;
			logMsg("no confirmation of a frame within %d ms: the adapter does not send them "
			       "(CANable-style firmware); frames are sent without waiting", cfgAckTimeout);
			r = 1;
		} else {
			r = -1;
		}
		break;
	}
	LeaveCriticalSection(&txLock);
	if (cfgLog > 1 || r <= 0) {
		char h[40];
		hexs(h, sizeof h, data, len);
		logMsg("TX %03lX [%d] %s%s", id, len, h, r > 0 ? "" : r < 0 ? " (not confirmed)" : " (not sent)");
	}
	return r;
}

long tpSetBaud(unsigned long baud)
{
	if (hwBaud == baud)
		return STATUS_NOERROR;
	if (!rateCode(baud))
		return fail(ERR_INVALID_BAUDRATE, "baud rate %lu not supported (1M, 800k, 500k, 250k, 125k, 100k, 50k, 20k, 10k)", baud);
	EnterCriticalSection(&txLock);
	long e = STATUS_NOERROR;
	if (openChannel(baud)) {
		hwBaud = baud;
		logMsg("CAN running at %lu bit/s", baud);
	} else {
		e = fail(ERR_FAILED, "the SLCAN adapter on %s does not accept CAN at %lu bit/s", cfgPort, baud);
		/* A rejected rate keeps the channel running at its old one. */
		if (hwBaud && !openChannel(hwBaud))
			hwBaud = 0;
	}
	LeaveCriticalSection(&txLock);
	return e;
}

/* An SLCAN adapter has no voltage input: BatteryVoltage from slcan.ini. */
long tpVoltage(unsigned long *mV)
{
	*mV = cfgVoltage;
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
		return fail(ERR_DEVICE_NOT_CONNECTED, "no Port in slcan.ini: use \"Find SLCAN adapter\" in VAS6154Mask64");
	/* A full path (\\.\pipe\... of an SLCAN simulator) is used as it is. */
	snprintf(path, sizeof path, cfgPort[0] == '\\' ? "%s" : "\\\\.\\%s", cfgPort);
	port = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
	if (port == INVALID_HANDLE_VALUE) {
		DWORD e = GetLastError();
		port = NULL;
		if (e == ERROR_ACCESS_DENIED)
			return fail(ERR_DEVICE_IN_USE, "%s is in use by another program", cfgPort);
		return fail(ERR_DEVICE_NOT_CONNECTED, "cannot open %s (error %lu): adapter plugged in?", cfgPort, e);
	}
	DCB d = {0};
	d.DCBlength = sizeof d;
	if (GetCommState(port, &d)) {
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
	}

	stopEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
	replyEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
	writeEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
	alive = 0;
	ackMode = -1;
	lineLen = 0;
	replyHead = replyCount = 0;
	hwBaud = 0;
	fwText[0] = 0;
	rxThread = CreateThread(NULL, 0, rxLoop, NULL, 0, NULL);
	SetThreadPriority(rxThread, THREAD_PRIORITY_TIME_CRITICAL);

	long e = STATUS_NOERROR;
	char v[64], n[64];
	EnterCriticalSection(&txLock);
	/* Ends a half-typed command; the answers (CR or BEL) are dropped. */
	writeRaw("\r\r\r");
	Sleep(50);
	command("C", cfgCmdTimeout, NULL, 0);
	int hasV = command("V", cfgCmdTimeout, v, sizeof v) > 0 && v[0];
	if (!alive) {
		e = fail(ERR_DEVICE_NOT_CONNECTED, "no SLCAN answer on %s: is it an SLCAN adapter (CANable, USBtin...) with slcan firmware?", cfgPort);
		goto out;
	}
	/* An ELM327 echoes "V" (after its '>' prompt) and answers '?'. */
	if (strchr(v, '>') || strstr(v, "ELM") || !strcmp(v, "V") || !strcmp(v, "?")) {
		e = fail(ERR_DEVICE_NOT_CONNECTED, "%s answers as an ELM327, not SLCAN: use the ELM327 driver for it", cfgPort);
		goto out;
	}
	int hasN = command("N", cfgCmdTimeout, n, sizeof n) > 0 && n[0];
	snprintf(fwText, sizeof fwText, "%s%s%s", hasV ? v : "SLCAN", hasN ? " " : "", hasN ? n : "");
	logMsg("%s on %s", fwText, cfgPort);
out:
	LeaveCriticalSection(&txLock);
	return e;
}

void tpClose(void)
{
	if (rxThread) {
		EnterCriticalSection(&txLock);
		/* Leave the adapter with its CAN channel closed. */
		if (alive)
			command("C", cfgCmdTimeout, NULL, 0);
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
	HANDLE *ev[] = {&stopEvent, &replyEvent, &writeEvent};
	for (int i = 0; i < 3; i++) {
		if (*ev[i])
			CloseHandle(*ev[i]);
		*ev[i] = NULL;
	}
	hwBaud = 0;
}
