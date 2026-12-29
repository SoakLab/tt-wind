# tt-smi for tt-wind

Shows every Tenstorrent Blackhole and Wormhole card in the PC: temperatures, power, clock, memory, firmware, the programs that
use it, and what goes to and from it. Has the commands and the JSON of Tenstorrent's
[tt-smi](https://github.com/tenstorrent/tt-smi), but is written anew in Rust and asks the tt-wind driver directly,
without Python and tt-umd. Not made by Tenstorrent.

| Command | What it does |
|---|---|
| `tt-smi` | live view of all cards; `h` shows its keys |
| `tt-smi -ls` | lists the cards |
| `tt-smi -s`, `tt-smi -f file` | everything about all cards as JSON, on the screen or in a file, or both; without a name the file is in `tt_smi_logs` |
| `tt-smi -r`, `tt-smi -r 0,2` | restarts all cards or some, one after the other |
| `tt-smi -glx_reset` | restarts all 32 cards of a Galaxy server at once |
| `tt-smi -glx_reset_auto` | the same, up to three times if a card does not come back |
| `tt-smi -glx_list_tray_to_device` | says which card of a Galaxy is on which tray |

## Why it was rebuilt in Rust

Tenstorrent's tt-smi is a Python program, and it was slow: each start loads Python and its packages before it looks at the
card. So it was built anew in Rust, as one program without Python.

It also leaves a card at rest alone, and needs no tt-umd that fits it.

## Several cards

- Cards have the numbers of tt-umd and tt-metal, from 0. `ttwind-info card=1` is card 0 here.
- Every page has all cards and scrolls when they do not fit.
- Each card is asked by its own thread. One that does not answer keeps its number, and its problem is shown; in the
  JSON it has `error` instead of the values, and the exit code is 1.
- `-r` takes numbers or bus IDs, and restarts nothing if one of them does not exist. A p300 is two cards, which the
  driver refuses to restart.

Tried with one real p150a. Several cards were only tried with made-up ones, in the tests.

## Wormhole cards and Galaxy servers

**Nobody has tried this on a real one.** It was written from Tenstorrent's documents
([tt-isa-documentation](https://github.com/tenstorrent/tt-isa-documentation), tt-umd, tt-smi) and tested with made-up cards. What only
looks at a card is on by default. What restarts one asks for `--untried`, because a mistake there can stop the PC. Please tell in the
[issues](https://github.com/SoakLab/tt-wind/issues) what works and what does not.

- Needs driver 100.4.11.0, and firmware 18.4 or newer on a Wormhole card. Older firmware keeps its numbers elsewhere.
- Wormhole cards have the numbers after all Blackhole ones, so that those keep the numbers of tt-metal.
- Of an n300 only the chip on the PCIe slot is seen. The other one hangs on it by Ethernet.
- Load, memory in use and traffic are not known: no program can calculate on a Wormhole card with this driver.
- `-glx_reset` needs all 32 cards, administrator rights, and Windows' own driver for the server's board controller (`IPMIDRV`, "Microsoft
  Generic IPMI Compliant Device" in Device Manager). It sends the command of tt-smi 6.8.2 that leaves the PCIe retimers alone, which the
  controller knows from its firmware 0.05.22 on. If the controller refuses it, the cards go on as before. Tenstorrent's tt-smi
  then sends the older command, which can also take the server's NVMe disks away; this one does not.
- `-r` restarts single cards. On a Galaxy that needs CPLD firmware 1.16 or newer, says Tenstorrent.

## Health

Page 6, and `health` in the JSON, judge the slot, the start and the errors of the memory, its controllers, the
temperature, and how often the card switched itself off because of heat, by the rules of `ttwind-info check`. The live
view also sees when the firmware's heartbeat stops. Real problems show at the bottom of every page. A slot that is
slower than the card is only a note: either the slot cannot do more, or the card does not sit well in it.
`ttwind-info check` also looks at the Windows event log, the power cable and the network on the chip; for the last two
it has to wake the card.

## Differences from Tenstorrent's tt-smi 6.8.2

- Looking does not wake a card at rest. With the other one, a p150a went from 94 W to 157 W.
- It lists the programs that use a card, and adds load, memory in use and traffic. Load and memory are what the
  programs tell the driver (`SET_USE` in [docs/contract.md](../../docs/contract.md)).
- The JSON has the same names and forms, and `tt_wind` for each card with what only this driver knows. `cm_fw_date`
  is `N/A`; the other one makes a wrong date from another number. `NUMBER_OF_TAGS` is gone; it was the number of the
  flash chip. A value that the firmware does not report is `N/A`, not 0.
- It never uses the network, so it does not compare versions with those that Tenstorrent has tested.
- For Wormhole it reads the firmware's newer table, the other one the older table. So `smbus_telem` has the same names as for
  Blackhole, and `coords`, the place in a group of cards, is `N/A`.
- All options of the original are accepted, so scripts with them go on working.
  Those that have no meaning here change nothing: `--offline`, `--use_luwen`, `--local`, `--snapshot_no_tty`,
  `--no_reinit`, `--eth_train_skip`. There is no key for a dark or light view; it has the colors of the console.

## Build and test

```powershell
powershell -ExecutionPolicy Bypass -File tools\tt-smi\build.ps1   # makes build\tt-smi
powershell -ExecutionPolicy Bypass -File setup\build.ps1 -TtSmi build\tt-smi
```

Needs [Rust](https://rustup.rs) besides the Build Tools. For work on the code, `cargo test` and `cargo run` in this
folder are enough, and touch no card. With `SHOW=1`, `cargo test several -- --nocapture` prints the pages with
made-up cards.

`tests/e2e.py` runs the finished program with the real driver and card: all options, wrong ones too, the values next to
those of `ttwind-info`, and every page of the live view in a hidden window. It only looks, unless `--reset` is added;
then no program may use a card.

```powershell
python tools\tt-smi\tests\e2e.py build\tt-smi\tt-smi.exe "C:\Program Files\Tenstorrent\bin\ttwind-info.exe"
```

| File | Contents |
|---|---|
| `src/main.rs` | options, `-ls`, `-s`, `-f` |
| `src/driver.rs` | the calls to the driver, after `driver/ttwind_ioctl.h`; changes there belong here too |
| `src/tags.rs` | the firmware's telemetry numbers and their names |
| `src/status.rs` | from those numbers to volts, degrees, versions, and what is wrong with the card |
| `src/snapshot.rs` | the JSON |
| `src/screen.rs` | the live view |
| `src/reset.rs` | `-r` |
| `src/galaxy.rs` | `-glx_reset`, `-glx_reset_auto`, `-glx_list_tray_to_device` |
| `src/host.rs` | the PC, and the programs behind process numbers |
| `tests/cases.json` | made-up telemetry with the answers of tt-smi 6.8.2, which `src/snapshot.rs` compares with |
| `tests/make_cases.py` | makes `cases.json` |
| `tests/e2e.py` | the test with the real card |
