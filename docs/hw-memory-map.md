# Memory map

Addresses on the Nokia E6 (111.140.0058), read on the phone or found in its firmware. Other phones can differ. How Linux uses the RAM is in [boot](../linux/boot/README.md#memory).

## CPU and RAM

| What | Value |
| --- | --- |
| CPU | ARM1176JZF-S r0p4, ARMv6K (MIDR `0x410fb764`) |
| RAM | `0x10000000`, 256 MB |
| Outer cache | L220 at `0x20500000`, 256 KB |
| Symbian page tables | TTBCR 1. TTBR0 per process (8 KB), TTBR1 at `0x10000000` (16 KB) |
| Symbian SCTLR | `0x30e5387d`, so AFE, TEX remap and high vectors are on |

## Address ranges

Symbian sees these through a window that starts at `0xc6000000`.

| Physical | Symbian | What |
| --- | --- | --- |
| `0x10200000` | | Modem DSP firmware, 2.5 MB |
| `0x10480000` | `c6200000` | Modem firmware (ISASW), 3 MB. Not a framebuffer |
| `0x11525000` | `c60f0000` | Shared RAM, 8 KB |
| `0x1f8b0000` | `c6800000` | Modem data, 4.3 MB |
| `0x1ffe0000` | `c6700000` | Secure firmware data |
| `0x20020000` | `c6020000` | Peripherals, 192 KB |
| `0x20400000` | `c6060000` | Interrupt controller |
| `0x08000000`, `0x09000000` | `c6011000`, `c6010000` | External memory configuration |
| `0x30000000` | `c6018000` | Unknown controller. Don't touch |
| `0x40000000` | `c6050000` | Symbian's trace buffer in RAM |
| `0x40100000` | `c6f00000` | Trace port, write only |

The device tree [`e6.dts`](../linux/boot/e6.dts) lists each peripheral Linux uses.

## Watchdogs

| Watchdog | Where | Resets after |
| --- | --- | --- |
| SoC | `0x200336c4`, reload `0x3fffffff` | about 13 s |
| PMIC | CBUS at `0x20030700`, device 1, register `0x17`, reload `0x30` | 48 s |
| Secure | PA_SWD command `0x1f` | 240 s |

`rapuyama_wdt.c` feeds the first two and `secure_wdt.c` the third, with `e6.swd=1`.

## Traps

- Reading unknown addresses can reset the phone, and Symbian can't catch it. Read one block at a time and save your progress first.
- Never scan the ID registers at `0xfe0` and up. That rebooted the phone.
- Values like `0xe0410000` in Nokia's drivers are not addresses. They are ARM instructions that a simple search mistakes for data.
