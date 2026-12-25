# tt-wind for p100 and p150

Windows driver for Tenstorrent Blackhole PCIe cards. This is a fork of
[InputNamePlz/tt-wind](https://github.com/InputNamePlz/tt-wind) in which one driver serves both
p100 and p150 boards. It is a community project, not made or supported by Tenstorrent.

> **Status: this version has not run on a real card yet.** The original was developed on a p100a.
> The changes here were checked against Tenstorrent's public documentation and tested against a
> simulated p100a and p150a. How a real p150 reacts is not known.

[한국어 안내](#한국어-안내)

## What this fork changes

A Blackhole chip has two PCIe connections. p100 boards use PCIe 1 and p150 boards use PCIe 0, and
only PCIe 1 leads straight to the chip's management processor (ARC). On p150 boards that part of
BAR0 is
[reserved](https://github.com/tenstorrent/tt-isa-documentation/blob/main/BlackholeA0/PCIExpressTile/README.md).

- When the firmware does not answer over the chip's internal network, the original driver tries
  that part of BAR0 next, on every board. This fork first reads which PCIe connection the card is
  on, and leaves the range alone on p150 boards. Nothing changes for p100 boards.
- Device Manager shows the board as p100a, p150a or p150b. Other Blackhole boards get a general
  name.
- `setup\build.ps1` builds, tests and signs the driver without an installed Windows Driver Kit.
- `tests/board-sim` runs the driver's start and stop code against a simulated card.

## Before you install

- Windows only accepts this driver with Secure Boot off and test signing on. That makes the PC
  less secure.
- A fault in the driver can freeze or restart the PC.
- On p150 boards, do not run `ttwind-info reset`, `arcmsg` or `sysmemtest`. They have not been
  tried there, and similar resets have left a p150a unresponsive with
  [another Windows driver](https://github.com/Enigma-Labs-Technology/tt-win-kmd/blob/main/CHANGELOG.md).
- The driver alone does not run models. That also takes the original author's Windows ports of
  [tt-umd](https://github.com/InputNamePlz/tt-umd/tree/windows-v3) and
  [tt-metal](https://github.com/InputNamePlz/tt-metal/tree/windows).

## Install

1. Install [Visual Studio 2022 Build Tools](https://visualstudio.microsoft.com/visual-cpp-build-tools/)
   with "Desktop development with C++".
2. In PowerShell, in this folder, run `powershell -ExecutionPolicy Bypass -File setup\build.ps1`.
   It downloads about 310 MB of Microsoft's driver kit from nuget.org, under Microsoft's licence
   terms, and signs the driver with a certificate made on your PC.
3. In `build\package`, run `1_prepare.cmd` and restart the PC.
4. Save your work, then run `2_install.cmd`. It installs the driver and asks the card for its
   status.
5. Only if step 4 says that the driver did not load: run `3_core_isolation_off.cmd`, restart the PC
   and repeat step 4. This turns off Memory Integrity, a protection of Windows.

When all is well, step 4 shows `3 (message queue located)` and `6 (verified - sysmem armed)`. The
PCIe tile is `x = 2` on p150 boards and `x = 11` on p100 boards.

To go back, run `undo.cmd` and restart. If the PC no longer starts, switch it off, take the card
out, start it and run `undo.cmd`.

If you try this on a card, please [open an issue](../../issues) with the output of step 4. It is
also in the `log-install` file next to the scripts; delete the PC and account names at the top of
that file first.

## Compared with the Linux driver

Tenstorrent's own driver ([tt-kmd](https://github.com/tenstorrent/tt-kmd) 2.14.0-rc1) does some
things that this one does not:

- It waits up to 60 seconds for the card's firmware to start. This driver waits half a second.
- It limits a card that has stopped answering to identification and reset.
- It matches each firmware reply to its request. This driver can take a late reply to a message
  that timed out for the reply to the next one.
- It raises the PCIe read request size to 4096 bytes.

## 한국어 안내

Tenstorrent Blackhole 카드(p100, p150)용 윈도우 드라이버입니다. p100a로 개발된
[원본](https://github.com/InputNamePlz/tt-wind)을 고쳐, 드라이버 하나로 두 카드를 모두 쓰게 했습니다.
개인들이 만드는 드라이버이며 Tenstorrent가 만들거나 지원하지 않습니다.

> **이 버전은 아직 실제 카드에서 돌려 보지 않았습니다.** Tenstorrent의 공개 문서와 맞춰 보고, p100a와
> p150a를 흉내 낸 프로그램으로만 시험했습니다.

원본은 카드의 펌웨어가 응답하지 않으면 p150에서 쓰면 안 되는 주소까지 읽습니다. 여기서는 어느 카드인지 먼저
확인하고, p150이면 그 주소를 건드리지 않습니다. p100의 동작은 그대로입니다.

**설치 전에 알아 둘 점**

- 보안 부팅을 끄고 "테스트 서명"을 켜야 합니다. 그만큼 PC 보안이 약해집니다.
- 드라이버에 문제가 있으면 PC가 멈추거나 다시 시작될 수 있습니다.
- p150에서는 `ttwind-info`의 `reset`, `arcmsg`, `sysmemtest` 명령을 쓰지 마세요.
- 드라이버만으로 AI 모델이 돌지는 않습니다. 원본 제작자의 윈도우용 tt-umd와 tt-metal도 필요합니다.

**설치**

1. [Visual Studio 2022 Build Tools](https://visualstudio.microsoft.com/visual-cpp-build-tools/)를
   "C++를 사용한 데스크톱 개발" 항목과 함께 설치합니다.
2. 이 폴더에서 PowerShell을 열고 `powershell -ExecutionPolicy Bypass -File setup\build.ps1`을 실행합니다.
   Microsoft의 드라이버 개발 도구 약 310MB를 받아 빌드하고, 이 PC에서 만든 인증서로 서명합니다.
3. `build\package` 폴더에서 `1_prepare.cmd`를 실행하고 PC를 다시 시작합니다.
4. 작업하던 것을 저장하고 `2_install.cmd`를 실행합니다. 드라이버를 설치하고 카드가 응답하는지 확인합니다.
5. 4번에서 드라이버가 올라오지 않았다고 나올 때만 `3_core_isolation_off.cmd`를 실행하고, 다시 시작한 뒤 4번을
   반복합니다. 윈도우의 "메모리 무결성" 보호를 끄는 단계입니다.

되돌리려면 `undo.cmd`를 실행하고 다시 시작합니다. PC가 켜지지 않으면 전원을 끄고 카드를 뺀 뒤, 켜서 `undo.cmd`를
실행합니다.

실제 카드에서 써 보셨다면 4번의 결과를 [이슈](../../issues)로 알려 주세요. 같은 폴더의 `log-install` 파일에도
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
changed in this fork say so at the top.
