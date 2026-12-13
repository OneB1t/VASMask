/*
 * SAE J2534-1 (04.04) PassThru driver for a HEX-USB+CAN cable used as a plain
 * ("dumb") CAN adapter, so the VW D-PDU API sees it as a J2534 module that the
 * VAS6154 mask shim can present as a VAS6154A.
 *
 * The cable protocol is described in PROTOCOL.md. Only raw CAN (CAN and CAN_PS) is offered: the VW D-PDU API runs
 * ISO-TP, TP2.0 and TP1.6 itself on top of raw CAN through J2534.
 *
 * Configuration: hexcan.ini next to the DLL, section [hexcan].
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <stddef.h>

#define API __stdcall
#define DLL_VERSION "1.1.0"

/* ---------------- J2534 declarations ---------------- */

typedef struct {
	unsigned long ProtocolID;
	unsigned long RxStatus;
	unsigned long TxFlags;
	unsigned long Timestamp;
	unsigned long DataSize;
	unsigned long ExtraDataIndex;
	unsigned char Data[4128];
} PASSTHRU_MSG;

typedef struct {
	unsigned long Parameter;
	unsigned long Value;
} SCONFIG;

typedef struct {
	unsigned long NumOfParams;
	SCONFIG *ConfigPtr;
} SCONFIG_LIST;

#define CAN 5
#define CAN_PS 0x8004

#define STATUS_NOERROR 0x00
#define ERR_NOT_SUPPORTED 0x01
#define ERR_INVALID_CHANNEL_ID 0x02
#define ERR_INVALID_PROTOCOL_ID 0x03
#define ERR_NULL_PARAMETER 0x04
#define ERR_INVALID_IOCTL_VALUE 0x05
#define ERR_INVALID_FLAGS 0x06
#define ERR_FAILED 0x07
#define ERR_DEVICE_NOT_CONNECTED 0x08
#define ERR_TIMEOUT 0x09
#define ERR_INVALID_MSG 0x0A
#define ERR_INVALID_TIME_INTERVAL 0x0B
#define ERR_EXCEEDED_LIMIT 0x0C
#define ERR_INVALID_MSG_ID 0x0D
#define ERR_DEVICE_IN_USE 0x0E
#define ERR_INVALID_IOCTL_ID 0x0F
#define ERR_BUFFER_EMPTY 0x10
#define ERR_BUFFER_FULL 0x11
#define ERR_CHANNEL_IN_USE 0x14
#define ERR_MSG_PROTOCOL_ID 0x15
#define ERR_INVALID_FILTER_ID 0x16
#define ERR_INVALID_BAUDRATE 0x19
#define ERR_INVALID_DEVICE_ID 0x1A

#define GET_CONFIG 0x01
#define SET_CONFIG 0x02
#define READ_VBATT 0x03
#define CLEAR_TX_BUFFER 0x07
#define CLEAR_RX_BUFFER 0x08
#define CLEAR_PERIODIC_MSGS 0x09
#define CLEAR_MSG_FILTERS 0x0A
#define READ_PROG_VOLTAGE 0x0E
#define GET_DEVICE_INFO 0x800C
#define READ_PIN_VOLTAGE 0x800E /* J2534-2; the VW layer reads pin 16 with it */

#define DATA_RATE 0x01
#define LOOPBACK 0x03
#define BIT_SAMPLE_POINT 0x17
#define SYNC_JUMP_WIDTH 0x18
#define CAN_MIXED_FORMAT 0x8000
#define J1962_PINS 0x8001

#define PASS_FILTER 1
#define BLOCK_FILTER 2
#define FLOW_CONTROL_FILTER 3

#define TX_MSG_TYPE 0x0001
#define CAN_29BIT_ID 0x0100
#define CAN_ID_BOTH 0x0800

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

#define MAX_CHANNELS 2
#define MAX_FILTERS 10
#define MAX_PERIODIC 10
#define RXQ_SIZE 4096

typedef struct {
	unsigned long id, rxStatus, timestamp;
	unsigned char len, data[8];
} canmsg;

typedef struct {
	int used, type;
	unsigned long size;
	unsigned char mask[12], pattern[12];
} filter;

struct channel;
typedef struct {
	int used;
	struct channel *ch;
	HANDLE timer;
	PASSTHRU_MSG msg;
} periodic;

typedef struct channel {
	int used;
	unsigned long protocol, flags, baud, loopback;
	filter filters[MAX_FILTERS];
	periodic periodics[MAX_PERIODIC];
	canmsg q[RXQ_SIZE];
	int qHead, qTail;
	HANDLE rxEvent;
} channel;

static HMODULE self;
static char iniPath[MAX_PATH], logPath[MAX_PATH];
static FILE *logFile;
static CRITICAL_SECTION logLock, apiLock, stateLock, txLock;
static INIT_ONCE initOnce = INIT_ONCE_STATIC_INIT;
static char lastError[80] = "";

static FT_HANDLE dev;
static int opened;
static HANDLE rxThread, rxNotify, replyEvent;
static volatile LONG stopping;
static unsigned short frameCounter;
static unsigned char reply[64];
static int replyLen, expectReply;
static unsigned long hwBaud; /* bit rate the MCP2515 is configured for, 0 = not configured */
static int fwMajor, fwMinor;
static channel channels[MAX_CHANNELS];
static LARGE_INTEGER qpcFreq, qpcStart;
static HANDLE timerQueue;

static int cfgLog, cfgAckTimeout, cfgCmdTimeout, cfgLatency, cfgMinFirmware;
static unsigned long cfgVoltage;
static char cfgDescription[64], cfgSerial[16], cfgFtdiLib[MAX_PATH];

/* ---------------- helpers ---------------- */

static void logf(const char *fmt, ...)
{
	if (!logFile)
		return;
	SYSTEMTIME t;
	GetLocalTime(&t);
	EnterCriticalSection(&logLock);
	fprintf(logFile, "%02d:%02d:%02d.%03d [%5lu] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, GetCurrentThreadId());
	va_list ap;
	va_start(ap, fmt);
	vfprintf(logFile, fmt, ap);
	va_end(ap);
	fputc('\n', logFile);
	fflush(logFile);
	LeaveCriticalSection(&logLock);
}

static long fail(long code, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(lastError, sizeof lastError, fmt, ap);
	va_end(ap);
	logf("error 0x%02lX: %s", (unsigned long)code, lastError);
	return code;
}

static void hexs(char *out, size_t cap, const unsigned char *p, int n)
{
	size_t o = 0;
	out[0] = 0;
	for (int i = 0; i < n && o + 4 < cap; i++)
		o += sprintf(out + o, "%02X ", p[i]);
}

static unsigned long timestampUs(void)
{
	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	return (unsigned long)((now.QuadPart - qpcStart.QuadPart) * 1000000 / qpcFreq.QuadPart);
}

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

static BOOL CALLBACK init(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
	char dir[MAX_PATH];
	(void)once; (void)param; (void)ctx;
	GetModuleFileNameA(self, dir, MAX_PATH);
	char *slash = strrchr(dir, '\\');
	if (slash)
		*slash = 0;
	snprintf(iniPath, MAX_PATH, "%s\\hexcan.ini", dir);
	const char *s = "hexcan";
	cfgLog = GetPrivateProfileIntA(s, "Log", 1, iniPath);
	cfgAckTimeout = GetPrivateProfileIntA(s, "AckTimeout", 100, iniPath);
	cfgCmdTimeout = GetPrivateProfileIntA(s, "CommandTimeout", 500, iniPath);
	cfgLatency = GetPrivateProfileIntA(s, "LatencyTimer", 2, iniPath);
	cfgMinFirmware = GetPrivateProfileIntA(s, "MinFirmware", 196, iniPath);
	cfgVoltage = GetPrivateProfileIntA(s, "BatteryVoltage", 12000, iniPath);
	GetPrivateProfileStringA(s, "Description", "Ross-Tech HEX-USB", cfgDescription, sizeof cfgDescription, iniPath);
	GetPrivateProfileStringA(s, "Serial", "RT000001", cfgSerial, sizeof cfgSerial, iniPath);
	GetPrivateProfileStringA(s, "FtdiLibrary", "ftd2xx.dll", cfgFtdiLib, sizeof cfgFtdiLib, iniPath);
	GetPrivateProfileStringA(s, "LogFile", "", logPath, sizeof logPath, iniPath);
	if (!logPath[0])
		snprintf(logPath, MAX_PATH, "%s\\hexcan.log", dir);
	InitializeCriticalSection(&logLock);
	InitializeCriticalSection(&apiLock);
	InitializeCriticalSection(&stateLock);
	InitializeCriticalSection(&txLock);
	if (cfgLog)
		logFile = fopen(logPath, "a");
	QueryPerformanceFrequency(&qpcFreq);
	QueryPerformanceCounter(&qpcStart);
	deriveSessionKey();
	char k[64];
	hexs(k, sizeof k, sessionKey, 16);
	logf("==== HEX-CAN J2534 " DLL_VERSION " loaded, pid %lu, session key %s", GetCurrentProcessId(), k);
	return TRUE;
}

#define ENTER() InitOnceExecuteOnce(&initOnce, init, NULL, NULL); EnterCriticalSection(&apiLock)
#define LEAVE(r) do { long r_ = (r); LeaveCriticalSection(&apiLock); return r_; } while (0)

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID r)
{
	(void)r;
	if (reason == DLL_PROCESS_ATTACH) {
		self = h;
		DisableThreadLibraryCalls(h);
	}
	return TRUE;
}

static int loadFtdi(void)
{
	if (ft.dll)
		return 1;
	ft.dll = LoadLibraryA(cfgFtdiLib);
	if (!ft.dll)
		return 0;
#define F(name) if (!(*(FARPROC *)&ft.name = GetProcAddress(ft.dll, "FT_" #name))) { logf("ftd2xx: no FT_" #name); FreeLibrary(ft.dll); ft.dll = NULL; return 0; }
	F(CreateDeviceInfoList) F(GetDeviceInfoList) F(Open) F(Close) F(Read) F(Write) F(SetBaudRate)
	F(SetDataCharacteristics) F(SetFlowControl) F(ClrDtr) F(ClrRts) F(SetTimeouts) F(Purge)
	F(SetLatencyTimer) F(GetQueueStatus) F(SetEventNotification)
#undef F
	return 1;
}

/* ---------------- receive path ---------------- */

static int filterMatch(const filter *f, const unsigned char *d, unsigned long n)
{
	if (n < f->size)
		return 0;
	for (unsigned long i = 0; i < f->size; i++)
		if ((d[i] & f->mask[i]) != (f->pattern[i] & f->mask[i]))
			return 0;
	return 1;
}

/* J2534 rule: a frame is received when a pass filter matches and no block filter does. */
static int passes(const channel *c, const canmsg *m)
{
	unsigned char d[12];
	int pass = 0;
	d[0] = (unsigned char)(m->id >> 24);
	d[1] = (unsigned char)(m->id >> 16);
	d[2] = (unsigned char)(m->id >> 8);
	d[3] = (unsigned char)m->id;
	memcpy(d + 4, m->data, m->len);
	for (int i = 0; i < MAX_FILTERS; i++) {
		const filter *f = &c->filters[i];
		if (!f->used || !filterMatch(f, d, 4 + m->len))
			continue;
		if (f->type == BLOCK_FILTER)
			return 0;
		pass = 1;
	}
	return pass;
}

static void enqueue(channel *c, const canmsg *m)
{
	int next = (c->qTail + 1) % RXQ_SIZE;
	if (next == c->qHead) {
		logf("rx queue full, frame 0x%lX dropped", m->id);
		return;
	}
	c->q[c->qTail] = *m;
	c->qTail = next;
	SetEvent(c->rxEvent);
}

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
	m.timestamp = timestampUs();

	EnterCriticalSection(&stateLock);
	frameCounter = (unsigned short)((p[14] | p[15] << 8) + 1);
	for (int i = 0; i < MAX_CHANNELS; i++) {
		channel *c = &channels[i];
		if (!c->used)
			continue;
		int ext = (m.rxStatus & CAN_29BIT_ID) != 0;
		if (!(c->flags & CAN_ID_BOTH) && ext != ((c->flags & CAN_29BIT_ID) != 0))
			continue;
		if (passes(c, &m))
			enqueue(c, &m);
	}
	LeaveCriticalSection(&stateLock);
	if (logFile && cfgLog > 1) {
		char h[40];
		hexs(h, sizeof h, m.data, m.len);
		logf("RX %03lX [%u] %s", m.id, m.len, h);
	}
}

static void frameReceived(const unsigned char *f, int n)
{
	if (f[2] == TYPE_CAN_RX && n == CAN_FRAME_LEN) {
		if (xorSum(f, n)) {
			logf("checksum error in CAN frame");
			return;
		}
		canReceived(f);
		return;
	}
	char h[200];
	hexs(h, sizeof h, f, n);
	EnterCriticalSection(&stateLock);
	if (expectReply) {
		replyLen = n < (int)sizeof reply ? n : (int)sizeof reply;
		memcpy(reply, f, replyLen);
		expectReply = 0;
		SetEvent(replyEvent);
		LeaveCriticalSection(&stateLock);
		if (cfgLog > 1)
			logf("  reply %s", h);
		return;
	}
	LeaveCriticalSection(&stateLock);
	logf("unsolicited frame %s", h);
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
			logf("FT_GetQueueStatus failed, cable unplugged?");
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
				logf("purge byte %02X", buf[pos]);
				pos++;
				continue;
			}
			int len = buf[pos + 1];
			if (len < 3 || len > 64) {
				logf("bad frame length %d", len);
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
typedef void (*sentHook)(void *);

static int transact(const unsigned char *body, int n, int timeoutMs, unsigned char *out, int *outLen,
	sentHook sent, void *sentArg)
{
	unsigned char f[64];
	DWORD w = 0;
	memcpy(f, body, n);
	f[n] = xorSum(f, n);
	EnterCriticalSection(&stateLock);
	expectReply = 1;
	ResetEvent(replyEvent);
	LeaveCriticalSection(&stateLock);
	if (ft.Write(dev, f, n + 1, &w) != 0 || w != (DWORD)n + 1) {
		expectReply = 0;
		logf("FT_Write failed");
		return 0;
	}
	if (sent)
		sent(sentArg);
	if (WaitForSingleObject(replyEvent, timeoutMs) != WAIT_OBJECT_0) {
		EnterCriticalSection(&stateLock);
		expectReply = 0;
		LeaveCriticalSection(&stateLock);
		return -1;
	}
	if (out && outLen) {
		EnterCriticalSection(&stateLock);
		memcpy(out, reply, replyLen);
		*outLen = replyLen;
		LeaveCriticalSection(&stateLock);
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
	logf("%s: %s-> %s", what, h, ok ? "ok" : "no reply");
	return ok;
}

/* sent is called once the frame is on its way, before the cable's
 * acknowledgement, so a loopback echo is queued ahead of any ECU reply. */
static int sendCan(unsigned long id, int ext, const unsigned char *data, int len, sentHook sent, void *sentArg)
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
	EnterCriticalSection(&stateLock);
	f[17] = (unsigned char)frameCounter;
	f[18] = (unsigned char)(frameCounter >> 8);
	frameCounter++;
	LeaveCriticalSection(&stateLock);
	for (int i = 0; i < 16; i++)
		f[3 + i] ^= sessionKey[i];
	int ok = transact(f, CAN_FRAME_LEN - 1, cfgAckTimeout, NULL, NULL, sent, sentArg);
	LeaveCriticalSection(&txLock);
	if (cfgLog > 1) {
		char h[40];
		hexs(h, sizeof h, data, len);
		logf("TX %03lX [%d] %s%s", id, len, h, ok == 1 ? "" : ok ? " (no ack)" : " (write failed)");
	} else if (ok != 1) {
		logf("TX %03lX: %s", id, ok ? "no ack from cable" : "write failed");
	}
	return ok;
}

/* ---------------- cable setup ---------------- */

static long openCable(void)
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
		logf("FTDI device %lu: '%s' serial '%s' flags 0x%lX", (unsigned long)i, list[i].Description,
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
		logf("no reply to A0; is the cable connected to the car (12 V)?");
	if (!gotVer || rl < 5) {
		long e = fail(ERR_DEVICE_NOT_CONNECTED, "cable does not answer; connect it to the car (12 V)");
		return e;
	}
	fwMajor = r[3];
	fwMinor = r[4];
	logf("cable firmware %d.%02d", fwMajor, fwMinor);
	if (fwMajor * 100 + fwMinor < cfgMinFirmware)
		return fail(ERR_FAILED, "cable firmware %d.%02d too old, need %d.%02d", fwMajor, fwMinor,
			cfgMinFirmware / 100, cfgMinFirmware % 100);
	return STATUS_NOERROR;
}

static void closeCable(void)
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
 * all standard frames; J2534 filtering is done here. */
static long configureCan(unsigned long baud)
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
	logf("CAN running at %lu bit/s", baud);
	return STATUS_NOERROR;
}

static channel *getChannel(unsigned long id)
{
	if (id < 1 || id > MAX_CHANNELS || !channels[id - 1].used)
		return NULL;
	return &channels[id - 1];
}

static void clearPeriodics(channel *c)
{
	for (int i = 0; i < MAX_PERIODIC; i++) {
		periodic *p = &c->periodics[i];
		if (p->used) {
			DeleteTimerQueueTimer(timerQueue, p->timer, INVALID_HANDLE_VALUE);
			p->used = 0;
		}
	}
}

typedef struct {
	channel *c;
	canmsg m;
} echo;

/* The VW layer waits for this echo ("TxDone") of each frame it sends. */
static void queueEcho(void *arg)
{
	echo *e = arg;
	e->m.timestamp = timestampUs();
	EnterCriticalSection(&stateLock);
	if (e->c->used)
		enqueue(e->c, &e->m);
	LeaveCriticalSection(&stateLock);
}

static long writeOne(channel *c, const PASSTHRU_MSG *m)
{
	if (m->ProtocolID != c->protocol)
		return fail(ERR_MSG_PROTOCOL_ID, "message protocol %lu on channel protocol %lu", m->ProtocolID, c->protocol);
	if (m->DataSize < 4 || m->DataSize > 12)
		return fail(ERR_INVALID_MSG, "CAN message of %lu bytes", m->DataSize);
	unsigned long id = (unsigned long)m->Data[0] << 24 | (unsigned long)m->Data[1] << 16 |
		(unsigned long)m->Data[2] << 8 | m->Data[3];
	int ext = (m->TxFlags & CAN_29BIT_ID) != 0;
	echo e = {c, {0}};
	e.m.id = id;
	e.m.rxStatus = TX_MSG_TYPE | (ext ? CAN_29BIT_ID : 0);
	e.m.len = (unsigned char)(m->DataSize - 4);
	memcpy(e.m.data, m->Data + 4, e.m.len);
	/* A missing acknowledgement from the cable is only logged; a failed USB
	 * write is an error. */
	if (!sendCan(id, ext, m->Data + 4, e.m.len, c->loopback ? queueEcho : NULL, &e))
		return fail(ERR_DEVICE_NOT_CONNECTED, "USB write of frame 0x%lX failed", id);
	return STATUS_NOERROR;
}

static VOID CALLBACK periodicTick(PVOID arg, BOOLEAN fired)
{
	periodic *p = arg;
	(void)fired;
	if (p->used && opened)
		writeOne(p->ch, &p->msg);
}

/* ---------------- J2534 API ---------------- */

long API PassThruOpen(void *pName, unsigned long *pDeviceID)
{
	ENTER();
	logf("PassThruOpen(%s)", pName ? (char *)pName : "NULL");
	if (!pDeviceID)
		LEAVE(fail(ERR_NULL_PARAMETER, "pDeviceID is NULL"));
	if (opened)
		LEAVE(fail(ERR_DEVICE_IN_USE, "device already open"));
	long e = openCable();
	if (e != STATUS_NOERROR) {
		closeCable();
		LEAVE(e);
	}
	if (!timerQueue)
		timerQueue = CreateTimerQueue();
	memset(channels, 0, sizeof channels);
	opened = 1;
	*pDeviceID = 1;
	LEAVE(STATUS_NOERROR);
}

long API PassThruClose(unsigned long DeviceID)
{
	ENTER();
	logf("PassThruClose(%lu)", DeviceID);
	if (!opened || DeviceID != 1)
		LEAVE(fail(ERR_INVALID_DEVICE_ID, "invalid device id %lu", DeviceID));
	for (int i = 0; i < MAX_CHANNELS; i++) {
		if (channels[i].used) {
			clearPeriodics(&channels[i]);
			CloseHandle(channels[i].rxEvent);
			channels[i].used = 0;
		}
	}
	opened = 0;
	closeCable();
	LEAVE(STATUS_NOERROR);
}

long API PassThruConnect(unsigned long DeviceID, unsigned long ProtocolID, unsigned long Flags, unsigned long Baudrate, unsigned long *pChannelID)
{
	ENTER();
	logf("PassThruConnect(dev=%lu, protocol=0x%lX, flags=0x%lX, baud=%lu)", DeviceID, ProtocolID, Flags, Baudrate);
	if (!opened || DeviceID != 1)
		LEAVE(fail(ERR_INVALID_DEVICE_ID, "invalid device id %lu", DeviceID));
	if (!pChannelID)
		LEAVE(fail(ERR_NULL_PARAMETER, "pChannelID is NULL"));
	if (ProtocolID != CAN && ProtocolID != CAN_PS)
		LEAVE(fail(ERR_INVALID_PROTOCOL_ID, "protocol 0x%lX not supported (CAN only)", ProtocolID));
	if (Flags & ~(CAN_29BIT_ID | CAN_ID_BOTH))
		LEAVE(fail(ERR_INVALID_FLAGS, "flags 0x%lX", Flags));
	int slot = -1;
	for (int i = 0; i < MAX_CHANNELS; i++) {
		if (channels[i].used && channels[i].protocol == ProtocolID)
			LEAVE(fail(ERR_CHANNEL_IN_USE, "protocol 0x%lX already connected", ProtocolID));
		if (channels[i].used && channels[i].baud != Baudrate)
			LEAVE(fail(ERR_INVALID_BAUDRATE, "other channel runs at %lu", channels[i].baud));
		if (!channels[i].used && slot < 0)
			slot = i;
	}
	if (slot < 0)
		LEAVE(fail(ERR_EXCEEDED_LIMIT, "no free channel"));
	long e = configureCan(Baudrate);
	if (e != STATUS_NOERROR)
		LEAVE(e);
	channel *c = &channels[slot];
	EnterCriticalSection(&stateLock);
	memset(c, 0, sizeof *c);
	c->protocol = ProtocolID;
	c->flags = Flags;
	c->baud = Baudrate;
	c->rxEvent = CreateEventA(NULL, FALSE, FALSE, NULL);
	c->used = 1;
	LeaveCriticalSection(&stateLock);
	*pChannelID = slot + 1;
	LEAVE(STATUS_NOERROR);
}

long API PassThruDisconnect(unsigned long ChannelID)
{
	ENTER();
	logf("PassThruDisconnect(%lu)", ChannelID);
	channel *c = getChannel(ChannelID);
	if (!c)
		LEAVE(fail(ERR_INVALID_CHANNEL_ID, "invalid channel %lu", ChannelID));
	clearPeriodics(c);
	EnterCriticalSection(&stateLock);
	c->used = 0;
	CloseHandle(c->rxEvent);
	c->rxEvent = NULL;
	LeaveCriticalSection(&stateLock);
	LEAVE(STATUS_NOERROR);
}

long API PassThruReadMsgs(unsigned long ChannelID, PASSTHRU_MSG *pMsg, unsigned long *pNumMsgs, unsigned long Timeout)
{
	InitOnceExecuteOnce(&initOnce, init, NULL, NULL);
	if (!pMsg || !pNumMsgs)
		return fail(ERR_NULL_PARAMETER, "NULL parameter");
	EnterCriticalSection(&stateLock);
	channel *c = getChannel(ChannelID);
	if (!c) {
		LeaveCriticalSection(&stateLock);
		*pNumMsgs = 0;
		return fail(ERR_INVALID_CHANNEL_ID, "invalid channel %lu", ChannelID);
	}
	HANDLE ev = c->rxEvent;
	unsigned long want = *pNumMsgs, got = 0;
	DWORD start = GetTickCount();
	for (;;) {
		while (got < want && c->qHead != c->qTail) {
			canmsg *m = &c->q[c->qHead];
			PASSTHRU_MSG *o = &pMsg[got++];
			memset(o, 0, offsetof(PASSTHRU_MSG, Data));
			o->ProtocolID = c->protocol;
			o->RxStatus = m->rxStatus;
			o->Timestamp = m->timestamp;
			o->DataSize = 4 + m->len;
			o->ExtraDataIndex = o->DataSize;
			o->Data[0] = (unsigned char)(m->id >> 24);
			o->Data[1] = (unsigned char)(m->id >> 16);
			o->Data[2] = (unsigned char)(m->id >> 8);
			o->Data[3] = (unsigned char)m->id;
			memcpy(o->Data + 4, m->data, m->len);
			c->qHead = (c->qHead + 1) % RXQ_SIZE;
		}
		DWORD waited = GetTickCount() - start;
		if (got >= want || !Timeout || waited >= Timeout)
			break;
		LeaveCriticalSection(&stateLock);
		WaitForSingleObject(ev, Timeout - waited);
		EnterCriticalSection(&stateLock);
		if (!c->used)
			break;
	}
	LeaveCriticalSection(&stateLock);
	*pNumMsgs = got;
	if (!got)
		return ERR_BUFFER_EMPTY;
	return got < want && Timeout ? ERR_TIMEOUT : STATUS_NOERROR;
}

long API PassThruWriteMsgs(unsigned long ChannelID, PASSTHRU_MSG *pMsg, unsigned long *pNumMsgs, unsigned long Timeout)
{
	InitOnceExecuteOnce(&initOnce, init, NULL, NULL);
	(void)Timeout;
	if (!pMsg || !pNumMsgs)
		return fail(ERR_NULL_PARAMETER, "NULL parameter");
	channel *c = getChannel(ChannelID);
	if (!c) {
		*pNumMsgs = 0;
		return fail(ERR_INVALID_CHANNEL_ID, "invalid channel %lu", ChannelID);
	}
	unsigned long n = *pNumMsgs;
	for (unsigned long i = 0; i < n; i++) {
		long e = writeOne(c, &pMsg[i]);
		if (e != STATUS_NOERROR) {
			*pNumMsgs = i;
			return e;
		}
	}
	return STATUS_NOERROR;
}

long API PassThruStartPeriodicMsg(unsigned long ChannelID, PASSTHRU_MSG *pMsg, unsigned long *pMsgID, unsigned long TimeInterval)
{
	ENTER();
	channel *c = getChannel(ChannelID);
	if (!c)
		LEAVE(fail(ERR_INVALID_CHANNEL_ID, "invalid channel %lu", ChannelID));
	if (!pMsg || !pMsgID)
		LEAVE(fail(ERR_NULL_PARAMETER, "NULL parameter"));
	if (TimeInterval < 5 || TimeInterval > 65535)
		LEAVE(fail(ERR_INVALID_TIME_INTERVAL, "interval %lu", TimeInterval));
	if (pMsg->ProtocolID != c->protocol || pMsg->DataSize < 4 || pMsg->DataSize > 12)
		LEAVE(fail(ERR_INVALID_MSG, "invalid periodic message"));
	for (int i = 0; i < MAX_PERIODIC; i++) {
		periodic *p = &c->periodics[i];
		if (p->used)
			continue;
		p->msg = *pMsg;
		p->ch = c;
		p->used = 1;
		if (!CreateTimerQueueTimer(&p->timer, timerQueue, periodicTick, p, TimeInterval, TimeInterval, WT_EXECUTEDEFAULT)) {
			p->used = 0;
			LEAVE(fail(ERR_FAILED, "CreateTimerQueueTimer failed"));
		}
		*pMsgID = i + 1;
		logf("periodic %d every %lu ms", i + 1, TimeInterval);
		LEAVE(STATUS_NOERROR);
	}
	LEAVE(fail(ERR_EXCEEDED_LIMIT, "too many periodic messages"));
}

long API PassThruStopPeriodicMsg(unsigned long ChannelID, unsigned long MsgID)
{
	ENTER();
	channel *c = getChannel(ChannelID);
	if (!c)
		LEAVE(fail(ERR_INVALID_CHANNEL_ID, "invalid channel %lu", ChannelID));
	if (MsgID < 1 || MsgID > MAX_PERIODIC || !c->periodics[MsgID - 1].used)
		LEAVE(fail(ERR_INVALID_MSG_ID, "invalid periodic id %lu", MsgID));
	periodic *p = &c->periodics[MsgID - 1];
	DeleteTimerQueueTimer(timerQueue, p->timer, INVALID_HANDLE_VALUE);
	p->used = 0;
	LEAVE(STATUS_NOERROR);
}

long API PassThruStartMsgFilter(unsigned long ChannelID, unsigned long FilterType, PASSTHRU_MSG *pMaskMsg,
	PASSTHRU_MSG *pPatternMsg, PASSTHRU_MSG *pFlowControlMsg, unsigned long *pFilterID)
{
	ENTER();
	(void)pFlowControlMsg;
	channel *c = getChannel(ChannelID);
	if (!c)
		LEAVE(fail(ERR_INVALID_CHANNEL_ID, "invalid channel %lu", ChannelID));
	if (!pMaskMsg || !pPatternMsg || !pFilterID)
		LEAVE(fail(ERR_NULL_PARAMETER, "NULL parameter"));
	if (FilterType != PASS_FILTER && FilterType != BLOCK_FILTER)
		LEAVE(fail(ERR_INVALID_FLAGS, "filter type %lu not supported on CAN", FilterType));
	if (pMaskMsg->DataSize > 12 || pMaskMsg->DataSize != pPatternMsg->DataSize)
		LEAVE(fail(ERR_INVALID_MSG, "filter size %lu/%lu", pMaskMsg->DataSize, pPatternMsg->DataSize));
	EnterCriticalSection(&stateLock);
	for (int i = 0; i < MAX_FILTERS; i++) {
		filter *f = &c->filters[i];
		if (f->used)
			continue;
		f->type = (int)FilterType;
		f->size = pMaskMsg->DataSize;
		memcpy(f->mask, pMaskMsg->Data, f->size);
		memcpy(f->pattern, pPatternMsg->Data, f->size);
		f->used = 1;
		LeaveCriticalSection(&stateLock);
		char hm[40], hp[40];
		hexs(hm, sizeof hm, f->mask, f->size);
		hexs(hp, sizeof hp, f->pattern, f->size);
		logf("filter %d %s mask %s pattern %s", i + 1, FilterType == PASS_FILTER ? "pass" : "block", hm, hp);
		*pFilterID = i + 1;
		LEAVE(STATUS_NOERROR);
	}
	LeaveCriticalSection(&stateLock);
	LEAVE(fail(ERR_EXCEEDED_LIMIT, "too many filters"));
}

long API PassThruStopMsgFilter(unsigned long ChannelID, unsigned long FilterID)
{
	ENTER();
	channel *c = getChannel(ChannelID);
	if (!c)
		LEAVE(fail(ERR_INVALID_CHANNEL_ID, "invalid channel %lu", ChannelID));
	if (FilterID < 1 || FilterID > MAX_FILTERS || !c->filters[FilterID - 1].used)
		LEAVE(fail(ERR_INVALID_FILTER_ID, "invalid filter %lu", FilterID));
	EnterCriticalSection(&stateLock);
	c->filters[FilterID - 1].used = 0;
	LeaveCriticalSection(&stateLock);
	LEAVE(STATUS_NOERROR);
}

long API PassThruSetProgrammingVoltage(unsigned long DeviceID, unsigned long PinNumber, unsigned long Voltage)
{
	ENTER();
	(void)DeviceID; (void)PinNumber; (void)Voltage;
	LEAVE(fail(ERR_NOT_SUPPORTED, "programming voltage not supported"));
}

long API PassThruReadVersion(unsigned long DeviceID, char *pFirmwareVersion, char *pDllVersion, char *pApiVersion)
{
	ENTER();
	(void)DeviceID;
	if (!pFirmwareVersion || !pDllVersion || !pApiVersion)
		LEAVE(fail(ERR_NULL_PARAMETER, "NULL parameter"));
	snprintf(pFirmwareVersion, 80, "%d.%02d", fwMajor, fwMinor);
	snprintf(pDllVersion, 80, "VASMask HEX-CAN " DLL_VERSION);
	snprintf(pApiVersion, 80, "04.04");
	LEAVE(STATUS_NOERROR);
}

long API PassThruGetLastError(char *pErrorDescription)
{
	InitOnceExecuteOnce(&initOnce, init, NULL, NULL);
	if (!pErrorDescription)
		return ERR_NULL_PARAMETER;
	snprintf(pErrorDescription, 80, "%s", lastError);
	return STATUS_NOERROR;
}

static long config(channel *c, SCONFIG *p, int set)
{
	switch (p->Parameter) {
	case DATA_RATE:
		if (!set) {
			p->Value = c->baud;
			return STATUS_NOERROR;
		}
		for (int i = 0; i < MAX_CHANNELS; i++)
			if (channels[i].used && &channels[i] != c && channels[i].baud != p->Value)
				return fail(ERR_INVALID_BAUDRATE, "other channel runs at %lu", channels[i].baud);
		long e = configureCan(p->Value);
		if (e == STATUS_NOERROR)
			c->baud = p->Value;
		return e;
	case LOOPBACK:
		if (set)
			c->loopback = p->Value != 0;
		else
			p->Value = c->loopback;
		return STATUS_NOERROR;
	case BIT_SAMPLE_POINT:
		if (!set)
			p->Value = 62; /* 16 TQ, sample after 10 */
		return STATUS_NOERROR;
	case SYNC_JUMP_WIDTH:
		if (!set)
			p->Value = 1;
		return STATUS_NOERROR;
	case J1962_PINS:
		/* CAN high/low are always pins 6 and 14 on this cable. */
		if (set && p->Value && p->Value != 0x060E)
			return fail(ERR_INVALID_IOCTL_VALUE, "pins 0x%lX, only 6/14 (0x060E)", p->Value);
		if (!set)
			p->Value = 0x060E;
		return STATUS_NOERROR;
	case CAN_MIXED_FORMAT:
		if (!set)
			p->Value = 0;
		return STATUS_NOERROR;
	}
	return fail(ERR_NOT_SUPPORTED, "config parameter 0x%lX", p->Parameter);
}

long API PassThruIoctl(unsigned long ChannelID, unsigned long IoctlID, void *pInput, void *pOutput)
{
	ENTER();
	logf("PassThruIoctl(%lu, 0x%lX)", ChannelID, IoctlID);
	if (!opened)
		LEAVE(fail(ERR_DEVICE_NOT_CONNECTED, "device not open"));
	switch (IoctlID) {
	case READ_VBATT:
	case READ_PIN_VOLTAGE:
		/* The cable cannot measure; it only answers when it has 12 V from the car. */
		if (!pOutput)
			LEAVE(fail(ERR_NULL_PARAMETER, "NULL output"));
		*(unsigned long *)pOutput = cfgVoltage;
		LEAVE(STATUS_NOERROR);
	case READ_PROG_VOLTAGE:
		if (!pOutput)
			LEAVE(fail(ERR_NULL_PARAMETER, "NULL output"));
		*(unsigned long *)pOutput = 0;
		LEAVE(STATUS_NOERROR);
	case GET_DEVICE_INFO:
		LEAVE(fail(ERR_NOT_SUPPORTED, "GET_DEVICE_INFO not supported"));
	}
	channel *c = getChannel(ChannelID);
	if (!c)
		LEAVE(fail(ERR_INVALID_CHANNEL_ID, "invalid channel %lu", ChannelID));
	switch (IoctlID) {
	case GET_CONFIG:
	case SET_CONFIG: {
		SCONFIG_LIST *l = pInput;
		if (!l || (l->NumOfParams && !l->ConfigPtr))
			LEAVE(fail(ERR_NULL_PARAMETER, "NULL config list"));
		for (unsigned long i = 0; i < l->NumOfParams; i++) {
			long e = config(c, &l->ConfigPtr[i], IoctlID == SET_CONFIG);
			logf("  %s 0x%lX = %lu -> 0x%lX", IoctlID == SET_CONFIG ? "SET" : "GET", l->ConfigPtr[i].Parameter,
				l->ConfigPtr[i].Value, (unsigned long)e);
			if (e != STATUS_NOERROR)
				LEAVE(e);
		}
		LEAVE(STATUS_NOERROR);
	}
	case CLEAR_TX_BUFFER:
		LEAVE(STATUS_NOERROR);
	case CLEAR_RX_BUFFER:
		EnterCriticalSection(&stateLock);
		c->qHead = c->qTail = 0;
		LeaveCriticalSection(&stateLock);
		LEAVE(STATUS_NOERROR);
	case CLEAR_PERIODIC_MSGS:
		clearPeriodics(c);
		LEAVE(STATUS_NOERROR);
	case CLEAR_MSG_FILTERS:
		EnterCriticalSection(&stateLock);
		for (int i = 0; i < MAX_FILTERS; i++)
			c->filters[i].used = 0;
		LeaveCriticalSection(&stateLock);
		LEAVE(STATUS_NOERROR);
	}
	LEAVE(fail(ERR_INVALID_IOCTL_ID, "ioctl 0x%lX not supported", IoctlID));
}
