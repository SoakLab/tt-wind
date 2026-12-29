# Which parts you need

All of this is for **Windows 11**. Everybody needs the driver. After that, most people need one more thing.
[한국어](which.ko.md)

## By what you want to do

| You want to | Install, after the driver | Files to get |
|---|---|---|
| See the card's load, temperature and power, or restart it | nothing more | they come with the [driver](https://github.com/SoakLab/tt-wind) (1 MB) |
| Speed up NumPy, SciPy, R, C, C++, C# or Fortran programs that calculate with large matrices | [tt-winblas](https://github.com/SoakLab/tt-winblas) | one zip (173 MB). Nothing else, not even Python |
| Run a model written in PyTorch, JAX or ONNX | [tt-forge](https://github.com/SoakLab/tt-forge/tree/windows/windows) | `ttnn`, `ttnn-sfpi`, `tt-forge-windows` (223 MB) |
| Write matrix and neural network programs for the card in Python | [TT-NN](https://github.com/SoakLab/tt-metal/tree/p150-windows/windows) | `ttnn`, `ttnn-sfpi` (183 MB) |
| Train models on the card | [TT-Train](https://github.com/SoakLab/tt-metal/tree/p150-windows/windows#tt-train) | `ttnn`, `ttnn-sfpi`, `ttml` (184 MB) |
| Write what each core of the card does, in Python | [tt-lang](https://github.com/SoakLab/tt-lang/tree/windows/windows) | `ttnn`, `ttnn-sfpi`, `tt-lang` (203 MB) |
| Write programs for the card in C++ | [tt-metal](https://github.com/SoakLab/tt-metal/tree/p150-windows/windows#build) | its source, to build it yourself |
| Look into the memory and registers of the card, or find out why a kernel hangs | [tt-exalens](https://github.com/SoakLab/tt-exalens/tree/windows/windows) | `tt-umd`, `tt-exalens` (2 MB) |

Not sure? For numbers and matrices take tt-winblas, for AI models take tt-forge.

The files are on the page "Releases" of each repository: `ttnn`, `ttnn-sfpi` and `ttml` at
[tt-metal](https://github.com/SoakLab/tt-metal/releases), `tt-umd` also at [tt-exalens](https://github.com/SoakLab/tt-exalens/releases).
Each guide has the command that installs them. `pip` gets the usual packages, such as NumPy and PyTorch, by itself.

## What stands on what

```
tt-wind, the driver
├── tt-winblas            BLAS and LAPACK. Has all it needs inside
├── tt-umd                talks to the driver
│   └── tt-exalens        looks into the card
└── tt-metal: TT-NN       has a tt-umd of its own inside
    ├── TT-Train          training
    ├── tt-lang           your own kernels
    └── tt-forge          AI models. Has the compiler of tt-mlir inside
```

Two parts are hardly ever installed for themselves:

- **tt-umd** is the way from every program to the driver. Get it for tt-exalens, or to write a tool of your own.
- **tt-mlir** is the compiler that turns a model into calculations for the card. It is inside `tt-forge-windows`, so it has no
  package. Its repository is for those who want to change the compiler.

## Versions that fit together

| Part | Version | Needs exactly | Python |
|---|---|---|---|
| tt-wind | 100.4.11.0 | Windows 11 | none |
| tt-winblas | 0.6.0 | | none; 3.10 or later for its Python package |
| ttnn | 0.86.0.dev20261228+windows1 | ttnn-sfpi 8.7.0+windows1, the compiler for the card | 3.13 |
| ttml (TT-Train) | 0.86.0.dev20261228+windows1 | the same ttnn | 3.13 |
| tt-umd | 0.9.20+windows1 | | 3.13 |
| tt-exalens | 0.4.6+windows1 | tt-umd 0.9.20 | 3.13 |

**TT-Forge and tt-lang need the ttnn before it.** They were tested with this set only, and `pip` checks it:

| Part | Version | Needs exactly | Python |
|---|---|---|---|
| ttnn | [0.81.0.dev20261017+windows2](https://github.com/SoakLab/tt-metal/releases/tag/v0.81.0.dev20261017-windows2) | ttnn-sfpi 7.88.0+windows1 | 3.13 |
| ttml (TT-Train) | 0.81.0.dev20261017+windows2 | the same ttnn | 3.13 |
| tt-forge-windows | 0.1.0+windows1 | the same ttnn | 3.13 |
| tt-lang | 1.1.9.dev111+windows1 | the same ttnn | 3.13 |

- Make a Python environment for each of the two sets. If you go from one ttnn to the other, run `ttwind-info reset` once
  before the first program.
- Take these packages from the releases here. The `ttnn`, `tt-lang`, `tt-umd` and `tt-exalens` of PyPI are for Linux only.
- `tt-smi` comes with the driver. Leave the one of PyPI out: it asks for another tt-umd.

## How often they are renewed

tt-wind, tt-umd, TT-NN with TT-Train, and tt-winblas follow Tenstorrent's new versions from time to time; corrections of wrong
results or hangs come sooner. tt-exalens follows tt-umd. TT-Forge, tt-lang and tt-mlir stay as they are, with the ttnn that
they were tested with, until somebody needs more: please open an issue.

## If you build from source

| To build | You also need |
|---|---|
| tt-wind | nothing of the others |
| tt-umd | nothing of the others |
| tt-exalens | nothing of the others; tt-umd to run it |
| tt-metal | nothing of the others: its tt-umd comes as a submodule. WSL, to build the compiler for the card |
| tt-winblas | tt-metal, built, and OpenBLAS |
| tt-lang | tt-metal, built, and LLVM |
| tt-mlir | LLVM, which its script gets |
| tt-forge | the two programs of tt-mlir, built |

All these are community projects, not made or supported by Tenstorrent. Except for tt-wind and tt-winblas they are ports of
Tenstorrent's own programs.
