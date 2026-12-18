/*
 * VAS6154 mask shim for the Softing VAS5054A D-PDU API.
 *
 * Exports the full ISO 22900-2 D-PDU API and forwards every call to the real
 * Softing PDU API DLL. Only identity data is rewritten (module name strings,
 * PDUGetVersion data) so the MVCI server sees a "VAS6154". Module type and
 * cable names are masked through the MDF/CDF registered next to this DLL.
 *
 * 64-bit build: wraps the VW D-PDU API (PDUAPI_VW.dll), which reaches the
 * VAS5054A as a J2534 module. With FromTypeId set, that module is reported
 * as module type VAS6154 of the VW MDF (see "type mask" below).
 *
 * Configuration: vas6154shim.ini next to the DLL, section [shim]. A section
 * named after the DLL file (e.g. [PDUAPI_VAS6154_Shim_VW_D_PDU_API_OS]) overrides
 * it, so copies of the shim can wrap different APIs (ODIS-E and ODIS-S).
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdlib.h>
#include "pdu_api.h"

#undef UnlockResource /* winbase.h macro clashes with the PDU API name */

#define API __stdcall

typedef T_PDU_ERROR (API *tPDUConstruct)(CHAR8 *, void *);
typedef T_PDU_ERROR (API *tPDUDestruct)(void);
typedef T_PDU_ERROR (API *tPDUModuleConnect)(UNUM32);
typedef T_PDU_ERROR (API *tPDUModuleDisconnect)(UNUM32);
typedef T_PDU_ERROR (API *tPDUGetTimestamp)(UNUM32, UNUM32 *);
typedef T_PDU_ERROR (API *tPDUIoCtl)(UNUM32, UNUM32, UNUM32, PDU_DATA_ITEM *, PDU_DATA_ITEM **);
typedef T_PDU_ERROR (API *tPDUGetVersion)(UNUM32, PDU_VERSION_DATA *);
typedef T_PDU_ERROR (API *tPDUGetStatus)(UNUM32, UNUM32, UNUM32, T_PDU_STATUS *, UNUM32 *, UNUM32 *);
typedef T_PDU_ERROR (API *tPDUGetLastError)(UNUM32, UNUM32, T_PDU_ERR_EVT *, UNUM32 *, UNUM32 *, UNUM32 *);
typedef T_PDU_ERROR (API *tPDUGetResourceStatus)(PDU_RSC_STATUS_ITEM *);
typedef T_PDU_ERROR (API *tPDUCreateComLogicalLink)(UNUM32, PDU_RSC_DATA *, UNUM32, void *, UNUM32 *, PDU_FLAG_DATA *);
typedef T_PDU_ERROR (API *tPDUDestroyComLogicalLink)(UNUM32, UNUM32);
typedef T_PDU_ERROR (API *tPDUConnect)(UNUM32, UNUM32);
typedef T_PDU_ERROR (API *tPDUDisconnect)(UNUM32, UNUM32);
typedef T_PDU_ERROR (API *tPDULockResource)(UNUM32, UNUM32, UNUM32);
typedef T_PDU_ERROR (API *tPDUUnlockResource)(UNUM32, UNUM32, UNUM32);
typedef T_PDU_ERROR (API *tPDUGetComParam)(UNUM32, UNUM32, UNUM32, PDU_PARAM_ITEM **);
typedef T_PDU_ERROR (API *tPDUSetComParam)(UNUM32, UNUM32, PDU_PARAM_ITEM *);
typedef T_PDU_ERROR (API *tPDUStartComPrimitive)(UNUM32, UNUM32, UNUM32, UNUM32, UNUM8 *, PDU_COP_CTRL_DATA *, void *, UNUM32 *);
typedef T_PDU_ERROR (API *tPDUCancelComPrimitive)(UNUM32, UNUM32, UNUM32);
typedef T_PDU_ERROR (API *tPDUGetEventItem)(UNUM32, UNUM32, PDU_EVENT_ITEM **);
typedef T_PDU_ERROR (API *tPDUDestroyItem)(PDU_ITEM *);
typedef T_PDU_ERROR (API *tPDURegisterEventCallback)(UNUM32, UNUM32, CALLBACKFNC);
typedef T_PDU_ERROR (API *tPDUGetObjectId)(T_PDU_OBJT, CHAR8 *, UNUM32 *);
typedef T_PDU_ERROR (API *tPDUGetModuleIds)(PDU_MODULE_ITEM **);
typedef T_PDU_ERROR (API *tPDUGetResourceIds)(UNUM32, PDU_RSC_DATA *, PDU_RSC_ID_ITEM **);
typedef T_PDU_ERROR (API *tPDUGetConflictingResources)(UNUM32, PDU_MODULE_ITEM *, PDU_RSC_CONFLICT_ITEM **);
typedef T_PDU_ERROR (API *tPDUGetUniqueRespIdTable)(UNUM32, UNUM32, PDU_UNIQUE_RESP_ID_TABLE_ITEM **);
typedef T_PDU_ERROR (API *tPDUSetUniqueRespIdTable)(UNUM32, UNUM32, PDU_UNIQUE_RESP_ID_TABLE_ITEM *);

static struct {
	tPDUConstruct Construct;
	tPDUDestruct Destruct;
	tPDUModuleConnect ModuleConnect;
	tPDUModuleDisconnect ModuleDisconnect;
	tPDUGetTimestamp GetTimestamp;
	tPDUIoCtl IoCtl;
	tPDUGetVersion GetVersion;
	tPDUGetStatus GetStatus;
	tPDUGetLastError GetLastError;
	tPDUGetResourceStatus GetResourceStatus;
	tPDUCreateComLogicalLink CreateComLogicalLink;
	tPDUDestroyComLogicalLink DestroyComLogicalLink;
	tPDUConnect Connect;
	tPDUDisconnect Disconnect;
	tPDULockResource LockResource;
	tPDUUnlockResource UnlockResource;
	tPDUGetComParam GetComParam;
	tPDUSetComParam SetComParam;
	tPDUStartComPrimitive StartComPrimitive;
	tPDUCancelComPrimitive CancelComPrimitive;
	tPDUGetEventItem GetEventItem;
	tPDUDestroyItem DestroyItem;
	tPDURegisterEventCallback RegisterEventCallback;
	tPDUGetObjectId GetObjectId;
	tPDUGetModuleIds GetModuleIds;
	tPDUGetResourceIds GetResourceIds;
	tPDUGetConflictingResources GetConflictingResources;
	tPDUGetUniqueRespIdTable GetUniqueRespIdTable;
	tPDUSetUniqueRespIdTable SetUniqueRespIdTable;
} real;

static HMODULE self, target;
static INIT_ONCE initOnce = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION logLock;
static FILE *logFile;

static char cfgIni[MAX_PATH], cfgSection[MAX_PATH], realIni[MAX_PATH];
static char cfgTarget[MAX_PATH];
static char cfgFrom[64], cfgTo[64];
static char cfgVendor[64], cfgSwName[64], cfgHwName[64], cfgFwName[64];
static UNUM32 cfgTypeId; /* only modules of this MDF module type are masked; 0 = all */

/* Optional overrides of the numeric PDUGetVersion fields; unset = keep the real value. */
static struct {
	const char *key;
	size_t offset;
	int dotted; /* version: "a.b.c[.d]" is packed a<<24 | b<<16 | c<<8 | d */
	int set;
	UNUM32 value;
} numOverrides[] = {
	{"MVCIPart1Version", offsetof(PDU_VERSION_DATA, MVCI_Part1StandardVersion), 1},
	{"MVCIPart2Version", offsetof(PDU_VERSION_DATA, MVCI_Part2StandardVersion), 1},
	{"HwSerialNumber", offsetof(PDU_VERSION_DATA, HwSerialNumber), 0},
	{"HwVersion", offsetof(PDU_VERSION_DATA, HwVersion), 1},
	{"HwDate", offsetof(PDU_VERSION_DATA, HwDate), 0},
	{"HwInterface", offsetof(PDU_VERSION_DATA, HwInterface), 0},
	{"FwVersion", offsetof(PDU_VERSION_DATA, FwVersion), 1},
	{"FwDate", offsetof(PDU_VERSION_DATA, FwDate), 0},
	{"PDUApiSwVersion", offsetof(PDU_VERSION_DATA, PDUApiSwVersion), 1},
	{"PDUApiSwDate", offsetof(PDU_VERSION_DATA, PDUApiSwDate), 0},
};
#define NUM_OVERRIDES (sizeof numOverrides / sizeof numOverrides[0])

/*
 * Type mask (64-bit VW D-PDU API): a module of type cfgFromType whose vendor
 * module name contains cfgMatch is reported as type cfgToType with name
 * cfgModuleName. Resource IDs of that module are translated through the
 * [resources] table of the map file (masked id = real id).
 */
static UNUM32 cfgFromType, cfgToType;
static char cfgMatch[64], cfgModuleName[256];
static int cfgHideDuplicates;

#define MAX_MASKED 8
static UNUM32 maskedMods[MAX_MASKED];
static int numMasked;

#define MAX_RSC 512
static UNUM32 rscMasked[MAX_RSC], rscReal[MAX_RSC];
static int numRsc;

/* IOCTLs the real module does not support but the masked type has. When the
 * real call fails they succeed, returning an UNUM32 value if one is given. */
#define MAX_FAKE 16
static struct {
	char name[96];
	UNUM32 id;
	int hasValue;
	UNUM32 value;
} fakes[MAX_FAKE];
static int numFakes;

/* Items handed out by the shim instead of the real API; PDUDestroyItem frees them. */
typedef struct owned {
	struct owned *next;
	void *pub;
	PDU_ITEM *orig;
} owned;
static owned *ownedList;
static CRITICAL_SECTION ownLock;

/* ---------------- live statistics ----------------
 * Diagnostic messages through this D-PDU API, counted from PDUConstruct to
 * PDUDestruct. Once a second <section>.stats next to the DLL is rewritten with
 * the rates of the last second and the totals; VAS6154Mask shows it under its
 * log. The shim sees messages (requests and their results), not CAN frames. */

typedef struct {
	ULONG64 req, reqBytes, refused, resp, respBytes, errors, latSumUs, latCount;
} counters;

static CRITICAL_SECTION statLock;
static counters stat, statPrev;
static unsigned long latMaxUs; /* longest response time of the current second */
static LARGE_INTEGER qpcFreq, statOpened, statPrevTime;
static ULONG64 statOpenedMs;
static HANDLE statsTimer;
static char statsPath[MAX_PATH];

/* Requests waiting for their first result, for the response time. */
#define MAX_PENDING 64
static struct {
	UNUM32 hCLL, hCoP;
	LONGLONG t0; /* 0 = free or answered */
} pending[MAX_PENDING];
static int pendingNext;

/* Real module names (before masking), for the name of the interface in use. */
#define MAX_NAMES 8
static struct {
	UNUM32 hMod;
	char name[64];
} modNames[MAX_NAMES];
static char ifName[64];

static void rememberName(UNUM32 hMod, const char *name)
{
	int i = 0;
	while (i < MAX_NAMES - 1 && modNames[i].name[0] && modNames[i].hMod != hMod)
		i++;
	modNames[i].hMod = hMod;
	snprintf(modNames[i].name, sizeof modNames[i].name, "%s", name ? name : "");
}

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

static void hex(char *out, size_t outLen, const UNUM8 *p, UNUM32 n)
{
	size_t o = 0;
	out[0] = 0;
	if (!p)
		return;
	for (UNUM32 i = 0; i < n && o + 4 < outLen; i++)
		o += sprintf(out + o, "%02X ", p[i]);
	if (o + 4 >= outLen && outLen > 4)
		strcpy(out + outLen - 4, "...");
}

/* Replace every occurrence of cfgFrom by cfgTo in place. Only same-length
 * replacement is done in place, because the buffer belongs to the real API. */
static void mask(char *s)
{
	size_t fl = strlen(cfgFrom);
	if (!s || !fl || fl != strlen(cfgTo))
		return;
	for (char *p = strstr(s, cfgFrom); p; p = strstr(p + fl, cfgFrom))
		memcpy(p, cfgTo, fl);
}

/* Same as mask, for fixed-size buffers we own; lengths may differ. */
static void maskBuf(char *s, size_t cap)
{
	char tmp[256];
	size_t fl = strlen(cfgFrom);
	if (!fl)
		return;
	char *p = strstr(s, cfgFrom);
	if (!p)
		return;
	snprintf(tmp, sizeof tmp, "%.*s%s%s", (int)(p - s), s, cfgTo, p + fl);
	snprintf(s, cap, "%s", tmp);
}

static int isMasked(UNUM32 hMod)
{
	for (int i = 0; i < numMasked; i++)
		if (maskedMods[i] == hMod)
			return 1;
	return 0;
}

static void addMasked(UNUM32 hMod)
{
	if (!isMasked(hMod) && numMasked < MAX_MASKED)
		maskedMods[numMasked++] = hMod;
}

/* Identity data is rewritten for every module in Softing mode, only for the
 * type-masked module in VW mode. */
static int identityMasked(UNUM32 hMod)
{
	return !cfgFromType || isMasked(hMod);
}

/* MatchName is a '|' separated list: the module is masked when its name
 * contains any entry (e.g. "VAS5054|HEX-V2"). */
static int nameMatches(const char *name)
{
	const char *p = cfgMatch;
	while (*p) {
		const char *bar = strchr(p, '|');
		size_t n = bar ? (size_t)(bar - p) : strlen(p);
		char part[64];
		snprintf(part, sizeof part, "%.*s", (int)n, p);
		if (part[0] && strstr(name, part))
			return 1;
		p += n + (bar ? 1 : 0);
	}
	return 0;
}

static UNUM32 rscToReal(UNUM32 id)
{
	for (int i = 0; i < numRsc; i++)
		if (rscMasked[i] == id)
			return rscReal[i];
	return id;
}

static UNUM32 rscToMasked(UNUM32 id)
{
	for (int i = 0; i < numRsc; i++)
		if (rscReal[i] == id)
			return rscMasked[i];
	return id;
}

static void own(void *pub, PDU_ITEM *orig)
{
	owned *o = calloc(1, sizeof *o);
	o->pub = pub;
	o->orig = orig;
	EnterCriticalSection(&ownLock);
	o->next = ownedList;
	ownedList = o;
	LeaveCriticalSection(&ownLock);
}

/* Returns 1 and releases the item if it was handed out by the shim. */
static int disown(void *pub)
{
	owned **pp, *o = NULL;
	EnterCriticalSection(&ownLock);
	for (pp = &ownedList; *pp; pp = &(*pp)->next) {
		if ((*pp)->pub == pub) {
			o = *pp;
			*pp = o->next;
			break;
		}
	}
	LeaveCriticalSection(&ownLock);
	if (!o)
		return 0;
	if (o->orig && real.DestroyItem)
		real.DestroyItem(o->orig);
	free(o->pub);
	free(o);
	return 1;
}

/* [shim] value of key, overridden by the DLL's own section. */
static void cfgStr(const char *key, const char *def, char *out, DWORD n)
{
	char tmp[MAX_PATH];
	GetPrivateProfileStringA("shim", key, def, tmp, sizeof tmp, cfgIni);
	GetPrivateProfileStringA(cfgSection, key, tmp, out, n, cfgIni);
}

static UNUM32 cfgInt(const char *key, int def)
{
	return GetPrivateProfileIntA(cfgSection, key, GetPrivateProfileIntA("shim", key, def, cfgIni), cfgIni);
}

/* Number of an override: "" = unset; decimal or 0x hex; with dotted, "a.b.c[.d]"
 * is packed one byte per part from the top (31.1.0 = 0x1F010000). */
static int parseNum(const char *s, int dotted, UNUM32 *out)
{
	while (*s == ' ')
		s++;
	if (!*s)
		return 0;
	if (dotted && strchr(s, '.')) {
		UNUM32 v = 0;
		int shift = 24;
		const char *p = s;
		for (; *p && shift >= 0; shift -= 8) {
			char *end;
			unsigned long part = strtoul(p, &end, 10);
			if (end == p || part > 255)
				return 0;
			v |= (UNUM32)part << shift;
			p = *end == '.' ? end + 1 : end;
			if (*end != '.')
				break;
		}
		if (*p) /* more than four parts, or junk after a number */
			return 0;
		*out = v;
		return 1;
	}
	char *end;
	unsigned long v = strtoul(s, &end, 0);
	if (end == s)
		return 0;
	*out = (UNUM32)v;
	return 1;
}

static void loadNumOverrides(void)
{
	char tmp[64];
	for (size_t i = 0; i < NUM_OVERRIDES; i++) {
		cfgStr(numOverrides[i].key, "", tmp, sizeof tmp);
		numOverrides[i].set = parseNum(tmp, numOverrides[i].dotted, &numOverrides[i].value);
		if (numOverrides[i].set)
			logf("override %s = 0x%08lX", numOverrides[i].key, (unsigned long)numOverrides[i].value);
		else if (tmp[0])
			logf("override %s = '%s' ignored: not a number", numOverrides[i].key, tmp);
	}
}

static void loadMap(const char *path)
{
	static char buf[64 * 1024];
	char sect[MAX_PATH + 16];
	/* Resource ids of the MDF of this DLL's API, else the common table. */
	snprintf(sect, sizeof sect, "resources_%s", cfgSection);
	DWORD n = GetPrivateProfileSectionA(sect, buf, sizeof buf, path);
	if (!n)
		n = GetPrivateProfileSectionA("resources", buf, sizeof buf, path);
	for (char *p = buf; p < buf + n && *p && numRsc < MAX_RSC; p += strlen(p) + 1) {
		unsigned long m, r;
		if (sscanf(p, "%lu=%lu", &m, &r) == 2) {
			rscMasked[numRsc] = m;
			rscReal[numRsc++] = r;
		}
	}
	n = GetPrivateProfileSectionA("fake_ioctl", buf, sizeof buf, path);
	for (char *p = buf; p < buf + n && *p && numFakes < MAX_FAKE; p += strlen(p) + 1) {
		char *eq = strchr(p, '=');
		if (!eq)
			continue;
		snprintf(fakes[numFakes].name, sizeof fakes[0].name, "%.*s", (int)(eq - p), p);
		fakes[numFakes].id = PDU_ID_UNDEF;
		fakes[numFakes].hasValue = _stricmp(eq + 1, "ok") != 0;
		fakes[numFakes].value = strtoul(eq + 1, NULL, 0);
		numFakes++;
	}
	logf("map %s: %d resource pairs, %d fake IOCTLs", path, numRsc, numFakes);
}

/* IOCTL ids are only known once the API is constructed. */
static void resolveFakes(void)
{
	for (int i = 0; i < numFakes; i++) {
		UNUM32 id = PDU_ID_UNDEF;
		if (real.GetObjectId(PDU_OBJT_IO_CTRL, fakes[i].name, &id) == PDU_STATUS_NOERROR)
			fakes[i].id = id;
		logf("  fake IOCTL %s id=%lu", fakes[i].name, (unsigned long)fakes[i].id);
	}
}

/* Type mask of a module list: the caller gets a copy (strings of different
 * length cannot be written into the real API's buffers); the real list is
 * released when the caller destroys the copy. */
#define NAME_LEN 256
static void maskModules(PDU_MODULE_ITEM **list)
{
	PDU_MODULE_ITEM *in = *list;
	UNUM32 n = in->NumEntries;
	char *blk = calloc(1, sizeof(PDU_MODULE_ITEM) + n * (sizeof(PDU_MODULE_DATA) + NAME_LEN));
	if (!blk)
		return;
	PDU_MODULE_ITEM *out = (PDU_MODULE_ITEM *)blk;
	PDU_MODULE_DATA *md = (PDU_MODULE_DATA *)(out + 1);
	char *names = (char *)(md + n);
	out->ItemType = in->ItemType;
	out->pModuleData = md;

	for (UNUM32 i = 0; i < n; i++) {
		PDU_MODULE_DATA *m = &in->pModuleData[i];
		const char *name = m->pVendorModuleName ? m->pVendorModuleName : "";
		PDU_MODULE_DATA *d = &md[out->NumEntries];
		rememberName(m->hMod, name);
		if (m->ModuleTypeId != cfgFromType || !nameMatches(name)) {
			*d = *m;
			out->NumEntries++;
			logf("  module[%lu] type=%lu hMod=%lu status=0x%lX name '%s'", (unsigned long)i,
				(unsigned long)m->ModuleTypeId, (unsigned long)m->hMod, (unsigned long)m->ModuleStatus, name);
			continue;
		}
		/* The same VCI can be registered several times for J2534 (e.g. Softing and SRT). */
		int dup = 0;
		for (UNUM32 j = 0; cfgHideDuplicates && j < i && !dup; j++) {
			PDU_MODULE_DATA *p = &in->pModuleData[j];
			dup = p->ModuleTypeId == cfgFromType && p->pVendorModuleName && !strcmp(p->pVendorModuleName, name);
		}
		if (dup) {
			logf("  module[%lu] hMod=%lu '%s' hidden (duplicate)", (unsigned long)i, (unsigned long)m->hMod, name);
			continue;
		}
		*d = *m;
		out->NumEntries++;
		char *s = names + i * NAME_LEN;
		if (cfgModuleName[0]) {
			/* {serial} = what follows '#' in the real module name, e.g. VAS5054A#012345678 */
			char serial[64] = "";
			const char *h = strchr(name, '#');
			if (h)
				sscanf(h + 1, "%63[^' ]", serial);
			const char *ph = strstr(cfgModuleName, "{serial}");
			if (ph)
				snprintf(s, NAME_LEN, "%.*s%s%s", (int)(ph - cfgModuleName), cfgModuleName, serial, ph + 8);
			else
				snprintf(s, NAME_LEN, "%s", cfgModuleName);
		} else {
			snprintf(s, NAME_LEN, "%s", name);
			maskBuf(s, NAME_LEN);
		}
		d->ModuleTypeId = cfgToType;
		d->pVendorModuleName = s;
		addMasked(m->hMod);
		logf("  module[%lu] type=%lu hMod=%lu status=0x%lX name '%s' -> type=%lu '%s'", (unsigned long)i,
			(unsigned long)m->ModuleTypeId, (unsigned long)m->hMod, (unsigned long)m->ModuleStatus, name,
			(unsigned long)cfgToType, s);
	}
	/* Masked modules first: ODIS binds by name, but tools such as ContiTool take
	 * the first ready module and would open another J2534 device with VAS6154 resources. */
	for (UNUM32 i = 0, front = 0; i < out->NumEntries; i++) {
		if (!isMasked(md[i].hMod))
			continue;
		PDU_MODULE_DATA m = md[i];
		memmove(&md[front + 1], &md[front], (i - front) * sizeof m);
		md[front++] = m;
	}
	own(out, (PDU_ITEM *)in);
	*list = out;
}

static ULONG64 unixMs(void)
{
	FILETIME ft;
	GetSystemTimeAsFileTime(&ft);
	return (((ULONG64)ft.dwHighDateTime << 32 | ft.dwLowDateTime) - 116444736000000000ULL) / 10000;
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
	char name[64];
	snprintf(name, sizeof name, "%s", ifName);
	LeaveCriticalSection(&statLock);
	if (secs <= 0)
		secs = 1;
	ULONG64 lc = c.latCount - p.latCount;
#define RATE(f) ((double)(c.f - p.f) / secs)
	char b[1024];
	int n = snprintf(b, sizeof b,
		"[stats]\r\nkind=dpdu\r\n"
		"time=%llu\r\nopened=%llu\r\npid=%lu\r\ninterface=%s\r\nsection=%s\r\nstate=%s\r\nuptime_s=%.0f\r\n"
		"req_per_s=%.1f\r\nresp_per_s=%.1f\r\nreq_bytes_per_s=%.1f\r\nresp_bytes_per_s=%.1f\r\n"
		"refused_per_s=%.1f\r\nerrors_per_s=%.1f\r\nresp_time_avg_us=%llu\r\nresp_time_max_us=%lu\r\n"
		"req_total=%llu\r\nresp_total=%llu\r\nreq_bytes_total=%llu\r\nresp_bytes_total=%llu\r\n"
		"refused_total=%llu\r\nerrors_total=%llu\r\n",
		unixMs(), statOpenedMs, GetCurrentProcessId(), name, cfgSection, open ? "open" : "closed", up,
		RATE(req), RATE(resp), RATE(reqBytes), RATE(respBytes), RATE(refused), RATE(errors),
		lc ? (c.latSumUs - p.latSumUs) / lc : 0ULL, latMax,
		c.req, c.resp, c.reqBytes, c.respBytes, c.refused, c.errors);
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

static BOOL CALLBACK init(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
	char dir[MAX_PATH], logPath[MAX_PATH];
	(void)once; (void)param; (void)ctx;

	GetModuleFileNameA(self, dir, MAX_PATH);
	char *slash = strrchr(dir, '\\');
	if (slash)
		*slash = 0;
	snprintf(cfgIni, MAX_PATH, "%s\\vas6154shim.ini", dir);
	snprintf(realIni, MAX_PATH, "%s\\vas6154real.ini", dir);
	snprintf(cfgSection, MAX_PATH, "%s", slash ? slash + 1 : dir);
	char *dot = strrchr(cfgSection, '.');
	if (dot)
		*dot = 0;

	cfgStr("Target",
		"C:\\Program Files (x86)\\Softing\\D-PDU API\\1.20.042\\VeCom\\PDUAPI_SoftingAG_1.20.042.dll",
		cfgTarget, sizeof cfgTarget);
	cfgStr("FromName", "VAS5054", cfgFrom, sizeof cfgFrom);
	cfgStr("ToName", "VAS6154", cfgTo, sizeof cfgTo);
	cfgStr("VendorName", "", cfgVendor, sizeof cfgVendor);
	cfgStr("PDUApiSwName", "", cfgSwName, sizeof cfgSwName);
	cfgStr("HwName", "", cfgHwName, sizeof cfgHwName);
	cfgStr("FwName", "", cfgFwName, sizeof cfgFwName);
	cfgTypeId = cfgInt("MaskModuleTypeId", 531);
	cfgFromType = cfgInt("FromTypeId", 0);
	cfgToType = cfgInt("ToTypeId", 0);
	cfgStr("MatchName", "", cfgMatch, sizeof cfgMatch);
	cfgStr("ModuleName", "", cfgModuleName, sizeof cfgModuleName);
	cfgHideDuplicates = cfgInt("HideDuplicates", 1);
	InitializeCriticalSection(&ownLock);
	InitializeCriticalSection(&statLock);
	QueryPerformanceFrequency(&qpcFreq);
	snprintf(statsPath, MAX_PATH, "%s\\%s.stats", dir, cfgSection);

	InitializeCriticalSection(&logLock);
	if (cfgInt("Log", 1)) {
		cfgStr("LogFile", "", logPath, sizeof logPath);
		if (!logPath[0])
			snprintf(logPath, MAX_PATH, "%s\\vas6154shim.log", dir);
		logFile = fopen(logPath, "a");
	}
	loadNumOverrides();
	logf("==== VAS6154 shim loaded (%d-bit), pid %lu, %s, target %s, mask '%s' -> '%s'",
		(int)sizeof(void *) * 8, GetCurrentProcessId(), cfgSection, cfgTarget, cfgFrom, cfgTo);
	if (cfgFromType) {
		char map[MAX_PATH];
		logf("type mask: type %lu with name '*%s*' -> type %lu '%s'", (unsigned long)cfgFromType,
			cfgMatch, (unsigned long)cfgToType, cfgModuleName);
		snprintf(map, MAX_PATH, "%s\\vas6154map.ini", dir);
		loadMap(map);
	}

	/* Let the Softing DLL find its own dependencies in its folder. */
	target = LoadLibraryExA(cfgTarget, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
	if (!target) {
		logf("LoadLibrary target failed: %lu", GetLastError());
		return TRUE;
	}
#define RESOLVE(name) real.name = (void *)GetProcAddress(target, "PDU" #name); \
	if (!real.name) logf("missing export PDU" #name);
	RESOLVE(Construct) RESOLVE(Destruct) RESOLVE(ModuleConnect) RESOLVE(ModuleDisconnect)
	RESOLVE(GetTimestamp) RESOLVE(IoCtl) RESOLVE(GetVersion) RESOLVE(GetStatus)
	RESOLVE(GetLastError) RESOLVE(GetResourceStatus) RESOLVE(CreateComLogicalLink)
	RESOLVE(DestroyComLogicalLink) RESOLVE(Connect) RESOLVE(Disconnect) RESOLVE(LockResource)
	RESOLVE(UnlockResource) RESOLVE(GetComParam) RESOLVE(SetComParam) RESOLVE(StartComPrimitive)
	RESOLVE(CancelComPrimitive) RESOLVE(GetEventItem) RESOLVE(DestroyItem)
	RESOLVE(RegisterEventCallback) RESOLVE(GetObjectId) RESOLVE(GetModuleIds)
	RESOLVE(GetResourceIds) RESOLVE(GetConflictingResources) RESOLVE(GetUniqueRespIdTable)
	RESOLVE(SetUniqueRespIdTable)
#undef RESOLVE
	return TRUE;
}

#define ENSURE(fn) \
	InitOnceExecuteOnce(&initOnce, init, NULL, NULL); \
	if (!real.fn) return PDU_ERR_FCT_FAILED;

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID r)
{
	(void)r;
	if (reason == DLL_PROCESS_ATTACH) {
		self = h;
		DisableThreadLibraryCalls(h);
	}
	return TRUE;
}

/* ---------------- identity-rewriting calls ---------------- */

T_PDU_ERROR API PDUConstruct(CHAR8 *opt, void *tag)
{
	ENSURE(Construct)
	T_PDU_ERROR e = real.Construct(opt, tag);
	logf("PDUConstruct(opt='%s') = 0x%lX", opt ? opt : "(null)", (unsigned long)e);
	if (e == PDU_STATUS_NOERROR && cfgFromType)
		resolveFakes();
	if (e == PDU_STATUS_NOERROR && !statsTimer) {
		EnterCriticalSection(&statLock);
		memset(&stat, 0, sizeof stat);
		statPrev = stat;
		latMaxUs = 0;
		memset(pending, 0, sizeof pending);
		QueryPerformanceCounter(&statOpened);
		statPrevTime = statOpened;
		statOpenedMs = unixMs();
		LeaveCriticalSection(&statLock);
		if (!CreateTimerQueueTimer(&statsTimer, NULL, statsTick, NULL, 1000, 1000, WT_EXECUTEDEFAULT))
			statsTimer = NULL;
		writeStats(1);
	}
	return e;
}

T_PDU_ERROR API PDUGetModuleIds(PDU_MODULE_ITEM **list)
{
	ENSURE(GetModuleIds)
	T_PDU_ERROR e = real.GetModuleIds(list);
	logf("PDUGetModuleIds = 0x%lX", (unsigned long)e);
	if (e == PDU_STATUS_NOERROR && list && *list && cfgFromType) {
		maskModules(list);
	} else if (e == PDU_STATUS_NOERROR && list && *list) {
		for (UNUM32 i = 0; i < (*list)->NumEntries; i++) {
			PDU_MODULE_DATA *m = &(*list)->pModuleData[i];
			char before[160];
			snprintf(before, sizeof before, "%s", m->pVendorModuleName ? m->pVendorModuleName : "");
			rememberName(m->hMod, before);
			if (!cfgTypeId || m->ModuleTypeId == cfgTypeId) {
				mask(m->pVendorModuleName);
				mask(m->pVendorAdditionalInfo);
			}
			logf("  module[%lu] type=%lu hMod=%lu status=0x%lX name '%s' -> '%s' info='%s'",
				(unsigned long)i, (unsigned long)m->ModuleTypeId, (unsigned long)m->hMod,
				(unsigned long)m->ModuleStatus, before,
				m->pVendorModuleName ? m->pVendorModuleName : "",
				m->pVendorAdditionalInfo ? m->pVendorAdditionalInfo : "");
		}
	}
	return e;
}

/* The real PDUGetVersion data of the masked module, before any override, for
 * the "Real value" column of the VAS6154Mask settings window: [real] of
 * vas6154real.ini next to the DLL, rewritten on every call. */
static void saveReal(UNUM32 hMod, const PDU_VERSION_DATA *v)
{
	char b[96];
	SYSTEMTIME t;
	GetLocalTime(&t);
#define PUTS(k, val) WritePrivateProfileStringA("real", k, val, realIni)
#define PUTN(k, fmt, val) (snprintf(b, sizeof b, fmt, (unsigned long)(val)), PUTS(k, b))
	snprintf(b, sizeof b, "%04d-%02d-%02d %02d:%02d:%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
	PUTS("Time", b);
	PUTS("Section", cfgSection);
	PUTN("hMod", "%lu", hMod);
	snprintf(b, sizeof b, "%.63s", v->HwName); PUTS("HwName", b);
	snprintf(b, sizeof b, "%.63s", v->FwName); PUTS("FwName", b);
	snprintf(b, sizeof b, "%.63s", v->VendorName); PUTS("VendorName", b);
	snprintf(b, sizeof b, "%.63s", v->PDUApiSwName); PUTS("PDUApiSwName", b);
	PUTN("MVCIPart1Version", "0x%08lX", v->MVCI_Part1StandardVersion);
	PUTN("MVCIPart2Version", "0x%08lX", v->MVCI_Part2StandardVersion);
	PUTN("HwVersion", "0x%08lX", v->HwVersion);
	PUTN("FwVersion", "0x%08lX", v->FwVersion);
	PUTN("PDUApiSwVersion", "0x%08lX", v->PDUApiSwVersion);
	PUTN("HwSerialNumber", "%lu", v->HwSerialNumber);
	PUTN("HwDate", "0x%08lX", v->HwDate);
	PUTN("FwDate", "0x%08lX", v->FwDate);
	PUTN("PDUApiSwDate", "0x%08lX", v->PDUApiSwDate);
	PUTN("HwInterface", "0x%08lX", v->HwInterface);
#undef PUTS
#undef PUTN
}

T_PDU_ERROR API PDUGetVersion(UNUM32 hMod, PDU_VERSION_DATA *v)
{
	ENSURE(GetVersion)
	T_PDU_ERROR e = real.GetVersion(hMod, v);
	if (e == PDU_STATUS_NOERROR && v && identityMasked(hMod)) {
		logf("PDUGetVersion(hMod=%lu) real: hw='%s' fw='%s' vendor='%s' sw='%s' serial=%lu "
			"part1=0x%08lX part2=0x%08lX hwVer=0x%08lX fwVer=0x%08lX swVer=0x%08lX",
			(unsigned long)hMod, v->HwName, v->FwName, v->VendorName, v->PDUApiSwName,
			(unsigned long)v->HwSerialNumber, (unsigned long)v->MVCI_Part1StandardVersion,
			(unsigned long)v->MVCI_Part2StandardVersion, (unsigned long)v->HwVersion,
			(unsigned long)v->FwVersion, (unsigned long)v->PDUApiSwVersion);
		saveReal(hMod, v);
		maskBuf(v->HwName, sizeof v->HwName);
		if (cfgHwName[0])
			snprintf(v->HwName, sizeof v->HwName, "%s", cfgHwName);
		if (cfgVendor[0])
			snprintf(v->VendorName, sizeof v->VendorName, "%s", cfgVendor);
		if (cfgSwName[0])
			snprintf(v->PDUApiSwName, sizeof v->PDUApiSwName, "%s", cfgSwName);
		if (cfgFwName[0])
			snprintf(v->FwName, sizeof v->FwName, "%s", cfgFwName);
		for (size_t i = 0; i < NUM_OVERRIDES; i++)
			if (numOverrides[i].set)
				*(UNUM32 *)((char *)v + numOverrides[i].offset) = numOverrides[i].value;
		logf("  masked: hw='%s' fw='%s' vendor='%s' sw='%s' fwVer=0x%08lX hwVer=0x%08lX swVer=0x%08lX serial=%lu",
			v->HwName, v->FwName, v->VendorName, v->PDUApiSwName, (unsigned long)v->FwVersion,
			(unsigned long)v->HwVersion, (unsigned long)v->PDUApiSwVersion, (unsigned long)v->HwSerialNumber);
	} else {
		logf("PDUGetVersion(hMod=%lu) = 0x%lX", (unsigned long)hMod, (unsigned long)e);
	}
	return e;
}

T_PDU_ERROR API PDUGetObjectId(T_PDU_OBJT type, CHAR8 *name, UNUM32 *id)
{
	ENSURE(GetObjectId)
	T_PDU_ERROR e = real.GetObjectId(type, name, id);
	logf("PDUGetObjectId(type=0x%X, '%s') = 0x%lX id=%lu", type, name ? name : "(null)",
		(unsigned long)e, id ? (unsigned long)*id : 0UL);
	return e;
}

/* ---------------- logged pass-through calls ---------------- */

T_PDU_ERROR API PDUDestruct(void)
{
	ENSURE(Destruct)
	T_PDU_ERROR e = real.Destruct();
	logf("PDUDestruct = 0x%lX", (unsigned long)e);
	if (statsTimer) {
		DeleteTimerQueueTimer(NULL, statsTimer, INVALID_HANDLE_VALUE);
		statsTimer = NULL;
		writeStats(0);
	}
	return e;
}

T_PDU_ERROR API PDUModuleConnect(UNUM32 hMod)
{
	ENSURE(ModuleConnect)
	T_PDU_ERROR e = real.ModuleConnect(hMod);
	logf("PDUModuleConnect(hMod=%lu) = 0x%lX", (unsigned long)hMod, (unsigned long)e);
	return e;
}

T_PDU_ERROR API PDUModuleDisconnect(UNUM32 hMod)
{
	ENSURE(ModuleDisconnect)
	T_PDU_ERROR e = real.ModuleDisconnect(hMod);
	logf("PDUModuleDisconnect(hMod=%lu) = 0x%lX", (unsigned long)hMod, (unsigned long)e);
	return e;
}

T_PDU_ERROR API PDUGetTimestamp(UNUM32 hMod, UNUM32 *ts)
{
	ENSURE(GetTimestamp)
	return real.GetTimestamp(hMod, ts);
}

T_PDU_ERROR API PDUIoCtl(UNUM32 hMod, UNUM32 hCLL, UNUM32 cmd, PDU_DATA_ITEM *in, PDU_DATA_ITEM **out)
{
	ENSURE(IoCtl)
	T_PDU_ERROR e = real.IoCtl(hMod, hCLL, cmd, in, out);
	logf("PDUIoCtl(hMod=%lu, hCLL=%lu, cmd=%lu, in=0x%lX) = 0x%lX", (unsigned long)hMod,
		(unsigned long)hCLL, (unsigned long)cmd, in ? (unsigned long)in->ItemType : 0UL, (unsigned long)e);
	if (e == PDU_STATUS_NOERROR || !isMasked(hMod))
		return e;
	for (int i = 0; i < numFakes; i++) {
		if (fakes[i].id != cmd)
			continue;
		if (out)
			*out = NULL;
		if (fakes[i].hasValue && out) {
			struct { PDU_DATA_ITEM item; UNUM32 value; } *r = calloc(1, sizeof *r);
			if (!r)
				return e;
			r->item.ItemType = PDU_IT_IO_UNUM32;
			r->item.pData = &r->value;
			r->value = fakes[i].value;
			own(r, NULL);
			*out = &r->item;
		}
		logf("  faked %s: OK value=%lu", fakes[i].name, (unsigned long)fakes[i].value);
		return PDU_STATUS_NOERROR;
	}
	return e;
}

T_PDU_ERROR API PDUGetStatus(UNUM32 hMod, UNUM32 hCLL, UNUM32 hCoP, T_PDU_STATUS *st, UNUM32 *ts, UNUM32 *extra)
{
	ENSURE(GetStatus)
	return real.GetStatus(hMod, hCLL, hCoP, st, ts, extra);
}

T_PDU_ERROR API PDUGetLastError(UNUM32 hMod, UNUM32 hCLL, T_PDU_ERR_EVT *code, UNUM32 *hCoP, UNUM32 *ts, UNUM32 *extra)
{
	ENSURE(GetLastError)
	T_PDU_ERROR e = real.GetLastError(hMod, hCLL, code, hCoP, ts, extra);
	logf("PDUGetLastError(hMod=%lu, hCLL=%lu) = 0x%lX code=0x%lX extra=0x%lX", (unsigned long)hMod,
		(unsigned long)hCLL, (unsigned long)e, code ? (unsigned long)*code : 0UL, extra ? (unsigned long)*extra : 0UL);
	return e;
}

T_PDU_ERROR API PDUGetResourceStatus(PDU_RSC_STATUS_ITEM *s)
{
	ENSURE(GetResourceStatus)
	if (!s || !s->pResourceStatusData)
		return real.GetResourceStatus(s);
	for (UNUM32 i = 0; i < s->NumEntries; i++)
		if (isMasked(s->pResourceStatusData[i].hMod))
			s->pResourceStatusData[i].ResourceId = rscToReal(s->pResourceStatusData[i].ResourceId);
	T_PDU_ERROR e = real.GetResourceStatus(s);
	for (UNUM32 i = 0; i < s->NumEntries; i++)
		if (isMasked(s->pResourceStatusData[i].hMod))
			s->pResourceStatusData[i].ResourceId = rscToMasked(s->pResourceStatusData[i].ResourceId);
	return e;
}

T_PDU_ERROR API PDUCreateComLogicalLink(UNUM32 hMod, PDU_RSC_DATA *rsc, UNUM32 rscId, void *tag, UNUM32 *hCLL, PDU_FLAG_DATA *flags)
{
	ENSURE(CreateComLogicalLink)
	UNUM32 realId = isMasked(hMod) ? rscToReal(rscId) : rscId;
	T_PDU_ERROR e = real.CreateComLogicalLink(hMod, rsc, realId, tag, hCLL, flags);
	if (e == PDU_STATUS_NOERROR) {
		EnterCriticalSection(&statLock);
		for (int i = 0; i < MAX_NAMES; i++)
			if (modNames[i].name[0] && modNames[i].hMod == hMod)
				snprintf(ifName, sizeof ifName, "%s", modNames[i].name);
		LeaveCriticalSection(&statLock);
	}
	logf("PDUCreateComLogicalLink(hMod=%lu, bus=%lu, prot=%lu, rscId=%lu->%lu) = 0x%lX hCLL=%lu",
		(unsigned long)hMod, rsc ? (unsigned long)rsc->BusTypeId : 0UL, rsc ? (unsigned long)rsc->ProtocolId : 0UL,
		(unsigned long)rscId, (unsigned long)realId, (unsigned long)e, hCLL ? (unsigned long)*hCLL : 0UL);
	return e;
}

T_PDU_ERROR API PDUDestroyComLogicalLink(UNUM32 hMod, UNUM32 hCLL)
{
	ENSURE(DestroyComLogicalLink)
	T_PDU_ERROR e = real.DestroyComLogicalLink(hMod, hCLL);
	logf("PDUDestroyComLogicalLink(hMod=%lu, hCLL=%lu) = 0x%lX", (unsigned long)hMod, (unsigned long)hCLL, (unsigned long)e);
	return e;
}

T_PDU_ERROR API PDUConnect(UNUM32 hMod, UNUM32 hCLL)
{
	ENSURE(Connect)
	T_PDU_ERROR e = real.Connect(hMod, hCLL);
	logf("PDUConnect(hMod=%lu, hCLL=%lu) = 0x%lX", (unsigned long)hMod, (unsigned long)hCLL, (unsigned long)e);
	return e;
}

T_PDU_ERROR API PDUDisconnect(UNUM32 hMod, UNUM32 hCLL)
{
	ENSURE(Disconnect)
	T_PDU_ERROR e = real.Disconnect(hMod, hCLL);
	logf("PDUDisconnect(hMod=%lu, hCLL=%lu) = 0x%lX", (unsigned long)hMod, (unsigned long)hCLL, (unsigned long)e);
	return e;
}

T_PDU_ERROR API PDULockResource(UNUM32 hMod, UNUM32 hCLL, UNUM32 mask)
{
	ENSURE(LockResource)
	return real.LockResource(hMod, hCLL, mask);
}

T_PDU_ERROR API PDUUnlockResource(UNUM32 hMod, UNUM32 hCLL, UNUM32 mask)
{
	ENSURE(UnlockResource)
	return real.UnlockResource(hMod, hCLL, mask);
}

T_PDU_ERROR API PDUGetComParam(UNUM32 hMod, UNUM32 hCLL, UNUM32 id, PDU_PARAM_ITEM **item)
{
	ENSURE(GetComParam)
	T_PDU_ERROR e = real.GetComParam(hMod, hCLL, id, item);
	if (e != PDU_STATUS_NOERROR)
		logf("PDUGetComParam(hCLL=%lu, id=%lu) = 0x%lX", (unsigned long)hCLL, (unsigned long)id, (unsigned long)e);
	return e;
}

T_PDU_ERROR API PDUSetComParam(UNUM32 hMod, UNUM32 hCLL, PDU_PARAM_ITEM *item)
{
	ENSURE(SetComParam)
	T_PDU_ERROR e = real.SetComParam(hMod, hCLL, item);
	if (e != PDU_STATUS_NOERROR)
		logf("PDUSetComParam(hCLL=%lu, id=%lu) = 0x%lX", (unsigned long)hCLL,
			item ? (unsigned long)item->ComParamId : 0UL, (unsigned long)e);
	return e;
}

T_PDU_ERROR API PDUStartComPrimitive(UNUM32 hMod, UNUM32 hCLL, UNUM32 type, UNUM32 size, UNUM8 *data, PDU_COP_CTRL_DATA *ctrl, void *tag, UNUM32 *hCoP)
{
	char h[200];
	ENSURE(StartComPrimitive)
	LARGE_INTEGER t0;
	QueryPerformanceCounter(&t0);
	T_PDU_ERROR e = real.StartComPrimitive(hMod, hCLL, type, size, data, ctrl, tag, hCoP);
	if (size && data) { /* a diagnostic request; StartComm and the like carry no data */
		EnterCriticalSection(&statLock);
		if (e == PDU_STATUS_NOERROR) {
			stat.req++;
			stat.reqBytes += size;
			if (hCoP) {
				int i = pendingNext++ % MAX_PENDING;
				pending[i].hCLL = hCLL;
				pending[i].hCoP = *hCoP;
				pending[i].t0 = t0.QuadPart;
			}
		} else {
			stat.refused++;
		}
		LeaveCriticalSection(&statLock);
	}
	hex(h, sizeof h, data, size);
	logf("PDUStartComPrimitive(hCLL=%lu, type=0x%lX, data=[%s]) = 0x%lX hCoP=%lu", (unsigned long)hCLL,
		(unsigned long)type, h, (unsigned long)e, hCoP ? (unsigned long)*hCoP : 0UL);
	return e;
}

T_PDU_ERROR API PDUCancelComPrimitive(UNUM32 hMod, UNUM32 hCLL, UNUM32 hCoP)
{
	ENSURE(CancelComPrimitive)
	return real.CancelComPrimitive(hMod, hCLL, hCoP);
}

T_PDU_ERROR API PDUGetEventItem(UNUM32 hMod, UNUM32 hCLL, PDU_EVENT_ITEM **item)
{
	char h[200];
	ENSURE(GetEventItem)
	T_PDU_ERROR e = real.GetEventItem(hMod, hCLL, item);
	if (e == PDU_STATUS_NOERROR && item && *item) {
		PDU_EVENT_ITEM *ev = *item;
		if (ev->ItemType == PDU_IT_RESULT || ev->ItemType == PDU_IT_ERROR) {
			LARGE_INTEGER now;
			QueryPerformanceCounter(&now);
			EnterCriticalSection(&statLock);
			if (ev->ItemType == PDU_IT_ERROR) {
				stat.errors++;
			} else {
				stat.resp++;
				if (ev->pData)
					stat.respBytes += ((PDU_RESULT_DATA *)ev->pData)->NumDataBytes;
				/* Response time: from the request to its first result. */
				for (int i = 0; i < MAX_PENDING; i++) {
					if (pending[i].t0 && pending[i].hCLL == hCLL && pending[i].hCoP == ev->hCop) {
						unsigned long us = (unsigned long)((now.QuadPart - pending[i].t0) * 1000000 / qpcFreq.QuadPart);
						pending[i].t0 = 0;
						stat.latSumUs += us;
						stat.latCount++;
						if (us > latMaxUs)
							latMaxUs = us;
						break;
					}
				}
			}
			LeaveCriticalSection(&statLock);
		}
		if (ev->ItemType == PDU_IT_RESULT && ev->pData) {
			PDU_RESULT_DATA *r = ev->pData;
			hex(h, sizeof h, r->pDataBytes, r->NumDataBytes);
			logf("  event hCLL=%lu RESULT hCoP=%lu [%s]", (unsigned long)hCLL, (unsigned long)ev->hCop, h);
		} else if (ev->ItemType == PDU_IT_ERROR && ev->pData) {
			PDU_ERROR_DATA *d = ev->pData;
			logf("  event hCLL=%lu ERROR hCoP=%lu code=0x%lX extra=0x%lX", (unsigned long)hCLL,
				(unsigned long)ev->hCop, (unsigned long)d->ErrorCodeId, (unsigned long)d->ExtraErrorInfoId);
		}
	}
	return e;
}

T_PDU_ERROR API PDUDestroyItem(PDU_ITEM *item)
{
	ENSURE(DestroyItem)
	if (item && disown(item))
		return PDU_STATUS_NOERROR;
	return real.DestroyItem(item);
}

T_PDU_ERROR API PDURegisterEventCallback(UNUM32 hMod, UNUM32 hCLL, CALLBACKFNC cb)
{
	ENSURE(RegisterEventCallback)
	T_PDU_ERROR e = real.RegisterEventCallback(hMod, hCLL, cb);
	logf("PDURegisterEventCallback(hMod=%lu, hCLL=%lu, cb=%p) = 0x%lX", (unsigned long)hMod,
		(unsigned long)hCLL, (void *)cb, (unsigned long)e);
	return e;
}

T_PDU_ERROR API PDUGetResourceIds(UNUM32 hMod, PDU_RSC_DATA *rsc, PDU_RSC_ID_ITEM **list)
{
	ENSURE(GetResourceIds)
	T_PDU_ERROR e = real.GetResourceIds(hMod, rsc, list);
	logf("PDUGetResourceIds(hMod=%lu, bus=%lu, prot=%lu) = 0x%lX", (unsigned long)hMod,
		rsc ? (unsigned long)rsc->BusTypeId : 0UL, rsc ? (unsigned long)rsc->ProtocolId : 0UL, (unsigned long)e);
	if (e == PDU_STATUS_NOERROR && list && *list && (*list)->pResourceIdDataArray) {
		for (UNUM32 i = 0; i < (*list)->NumModules; i++) {
			PDU_RSC_ID_ITEM_DATA *d = &(*list)->pResourceIdDataArray[i];
			for (UNUM32 k = 0; isMasked(d->hMod) && d->pResourceIdArray && k < d->NumIds; k++)
				d->pResourceIdArray[k] = rscToMasked(d->pResourceIdArray[k]);
			logf("  hMod=%lu: %lu resource(s)", (unsigned long)d->hMod, (unsigned long)d->NumIds);
		}
	}
	return e;
}

T_PDU_ERROR API PDUGetConflictingResources(UNUM32 rscId, PDU_MODULE_ITEM *in, PDU_RSC_CONFLICT_ITEM **out)
{
	ENSURE(GetConflictingResources)
	/* Masked ids are VAS6154 resources and never collide with real J2534 ids. */
	T_PDU_ERROR e = real.GetConflictingResources(rscToReal(rscId), in, out);
	if (e == PDU_STATUS_NOERROR && out && *out && (*out)->pRscConflictData)
		for (UNUM32 i = 0; i < (*out)->NumEntries; i++)
			if (isMasked((*out)->pRscConflictData[i].hMod))
				(*out)->pRscConflictData[i].ResourceId = rscToMasked((*out)->pRscConflictData[i].ResourceId);
	return e;
}

T_PDU_ERROR API PDUGetUniqueRespIdTable(UNUM32 hMod, UNUM32 hCLL, PDU_UNIQUE_RESP_ID_TABLE_ITEM **t)
{
	ENSURE(GetUniqueRespIdTable)
	return real.GetUniqueRespIdTable(hMod, hCLL, t);
}

T_PDU_ERROR API PDUSetUniqueRespIdTable(UNUM32 hMod, UNUM32 hCLL, PDU_UNIQUE_RESP_ID_TABLE_ITEM *t)
{
	ENSURE(SetUniqueRespIdTable)
	return real.SetUniqueRespIdTable(hMod, hCLL, t);
}
