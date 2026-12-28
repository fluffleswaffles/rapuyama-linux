# Battery and idle

## Battery use

Measured on the Nokia E6 (111.140.0058), unplugged, with the modem on.

| State | Current |
| --- | --- |
| Screen off | 29 mA |
| Screen on, picture not changing, brightness 63 | 119 mA |
| Same with `videocore.lit_ms=300` | 104 mA |

An 8 hour test with the screen off, on a slightly older build, used 17 % of the battery (32.6 mA). About 28 mA are left even with every program frozen, and god knows where they go. Wi-Fi and Bluetooth aren't measured.

## Screen

| After | What happens |
| --- | --- |
| 5 seconds without a key | Keyboard light off |
| 30 seconds | Screen dimmed |
| 60 seconds | Screen off |
| 10 seconds on the lock screen | Screen off, except during a call or an alarm |

A key or a double tap turns the screen on. A single touch doesn't, so nothing happens in a pocket.

Change the times in Settings, or with `dim_seconds`, `sleep_seconds` and `keylight_seconds` in `~/.config/yamashell/settings.conf`. 0 means never.

## What sleeps

This is not suspend to RAM. Linux keeps running and everything that isn't needed is switched off.

| Part | When it sleeps |
| --- | --- |
| CPU | Whenever nothing runs. With `e6.idle=2` the system clocks stop too |
| CPU speed | 192 to 680 MHz, chosen by load |
| VideoCore and panel | 1 second after the screen goes off |
| Memory card | Power off while the screen is off |
| USB | Off without a cable |
| Audio clock | On only while there is sound |
| Apps in the background | Suspended by yamashell |

## Checking

| Where | What it shows |
| --- | --- |
| `/sys/devices/system/cpu/cpu0/cpuidle/` | Time in each sleep state. `WFI` and `LONG` keep the clocks on, `STOP` stops them |
| `/sys/devices/system/cpu/cpu0/cpufreq/` | CPU speed |
| `/sys/class/power_supply/` | Battery level and current |

- The USB cable changes the result. Measure with it unplugged and write to a file.
- Don't trust the battery percentage as a second proof. It is calculated from the same current meter.
- The state `OFF` (CPU power off) is disabled. The call into the secure firmware returns without sleeping.

If CPU sleep causes trouble, boot `e6-mdi.dtb`. It keeps the CPU awake and uses much more battery.

## Rules for developers

- Don't poll. One program that wakes up every few milliseconds costs more than everything else in the table.
- Stop animations and timers when your app isn't in front. libryui does it for you.
- After a change to a driver, measure screen off current again and test that calls and SMS still arrive with the screen off.
