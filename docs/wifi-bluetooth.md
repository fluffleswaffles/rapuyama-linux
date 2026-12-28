# Wi-Fi and Bluetooth

Both come from one TI WL1271 chip in the Nokia E6. Turn them on in Settings, in the shade or from a shell.

## What works

Tested on the Nokia E6 with firmware 111.140.0058.

| Feature | Status |
| --- | --- |
| Wi-Fi with WPA2 or without a password | Works. Some large downloads stalled on a phone hotspot, cause unknown |
| WPA3, WEP and company logins | Not supported |
| Bluetooth pairing | Works |
| Music on Bluetooth headphones | Works |
| Sending and receiving files | Works |
| Calls over Bluetooth | Not written yet |
| Headset buttons, Bluetooth keyboards | Not tested |
| Bluetooth Low Energy | Not supported |
| Battery use | Not measured |

Saved networks and pairings are kept in RAM, so a reboot deletes them unless the root filesystem is on the [memory card](../linux/boot/README.md#root-filesystem-on-the-memory-card).

## Commands

```sh
wlan on
wlan scan
wlan join 1        # number from the scan, or a name
wlan list
wlan forget 1
wlan status
wlan off

bt on
bluetoothctl       # pair and connect
bt status
bt off
```

`wlan on` and `bt on` wait for the modem first, because it controls the chip's clock.

## How it works

| Part | Wi-Fi | Bluetooth |
| --- | --- | --- |
| Connection | SPI 2 at `0x20020600`, 6 MHz | UART at `0x20025a00` |
| Kernel driver | `wl12xx` with `spi-rapuyama.c` | `hci_nokia` with `rapuyama_uart.c` |
| Pins | 100 power, 73 interrupt | 54 reset, 53 and 56 wakeup |
| Chip firmware | `wl127x-fw-5-*` | `TIInit_7.2.31.bts` |
| Userspace | `wpa_supplicant`, `udhcpc` | BlueZ, `obexd`, `bt-audio` |
| Our files | [`linux/wlan/`](../linux/wlan) | [`linux/bluetooth/`](../linux/bluetooth) |
| State | `/run/wlan/state` | `/run/bt/state` |

- **Clock:** the chip needs a 38.4 MHz clock that only the modem's DSP can switch on. `modem-clock wlan on` and `modem-clock bt on` ask for it. Without it the Wi-Fi firmware loads but never starts.
- **Address:** e6bfix reads the phone's own Wi-Fi address in Symbian and passes it on as `e6.wlanmac=`.
- **Internet:** Wi-Fi is preferred over mobile data. When it disconnects, the DNS servers from mobile data come back.
- **Sound:** `bt-audio` sends the phone's 48 kHz sound to the headphones as SBC. Ringtones and alarms always use the phone's speaker.
- **Files:** `obexd` can only store files in `Downloads`. Settings accepts them only while the Bluetooth page is open and asks about each one.

## Traps

- Keep SPI at 6 MHz. Writes were damaged from 9.6 MHz up.
- UART register `0x3c` is the receive timeout. With 0 the phone never sees a reply.
- Don't ask our modem runtime for the Wi-Fi address (resource `0x1b`, message `0x23`). It crashes the runtime.
- The radio settings file `wl127x-nvs.bin` is TI's generic one, not Nokia's. No difference was measured on the E6.

## Other phones

Check the chip, pins and clock request in your phone's own firmware first. The chip's settings go into the device tree. The clock request is in `linux/isi-runtime/runtime.c`, look for `radio_clock`.
