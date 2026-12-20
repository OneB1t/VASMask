/*
 * Adapter simulator for the SLCAN J2534 test: serves one connection on the
 * named pipe \\.\pipe\vasmask_slcan (slcan.ini: Port=\\.\pipe\vasmask_slcan)
 * and speaks the adapter side of the Lawicel protocol. It answers a frame to
 * 0x7E0 with one from 0x7E8 carrying the same data with the second byte + 0x40
 * (TesterPresent 02 3E 00 -> 02 7E 00).
 *
 *   fake_slcan.exe          Lawicel-style: CR / BEL to commands, z / Z to frames
 *   fake_slcan.exe -silent  CANable-style: answers only V, never confirms
 *
 * Exit code 0 when the client set a bit rate, opened the channel, sent only
 * well-formed frames while it was open, and closed it again.
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>

static HANDLE pipe;
static int silent, open_, rate, closedAfterOpen, frames, errors;

static void put(const char *s)
{
	DWORD w;
	WriteFile(pipe, s, (DWORD)strlen(s), &w, NULL);
}

static void ok(void)
{
	if (!silent)
		put("\r");
}

static void refuse(const char *why, const char *cmd)
{
	printf("SIM: refused %s (%s)\n", cmd, why);
	if (!silent)
		put("\a");
}

static int hexval(const char *s, int n, unsigned long *v)
{
	*v = 0;
	for (int i = 0; i < n; i++) {
		char c = s[i];
		int d = c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
		if (d < 0)
			return 0;
		*v = *v << 4 | d;
	}
	return 1;
}

static void frame(const char *s)
{
	int ext = s[0] == 'T', idLen = ext ? 8 : 3;
	unsigned long id, len, b;
	unsigned char d[8];
	if (!open_) {
		errors++;
		refuse("channel closed", s);
		return;
	}
	if (strlen(s) < (size_t)idLen + 2 || !hexval(s + 1, idLen, &id) || !hexval(s + 1 + idLen, 1, &len) || len > 8 ||
	    strlen(s) != 2 + idLen + 2 * len) {
		errors++;
		refuse("malformed", s);
		return;
	}
	for (unsigned long i = 0; i < len; i++) {
		if (!hexval(s + 2 + idLen + 2 * i, 2, &b)) {
			errors++;
			refuse("malformed", s);
			return;
		}
		d[i] = (unsigned char)b;
	}
	frames++;
	if (!silent)
		put(ext ? "Z\r" : "z\r");
	if (!ext && id == 0x7E0 && len >= 2) {
		char r[32];
		int n = sprintf(r, "t7E8%lu", len);
		d[1] += 0x40;
		for (unsigned long i = 0; i < len; i++)
			n += sprintf(r + n, "%02X", d[i]);
		strcpy(r + n, "\r");
		put(r);
	}
}

static void lineIn(const char *s)
{
	switch (s[0]) {
	case 0:
		ok(); /* empty command */
		break;
	case 'V':
		put("V1013\r");
		break;
	case 'N':
		if (!silent)
			put("NSIM1\r");
		break;
	case 'S':
		if (open_ || s[1] < '0' || s[1] > '8' || s[2]) {
			refuse("bad bit rate or channel open", s);
		} else {
			rate = s[1] - '0';
			ok();
		}
		break;
	case 'Z':
		ok();
		break;
	case 'O':
		if (open_ || !rate) {
			refuse("already open or no bit rate", s);
		} else {
			open_ = 1;
			ok();
		}
		break;
	case 'C':
		if (open_)
			closedAfterOpen = 1;
		open_ = 0;
		ok();
		break;
	case 't':
	case 'T':
		frame(s);
		break;
	default:
		refuse("unknown", s);
	}
}

int main(int argc, char **argv)
{
	silent = argc > 1 && !strcmp(argv[1], "-silent");
	pipe = CreateNamedPipeA("\\\\.\\pipe\\vasmask_slcan", PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
		1, 4096, 4096, 0, NULL);
	if (pipe == INVALID_HANDLE_VALUE) {
		printf("SIM: cannot create the pipe (error %lu)\n", GetLastError());
		return 1;
	}
	printf("SIM: waiting on \\\\.\\pipe\\vasmask_slcan (%s)\n", silent ? "CANable-style, silent" : "Lawicel-style");
	fflush(stdout);
	if (!ConnectNamedPipe(pipe, NULL) && GetLastError() != ERROR_PIPE_CONNECTED) {
		printf("SIM: no client (error %lu)\n", GetLastError());
		return 1;
	}
	char line[64], buf[256];
	int len = 0;
	DWORD got;
	while (ReadFile(pipe, buf, sizeof buf, &got, NULL) && got) {
		for (DWORD i = 0; i < got; i++) {
			char c = buf[i];
			if (c == '\r') {
				line[len] = 0;
				len = 0;
				lineIn(line);
			} else if (len < (int)sizeof line - 1) {
				line[len++] = c;
			}
		}
	}
	CloseHandle(pipe);
	printf("SIM: %d frame(s), %d error(s), bit rate code %d, channel %s\n", frames, errors, rate,
		closedAfterOpen && !open_ ? "closed" : "NOT closed");
	return !errors && frames && rate == 6 && closedAfterOpen && !open_ ? 0 : 2;
}
