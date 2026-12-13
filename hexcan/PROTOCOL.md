# HEX-USB+CAN "dumb" CAN protocol

How a HEX-USB+CAN cable is driven as a plain ("dumb") CAN adapter: the host
talks to the cable firmware directly and gets raw CAN frames from its MCP2515
CAN controller, without VCDS.

`hexcan_j2534.c` implements this protocol.

## USB link

* FTDI chip, found by FTDI description `Ross-Tech HEX-USB` or serial number
  `RT000001`. This driver uses FTD2XX.DLL.
* 115200 baud, 8 data bits, no parity, 1 stop bit, no flow control, DTR and RTS
  cleared. Read timeout 500 ms, write timeout 5000 ms; command replies are read
  with 100 ms.

## Framing

Host to cable:

    'S'(0x53)  LEN  CMD  payload...  XOR

Cable to host:

    'M'(0x4D)  LEN  TYPE payload...  XOR

`LEN` is the length of the whole frame including the 'S'/'M' byte and the
checksum. `XOR` is the XOR of all bytes before it, so the XOR of a whole valid
frame is 0. Example: `53 04 B0 E7` (0x53 ^ 0x04 ^ 0xB0 = 0xE7).

The cable answers every host frame with one 'M' frame. Received CAN frames arrive
unsolicited as 'M' frames of type `B7`.

## Commands

| Frame (without XOR)               | Meaning |
|-----------------------------------|---------|
| `53 04 A0`                        | ping / wake; any 'M' reply means the cable is powered (needs 12 V from the OBD port) |
| `53 04 02`                        | firmware version; reply `4D LEN xx MAJ MIN ...`, `MIN` is decimal hundredths: 1.96 = `01 60`. Firmware < 1.96 is refused |
| `53 04 B0`                        | CAN init step 1 (MCP2515 into configuration) |
| `53 04 B1`                        | CAN init step 2 |
| `53 07 B2 CNF1 CNF2 CNF3`         | MCP2515 bit timing. `00 B8 05` = 500 kbit/s (16 TQ, sample point 62.5 %). `CNF1` = 1, 3, 4 gives 250, 125, 100 kbit/s |
| `53 09 B3 n SIDH SIDL EID8 EID0`  | acceptance mask `n` (0 = RXM0, 1 = RXM1), MCP2515 register format |
| `53 09 B4 n SIDH SIDL EID8 EID0`  | acceptance filter `n` (0..5 = RXF0..RXF5) |
| `53 06 B5 n VAL`                  | RXBnCTRL: `B5 00 24` and `B5 01 20` |
| `53 1D B6 02 <24 bytes>`          | starts the session that carries the encrypted CAN frames (fixed blob below) |
| `53 14 B8 ...`                    | transmit one CAN frame (below) |

MCP2515 standard id format: `SIDH = id >> 3`, `SIDL = (id & 7) << 5`. Masks use the
same format (`mask << 5`); mask 0 accepts every standard id.

## Session key

`B6 02` sends this fixed 24-byte blob:

    E9 B2 7B 7B 43 43 0C D5 3F 53 85 94 EE 7B 73 FD 8C 60 1C 79 7F 94 31 3E

The 16-byte session key `K` is derived from the same blob:

1. TEA key: `k = (2 - 0x69) & 0xFF`, then 16 times `k = (k * 0xCD) & 0xFF`, each
   value appended. This gives `85 81 4D A9 55 11 9D B9 25 A1 ED C9 F5 31 3D D9`,
   read as four little-endian uint32 values.
2. Decrypt blocks 1 and 2 of the blob with standard TEA (delta `0x9E3779B9`, 32
   rounds) and XOR each with the previous cipher block (CBC; block 0 is the IV).

Result:

    K = D5 9D 66 66 2F F7 F7 C0 C0 88 51 51 1A E2 E2 AB

## CAN frames

Transmit (20 bytes):

    0  53            'S'
    1  14            length
    2  B8            command
    3  00            TXBnCTRL  -+
    4  SIDH                     |
    5  SIDL                     |  bytes 3..18 are XORed with K[0..15]
    6  EID8                     |  (MCP2515 TX buffer image, then counter)
    7  EID0                     |
    8  DLC                      |
    9..16 data (zero padded)    |
    17 CNT low                  |
    18 CNT high                -+
    19 XOR of bytes 0..18 (taken after the K XOR)

Receive (20 bytes):

    0 'M'  1 LEN=14  2 TYPE=B7  3 ctrl  4 SIDH  5 SIDL  6 EID8  7 EID0
    8 DLC  9..16 data  17 CNT low  18 CNT high  19 XOR

Bytes 3..18 are XORed with K[0..15] after the checksum check.

`CNT` is a 16-bit frame counter. The host resets it to 0 when it opens the
cable, puts the current value into every transmitted frame and increments it
afterwards. On every received frame it sets the counter to the frame's CNT + 1.
The cable acknowledges each transmitted frame with one 'M' reply.
