# runblob loader

Kernel-side LDD that loads raw (non-E32) ARM code into executable kernel memory
and runs it. Started as milestone 0 (run `../blob.bin`), now it also holds the
trampoline tests, the fb/watchdog experiments and the zImage booter.

## Files
| File | Role |
|---|---|
| `runblob_ldd.cpp` | the driver, all the controls below |
| `runblob.h` | shared channel interface (`RRunBlob`) |
| `boot_app.cpp` | e6bfix: loads `E:\Image` + `E:\e6.dtb` and calls `Boot` |
| `boot_alloc.h` | e6bfix block policy (which RAM block Linux boots in), no Symbian calls |
| `test_boot_alloc.cpp` / `test_boot_alloc.sh` | host test of that policy with a fake allocator (ASan/UBSan) |

The asm payloads (`blob.S`, `stub2.S`, `tramp3.S`, `fakekern.S`, `takeover.S`,
`../../boot/tramp_boot.S`) get built by `../Makefile` into `.hdr` byte arrays the
driver includes. `build_app.sh` runs `make` itself.

## Controls
| Control | What | Status |
|---|---|---|
| `RunBlob` | copy `blob.bin` into an exec page, run it, return 32 words (sig + cp15 ids) | works |
| `IdentityTest` | build + check a 1:1 section mapping, mmu stays on | works |
| `TrampTest` | jump to `stub2`: mmu off, phys write, mmu back on | works |
| `FullTramp` | `tramp3` hands off to `fakekern` at `+0x8000` with boot regs, comes back | works but ~50% flaky (cache/tlb race) |
| `FbFill` | fill ram through an existing kernel va (framebuffer hunt) | found the fb at `0x10480000` |
| `Takeover` | ONE-WAY: mmu off, loop filling fb candidates | screen doesn't update (command-mode panel) |
| `AllocBoot` / `LoadChunk` / `Boot` | zImage booter, see `../../boot/README.md` | boots; PA_SWD reset fixed on E6 (22.10.2026) |
| `TimedDiff` | read A, spin, read B -> free-running counters | built, not run yet |
| `SecureTrace` | one-way watchdog-fed loop; logs fast-counter gaps to reserved RAM | build/run below |

## DSP snapshot at the handoff
Right before the jump (interrupts off) `Boot` copies the first 8 KB of the DSP SRAM page
(`0x30000000`) to `0x1f0f6000` (ramcon reservation, after the ISAH block, before the flight
recorder): header `'DSPS'`, version, fast counter, bytes, `0x200330a0`, mapping result, then the
data at `+0x20`. Linux reads it with `peek 0x1f0f6000 0x2000 1 0`, `work/tools/dsp-snap.py`
decodes it.

## Build
`megabuild.sh` builds e6bfix through the CFW build:
```
RB_DEFS=-DRB_IMAGE_BOOT ./build_app.sh e6bfix boot_app.cpp 0xe1000024
```
Needs `<kernel/cache.h>` in `driver/stage/` (`driver/mkstage.sh` puts it there).

## If it goes wrong
- **Reboot / no file:** check the `.log` on `E:`, it's flushed after every step.
- Get out of a reboot loop by uninstalling the package (or delete `C:\sys\bin\runblob.ldd`).
- One-way controls (`Takeover`, `Boot`) never return, battery pull to recover.