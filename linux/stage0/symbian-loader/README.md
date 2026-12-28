# e6bfix

The only boot app. It runs in Symbian, loads Linux into RAM and starts it. If your phone needs something else, extend e6bfix. Don't write another boot app.

It has two parts: an app (`boot_app.cpp`) and a kernel driver (`runblob_ldd.cpp`).

## What it does

1. Checks the firmware. Only 111.140.0058 is accepted.
2. Checks that `E:\Image` and `E:\e6.dtb` exist and fit.
3. Reads the IMEI and the Wi-Fi address from Symbian. The IMEI goes to the modem in Linux and is never logged.
4. Takes a free block of RAM.
5. Copies both files into the block and asks whether to start.
6. Closes the network connections, stores the time and jumps to Linux.

It writes `E:\boot.log` after every step.

## How it finds RAM

Linux needs one block without gaps, between `0x11600000` and `0x1a000000`. e6bfix tries 160 MB first and goes down to 32 MB. If nothing fits, it asks Symbian to move memory around and tries twice more. The rules are in `boot_alloc.h`.

If it still fails you get error -4. A freshly started phone with no apps open works best.

## Options

| Option | Who uses it | What it does |
| --- | --- | --- |
| `headless` | Scripts | No questions |
| `hold` | The yamaCFW boot menu | Takes only 32 MB, waits until Symbian has started the modem, then jumps on a signal |

## Files

| File | What it is |
| --- | --- |
| `boot_app.cpp` | The app |
| `boot_alloc.h` | Which RAM block to take |
| `factory_identity.h` | Reads the IMEI and the Wi-Fi address |
| `runblob_ldd.cpp`, `runblob.h` | The driver and its interface |
| `timer_capture.h` | Diagnostics, not part of a normal build |
| `build_app.sh` | Builds the `.sis` |
| [`../../boot/tramp_boot.S`](../../boot/tramp_boot.S) | The jump itself |

The driver still has test functions from the first weeks, such as `FbFill`, `Takeover` and `HookInstall`. e6bfix doesn't call them. Don't run them without reading the code, because some never return or write to unknown memory.

## Build

`megabuild.sh` builds e6bfix together with yamaCFW. To build it alone, inside the container from the [`Dockerfile`](../../../Dockerfile):

```sh
RB_DEFS=-DRB_IMAGE_BOOT ./build_app.sh e6bfix boot_app.cpp 0xe1000024
```

`-DRB_ANY_FIRMWARE` turns the firmware check off. It is only for the first tests of a port on your own phone. Never give that build to anyone.

## Adding a phone

1. Add the ROM's build time and size to the check in `boot_app.cpp`, next to the existing values. Keep the old ones working.
2. Check every fixed address in `runblob_ldd.cpp` against your firmware.
3. Find out which RAM the modem uses and change the limits in `boot_alloc.h` if they differ.
4. Test that the E6 still starts.
