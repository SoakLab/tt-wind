# tt-wind for p100 and p150

Windows driver for Tenstorrent Blackhole PCIe cards. This is a fork of
[InputNamePlz/tt-wind](https://github.com/InputNamePlz/tt-wind) in which one driver serves both
p100 and p150 boards. It is a community project, not made or supported by Tenstorrent.

> **Status: works on a p150a, on one PC so far** (Windows 11, 2026-12-26). It also worked after
> the PC slept (S3): four times for some seconds, three of them in the middle of a calculation. This version
> has not run on a p100, p150b or p300; the p100a and the p300 were only simulated.

**[Download the setup program](../../releases)** · [What has been tested](#what-has-been-tested) · [한국어 안내](#한국어-안내)

## What this fork changes

A Blackhole chip has two PCIe connections. p100 boards use PCIe 1 and p150 boards use PCIe 0, and
only PCIe 1 leads straight to the chip's management processor (ARC). On p150 boards that part of
BAR0 is
[reserved](https://github.com/tenstorrent/tt-isa-documentation/blob/main/BlackholeA0/PCIExpressTile/README.md).
The driver now reads which connection the card is on, and leaves that range alone on p150 boards.

**As in Tenstorrent's Linux driver**

- The card's firmware gets up to 60 seconds to start (half a second before).
- A card that has stopped answering is only identified and reset, nothing else is sent to it.
- Every reply of the firmware is matched to its request, so a late one cannot be taken for the next.
- When the driver stops, the card loses its access to the PC's memory before Windows gets that memory
  back.

**Safer**

- A p150 is reset by its firmware. The original's way made a real p150a unreachable until the PC was
  switched off, in a test of
  [another Windows driver](https://github.com/Enigma-Labs-Technology/tt-win-kmd/blob/main/CHANGELOG.md).
- Three settings of the card's memory windows can stop the card or the PC. The driver accepts them,
  but uses the nearest safe setting. [docs/contract.md](docs/contract.md) says which.
- When the PC goes to sleep, programs lose the card first, and have to open it again afterwards.
  Reading a card without power can freeze the PC.
- The card can reach the PC's memory only while its window leads to the driver's own buffer.
- A power plug that is not pushed in all the way is reported.

**Faster**

- The card may ask for 4096 bytes of the PC's memory at a time instead of 512.
- Aiming a memory window, which programs do all the time, skips the driver's queue and takes fewer
  steps.
- Waiting for the firmware takes microseconds instead of up to 15 ms.

**Less power when idle**

- Five seconds after the last program has closed the card, the driver puts it to rest, as Tenstorrent's
  Linux driver does. The card is awake again before the next open returns.
- Firmware before 19.0 does not switch off the compute cores. With such firmware the driver does it,
  but only when their processors are stopped, so not after a program was killed.
- A program that was killed no longer leaves the card at its highest clock.

**Tools**

- `tt-wind-setup.exe` installs, updates and removes everything: one file, one restart the first time.
  It and the monitor follow the display language of Windows: English, Korean, Japanese, Chinese
  (simplified and traditional), German, French and Spanish (`tools/common/languages.txt`). The details
  that the setup program can show are in English or Korean.
- `ttwind-monitor` shows load, memory in use, power, clock, temperatures and current as graphs, like the
  Performance tab of Task Manager, and which programs use the card. `ttwind-info status` prints the same in a terminal.
  Neither wakes a card at rest.
- Task Manager shows each card as an NPU (Windows 11 24H2 and later). Its graphs are compute, memory read, memory
  write, copy to card and copy from card; four are visible at a time, and a click on the title of a graph chooses
  another. Memory and copies are shares of what the memory and the slot can move. There are also the dedicated
  memory in use, the temperature, the driver version and the PCI location. Work for the card does not pass through the graphics kernel of Windows,
  which is what Task Manager watches, so two small drivers and a service (`taskmgr/`) pass the numbers on.
  They do not touch the card, and Device Manager lists the card only once.
- Load and memory in use come from the programs themselves, because neither the firmware nor the driver can
  know them. A program tells the driver with `SET_USE` ([docs/contract.md](docs/contract.md)). The
  [tt-metal for this driver](https://github.com/luxlith/tt-metal/tree/p150-windows) does so; with other
  programs both read 0. Load is the share of the time in which at least one compute core was at work.
- With several cards, the monitor has a numbered field for each, `ttwind-info card=2 status` asks the
  second one, and the setup program checks them all. This was tried with made-up cards only.
- Device Manager lists the card under "Neural processors", the class of Windows for compute
  accelerators, instead of "System devices".
- `ttwind-info check` looks for problems: the slot, hardware errors in the log of Windows, the firmware, the
  memory, temperatures, and whether all 204 places of the network on the chip answer. These are the checks of
  tt-metal's Linux tool `kmd_triage` that only read. `ttwind-info telemetry` lists all that the firmware reports.
- `ttwind-info` shows the speed of the PCIe slot and what the firmware could not start.
  `ttwind-info bench` measures how fast data gets into the card's memory.
- Device Manager shows the board as p100a, p150a, p150b, p300a, p300b or p300c. Other Blackhole boards get a
  general name. A p300 has two chips, and each is a device of its own. The driver does not reset a p300: that
  would take both chips off the bus at once.
- `setup\build.ps1` builds, tests and signs the driver without an installed Windows Driver Kit.
- `tests/board-sim` runs the whole driver against a simulated card.

## What has been tested

State of 100.4.8.0, 2026-12-26. "Real card" is one p150a with firmware 19.18 (120 cores) in a PCIe Gen4 x4 slot of one PC
with Windows 11.

| | Tested on | Result |
|---|---|---|
| Install with one restart, update, Memory Integrity left on | real card | works |
| Remove | virtual machine without a card | nothing left after a restart |
| Card memory: 32.2 GB filled, then read back | real card | no wrong value |
| tt-umd: 262 tests, most of which use the card | real card | all passed; the reset and power limit tests were left out |
| tt-metal: 14 example programs | real card | all correct |
| ttnn: multiplying matrices of 8192 x 8192 | real card | correct against the PC, 120 to 128 TFLOPS in short runs (HiFi4) |
| An AI model, multilingual-e5-base (turns sentences into numbers) | real card | correct, 3500 to 4100 sentences a second |
| Program killed in the middle of a calculation | real card | the next calculation is correct |
| Reset without restarting the PC | real card | worked all ten times |
| Sleep of the PC (S3) for some seconds | real card | worked four times; a calculation that was running is lost |
| Rest while nothing uses the card | real card | 93 to 100 W for the whole card |
| Card monitor, Task Manager (NPU), `tt-smi` | real card | work |
| p100a, p300, several cards | made-up cards only | not known on real ones |
| p150b, Windows 10, hibernation, hours of sleep, a Gen5 x16 slot, language models that write text | nothing | not tried |

What does not work: some tools and a few examples of tt-metal that exist for Linux only, PyTorch models without rewriting
them for ttnn (TT-Forge is not ported), and what is listed [below](#compared-with-the-linux-driver).

## Results on a p150a

The card was in a slot that gives it PCIe Gen4 x4, 7.9 GB/s. It can do Gen5 x16.

| `ttwind-info bench` | Result |
|---|---|
| Write to the card's memory | 5.5 to 5.7 GB/s |
| Read 4 bytes | 0.93 to 0.99 us |
| Aim a memory window | 1.3 to 1.5 us |

Power of the whole card, as it reports it, with firmware 18.10 and nothing running (at rest with 19.18: 93 to 100 W):

| State | Power |
|---|---|
| Highest clock left behind by a program that ended without lowering it | 199 W |
| Idle, but held open by a program | 138 to 144 W |
| At rest | 111 to 118 W |

With 100.4.7.0 and the tt-metal mentioned above, a program that kept the cores at work all the time was shown
with a load of 97 to 98 %, one that worked for 32 % of the time with 30 to 31 %, and 8 GB of data as 8.0 GB.

The driver loaded with Memory Integrity on, after one restart. The tests below ran with version
100.4.2.0.

**Do not use 100.4.3.0.** It gave the right results after rest at first, but later the same day the
compute units of the p150a stopped answering: every calculation hung, while copying data still worked.
The likely cause, not proven yet, is that this version stopped the processors of cores that were still
calculating for a killed program. 100.4.4.0 never stops them. On the p150a, a program was killed three
times in the middle of a calculation; each time the card rested (113 to 114 W) and then calculated again
with the right result. 100.4.5.0 and 100.4.7.0 passed the same test, 100.4.5.0 with the card monitor open; the card also rests
while only the monitor is open. Large matrix multiplications with ttnn, checked against the PC, ran at up to
300 W. 32.2 GB, nearly all of the card's memory, was filled and then read back without an error (firmware 19.18).

262 test cases of [tt-umd](https://github.com/luxlith/tt-umd/tree/p100-p150) passed, and none failed.
Some of them need no card. The others covered memory windows, all DRAM channels, host memory, the
firmware, the clock, and small programs on the RISC-V cores. The result was the same with firmware 18.10 and 19.18. Tests that reset the card or change its
power limit were left out, and 45 were skipped, many of them because they are for other cards. The 14
tests of memory windows only ran with a version check in the test switched off, because tt-umd reports
the driver version as 0.0.0 on Windows.

## Before you install

- Windows only accepts this driver with Secure Boot off and test signing on. That makes the PC
  less secure.
- A fault in the driver can freeze or restart the PC.
- `ttwind-info reset` and `tt-smi -r` restart the card without restarting the PC. On a p150a with firmware
  19.18 that worked all ten times, also right after a program was killed in the middle of a calculation, and
  calculations were right afterwards. While a program uses the card, the reset is refused and the program goes on.
  The first program after a reset waits up to 40 seconds for the card's Ethernet. On a p300 a reset is always refused.
- Reset the card, or shut the PC down and start it again, when you change from a tt-metal made before
  firmware 19.12 to a newer one or back. Each closes other ways into the card's memory, and they stay closed
  until then. Without it, results are wrong.
- A calculation does not survive the sleep of the PC: the card loses its power and everything in its memory. With the
  [tt-metal for this driver](https://github.com/luxlith/tt-metal/tree/p150-windows) the program then ends with an
  error; other programs may wait for ever and have to be ended. After that the card can be used again at once.
- `ttwind-info arcmsg` passes any message on to the firmware, except a reset. Send only those whose meaning you know.
- The driver alone does not run models. That also takes Windows ports of tt-umd and tt-metal, both by the
  original author: [tt-umd](https://github.com/luxlith/tt-umd/tree/p100-p150) with the changes that go with
  this driver, and [tt-metal](https://github.com/luxlith/tt-metal/tree/p150-windows) with ttnn. Both have to be built.

## Install

Download `tt-wind-setup.exe` from the [releases](../../releases) and go on with step 3 below. Windows warns about it,
because it is not signed by a company it knows: "More info", then "Run anyway". The SHA-256 sum is on the release page.
The setup program makes this PC trust the certificate that this driver is signed with; the private key was deleted
when it was built. Or build it yourself:

1. Install [Visual Studio 2022 Build Tools](https://visualstudio.microsoft.com/visual-cpp-build-tools/)
   with "Desktop development with C++".
2. In PowerShell, in this folder, run `powershell -ExecutionPolicy Bypass -File setup\build.ps1`.
   It downloads about 310 MB of Microsoft's driver kit from nuget.org, under Microsoft's licence
   terms, and signs the driver with a certificate made on your PC.
3. Turn Secure Boot off in the settings of the mainboard (UEFI), if it is on. Save your work and run
   `tt-wind-setup.exe` (after step 2 it is in `build\package`). It installs to `C:\Program Files\Tenstorrent`. The first time it asks for a restart (Restart, not Shut down:
   after that, Windows keeps the old setting if its fast startup is on) and goes on by itself once an
   administrator signs in. It ends with the status of the card.
4. Only if step 3 says that the driver did not load: turn off Memory Integrity in Windows Security >
   Device security > Core isolation, restart the PC and run the setup program again. That switches off
   a protection of Windows. Microsoft's
   [documentation](https://learn.microsoft.com/windows-hardware/drivers/install/the-testsigning-boot-configuration-option)
   says that a driver signed like this one loads with it on, but one PC refused another such driver
   until it was off.

Add `-TtSmi <folder with tt-smi.exe>` in step 2 to put [tt-smi](https://github.com/tenstorrent/tt-smi)
into the setup program too. This is what it installs:

```
C:\Program Files\Tenstorrent\
   README.md, LICENSE.txt, Uninstall.exe
   bin\       ttwind-monitor.exe, ttwind-info.exe, ttwind-taskmgr.exe (the service)
   driver\    the driver and its certificate; taskmgr\ has the one for Task Manager
   tt-smi\    tt-smi.exe, if it was built in, and THIRD-PARTY.txt, the licences of its parts
C:\ProgramData\Tenstorrent\Logs\
```

`bin` and `tt-smi` are put on the Path, and the Start menu gets a Tenstorrent folder.

![The setup program](docs/images/tt-wind-setup.png)

![The card monitor, with made-up numbers](docs/images/ttwind-monitor.png)

When all is well, step 3 shows `3 (message queue located)`, `Firmware errors : none` and
`6 (verified - sysmem armed)`. The PCIe tile is `x = 2` on p150 boards and `x = 11` on p100 boards.
Then, while no other program uses the card, `ttwind-info bench` measures its speed. It takes about
a second and puts back the 2 MiB of card memory that it uses.

To go back, choose "Remove the Tenstorrent driver" in the Start menu and restart. The same is in
Settings > Apps > Installed apps, in the setup program, and in `Uninstall.exe` in the folder above.
It removes every version of this driver, its certificates, `C:\Program Files\Tenstorrent`, and its entries
in the Path, the Start menu and Installed apps. Test signing and Memory Integrity go back to what they
were. If a program from that folder is still open, it stops before it changes anything. In a virtual
machine without a card, nothing was left after removing and a restart.

If the PC no longer starts, switch it off and on until Windows shows its recovery screen (two or
three times). In Troubleshoot > Advanced options > Command Prompt, run
`bcdedit /set {default} testsigning off`. Windows then starts without the driver, and `Uninstall.exe`
removes it. Or switch the PC off, take the card out, start it and run `Uninstall.exe`.

If you try this on a card, please [open an issue](../../issues) with the output of step 3. It is
also in the newest file in `C:\ProgramData\Tenstorrent\Logs`; delete the PC and account names at the top of
that file first.

## Compared with the Linux driver

[docs/contract.md](docs/contract.md) puts the interfaces of this driver and of Tenstorrent's own
([tt-kmd](https://github.com/tenstorrent/tt-kmd) 2.14.1-pre) side by side. What this one does not have:

- Windows of 4 GiB into the card's memory. There are 201 windows of 2 MiB, which reach all of it.
- Access of the card to a program's own memory. One buffer of up to 1 GiB, shared by all programs,
  takes its place.
- A watchdog that resets the card when its firmware hangs. On p150 boards it is the firmware that does the reset.
- Power settings per program. The card's parts stay on while the driver runs, as they do on Linux
  for a program that asks for nothing else.
- Events, the firmware's log and telemetry files.

## 한국어 안내

Tenstorrent Blackhole 카드(p100, p150, p300)용 윈도우 드라이버입니다. p100a로 개발된
[원본](https://github.com/InputNamePlz/tt-wind)을 고쳐, 드라이버 하나로 모두 쓰게 했습니다.
개인들이 만드는 드라이버이며 Tenstorrent가 만들거나 지원하지 않습니다.

> **실제 p150a에서 작동합니다.** 다만 아직 PC 한 대(윈도우 11)에서만 확인했습니다. PC를 절전(S3)했다가
> 깨우는 것도 몇 초에서 20초쯤씩 네 번 해 보았고(세 번은 계산하는 도중), 그 뒤의 계산도 맞았습니다. 이 버전을 p100, p150b, p300에서 돌려 본 적은 없습니다.

**어디까지 확인했나** (100.4.8.0, 2026-12-26. "진짜 카드"는 펌웨어 19.18, 코어 120개의 p150a 한 장이고, PC 한 대의
PCIe Gen4 x4 슬롯에 꽂혀 있습니다)

| 항목 | 어디서 시험했나 | 결과 |
|---|---|---|
| 다시 시작 한 번으로 설치, 업데이트, "메모리 무결성"을 켠 채로 | 진짜 카드 | 됨 |
| 제거 | 카드 없는 가상 컴퓨터 | 다시 시작한 뒤 남은 것 없음 |
| 카드 메모리 32.2GB를 채운 뒤 모두 되읽기 | 진짜 카드 | 틀린 값 없음 |
| tt-umd 시험 262개(대부분 카드를 씀) | 진짜 카드 | 모두 통과. 초기화와 전력 한계 시험은 뺌 |
| tt-metal 예제 14개 | 진짜 카드 | 모두 맞음 |
| ttnn으로 8192 x 8192 행렬 곱하기 | 진짜 카드 | PC에서 계산한 답과 맞음, 짧게 돌릴 때 120~128 TFLOPS(HiFi4) |
| AI 모델 multilingual-e5-base(문장을 숫자로 바꾸는 모델) | 진짜 카드 | 맞음, 1초에 3500~4100문장 |
| 계산 도중 프로그램을 강제로 끊기 | 진짜 카드 | 다음 계산이 맞음 |
| PC를 끄지 않고 카드만 다시 시작 | 진짜 카드 | 열 번 모두 됨 |
| PC 절전(S3) 몇 초에서 20초쯤 | 진짜 카드 | 네 번 모두 됨. 돌던 계산은 사라짐 |
| 카드를 쓰는 프로그램이 없을 때 쉬기 | 진짜 카드 | 카드 전체 93~100W |
| 상태 창, 작업 관리자(NPU), `tt-smi` | 진짜 카드 | 됨 |
| p100a, p300, 카드 여러 장 | 흉내 낸 카드 | 진짜 카드에서는 모름 |
| p150b, 윈도우 10, 최대 절전 모드, 몇 시간 절전, Gen5 x16 슬롯, 글을 쓰는 언어 모델 | 없음 | 해 보지 않음 |

**안 되는 것:** 리눅스에만 있는 tt-metal 도구와 예제 몇 개, PyTorch 모델을 고치지 않고 바로 돌리기(TT-Forge는 윈도우로 옮기지
않았습니다), 그리고 [위의 비교](#compared-with-the-linux-driver)에 적은 기능입니다.

**p150a에서 확인한 결과**

- PCIe Gen4 x4 슬롯(초당 7.9GB)에서 카드 메모리에 쓰는 속도는 초당 5.5~5.7GB, 4바이트를 읽는 시간은
  0.93~0.99마이크로초였습니다.
- 100.4.7.0의 부하와 메모리 값: 쉬지 않고 계산하면 97~98%, 32%의 시간만 계산하면 30~31%, 8GB를 올리면 8.0GB로 나왔습니다.
- 쉴 때 카드 전체 전력이 138~144W에서 111~118W로 내려갔습니다(펌웨어 18.10). 최고 클럭을 켜 놓은 채 끝난 프로그램이
  있으면 199W에 머물던 것도 저절로 내려갑니다. 펌웨어 19.18에서는 93~100W입니다.
- 계산 도중에 프로그램을 강제로 끊기를 세 번 되풀이했고, 그때마다 카드가 쉬었다가 다시 바르게 계산했습니다
  (100.4.4.0, 100.4.5.0, 100.4.7.0). 상태 창만 켜 두었을 때도 카드는 쉽니다. **100.4.3.0은 쓰지 마세요.** 이런 일을 겪은 뒤 카드가 계산을 못 하게 된 적이 있습니다.
- "메모리 무결성"을 켜 둔 채로, 다시 시작 한 번으로 설치되었습니다.
- [tt-umd](https://github.com/luxlith/tt-umd/tree/p100-p150)의 시험 262개를 통과했고 실패는 없었습니다. 카드 없이 도는
  시험도 일부 있습니다. 카드를 재시작하거나 전력 한계를 바꾸는 시험은 뺐습니다. RISC-V 코어에서 작은 프로그램을
  돌리는 시험도 통과했습니다.

**원본에서 바뀐 점**

- **p150에서 쓰면 안 되는 주소를 건드리지 않습니다.** 어느 카드인지 먼저 확인합니다.
- **리눅스 드라이버처럼 동작합니다.** 카드의 펌웨어(카드 안에서 도는 관리 프로그램)가 켜질 때까지 최대 60초를
  기다리고, 멈춘 카드에는 확인과 재시작만 허용하고, 펌웨어의 늦은 답을 다음 질문의 답으로 착각하지 않습니다.
- **더 안전합니다.** p150은 펌웨어에 부탁해서 재시작합니다. 카드나 PC를 멈출 수 있는 메모리 창 설정은
  거절하지 않고 가장 가까운 안전한 설정으로 바꿔 넣습니다. 전원 플러그가 덜 꽂힌 것도 알려 줍니다.
- **더 빠릅니다.** 카드가 PC 메모리를 한 번에 512바이트가 아니라 4096바이트씩 읽고, 자주 쓰는 명령은 줄을 서지
  않고 바로 처리하며, 펌웨어의 답을 기다릴 때 최대 15ms씩 쉬던 것을 없앴습니다.
- **쉴 때 전기를 덜 씁니다.** 카드를 쓰는 프로그램이 없으면 5초 뒤에 재우고, 다시 열면 먼저 깨웁니다. 19.0보다 오래된
  펌웨어는 계산 코어를 끄지 않아서 드라이버가 대신 끕니다.
- **파일 하나로 설치합니다.** `tt-wind-setup.exe`가 설치, 업데이트, 제거를 모두 합니다. 처음 한 번만 다시 시작합니다.
  설치 창과 상태 창은 윈도우 표시 언어를 따라 영어, 한국어, 일본어, 중국어(간체, 번체), 독일어, 프랑스어, 스페인어로 나옵니다.
- **카드 상태를 그래프로 봅니다.** `ttwind-monitor`는 작업 관리자의 성능 탭처럼 부하, 메모리 사용량, 전력, 클럭, 온도, 전류와
  카드를 쓰는 프로그램을 보여 줍니다. 명령 창에서는 `ttwind-info status`로 봅니다. 둘 다 쉬는 카드를 깨우지 않습니다.
- **작업 관리자에도 나옵니다.** 윈도우 11 24H2부터 카드마다 NPU로 나옵니다. 그래프는 계산(Compute), 메모리 읽기와
  쓰기(Memory read, Memory write), PC에서 카드로 복사(Copy to card), 카드에서 PC로 복사(Copy from card)입니다. 한 번에
  네 개가 보이고, 그래프 제목을 누르면 다른 것으로 바꿀 수 있습니다. 전용 메모리 사용량, 온도, 드라이버 버전, 꽂힌 자리도 보입니다. 작은 드라이버 두 개와 서비스(`taskmgr/`)가 숫자만 전해 주고, 카드는 건드리지 않습니다.
  장치 관리자에는 카드가 하나로만 나옵니다.
- **부하와 메모리 사용량은 프로그램이 알려 주는 값입니다.** 카드의 펌웨어도 드라이버도 이 값을 알 수 없어서,
  프로그램이 드라이버에 직접 알려야 합니다. [이 드라이버용 tt-metal](https://github.com/luxlith/tt-metal/tree/p150-windows)이
  그렇게 하고, 다른 프로그램을 쓰면 둘 다 0으로 나옵니다. 부하는 계산 코어가 하나라도 일한 시간의 비율입니다.
- **카드를 여러 장 꽂을 수 있게 준비했습니다.** 상태 창에 카드마다 번호 칸이 생기고, `ttwind-info card=2 status`처럼
  고를 수 있으며, 설치 프로그램은 모든 카드를 확인합니다. 지어낸 카드로만 시험했고, 진짜 여러 장으로는 해 보지 못했습니다.
- **p300도 알아봅니다.** p300은 칩이 두 개라서 장치도 두 개로 나옵니다. 재시작은 두 칩을 함께 꺼 버리므로 드라이버가
  거절합니다. 흉내 낸 카드로만 시험했습니다.
- **장치 관리자에서 찾기 쉽습니다.** "시스템 장치"가 아니라 윈도우의 AI 계산 장치 분류("Neural processors")에 나옵니다.
- **카드에 문제가 있는지 점검합니다.** `ttwind-info check`가 슬롯, 윈도우에 남은 하드웨어 오류, 펌웨어, 메모리, 온도,
  칩 안 통신망의 204곳이 모두 답하는지를 봅니다. tt-metal의 리눅스용 점검 도구 `kmd_triage`에서 읽기만 하는 점검을
  옮긴 것입니다. `ttwind-info telemetry`는 펌웨어가 알려 주는 값을 모두 보여 줍니다.
- **`ttwind-info`가 더 많이 알려 줍니다.** PCIe 슬롯의 속도와 펌웨어 오류를 보여 주고, `ttwind-info bench`로
  속도를 잴 수 있습니다.

**설치 전에 알아 둘 점**

- 보증이 없습니다. 이 드라이버를 써서 생긴 손해는 만든 사람들이 책임지지 않습니다([Apache-2.0](LICENSE) 7조와 8조).
- 보안 부팅을 끄고 "테스트 서명"을 켜야 합니다. 그만큼 PC 보안이 약해집니다.
- 드라이버에 문제가 있으면 PC가 멈추거나 다시 시작될 수 있습니다.
- `ttwind-info reset`이나 `tt-smi -r`로 PC를 끄지 않고 카드만 다시 시작할 수 있습니다. 펌웨어 19.18의 p150a에서
  열 번 모두 되었고, 계산 도중 프로그램을 강제로 끊은 직후에도 되었으며, 그 뒤의 계산도 맞았습니다. 다른 프로그램이
  카드를 쓰고 있으면 거절하고, 그 프로그램은 계속 돕니다. 다시 시작한 뒤 첫 프로그램은 카드의 이더넷이 준비될 때까지
  길게는 40초쯤 기다립니다. p300에서는 항상 거절합니다.
- 펌웨어 19.12보다 먼저 나온 tt-metal과 그 뒤에 나온 tt-metal을 바꿔 쓸 때는 카드를 다시 시작하거나 PC를 껐다
  켜세요. 둘은 카드 메모리로 가는 통로를 서로 다르게 닫아 두고, 그것이 그때까지 남아서 계산 결과가 틀립니다.
- 계산하는 도중에 PC가 절전에 들어가면 그 계산은 이어지지 않습니다. 카드의 전원이 끊겨 메모리 내용이 사라지기 때문입니다.
  [이 드라이버용 tt-metal](https://github.com/luxlith/tt-metal/tree/p150-windows)을 쓰는 프로그램은 오류를 내고 끝나고, 다른
  프로그램은 끝없이 기다릴 수 있어 직접 끝내야 합니다. 그 뒤 카드는 바로 다시 쓸 수 있습니다.
- `ttwind-info arcmsg`는 카드 재시작을 뺀 모든 메시지를 펌웨어에 그대로 전합니다. 뜻을 아는 것만 보내세요.
- 드라이버만으로 AI 모델이 돌지는 않습니다. 원본 제작자가 윈도우로 옮긴 것을 이 드라이버에 맞춘
  [tt-umd](https://github.com/luxlith/tt-umd/tree/p100-p150)와 [tt-metal](https://github.com/luxlith/tt-metal/tree/p150-windows)(ttnn 포함)도
  필요하고, 둘 다 직접 빌드해야 합니다.

**설치**

[배포판](../../releases)에서 `tt-wind-setup.exe`를 받아 아래 3번부터 하세요. 윈도우가 아는 회사의 서명이 없어서 경고가 나옵니다.
"추가 정보"를 누르고 "실행"을 누르면 됩니다. 받은 파일이 맞는지 볼 수 있는 SHA-256 값은 배포판 화면에 있습니다. 설치 파일은
이 드라이버에 서명한 인증서를 PC가 믿도록 등록합니다. 서명에 쓴 비밀 열쇠는 빌드할 때 바로 지웠습니다. 직접 빌드하려면 1번부터 하세요.

1. [Visual Studio 2022 Build Tools](https://visualstudio.microsoft.com/visual-cpp-build-tools/)를
   "C++를 사용한 데스크톱 개발" 항목과 함께 설치합니다.
2. 이 폴더에서 PowerShell을 열고 `powershell -ExecutionPolicy Bypass -File setup\build.ps1`을 실행합니다.
   Microsoft의 드라이버 개발 도구 약 310MB를 받아 빌드하고, 이 PC에서 만든 인증서로 서명합니다.
3. 메인보드 설정(UEFI)에서 보안 부팅이 켜져 있으면 끕니다. 작업하던 것을 저장하고 `tt-wind-setup.exe`를 실행합니다(직접
   빌드했으면 `build\package`에 있습니다). `C:\Program Files\Tenstorrent`에 설치됩니다.
   처음에는 다시 시작하라고 나옵니다. 꼭 "다시 시작"을 고르세요. 윈도우의 빠른 시작이 켜져 있으면, 시스템 종료 후
   켜는 것으로는 적용되지 않습니다. 관리자 계정으로 로그인하면 이어서 설치하고, 카드가 응답하는지 확인합니다.
4. 3번에서 드라이버가 올라오지 않았다고 나올 때만 Windows 보안 > 장치 보안 > 코어 격리에서 "메모리 무결성"을 끄고, 다시 시작한 뒤
   설치 파일을 다시 실행합니다. 윈도우의 보호 기능 하나를 끄는 일입니다. [마이크로소프트 문서](https://learn.microsoft.com/windows-hardware/drivers/install/the-testsigning-boot-configuration-option)에는
   켜 둔 채로도 이런 서명의 드라이버가 올라간다고 되어 있지만, 비슷한 드라이버가 막힌 PC도 있었습니다.

2번에 `-TtSmi <tt-smi.exe가 있는 폴더>`를 붙이면 [tt-smi](https://github.com/tenstorrent/tt-smi)도 설치 파일에 들어갑니다.
설치되는 모양은 이렇습니다. `bin`과 `tt-smi`는 Path에 들어가고, 시작 메뉴에는 Tenstorrent 폴더가 생깁니다.

```
C:\Program Files\Tenstorrent\
   README.md, LICENSE.txt, Uninstall.exe
   bin\       ttwind-monitor.exe, ttwind-info.exe, ttwind-taskmgr.exe(서비스)
   driver\    드라이버와 인증서. taskmgr\ 에는 작업 관리자용 드라이버
   tt-smi\    tt-smi.exe (설치 파일에 넣었을 때), 함께 든 부품들의 사용 조건 THIRD-PARTY.txt
C:\ProgramData\Tenstorrent\Logs\    설치 기록
```

**제거하기:** 시작 메뉴에서 "Tenstorrent 드라이버 제거"를 누르고, 끝나면 다시 시작합니다. 윈도우 설정의 "설치된 앱",
설치 프로그램의 "제거" 단추, 위 폴더의 `Uninstall.exe`도 같은 일을 합니다. 이 드라이버의 모든 버전, 등록한 인증서,
`C:\Program Files\Tenstorrent` 폴더, Path와 시작 메뉴와 "설치된 앱"에 넣은 항목을 지우고, 테스트 서명과 메모리 무결성을
처음 상태로 되돌립니다. 그 폴더의 프로그램이 켜져 있으면 아무것도 바꾸지 않고 멈춥니다. 카드가 없는
가상 컴퓨터에서 지우고 다시 시작해 보니 남은 것이 없었습니다.

PC가 켜지지 않으면 복구 화면이 나올 때까지 두세 번 껐다 켭니다. 문제 해결 > 고급 옵션 > 명령 프롬프트에서
`bcdedit /set {default} testsigning off`를 실행하면 윈도우가 이 드라이버 없이 켜지고, 그다음 `Uninstall.exe`로
지우면 됩니다. 전원을 끄고 카드를 뺀 뒤, 켜서 `Uninstall.exe`를 실행해도 됩니다.

설치가 잘 되었으면 카드를 쓰는 다른 프로그램이 없을 때 `ttwind-info bench`로 속도를 재 볼 수 있습니다. 1초쯤
걸리고, 쓴 자리는 원래 내용으로 되돌려 놓습니다.

실제 카드에서 써 보셨다면 3번의 결과를 [이슈](../../issues)로 알려 주세요. `C:\ProgramData\Tenstorrent\Logs`의 가장 새 파일에도
남아 있습니다. 파일 맨 위에 PC와 계정 이름이 적혀 있으니 지우고 올려 주세요.

## Position in the stack

```
tt-metal
   │
tt-umd  ── user-mode driver (windows branch: https://github.com/InputNamePlz/tt-umd)
   │        └─ tt-kmd-lib: C API (tt_kmd_lib.h) — the contract this driver serves
   │
tt-wind ── this repo (Windows KMD, WDF)      [on Linux: tt-kmd]
   │
Tenstorrent hardware (Wormhole / Blackhole)
```

The driver's user/kernel IOCTL interface is private to this repo and tt-umd's Windows
backend of `tt-kmd-lib`; the stable contract between the two projects is the
`tt_kmd_lib.h` function API, not the wire format.

## Scope (first milestones)

1. ~~Device enumeration + identity~~ ✅
2. BAR mapping into user space (UC + WC)
3. TLB window allocation / configuration / mmap
4. Reset with user-mapping revocation
5. DMA buffer allocation + user page pinning (phase 2)

Explicitly out of scope for now: dma-buf-style P2P export, RDMA, Grayskull (deprecated
upstream).

## Building

`setup\build.ps1` needs only the Visual Studio 2022 Build Tools. To build with MSBuild and an
installed Windows Driver Kit (WDK), see
[docs/building.md](docs/building.md) for the exact commands (MSBuild on
`ttwind.sln`, x64).

## License

Apache-2.0 (matching tt-umd; a Windows driver has no GPL obligation). See [LICENSE](LICENSE).
The original driver is the work of [InputNamePlz](https://github.com/InputNamePlz/tt-wind); files
changed in this fork say so at the top. It comes without warranty, and nobody is liable for damage from using it
(sections 7 and 8 of the license). The setup program of the releases also contains Tenstorrent's
[tt-smi](https://github.com/tenstorrent/tt-smi) (Apache-2.0) and the libraries it needs; their licences are in
`tt-smi\THIRD-PARTY.txt`. Tenstorrent and Blackhole are names of Tenstorrent, used here only to say which cards
this driver is for.
