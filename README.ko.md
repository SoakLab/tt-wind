# p100과 p150용 tt-wind

Tenstorrent Blackhole 카드용 윈도우 드라이버입니다. 설치 프로그램, 카드 상태 창, 명령 창 도구가 함께 들어 있습니다.
[InputNamePlz/tt-wind](https://github.com/InputNamePlz/tt-wind)를 고쳐서, 드라이버 하나로 p100과 p150을 모두 쓰게 했습니다.
개인들이 만드는 것이며 Tenstorrent가 만들거나 지원하지 않습니다.

> **실제 p150a에서 작동합니다.** 다만 아직 PC 한 대(윈도우 11, 2026-12-26)에서만 확인했습니다. 이 버전을 p100, p150b,
> p300에서 돌려 본 적은 없고, p100a와 p300은 흉내 낸 카드로만 시험했습니다. [어디까지 확인했나](#어디까지-확인했나)
>
> Wormhole 카드와 Galaxy 서버에서는 `tt-smi`만 쓸 수 있고, 아직 아무도 실제로 써 보지 않았습니다([설명](#wormhole-카드와-galaxy-서버)).

**[설치 프로그램 받기](../../releases)** · [설치](#설치) · [English](README.md)

![카드 상태 창(지어낸 숫자)](docs/images/ttwind-monitor.png)

## 들어 있는 것

| 프로그램 | 하는 일 |
|---|---|
| `tt-wind-setup.exe` | 설치, 업데이트, 제거를 모두 합니다. 파일 하나이고, 처음 한 번만 다시 시작합니다 |
| `ttwind-monitor` | 부하, 메모리, 전력, 클럭, 온도, 전류를 그래프로 보여 주고, 카드를 쓰는 프로그램도 알려 줍니다 |
| 작업 관리자 | 카드마다 NPU로 나옵니다(윈도우 11 24H2부터) |
| `tt-smi` | 명령 창에서 모든 카드를 보여 주고, JSON으로 저장하고, 문제를 찾고, 카드를 다시 시작합니다. 파이썬으로 된 원래 tt-smi가 느려서 러스트로 다시 만들었습니다([설명, 영어](tools/tt-smi/README.md)) |
| `ttwind-info` | 드라이버와 카드를 점검하고, 속도를 재고, 카드를 다시 시작합니다 |

드라이버만으로 AI 모델이 돌지는 않습니다. 이 드라이버를 쓰는 윈도우용 포트는 아래와 같습니다. 모두 pip으로 설치하거나 압축을 풀면
되고, 직접 빌드하지 않아도 됩니다.

| 포트 | 쓰는 곳 |
|---|---|
| [TT-Forge](https://github.com/SoakLab/tt-forge/blob/windows/windows/README.ko.md) | PyTorch, JAX, ONNX 모델을 고쳐 쓰지 않고 돌립니다 |
| [TT-NN과 TT-Train](https://github.com/SoakLab/tt-metal/blob/p150-windows/windows/README.ko.md) | 파이썬용 행렬·신경망 계산 함수와 학습 |
| [TT-WinBLAS](https://github.com/SoakLab/tt-winblas/blob/main/README.ko.md) | C, 포트란, NumPy, R 등에서 쓰는 행렬 계산 라이브러리(BLAS, LAPACK) |
| [TT-Lang](https://github.com/SoakLab/tt-lang/blob/windows/windows/README.ko.md) | 카드의 코어에서 돌 프로그램을 파이썬으로 직접 쓰기 |
| [tt-exalens](https://github.com/SoakLab/tt-exalens/blob/windows/windows/README.ko.md) | 카드의 코어와 메모리 들여다보기 |

**[무엇이 필요한가요](docs/which.ko.md)**: 하고 싶은 일마다 무엇을 설치하면 되는지, 어떤 버전끼리 맞는지 정리했습니다.

바탕이 되는 [tt-metal](https://github.com/SoakLab/tt-metal/tree/p150-windows)과
[tt-umd](https://github.com/SoakLab/tt-umd/tree/p100-p150)를 처음 윈도우로 옮긴 사람은 이 드라이버의 원본 제작자입니다.

## 어디까지 확인했나

100.4.11.0, 2026-12-29 기준입니다. "진짜 카드"는 펌웨어 19.18, 코어 120개의 p150a 한 장이고, 윈도우 11 PC 한 대의 PCIe Gen4
x4 슬롯에 꽂혀 있습니다. * 표가 있는 줄은 100.4.8.0에서 마지막으로 시험했습니다. 자세한 기록은 [docs/results.md](docs/results.md)(영어)에 있습니다.

| 항목 | 어디서 시험했나 | 결과 |
|---|---|---|
| 다시 시작 한 번으로 설치, "메모리 무결성"을 켠 채로 * | 진짜 카드 | 됨 |
| 100.4.8.0에서 업데이트(바로 앞의 시험판 100.4.10.1로 확인) | 진짜 카드 | 다시 시작하지 않고 바로 바뀜. 두 드라이버와 프로그램이 모두 새것이고, 옛 드라이버는 남지 않으며, 메모리 시험과 행렬 곱의 답이 맞음 |
| 제거 | 카드 없는 가상 컴퓨터 | 다시 시작한 뒤 남은 것 없음 |
| 카드 메모리 32.2GB를 채운 뒤 모두 되읽기 * | 진짜 카드 | 틀린 값 없음 |
| tt-umd 0.9.20 시험 909개(그 가운데 346개가 카드를 씀) | 진짜 카드 | 모두 통과. 초기화와 전력 한계 시험은 뺌 |
| tt-metal 예제 14개 * | 진짜 카드 | 모두 맞음 |
| ttnn으로 8192 x 8192 행렬 곱하기 * | 진짜 카드 | PC에서 계산한 답과 맞음, 짧게 돌릴 때 120~128 TFLOPS(HiFi4) |
| AI 모델 multilingual-e5-base(문장을 숫자로 바꾸는 모델) * | 진짜 카드 | 맞음, 1초에 3500~4100문장 |
| 계산 도중 프로그램을 강제로 끊기 | 진짜 카드 | 다음 계산이 맞음 |
| 카드가 프로그램의 메모리를 쓰는 도중에 그 프로그램을 끊기 | 진짜 카드 | 윈도우는 계속 돌고, 다음 계산이 맞음 |
| PC를 끄지 않고 카드만 다시 시작 | 진짜 카드 | 14번 넘게 했고 모두 됨 |
| PC 절전(S3) 몇 초에서 20초쯤 * | 진짜 카드 | 네 번 모두 됨. 돌던 계산은 사라짐 |
| 카드를 쓰는 프로그램이 없을 때 쉬기 | 진짜 카드 | 카드 전체 93~103W |
| 상태 창, 작업 관리자(NPU), `tt-smi` | 진짜 카드 | 됨 |
| 답을 멈춘 카드 | 진짜 카드. 멀쩡한 카드를 멈췄다고 알리기만 함 | 프로그램이 끝나고 PC는 계속 돌며, 초기화하면 다시 됨 |
| p100a, p300, 카드 여러 장 | 흉내 낸 카드 | 진짜 카드에서는 모름 |
| Wormhole 카드와 Galaxy 서버에서 `tt-smi` | 흉내 낸 카드 | 진짜 카드에서는 모름 |
| p150b, 윈도우 10, 최대 절전 모드, 몇 시간 절전, Gen5 x16 슬롯, 글을 쓰는 언어 모델 | 없음 | 해 보지 않음 |

**안 되는 것:** 리눅스에만 있는 tt-metal 도구와 예제 몇 개, 그리고 [아래](#리눅스-드라이버와-비교)에 적은
기능입니다.

**100.4.3.0은 쓰지 마세요.** 이 버전을 쓴 뒤 p150a가 계산을 못 하게 된 적이 있습니다
([무슨 일이 있었나, 영어](docs/results.md#100430)).

## 설치 전에 알아 둘 점

- 보안 부팅을 끄고 "테스트 서명"을 켜야 합니다. 그만큼 PC 보안이 약해집니다.
- 드라이버에 문제가 있으면 PC가 멈추거나 다시 시작될 수 있습니다.
- 보증이 없습니다. 이 드라이버를 써서 생긴 손해는 만든 사람들이 책임지지 않습니다([Apache-2.0](LICENSE) 7조와 8조).

## 설치

1. [배포판](../../releases)에서 `tt-wind-setup.exe`를 받습니다. 받은 파일이 맞는지 볼 수 있는 SHA-256 값도 거기에 있습니다.
   직접 만들려면 [빌드](#빌드)를 보세요.
2. 메인보드 설정(UEFI)에서 보안 부팅이 켜져 있으면 끕니다.
3. 작업하던 것을 저장하고 `tt-wind-setup.exe`를 실행합니다. 윈도우가 아는 회사의 서명이 없어서 경고가 나옵니다. "추가 정보"를
   누르고 "실행"을 누르면 됩니다.
4. 처음에는 다시 시작하라고 나옵니다. 꼭 "다시 시작"을 고르세요. 윈도우의 빠른 시작이 켜져 있으면, 시스템 종료 후 켜는
   것으로는 적용되지 않습니다. 관리자 계정으로 로그인하면 이어서 설치하고, 마지막에 카드 상태를 보여 줍니다.

![설치 프로그램](docs/images/tt-wind-setup.png)

잘 되었으면 마지막 자세한 내용에 `3 (message queue located)`, `Firmware errors : none`, `6 (verified - sysmem armed)`가
나옵니다. PCIe 타일은 p150이면 `x = 2`, p100이면 `x = 11`입니다. 카드를 쓰는 다른 프로그램이 없을 때 `ttwind-info bench`로
속도를 재 볼 수 있습니다. 1초쯤 걸리고, 쓴 자리는 원래 내용으로 되돌려 놓습니다.

**드라이버가 올라오지 않았다고 나올 때만:** Windows 보안 > 장치 보안 > 코어 격리에서 "메모리 무결성"을 끄고, 다시 시작한 뒤
설치 파일을 다시 실행합니다. 윈도우의 보호 기능 하나를 끄는 일입니다.
[마이크로소프트 문서](https://learn.microsoft.com/windows-hardware/drivers/install/the-testsigning-boot-configuration-option)에는
켜 둔 채로도 이런 서명의 드라이버가 올라간다고 되어 있지만, 비슷한 드라이버가 막힌 PC도 있었습니다.

**PC에서 바뀌는 것:** 테스트 서명을 켜고, 이 드라이버에 서명한 인증서를 PC가 믿도록 등록합니다(서명에 쓴 비밀 열쇠는 빌드할 때
바로 지웠습니다). `bin`과 `tt-smi`를 Path에 넣고, 시작 메뉴에 Tenstorrent 폴더를 만듭니다. 설치되는 파일은 이렇습니다.

```
C:\Program Files\Tenstorrent\
   README.md, LICENSE.txt, Uninstall.exe
   bin\       ttwind-monitor.exe, ttwind-info.exe, ttwind-taskmgr.exe(작업 관리자용 서비스)
   driver\    드라이버와 인증서. taskmgr\ 에는 작업 관리자용 드라이버
   tt-smi\    tt-smi.exe(설치 파일에 넣었을 때), 함께 든 부품들의 사용 조건 THIRD-PARTY.txt
C:\ProgramData\Tenstorrent\Logs\    설치 기록
```

실제 카드에서 써 보셨다면 설치 마지막에 나온 카드 상태를 [이슈](../../issues)로 알려 주세요.
`C:\ProgramData\Tenstorrent\Logs`의 가장 새 파일에도 남아 있습니다. 파일 맨 위에 PC와 계정 이름이 적혀 있으니 지우고 올려
주세요.

## 제거

시작 메뉴에서 "Tenstorrent 드라이버 제거"를 누르고, 끝나면 다시 시작합니다. 윈도우 설정의 "설치된 앱", 설치 프로그램의 "제거"
단추, 위 폴더의 `Uninstall.exe`도 같은 일을 합니다. 이 드라이버의 모든 버전, 등록한 인증서, `C:\Program Files\Tenstorrent`
폴더, Path와 시작 메뉴와 "설치된 앱"에 넣은 항목을 지우고, 테스트 서명과 메모리 무결성을 처음 상태로 되돌립니다. 그 폴더의
프로그램이 켜져 있으면 아무것도 바꾸지 않고 멈춥니다.

**100.4.8.0이나 그 전 판으로 돌아가려면 이 판을 먼저 제거하고** PC를 다시 시작하세요. 옛 설치 파일은 IOMMU 설정을 되돌리지
않는데, 그 설정이 남아 있으면 옛 드라이버는 카드에 PC 메모리를 내줄 수 없습니다.

**PC가 켜지지 않으면** 복구 화면이 나올 때까지 두세 번 껐다 켭니다. 문제 해결 > 고급 옵션 > 명령 프롬프트에서
`bcdedit /set {default} testsigning off`를 실행하면 윈도우가 이 드라이버 없이 켜지고, 그다음 `Uninstall.exe`로 지우면 됩니다.
전원을 끄고 카드를 뺀 뒤, 켜서 `Uninstall.exe`를 실행해도 됩니다.

## 쓸 때 알아 둘 점

**카드 상태 보기**

- 상태 창, `tt-smi`, `ttwind-info status`는 쉬는 카드를 깨우지 않습니다.
- 부하와 메모리 사용량은 카드를 쓰는 프로그램이 알려 주는 값입니다. 카드의 펌웨어(카드 안에서 도는 관리 프로그램)도 드라이버도
  이 값을 알 수 없습니다. [이 드라이버용 tt-metal](https://github.com/SoakLab/tt-metal/tree/p150-windows)은 알려 주고, 다른
  프로그램을 쓰면 둘 다 0으로 나옵니다. 그 0.86판은 부하만 알려 주므로 메모리 사용량은 0으로 보입니다
  ([까닭](https://github.com/SoakLab/tt-metal/blob/p150-windows/windows/changes.ko.md#1-윈도우)). 부하는 계산 코어가 하나라도 일한 시간의 비율입니다. 프로그램에서 알려 주는 방법은
  [docs/contract.md](docs/contract.md)(영어)에 있습니다.
- 작업 관리자의 그래프는 계산(Compute), 메모리 읽기와 쓰기(Memory read, Memory write), PC에서 카드로 복사(Copy to card),
  카드에서 PC로 복사(Copy from card)입니다. 한 번에 네 개가 보이고, 그래프 제목을 누르면 다른 것으로 바꿀 수 있습니다. 메모리와
  복사는 메모리와 슬롯이 낼 수 있는 최고 속도에 견준 비율입니다. 전용 메모리 사용량, 온도, 드라이버 버전, 꽂힌 자리도 보입니다.
- `ttwind-info check`는 카드에 문제가 있는지 봅니다. 슬롯, 윈도우에 남은 하드웨어 오류, 펌웨어, 메모리, 온도, 칩 안 통신망의
  204곳이 모두 답하는지를 확인합니다. `ttwind-info telemetry`는 펌웨어가 알려 주는 값을 모두 보여 줍니다.

**카드 다시 시작하기**

- `tt-smi -r`이나 `ttwind-info reset`은 PC를 끄지 않고 카드만 다시 시작합니다. 다른 프로그램이 카드를 쓰고 있으면 거절하고, 그
  프로그램은 계속 돕니다. p300에서는 항상 거절합니다.
- 다시 시작한 뒤 첫 프로그램은 카드의 이더넷이 준비될 때까지 길게는 40초쯤 기다립니다.
- 펌웨어 19.12보다 먼저 나온 tt-metal과 그 뒤에 나온 tt-metal을 바꿔 쓸 때는 카드를 다시 시작하거나 PC를 껐다 켜세요. 둘은 카드
  메모리로 가는 통로를 서로 다르게 닫아 두고, 그것이 그때까지 남습니다. **그냥 쓰면 계산 결과가 틀립니다.**

**절전, 카드 여러 장, 메시지**

- 계산하는 도중에 PC가 절전에 들어가면 그 계산은 이어지지 않습니다. 카드의 전원이 끊겨 메모리 내용이 사라지기 때문입니다. 이
  드라이버용 tt-metal을 쓰는 프로그램은 오류를 내고 끝나고, 다른 프로그램은 끝없이 기다릴 수 있어 직접 끝내야 합니다. 그 뒤 카드는
  바로 다시 쓸 수 있습니다.
- 카드가 여러 장이면 상태 창에 카드마다 번호 칸이 생기고, `tt-smi`에는 모두 함께 나오고, `ttwind-info card=2 status`처럼 골라서
  볼 수 있습니다. 설치 프로그램은 모든 카드를 확인합니다.
- `ttwind-info arcmsg`는 카드 재시작을 뺀 모든 메시지를 펌웨어에 그대로 전합니다. 뜻을 아는 것만 보내세요.

## Wormhole 카드와 Galaxy 서버

이 드라이버로 Wormhole 카드에서 계산하는 프로그램은 돌릴 수 없습니다. `tt-smi`로 온도, 클럭, 전력, 메모리, 펌웨어를 보고 카드를 다시
시작하는 것만 됩니다. 카드의 펌웨어는 18.4 이상이어야 합니다. 칩이 두 개인 n300은 PCIe 슬롯에 바로 이어진 칩만 보입니다.

Galaxy 서버(카드 32장이 든 Tenstorrent의 서버)에서는 어느 카드가 어느 칸에 있는지 보여 주고(`-glx_list_tray_to_device`), 서버의
관리 칩에 부탁해서 카드 32장을 한꺼번에 다시 시작합니다(`-glx_reset`, `-glx_reset_auto`).

모두 Tenstorrent의 문서를 보고 만들었고, 실물이 없어서 흉내 낸 카드로만 시험했습니다. 그래서 이런 카드를 다시 시작하는 명령은
`--untried`("시험 안 됨")를 붙여야만 실행됩니다. 이런 카드를 가지고 계시면 무엇이 되고 안 되는지
[이슈](https://github.com/SoakLab/tt-wind/issues)에 알려 주세요. 자세한 설명은 [tools/tt-smi](tools/tt-smi/README.md)(영어)에 있습니다.

## 카드에 프로그램의 메모리 빌려주기

100.4.11.0부터 카드가 프로그램의 메모리를 직접 읽고 쓸 수 있습니다. 이 기능이 없으면 모든 데이터가 드라이버의 자리를 거치고, PC의
프로세서가 한 번 더 복사합니다. PCIe가 빠른 PC에서는 전송보다 이 복사가 더 오래 걸릴 수 있습니다. PCIe 4.0 x4에서만 시험했으므로
Gen5 x16 슬롯에서 얼마나 빨라지는지는 모릅니다.

빌려주는 일에도 시간이 듭니다. 4KB 조각마다 자리를 고정하고 등록해야 해서, 여기서는 1GB에 0.5초쯤 걸렸습니다. 그래서 같은 메모리로
여러 번 전송할 때를 위한 기능입니다. 한 번만 전송한다면 복사가 더 빠릅니다. 윈도우용 TT-NN 0.86은 켜 달라고 하지 않으면
복사합니다([켜는 법](https://github.com/SoakLab/tt-metal/blob/p150-windows/windows/changes.ko.md#1-윈도우)).

윈도우 11 24H2 이상과 IOMMU가 필요합니다. IOMMU는 장치가 어느 메모리에 닿을 수 있는지 정하는 PC의 부품이고, BIOS에서 켭니다(AMD는
"IOMMU"나 "AMD-Vi", 인텔은 "VT-d"). 나머지는 드라이버를 설치할 때 저절로 됩니다. `ttwind-info`를 실행해 "Own memory: the card can reach
the memory of programs directly"라고 나오면 켜진 것입니다. IOMMU가 없으면 전과 똑같이 동작합니다. 드라이버는 IOMMU 없이는 메모리를
빌려주지 않습니다. 전송 도중에 프로그램이 끝나면 윈도우가 그 메모리를 다른 프로그램에 주는데, 카드가 거기에 쓰지 못하게 막는 것은
IOMMU뿐이기 때문입니다.

이 기능 때문에 카드가 시작되지 않는 등의 문제가 있으면, 관리자 PowerShell에서 아래를 실행하고 PC를 다시 시작하면 꺼집니다.

```powershell
Get-PnpDevice -PresentOnly | Where-Object InstanceId -like 'PCI\VEN_1E52*' | ForEach-Object {
    Set-ItemProperty "HKLM:\SYSTEM\CurrentControlSet\Enum\$($_.InstanceId)\Device Parameters\DMA Management" RemappingSupported 0
}
```

## 원본에서 바뀐 점

Blackhole 칩에는 PCIe 연결이 두 개 있습니다. p100은 1번, p150은 0번을 쓰는데, 칩의 관리 프로세서(ARC)로 바로 가는 길은 1번에만
있습니다. p150에서 그 주소는
[쓰면 안 되는 자리](https://github.com/tenstorrent/tt-isa-documentation/blob/main/BlackholeA0/PCIExpressTile/README.md)입니다.
이제 드라이버가 카드가 어느 연결을 쓰는지 먼저 확인하고, p150에서는 그 자리를 건드리지 않습니다.

**리눅스 드라이버처럼 동작합니다**

- 카드의 펌웨어가 켜질 때까지 최대 60초를 기다립니다(전에는 0.5초).
- 답하지 않는 카드에는 확인과 재시작만 허용합니다.
- 펌웨어의 늦은 답을 다음 질문의 답으로 착각하지 않습니다.
- 드라이버가 멈출 때는, 카드가 쓰던 PC 메모리를 윈도우에 돌려주기 전에 카드의 접근부터 막습니다.

**더 안전합니다**

- p150은 카드의 펌웨어에 부탁해서 재시작합니다. 원본의 방법을 쓰면 PC 전원을 껐다 켤 때까지 진짜 p150a에 연결할 수 없었습니다
  ([다른 윈도우 드라이버](https://github.com/Enigma-Labs-Technology/tt-win-kmd/blob/main/CHANGELOG.md)의 시험).
- 카드나 PC를 멈출 수 있는 메모리 창 설정 세 가지는 거절하지 않고 가장 가까운 안전한 설정으로 바꿔 넣습니다
  ([목록, 영어](docs/contract.md#window-settings-that-the-driver-replaces)).
- PC가 절전에 들어갈 때 프로그램과 카드의 연결을 먼저 끊고, 깨어난 뒤 다시 열게 합니다. 전원이 없는 카드를 읽으면 PC가 멈출 수
  있기 때문입니다.
- 카드는 드라이버가 마련한 메모리로 길이 나 있을 때만 PC 메모리에 닿을 수 있습니다. IOMMU를 켜면(위의 설명) 윈도우도 카드가
  빌린 메모리에만 닿게 막습니다.
- 답을 멈춘 카드는 한 번 더 읽을 때마다 PC까지 멈출 수 있습니다. 프로그램이나 드라이버가 그런 카드를 알아채면 모든 프로그램에서
  바로 카드를 거둬들입니다. 프로그램은 오류를 받거나 끝나고, PC는 계속 돕니다.
- 전원 플러그가 덜 꽂힌 것을 알려 줍니다.

**더 빠릅니다**

- 카드가 PC 메모리를 한 번에 512바이트가 아니라 4096바이트씩 읽습니다.
- 카드가 프로그램의 메모리를 복사 없이 직접 읽고 쓸 수 있습니다. 같은 메모리를 여러 번 쓸 때 도움이 됩니다([설명](#카드에-프로그램의-메모리-빌려주기)).
- 프로그램이 늘 쓰는 메모리 창 옮기기는 줄을 서지 않고 바로 처리합니다.
- 펌웨어의 답을 기다릴 때 최대 15ms씩 쉬던 것이 몇 마이크로초로 줄었습니다.

**쉴 때 전기를 덜 씁니다**

- 카드를 쓰는 프로그램이 없으면 5초 뒤에 재우고, 다시 열면 먼저 깨웁니다. Tenstorrent의 리눅스 드라이버도 그렇게 합니다.
- 19.0보다 오래된 펌웨어는 계산 코어를 끄지 않아서 드라이버가 대신 끕니다. 코어의 프로세서가 멈춰 있을 때만 끄므로, 프로그램을
  강제로 끊은 뒤에는 끄지 않습니다.
- 강제로 끊긴 프로그램이 카드를 최고 클럭에 남겨 두지 않습니다.

**윈도우와 잘 맞습니다**

- 설치 창과 상태 창은 윈도우 표시 언어를 따라 영어, 한국어, 일본어, 중국어(간체, 번체), 독일어, 프랑스어, 스페인어로
  나옵니다(`tools/common/languages.txt`). 설치 창의 자세한 내용은 영어나 한국어로 나옵니다.
- 장치 관리자에서 "시스템 장치"가 아니라 윈도우의 AI 계산 장치 분류("Neural processors")에 p100a, p150a, p150b, p300a, p300b,
  p300c 같은 이름으로 나옵니다. 그 밖의 Blackhole 보드는 일반 이름으로 나옵니다.
- p300은 칩이 두 개라서 장치도 두 개로 나옵니다. 재시작은 두 칩을 함께 꺼 버리므로 드라이버가 거절합니다.
- 카드의 일은 작업 관리자가 지켜보는 윈도우 그래픽 기능을 거치지 않습니다. 그래서 작은 드라이버 두 개와 서비스(`taskmgr/`)가
  숫자를 전해 줍니다. 카드는 건드리지 않고, 장치 관리자에는 카드가 하나로만 나옵니다.
- `ttwind-info check`는 tt-metal의 리눅스용 점검 도구 `kmd_triage`에서 읽기만 하는 점검을 옮긴 것입니다.

## 리눅스 드라이버와 비교

[docs/contract.md](docs/contract.md)(영어)에 Tenstorrent의 리눅스 드라이버([tt-kmd](https://github.com/tenstorrent/tt-kmd)
2.14.1-pre)와 나란히 견준 표가 있습니다. 여기에 없는 것은 이렇습니다.

- 카드 메모리를 보는 4GiB짜리 창. 대신 2MiB짜리 201개로 메모리 전체에 닿습니다.
- IOMMU 없이 카드가 프로그램의 메모리에 바로 닿는 기능. IOMMU가 없으면 모든 프로그램이 함께 쓰는 최대 1GiB짜리 자리 하나를 씁니다.
- 카드의 펌웨어가 멈추면 스스로 재시작하는 기능. p150에서는 그 펌웨어가 재시작을 맡습니다.
- 프로그램마다 다른 전력 설정. 리눅스에서 아무것도 따로 부탁하지 않은 프로그램처럼, 드라이버가 도는 동안 카드의 각 부분이 켜져 있습니다.
- 사건 알림, 펌웨어 기록, 상태 값을 읽는 파일.
- 카드끼리 바로 주고받는 기능(dma-buf P2P)과 RDMA.

## 빌드

1. [Visual Studio 2022 Build Tools](https://visualstudio.microsoft.com/visual-cpp-build-tools/)를 "C++를 사용한 데스크톱 개발"
   항목과 함께 설치합니다. tt-smi도 만들려면 [Rust](https://rustup.rs)를 설치합니다.
2. 이 폴더에서 PowerShell을 열고 실행합니다.

   ```powershell
   powershell -ExecutionPolicy Bypass -File tools\tt-smi\build.ps1                # tt-smi도 만들 때만
   powershell -ExecutionPolicy Bypass -File setup\build.ps1 -TtSmi build\tt-smi   # tt-smi가 없으면 -TtSmi를 뺍니다
   ```

`build\package`에 `tt-wind-setup.exe`가 생깁니다. Microsoft의 드라이버 개발 도구 약 310MB를 nuget.org에서 받고(Microsoft의 사용
조건을 따릅니다), 흉내 낸 카드(`tests/board-sim`)로 드라이버 전체를 시험하고, 이 PC에서 만든 인증서로 서명합니다. 설치된 윈도우
드라이버 키트와 MSBuild로 만드는 방법은 [docs/building.md](docs/building.md)(영어)에, 프로그램과 카드 사이에서 이 드라이버가 하는
일은 [영어 README](README.md#building)에 있습니다.

## 사용 조건

Apache-2.0입니다([LICENSE](LICENSE)). 원본 드라이버는 [InputNamePlz](https://github.com/InputNamePlz/tt-wind)가 만들었고, 여기서
고친 파일에는 맨 위에 적어 두었습니다. `tools/tt-smi`는 새로 만들었지만 명령, JSON 모양, 값을 읽는 규칙은 Tenstorrent의
[tt-smi](https://github.com/tenstorrent/tt-smi)(Apache-2.0)를 따랐습니다. 100.4.8.0까지의 설치 파일에는 그 tt-smi가 들어
있습니다. 함께 든 부품들의 사용 조건은 `tt-smi\THIRD-PARTY.txt`에 있습니다. Tenstorrent와
Blackhole, Wormhole, Galaxy는 Tenstorrent의 이름이며, 어떤 카드용인지 알리려고만 썼습니다.
