# Display

How Linux drives the Nokia E6's screen. The driver is `drivers/soc/rapuyama/videocore.c` in the [kernel](../linux/kernel/README.md).

The screen isn't connected to the main CPU. It belongs to a second chip, the Broadcom BCM2727 (VideoCore III), which runs Nokia's own firmware. Linux starts that firmware and then sends it pictures or drawing commands.

```text
/dev/dri/card0, /dev/fb0      pictures from the CPU, for the text console
/dev/vc-khrn                  GLES 2 commands, for yamashell and apps
/dev/vc-camera                camera and video, vc-camera.c
  |_ videocore.c
       |_ VCHI, messages to the firmware
            |_ ViSSI bus at 0x20025800, about 7 MB/s
                 |_ BCM2727
                      |_ the panel, 640x480
```

The bus is slow. A full picture from the CPU takes 90 ms, so everything that has to be fast is drawn on the VideoCore. See [graphics](wayland-gpu.md) for that part and [VideoCore link](videocore-link.md) for the messages.

## Start

1. Linux holds the VideoCore in reset, sets up the bus and lets it go (GPIO 92).
2. It sends the loader and the main firmware.
3. It opens the message services.
4. It switches the panel's power off and on, then sends the same setup commands as Symbian.
5. The first picture is sent and the display is switched on.

The panel has to be started from cold. Symbian's quick path leaves the screen black here, because nothing drives the panel after the VideoCore restarts.

`megabuild.sh` cuts the firmware out of your own ROM dump with [`tools/vc_extract.py`](../tools/vc_extract.py). It is Nokia's and not in this repository.

To check it, run `dmesg | grep -i videocore` and look for `display up, 640x480`.

## Screen off

One second after the panel goes to sleep, the VideoCore is suspended into its own memory, like in Symbian. Pictures and open apps stay there. The screen is back 0.55 seconds after a key press. [Battery and idle](phone-idle.md) has the numbers.

## Options

Add them to the boot options as `videocore.<name>=`. Those marked with * can also be changed while Linux runs, in `/sys/module/videocore/parameters/`.

| Option | Default | Meaning |
| --- | --- | --- |
| `dma` | `0`, `e6.dtb` uses `1` | Sends pictures with DMA instead of the CPU |
| `rgb565` | `0`, `e6.dtb` uses `1` | 16 bit pictures, half the data |
| `brightness`* | `63` | Brightness at the start, up to 255 |
| `cold` | `1` | Panel start: `1` cold, `0` warm |
| `park_ms`* | `1000` | Wait before the VideoCore is suspended, `0` is never |
| `lit_ms`* | `0` | Stops the bus clock while the picture doesn't change. `300` saved about 15 mA with the screen on. Nobody has checked it for flicker yet |
| `test_pattern` | `0` | Colour bars for 3 seconds at the start |
| `debug`* | `1` | Messages in the log. `2` shows all |

The rest are for experiments and described in the source. Two are known to be bad: `partial=1` breaks the picture and `off_ms` makes every wake slow.

## Traps

- With `dma=1`, a failed transfer stops the display link on purpose. Don't add a retry, because the VideoCore may already have half of the data.
- Never read the DMA counter (`+0x5c`) right after a reset. It rebooted the phone.
- There is a second level cache, an L220 at `0x20500000`. DMA needs it in the device tree, otherwise the picture is damaged.
- Don't suspend the VideoCore while the panel is lit. The panel loses power and the link breaks.
- Don't use `simplefb`. The panel only updates when the VideoCore is asked to, and the address once thought to be the framebuffer is the modem's firmware.

## Another phone

The panel commands depend on the phone, and copying them can damage a panel. [`tools/vcemu`](../tools/vcemu/README.md) runs your phone's own Symbian display code on a PC and logs what it sends. Give it the values your real panel answers. The wrong answer makes it record the wrong start sequence.
