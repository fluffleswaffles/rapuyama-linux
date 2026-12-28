# Linux side

Everything that runs after Symbian hands the phone over, plus the loader that does the handover.

| Path | What it is |
| --- | --- |
| [`stage0/`](stage0/symbian-loader/README.md) | e6bfix, the boot app that runs in Symbian |
| [`boot/`](boot/README.md) | Device trees, the jump to Linux, memory layout and boot options |
| [`kernel/`](kernel/README.md) | Kernel config and the kernel submodule |
| `initramfs/` | `init.sh`, the Alpine userspace, the sysroot for building and the E6 keyboard layout |
| [`yamashell/`](https://github.com/fluffleswaffles/yamashell) | The shell, the system apps and libryui |
| [`vc-khrn/`](../docs/videocore-display.md) | `libvcgl`: EGL and GLES 2 on the VideoCore |
| [`isi-runtime/`](isi-runtime/README.md) | Modem, calls, SMS, mobile data and audio |
| [`wlan/`](../docs/wifi-bluetooth.md) | The `wlan` command and a small `wpa_supplicant` |
| [`bluetooth/`](../docs/wifi-bluetooth.md) | The `bt` command, BlueZ and sound over Bluetooth |
| [`charging/`](charging/README.md) | Charge controller and its calibration |

[`megabuild.sh`](../megabuild.sh) builds all of it.
