# Modem

Calls, SMS, mobile data, sound and vibration on the Nokia E6.

Nokia's own modem firmware (ISASW) keeps running after Symbian is gone, as a normal Linux process. Our runtime gives it memory, timers, the SIM card and a link to the modem's DSP. Linux programs talk to it over Phonet.

```text
Phone, Messages, Settings
  |_ modem-* commands
       |_ Phonet (phonet0)                rapuyama_isi.c
            |_ rapuyama-isi-runtime       Nokia's firmware in a sandbox
                 |_ /dev/rapuyama-mdi     rings shared with the DSP
                 |_ /dev/rapuyama-sim     SIM card
```

The runtime drops its privileges and runs behind a syscall filter. If the firmware crashes, only this process stops.

## What works

| Feature | Status on the E6 |
| --- | --- |
| Calls on 2G and 3G | Works |
| SMS | Works |
| Mobile data on 2G and 3G, IPv4 | Works. The modem can still lose service |
| Speaker, microphone, headphone jack | Works |
| Access points with a password (PAP, CHAP) | Written, never tested with a real operator |
| IPv6 | Not finished |

## Commands

| Command | What it does |
| --- | --- |
| `modem-status` | Shows the state |
| `modem-call NUMBER`, `modem-answer`, `modem-reject`, `modem-hangup` | Calls |
| `modem-callctl` | Hold, swap, conference and DTMF during a call |
| `modem-sms NUMBER "text"` | Sends an SMS |
| `modem-ussd CODE` | USSD codes |
| `modem-sim` | Contacts on the SIM |
| `modem-net status\|gsm\|umts\|auto` | Shows or picks 2G, 3G or automatic |
| `modem-data-connect [PROFILE]` | One data session |
| `modem-clock wlan\|bt on\|off` | Clock for the [Wi-Fi and Bluetooth](../../docs/wifi-bluetooth.md) chip |
| `modem-snapshot`, `modem-restart` | Saves a working copy of the modem and goes back to it |
| `modem-trace status\|on\|off\|clear` | Records modem traffic, see [private data](#private-data) |

They are in `phone/` and in the `*_client.c` files. Read a command before you try it, because some act right away without arguments, like `modem-answer` and `modem-restart`.

## Start

1. `init.sh` runs `modem-boot`, which runs `modem-start`.
2. `modem-start` waits up to 20 seconds for the DSP. Register `0x20040280` has to read 4. If it doesn't, the modem isn't started, because that can reset the phone. Restart the phone to use it.
3. `modem-boot` starts the SMS receiver, `modem-data` and `modem-health`.

The modem starts once per boot. Its state is in `/run/rapuyama-modem/status` and `/run/rapuyama-modem/data`.

`modem-health` watches the service. After 3 minutes without it, it switches the radio off and on, then restarts the modem if that didn't help.

## Settings

These lines go into `~/.config/yamashell/settings.conf`. The Settings app writes the first three.

| Key | Meaning |
| --- | --- |
| `modem_autostart=0` | Don't start the modem |
| `mobile_data=1` | Mobile data on |
| `apn=` | Access point. Empty means automatic, from the operator list in `apns.tsv` |
| `modem_smsc=` | SMS service centre, if the operator's own one isn't found |
| `modem_trace=1` | Record modem traffic. Off by default |

Automatic access points don't work while roaming. Set one by hand.

## Private data

> [!WARNING]
> A modem trace contains phone numbers and message text. A capture contains the modem's memory, which can hold the same.

The trace is off by default. `modem-trace on` starts it from the next boot, in `/tmp/isasw.trace`. When the modem loses service or crashes, `modem-health` saves a capture to `modem-captures/` on the memory card, with the end of the trace if there is one.

- Never post a trace or a capture in public. Read [AGENTS.md](../../AGENTS.md#private-files) before you share a log.
- Access points with a password need the trace off.

## Sound

Programs play to the normal ALSA device. `modem-pcm` takes the sound from a loopback card and sends it to the DSP, or to [Bluetooth headphones](../../docs/wifi-bluetooth.md). Media, ringtones, notifications and alarms have their own volume, see `asound.conf`.

`snd-aloop` must be loaded with `coherent_buffers=1`. Without it, old sound is mixed into the new one.

## Build

`megabuild.sh` builds everything here. For this folder only:

```sh
./linux/isi-runtime/build.sh <out dir>
```

`prepare.py` turns the firmware from your own phone into the images the runtime needs. They are Nokia's and private, so never commit them.

The kernel needs `CONFIG_VMSPLIT_3G25`, `CONFIG_PHONET` and `CONFIG_RAPUYAMA_ISI`. The firmware expects to run at `0xc6200000`, which is only free for programs with that memory split.

## Test without a phone

The runtime can run parts of the firmware with a pretend DSP or SIM card:

```sh
rapuyama-isi-runtime <images> --dsp-selftest
rapuyama-isi-runtime <images> --sim-selftest
rapuyama-isi-runtime <images> --os-timer-selftest
rapuyama-isi-runtime <images> --sms-timeout-selftest
```

They show that our side works. They say nothing about the network.

## Debugging

| Variable | What it does |
| --- | --- |
| `ISI_TRACE=FILE` | Records all traffic. The format is in `trace_runtime.c` |
| `ISI_MDI_VERBOSE=1` | Prints every DSP message |
| `ISI_GPRS_DIAG=1` | Adds data session details to the trace |
| `ISI_HARQ_VERIFY=1` | Checks uploads to the DSP. `ISI_HARQ_STATE`, `ISI_HARQ_PDU` and `ISI_HARQ_PACK` add more, each needs the one before |

`modem-probe` starts the runtime by hand. The runtime's log is `/tmp/isasw.log`.

## Traps

- Never read `0x30003000` or `0x10140000` through `/dev/mem`. It killed the phone. Use the driver.
- Some DSP messages only carry an address. The data behind it has to be copied before the firmware sees the message (`isi_dsp_dl_buffers`), otherwise 3G data stops.
- Every replaced firmware function is tied to one firmware version. For another phone, check each address again.
- `sim_bridge.ko` comes from an old kernel build and is moved to the new one by `megabuild.sh`. That is why GCC 16 is needed.
