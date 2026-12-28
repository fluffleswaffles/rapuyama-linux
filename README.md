# rapuyama-linux

<img src="docs/rapuyama-linux.png" alt="rapuyama-linux logo" width="200">

**A Linux bring-up for the RapuYama hardware platform replacing Symbian at runtime.**

[Website](https://fluffleswaffles.github.io/rapuyama-linux/) | [Install](https://fluffleswaffles.github.io/rapuyama-linux/install.html) | [Releases](https://github.com/fluffleswaffles/rapuyama-linux/releases) | [**Join us on Telegram!**](https://t.me/+6vKq4FpqX_JhYjk6)

---

## Supported devices

| Phone | Branch | Firmware | Maintainer | Status |
| --- | --- | --- | --- | --- |
| Nokia E6 (RM-609) | [`main`](https://github.com/fluffleswaffles/rapuyama-linux/tree/main) | 111.140.0058 only | [@fluffleswaffles](https://github.com/fluffleswaffles) | [Status page](https://fluffleswaffles.github.io/rapuyama-linux/phones/e6.html) |
| Nokia E5 (RM-632) | [`e5-port`](https://github.com/fluffleswaffles/rapuyama-linux/tree/e5-port) | 101.003 | [@Kapina-Dev](https://github.com/Kapina-Dev) | [Status page](https://fluffleswaffles.github.io/rapuyama-linux/phones/e5.html) |
| Nokia E5 (RM-632) | [`jm-e5-alt`](https://github.com/fluffleswaffles/rapuyama-linux/tree/jm-e5-alt) | 071.003 | [@JigokuMaster](https://github.com/JigokuMaster) | [Status page](https://fluffleswaffles.github.io/rapuyama-linux/phones/e5.html) |

Please check your version (dial `*#0000#` in Symbian) before trying rapuyama-linux. If your version doesn't match 111.140.0058, it'll fail to boot. Support for more FW versions is coming soon.

What works (E6):

| | |
| --- | --- |
| Works | Display and GLES 2, touchscreen, keyboard, power key, Wi-Fi, Bluetooth (pairing, music and files), camera (photos and video), sound and headphone jack, charging, sensors, vibration, memory card |
| Works with rough edges | Calls, SMS and mobile data, but the modem can still lose service |
| Missing | Calls over Bluetooth, WPA3 |

Linux runs from RAM. Everything will be gone after a reboot. An installed system is [planned](docs/full-install.md).

## Planned support

These phones have matching hardware:

- **Next:** Nokia E7
- **Later:** Nokia N8, C7, C6-01, X7, T7, 801T, 603, 700, 701, 808 PureView, 600, X5-01, C5-00 5MP (RM-745) and Vertu Constellation T

The [website](https://fluffleswaffles.github.io/rapuyama-linux/) also lists phones that are uncertain or unlikely. To start a port, read the [porting guide](docs/porting-guide.md) and say hi on Telegram first, so two people don't do the same work twice.

---

## How to build

```sh
git clone https://github.com/fluffleswaffles/rapuyama-linux.git
cd rapuyama-linux
git submodule update --init --depth 1 linux/kernel/linux linux/yamashell
./megabuild.sh
```

`megabuild.sh` builds the userspace, the Alpine root filesystem, the kernel and the device trees into `out/<date>-build_<n>/`. The first run downloads the Alpine packages. You need `arm-linux-gnu-gcc` 16, clang, LLVM, `wayland-scanner`, python3 and the usual kernel build tools.

> [!IMPORTANT]
> A fresh clone can't build a full image yet. These inputs are not in the repository:

| Input | Override | What it is |
| --- | --- | --- |
| `work/ghidra/kern/kern.bin` | `KERN_BIN=` | The kernel ROM of your own phone. The VideoCore firmware is cut out of it, see [ROM analysis](docs/rom-analysis.md) |
| `work/vcfs/vc/fs` | `VCFS=` | The camera files from the same firmware |
| `work/dl/busybox-armv5l` | `BUSYBOX=` | A static BusyBox |
| `work/blobs` | `BLOBS=` | Helper binaries. `audio_clock.ko` and `phonet-client` have no source yet |

If yamaCFW is checked out in `work/e6cfw`, the same run also builds `e6bfix.sis` and the firmware files to flash. The Symbian parts build in a container with the old GCCE toolchain, see [`Dockerfile`](Dockerfile).

## How it works

```text
Symbian starts the phone, the modem and the secure services
  |_ boot menu (yamaCFW) or the e6bfix app
       |_ loads E:\Image and E:\e6.dtb into one free block of RAM
       |_ turns the MMU and the caches off and jumps to Linux
            |_ Linux starts the VideoCore again with Nokia's firmware
            |_ Nokia's modem firmware continues in a sandboxed process
            |_ yamashell starts
```

- **No way back without a reboot.** Symbian is gone once Linux starts. Linux doesn't replace anything in the phone's internal memory, so the next boot can be Symbian again.
- **Display.** The BCM2727 VideoCore does the drawing. `libvcgl` gives Linux apps EGL and GLES 2 on it.
- **Modem.** Nokia's own modem firmware keeps running, but as a normal Linux process with a syscall filter.
- **Watchdogs.** Linux has to feed three of them. One lives in the secure firmware and used to reset the phone after 240 seconds.

Details: [boot](linux/boot/README.md), [display](docs/videocore-display.md), [modem](linux/isi-runtime/README.md).

## Repository map

| Path | Contents |
| --- | --- |
| [`megabuild.sh`](megabuild.sh) | Builds everything |
| [`linux/kernel/`](linux/kernel/) | Kernel config and the kernel submodule |
| [`linux/boot/`](linux/boot/) | Device trees and the jump from Symbian to Linux |
| [`linux/stage0/`](linux/stage0/) | The loader that runs in Symbian (e6bfix) |
| [`linux/initramfs/`](linux/initramfs/) | Init script, Alpine userspace and keyboard layout |
| [`linux/yamashell/`](https://github.com/fluffleswaffles/yamashell) | The shell, the system apps and libryui |
| [`linux/vc-khrn/`](linux/vc-khrn/) | `libvcgl`: EGL and GLES 2 on the VideoCore |
| [`linux/isi-runtime/`](linux/isi-runtime/) | Modem, calls, SMS, mobile data and audio |
| [`linux/wlan/`](linux/wlan/), [`linux/bluetooth/`](linux/bluetooth/) | Wi-Fi and Bluetooth tools |
| [`linux/charging/`](linux/charging/) | Charge controller and its calibration |
| [`driver/`](driver/) | Symbian import libraries and packaging files |
| [`symbian/`](symbian/) | Symbian source, for reference |
| [`tools/`](tools/) | Firmware, log and memory card tools |
| [`docs/`](docs/) | Hardware notes and guides |

## Custom firmware

[yamaCFW](https://github.com/fluffleswaffles/yamaCFW) is a CFW for the Nokia E6. It is required for the full installation. It adds:

- a boot menu that starts Linux or Symbian
- a clean handoff, with enough free RAM for Linux
- over-the-air updates for `Image`, `e6.dtb` and the loader
- a more lightweight Symbian installation

Flash it from the [install page](https://fluffleswaffles.github.io/rapuyama-linux/install.html) with any chromium-based browser. You need your own RM-609 firmware files, version 111.140.0058.

> [!WARNING]
> Flashing can go wrong and leave the phone unusable. A clean install erases drive C:. Save a backup first, charge the battery to at least half and don't unplug the cable until the phone restarts.

**Without the CFW** you can still try Linux on a hacked phone: copy `Image` and `e6.dtb` to `E:\`, install `e6bfix.sis` and start it. The steps are on the [E6 page](https://fluffleswaffles.github.io/rapuyama-linux/phones/e6.html). Starting this way fails more often, because Symbian may not have enough free RAM in one piece.

---

## Projects under the rapuyama-linux wing

| Repository | What it is |
| --- | --- |
| [linux](https://github.com/fluffleswaffles/linux) | The Linux kernel, with a branch for each phone |
| [yamashell](https://github.com/fluffleswaffles/yamashell) | The Wayland compositor, shell and system apps |
| [yamaCFW](https://github.com/fluffleswaffles/yamaCFW) | The CFW for E6 |
| [yamaflash](https://github.com/fluffleswaffles/yamaflash) | The web-based flashing tool, made possible by [privettoli](https://github.com/privettoli) |
| [YamaHodo](https://github.com/fluffleswaffles/YamaHodo) | An experimental NLoader exploit |
| [e5-rapuyama-linux-userland](https://github.com/JigokuMaster/e5-rapuyama-linux-userland) | JigokuMaster's userland for the E5 |

## Note to agents

If you are a coding agent, read [AGENTS.md](AGENTS.md) before you change anything. If you use one, make sure it did.

---

## More notes

- **Start here:** [porting guide](docs/porting-guide.md), [boot](linux/boot/README.md), [kernel](linux/kernel/README.md), [loader](linux/stage0/symbian-loader/README.md)
- **Hardware:** [memory map](docs/hw-memory-map.md), [ROM analysis](docs/rom-analysis.md), [E5 hardware map](docs/devices/e5-00/hw-map.md)
- **Display:** [VideoCore driver](docs/videocore-display.md), [VideoCore link](docs/videocore-link.md), [Wayland on the VideoCore](docs/wayland-gpu.md)
- **Modem and power:** [modem runtime](linux/isi-runtime/README.md), [charging](linux/charging/README.md), [battery and idle](docs/phone-idle.md), [Wi-Fi and Bluetooth](docs/wifi-bluetooth.md)
- **Tools:** [display emulator](tools/vcemu/README.md), [Symbian toolchain](tools/gcce/README.md)
- **Plans:** [full installation](docs/full-install.md), [future ideas](docs/future-ideas.md)

## Milestones

| Date | Milestone |
| --- | --- |
| 13.10.2026 | The kernel boots to userspace, with a shell over USB |
| 14.10.2026 | First picture on the E6's screen from Linux |
| 18.10.2026 | Wayland and the keyboard |
| 19.10.2026 | GLES 2 on the VideoCore and the touchscreen |
| 22.10.2026 | Memory card works and the 240 second reset is fixed |
| 25.10.2026 | yamashell joins the project |
| 26.10.2026 | 60 fps |
| 01.11.2026 | First call with sound |
| 12.11.2026 | Charging |
| 15.11.2026 | First Wi-Fi scan on the E5, by JigokuMaster |
| 19.11.2026 | Mobile data over 3G |
| 28.11.2026 | Linux starts from a boot menu in the custom firmware |
| 29.11.2026 | Sensors and over the air updates |
| 02.12.2026 | First photos |
| 25.12.2026 | Hardware video decoding, 720p at 30 fps |
| 28.12.2026 | Wi-Fi and Bluetooth on the E6 |

## License

[GPL-2.0-only](LICENSE), unless a file says otherwise. Submodules keep their own licenses. Nokia's firmware is not part of this repository. Never commit it.
