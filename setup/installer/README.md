# Tenstorrent driver for Windows (tt-wind)

An unofficial community driver for the Blackhole cards p100a, p150 and p300.
Not made or supported by Tenstorrent. Wormhole cards and Galaxy servers get tt-smi
only, which nobody has tried on one yet.

## Programs

| Program | What it does | How to start it |
| --- | --- | --- |
| Card monitor | Load, memory, power, clock and temperatures as graphs | Start menu > Tenstorrent, or `ttwind-monitor` |
| tt-smi | Shows all cards in a terminal or as JSON, looks for problems, restarts cards | `tt-smi` in any command window, `tt-smi -h` for its options |
| ttwind-info | Checks the driver and the card | `ttwind-info` in any command window |
| ttwind-taskmgr | Shows the cards in Task Manager as NPUs. Load and memory come from the programs that use the card; those that do not tell read as 0 | Runs by itself, on Windows 11 24H2 and later |

tt-smi is there only if it was built into the setup program. `tt-smi -r` and `ttwind-info reset`
restart the card without restarting the PC. They refuse while a program uses the card, and on a p300. The first
program after that waits up to 40 seconds for the card.

## Folders

| Folder | Contents |
| --- | --- |
| `bin` | The card monitor, ttwind-info and ttwind-taskmgr |
| `driver` | The driver, the two for Task Manager, and the certificate they are signed with |
| `tt-smi` | tt-smi, and the licences of the libraries in it (`THIRD-PARTY.txt`) |

Logs of installing are in `C:\ProgramData\Tenstorrent\Logs`.

## Remove

Settings > Apps > Installed apps, Start menu > Tenstorrent, or `Uninstall.exe` in this folder. It removes
the driver and these files and puts the Windows settings back. Restart the PC to finish.
To go back to version 100.4.8.0 or older, remove this one first and restart.

This software comes without warranty, and nobody is liable for damage from using it (`LICENSE.txt`, sections 7 and 8).

Source code and help: https://github.com/SoakLab/tt-wind

---

# 윈도우용 Tenstorrent 드라이버 (tt-wind)

Blackhole 카드 p100a, p150, p300을 윈도우에서 쓰게 해 주는 비공식 드라이버입니다.
Tenstorrent가 만들거나 지원하지 않습니다.

## 프로그램

| 프로그램 | 하는 일 | 여는 방법 |
| --- | --- | --- |
| 카드 상태 창 | 부하, 메모리, 전력, 클럭, 온도를 그래프로 보여 줍니다 | 시작 메뉴 > Tenstorrent, 또는 `ttwind-monitor` |
| tt-smi | 명령 창에서 모든 카드를 보여 주고, JSON으로 저장하고, 문제를 찾고, 카드를 다시 시작합니다 | 아무 명령 창에서나 `tt-smi`, 쓰는 법은 `tt-smi -h` |
| ttwind-info | 드라이버와 카드를 점검합니다 | 아무 명령 창에서나 `ttwind-info` |
| ttwind-taskmgr | 작업 관리자에 카드를 NPU로 보여 줍니다. 부하와 메모리는 카드를 쓰는 프로그램이 알려 주는 값이고, 알려 주지 않으면 0입니다 | 윈도우 11 24H2부터 저절로 돕니다 |

tt-smi는 설치 파일을 만들 때 넣은 경우에만 있습니다. `tt-smi -r`이나 `ttwind-info reset`은 PC를 끄지 않고
카드만 다시 시작합니다. 카드를 쓰는 프로그램이 있을 때와 p300에서는 거절합니다. 그 뒤 첫 프로그램은 길게는 40초쯤 기다립니다.

## 폴더

| 폴더 | 들어 있는 것 |
| --- | --- |
| `bin` | 카드 상태 창, ttwind-info, ttwind-taskmgr |
| `driver` | 드라이버, 작업 관리자용 드라이버, 거기에 서명한 인증서 |
| `tt-smi` | tt-smi와, 그 안에 든 부품들의 사용 조건(`THIRD-PARTY.txt`) |

설치 기록은 `C:\ProgramData\Tenstorrent\Logs`에 있습니다.

## 제거

설정 > 앱 > 설치된 앱, 시작 메뉴 > Tenstorrent, 또는 이 폴더의 `Uninstall.exe`에서 제거합니다. 드라이버와 이 파일들을
지우고 윈도우 설정을 되돌립니다. PC를 다시 시작하면 끝납니다.
100.4.8.0이나 그 전 판으로 돌아가려면 이 판을 먼저 제거하고 PC를 다시 시작하세요.

이 프로그램에는 보증이 없고, 써서 생긴 손해는 만든 사람들이 책임지지 않습니다(`LICENSE.txt` 7조와 8조).

소스 코드와 도움말: https://github.com/SoakLab/tt-wind
