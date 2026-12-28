# Boot

How the Nokia E6 gets from Symbian to Linux, and how to see what went wrong when it doesn't.

## Start Linux

1. Build with [`megabuild.sh`](../../megabuild.sh) or download a [release](https://github.com/fluffleswaffles/rapuyama-linux/releases).
2. Copy `Image` to `E:\Image` and `e6.dtb` to `E:\e6.dtb`.
3. With yamaCFW, pick Linux in the boot menu. Without it, install `e6bfix.sis` and start e6bfix.

To go back to Symbian, reboot from the power menu or type `reboot` in a shell.

For a shell on your PC, plug the USB cable in before you start Linux, so Symbian leaves USB powered:

```sh
picocom -b 115200 /dev/ttyACM0
```

## What happens

1. [e6bfix](../stage0/symbian-loader/README.md) takes a free block of RAM and copies both files into it.
2. It writes the clock, the time zone and the Wi-Fi address into the device tree. Linux can't read them by itself.
3. `tramp_boot.S` turns the interrupts, the caches and the MMU off, then jumps to the kernel. Symbian is gone from here.
4. The kernel starts. `init.sh` starts charging, the modem and yamashell.

`tramp_boot.S` also clears two CPU bits that Symbian leaves set, FA (bit 29) and TR (bit 28). Without that the first interrupt never returns.

## Memory

| Address | What is there |
| --- | --- |
| `0x10000000` to `0x115fffff` | Symbian's page tables and the running modem firmware. **Never use it for Linux** |
| From `0x11600000` | Linux |
| Block start | The RAM e6bfix got from Symbian, between `0x11600000` and `0x1a000000` |
| Block + `0x8000` | The kernel |
| Block + `0x1ff0000` | The device tree. The kernel has to end before it |
| `0x1f000000`, 1 MB | Early log and handover data |
| `0x1f8b0000`, 4.3 MB | Modem data |
| `0x1ffe0000`, 128 KB | Shared with the secure firmware |

The kernel runs right where it was loaded. `e6.lowmem=1` also gives Linux the RAM below the block, except the pages Symbian's kernel used, because the secure firmware still needs them. Linux gets about 190 MB in total.

The device tree reserves the last three areas. Something other than Linux can still write to the last two.

## Device trees

Each file includes the one above it and adds one thing. `megabuild.sh` builds the last two.

| File | Adds |
| --- | --- |
| `e6.dts` | The board: memory, clocks, buses, chips and sensors |
| `e6-usb.dts` | USB and the USB shell |
| `e6-vc.dts` | The display |
| `e6-vc-565.dts` | Faster display transfers, keyboard light, lock switch, torch and a root filesystem on the card |
| `e6-vc-565-gpu-dma-nohlt.dts` | yamashell from RAM, without the card |
| `e6-vc-565-gpu-dma-mdi.dts` | The modem. Built as `e6-mdi.dtb`, for when CPU sleep causes trouble |
| `e6-vc-565-gpu-dma-mdi-idle.dts` | CPU sleep. **Built as `e6.dtb`, the one to use** |

`n8-*.dts` and `e7-*.dts` are first tests for the N8 and E7, see the [porting guide](../../docs/porting-guide.md).

Each `bootargs` line replaces the one before it completely. When you change an option, check the file that is actually built.

## Boot options

| Option | What it does |
| --- | --- |
| `e6.swd=1` | Feeds the secure watchdog. Without it the phone resets after 240 seconds |
| `e6.lowmem=1` | Uses the RAM below the kernel too |
| `e6.idle=1`, `e6.idle=2` | CPU sleep. `2` also stops the system clocks and needs `e6.oneshot=1` |
| `e6.oneshot=1` | Timer interrupts only when they are needed |
| `e6.usbsh` | Normal start with a USB shell. Without it Linux only writes a log and reboots after 30 seconds |
| `e6.nogui` | A text console instead of yamashell |
| `e6.root=/dev/mmcblk0p2` | Root filesystem on the memory card |
| `e6.time=`, `e6.tz=`, `e6.wlanmac=` | Filled in by e6bfix. Keep the zeros in the source, e6bfix writes over them |
| `videocore.*` | See the [display doc](../../docs/videocore-display.md) |

## Root filesystem on the memory card

For developers. The card gets a FAT32 partition for Symbian and a btrfs partition for Linux, so files survive a reboot.

> [!WARNING]
> This erases the whole card.

1. Run `megabuild.sh`, then `tools/sdroot.sh /dev/sdX` with the card in your PC. Use the whole card, not a partition. The script asks you to type the device name before it writes.
2. Add `e6.root=/dev/mmcblk0p2` to the boot options of the device tree you use. The normal `e6.dtb` doesn't have it.
3. Start Linux. Check with `dmesg | grep e6:`.

If anything is wrong with the card, Linux starts from RAM as usual. Only btrfs is accepted, so Symbian's `E:` can't be used by mistake.

Run `tools/sdroot.sh <mount point>` after every new build. The card has its own copy of the system, and it has to match the kernel.

Symbian must be able to read the FAT32 partition. If it can't, it switches the card off and Linux won't find it.

## When it doesn't start

| What you see | What to do |
| --- | --- |
| e6bfix says "needs firmware 111.140.0058" | Your phone has another version. Don't remove the check, the addresses would be wrong |
| "no free ram block" or error -4 | Close apps and retry. If it keeps failing, reboot, wait a minute and try again. yamaCFW avoids this |
| "check E:\Image and E:\e6.dtb" | A file is missing, empty or too big. An interrupted copy also does this, so compare the sizes |
| The Symbian picture freezes and nothing else happens | Wait 5 minutes, then take the battery out |
| Black screen, but USB works | Save `dmesg` and look at the `videocore` lines |

Two logs help with a bug report:

- `E:\boot.log` from e6bfix, up to the jump
- the early log in RAM at `0x1f000000`, which survives a reset but not a power off

## Serial console

Only useful if USB never comes up. The Bluetooth UART (`0x20025a00`) has test pads on the N8 board: J6354 is the phone's output and J6355 its input. They haven't been found on the E6 board. The speed is 115200 8N1.

> [!WARNING]
> The pads use 1.8 V. A 3.3 V adapter can destroy them.
