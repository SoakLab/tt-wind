# 무엇이 필요한가요

모두 **윈도우 11**용입니다. 드라이버는 누구에게나 필요합니다. 그다음에는 대부분 하나만 더 있으면 됩니다.
[English](which.md)

## 하고 싶은 일로 고르기

| 하고 싶은 일 | 드라이버 다음에 설치할 것 | 받을 파일 |
|---|---|---|
| 카드의 사용률, 온도, 전력을 보거나 카드를 다시 시작하기 | 더 없음 | [드라이버](https://github.com/SoakLab/tt-wind/blob/p100-p150/README.ko.md)에 들어 있음 (1MB) |
| 큰 행렬을 계산하는 NumPy, SciPy, R, C, C++, C#, 포트란 프로그램을 빠르게 하기 | [tt-winblas](https://github.com/SoakLab/tt-winblas/blob/main/README.ko.md) | zip 하나 (173MB). 파이썬도 필요 없음 |
| PyTorch, JAX, ONNX로 된 AI 모델 돌리기 | [tt-forge](https://github.com/SoakLab/tt-forge/blob/windows/windows/README.ko.md) | `ttnn`, `ttnn-sfpi`, `tt-forge-windows` (223MB) |
| 카드에서 도는 행렬·신경망 프로그램을 파이썬으로 짜기 | [TT-NN](https://github.com/SoakLab/tt-metal/blob/p150-windows/windows/README.ko.md) | `ttnn`, `ttnn-sfpi` (183MB) |
| 카드에서 모델 학습하기 | [TT-Train](https://github.com/SoakLab/tt-metal/blob/p150-windows/windows/README.ko.md) | `ttnn`, `ttnn-sfpi`, `ttml` (184MB) |
| 카드의 코어 하나하나가 할 일을 파이썬으로 짜기 | [tt-lang](https://github.com/SoakLab/tt-lang/blob/windows/windows/README.ko.md) | `ttnn`, `ttnn-sfpi`, `tt-lang` (203MB) |
| 카드용 프로그램을 C++로 짜기 | [tt-metal](https://github.com/SoakLab/tt-metal/blob/p150-windows/windows/README.ko.md) | 소스를 받아 직접 빌드 |
| 카드의 메모리와 레지스터를 들여다보거나, 카드용 프로그램이 멈춘 까닭 찾기 | [tt-exalens](https://github.com/SoakLab/tt-exalens/blob/windows/windows/README.ko.md) | `tt-umd`, `tt-exalens` (2MB) |

잘 모르겠으면 숫자와 행렬 계산에는 tt-winblas, AI 모델에는 tt-forge를 고르세요.

파일은 저장소마다 있는 "Releases" 쪽에서 받습니다. `ttnn`, `ttnn-sfpi`, `ttml`은 [tt-metal](https://github.com/SoakLab/tt-metal/releases)에,
`tt-umd`는 [tt-exalens](https://github.com/SoakLab/tt-exalens/releases)에도 있습니다. 설치 명령은 각 안내문에 있습니다.
NumPy, PyTorch 같은 흔한 꾸러미는 `pip`가 알아서 받습니다.

## 무엇이 무엇 위에서 도나요

```
tt-wind  드라이버
├── tt-winblas            행렬 계산 라이브러리(BLAS, LAPACK). 필요한 것이 모두 들어 있음
├── tt-umd                드라이버와 이야기하는 부분
│   └── tt-exalens        카드 들여다보기
└── tt-metal: TT-NN       자기 몫의 tt-umd가 안에 들어 있음
    ├── TT-Train          학습
    ├── tt-lang           카드용 프로그램 직접 짜기
    └── tt-forge          AI 모델. tt-mlir의 컴파일러가 안에 들어 있음
```

따로 설치할 일이 거의 없는 것이 둘 있습니다.

- **tt-umd**: 모든 프로그램이 드라이버로 가는 통로입니다. tt-exalens를 쓰거나 도구를 직접 만들 때 받으세요.
- **tt-mlir**: AI 모델을 카드가 할 계산으로 바꾸는 컴파일러입니다. `tt-forge-windows`에 들어 있어서 따로 받는 꾸러미가 없습니다.
  저장소는 컴파일러를 고치려는 분을 위한 것입니다.

## 서로 맞는 버전

| 부분 | 버전 | 꼭 필요한 것 | 파이썬 |
|---|---|---|---|
| tt-wind | 100.4.11.0 | 윈도우 11 | 필요 없음 |
| tt-winblas | 0.6.0 | | 필요 없음. 파이썬 꾸러미를 쓰면 3.10 이상 |
| ttnn | 0.86.0.dev20261228+windows1 | ttnn-sfpi 8.7.0+windows1 (카드용 컴파일러) | 3.13 |
| ttml (TT-Train) | 0.86.0.dev20261228+windows1 | 같은 ttnn | 3.13 |
| tt-umd | 0.9.20+windows1 | | 3.13 |
| tt-exalens | 0.4.6+windows1 | tt-umd 0.9.20 | 3.13 |

**TT-Forge와 tt-lang은 그 앞의 ttnn을 씁니다.** 아래의 짝으로만 시험했고, `pip`가 이것을 검사합니다.

| 부분 | 버전 | 꼭 필요한 것 | 파이썬 |
|---|---|---|---|
| ttnn | [0.81.0.dev20261017+windows2](https://github.com/SoakLab/tt-metal/releases/tag/v0.81.0.dev20261017-windows2) | ttnn-sfpi 7.88.0+windows1 | 3.13 |
| ttml (TT-Train) | 0.81.0.dev20261017+windows2 | 같은 ttnn | 3.13 |
| tt-forge-windows | 0.1.0+windows1 | 같은 ttnn | 3.13 |
| tt-lang | 1.1.9.dev111+windows1 | 같은 ttnn | 3.13 |

- 두 짝은 파이썬 환경을 따로 만들어 설치하세요. 쓰던 ttnn을 다른 쪽으로 바꿀 때는 첫 프로그램 전에 `ttwind-info reset`을 한 번
  실행하세요.
- 꾸러미는 여기 저장소의 Releases에서 받으세요. PyPI에 있는 `ttnn`, `tt-lang`, `tt-umd`, `tt-exalens`는 리눅스용뿐입니다.
- `tt-smi`는 드라이버와 함께 설치됩니다. PyPI의 것은 다른 tt-umd를 요구하므로 넣지 마세요.

## 얼마나 자주 새 판이 나오나요

tt-wind, tt-umd, TT-NN과 TT-Train, tt-winblas는 Tenstorrent의 새 판을 때때로 따라갑니다. 틀린 답이나 멈춤을 고치는 것은 그보다 먼저
냅니다. tt-exalens는 tt-umd에 맞춥니다. TT-Forge, tt-lang, tt-mlir은 함께 시험한 ttnn과 짝을 맞춰 지금 판에 두고, 필요한 분이 있으면
고칩니다. 필요하시면 이슈로 알려 주세요.

## 소스로 직접 빌드한다면

| 빌드할 것 | 더 필요한 것 |
|---|---|
| tt-wind | 다른 저장소는 필요 없음 |
| tt-umd | 다른 저장소는 필요 없음 |
| tt-exalens | 다른 저장소는 필요 없음. 돌릴 때 tt-umd |
| tt-metal | 다른 저장소는 필요 없음(tt-umd는 하위 저장소로 따라옴). 카드용 컴파일러를 만들 때 WSL |
| tt-winblas | 빌드한 tt-metal, OpenBLAS |
| tt-lang | 빌드한 tt-metal, LLVM |
| tt-mlir | LLVM (스크립트가 받음) |
| tt-forge | 빌드한 tt-mlir의 프로그램 두 개 |

모두 개인이 만드는 공개 프로젝트이고 Tenstorrent가 만들거나 지원하지 않습니다. tt-wind와 tt-winblas를 뺀 나머지는 Tenstorrent의 프로그램을
윈도우용으로 옮긴 것입니다.
