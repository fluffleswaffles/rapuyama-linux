# Linux on the Nokia E5-00

This is a branch of rapuyama-linux (`e5-port`): Linux for the Nokia E5-00 (RM-632, firmware 071.003, Symbian 9.3), on the phone's own screen and keyboard. The original E6 project README is [README.md](../README.md).

LinuxE5 starts from Symbian like an app and hands the phone over to Linux. Linux runs from RAM. The phone's internal memory is never written, and `reboot` goes back to Symbian. The userland (launcher, task manager, terminal and your settings) lives in a folder on the FAT32 memory card.

**About this branch.** It is mostly built on the work of Kapina-Dev's `e5-port` branch: the kernel, drivers, device tree, loader ideas and initramfs scripts come from there, with the changes described below on top. My own contribution so far is watchdog support for firmware 071.003, plus the card session, the WLAN power save switch and the softkey change. Credit for the port itself goes to Kapina-Dev.

**Status: alpha.** A phone with a shell on the screen and the hardware keyboard, WLAN, USB networking, battery level, screen and power management, and a launcher session started from the card. No calls, no charging under Linux, no sound (see [What doesn't work](#what-doesnt-work)).

## You need

- A **Nokia E5-00 with firmware 071.003** (check with `*#0000#`).
- A **FAT32 microSD card**. The E5 has no E: drive without one, and LinuxE5 loads Linux from it.
- A **charged battery**. Linux doesn't charge it (charge in Symbian).

## Install

1. Charge the phone in Symbian.
2. Copy `Image` and `e5.dtb` to the root of the memory card (E:\), and the userland folder `e5linux-userland` next to them (see [The card session](#the-card-session)). Use a card reader or USB mass storage.
3. Install `LinuxE5.sis` (open it from the card in the file manager). When the installer asks where, choose the **phone memory (C:)**, not the memory card.
4. Start **LinuxE5** from the menu. The first start copies the WLAN firmware and the phone's MAC address out of its own ROM into `E:\linux\`. LinuxE5 waits 5 s, then Linux boots.
5. Linux starts the session from `e5linux-userland` on the card. If that folder can't be used, you get a shell on the screen instead.

**Update**: copy the new `Image` and `e5.dtb` over the old ones. Reinstall `LinuxE5.sis` only when it changed.

**Uninstall**: remove LinuxE5 in Symbian, then delete `Image`, `e5.dtb`, `e5linux-userland` and the `E:\linux\` folder from the card.

## The card session

The device tree's boot arguments carry `e5.dir=e5linux-userland`: the name of the folder on the card that holds the userland. At boot, `init.sh` runs `ui_session`:

1. waits for the WLAN file copy (the firmware and MAC from `E:\linux\`),
2. mounts the card and binds it to `/card`, and the `e5.dir` folder to `/sd`,
3. runs `system/session/start-session.sh` from that folder, which starts the task daemon and the launcher.

If the folder or the script is missing, or the session can't start, `init.sh` falls back to the shell on tty1.

```
E:\                          the card, /card in Linux
  Image, e5.dtb              loaded by LinuxE5
  linux\                     WLAN firmware and MAC, copied by LinuxE5
  e5linux-userland\                   /sd in Linux (e5.dir)
    system\session\start-session.sh
    data\                    your settings and the saved network
```

User settings are kept on the card, so they survive a reboot. Everything else in Linux is in RAM.

## Userland

The launcher, task manager, terminal and the session scripts live in their own repository, which is included in this one as a submodule at `linux/e5-rapuyama-linux-userland` (the folder that is copied to the card as `e5linux-userland`).

Details of the launcher, task manager and terminal: [userland README](linux/e5-rapuyama-linux-userland/README.md).

## What works

| | |
| --- | --- |
| Screen | 320x240 console (framebuffer, or DRM/KMS with fbdev emulation, see [Build](#build)), brightness control, switches off after 60 s without a key press (any key wakes it, the red end key toggles it) |
| Keyboard | All keys, with layers for the printed symbols (sym) and everything else (fn, with an on-screen picture), see [Keyboard](#keyboard). Keyboard light |
| WLAN | WPA/WPA2 and DHCP. The phone's own MAC address. Power save is off by default and can be switched, see [WLAN](#wlan) |
| Session | Launcher and task manager started from the card, settings kept on the card |
| Packages | Alpine's `apk` (armhf), into RAM |
| USB | Serial shell and USB ethernet to a PC |
| Battery | Level (Symbian's battery table, with the drop under load), voltage, current, temperature. Clean power-off when it runs low |
| Memory | 128 MB of compressed RAM swap (zram, lzo-rle), set up by `init.sh`. No swap on the card |
| Memory card | Read and write with DMA |

## What doesn't work

- **Charging** under Linux. With the cable in, the battery reads "Not charging" and keeps draining. Charge in Symbian, then start Linux.
- **Calls, SMS**, **mobile data**, **sound**, **camera**, **Bluetooth**, **suspend**.
- **The real clock.** There is no RTC: the time is wrong until you set it. `wifi` no longer sets it over NTP (that made every connect slow), and TLS (so `apk`) fails until the clock is right. Set it by hand, for example `date -s` or BusyBox `ntpd -qn -p <server>`.
- **Saving anything outside the card.** Only what is under `/sd` (`e5linux-userland`) is kept.

## Using it

| Command | What |
| --- | --- |
| `wifi scan`, then `wifi 2 'password'` | List the networks in range, connect to number 2 and save it. Or `wifi 'name' 'password'`. `wifi` = status (radio and power save state), `wifi off` / `wifi on`, `wifi forget` |
| `wifi powersave on` / `off` | WLAN power save. Off by default, and "off" is remembered. "on" works without a saved network |
| `apk add <package>` | Install from Alpine (needs `wifi` first, and a correct clock) |
| `mntsd`, `umntsd` | Mount the card (it prefers the card that has `/e5linux-userland`) on `/sd` and `/card`, unmount both |
| `brightness`, `brightness 40%`, `brightness up` | Screen brightness |
| `blank 5`, `blank off` | Screen-off delay in minutes |
| `cat /sys/class/power_supply/battery/capacity` | Battery %. Also `voltage_now`, `current_now` (uA, negative = discharging), `temp`, `status` |
| `echo 0 > /sys/class/backlight/gazoo-pwm0/brightness` | Keyboard light off (127 = full) |
| `dmesg` | Kernel log |
| `reboot`, `poweroff` | Back to Symbian, phone off |

### Keyboard

Two layers on top of the printed letters:

- **sym** (bottom row, third key): the second symbol printed on each key (digits, `" ( ) * + = # - ' ; : / !`). Hold it, or tap it once for the next key. Mail locks it in the console.
- **fn** (bottom left, arrow): everything not printed, for **one** key. Tapping fn shows a picture of this layer on the bottom half of the screen until the next key; fn again closes it.

| Keys | With fn |
| --- | --- |
| Q W E R T Y U I O P | F1 ... F10 |
| A S D F G H J K L, backspace | `& $ % ^ _ < > [ ]`, Delete |
| Z X C V B N | `` ~ ` \ | { } `` |
| `,` `.` | F11, F12 |
| Navi up, down, left, right | Page Up, Page Down, Home, End |

Front keys: left soft key = Meta, right soft key = Esc, Home = Alt (for the next key), call key = Tab, red end key = screen off/on.

**Softkeys.** They follow the S60 convention: the left softkey is "options/select" and the right one is "back/cancel". In the device tree (`rapuyama-e5`):

| Key | Matrix | Code |
| --- | --- | --- |
| Left softkey | r5c2 | `KEY_LEFTMETA` (125) |
| Right softkey | r5c4 | `KEY_ESC` (1) |

`KEY_ESC` on the right softkey gives programs a natural "back" key: console programs and the console keymap get a real Escape, and the launcher and task list can use it to go back or minimize. `KEY_LEFTMETA` doesn't clash with any character key in the console keymap, so launchers can bind it to the options menu. No other keys changed.

### WLAN

`wifi scan` lists the networks in range, strongest first. `wifi <number> 'password'` (or `wifi 'name' 'password'`) saves the network and connects: `wpa_supplicant`, then DHCP. The number takes the name exactly as scanned, so names with characters the keyboard can't type work too.

During a card session the network and the settings are kept in `/sd/data`, so they come back at the next boot. When no card session is running they are in `/etc` (RAM). The saved network is also read from `/etc` when `/sd/data` has none.

WLAN needs LinuxE5 to have run once with the memory card in: it copies the firmware and the MAC address (`E:\linux\e5-wlan-mac`) from the phone's ROM, and Linux loads them at boot. No Nokia files are in this repository.

**Power save.** `wifi powersave off` is the default. On this phone it costs a lot of battery: in idle logs with Wi-Fi connected, the current was about 52 mA with power save on and about 226-230 mA with it off (Wi-Fi off: about 44 mA). The reason it is off by default: the WL1251 missed about 11 beacons a minute with power save on, and the link dropped once. If your access point is fine with it, `wifi powersave on` saves most of that.

### USB network and serial shell

Plug the USB cable in before starting LinuxE5 (so Symbian leaves the USB block powered). The PC sees a serial port (e.g. `picocom /dev/ttyACM0`, then Enter) and a network interface. The phone asks for an address on `usb0` by DHCP; on the PC, make the new `enx02e500000001` interface a NetworkManager shared connection:

```sh
nmcli connection add type ethernet ifname enx02e500000001 con-name e5-usb ipv4.method shared ipv6.method ignore
```

The phone then gets an address in `10.42.0.0/24`, and the PC is `10.42.0.1`.

## Troubleshooting

| Problem | Fix |
| --- | --- |
| The installer refuses `LinuxE5.sis` (certificate or capability error) | The Install Server patch is not active. After a battery pull or reset, open RomPatcher+ and check that it is applied |
| "No memory card (E:)." | Put a card in. LinuxE5 needs it |
| "E:\Image missing." / "E:\e5.dtb missing." | Copy the files to the root of the card (not into a folder) |
| A shell on the screen instead of the launcher | The session couldn't start: check that `e5linux-userland\system\session\start-session.sh` exists on the card and that the card is FAT32. `dmesg` and the init log show why |
| `wifi` says "no wlan0" | Start LinuxE5 once with the card in, it copies the WLAN firmware to `E:\linux\` (`dmesg \| grep wlan` shows why) |
| `apk` fails with a TLS or certificate error | The clock is wrong: set it by hand (see [What doesn't work](#what-doesnt-work)) |
| The network's name can't be typed (e.g. `’`) | `wifi scan`, then `wifi <number> 'password'` |
| The screen is black but the phone is on | The screen is off: press any key |
| The battery drains fast | Check `wifi` for the power save state, and `current_now` |

## Build

Kernel, device tree and initramfs are built by `linux/kernel/build-e5.mk`. The file isn't called `Makefile`, so pass it with `-f`:

```sh
cd linux/kernel
make -f build-e5.mk help             # targets and variables
make -f build-e5.mk vars             # what the Makefile decided: compiler, paths, ...
make -f build-e5.mk                  # kernel Image + e5.dtb
```

Two switches change the kernel:

```sh
make -f build-e5.mk KOUT=$PWD/build-e5-slim                          # SLIM=1 is the default
make -f build-e5.mk KOUT=$PWD/build-e5-kms KMS=1 KMS_DRIVER=<NAME>   # DRM/KMS display
```

| Switch | What |
| --- | --- |
| `SLIM=1` (default) / `0` | `1` drops what the E5 can't use from `e6.config` (Raspberry Pi and ARMv7 parts, E6 drivers, USB host, Ethernet, Bluetooth, media, NFS, debug extras, zswap, memcg, btrfs, zram writeback) and adds what the userland needs: tun, policy routing and nftables (Tailscale), ext4, loop, zram with lzo-rle, MGLRU and PSI. The log buffer shrinks to 128 KB. `0` builds the full `e6.config` |
| `KMS=1` | Display through DRM/KMS with fbdev emulation (fbcon and `/dev/fb0` stay) instead of the E5 framebuffer driver. Both drive the same panel, so only one is built. Needs `KMS_DRIVER=<Kconfig name without CONFIG_>`, and the dtb that goes with it (`DTS=...`). A driver that needs CMA: `KCFG_ENABLE_EXTRA="CMA DMA_CMA"`. The build warns about every requested option that did not stay on |

The result is in `build-e5/` (change it with `KOUT=`): `arch/arm/boot/Image`, `e5.dtb` and `initramfs.list`.

### Requirements

- the kernel tree in `linux/kernel/linux` and the base config `linux/kernel/e6.config`;
- an ARM cross compiler. Taken from `CROSS_COMPILE=` if given, otherwise the first of `arm-linux-gnu-`, `arm-linux-gnueabi-`, `arm-none-eabi-`, `arm-linux-gnueabihf-` found in `PATH`. The kernel needs no libc;
- `dtc`, `python3` and `curl`. The initramfs is built into the kernel from `initramfs.list`, so no separate `cpio` step is needed;
- network access on the first build: a static BusyBox (`work/dl/busybox-armv5l`, downloaded if missing) and the Alpine packages for the initramfs (`wpa_supplicant`, `iw`, `apk-tools`, ...) via `apk.static`, cached in `work/dl`. `OFFLINE=1` builds from that cache without network;
- optional: `clang` for `e5-keyd` (the fn key picture and the end key's screen toggle). With `KEYD=auto` (default) it is built only when `clang` is installed, and it needs an ARM linker (`$(CROSS_COMPILE)ld` or `ld.lld`, or `KEYD_LD=`). `KEYD=0` leaves it out.

### Targets

| Target | What |
| --- | --- |
| `all` (default) | Kernel `Image` and `e5.dtb` |
| `kernel`, `dtb` | One of them |
| `rootfs` | Only the Alpine userspace tree (`work/rootfs-e5-simple`, pruned by `tools/prune_rootfs.py`) |
| `initramfs-list` | Only `build-e5/initramfs.list` |
| `keyd`, `busybox` | `e5-keyd`, the BusyBox download |
| `config`, `menuconfig` | Redo `.config` from `e6.config` plus the options below, or edit it |
| `clean`, `clean-rootfs`, `clean-sysroot`, `distclean` | Remove build output, the rootfs, the `e5-keyd` sysroot, everything |

### Settings

Every setting is `?=`: it can come from the command line (`make -f build-e5.mk CROSS_COMPILE=arm-none-eabi-`), the environment, or an untracked `linux/kernel/local.mk` next to the Makefile (read first, so plain `VAR = value` in it wins). Lists have an `*_EXTRA` twin, so you add instead of copying the default.

| Variable | What |
| --- | --- |
| `CROSS_COMPILE`, `DTC`, `PYTHON`, `JOBS` | Toolchain and parallel jobs (default: `nproc`) |
| `KSRC`, `KOUT`, `DTS`, `KCONFIG_BASE`, `WORK`, `DL`, `ROOTFS`, `BUSYBOX` | Paths |
| `KCFG_ENABLE_EXTRA`, `KCFG_DISABLE_EXTRA`, `KCFG_RAW` | Kernel options on top of the defaults: names for `scripts/config` (`FOO`), or raw arguments (`--set-val HZ 250`) |
| `E5_WLAN_FW` | Directory with `ti-connectivity/wl1251-fw.bin` and `wl1251-nvs.bin`, built into the Image when both exist (default `~/e5/wlan/fw`, not in the repo). Without them the kernel still boots, and `init.sh` binds the WLAN later with the files LinuxE5 copied out of the ROM |
| `ALPINE_PKGS`, `ALPINE_REL`, `ALPINE_MIRROR`, `PRUNE` | Userspace packages, release (default `v3.24`), mirror, pruning of the tree |
| `APK`, `APK_USERMODE`, `APK_FLAGS`, `APK_FLAGS_EXTRA`, `OFFLINE` | `apk` binary and flags (`--usermode` is used automatically when not root), offline mode |
| `INITRAMFS_FILES_EXTRA`, `INITRAMFS_DIRS_EXTRA`, `INITRAMFS_APPEND`, `INIT_SH`, `KMAP`, `XKB` | Extra initramfs files as `dest\|source\|mode`, a ready list fragment, or other init and keymap files |
| `KEYD`, `KEYD_TEST` | Build `e5-keyd` (`auto`, `1`, `0`), and run its host tests first |

Examples:

```sh
make -f build-e5.mk CROSS_COMPILE=arm-linux-gnueabi- -j8
make -f build-e5.mk ALPINE_PKGS="musl busybox nano" PRUNE=no rootfs
make -f build-e5.mk OFFLINE=1
```

### Kernel options

With the default switches, on top of `e6.config` the build turns off `DRM` (unless `KMS=1`), `SOUND`, `RAPUYAMA_MODEM`, `FB_RAPUYAMA`, `FB_SIMPLE`, `USB_G_SERIAL`, `USB_ETH`, `BRCMUTIL`, `BRCMFMAC` and `ZD1211RW`, and turns on:

- the framebuffer console with the E5 framebuffer (`FB`, `FB_DEVICE`, `FB_RAPUYAMA_E5`, `FRAMEBUFFER_CONSOLE`; `KMS=1` swaps the framebuffer driver for DRM) and the console fonts (`FONTS` and the 4x6 to 10x18 sizes),
- the keypad (`INPUT_KEYBOARD`, `KEYBOARD_RAPUYAMA_E5`),
- `USB_CDC_COMPOSITE`,
- the WL1251 on its SPI bus (`WLAN`, `WLAN_VENDOR_TI`, `WL1251`, `WL1251_SPI`, `SPI_RAPUYAMA_E5`),
- the keyboard light (`BACKLIGHT_CLASS_DEVICE`, `BACKLIGHT_RAPUYAMA_E5`),
- the DMA controller (`DMADEVICES`, `RAPUYAMA_GDMA`).

### Initramfs

`initramfs.list` is generated from `INITRAMFS_FILES`: BusyBox and `init.sh` from `linux/initramfs`, the helper scripts (`e6sh`, `keyscan`, `e5-dhcp`, `brightness`, `blank`, `sdtools.sh`, `e5-welcome`, `e5.kmap`, `e5.xkb`), the pruned Alpine tree (`lib usr sbin etc/apk etc/ssl`, without Alpine's own BusyBox applets), `wifi` (`e5-wifi.sh`) and `e5-keyd`. The kernel embeds the list through `INITRAMFS_SOURCE`.

### Loader (LinuxE5)

LinuxE5 is a Symbian app plus a kernel driver (LDD), built with the Symbian build system (SBS) against the PDK 2.0.3 libraries and headers. It loads `E:\Image` and `E:\e5.dtb` into RAM and hands off. The build rules for the loader are not part of `build-e5.mk`.

### Boot a development build

Copy `Image` and `e5.dtb` to `E:\`, install the loader's `.sis` to C: and start it, as in [Install](#install). The RAM log at `0x1f000000` survives a warm reset: after a crash, run the RAM log reader (`e5logs`) before taking the battery out, then read `E:\klog.bin` with `tools/parse_klog.py`.

## How it works

The E5 has the same RapuYama SoC as the E6. It differs in the timer, display, keyboard, WLAN and secure-watchdog details, so it gets its own loader build, device tree and drivers. The hardware facts and on-device measurements are in [docs/devices/e5-00/hw-map.md](docs/devices/e5-00/hw-map.md).

| Part | How |
| --- | --- |
| Boot | LinuxE5 loads `E:\Image` + `E:\e5.dtb` into RAM and hands off. The RAM log at `0x1f000000` survives a warm reset |
| Session | `e5.dir=<folder>` in the boot arguments (`linux/boot/e5.dts`) names the userland folder on the card. `init.sh` binds the card to `/card` and the folder to `/sd` and runs `system/session/start-session.sh` there, with the tty1 shell as the fallback |
| System tick | IRQ 35, 1 kHz (`timer-rapuyama-e5.c`) |
| CPU idle | `e6.idle=1`: Symbian's shallow WFI between interrupts (`mach-rapuyama/idle.c`) |
| Watchdogs | SoC/PMIC watchdog with the E6 driver; PA_SWD secure watchdog via the bridge's `nokia,e5` entry (`e6.swd=1`) |
| Display | 320x240 console on the phone's screen (E5 framebuffer driver, or a DRM/KMS driver with `KMS=1`), brightness control, panel sleep on console blank, an overlay for the bottom half (used by `e5-keyd` for the fn picture) |
| Keyboard | Polled 8x8 matrix (`rapuyama-e5-keypad.c`). The layers come from one table (`tools/e5_keys.py`) through `e5-kmap.py` and `e5-xkb.py` (`linux/initramfs/e5.kmap`, `e5.xkb`). `e5-keyd` draws the fn picture and toggles the screen on the end key |
| End key | `KEY_POWER` from the Gazoo PMIC latch, polled every 150 ms (`rapuyama_wdt.c`, `nokia,power-key`) |
| Keyboard light | Gazoo PMIC PWM 0, `/sys/class/backlight/gazoo-pwm0` (0..127) |
| microSD | MMC controller `0x20032800`, IRQ 173, DMA through the general DMA controller (`rapuyama-gdma.c`) |
| WLAN | TI WL1251 on SPI 2 (`spi-rapuyama.c`), firmware and MAC from `E:\linux\`, power save off by default (`wifi powersave`) |
| Battery | Gazoo ADC with the E5's own calibration (`rapuyama-battery.c`). Capacity from Symbian's battery table, using the voltage plus the drop under load (current x 140 mOhm). `current_now` (5 s average) from the Gazoo current meter. Power-off when the average stays below 3.3 V (Symbian's limit) |
| USB | CDC composite: serial shell plus CDC ECM `usb0` |
| Swap | `init.sh` sets up a 128 MB zram device (priority 100). If a `/swapfile` exists in the root filesystem it is added too (priority 10, used after zram is full); on the card session there is none, because the root is RAM and `/sd` is FAT32 |

### Files

| Path | What |
| --- | --- |
| `linux/boot/e5.dts` | Device tree, self-contained (does not include `e6.dts`). The bootargs are documented in it |
| `linux/kernel/build-e5.mk` | Kernel + dtb + initramfs list |
| `linux/kernel/e6.config` | Base kernel configuration |
| `linux/initramfs/init.sh` | Shared with the E6; the E5 parts are keyed on `nokia,e5` in the dtb. `ui_session` starts the card session |
| `linux/initramfs/e5-wifi.sh`, `e5-dhcp.sh`, `e5-brightness.sh`, `e5-blank.sh`, `sdtools.sh`, `e5-welcome` | The `wifi`, DHCP, `brightness`, `blank`, `mntsd`/`umntsd` commands and welcome text |
| `linux/initramfs/e5.kmap`, `e5.xkb`, `keyscan.sh`, `e6sh.sh`, `init.S` | Keymaps, key scanner, the shell wrapper, the fallback `/sbin/init` |
| `linux/initramfs/e5-keyd/` | `e5-keyd` (static C, host tests in `test_core.c`) |
| `tools/prune_rootfs.py` | Prunes the Alpine tree to what the programs load |
| `tools/e5_keys.py`, `e5-kmap.py`, `e5-xkb.py`, `test_e5_keymaps.py` | Keyboard table, keymap generators, tests |
| `tools/parse_isah.py`, `parse_klog.py`, `dram_dump_isasw.py` | Handoff block decoder, RAM log reader, ISASW dump helper |

Kernel (`linux/kernel/linux`):

| File | What |
| --- | --- |
| `drivers/clocksource/timer-rapuyama-e5.c` | System tick |
| `drivers/video/fbdev/rapuyama-e5-fb.c` | Framebuffer |
| `drivers/input/keyboard/rapuyama-e5-keypad.c` | Keyboard matrix |
| `drivers/video/backlight/rapuyama-e5-bl.c` | Keyboard light |
| `drivers/dma/rapuyama-gdma.c` | General DMA controller |
| `drivers/spi/spi-rapuyama.c` | SPI 2 for the WL1251 |
| `drivers/power/supply/rapuyama-battery.c` | E5 battery entry |
| `drivers/watchdog/rapuyama_wdt.c` | `rapuyama_pmic_update()` for the light and battery, the end key |
| `arch/arm/mach-rapuyama/secure_wdt.c`, `idle.c` | PA_SWD bridge E5 entry, shallow WFI idle |
