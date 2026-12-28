# Graphics

GLES 2 and Wayland on the VideoCore. The [display doc](videocore-display.md) covers the driver below it.

| Part | What it is |
| --- | --- |
| `/dev/vc-khrn` | Passes drawing commands to the VideoCore. The interface is in [`vc-khrn.h`](../linux/vc-khrn/vc-khrn.h) |
| [`libvcgl`](../linux/vc-khrn) | EGL 1.4 and GLES 2. Also installed as `libEGL.so.1` and `libGLESv2.so.2` |
| [yamashell](https://github.com/fluffleswaffles/yamashell) | The Wayland compositor and shell |

## Two kinds of apps

- **Apps that use GLES 2** draw on the VideoCore. Only commands cross the bus, so they can reach 60 fps. All our system apps and alacritty work this way.
- **Apps that draw with the CPU** (`wl_shm`) also run, but their pixels have to cross the slow bus. A full window takes about 90 ms, a small change is fast.

Start a program from a shell like this:

```sh
XDG_RUNTIME_DIR=/run/user/0 WAYLAND_DISPLAY=wayland-vc alacritty
```

## Writing fast apps

- Draw only when something changed.
- Avoid large see-through areas. The VideoCore is limited by how many pixels it has to fill.
- Clear with `glClear` and a scissor instead of drawing a big rectangle.
- Don't put `if (uniform)` branches into shaders. The VideoCore runs every branch. libvcgl makes a separate shader for each value of a single `uniform int`, but it can't help with more.
- Free your GL objects before you exit. A killed app leaves its memory on the VideoCore until the next boot.

For normal apps use [`libryui.h`](https://github.com/fluffleswaffles/yamashell/blob/ryui-lib/docs/libryui.h), which does all of this for you.

## How a picture gets on the screen

A window has three buffers on the VideoCore. The app draws into one of them. `eglSwapBuffers` hands it to yamashell through the `e6_vc_image` protocol. yamashell then draws it as a texture. No pixels are copied by the CPU. yamashell itself also uses three buffers, so it never draws into the one on the screen.

## Limits

- Colours are RGB565 and there is no depth or stencil buffer.
- VideoCore memory is small and every open window uses some. Apps built with libryui free theirs while they are in the background.
- No dmabuf, no Xwayland and only one screen.

## Debugging

| Variable | What it does |
| --- | --- |
| `VCGL_PROFILE=1` | Prints how long each step of a frame takes |
| `VCGL_CHECK=1` | Asks the VideoCore for errors. The answers aren't always right |
| `VCGL_SYNC=1` | Finishes each frame before the app continues |
| `VCGL_FLUSH_WAIT=1` | Apps wait until their frame is drawn |
| `VCGL_NOSPEC=1` | Turns the separate shaders off |

yamashell writes its frame and upload counters to `/run/user/0/yamashell.stats` once a second.

`MOCK=1 linux/vc-khrn/build.sh <out dir>` builds a library that checks every message without a phone. For the protocol itself, read `khrn.c`, `egl.c` and `gles2.c`. It is close to the Raspberry Pi's, but the numbers and arguments differ on the VideoCore III.
