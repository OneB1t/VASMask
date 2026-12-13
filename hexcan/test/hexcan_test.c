/*
 * hexcan_test: exercises VASMask_HEXCAN.dll (J2534) from the same folder.
 * Opens the cable, connects CAN at 500 kbit/s with loopback, sends UDS
 * TesterPresent (02 3E 00) ten times to 0x7E0 (engine) and prints every frame
 * received. Exit code 0 when every frame was echoed and answered by 0x7E8.
 *
 *   hexcan_test.exe [can-id-hex]     e.g. hexcan_test 710 for the gateway (reply 77A)
 *   hexcan_test.exe -switch          only switch the cable into dumb CAN mode (the
 *                                    B0..B6 sequence of PROTOCOL.md) and listen 1 s;
 *                                    sends nothing on the bus. Used by VAS6154Mask64.
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
	unsigned long ProtocolID, RxStatus, TxFlags, Timestamp, DataSize, ExtraDataIndex;
	unsigned char Data[4128];
} PASSTHRU_MSG;
typedef struct { unsigned long Parameter, Value; } SCONFIG;
typedef struct { unsigned long NumOfParams; SCONFIG *ConfigPtr; } SCONFIG_LIST;

typedef long (__stdcall *tOpen)(void *, unsigned long *);
typedef long (__stdcall *tClose)(unsigned long);
typedef long (__stdcall *tConnect)(unsigned long, unsigned long, unsigned long, unsigned long, unsigned long *);
typedef long (__stdcall *tDisconnect)(unsigned long);
typedef long (__stdcall *tRW)(unsigned long, PASSTHRU_MSG *, unsigned long *, unsigned long);
typedef long (__stdcall *tFilter)(unsigned long, unsigned long, PASSTHRU_MSG *, PASSTHRU_MSG *, PASSTHRU_MSG *, unsigned long *);
typedef long (__stdcall *tIoctl)(unsigned long, unsigned long, void *, void *);
typedef long (__stdcall *tVersion)(unsigned long, char *, char *, char *);
typedef long (__stdcall *tLastError)(char *);

static tLastError lastError;

static int check(const char *what, long r)
{
	char e[80] = "";
	if (r != 0 && lastError)
		lastError(e);
	printf("%-28s %s%s%s\n", what, r ? "ERROR " : "ok", r ? ": " : "", e);
	return r == 0;
}

int main(int argc, char **argv)
{
	char path[MAX_PATH];
	int switchOnly = argc > 1 && !strcmp(argv[1], "-switch");
	unsigned long req = argc > 1 && !switchOnly ? strtoul(argv[1], NULL, 16) : 0x7E0;
	unsigned long resp = req == 0x710 ? 0x77A : req + 8;
	GetModuleFileNameA(NULL, path, MAX_PATH);
	strcpy(strrchr(path, '\\') + 1, "VASMask_HEXCAN.dll");
	HMODULE dll = LoadLibraryA(path);
	if (!dll) {
		printf("cannot load %s\n", path);
		return 1;
	}
#define P(t, n) t n = (t)(void *)GetProcAddress(dll, "PassThru" #n)
	P(tOpen, Open); P(tClose, Close); P(tConnect, Connect); P(tDisconnect, Disconnect);
	P(tRW, ReadMsgs); P(tRW, WriteMsgs); P(tFilter, StartMsgFilter); P(tIoctl, Ioctl);
	P(tVersion, ReadVersion);
	lastError = (tLastError)(void *)GetProcAddress(dll, "PassThruGetLastError");

	unsigned long devId, ch, fid, n, volt = 0;
	char fw[80], dv[80], av[80];
	if (!check("PassThruOpen", Open(NULL, &devId)))
		return 1;
	if (check("PassThruReadVersion", ReadVersion(devId, fw, dv, av)))
		printf("  firmware %s, %s, API %s\n", fw, dv, av);
	if (check("READ_VBATT", Ioctl(devId, 3, NULL, &volt)))
		printf("  %lu mV\n", volt);
	if (!check("PassThruConnect CAN 500k", Connect(devId, 5, 0, 500000, &ch)))
		return 1;
	SCONFIG cfg = {3, 1}; /* LOOPBACK on, as the VW D-PDU API sets it */
	SCONFIG_LIST cl = {1, &cfg};
	check("SET_CONFIG LOOPBACK=1", Ioctl(ch, 2, &cl, NULL));

	static PASSTHRU_MSG mask, pat, msg, rx[16];
	mask.ProtocolID = pat.ProtocolID = 5;
	mask.DataSize = pat.DataSize = 4; /* all zero: pass every frame */
	check("PASS filter (all)", StartMsgFilter(ch, 1, &mask, &pat, NULL, &fid));

	if (switchOnly) {
		/* PassThruConnect ran the switch; show the bus traffic the cable now passes on. */
		unsigned long frames = 0;
		DWORD stop = GetTickCount() + 1000;
		while (GetTickCount() < stop) {
			n = 16;
			ReadMsgs(ch, rx, &n, 100);
			frames += n;
		}
		printf("HEX-CAN is in dumb CAN mode (500 kbit/s): %lu frame(s) seen on the bus in 1 s\n", frames);
		Disconnect(ch);
		Close(devId);
		return 0;
	}

	msg.ProtocolID = 5;
	msg.DataSize = 12;
	msg.Data[2] = (unsigned char)(req >> 8);
	msg.Data[3] = (unsigned char)req;
	msg.Data[4] = 0x02; msg.Data[5] = 0x3E; msg.Data[6] = 0x00;
	int echo = 0, answer = 0, sent = 0;
	DWORD end = GetTickCount() + 1500;
	while (GetTickCount() < end) {
		if (sent < 10) {
			n = 1;
			if (check("WriteMsgs 3E 00", WriteMsgs(ch, &msg, &n, 100)))
				sent++;
		}
		n = 16;
		ReadMsgs(ch, rx, &n, 100);
		for (unsigned long i = 0; i < n; i++) {
			PASSTHRU_MSG *m = &rx[i];
			unsigned long id = (unsigned long)m->Data[0] << 24 | m->Data[1] << 16 | m->Data[2] << 8 | m->Data[3];
			printf("  %10lu %s %03lX:", m->Timestamp, m->RxStatus & 1 ? "TX" : "RX", id);
			for (unsigned long k = 4; k < m->DataSize; k++)
				printf(" %02X", m->Data[k]);
			printf("\n");
			if (m->RxStatus & 1)
				echo++;
			else if (id == resp)
				answer++;
		}
	}
	Disconnect(ch);
	Close(devId);
	printf("sent %d, loopback echoes %d, replies from %03lX: %d\n", sent, echo, resp, answer);
	return sent == 10 && echo == sent && answer == sent ? 0 : 2;
}
