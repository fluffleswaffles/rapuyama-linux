# Porting guide

How to bring rapuyama-linux to another phone. The Nokia E6 is the reference port. The Nokia E5 shows how it works on a phone without a GPU.

Everything about other phones is a guess until you have checked it on that phone.

## 1. The rules

These apply to everyone. [AGENTS.md](../AGENTS.md) has the full list, with more detail for coding agents.

1. **Check before doing.** If there is already a port for your exact phone, use it and build on it with its developer's consent.
2. **Talk to us first.** Before you change an existing port, ask fluffles on [Telegram](https://t.me/fluffles69) or [Discord](https://discord.com/users/165064732141682688), or write in the [Telegram group](https://t.me/+6vKq4FpqX_JhYjk6). For a new port, say hi in the group.
3. **Pick the userland by GPU.** yamashell with a GPU, JigokuMaster's userland without one.
4. **One boot app.** Extend e6bfix. Don't make another one.
5. **Keep apps compatible.** Your own shell is fine if it uses libryui and all yamashell apps work on it with no issues.
6. **Performance is the key.** Plan first and leave no tech debt.
7. **Neutral versions.** The version is just rapuyama-linux and a number. Branches and releases can name the phone, like `e5-port` or `v0.08-e6`.

## 2. Can your phone run it?

| Check | What you need | How to check |
| --- | --- | --- |
| Model and firmware | The RM code and the exact version | Dial `*#0000#` |
| SoC | RapuYama, with an ARM1176 (ARMv6) CPU | Peripherals at `0x20020000` and the interrupt controller at `0x20400000`, see the [memory map](hw-memory-map.md) |
| RAM | 256 MB | The phone's specifications |
| GPU | Broadcom BCM2727 for the current display driver | `unsigned_2727b1.dll` and `vcdriver.dll` in the ROM |
| Access | A hacked phone that installs self-signed packages with all capabilities | Needed for the loader |

- **An ARMv7 CPU** (Cortex-A) needs a different kernel config. The E6 kernel won't run on it.
- **A newer VideoCore** still means yamashell, but the display driver has only ever started the BCM2727. Expect new driver work.
- **No GPU** means a normal framebuffer or KMS driver plus JigokuMaster's userland. The [`e5-port`](https://github.com/fluffleswaffles/rapuyama-linux/tree/e5-port) and [`jm-e5-alt`](https://github.com/fluffleswaffles/rapuyama-linux/tree/jm-e5-alt) branches show how. Skip section 6.

## 3. What to collect first

| What | Why |
| --- | --- |
| Your phone's firmware files | Every address below comes from them. Unpack with [`fpsx_extract.py`](../tools/fpsx_extract.py), then list the modules with [`rom_walk.py`](../tools/rom_walk.py), see [ROM analysis](rom-analysis.md) |
| `kern.bin` | The kernel part of the ROM, from `0x80000000`. The build and the display emulator need it |
| The service manual or schematics | GPIO numbers, I2C buses and chip names |
| A USB cable and a Linux PC with `picocom` | The first shell runs over USB |

Nokia's files are private. Never commit them or anything cut out of them.

## 4. Where things go

| Part | Where | What a port adds |
| --- | --- | --- |
| Loader | `linux/stage0/symbian-loader` | Your firmware in the check in `boot_app.cpp`, next to the existing one |
| Board | `linux/boot/<phone>.dts` | Memory, GPIOs, buses, chips and the display |
| Kernel | [linux](https://github.com/fluffleswaffles/linux) | New drivers. Board differences go into the device tree |
| Userspace | `linux/initramfs` | A keyboard layout and boot settings, if needed |
| Shell | yamashell or JigokuMaster's userland | Nothing, if the kernel uses the standard interfaces |

The device tree needs `compatible = "nokia,<phone>", "nokia,rapuyama"`. Some code runs only on `nokia,e6`, because its addresses come from the E6 firmware:

| Code | What it does |
| --- | --- |
| `arch/arm/mach-rapuyama/idle.c` | CPU sleep |
| `arch/arm/mach-rapuyama/secure_wdt.c` | The 240 second secure watchdog |
| `drivers/soc/rapuyama/mdi.c`, `sim_bridge.c` | Modem and SIM |
| `drivers/power/supply/bq2415x_energy.h` | Charging |

Don't just add your phone to these checks. Find the addresses in your firmware first, then test each one.

**About the loader.** e6bfix accepts only firmware 111.140.0058 today. `RB_ANY_FIRMWARE` builds it without the check. Use that only for the first tests on your own phone and never give that build to users.

## 5. First boot

Port in this order. Each step gives you a way to see the next one.

1. **Memory.** On the E6, RAM is 256 MB from `0x10000000`, but the modem firmware runs in the first 22 MB. Linux may only use RAM from `0x11600000`. Overwriting the modem resets the phone after a minute or two. Find both limits for your phone, then see [boot](../linux/boot/README.md) for the rest of the memory layout.
2. **Early log.** Linux writes its first messages to RAM at `0x1f000000` (`earlycon=ramcon,0x1f000000`). After a reset you can read them from Symbian and decode them with [`parse_klog.py`](../tools/parse_klog.py).
3. **Interrupts and timer.** They belong to the SoC, so they are probably the same.
4. **Watchdogs and PMIC.** Take the PMIC access from your own ROM. On the E6 one wrong write switches the phone off within 2 seconds.
5. **USB shell.** Plug the cable in before you start Linux, so Symbian leaves USB powered.

`n8-usb.dts` and `e7-usb.dts` in [`linux/boot`](../linux/boot/) are starting points for the N8 and E7. They turn the display, keyboard, touchscreen, watchdog bridge and charging off.

> [!NOTE]
> `main` no longer has the Symbian tools that read the early log (`ramread_app.cpp`) and the page tables (`ptdump`). Get them from the history with `git show 4cacf9a^:linux/stage0/symbian-loader/ramread_app.cpp` and `git show 4cacf9a^:driver/ptdump_app.cpp`.

### The first test

1. Charge the battery. Linux won't charge it yet.
2. Copy `Image` to `E:\Image` and your device tree to `E:\e6.dtb`. The loader always reads that name.
3. Connect USB in Nokia Suite mode. In mass storage mode the loader can't read `E:`.
4. Close other apps and start e6bfix.
5. On the PC, open the shell and save the output of `dmesg`:

   ```sh
   picocom -b 115200 /dev/ttyACM0
   ```

6. The phone resets within 240 seconds, because the secure watchdog isn't handled yet. Read the early log right after Symbian starts, before other apps reuse the RAM.

No shell on USB? Wait 5 minutes, then take the battery out. Read the early log anyway, it shows how far Linux got.

**Don't** mount, format or write any `mmcblk` device yet. One of them is the phone's internal memory.

## 6. The display on a phone with a GPU

Read the [display overview](videocore-display.md) first. The [link notes](videocore-link.md) have the wire format.

### What changes between phones

| Value | E6 | Likely to change? |
| --- | --- | --- |
| Host bus | `0x20025800`, DMA `0x20024800`, IRQ `0x92` | No, same SoC |
| Bus clock | Resource `0x18`, gate `0x20033190` bit 5 | No |
| VideoCore reset GPIO | 92 | Per board |
| Bus pins | GPIO `0x6a..0x79` and `0x7c..0x7e` | Per board |
| Regulators | `0x30`=9, `0x34`=2, `0x2f`=2, `0x2d`=4 | Per board |
| VideoCore firmware address | Loader A `0x8022d5e8`, loader B `0x8022f638`, main `0x80231688` | **Per firmware** |
| Panel ID | `01 8b 79` | **Per model, even per batch** |
| Panel settings | 640x480, porches 10/20/2 and 3/3/3, 20 MHz pixel clock | **Per panel** |
| Panel commands | Cold and warm power-up, refresh | **Per panel** |

Board values go into the device tree, as in `linux/boot/e6-vc.dts`. The panel values are still constants in `drivers/soc/rapuyama/videocore.c` (`VC_W`, `VC_H`, `DSPC_ID`, `dspc_config()` and the power-up functions). The second phone with a GPU should turn them into a table per panel. Don't copy the driver.

### Steps

1. **Get the VideoCore firmware.** The addresses in [`vc_extract.py`](../tools/vc_extract.py) are for the E6. In Ghidra, the entry of `unsigned_2727b1.dll` registers the images: address, size and trailer for each one.
2. **Ask the panel who it is.** Boot with `videocore.debug=2` and look for `VideoCore booted`, `panel status` and `panel id` in `dmesg`. This works before you see a picture.
3. **Record what Symbian sends.** [`vcemu`](../tools/vcemu/README.md) runs Nokia's own display code on your PC and logs every message. Its addresses are for the E6, so find yours in Ghidra. Feed it the values your real panel returned.
4. **Put the sequence into the driver.** Keep the bytes, the order and the delays exactly as recorded.
5. **Test** with `videocore.test_pattern=1`. You want `display up` in the log and color bars on the screen.

For a portrait screen, add `yamashell.size=360x640` to the boot arguments.

### What we learned the hard way

- **Copy, don't guess.** No "reasonable" change to the panel sequence ever fixed anything.
- **Wrong input gives a perfect copy of the wrong path.** Our first recording told the emulator the panel was already on. The result was a black screen.
- **A bad image answer is `1/1`.** The VideoCore accepts an image with `3/1`. It rejects loader B at a cold start on the E6, so use loader A there.
- **Every transfer ends with channel word 0.** Without it the VideoCore waits forever.
- **Answer every bulk request.** One unanswered request blocks all the ones after it.

## 7. The secure watchdog

The phone has three watchdogs. The first two are in the SoC and the PMIC. The third one lives in Nokia's secure firmware and resets the phone after 240 seconds.

On the E6, `e6.swd=1` turns on a bridge that calls the secure firmware in time. It depends on addresses, page tables and buffers of firmware 111.140.0058. For another firmware you have to find all of them again. Until then, every test ends after about 240 seconds.

## 8. After the first shell

A good order is input, display, memory card, watchdog, charging, Wi-Fi, sound, modem and camera. Chips can differ even when the SoC is the same, so check the schematics and read the chip's ID first.

## 9. Sending your port

Open a pull request with:

- the phone, its RM code and the firmware version
- your device tree and the values you found, with the ROM function each one came from
- the `dmesg` output of a working boot
- what works, what doesn't and what you didn't test
- the names of everyone whose work you used

Mark each value as **tested on the phone** or **from the ROM only**. Remove phone numbers, IMEI numbers and network names from logs.
