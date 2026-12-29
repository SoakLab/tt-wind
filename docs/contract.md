# The userspace contract

What tt-umd needs from the kernel, distilled from tt-kmd (v2.11.x, IOCTL API v2) and
tt-umd's usage of it. `tt-kmd/test/` is the executable spec for the Linux side.

## Consumed via tt-kmd-lib (`tt-umd/tt-kmd-lib/src/tt_kmd_lib.c` — the file we replace)

- open/close per-chip device, exclusive-open mode
- device info: vendor/device/subsystem IDs, BDF, PCI domain, max DMA buf size
- driver version query
- BAR mapping discovery (BAR0/2/4, UC and WC flavors) + mmap
- TLB windows: allocate (sized), configure (NOC addr/coords/ordering/mcast), mmap UC/WC, free
- coherent DMA buffer alloc + mmap
- user page pinning → IOVA/NOC address (IOMMU/DMA-remapping path; preferred over hugepages)
- reset (with all user mappings revoked/zapped by the driver)
- power state (per-fd, aggregated across handles)
- 64-slot advisory inter-process locks
- NOC cleanup write registered for crash cleanup on handle close
- ARC/SMC firmware mailbox (POST/POLL/ABANDON)
- kernel-mediated scalar NOC read/write (reset-safe)

## Side channels tt-umd uses OUTSIDE tt-kmd-lib (need new shim entry points on Windows)

- direct BAR0/BAR2 mmap on its own fd (`pci_device.cpp`) — including writing TLB config
  registers from user space through BAR0
- sysfs reads: numa_node, revision, iommu_group/type, raw PCI config space, KMD version,
  slot mapping → Windows: SetupAPI / device properties
- device enumeration by listing `/dev/tenstorrent/` → Windows: device interface GUID +
  `CM_Get_Device_Interface_List`

## Not required (absent from the Linux design too)

- user-visible interrupt/event delivery (single MSI is driver-internal)
- read/write on the device node
- any DMA engine abstraction — bulk data moves through user-mapped TLB windows

## Deliberately dropped for v1

- EXPORT_TLB_DMABUF (RDMA P2P), MAP_PEER_BAR, hugepage semantics (use pinning instead),
  legacy reset flags, Grayskull

## Linux and Windows side by side

Added in the p150 fork, 2026-12-26: what tt-kmd 2.14.1-pre (c1ee960) offers to programs, and what
takes its place here. `driver/ttwind_ioctl.h` describes each call in full.

| What | tt-kmd | tt-wind |
|---|---|---|
| Finding a card | `/dev/tenstorrent/N`, created once the firmware is ready | device interface `GUID_DEVINTERFACE_TTWIND`, there at once; until the firmware is ready, calls that need the card fail with `ERROR_NOT_READY` |
| Identity | `GET_DEVICE_INFO`, sysfs | `GET_DEVICE_INFO`; the PCI domain is always 0 |
| PCIe link | sysfs | `LINK_STATUS` |
| Clock, power, temperatures | sysfs, hwmon | `TELEMETRY`: the firmware's table up to entry 63, and whether the card rests. `TELEMETRY_LIST`: all entries, with their numbers |
| Traffic | sysfs: `pcie_perf_counters`, the raw counters of the PCIe tile | `TRAFFIC`: 64-byte words to and from the card, and in and out of its memory, added up by the driver. While the card is awake, each call reads registers of the memory tiles, which answer wrongly when two ask them at once (BH-50 in tt-isa-documentation, NoC/MemoryMap.md). A program that reads the network registers of a memory tile itself should do so while nothing watches the card. Data in the memory is not affected |
| Load and memory in use | not in the driver | `SET_USE`: a program tells what it uses, about once a second. `GET_USE`: the sum over all open handles. The driver only passes the numbers on |
| Watching without waking the card | sysfs files need no open device | open the device with `\monitor` after its name; only `GET_DEVICE_INFO`, `LINK_STATUS`, `TELEMETRY`, `TELEMETRY_LIST`, `TRAFFIC` and `GET_USE` work on such a handle |
| BARs | `QUERY_MAPPINGS`, then `mmap` | `MAP_BAR`, `UNMAP_BAR`; at most 8 MiB per call |
| Open handles when the PC sleeps | kept; Linux freezes the programs first | ended, and their mappings of the card taken away, because Windows lets the programs run on; requests fail with `ERROR_DEVICE_REMOVED`, as after a reset, until the program opens the card again |
| TLB windows | `ALLOCATE_TLB`, `CONFIGURE_TLB`, `mmap`, `FREE_TLB`; 2 MiB and 4 GiB | `ALLOCATE_TLB`, `CONFIGURE_TLB`, `MAP_TLB`, `FREE_TLB`; 2 MiB |
| Aiming a window quickly | tt-umd writes the registers itself, through BAR0 | `CONFIGURE_TLB` runs on the caller's thread, not in the queue |
| Host memory for the card | `PIN_PAGES`, `UNPIN_PAGES`, `ALLOCATE_DMA_BUF`, `FREE_DMA_BUF` | `PIN_MEMORY`, `UNPIN_MEMORY`: up to 4 GiB of a program's own memory at a time, only while Windows keeps the card behind the IOMMU (`TTWIND_DEVICE_CAN_PIN` in `GET_DEVICE_INFO` says so). The address is contiguous for the card and has nothing to do with the outbound window. A pin ends with `UNPIN_MEMORY`, with its handle or with the process that made it, whichever comes first; from then on the IOMMU stops the card. A reset is refused while pins exist. Also one buffer of up to 1 GiB for all programs, with or without an IOMMU: `QUERY_SYSMEM`, `MAP_SYSMEM` |
| Firmware messages | `SMC_MSG`: post, poll, abandon | `SMC_MSG`: one call, which waits up to a second for its own reply; the reset message (0x56) only through `RESET_DEVICE` |
| Reset | `RESET_DEVICE`, the caller chooses how | `RESET_DEVICE` chooses by board, `POST_RESET` brings the card back. Not on a p300, whose two chips would both go: `ERROR_NOT_SUPPORTED`. With `TTWIND_RESET_BY_OTHERS` the driver only prepares the card and somebody else triggers the reset, as `USER_RESET` does in tt-kmd |
| Wormhole | everything | an interface of its own, `GUID_DEVINTERFACE_TTWIND_WORMHOLE`, with `GET_DEVICE_INFO`, `LINK_STATUS`, `TELEMETRY`, `TELEMETRY_LIST`, `RESET_DEVICE` and `POST_RESET`; never tried on a real card |
| Power | `SET_POWER_STATE`, added up over all open handles; rest once nobody asks for anything (at once on Blackhole, after 5 s on Wormhole) | the same, always after 5 s. Before the rest it also takes back the highest clock that a killed program has left behind. Firmware before 18.12 has no power message, and 18.12 leaves the compute cores alone: before 19.0 the driver stops the clock of the compute cores by itself and starts it again before an open returns. The cores keep their state. It does so only when the processors of all cores are stopped already, so not after a program was killed. The GDDR interface stays on. tt-kmd does nothing with such firmware |
| Locks between programs | `LOCK_CTL` | named mutexes in tt-kmd-lib |
| A hung card | identification and reset only | the same; everything else fails with `ERROR_DEVICE_REINITIALIZATION_NEEDED`. It also holds for a card that hangs while it is in use: a program reports it with `REPORT_HANG`, or the driver notices by itself, and all programs lose their mappings of the card |
| Diagnosis | sysfs, debugfs | `ARC_STATUS`, `SYSMEM_STATUS`; `ttwind-info check` makes the checks of tt-metal's `kmd_triage` that only read |
| Not here | `GET_DRIVER_INFO`, `NOC_READ`, `NOC_WRITE`, `SET_NOC_CLEANUP`, `MAP_PEER_BAR`, `EXPORT_TLB_DMABUF`, `READ_EVENTS`, the firmware's log, telemetry in sysfs | |

## How many compute cores a card has

Never a fixed number. The firmware decides at its start and says so in telemetry entry 34
(`TAG_ENABLED_TENSIX_COL`, one bit for each of the 14 columns of 10 cores):

| Card | Firmware | Cores |
|---|---|---|
| p150a, p150b | before 19.5.0 | up to 140 |
| p150a, p150b | 19.5.0 and later | 120, also on cards that had 140 |
| p100a | any | 120 |
| p300a, p300b, p300c | any | 120 on each of the two chips |

It leaves out broken columns first, then the last working ones until two are off (tt-system-firmware,
`harvesting.c` and `tensix_col_disable_count` in the board's `fw_table.txt`). The coordinates that
programs use are translated so that the missing columns come last. tt-umd and tt-metal read the entry
too; tt-metal keeps one column for itself, so programs compute on 13x10, 12x10 or 11x10 cores. The
driver needs the number only to rest the cores with firmware before 19.0, and counts the same bits.

## From chip to chip over Ethernet

The driver has no part in it, on Linux as here. The chips' Ethernet cores move the data themselves, and
tt-metal (its fabric) loads their programs through ordinary TLB windows. tt-kmd only reserves lock numbers
for those cores (`TENSTORRENT_LOCK_INDEX_ETH00` and on), for which tt-kmd-lib has named mutexes here. Each
chip of a p300 has its own PCIe connection, so no chip has to be reached through another one. On Windows
this was only prepared for made-up cards (a p300, four p150), never run between real ones.

## Reaching the card's memory

A p150 and each chip of a p300 have 8 banks of 4 GiB, a p100a has 7. The top 16 MiB of each bank (from `0xFF000000`) cannot be
reached over the NOC, so not through a window either; 31.875 GiB of a p150a remain
(tt-isa-documentation, `BlackholeA0/README.md` and `PCIExpressTile/HostToDeviceTLBs.md`). As on Linux, the
driver does not check addresses inside a window: programs must leave that part alone. tt-metal does,
its `dram_bank_size` is 4278190080.

## Window settings that the driver replaces

tt-kmd writes a window's settings into the card as they are. The Linux libraries (tt-umd, luwen,
tt-kmd-lib) avoid three that can stop the card or the PC. On Windows every program sets its windows
through the driver, so the driver applies the libraries' rules. The call succeeds, and the window
gets the nearest safe setting:

| Asked for | Why it is dangerous | The window gets |
|---|---|---|
| multicast with ordering `POSTED_STRICT` | the card then answers every read with 0 until it is reset | ordering `STRICT`, which keeps at least as much order |
| `StaticVc` on a window whose `Direction` is not known | reads and writes on one static channel can crash the PC | the card chooses the channel of each access |
| `Linked` | "never safe" for windows, says tt-isa-documentation | not linked |

A program that wants the static channels of tt-umd on Linux says what the window is for: `Direction`
is `TTWIND_TLB_READ` or `TTWIND_TLB_WRITE`. Multicast windows are always for writes.
