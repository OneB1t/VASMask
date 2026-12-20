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
 *   hexcan_test.exe -detect          list every FTDI device and ping each with the
 *                                    cable's A0/02 frames; one line per device:
 *                                    DEVICE<TAB>index<TAB>description<TAB>serial<TAB>result
 *                                    <TAB>ftdi-type<TAB>vid:pid<TAB>version reply (hex)
 *                                    (result "HEX x.yy" for a cable that answered).
 *                                    Used by the "Detect cable" window of VAS6154Mask64.
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Built again with -DELMCAN as elmcan_test.exe and with -DSLCAN as
 * slcan_test.exe: the same test for the ELM327 and SLCAN drivers (-switch and
 * -detect are HEX-V2 only). */
#ifdef ELMCAN
#define DRIVER_DLL "VASMask_ELMCAN.dll"
#elif defined(SLCAN)
#define DRIVER_DLL "VASMask_SLCAN.dll"
#else
#define DRIVER_DLL "VASMask_HEXCAN.dll"
#endif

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

/* ---- -detect: talks to FTD2XX directly, through the library hexcan.ini names ---- */

typedef struct {
	ULONG Flags, Type, ID;
	DWORD LocId;
	char SerialNumber[16];
	char Description[64];
	void *ftHandle;
} FT_NODE;

static int detect(const char *dir)
{
	char ini[MAX_PATH], lib[MAX_PATH];
	snprintf(ini, MAX_PATH, "%shexcan.ini", dir);
	GetPrivateProfileStringA("hexcan", "FtdiLibrary", "ftd2xx.dll", lib, sizeof lib, ini);
	HMODULE ft = LoadLibraryA(lib);
	if (!ft) {
		printf("ERROR\tcannot load %s: install the FTDI / cable USB driver (32-bit D2XX)\n", lib);
		return 1;
	}
	typedef ULONG (WINAPI *tCount)(DWORD *);
	typedef ULONG (WINAPI *tList)(FT_NODE *, DWORD *);
	typedef ULONG (WINAPI *tOpenIdx)(int, void **);
	typedef ULONG (WINAPI *tH)(void *);
	typedef ULONG (WINAPI *tHU)(void *, ULONG);
	typedef ULONG (WINAPI *tHUU)(void *, ULONG, ULONG);
	typedef ULONG (WINAPI *tChar)(void *, UCHAR, UCHAR, UCHAR);
	typedef ULONG (WINAPI *tFlow)(void *, USHORT, UCHAR, UCHAR);
	typedef ULONG (WINAPI *tIO)(void *, void *, DWORD, DWORD *);
#define G(t, n) t n = (t)(void *)GetProcAddress(ft, "FT_" #n)
	G(tCount, CreateDeviceInfoList); G(tList, GetDeviceInfoList); G(tOpenIdx, Open); G(tH, Close);
	G(tHU, SetBaudRate); G(tChar, SetDataCharacteristics); G(tFlow, SetFlowControl);
	G(tHUU, SetTimeouts); G(tHU, Purge); G(tIO, Write); G(tIO, Read);
#undef G
	if (!CreateDeviceInfoList || !GetDeviceInfoList || !Open || !Close || !SetBaudRate || !SetDataCharacteristics ||
			!SetFlowControl || !SetTimeouts || !Purge || !Write || !Read) {
		printf("ERROR\t%s is not an FTDI D2XX library\n", lib);
		return 1;
	}
	DWORD n = 0;
	CreateDeviceInfoList(&n);
	if (!n) {
		printf("ERROR\tno FTDI device found: plug in the cable\n");
		return 1;
	}
	FT_NODE *list = calloc(n, sizeof *list);
	GetDeviceInfoList(list, &n);
	for (DWORD i = 0; i < n; i++) {
		char result[64] = "no answer (not a HEX cable, or no 12 V from the car)";
		char reply[3 * 64 + 1] = "";
		void *h = NULL;
		if (list[i].Flags & 1) {
			snprintf(result, sizeof result, "in use by another program (VCDS, ODIS?)");
		} else if (Open((int)i, &h) != 0) {
			snprintf(result, sizeof result, "cannot open (in use?)");
		} else {
			unsigned char ping[] = {0x53, 0x04, 0xA0, 0xF7}, ver[] = {0x53, 0x04, 0x02, 0x55}, r[64];
			DWORD w, got = 0;
			SetTimeouts(h, 300, 300);
			SetBaudRate(h, 115200);
			SetDataCharacteristics(h, 8, 0, 0);
			SetFlowControl(h, 0, 0, 0);
			Purge(h, 3);
			Write(h, ping, sizeof ping, &w);
			Read(h, r, 3, &got);
			if (got == 3 && r[0] == 0x4D && r[1] >= 3) {
				if (r[1] > 3)
					Read(h, r + 3, r[1] - 3, &got);
				Purge(h, 3);
				Write(h, ver, sizeof ver, &w);
				got = 0;
				Read(h, r, 2, &got);
				if (got == 2 && r[0] == 0x4D && r[1] >= 6 && r[1] < sizeof r) {
					Read(h, r + 2, r[1] - 2, &got);
					snprintf(result, sizeof result, "HEX %d.%02d", r[3], r[4]);
					for (int k = 0; k < r[1] && k < 64; k++)
						sprintf(reply + 3 * k, "%02X ", r[k]);
				} else {
					snprintf(result, sizeof result, "HEX (answers, firmware unknown)");
				}
			}
			Close(h);
		}
		printf("DEVICE\t%lu\t%s\t%s\t%s\t%lu\t%04lX:%04lX\t%s\n", (unsigned long)i, list[i].Description,
			list[i].SerialNumber, result, (unsigned long)list[i].Type, (unsigned long)(list[i].ID >> 16),
			(unsigned long)(list[i].ID & 0xFFFF), reply);
	}
	free(list);
	return 0;
}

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
	if (argc > 1 && !strcmp(argv[1], "-detect")) {
		GetModuleFileNameA(NULL, path, MAX_PATH);
		strrchr(path, '\\')[1] = 0;
		return detect(path);
	}
	int switchOnly = argc > 1 && !strcmp(argv[1], "-switch");
	unsigned long req = argc > 1 && !switchOnly ? strtoul(argv[1], NULL, 16) : 0x7E0;
	unsigned long resp = req == 0x710 ? 0x77A : req + 8;
	GetModuleFileNameA(NULL, path, MAX_PATH);
	strcpy(strrchr(path, '\\') + 1, DRIVER_DLL);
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
		printf("HEX-V2 is in dumb CAN mode (500 kbit/s): %lu frame(s) seen on the bus in 1 s\n", frames);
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
	/* Up to 5 s: an ELM327 over Bluetooth needs tens of ms per frame. */
	DWORD end = GetTickCount() + 5000;
	while (GetTickCount() < end && !(sent == 10 && echo >= 10 && answer >= 10)) {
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
