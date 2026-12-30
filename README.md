# tt-wind for p100 and p150

A Windows driver for Tenstorrent Blackhole PCIe cards, with a setup program, a card monitor and command line tools.
It is a fork of [InputNamePlz/tt-wind](https://github.com/InputNamePlz/tt-wind) in which one driver serves both p100
and p150 boards. A community project, not made or supported by Tenstorrent.

> **Status: works on a p150a, on one PC so far** (Windows 11, 2026-12-26). This version has not run on a p100, p150b
> or p300; the p100a and the p300 were only simulated. See [what has been tested](#what-has-been-tested).
>
> Wormhole cards and Galaxy servers get `tt-smi` only, and nobody has tried it on one ([more](#wormhole-cards-and-galaxy-servers)).

**[Download the setup program](../../releases)** · [Install](#install) · [한국어](README.ko.md)

![The card monitor, with made-up numbers](docs/images/ttwind-monitor.png)

## What you get

| Program | What it does |
|---|---|
| `tt-wind-setup.exe` | Installs, updates and removes everything: one file, one restart the first time |
| `ttwind-monitor` | Load, memory, power, clock, temperatures and current as graphs, and which programs use the card |
| Task Manager | Shows each card as an NPU, on Windows 11 24H2 and later |
| `tt-smi` | All cards in a terminal or as JSON, looks for problems, restarts cards. Rebuilt in Rust, because the one in Python was slow ([more](tools/tt-smi/README.md)) |
| `ttwind-info` | Checks the driver and the card, measures its speed, restarts it |

The driver alone does not run models. These Windows ports use it. All of them can be installed with pip or unpacked, nothing has to be built:

| Port | What it is for |
|---|---|
| [TT-Forge](https://github.com/SoakLab/tt-forge/tree/windows/windows) | runs models of PyTorch, JAX and ONNX without rewriting them |
| [TT-NN and TT-Train](https://github.com/SoakLab/tt-metal/tree/p150-windows/windows) | matrix and neural network functions for Python, and training |
| [TT-WinBLAS](https://github.com/SoakLab/tt-winblas) | BLAS and LAPACK, for C, Fortran, NumPy, R and others |
| [TT-Lang](https://github.com/SoakLab/tt-lang/tree/windows/windows) | your own kernels, written in Python |
| [tt-exalens](https://github.com/SoakLab/tt-exalens/tree/windows/windows) | looks into the cores and the memory of the card |

**[Which parts you need](docs/which.md)**: what to install for what you want to do, and which versions fit together.

They stand on [tt-metal](https://github.com/SoakLab/tt-metal/tree/p150-windows) and
[tt-umd](https://github.com/SoakLab/tt-umd/tree/p100-p150), whose first Windows versions are by the original author of this driver.

## What has been tested

State of 100.4.11.0, 2026-12-29. "Real card" is one p150a with firmware 19.18 (120 cores) in a PCIe Gen4 x4 slot of one
PC with Windows 11. Rows with a * were last tested with 100.4.8.0. [docs/results.md](docs/results.md) has the details.

| | Tested on | Result |
|---|---|---|
| Install with one restart, Memory Integrity left on * | real card | works |
| Update from 100.4.8.0 (tried with 100.4.10.1, the test version just before this one) | real card | in place, without a restart: both drivers and all programs are the new ones, the old driver is gone, the memory test and a matrix multiplication are right |
| Remove | virtual machine without a card | nothing left after a restart |
| Card memory: 32.2 GB filled, then read back * | real card | no wrong value |
| tt-umd 0.9.20: 909 tests, 346 of them use the card | real card | all passed; the reset and power limit tests were left out |
| tt-metal: 14 example programs * | real card | all correct |
| ttnn: multiplying matrices of 8192 x 8192 * | real card | correct against the PC, 120 to 128 TFLOPS in short runs (HiFi4) |
| An AI model, multilingual-e5-base (turns sentences into numbers) * | real card | correct, 3500 to 4100 sentences a second |
| Program killed in the middle of a calculation | real card | the next calculation is correct |
| Program killed while the card uses its memory | real card | Windows goes on, the next calculation is correct |
| Reset without restarting the PC | real card | worked every time, more than 14 times |
| Sleep of the PC (S3), up to about 20 seconds * | real card | worked four times; a calculation that was running is lost |
| Rest while nothing uses the card | real card | 93 to 103 W for the whole card |
| Card monitor, Task Manager (NPU), `tt-smi` | real card | work |
| A card that has stopped answering | real card, only reported as hung | programs end, the PC goes on, a reset brings the card back |
| p100a, p300, several cards | made-up cards only | not known on real ones |
| `tt-smi` with Wormhole cards and Galaxy servers | made-up cards only | not known on real ones |
| p150b, Windows 10, hibernation, hours of sleep, a Gen5 x16 slot, language models that write text | nothing | not tried |

What does not work: some tools and a few examples of tt-metal that exist for Linux only, and what is listed
[below](#compared-with-the-linux-driver).

**Do not use version 100.4.3.0.** After it, the compute units of the p150a stopped answering
([what happened](docs/results.md#100430)).

## Before you install

- Windows only accepts this driver with Secure Boot off and test signing on. That makes the PC less secure.
- A fault in the driver can freeze or restart the PC.
- It comes without warranty, see [License](#license).

## Install

1. Download `tt-wind-setup.exe` from the [releases](../../releases). The SHA-256 sum is on the release page. To build it
   yourself, see [Building](#building).
2. Turn Secure Boot off in the settings of the mainboard (UEFI), if it is on.
3. Save your work and run `tt-wind-setup.exe`. Windows warns about it, because it is not signed by a company it knows:
   "More info", then "Run anyway".
4. The first time it asks for a restart. Choose Restart, not Shut down: after that, Windows keeps the old setting if its
   fast startup is on. Once an administrator signs in, the setup goes on by itself and ends with the status of the card.

![The setup program](docs/images/tt-wind-setup.png)

When all is well, the details at the end show `3 (message queue located)`, `Firmware errors : none` and
`6 (verified - sysmem armed)`. The PCIe tile is `x = 2` on p150 boards and `x = 11` on p100 boards. Then, while no other
program uses the card, `ttwind-info bench` measures its speed. It takes about a second and puts back the 2 MiB of card
memory that it uses.

**Only if the setup says that the driver did not load:** turn off Memory Integrity in Windows Security > Device security >
Core isolation, restart the PC and run the setup program again. That switches off a protection of Windows. Microsoft's
[documentation](https://learn.microsoft.com/windows-hardware/drivers/install/the-testsigning-boot-configuration-option)
says that a driver signed like this one loads with it on, but one PC refused another such driver until it was off.

**What it changes on the PC:** it turns test signing on, makes the PC trust the certificate that this driver is signed
with (the private key was deleted when it was built), puts `bin` and `tt-smi` on the Path and a Tenstorrent folder in the
Start menu, and installs these files:

```
C:\Program Files\Tenstorrent\
   README.md, LICENSE.txt, Uninstall.exe
   bin\       ttwind-monitor.exe, ttwind-info.exe, ttwind-taskmgr.exe (the service for Task Manager)
   driver\    the driver and its certificate; taskmgr\ has the one for Task Manager
   tt-smi\    tt-smi.exe, if it was built in, and THIRD-PARTY.txt, the licences of its parts
C:\ProgramData\Tenstorrent\Logs\
```

If you try this on a card, please [open an issue](../../issues) with the status that the setup shows at the end. It is
also in the newest file in `C:\ProgramData\Tenstorrent\Logs`; delete the PC and account names at the top of that file
first.

## Remove

Choose "Remove the Tenstorrent driver" in the Start menu and restart. The same is in Settings > Apps > Installed apps, in
the setup program, and in `Uninstall.exe` in the folder above. It removes every version of this driver, its certificates,
`C:\Program Files\Tenstorrent`, and its entries in the Path, the Start menu and Installed apps. Test signing and Memory
Integrity go back to what they were. If a program from that folder is still open, it stops before it changes anything.

**To go back to version 100.4.8.0 or older, remove this one first** and restart. An older setup program does not take back
the setting for the IOMMU, and with it an older driver cannot give the card any memory of the PC.

**If the PC no longer starts,** switch it off and on until Windows shows its recovery screen (two or three times). In
Troubleshoot > Advanced options > Command Prompt, run `bcdedit /set {default} testsigning off`. Windows then starts
without the driver, and `Uninstall.exe` removes it. Or switch the PC off, take the card out, start it and run
`Uninstall.exe`.

## Good to know when using it

**Watching the card**

- The monitor, `tt-smi` and `ttwind-info status` do not wake a card at rest.
- Load and memory in use come from the programs themselves, because neither the firmware nor the driver can know them.
  The [tt-metal for this driver](https://github.com/SoakLab/tt-metal/tree/p150-windows) tells them; with other programs
  both read 0. Its version 0.86 tells the load only, so the memory in use reads 0
  ([why](https://github.com/SoakLab/tt-metal/blob/p150-windows/windows/changes.md#1-windows)). Load is the share of the time in which at least one compute core was at work.
  [docs/contract.md](docs/contract.md) says how a program does it.
- Task Manager has graphs for compute, memory read, memory write, copy to card and copy from card. Four are visible at a
  time, and a click on the title of a graph chooses another. Memory and copies are shares of what the memory and the slot
  can move. There are also the dedicated memory in use, the temperature, the driver version and the PCI location.
- `ttwind-info check` looks for problems: the slot, hardware errors in the log of Windows, the firmware, the memory,
  temperatures, and whether all 204 places of the network on the chip answer. `ttwind-info telemetry` lists all that the
  firmware reports.

**Restarting the card**

- `tt-smi -r` and `ttwind-info reset` restart the card without restarting the PC. While a program uses the card, they
  refuse and the program goes on. On a p300 they always refuse.
- The first program after a reset waits up to 40 seconds for the card's Ethernet.
- Reset the card, or shut the PC down and start it again, when you change from a tt-metal made before firmware 19.12 to a
  newer one or back. Each closes other ways into the card's memory, and they stay closed until then. **Without it,
  results are wrong.**

**Sleep, several cards, messages**

- A calculation does not survive the sleep of the PC: the card loses its power and everything in its memory. With the
  tt-metal for this driver the program then ends with an error; other programs may wait for ever and have to be ended.
  After that the card can be used again at once.
- With several cards, the monitor has a numbered field for each, `tt-smi` shows them together, `ttwind-info card=2 status`
  asks the second one, and the setup program checks them all.
- `ttwind-info arcmsg` passes any message on to the firmware, except a reset. Send only those whose meaning you know.

## Wormhole cards and Galaxy servers

No program that calculates runs on a Wormhole card with this driver. There is only `tt-smi`: temperatures, clock, power, memory,
firmware, and restarts. The card's firmware has to be 18.4 or newer. Of an n300 only the chip on the PCIe slot is seen; the other one
hangs on it by Ethernet.

On a Galaxy server `tt-smi` also says which card is on which tray (`-glx_list_tray_to_device`) and restarts all 32 cards through the
server's board controller (`-glx_reset`, `-glx_reset_auto`).

All of this was written from Tenstorrent's documents and tried on made-up cards only, for want of real ones. So `tt-smi` restarts
such a card only if `--untried` is added. If you have one, a word in the
[issues](https://github.com/SoakLab/tt-wind/issues) about what works would help. [tools/tt-smi](tools/tt-smi/README.md) has the
details.

## Memory of a program for the card

From 100.4.11.0 on, the card can read and write the memory of a program directly. Without it, each transfer goes through a
buffer of the driver, and the processor of the PC copies everything once more. On a fast PCIe link that copy can take longer than the
transfer. It was tested on PCIe 4.0 x4 only, so how much a Gen5 x16 slot gains is not known.

Lending takes time itself, about 0.5 seconds per GB here, because every 4 KB page is held in place and registered. So it is for
memory that is used for many transfers. For a single one, copying is faster. TT-NN 0.86 for Windows therefore copies unless you ask for
the other way ([how](https://github.com/SoakLab/tt-metal/blob/p150-windows/windows/changes.md#1-windows)).

It needs Windows 11 24H2 or newer and an IOMMU, the part of the PC that decides which memory a device can reach. Switch it on in the
BIOS: "IOMMU" or "AMD-Vi" with AMD, "VT-d" with Intel. The driver does the rest when it is installed. `ttwind-info` then says
"Own memory: the card can reach the memory of programs directly". Without an IOMMU everything works as before. The driver never
lends memory without one: a program can end in the middle of a transfer, Windows then gives its memory to others, and only
the IOMMU keeps the card from writing there.

To switch it off, for example if the card does not start with it, run this in PowerShell as administrator and restart the PC:

```powershell
Get-PnpDevice -PresentOnly | Where-Object InstanceId -like 'PCI\VEN_1E52*' | ForEach-Object {
    Set-ItemProperty "HKLM:\SYSTEM\CurrentControlSet\Enum\$($_.InstanceId)\Device Parameters\DMA Management" RemappingSupported 0
}
```

## What this fork changes

A Blackhole chip has two PCIe connections. p100 boards use PCIe 1 and p150 boards use PCIe 0, and only PCIe 1 leads
straight to the chip's management processor (ARC). On p150 boards that part of BAR0 is
[reserved](https://github.com/tenstorrent/tt-isa-documentation/blob/main/BlackholeA0/PCIExpressTile/README.md). The driver
now reads which connection the card is on, and leaves that range alone on p150 boards.

**As in Tenstorrent's Linux driver**

- The card's firmware gets up to 60 seconds to start (half a second before).
- A card that has stopped answering is only identified and reset, nothing else is sent to it.
- Every reply of the firmware is matched to its request, so a late one cannot be taken for the next.
- When the driver stops, the card loses its access to the PC's memory before Windows gets that memory back.

**Safer**

- A p150 is reset by its firmware. The original's way made a real p150a unreachable until the PC was switched off, in a
  test of [another Windows driver](https://github.com/Enigma-Labs-Technology/tt-win-kmd/blob/main/CHANGELOG.md).
- Three settings of the card's memory windows can stop the card or the PC. The driver accepts them, but uses the nearest
  safe setting. [docs/contract.md](docs/contract.md#window-settings-that-the-driver-replaces) says which.
- When the PC goes to sleep, programs lose the card first, and have to open it again afterwards. Reading a card without
  power can freeze the PC.
- The card can reach the PC's memory only while its window leads to the driver's own buffer. With the IOMMU on (below), Windows
  also limits it to the memory that was lent to it.
- Each further read of a card that has stopped answering can stop the PC. When a program or the driver notices such a card, all
  programs lose it at once: they get an error or end, and the PC goes on.
- A power plug that is not pushed in all the way is reported.

**Faster**

- The card may ask for 4096 bytes of the PC's memory at a time instead of 512.
- The card can read and write a program's own memory without a copy, which helps when the same memory is used many times. See
  [below](#memory-of-a-program-for-the-card).
- Aiming a memory window, which programs do all the time, skips the driver's queue and takes fewer steps.
- Waiting for the firmware takes microseconds instead of up to 15 ms.

**Less power when idle**

- Five seconds after the last program has closed the card, the driver puts it to rest, as Tenstorrent's Linux driver does.
  The card is awake again before the next open returns.
- Firmware before 19.0 does not switch off the compute cores. With such firmware the driver does it, but only when their
  processors are stopped, so not after a program was killed.
- A program that was killed no longer leaves the card at its highest clock.

**In Windows**

- The setup program and the monitor follow the display language of Windows: English, Korean, Japanese, Chinese (simplified
  and traditional), German, French and Spanish (`tools/common/languages.txt`). The details that the setup program can show
  are in English or Korean.
- Device Manager lists the card under "Neural processors", the class of Windows for compute accelerators, instead of
  "System devices", and names the board: p100a, p150a, p150b, p300a, p300b or p300c. Other Blackhole boards get a general
  name.
- A p300 has two chips, and each is a device of its own. The driver does not reset a p300: that would take both chips off
  the bus at once.
- Work for the card does not pass through the graphics kernel of Windows, which is what Task Manager watches. So two small
  drivers and a service (`taskmgr/`) pass the numbers on. They do not touch the card, and Device Manager lists the card
  only once.
- The checks of `ttwind-info check` are those of tt-metal's Linux tool `kmd_triage` that only read.

## Compared with the Linux driver

[docs/contract.md](docs/contract.md) puts the interfaces of this driver and of Tenstorrent's own
([tt-kmd](https://github.com/tenstorrent/tt-kmd) 2.14.1-pre) side by side. What this one does not have:

- Windows of 4 GiB into the card's memory. There are 201 windows of 2 MiB, which reach all of it.
- Access of the card to a program's own memory without an IOMMU. Then there is one buffer of up to 1 GiB, shared by all programs.
- A watchdog that resets the card when its firmware hangs. On p150 boards it is the firmware that does the reset.
- Power settings per program. The card's parts stay on while the driver runs, as they do on Linux for a program that asks
  for nothing else.
- Events, the firmware's log and telemetry files.
- Direct access between cards (dma-buf P2P) and RDMA.

## Building

1. Install [Visual Studio 2022 Build Tools](https://visualstudio.microsoft.com/visual-cpp-build-tools/) with "Desktop
   development with C++". For tt-smi, also [Rust](https://rustup.rs).
2. In PowerShell, in this folder:

   ```powershell
   powershell -ExecutionPolicy Bypass -File tools\tt-smi\build.ps1                # only for tt-smi
   powershell -ExecutionPolicy Bypass -File setup\build.ps1 -TtSmi build\tt-smi   # without tt-smi, leave -TtSmi out
   ```

`tt-wind-setup.exe` is then in `build\package`. The script downloads about 310 MB of Microsoft's driver kit from nuget.org,
under Microsoft's licence terms, runs the whole driver against a simulated card (`tests/board-sim`), and signs it with a
certificate made on your PC. [docs/building.md](docs/building.md) says how to build with MSBuild and an installed Windows
Driver Kit.

Where the driver stands between the programs and the card:

```
tt-metal
   │
tt-umd  ── user-mode driver (https://github.com/SoakLab/tt-umd/tree/p100-p150)
   │        └─ tt-kmd-lib: C API (tt_kmd_lib.h), the contract that this driver serves
   │
tt-wind ── this repo      [on Linux: tt-kmd]
   │
Tenstorrent card
```

The requests that tt-kmd-lib sends to the driver are private to this repo and tt-umd's Windows part. What stays stable
between the two projects is the function API of `tt_kmd_lib.h`.

## License

Apache-2.0 (matching tt-umd; a Windows driver has no GPL obligation). See [LICENSE](LICENSE). It comes without warranty,
and nobody is liable for damage from using it (sections 7 and 8).

- The original driver is the work of [InputNamePlz](https://github.com/InputNamePlz/tt-wind). Files changed in this fork
  say so at the top.
- `tools/tt-smi` is written anew, but follows the commands, the JSON and the rules for reading the telemetry of Tenstorrent's
  [tt-smi](https://github.com/tenstorrent/tt-smi) (Apache-2.0), which releases up to 100.4.8.0 contain. The licences of the
  libraries in it are in `tt-smi\THIRD-PARTY.txt`.
- Tenstorrent, Blackhole, Wormhole and Galaxy are names of Tenstorrent, used here only to say which cards this driver is for.
