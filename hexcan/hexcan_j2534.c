/*
 * HEX-V2 transport of the VASMask J2534 driver (VASMask_HEXCAN.dll): the
 * cable runs as a plain ("dumb") CAN adapter, so the VW D-PDU API sees it as a
 * J2534 module that the VAS6154 mask shim can present as a VAS6154A.
 *
 * The cable protocol is described in PROTOCOL.md; the J2534 API is in
 * ../j2534/j2534_core.c. Configuration: hexcan.ini next to the DLL, section [hexcan].
 */
#include "../j2534/j2534_core.h"

const char tpName[] = "HEX-V2";
const char tpSection[] = "hexcan";

/* ---------------- FTD2XX (loaded at run time) ---------------- */

typedef void *FT_HANDLE;
typedef ULONG FT_STATUS;
typedef struct {
	ULONG Flags, Type, ID;
	DWORD LocId;
	char SerialNumber[16];
	char Description[64];
	FT_HANDLE ftHandle;
} FT_DEVICE_LIST_INFO_NODE;

#define FT_PURGE_RX 1
#define FT_PURGE_TX 2
#define FT_EVENT_RXCHAR 1

static struct {
	HMODULE dll;
	FT_STATUS (WINAPI *CreateDeviceInfoList)(DWORD *);
	FT_STATUS (WINAPI *GetDeviceInfoList)(FT_DEVICE_LIST_INFO_NODE *, DWORD *);
	FT_STATUS (WINAPI *Open)(int, FT_HANDLE *);
	FT_STATUS (WINAPI *Close)(FT_HANDLE);
	FT_STATUS (WINAPI *Read)(FT_HANDLE, void *, DWORD, DWORD *);
	FT_STATUS (WINAPI *Write)(FT_HANDLE, void *, DWORD, DWORD *);
	FT_STATUS (WINAPI *SetBaudRate)(FT_HANDLE, ULONG);
	FT_STATUS (WINAPI *SetDataCharacteristics)(FT_HANDLE, UCHAR, UCHAR, UCHAR);
	FT_STATUS (WINAPI *SetFlowControl)(FT_HANDLE, USHORT, UCHAR, UCHAR);
	FT_STATUS (WINAPI *ClrDtr)(FT_HANDLE);
	FT_STATUS (WINAPI *ClrRts)(FT_HANDLE);
	FT_STATUS (WINAPI *SetTimeouts)(FT_HANDLE, ULONG, ULONG);
	FT_STATUS (WINAPI *Purge)(FT_HANDLE, ULONG);
	FT_STATUS (WINAPI *SetLatencyTimer)(FT_HANDLE, UCHAR);
	FT_STATUS (WINAPI *GetQueueStatus)(FT_HANDLE, DWORD *);
	FT_STATUS (WINAPI *SetEventNotification)(FT_HANDLE, DWORD, PVOID);
} ft;

/* ---------------- cable protocol constants (PROTOCOL.md) ---------------- */

static const unsigned char sessionBlob[24] = {
	0xE9, 0xB2, 0x7B, 0x7B, 0x43, 0x43, 0x0C, 0xD5, 0x3F, 0x53, 0x85, 0x94,
	0xEE, 0x7B, 0x73, 0xFD, 0x8C, 0x60, 0x1C, 0x79, 0x7F, 0x94, 0x31, 0x3E,
};
static unsigned char sessionKey[16]; /* derived from sessionBlob */

#define FRAME_TX 0x53 /* 'S' */
#define FRAME_RX 0x4D /* 'M' */
#define TYPE_CAN_RX 0xB7
#define CMD_CAN_TX 0xB8
#define CAN_FRAME_LEN 0x14

/* ---------------- state ---------------- */

static CRITICAL_SECTION txLock, replyLock;
static FT_HANDLE dev;
static HANDLE rxThread, rxNotify, replyEvent;
static volatile LONG stopping;
static unsigned short frameCounter; /* under replyLock */
static unsigned char reply[64];
static int replyLen, expectReply;
static unsigned long hwBaud; /* bit rate the MCP2515 is configured for, 0 = not configured */
static int fwMajor, fwMinor;

static int cfgAckTimeout, cfgCmdTimeout, cfgLatency, cfgMinFirmware;
static unsigned long cfgVoltage;
static char cfgDescription[64], cfgSerial[16], cfgFtdiLib[MAX_PATH];

/* ---------------- helpers ---------------- */

static unsigned char xorSum(const unsigned char *p, int n)
{
	unsigned char x = 0;
	for (int i = 0; i < n; i++)
		x ^= p[i];
	return x;
}

static void teaDecrypt(const unsigned char *in, unsigned char *out, const unsigned long *k)
{
	unsigned long v0 = in[0] | in[1] << 8 | in[2] << 16 | (unsigned long)in[3] << 24;
	unsigned long v1 = in[4] | in[5] << 8 | in[6] << 16 | (unsigned long)in[7] << 24;
	const unsigned long delta = 0x9E3779B9UL;
	unsigned long sum = delta << 5;
	for (int i = 0; i < 32; i++) {
		v1 -= ((v0 << 4) + k[2]) ^ (v0 + sum) ^ ((v0 >> 5) + k[3]);
		v0 -= ((v1 << 4) + k[0]) ^ (v1 + sum) ^ ((v1 >> 5) + k[1]);
		sum -= delta;
	}
	for (int i = 0; i < 4; i++) {
		out[i] = (unsigned char)(v0 >> (8 * i));
		out[4 + i] = (unsigned char)(v1 >> (8 * i));
	}
}

/* Session key: TEA-CBC decryption of the B6 blob with the TEA key generated
 * from seed 2 (PROTOCOL.md). */
static void deriveSessionKey(void)
{
	unsigned char kb[16], plain[8];
	unsigned long k[4];
	unsigned char v = (unsigned char)(2 - 0x69);
	for (int i = 0; i < 16; i++) {
		v = (unsigned char)(v * 0xCD);
		kb[i] = v;
	}
	for (int i = 0; i < 4; i++)
		k[i] = kb[4 * i] | kb[4 * i + 1] << 8 | kb[4 * i + 2] << 16 | (unsigned long)kb[4 * i + 3] << 24;
	for (int b = 1; b < 3; b++) {
		teaDecrypt(sessionBlob + 8 * b, plain, k);
		for (int i = 0; i < 8; i++)
			sessionKey[8 * (b - 1) + i] = plain[i] ^ sessionBlob[8 * (b - 1) + i];
	}
}

void tpInit(const char *ini)
{
	const char *s = tpSection;
	cfgAckTimeout = GetPrivateProfileIntA(s, "AckTimeout", 100, ini);
	cfgCmdTimeout = GetPrivateProfileIntA(s, "CommandTimeout", 500, ini);
	cfgLatency = GetPrivateProfileIntA(s, "LatencyTimer", 2, ini);
	cfgMinFirmware = GetPrivateProfileIntA(s, "MinFirmware", 196, ini);
	cfgVoltage = GetPrivateProfileIntA(s, "BatteryVoltage", 12000, ini);
	GetPrivateProfileStringA(s, "Description", "Ross-Tech HEX-USB", cfgDescription, sizeof cfgDescription, ini);
	GetPrivateProfileStringA(s, "Serial", "RT000001", cfgSerial, sizeof cfgSerial, ini);
	GetPrivateProfileStringA(s, "FtdiLibrary", "ftd2xx.dll", cfgFtdiLib, sizeof cfgFtdiLib, ini);
	InitializeCriticalSection(&txLock);
	InitializeCriticalSection(&replyLock);
	deriveSessionKey();
	char k[64];
	hexs(k, sizeof k, sessionKey, 16);
	logMsg("session key %s", k);
}

static int loadFtdi(void)
{
	if (ft.dll)
		return 1;
	ft.dll = LoadLibraryA(cfgFtdiLib);
	if (!ft.dll)
		return 0;
#define F(name) if (!(*(FARPROC *)&ft.name = GetProcAddress(ft.dll, "FT_" #name))) { logMsg("ftd2xx: no FT_" #name); FreeLibrary(ft.dll); ft.dll = NULL; return 0; }
	F(CreateDeviceInfoList) F(GetDeviceInfoList) F(Open) F(Close) F(Read) F(Write) F(SetBaudRate)
	F(SetDataCharacteristics) F(SetFlowControl) F(ClrDtr) F(ClrRts) F(SetTimeouts) F(Purge)
	F(SetLatencyTimer) F(GetQueueStatus) F(SetEventNotification)
#undef F
	return 1;
}

/* ---------------- receive path ---------------- */

static void canReceived(const unsigned char *f)
{
	canmsg m = {0};
	unsigned char p[16];
	for (int i = 0; i < 16; i++)
		p[i] = f[3 + i] ^ sessionKey[i];
	/* p: 0 ctrl, 1 SIDH, 2 SIDL, 3 EID8, 4 EID0, 5 DLC, 6..13 data, 14..15 counter */
	if (p[2] & 0x08) {
		m.id = (unsigned long)p[1] << 21 | (unsigned long)(p[2] & 0xE0) << 13 | (unsigned long)(p[2] & 3) << 16 |
			(unsigned long)p[3] << 8 | p[4];
		m.rxStatus = CAN_29BIT_ID;
	} else {
		m.id = (unsigned long)p[1] << 3 | p[2] >> 5;
	}
	m.len = p[5] & 0x0F;
	if (m.len > 8)
		m.len = 8;
	memcpy(m.data, p + 6, m.len);
	EnterCriticalSection(&replyLock);
	frameCounter = (unsigned short)((p[14] | p[15] << 8) + 1);
	LeaveCriticalSection(&replyLock);
	canDeliver(&m);
}

static void frameReceived(const unsigned char *f, int n)
{
	if (f[2] == TYPE_CAN_RX && n == CAN_FRAME_LEN) {
		if (xorSum(f, n)) {
			logMsg("checksum error in CAN frame");
			return;
		}
		canReceived(f);
		return;
	}
	char h[200];
	hexs(h, sizeof h, f, n);
	EnterCriticalSection(&replyLock);
	if (expectReply) {
		replyLen = n < (int)sizeof reply ? n : (int)sizeof reply;
		memcpy(reply, f, replyLen);
		expectReply = 0;
		SetEvent(replyEvent);
		LeaveCriticalSection(&replyLock);
		if (cfgLog > 1)
			logMsg("  reply %s", h);
		return;
	}
	LeaveCriticalSection(&replyLock);
	logMsg("unsolicited frame %s", h);
}

static DWORD WINAPI rxLoop(LPVOID arg)
{
	static unsigned char buf[4096];
	int have = 0;
	(void)arg;
	while (!stopping) {
		WaitForSingleObject(rxNotify, 20);
		DWORD avail = 0, got = 0;
		if (ft.GetQueueStatus(dev, &avail) != 0) {
			logMsg("FT_GetQueueStatus failed, cable unplugged?");
			Sleep(100);
			continue;
		}
		if (!avail)
			continue;
		if (avail > sizeof buf - have)
			avail = sizeof buf - have;
		if (ft.Read(dev, buf + have, avail, &got) != 0)
			continue;
		have += got;
		int pos = 0;
		while (have - pos >= 2) {
			if (buf[pos] != FRAME_RX) {
				logMsg("purge byte %02X", buf[pos]);
				pos++;
				continue;
			}
			int len = buf[pos + 1];
			if (len < 3 || len > 64) {
				logMsg("bad frame length %d", len);
				pos++;
				continue;
			}
			if (have - pos < len)
				break;
			frameReceived(buf + pos, len);
			pos += len;
		}
		memmove(buf, buf + pos, have - pos);
		have -= pos;
		if (have == sizeof buf)
			have = 0;
	}
	return 0;
}

/* ---------------- transmit path ---------------- */

/* Sends one host frame (checksum appended) and waits for the cable's reply.
 * Returns 1 = replied, -1 = written but no reply in time, 0 = write failed. */
static int transact(const unsigned char *body, int n, int timeoutMs, unsigned char *out, int *outLen,
	sentHook sent, void *sentArg)
{
	unsigned char f[64];
	DWORD w = 0;
	memcpy(f, body, n);
	f[n] = xorSum(f, n);
	EnterCriticalSection(&replyLock);
	expectReply = 1;
	ResetEvent(replyEvent);
	LeaveCriticalSection(&replyLock);
	if (ft.Write(dev, f, n + 1, &w) != 0 || w != (DWORD)n + 1) {
		expectReply = 0;
		logMsg("FT_Write failed");
		return 0;
	}
	if (sent)
		sent(sentArg);
	if (WaitForSingleObject(replyEvent, timeoutMs) != WAIT_OBJECT_0) {
		EnterCriticalSection(&replyLock);
		expectReply = 0;
		LeaveCriticalSection(&replyLock);
		return -1;
	}
	if (out && outLen) {
		EnterCriticalSection(&replyLock);
		memcpy(out, reply, replyLen);
		*outLen = replyLen;
		LeaveCriticalSection(&replyLock);
	}
	return 1;
}

static int command(const char *what, const unsigned char *body, int n)
{
	char h[200];
	hexs(h, sizeof h, body, n);
	EnterCriticalSection(&txLock);
	int ok = transact(body, n, cfgCmdTimeout, NULL, NULL, NULL, NULL) == 1;
	LeaveCriticalSection(&txLock);
	logMsg("%s: %s-> %s", what, h, ok ? "ok" : "no reply");
	return ok;
}

/* sent is called once the frame is on its way, before the cable's
 * acknowledgement, so a loopback echo is queued ahead of any ECU reply. */
int tpSend(unsigned long id, int ext, const unsigned char *data, int len, sentHook sent, void *sentArg)
{
	unsigned char f[CAN_FRAME_LEN];
	memset(f, 0, sizeof f);
	f[0] = FRAME_TX;
	f[1] = CAN_FRAME_LEN;
	f[2] = CMD_CAN_TX;
	f[3] = 0x00; /* TXBnCTRL */
	if (ext) {
		f[4] = (unsigned char)(id >> 21);
		f[5] = (unsigned char)(((id >> 13) & 0xE0) | 0x08 | ((id >> 16) & 3));
		f[6] = (unsigned char)(id >> 8);
		f[7] = (unsigned char)id;
	} else {
		f[4] = (unsigned char)(id >> 3);
		f[5] = (unsigned char)((id & 7) << 5);
	}
	f[8] = (unsigned char)len;
	memcpy(f + 9, data, len);
	EnterCriticalSection(&txLock);
	EnterCriticalSection(&replyLock);
	f[17] = (unsigned char)frameCounter;
	f[18] = (unsigned char)(frameCounter >> 8);
	frameCounter++;
	LeaveCriticalSection(&replyLock);
	for (int i = 0; i < 16; i++)
		f[3 + i] ^= sessionKey[i];
	int ok = transact(f, CAN_FRAME_LEN - 1, cfgAckTimeout, NULL, NULL, sent, sentArg);
	LeaveCriticalSection(&txLock);
	if (cfgLog > 1) {
		char h[40];
		hexs(h, sizeof h, data, len);
		logMsg("TX %03lX [%d] %s%s", id, len, h, ok == 1 ? "" : ok ? " (no ack)" : " (write failed)");
	} else if (ok != 1) {
		logMsg("TX %03lX: %s", id, ok ? "no ack from cable" : "write failed");
	}
	return ok;
}

/* ---------------- cable setup ---------------- */

long tpOpen(void)
{
	DWORD n = 0;
	if (!loadFtdi())
		return fail(ERR_FAILED, "cannot load %s (FTDI D2XX driver)", cfgFtdiLib);
	if (ft.CreateDeviceInfoList(&n) != 0 || n == 0)
		return fail(ERR_DEVICE_NOT_CONNECTED, "no FTDI device found");
	FT_DEVICE_LIST_INFO_NODE *list = calloc(n, sizeof *list);
	if (!list || ft.GetDeviceInfoList(list, &n) != 0) {
		free(list);
		return fail(ERR_FAILED, "FT_GetDeviceInfoList failed");
	}
	int idx = -1;
	for (DWORD i = 0; i < n; i++) {
		logMsg("FTDI device %lu: '%s' serial '%s' flags 0x%lX", (unsigned long)i, list[i].Description,
			list[i].SerialNumber, (unsigned long)list[i].Flags);
		if (idx < 0 && ((cfgDescription[0] && !strcmp(list[i].Description, cfgDescription)) ||
				(cfgSerial[0] && !strcmp(list[i].SerialNumber, cfgSerial))))
			idx = (int)i;
	}
	free(list);
	if (idx < 0)
		return fail(ERR_DEVICE_NOT_CONNECTED, "no cable '%s' / serial '%s'", cfgDescription, cfgSerial);
	if (ft.Open(idx, &dev) != 0)
		return fail(ERR_DEVICE_IN_USE, "FT_Open(%d) failed (VCDS running?)", idx);

	/* 115200 8N1, no flow control, DTR/RTS cleared. */
	ft.SetTimeouts(dev, 500, 5000);
	ft.SetBaudRate(dev, 115200);
	ft.SetFlowControl(dev, 0, 0, 0);
	ft.SetDataCharacteristics(dev, 8, 0, 0);
	ft.Purge(dev, FT_PURGE_RX | FT_PURGE_TX);
	ft.ClrDtr(dev);
	ft.ClrRts(dev);
	ft.SetLatencyTimer(dev, (UCHAR)cfgLatency);

	stopping = 0;
	rxNotify = CreateEventA(NULL, FALSE, FALSE, NULL);
	replyEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
	ft.SetEventNotification(dev, FT_EVENT_RXCHAR, rxNotify);
	rxThread = CreateThread(NULL, 0, rxLoop, NULL, 0, NULL);
	SetThreadPriority(rxThread, THREAD_PRIORITY_TIME_CRITICAL);
	frameCounter = 0;
	hwBaud = 0;

	static const unsigned char ping[] = {FRAME_TX, 0x04, 0xA0};
	static const unsigned char version[] = {FRAME_TX, 0x04, 0x02};
	unsigned char r[64];
	int rl = 0;
	EnterCriticalSection(&txLock);
	int alive = transact(ping, sizeof ping, cfgCmdTimeout, NULL, NULL, NULL, NULL) == 1;
	int gotVer = transact(version, sizeof version, cfgCmdTimeout, r, &rl, NULL, NULL) == 1;
	LeaveCriticalSection(&txLock);
	if (!alive)
		logMsg("no reply to A0; is the cable connected to the car (12 V)?");
	if (!gotVer || rl < 5)
		return fail(ERR_DEVICE_NOT_CONNECTED, "cable does not answer; connect it to the car (12 V)");
	fwMajor = r[3];
	fwMinor = r[4];
	logMsg("cable firmware %d.%02d", fwMajor, fwMinor);
	if (fwMajor * 100 + fwMinor < cfgMinFirmware)
		return fail(ERR_FAILED, "cable firmware %d.%02d too old, need %d.%02d", fwMajor, fwMinor,
			cfgMinFirmware / 100, cfgMinFirmware % 100);
	return STATUS_NOERROR;
}

void tpClose(void)
{
	if (rxThread) {
		stopping = 1;
		SetEvent(rxNotify);
		WaitForSingleObject(rxThread, 2000);
		CloseHandle(rxThread);
		rxThread = NULL;
	}
	if (dev) {
		ft.Close(dev);
		dev = NULL;
	}
	if (rxNotify)
		CloseHandle(rxNotify);
	if (replyEvent)
		CloseHandle(replyEvent);
	rxNotify = replyEvent = NULL;
	hwBaud = 0;
}

/* CAN setup, with every mask and filter 0 so the MCP2515 accepts
 * all standard frames; J2534 filtering is done by the core. */
long tpSetBaud(unsigned long baud)
{
	unsigned char cnf1;
	switch (baud) {
	case 500000: cnf1 = 0; break;
	case 250000: cnf1 = 1; break;
	case 125000: cnf1 = 3; break;
	case 100000: cnf1 = 4; break;
	default: return fail(ERR_INVALID_BAUDRATE, "baud rate %lu not supported (500k, 250k, 125k, 100k)", baud);
	}
	if (hwBaud == baud)
		return STATUS_NOERROR;
	hwBaud = 0; /* B0 resets the CAN setup: a failed setup is redone on the next try */
	unsigned char b0[] = {FRAME_TX, 0x04, 0xB0};
	unsigned char b1[] = {FRAME_TX, 0x04, 0xB1};
	unsigned char b2[] = {FRAME_TX, 0x07, 0xB2, cnf1, 0xB8, 0x05};
	int ok = command("init B0", b0, sizeof b0);
	ok &= command("init B1", b1, sizeof b1);
	ok &= command("bit timing", b2, sizeof b2);
	for (unsigned char i = 0; i < 2; i++) {
		unsigned char m[] = {FRAME_TX, 0x09, 0xB3, i, 0, 0, 0, 0};
		ok &= command("mask", m, sizeof m);
	}
	for (unsigned char i = 0; i < 6; i++) {
		unsigned char m[] = {FRAME_TX, 0x09, 0xB4, i, 0, 0, 0, 0};
		ok &= command("filter", m, sizeof m);
	}
	unsigned char r0[] = {FRAME_TX, 0x06, 0xB5, 0x00, 0x24};
	unsigned char r1[] = {FRAME_TX, 0x06, 0xB5, 0x01, 0x20};
	ok &= command("RXB0CTRL", r0, sizeof r0);
	ok &= command("RXB1CTRL", r1, sizeof r1);
	unsigned char b6[3 + 1 + sizeof sessionBlob];
	b6[0] = FRAME_TX;
	b6[1] = (unsigned char)(sizeof b6 + 1);
	b6[2] = 0xB6;
	b6[3] = 0x02;
	memcpy(b6 + 4, sessionBlob, sizeof sessionBlob);
	ok &= command("session", b6, sizeof b6);
	if (!ok)
		return fail(ERR_FAILED, "cable did not accept the CAN setup");
	hwBaud = baud;
	logMsg("CAN running at %lu bit/s", baud);
	return STATUS_NOERROR;
}

/* The cable cannot measure; it only answers when it has 12 V from the car. */
long tpVoltage(unsigned long *mV)
{
	*mV = cfgVoltage;
	return STATUS_NOERROR;
}

void tpFirmware(char *out, size_t cap)
{
	snprintf(out, cap, "%d.%02d", fwMajor, fwMinor);
}
