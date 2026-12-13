/*
 * Cable simulator for the HEX-CAN J2534 test: a stand-in FTD2XX.DLL that speaks
 * the cable side of PROTOCOL.md. It checks every host frame (checksum, session
 * key, frame counter) and answers a CAN frame to 0x7E0 with one from 0x7E8
 * carrying the same data with the first byte + 0x40.
 */
#include <windows.h>
#include <string.h>
#include <stdio.h>

typedef struct {
	ULONG Flags, Type, ID;
	DWORD LocId;
	char SerialNumber[16];
	char Description[64];
	void *ftHandle;
} NODE;

static const unsigned char K[16] = {0xD5, 0x9D, 0x66, 0x66, 0x2F, 0xF7, 0xF7, 0xC0,
	0xC0, 0x88, 0x51, 0x51, 0x1A, 0xE2, 0xE2, 0xAB};
static unsigned char out[65536];
static int outLen;
static CRITICAL_SECTION lock;
static HANDLE notify;
static int session, errors;
static unsigned short counter; /* next counter the cable expects */

__declspec(dllexport) int fake_errors(void) { return errors; }

static void put(const unsigned char *f, int n)
{
	EnterCriticalSection(&lock);
	memcpy(out + outLen, f, n);
	outLen += n;
	LeaveCriticalSection(&lock);
	if (notify)
		SetEvent(notify);
}

static void replyFrame(const unsigned char *body, int n)
{
	unsigned char f[64];
	memcpy(f, body, n);
	f[n] = 0;
	for (int i = 0; i < n; i++)
		f[n] ^= f[i];
	put(f, n + 1);
}

static void canFrame(unsigned id, const unsigned char *d, int len)
{
	unsigned char f[20] = {0x4D, 0x14, 0xB7, 0x00};
	f[4] = (unsigned char)(id >> 3);
	f[5] = (unsigned char)((id & 7) << 5);
	f[8] = (unsigned char)len;
	memcpy(f + 9, d, len);
	f[17] = (unsigned char)counter;
	f[18] = (unsigned char)(counter >> 8);
	counter++; /* host continues with rx counter + 1 */
	for (int i = 0; i < 16; i++)
		f[3 + i] ^= K[i];
	f[19] = 0;
	for (int i = 0; i < 19; i++)
		f[19] ^= f[i];
	put(f, 20);
}

static void hostFrame(const unsigned char *f, int n)
{
	unsigned char x = 0;
	for (int i = 0; i < n; i++)
		x ^= f[i];
	if (f[0] != 0x53 || f[1] != n || x) {
		printf("SIM: bad host frame\n");
		errors++;
		return;
	}
	switch (f[2]) {
	case 0xA0: { unsigned char r[] = {0x4D, 0x04, 0xA0}; replyFrame(r, 3); break; }
	case 0x02: { unsigned char r[] = {0x4D, 0x06, 0x02, 0x01, 0x60}; replyFrame(r, 5); break; }
	case 0xB6:
		session = 1;
		/* fall through */
	case 0xB0: case 0xB1: case 0xB2: case 0xB3: case 0xB4: case 0xB5: {
		unsigned char r[] = {0x4D, 0x04, f[2]};
		replyFrame(r, 3);
		break;
	}
	case 0xB8: {
		unsigned char p[16];
		for (int i = 0; i < 16; i++)
			p[i] = f[3 + i] ^ K[i];
		unsigned short cnt = (unsigned short)(p[14] | p[15] << 8);
		if (!session || n != 20 || cnt != counter) {
			printf("SIM: B8 session=%d len=%d counter %u, expected %u\n", session, n, cnt, counter);
			errors++;
		}
		counter = cnt + 1;
		unsigned id = p[1] << 3 | p[2] >> 5;
		unsigned char r[] = {0x4D, 0x04, 0xB8};
		replyFrame(r, 3);
		if (id == 0x7E0) {
			unsigned char d[8];
			memcpy(d, p + 6, 8);
			d[1] += 0x40;
			canFrame(0x7E8, d, p[5]);
		}
		break;
	}
	default:
		printf("SIM: unknown command %02X\n", f[2]);
		errors++;
	}
}

#define EXP __declspec(dllexport) ULONG WINAPI
EXP FT_CreateDeviceInfoList(DWORD *n) { InitializeCriticalSection(&lock); *n = 2; return 0; }
EXP FT_GetDeviceInfoList(NODE *l, DWORD *n)
{
	memset(l, 0, 2 * sizeof *l);
	strcpy(l[0].Description, "Some other FTDI");
	strcpy(l[0].SerialNumber, "A1234567");
	strcpy(l[1].Description, "Ross-Tech HEX-USB");
	strcpy(l[1].SerialNumber, "RT000001");
	*n = 2;
	return 0;
}
EXP FT_Open(int idx, void **h) { if (idx != 1) return 2; *h = (void *)1; return 0; }
EXP FT_Close(void *h) { (void)h; return 0; }
EXP FT_Write(void *h, void *buf, DWORD n, DWORD *w)
{
	static unsigned char in[256];
	static int have;
	(void)h;
	memcpy(in + have, buf, n);
	have += n;
	while (have >= 2 && have >= in[1]) {
		int len = in[1];
		hostFrame(in, len);
		memmove(in, in + len, have - len);
		have -= len;
	}
	*w = n;
	return 0;
}
EXP FT_Read(void *h, void *buf, DWORD n, DWORD *got)
{
	(void)h;
	EnterCriticalSection(&lock);
	if ((int)n > outLen)
		n = outLen;
	memcpy(buf, out, n);
	memmove(out, out + n, outLen - n);
	outLen -= n;
	LeaveCriticalSection(&lock);
	*got = n;
	return 0;
}
EXP FT_GetQueueStatus(void *h, DWORD *n) { (void)h; EnterCriticalSection(&lock); *n = outLen; LeaveCriticalSection(&lock); return 0; }
EXP FT_SetEventNotification(void *h, DWORD m, PVOID ev) { (void)h; (void)m; notify = ev; return 0; }
EXP FT_SetBaudRate(void *h, ULONG b) { (void)h; return b == 115200 ? 0 : 7; }
EXP FT_SetDataCharacteristics(void *h, UCHAR a, UCHAR b, UCHAR c) { (void)h; (void)a; (void)b; (void)c; return 0; }
EXP FT_SetFlowControl(void *h, USHORT a, UCHAR b, UCHAR c) { (void)h; (void)a; (void)b; (void)c; return 0; }
EXP FT_ClrDtr(void *h) { (void)h; return 0; }
EXP FT_ClrRts(void *h) { (void)h; return 0; }
EXP FT_SetTimeouts(void *h, ULONG a, ULONG b) { (void)h; (void)a; (void)b; return 0; }
EXP FT_Purge(void *h, ULONG m) { (void)h; (void)m; return 0; }
EXP FT_SetLatencyTimer(void *h, UCHAR t) { (void)h; (void)t; return 0; }
