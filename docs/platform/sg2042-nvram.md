# SG2042 UEFI variable store

Experimental SBI extension `0x08534e56` gives the root domain access to
SPI1's `ruyi-vars` partition (offset `0x700000`, size `0x90000`).

| FID | Operation | Registers |
| --- | --- | --- |
| 0 | Probe | Returns ABI ID `0x534e5601` in a1. |
| 1 | Read | a0 = offset, a1 = length (1–8 bytes). Returns data in a1. |
| 2 | Program | a0 = offset, a1 = length (1–32 bytes), a2–a5 = data. Stay within one 256-byte page. |
| 3 | Erase | a0 = 4 KiB aligned offset, a1 = 0. Erases one sector. |

Offsets are partition-relative. Data are little-endian. a0 returns SBI
status. Keep the AHB flash clock enabled. This interface provides raw
storage for a non-secure variable store.
