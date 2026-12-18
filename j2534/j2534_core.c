/*
 * SAE J2534-1 (04.04) PassThru API on top of one CAN transport; see
 * j2534_core.h. Configuration: <tpSection>.ini next to the DLL.
 */
#include "j2534_core.h"

#define API __stdcall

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
#define CAN_ID_BOTH 0x0800

/* ---------------- state ---------------- */

#define MAX_CHANNELS 2
#define MAX_FILTERS 10
#define MAX_PERIODIC 10
#define RXQ_SIZE 4096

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

int cfgLog;

static HMODULE self;
static char iniPath[MAX_PATH], logPath[MAX_PATH], statsPath[MAX_PATH];
static FILE *logFile;
static CRITICAL_SECTION logLock, apiLock, stateLock;
static INIT_ONCE initOnce = INIT_ONCE_STATIC_INIT;
static char lastError[80] = "";

static int opened;
static channel channels[MAX_CHANNELS];
/* One receive event per channel slot, never closed: a PassThruReadMsgs may
 * still wait on it while another thread disconnects the channel. */
static HANDLE rxEvents[MAX_CHANNELS];
static LARGE_INTEGER qpcFreq, qpcStart;
static HANDLE timerQueue;

/* ---------------- live statistics ----------------
 * Counted since PassThruOpen. Once a second <tpSection>.stats next to the DLL
 * is rewritten with the rates of the last second and the totals; VAS6154Mask
 * shows it in its "Live CAN statistics" window. */

typedef struct {
	ULONG64 txFrames, txBytes, txFailed, txNoAck, rxFrames, rxBytes, rxDropped, retries, busBits;
	ULONG64 latSumUs, latCount;
} counters;

static CRITICAL_SECTION statLock;
static counters stat, statPrev;  /* statPrev: at the last statsTick */
static unsigned long latMaxUs;   /* longest send of the current second */
static LARGE_INTEGER statOpened, statPrevTime;
static ULONG64 statOpenedMs; /* wall clock of PassThruOpen: tells one session from the next */
static HANDLE statsTimer;

static ULONG64 unixMs(void)
{
	FILETIME ft;
	GetSystemTimeAsFileTime(&ft);
	return (((ULONG64)ft.dwHighDateTime << 32 | ft.dwLowDateTime) - 116444736000000000ULL) / 10000;
}

/* Bits of a CAN frame on the bus, without stuff bits. */
static ULONG64 frameBits(int ext, unsigned len)
{
	return (ext ? 67 : 47) + 8 * len;
}

void statRetry(void)
{
	EnterCriticalSection(&statLock);
	stat.retries++;
	LeaveCriticalSection(&statLock);
}

/* ---------------- helpers ---------------- */

void logMsg(const char *fmt, ...)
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

long fail(long code, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(lastError, sizeof lastError, fmt, ap);
	va_end(ap);
	logMsg("error 0x%02lX: %s", (unsigned long)code, lastError);
	return code;
}

void hexs(char *out, size_t cap, const unsigned char *p, int n)
{
	size_t o = 0;
	out[0] = 0;
	for (int i = 0; i < n && o + 4 < cap; i++)
		o += sprintf(out + o, "%02X ", p[i]);
}

unsigned long timestampUs(void)
{
	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	return (unsigned long)((now.QuadPart - qpcStart.QuadPart) * 1000000 / qpcFreq.QuadPart);
}

static BOOL CALLBACK init(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
	char dir[MAX_PATH];
	(void)once; (void)param; (void)ctx;
	GetModuleFileNameA(self, dir, MAX_PATH);
	char *slash = strrchr(dir, '\\');
	if (slash)
		*slash = 0;
	snprintf(iniPath, MAX_PATH, "%s\\%s.ini", dir, tpSection);
	cfgLog = GetPrivateProfileIntA(tpSection, "Log", 1, iniPath);
	GetPrivateProfileStringA(tpSection, "LogFile", "", logPath, sizeof logPath, iniPath);
	if (!logPath[0])
		snprintf(logPath, MAX_PATH, "%s\\%s.log", dir, tpSection);
	InitializeCriticalSection(&logLock);
	InitializeCriticalSection(&apiLock);
	InitializeCriticalSection(&stateLock);
	InitializeCriticalSection(&statLock);
	snprintf(statsPath, MAX_PATH, "%s\\%s.stats", dir, tpSection);
	if (cfgLog)
		logFile = fopen(logPath, "a");
	for (int i = 0; i < MAX_CHANNELS; i++)
		rxEvents[i] = CreateEventA(NULL, FALSE, FALSE, NULL);
	QueryPerformanceFrequency(&qpcFreq);
	QueryPerformanceCounter(&qpcStart);
	logMsg("==== %s J2534 " DLL_VERSION " loaded, pid %lu", tpName, GetCurrentProcessId());
	tpInit(iniPath);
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
		logMsg("rx queue full, frame 0x%lX dropped", m->id);
		EnterCriticalSection(&statLock);
		stat.rxDropped++;
		LeaveCriticalSection(&statLock);
		return;
	}
	c->q[c->qTail] = *m;
	c->qTail = next;
	SetEvent(c->rxEvent);
}

void canDeliver(canmsg *m)
{
	m->timestamp = timestampUs();
	EnterCriticalSection(&statLock);
	stat.rxFrames++;
	stat.rxBytes += m->len;
	stat.busBits += frameBits((m->rxStatus & CAN_29BIT_ID) != 0, m->len);
	LeaveCriticalSection(&statLock);
	EnterCriticalSection(&stateLock);
	for (int i = 0; i < MAX_CHANNELS; i++) {
		channel *c = &channels[i];
		if (!c->used)
			continue;
		int ext = (m->rxStatus & CAN_29BIT_ID) != 0;
		if (!(c->flags & CAN_ID_BOTH) && ext != ((c->flags & CAN_29BIT_ID) != 0))
			continue;
		if (passes(c, m))
			enqueue(c, m);
	}
	LeaveCriticalSection(&stateLock);
	if (logFile && cfgLog > 1) {
		char h[40];
		hexs(h, sizeof h, m->data, m->len);
		logMsg("RX %03lX [%u] %s", m->id, m->len, h);
	}
}

/* ---------------- transmit path ---------------- */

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
	/* A frame the cable did not confirm is only logged by the transport; one
	 * that could not be sent at all is an error. */
	unsigned long t0 = timestampUs();
	int r = tpSend(id, ext, m->Data + 4, e.m.len, c->loopback ? queueEcho : NULL, &e);
	unsigned long us = timestampUs() - t0;
	EnterCriticalSection(&statLock);
	if (r) {
		stat.txFrames++;
		stat.txBytes += e.m.len;
		stat.busBits += frameBits(ext, e.m.len);
		if (r < 0)
			stat.txNoAck++;
	} else {
		stat.txFailed++;
	}
	stat.latSumUs += us;
	stat.latCount++;
	if (us > latMaxUs)
		latMaxUs = us;
	LeaveCriticalSection(&statLock);
	if (!r)
		return fail(ERR_DEVICE_NOT_CONNECTED, "frame 0x%lX could not be sent to the %s", id, tpName);
	return STATUS_NOERROR;
}

static VOID CALLBACK periodicTick(PVOID arg, BOOLEAN fired)
{
	periodic *p = arg;
	(void)fired;
	if (p->used && opened)
		writeOne(p->ch, &p->msg);
}

static void writeStats(int open)
{
	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	EnterCriticalSection(&statLock);
	counters c = stat, p = statPrev;
	unsigned long latMax = latMaxUs;
	double secs = (double)(now.QuadPart - statPrevTime.QuadPart) / qpcFreq.QuadPart;
	double up = (double)(now.QuadPart - statOpened.QuadPart) / qpcFreq.QuadPart;
	statPrev = stat;
	statPrevTime = now;
	latMaxUs = 0;
	LeaveCriticalSection(&statLock);
	if (secs <= 0)
		secs = 1;

	unsigned long baud = 0;
	int nch = 0;
	EnterCriticalSection(&stateLock);
	for (int i = 0; i < MAX_CHANNELS; i++) {
		if (channels[i].used) {
			nch++;
			baud = channels[i].baud;
		}
	}
	LeaveCriticalSection(&stateLock);

	ULONG64 lc = c.latCount - p.latCount;
#define RATE(f) ((double)(c.f - p.f) / secs)
	char b[1024];
	int n = snprintf(b, sizeof b,
		"[stats]\r\n"
		"time=%llu\r\nopened=%llu\r\npid=%lu\r\ninterface=%s\r\nstate=%s\r\nuptime_s=%.0f\r\n"
		"baud=%lu\r\nchannels=%d\r\n"
		"tx_per_s=%.1f\r\nrx_per_s=%.1f\r\ntx_bytes_per_s=%.1f\r\nrx_bytes_per_s=%.1f\r\n"
		"bus_load_pct=%.1f\r\n"
		"tx_failed_per_s=%.1f\r\ntx_noack_per_s=%.1f\r\nretries_per_s=%.1f\r\nrx_dropped_per_s=%.1f\r\n"
		"latency_avg_us=%llu\r\nlatency_max_us=%lu\r\n"
		"tx_total=%llu\r\nrx_total=%llu\r\ntx_bytes_total=%llu\r\nrx_bytes_total=%llu\r\ntx_failed_total=%llu\r\ntx_noack_total=%llu\r\n"
		"retries_total=%llu\r\nrx_dropped_total=%llu\r\n",
		unixMs(), statOpenedMs, GetCurrentProcessId(), tpName, open ? "open" : "closed", up,
		baud, nch,
		RATE(txFrames), RATE(rxFrames), RATE(txBytes), RATE(rxBytes),
		baud ? RATE(busBits) * 100.0 / baud : 0.0,
		RATE(txFailed), RATE(txNoAck), RATE(retries), RATE(rxDropped),
		lc ? (c.latSumUs - p.latSumUs) / lc : 0ULL, latMax,
		c.txFrames, c.rxFrames, c.txBytes, c.rxBytes, c.txFailed, c.txNoAck, c.retries, c.rxDropped);
#undef RATE
	if (n <= 0 || n >= (int)sizeof b)
		return;
	/* Written aside and moved over the old file, so a reader never sees half
	 * of it. A failed move (the reader has it open) is retried next second. */
	char tmp[MAX_PATH + 8];
	snprintf(tmp, sizeof tmp, "%s.tmp", statsPath);
	HANDLE h = CreateFileA(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return;
	DWORD w = 0;
	BOOL ok = WriteFile(h, b, (DWORD)n, &w, NULL) && w == (DWORD)n;
	CloseHandle(h);
	if (!ok || !MoveFileExA(tmp, statsPath, MOVEFILE_REPLACE_EXISTING))
		DeleteFileA(tmp);
}

static VOID CALLBACK statsTick(PVOID arg, BOOLEAN fired)
{
	(void)arg; (void)fired;
	writeStats(1);
}

/* ---------------- J2534 API ---------------- */

long API PassThruOpen(void *pName, unsigned long *pDeviceID)
{
	ENTER();
	logMsg("PassThruOpen(%s)", pName ? (char *)pName : "NULL");
	if (!pDeviceID)
		LEAVE(fail(ERR_NULL_PARAMETER, "pDeviceID is NULL"));
	if (opened)
		LEAVE(fail(ERR_DEVICE_IN_USE, "device already open"));
	long e = tpOpen();
	if (e != STATUS_NOERROR) {
		tpClose();
		LEAVE(e);
	}
	if (!timerQueue)
		timerQueue = CreateTimerQueue();
	memset(channels, 0, sizeof channels);
	EnterCriticalSection(&statLock);
	memset(&stat, 0, sizeof stat);
	statPrev = stat;
	latMaxUs = 0;
	QueryPerformanceCounter(&statOpened);
	statOpenedMs = unixMs();
	statPrevTime = statOpened;
	LeaveCriticalSection(&statLock);
	opened = 1;
	if (!CreateTimerQueueTimer(&statsTimer, timerQueue, statsTick, NULL, 1000, 1000, WT_EXECUTEDEFAULT))
		statsTimer = NULL;
	writeStats(1);
	*pDeviceID = 1;
	LEAVE(STATUS_NOERROR);
}

long API PassThruClose(unsigned long DeviceID)
{
	ENTER();
	logMsg("PassThruClose(%lu)", DeviceID);
	if (!opened || DeviceID != 1)
		LEAVE(fail(ERR_INVALID_DEVICE_ID, "invalid device id %lu", DeviceID));
	for (int i = 0; i < MAX_CHANNELS; i++) {
		if (channels[i].used) {
			clearPeriodics(&channels[i]);
			/* Under stateLock: the transport's receive thread still runs. */
			EnterCriticalSection(&stateLock);
			channels[i].used = 0;
			SetEvent(channels[i].rxEvent); /* wake a waiting PassThruReadMsgs */
			LeaveCriticalSection(&stateLock);
		}
	}
	opened = 0;
	if (statsTimer) {
		DeleteTimerQueueTimer(timerQueue, statsTimer, INVALID_HANDLE_VALUE);
		statsTimer = NULL;
	}
	writeStats(0);
	tpClose();
	LEAVE(STATUS_NOERROR);
}

long API PassThruConnect(unsigned long DeviceID, unsigned long ProtocolID, unsigned long Flags, unsigned long Baudrate, unsigned long *pChannelID)
{
	ENTER();
	logMsg("PassThruConnect(dev=%lu, protocol=0x%lX, flags=0x%lX, baud=%lu)", DeviceID, ProtocolID, Flags, Baudrate);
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
	long e = tpSetBaud(Baudrate);
	if (e != STATUS_NOERROR)
		LEAVE(e);
	channel *c = &channels[slot];
	EnterCriticalSection(&stateLock);
	memset(c, 0, sizeof *c);
	c->protocol = ProtocolID;
	c->flags = Flags;
	c->baud = Baudrate;
	c->rxEvent = rxEvents[slot];
	ResetEvent(c->rxEvent);
	c->used = 1;
	LeaveCriticalSection(&stateLock);
	*pChannelID = slot + 1;
	LEAVE(STATUS_NOERROR);
}

long API PassThruDisconnect(unsigned long ChannelID)
{
	ENTER();
	logMsg("PassThruDisconnect(%lu)", ChannelID);
	channel *c = getChannel(ChannelID);
	if (!c)
		LEAVE(fail(ERR_INVALID_CHANNEL_ID, "invalid channel %lu", ChannelID));
	clearPeriodics(c);
	EnterCriticalSection(&stateLock);
	c->used = 0;
	SetEvent(c->rxEvent); /* wake a waiting PassThruReadMsgs */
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
		logMsg("periodic %d every %lu ms", i + 1, TimeInterval);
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
		logMsg("filter %d %s mask %s pattern %s", i + 1, FilterType == PASS_FILTER ? "pass" : "block", hm, hp);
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
	tpFirmware(pFirmwareVersion, 80);
	snprintf(pDllVersion, 80, "VASMask %s " DLL_VERSION, tpName);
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
		long e = tpSetBaud(p->Value);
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
		/* CAN high/low are always pins 6 and 14. */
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
	logMsg("PassThruIoctl(%lu, 0x%lX)", ChannelID, IoctlID);
	if (!opened)
		LEAVE(fail(ERR_DEVICE_NOT_CONNECTED, "device not open"));
	switch (IoctlID) {
	case READ_VBATT:
	case READ_PIN_VOLTAGE:
		if (!pOutput)
			LEAVE(fail(ERR_NULL_PARAMETER, "NULL output"));
		LEAVE(tpVoltage(pOutput));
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
			logMsg("  %s 0x%lX = %lu -> 0x%lX", IoctlID == SET_CONFIG ? "SET" : "GET", l->ConfigPtr[i].Parameter,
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
