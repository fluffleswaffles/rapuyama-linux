# Kernel

Linux 6.12 with RapuYama support. The source is the [`linux`](https://github.com/fluffleswaffles/linux) submodule, branch `e6`. The E5 uses the `e5` branch.

```sh
git submodule update --init --depth 1 linux/kernel/linux
```

[`megabuild.sh`](../../megabuild.sh) builds it with `e6.config`. It needs `arm-linux-gnu-gcc` 16.

## Where our code is

| Path | What it does |
| --- | --- |
| `arch/arm/mach-rapuyama/` | The SoC: start, RAM, CPU sleep and the secure watchdog |
| `drivers/soc/rapuyama/videocore.c` | Display, GLES 2 and the link to the VideoCore |
| `drivers/soc/rapuyama/vc-camera.c` | Camera and hardware video |
| `drivers/soc/rapuyama/mdi.c`, `sim_bridge.c` | Modem and SIM |
| `drivers/net/rapuyama_isi.c` | Phonet link to the modem |
| `drivers/clk/clk-rapuyama.c` | Clocks |
| `drivers/clocksource/timer-rapuyama.c` | Timer |
| `drivers/watchdog/rapuyama_wdt.c` | The SoC and PMIC watchdogs |
| `drivers/tty/serial/rapuyama_uart.c` | Bluetooth UART |

Find the rest with `git grep -il rapuyama` in the kernel tree.

## Config rules

- **ARMv6 only.** The CPU is an ARM1176, the same core as in the first Raspberry Pi. A config with ARMv7 support builds code the phone can't run.
- **Keep `CONFIG_VMSPLIT_3G25`.** Nokia's modem firmware needs its original addresses from `0xc6200000`, and they must be in user space.
- **Keep `CONFIG_AUTO_ZRELADDR` off.** It guesses the start of RAM wrong on this phone.
- **Watch the size.** The kernel and its root filesystem have to fit below the device tree. `megabuild.sh` prints how much room is left.

## Changing it

Follow the kernel's own style and run `scripts/checkpatch.pl`. Put board differences in the device tree and read the rules in [AGENTS.md](../../AGENTS.md). Some code runs only on `nokia,e6`, because its addresses come from the E6 firmware. The [porting guide](../../docs/porting-guide.md#4-where-things-go) lists it.
