# Display emulator

Runs Nokia's own display drivers from your ROM on a PC and prints every message they would send to the VideoCore. Use it to find the panel commands of another phone. See [Display](../../docs/videocore-display.md) and the [porting guide](../../docs/porting-guide.md).

```sh
pip install unicorn
KERN_BIN=/path/to/kern.bin PANEL_0A=00 python3 tools/vcemu/run_panel.py > cold.log
grep -E '^(DSPC|DISP|>>)' cold.log
```

| Input | What it is |
| --- | --- |
| `KERN_BIN` | The [kernel ROM](../../docs/rom-analysis.md) of your phone |
| `ekern_exports.txt` | Names of the kernel's functions, in the same folder as `kern.bin`. Not in this repository and there is no script for it yet |
| `PANEL_0A` | What the panel answers to register `0x0a`. `00` records the cold start, which Linux needs. `9c` records the warm one |

| Output | Meaning |
| --- | --- |
| `DSPC` | Panel setup, power and commands |
| `DISP` | Picture and layer commands |
| `>>` | What the driver is doing |
| `(timer N ticks)` | A wait, in milliseconds |

All addresses in `run_panel.py` are for the E6 with firmware 111.140.0058. Find them again for any other ROM.
