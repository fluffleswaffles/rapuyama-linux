# ROM analysis

How to get the files a port needs out of your own phone's firmware. The numbers are for the Nokia E6 (RM-609, 111.140.0058). Never commit or upload what you extract.

## Unpack

1. Turn the `core.fpsx` file into flash images:

   ```sh
   python3 tools/fpsx_extract.py core.fpsx work/core
   ```

   The core ROM of the E6 is `m54_t17_p01.bin`.

2. List the files in the ROM, then extract one. `0x13c1000` is where the ROM starts in that image:

   ```sh
   python3 tools/rom_walk.py work/core/m54_t17_p01.bin 0x13c1000 list
   python3 tools/rom_walk.py work/core/m54_t17_p01.bin 0x13c1000 extract karap.dll work/modules
   ```

3. `kern.bin` is the kernel ROM itself: 29 MB (`0x01d00000`) from the same offset. [`megabuild.sh`](../megabuild.sh) needs it, and `tools/vc_extract.py` cuts the VideoCore firmware out of it.

| Tool | For |
| --- | --- |
| `rom_unpage.py` | Compressed parts of the ROM |
| `rofs_extract.py` | Files in the ROFS, the second part of the firmware |
| `bytepair.py` | Compressed programs from the ROFS |

## ROM layout

| What | Value |
| --- | --- |
| Address in Symbian | `0x80000000` |
| Kernel data | `0xc8000000` to `0xca100000` |
| Files | 1805 |

## Where to look

| File | What it controls |
| --- | --- |
| `karap.dll` | The SoC: interrupts, timers and clocks |
| `ecust.dll` | The board |
| `egpio.dll` | GPIO |
| `power*.dll`, `dvfs*.dll` | Power, clocks and CPU speed |
| `vcdriver.dll`, `vchi.dll` | Link to the VideoCore |
| `spi1.dll` to `spi3.dll`, `EPBUSM.DLL` | SPI and I2C |
| `bc02_uart1.PDD` | Bluetooth UART |
| `MEDSD.PDD`, `medint.pdd` | Memory card and internal memory |
| `lightpdd.pdd` | Lights |
| `securitykext.dll`, `isaaccess*` | Secure firmware and modem |

Addresses you find are virtual. The [memory map](hw-memory-map.md) shows how they match the real ones on the E6. Check a register on the phone before you rely on it.
