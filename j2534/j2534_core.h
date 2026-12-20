/*
 * Shared part of the VASMask SAE J2534-1 (04.04) raw CAN drivers: the
 * PassThru API, channels, filters, receive queues, loopback and periodic
 * messages. Each driver DLL links this with one transport (the cable): the
 * HEX-V2 (hexcan/), an ELM327 dongle such as the Vgate iCar Pro (elmcan/) or
 * a Lawicel/SLCAN CAN adapter such as the CANable (slcan/).
 *
 * Only raw CAN (CAN and CAN_PS) is offered: the VW D-PDU API runs ISO-TP,
 * TP2.0 and TP1.6 itself on top of raw CAN through J2534.
 */
#ifndef J2534_CORE_H
#define J2534_CORE_H

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stddef.h>

#define DLL_VERSION "1.3.0"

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

#define CAN_29BIT_ID 0x0100

/* One CAN frame as the transports deliver it. */
typedef struct {
	unsigned long id, rxStatus, timestamp;
	unsigned char len, data[8];
} canmsg;

/* Called by a transport once a frame is on its way to the bus. */
typedef void (*sentHook)(void *);

/* ---- provided by the core ---- */

extern int cfgLog; /* 0 = off, 1 = calls and setup, 2 = also every CAN frame */
void logMsg(const char *fmt, ...);
long fail(long code, const char *fmt, ...); /* sets the PassThruGetLastError text, logs, returns code */
void hexs(char *out, size_t cap, const unsigned char *p, int n);
unsigned long timestampUs(void);
/* A frame received from the bus: queued on every channel whose filters pass
 * it. m->timestamp is set here. Any thread. */
void canDeliver(canmsg *m);
/* A transport had to repeat something to get through (live statistics). */
void statRetry(void);

/* ---- provided by the transport ---- */

extern const char tpName[];    /* "HEX-V2": logs and PassThruReadVersion */
extern const char tpSection[]; /* "hexcan": ini section, <section>.ini and <section>.log next to the DLL */
void tpInit(const char *iniPath);  /* once, when the DLL is first used: read the transport keys */
long tpOpen(void);                 /* PassThruOpen; tpClose is called when it fails */
void tpClose(void);
long tpSetBaud(unsigned long baud); /* start CAN at this rate (both channels share it) */
/* Sends one frame. Returns 1 = sent, -1 = sent but the cable did not confirm
 * it, 0 = not sent. sent(arg) is called once the frame is on its way. */
int tpSend(unsigned long id, int ext, const unsigned char *data, int len, sentHook sent, void *arg);
long tpVoltage(unsigned long *mV); /* READ_VBATT and pin 16 */
void tpFirmware(char *out, size_t cap);

#endif
