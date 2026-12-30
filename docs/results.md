# Results on a p150a

What was measured and tried on the one real card, up to 2026-12-29. The [README](../README.md#what-has-been-tested) has
the short table. The card was in a slot that gives it PCIe Gen4 x4, 7.9 GB/s. It can do Gen5 x16.

## Speed

| `ttwind-info bench` | Result |
|---|---|
| Write to the card's memory | 5.5 to 5.7 GB/s |
| Read 4 bytes | 0.93 to 0.99 us |
| Aim a memory window | 1.3 to 1.5 us |

## Power

Of the whole card, as it reports it, with firmware 18.10 and nothing running. At rest with 19.18: 93 to 100 W.

| State | Power |
|---|---|
| Highest clock left behind by a program that ended without lowering it | 199 W |
| Idle, but held open by a program | 138 to 144 W |
| At rest | 111 to 118 W |

The card also rests while only the monitor is open. Large matrix multiplications with ttnn, checked against the PC, ran at
up to 300 W.

## Load and memory in use

With 100.4.7.0 and the [tt-metal for this driver](https://github.com/SoakLab/tt-metal/tree/p150-windows), a program that
kept the cores at work all the time was shown with a load of 97 to 98 %, one that worked for 32 % of the time with 30 to
31 %, and 8 GB of data as 8.0 GB. That was version 0.81 of it. With 0.86 the load is shown and the memory reads 0.

## Memory

32.2 GB, nearly all of the card's memory, was filled and then read back without an error (firmware 19.18).

## Reset without restarting the PC

With firmware 19.18 it worked all 14 times: ten with `ttwind-info` and Tenstorrent's tt-smi, four with the tt-smi of this
repository. Some were right after a program was killed in the middle of a calculation. Calculations were right afterwards.
While a program was calculating, the reset was refused and the program went on.

## A card that has stopped answering

Nobody has made a real card hang for this. A program told the driver that a healthy card hangs, and the driver believes it without
looking (100.4.10.1, a test version that was not released, and 100.4.11.0). A program that was calculating lost the card and ended 0.1 to 2 seconds later with an access violation. Programs that
opened the card then got an error at once. After `ttwind-info reset` the calculations were right again. This was
done three times with each version.

## Sleep of the PC (S3)

Tried four times, for a few seconds to about 20, three of them in the middle of a calculation. That calculation is lost;
the ones after it were right.

## Killed programs

A program was killed three times in the middle of a calculation; each time the card rested (113 to 114 W) and then
calculated again with the right result (100.4.4.0). 100.4.5.0 and 100.4.7.0 passed the same test, 100.4.5.0 with the card
monitor open.

100.4.10.1 and 100.4.11.0 passed it too, with the IOMMU on: killed three times each, at more than 200 W.

### While the card uses the program's own memory

100.4.10.1 and 100.4.11.0, Windows 11 26H2, an AMD IOMMU, PCIe Gen4 x4. Where a row has two numbers, the second is for 100.4.11.0. Each core reads 4 KB from the program's memory and writes them back to another
place there, over and over.

| What | How often | Result |
|---|---|---|
| The program is killed, and the cores go on for 2 to 10 seconds, up to eight of them, 14 GB/s with both directions together | 3 | Windows goes on; the next calculation is right |
| The memory is taken back while eight cores copy | 40 | taking it back takes 0.7 to 0.9 ms, and after that no value changed any more. During that time a core can already read `0xFFFFFFFF` and still write it |
| A program ends with 256 MiB lent, after it gave its handle to another program | 105, then 100 | the other program can use the handle |
| A program is killed while six threads lend and take back memory | 105, then 100 | nothing left behind |
| A TT-NN 0.86 program that lends the memory of its tensors is killed during uploads and downloads of 64 MB (100.4.11.0) | 6 | the next program transfers and calculates right |

### 100.4.3.0

It gave the right results after rest at first, but later the same day the compute units of the p150a stopped answering:
every calculation hung, while copying data still worked. The likely cause, not proven yet, is that this version stopped
the processors of cores that were still calculating for a killed program. 100.4.4.0 never stops them.

## tt-umd

262 test cases of [tt-umd](https://github.com/SoakLab/tt-umd/tree/p100-p150) passed, and none failed, first with driver
100.4.2.0 and firmware 18.10, later again with firmware 19.18. Some of them need no card. The others covered memory
windows, all DRAM channels, host memory, the firmware, the clock, and small programs on the RISC-V cores.

Tests that reset the card or change its power limit were left out, and 45 were skipped, many of them because they are for
other cards. The 14 tests of memory windows only ran with a version check in the test switched off, because tt-umd reports
the driver version as 0.0.0 on Windows.

tt-umd 0.9.20 with driver 100.4.11.0 and firmware 19.18: 909 test cases passed, 346 of them on the card, and none failed. 121 were
skipped, and the ones that reset the card or change its power limit were left out again.

## Memory Integrity

The driver loaded with Memory Integrity on, after one restart.
