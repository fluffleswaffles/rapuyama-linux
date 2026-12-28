# AGENTS.md

Rules for coding agents working on rapuyama-linux. Read this before you change anything. The [porting guide](docs/porting-guide.md) follows the same rules.

**Contact:** fluffles on [Telegram](https://t.me/fluffles69) or [Discord](https://discord.com/users/165064732141682688), or the [rapuyama-linux Telegram group](https://t.me/+6vKq4FpqX_JhYjk6).

## Before you start

1. **Identify the phone.** Ask your user for the model, the RM code and the firmware version (dial `*#0000#` in Symbian). Don't guess any of them.
2. **Check for an existing port.** Look at the [supported devices](README.md#supported-devices), the branches and the open pull requests. If this exact phone already has a port, don't start another one. Tell your user to ask its developer, then build on that port with the developer's consent.
3. **Changing an existing port?** Tell your user to check with fluffles first, privately or in the group. Do this before you write code.
4. **Pick the userland.**

   | The phone has | Use |
   | --- | --- |
   | A GPU (Broadcom VideoCore) | [yamashell](https://github.com/fluffleswaffles/yamashell) |
   | No GPU | [JigokuMaster's userland](https://github.com/JigokuMaster/e5-rapuyama-linux-userland) |

5. **Plan first.** Write down what you will change, which shared code it touches and how you will test it. Show your user the plan before a large change.

## One project, shared code

- **One boot app.** The Symbian loader is e6bfix, in `linux/stage0/symbian-loader`. Extend it. Never write a new boot app, copy it or rename it for another phone. Small diagnostic tools are fine, but they must not boot Linux.
- **One kernel.** Put board differences in a device tree. When code must know the phone, check the device tree's `compatible`. Don't copy a driver to change a few values.
- **Neutral versions.** The project's version is just rapuyama-linux and a number, without `e5`, `e6` or `e72`. Branches and releases can name the phone, like `e5-port` or `v0.08-e6`.
- **Don't break other phones.** Everything that worked before your change must still work on every supported phone.
- **Own shells are welcome.** A user can bring their own shell if it uses libryui and all yamashell apps run on it without issues. The API is [`libryui.h`](https://github.com/fluffleswaffles/yamashell/blob/ryui-lib/docs/libryui.h).
- **Apps use libryui only.** Don't call yamashell or LVGL directly from an app that should run on both userlands.
- **Give credit.** Name the people whose work you build on in the pull request, and keep their copyright and license lines.

## Performance and tech debt

Performance is the key. These phones have a 600 to 680 MHz ARMv6 CPU and 256 MB of RAM, and Linux doesn't even get all of it.

- Plan so that nothing has to be redone later. No temporary hacks, dead code or second copies of something that exists.
- Don't poll when an interrupt or an event exists. An idle phone must sleep.
- Measure speed, memory and battery use before and after, on the phone. Put the numbers in the pull request.
- Look for the cause of a bug. Don't hide it behind a retry, a longer timeout or a restart.
- The image has a size limit. `megabuild.sh` prints how much room is left.

## Keep the phone alive

A wrong write can reset the phone, switch it off or damage it for good.

- Never write to the internal memory from Linux. It holds Symbian and the user's files.
- Never read or write a register you can't identify. Unknown reads have reset the phone. Wrong PMIC writes have switched it off.
- Never copy addresses, voltages or panel commands from another phone or firmware version. Find them in that phone's own firmware.
- Never flash, erase or repartition anything without your user's clear approval. Name the exact device and what will be lost.
- Never turn off the firmware check in e6bfix to get past an error. The addresses behind it are wrong for other versions.

## Private files

Never commit or upload:

- Nokia firmware, ROM dumps or anything cut out of them, including the VideoCore and modem images
- signing keys, passwords or tokens
- IMEI numbers, SIM data, phone numbers or messages
- modem traces and RAM dumps, which can contain all of the above

## Be honest about testing

Mark every hardware claim as one of these:

- **Tested on the phone**, with the model and firmware version
- **Tested on a computer** only, for example in an emulator or a host test
- **From the ROM only**, not tested

A successful build is not a test. If a test failed or you skipped it, say so.

## Code style

| Code | Style |
| --- | --- |
| Kernel | Linux kernel style, checked with `scripts/checkpatch.pl` |
| yamashell and its apps | Like `data.c` in yamashell |
| Everything else | Like the file you are editing |

Comment only what would surprise a reader. Don't describe what the code already says.

## Build and test

- Build images with `./megabuild.sh`. The README lists the files it needs that are not in this repository.
- Build yamashell for your computer with `./build.sh <out dir> host`. `SANITIZE=1` adds the memory checks.
- After a change, test the parts that use the same code too. A modem change can break sound or sleep.
- Update the docs in the same pull request when you change how something works.

## Git

- Keep your own helpers outside the repository: scripts, notes, plans, handoff files, logs and agent settings. Only add a tool if other developers need it too, and ask your user first.
- Ask your user before you commit, push or open a pull request.
- Keep one topic per pull request, without unrelated cleanups.
- Say what changed, why, how it was tested and on which phone.
