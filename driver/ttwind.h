/* SPDX-License-Identifier: Apache-2.0 */
/*
 * ttwind.h - private declarations of the tt-wind KMDF driver.
 *
 * Changed in the p150 fork, 2026-12-26: Bars[] is indexed by PCI BAR
 * number, the driver waits for the firmware after power-on, and
 * CONFIGURE_TLB has a direct path around the queue.
 * 2026-12-29: Wormhole cards (wormhole.c).
 */

#pragma once

#include <ntddk.h>
#include <wdf.h>
#include <wdmguid.h> /* GUID_BUS_INTERFACE_STANDARD */

#include "ttwind_ioctl.h"

#define TTWIND_POOL_TAG 'dnWT' /* "TWnd" in the pool viewer */

/* PCI device IDs (tt-umd, pci_ids.h). */
#define TTWIND_BLACKHOLE_DEVICE_ID 0xB140u
#define TTWIND_WORMHOLE_DEVICE_ID  0x401Eu

/*
 * How much PCI config space RESET_DEVICE saves and POST_RESET restores
 * (the standard header plus the capability chain where Blackhole keeps
 * its MSI/PCIe caps; extended >0x100 capabilities revert to defaults).
 */
#define TTWIND_PCI_CFG_SAVE_BYTES 256u

/* Standard PCI config-space offsets and COMMAND bits. */
#define TTWIND_PCI_CFG_VENDOR_ID  0x00u
#define TTWIND_PCI_CFG_COMMAND    0x04u
#define TTWIND_PCI_CMD_BUS_MASTER 0x0004u
#define TTWIND_PCI_CMD_PARITY     0x0040u /* used as the reset marker    */

/*
 * How long the firmware gets to come up after power-on or a reset, and
 * how often to look. tt-kmd waits the same 60 s: training the GDDR
 * memory can take 40 s.
 */
#define TTWIND_ARC_BOOT_TIMEOUT_MS 60000u
#define TTWIND_ARC_BOOT_POLL_MS    100u

/*
 * One register write without the full memory fence that
 * WRITE_REGISTER_ULONG puts behind every store. Stores to uncached
 * memory reach the card in program order on x64, so a group of register
 * writes needs one fence behind the last store, not one behind each.
 * (tests\board-sim brings its own version.)
 */
#ifndef TTWIND_WRITE_REGISTER_IN_ORDER
#if defined(_M_AMD64)
#define TTWIND_WRITE_REGISTER_IN_ORDER(Register, Value) \
    ((VOID)(*(volatile ULONG *)(Register) = (ULONG)(Value)))
#else
#define TTWIND_WRITE_REGISTER_IN_ORDER(Register, Value) \
    WRITE_REGISTER_ULONG((volatile ULONG *)(Register), (ULONG)(Value))
#endif
#endif

/*
 * Blackhole TLB geometry (from tt-kmd blackhole.c). BAR0 starts with 202
 * 2 MiB windows; the TLB configuration registers live at BAR0 offset
 * 0x1FC00000, 12 bytes per window (2 MiB windows first, then the eight
 * 4 GiB windows), followed by one 4-byte strided-multicast register for
 * each of the first 32 2 MiB windows.
 */
#define TTWIND_BH_TLB_2M_COUNT       TTWIND_TLB_2M_WINDOW_COUNT /* 202  */
#define TTWIND_BH_TLB_2M_SHIFT       21
#define TTWIND_BH_TLB_2M_SIZE        TTWIND_TLB_WINDOW_SIZE_2M
#define TTWIND_BH_TLB_4G_COUNT       8u
#define TTWIND_BH_TLB_REG_SIZE       12u
#define TTWIND_BH_TLB_REGS_START     0x1FC00000u /* BAR0 offset          */
#define TTWIND_BH_TLB_REGS_LEN       0x1000u     /* covers all TLB regs  */
#define TTWIND_BH_TLB_STRIDED_COUNT  32u
#define TTWIND_BH_TLB_STRIDED_REG_SIZE 4u
#define TTWIND_BH_TLB_STRIDED_REGS_OFFSET \
    ((TTWIND_BH_TLB_2M_COUNT + TTWIND_BH_TLB_4G_COUNT) * TTWIND_BH_TLB_REG_SIZE)

/*
 * The topmost 2 MiB TLB window is reserved for the kernel's own NOC
 * access (ARC firmware messaging); tt-kmd reserves the same window
 * (blackhole.c KERNEL_TLB_INDEX). It is pre-set in the allocator bitmap
 * so user handles can never allocate or map it.
 */
#define TTWIND_BH_KERNEL_TLB_INDEX  (TTWIND_BH_TLB_2M_COUNT - 1)
#define TTWIND_BH_KERNEL_TLB_START \
    ((UINT64)TTWIND_BH_KERNEL_TLB_INDEX * TTWIND_BH_TLB_2M_SIZE)

/*
 * Fixed AXI aperture in BAR0 that exposes the ARC APB block (reset-unit
 * scratch registers, doorbell) without going over the NOC. From tt-umd:
 * ARC_APB_BAR0_XBAR_OFFSET_START = 0x1FF00000
 * (blackhole_implementation.hpp:219), used as
 * bar_read32(0x1FF00000 + APB offset) by BlackholeTTDevice::
 * read_from_arc_apb (blackhole_tt_device.cpp:265-270). One megabyte
 * covers every APB offset tt-umd accesses this way.
 */
#define TTWIND_BH_ARC_APB_BAR0_START 0x1FF00000u
#define TTWIND_BH_ARC_APB_BAR0_LEN   0x00100000u

/*
 * PCIe tile NOC2AXI configuration block in BAR0 (tt-kmd blackhole.c:47-49
 * NOC2AXI_CFG_START/NOC_ID_OFFSET). The NOC_ID register at CFG + 0x4044
 * reports the coordinates of the PCIe tile the access came through -
 * Blackhole has two PCIe instances and the active one's NOC0 x is 2 or
 * 11 (blackhole_detect_pcie_noc_x, blackhole.c:356-360). Only the one
 * 4 KiB page holding NOC_ID is mapped.
 */
#define TTWIND_BH_NOC2AXI_CFG_START  0x1FD00000u /* BAR0 offset          */
#define TTWIND_BH_NOC_ID_OFFSET      0x4044u     /* within the CFG block */
#define TTWIND_BH_NOC_ID_PAGE_START \
    (TTWIND_BH_NOC2AXI_CFG_START + (TTWIND_BH_NOC_ID_OFFSET & ~0xFFFu))
#define TTWIND_BH_NOC_ID_PAGE_LEN    0x1000u

/*
 * That page starts with the registers of the PCIe tile's interface to
 * NOC 0; those for NOC 1 are here (tt-isa-documentation, BlackholeA0/
 * PCIExpressTile, "bar 0"). The counters are at 0x200 in both.
 */
#define TTWIND_BH_NIU1_PAGE_START    0x1FD14000u /* BAR0 offset          */
#define TTWIND_BH_NIU_COUNTERS       0x200u

/* The GDDR tiles: columns 0 and 9, rows 0 to 11, which are not renumbered. */
#define TTWIND_BH_GDDR_TILES         24u
#define TTWIND_BH_PCIE0_X            2u   /* p150 boards                 */
#define TTWIND_BH_PCIE1_X            11u  /* p100 boards                 */

/*
 * Outbound iATU of the PCIe controller, reached through BAR2. Layout
 * mirrors tt-kmd blackhole.c:86-120: outbound region n's register block
 * is at BAR2 + IATU_BASE + (2n) * IATU_REGION_STRIDE (the odd strides
 * are the inbound direction, unused here); 0x3000 covers the base plus
 * all 16 outbound regions. Register offsets within a block and the
 * control bits are tt-kmd's IATU_*_OUTBOUND values verbatim.
 */
#define TTWIND_BH_BAR2                 2u /* PCI BAR number              */
#define TTWIND_BH_IATU_BASE            0x1000u /* BAR2 offset            */
#define TTWIND_BH_IATU_REGS_LEN        0x3000u /* base + 16 regions      */
#define TTWIND_BH_IATU_OUTBOUND_REGIONS 16u
#define TTWIND_BH_IATU_REGION_STRIDE   0x200u  /* 2 * 0x100 (out+in)     */
#define TTWIND_BH_IATU_REGION_CTRL_1   0x00u
#define TTWIND_BH_IATU_REGION_CTRL_2   0x04u
#define TTWIND_BH_IATU_LOWER_BASE      0x08u
#define TTWIND_BH_IATU_UPPER_BASE      0x0Cu
#define TTWIND_BH_IATU_LOWER_LIMIT     0x10u
#define TTWIND_BH_IATU_LOWER_TARGET    0x14u
#define TTWIND_BH_IATU_UPPER_TARGET    0x18u
#define TTWIND_BH_IATU_REGION_CTRL_3   0x1Cu
#define TTWIND_BH_IATU_UPPER_LIMIT     0x20u
#define TTWIND_BH_IATU_INCREASE_REGION_SIZE (1u << 13) /* CTRL_1 */
#define TTWIND_BH_IATU_REGION_EN            (1u << 31) /* CTRL_2 */
#define TTWIND_BH_IATU_MAX_REGION_SIZE (1ull << 40)    /* 1 TiB   */

/*
 * NOC address of device-PCIe-address 0 as seen on the PCIe tile
 * (tt-kmd blackhole_class.noc_pcie_offset, blackhole.c:936), and the
 * highest host physical address the chip can reach (dma_address_bits
 * 58, blackhole.c:934).
 */
#define TTWIND_BH_NOC_PCIE_OFFSET    (4ull << 58)
#define TTWIND_BH_DMA_ADDRESS_BITS   58u
#define TTWIND_BH_DMA_ADDRESS_LIMIT  ((1ull << TTWIND_BH_DMA_ADDRESS_BITS) - 1)

/* PowerFlags when nobody knows what the firmware has done. */
#define TTWIND_POWER_UNKNOWN 0xFFFFFFFFu

/*
 * One ARC (SMC) firmware mailbox message: 8 32-bit words, word 0 is the
 * header (message type in the low byte). Same layout as tt-kmd's
 * struct arc_msg (msgqueue.h).
 */
typedef struct _TTWIND_ARC_MSG {
    UINT32 Header;
    UINT32 Payload[7];
} TTWIND_ARC_MSG, *PTTWIND_ARC_MSG;

/*
 * How a TTWIND_USER_MAPPING was created, which determines how it is
 * torn down:
 *  - MDL: MmMapLockedPagesSpecifyCache over a hand-built I/O-space MDL
 *    (BAR ranges and TLB windows; mapping.c).
 *  - SECTION: ZwMapViewOfSection of \Device\PhysicalMemory over the
 *    driver's contiguous sysmem buffer (sysmem.c); Mdl is NULL and
 *    SectionBase is the view base handed to ZwUnmapViewOfSection
 *    (UserVa may sit above it by the sub-64K alignment delta).
 *  - BUFFER: the sysmem buffer when it is not contiguous; Mdl describes
 *    the part of it that is mapped.
 *  - PIN: no view at all, but memory of the program that the card may
 *    reach (dma.c). Mdl describes its locked pages.
 */
#define TTWIND_MAPPING_KIND_MDL     0u
#define TTWIND_MAPPING_KIND_SECTION 1u
#define TTWIND_MAPPING_KIND_BUFFER  2u
#define TTWIND_MAPPING_KIND_PIN     3u

/*
 * One live user-mode mapping of device memory (a BAR range or a TLB
 * window) or of the sysmem buffer, or one pin. Linked into the device context's
 * MappingList; owned by the file object (handle) that created it and
 * torn down at the latest on that handle's cleanup, or at
 * ReleaseHardware.
 */
typedef struct _TTWIND_USER_MAPPING {
    LIST_ENTRY    ListEntry;
    WDFFILEOBJECT FileObject; /* owning handle (comparison only)         */
    PEPROCESS     Process;    /* referenced; mapping lives in this VA    */
    UINT32        Kind;       /* TTWIND_MAPPING_KIND_*                   */
    PMDL          Mdl;        /* all but SECTION                         */
    PVOID         SectionBase;/* SECTION kind only: view base            */
    PVOID         UserVa;
    SIZE_T        Length;
    INT32         TlbId;      /* window backing this mapping, -1 if none */
    PDMA_ADAPTER  DmaAdapter; /* PIN kind only: the device's             */
    PHYSICAL_ADDRESS CardAddress; /* PIN kind only                       */
} TTWIND_USER_MAPPING, *PTTWIND_USER_MAPPING;

/*
 * Per-device context.
 *
 * Lifetime: allocated by the framework at EvtDriverDeviceAdd, torn down
 * with the WDFDEVICE. Resource/identity fields are (re)populated in
 * EvtDevicePrepareHardware and are stable while the device is started.
 */
typedef struct _TTWIND_DEVICE_CONTEXT {
    /* PCI identity, read from config space via BUS_INTERFACE_STANDARD. */
    UINT16 VendorId;
    UINT16 DeviceId;
    UINT16 SubsystemVendorId;
    UINT16 SubsystemId;

    /* PCI location (bus/device/function, segment). */
    UINT8  Bus;
    UINT8  Device;
    UINT8  Function;
    UINT16 PciDomain;

    /*
     * Memory BARs as reported by PnP (CmResourceTypeMemory /
     * CmResourceTypeMemoryLarge, translated), indexed by PCI BAR number
     * (pci.c TtWindPciBarNumber): 0, 2 and 4 on Blackhole. BARs the card
     * does not have, or whose upper half they are, have Size 0. BarCount
     * is how many there are, not the highest index.
     */
    UINT32 BarCount;
    struct {
        PHYSICAL_ADDRESS Phys;
        UINT64           Size;
    } Bars[TTWIND_MAX_BARS];

    /*
     * Kernel UC mapping of the Blackhole TLB configuration registers
     * (BAR0 + TTWIND_BH_TLB_REGS_START, TTWIND_BH_TLB_REGS_LEN bytes).
     * Mapped at PrepareHardware, unmapped at ReleaseHardware; NULL while
     * the device is not started.
     */
    PUCHAR TlbRegs;

    /*
     * Kernel UC mapping of the reserved kernel TLB window (BAR0 +
     * TTWIND_BH_KERNEL_TLB_START, 2 MiB). All kernel-initiated NOC
     * traffic (ARC mailbox, scratch registers) goes through this window.
     * Mapped at PrepareHardware, unmapped at ReleaseHardware; NULL while
     * the device is not started. Guarded by ArcLock.
     */
    PUCHAR KernelTlb;

    /*
     * The columns of compute cores whose clock the driver itself has
     * switched off (arc.c TtWindCoresOff), 0 while they all run. Any
     * access to one of these cores but to its NOC registers would hang.
     * Guarded by ArcLock.
     */
    UINT32 RestingColumns;

    /*
     * ArcLock serializes ALL use of the ARC mailbox and of the kernel
     * TLB window (every kernel NOC access reprograms the window). Taken
     * at PASSIVE_LEVEL only. Lock order: ArcLock first, then StateLock;
     * never acquired while holding StateLock.
     */
    WDFWAITLOCK ArcLock;

    /*
     * Kernel UC mapping of the ARC APB AXI aperture in BAR0
     * (TTWIND_BH_ARC_APB_BAR0_START). NULL when BAR0 is too small.
     * Mapped at PrepareHardware, unmapped at ReleaseHardware; used
     * under ArcLock only.
     */
    PUCHAR ArcApbAxi;

    /*
     * Route through which the ARC APB block (scratch registers,
     * doorbell) answers on this card: a TTWIND_ARC_ROUTE_* value,
     * TTWIND_ARC_ROUTE_NONE until discovery has succeeded once.
     * Discovered by probing at queue-location time; guarded by ArcLock.
     */
    UINT32 ArcRoute;

    /*
     * Kernel UC mapping of the outbound iATU register block in BAR2
     * (offset 0, TTWIND_BH_IATU_REGS_LEN bytes - the registers start at
     * TTWIND_BH_IATU_BASE within it). NULL when BAR2 is missing or too
     * small; sysmem is then unavailable. Mapped at PrepareHardware,
     * unmapped at ReleaseHardware; written only under ArcLock (the
     * sysmem arm path).
     */
    PUCHAR Bar2Iatu;

    /*
     * Kernel UC mapping of the 4 KiB BAR0 page holding the PCIe tile's
     * NOC_ID register (TTWIND_BH_NOC_ID_PAGE_START). NULL when BAR0 is
     * too small. Read only, under ArcLock.
     */
    PUCHAR NocIdRegs;

    /* The same page for NOC 1 (TTWIND_BH_NIU1_PAGE_START), likewise. */
    PUCHAR Niu1Regs;

    /*
     * For IOCTL_TTWIND_TRAFFIC (arc.c): the sums so far, what each counter
     * said last, and when that was (interrupt time); 0 when what they said
     * is no longer good for a difference. Guarded by ArcLock.
     */
    TTWIND_TRAFFIC_OUT Traffic;
    UINT32 LinkCounters[2][6];
    UINT32 MemoryCounters[TTWIND_BH_GDDR_TILES][2][3];
    UINT64 LinkCounted;
    UINT64 MemoryCounted;

    /*
     * Host system memory (sysmem): one physically contiguous, cached,
     * zeroed buffer allocated at PrepareHardware (1 GiB, falling back
     * to 512 MiB then 256 MiB) and freed at ReleaseHardware. The chip
     * reaches it through outbound iATU region 0 at NOC address
     * TTWIND_BH_NOC_PCIE_OFFSET + offset on the PCIe tile.
     *
     * SysmemVa/SysmemCardAddress/SysmemSize are stable while the device is
     * started (set before the queue can dispatch, cleared after it is
     * purged). SysmemVerified is TRUE only after the iATU has been
     * programmed AND the loopback self-verification passed; it is
     * cleared when a reset is armed or the device suspends, and
     * re-established by TtWindSysmemArm. Guarded by ArcLock (writers);
     * ioctl readers run on the sequential queue and take ArcLock too.
     *
     * SysmemCardAddress is where the card finds the buffer. Without the
     * IOMMU that is its physical address. Behind the IOMMU its pages lie
     * anywhere, and SysmemMdl describes them.
     *
     * PcieTileX is the active PCIe instance's NOC0 x-coordinate
     * (TTWIND_BH_PCIE0_X or TTWIND_BH_PCIE1_X), read from NOC_ID when
     * the firmware is first looked for and again on every arm; 0 until
     * detected.
     */
    PVOID            SysmemVa;
    PHYSICAL_ADDRESS SysmemCardAddress;
    PMDL             SysmemMdl;
    UINT64           SysmemSize;
    BOOLEAN          SysmemVerified;
    UINT32           PcieTileX;

    /*
     * Gives the card its addresses when the IOMMU stands between it and
     * the memory of the PC (dma.c); NULL when the card sees physical
     * addresses. Set at PrepareHardware, cleared at ReleaseHardware.
     * DmaEntry is its place in the list of dma.c.
     */
    PDMA_ADAPTER DmaAdapter;
    LIST_ENTRY   DmaEntry;

    /*
     * Sysmem diagnostic bookkeeping (IOCTL_TTWIND_SYSMEM_STATUS):
     * recorded, never acted on. SysmemTierResult is written once at
     * allocation (PrepareHardware, before the queue can dispatch); the
     * rest is (re)written by every arm attempt under ArcLock -
     * SysmemStage/SysmemLastStatus say how far the LAST attempt got,
     * SysmemNocIdRaw is the raw NOC_ID readback of its PCIe-instance
     * detection, SysmemProbes its loopback observations.
     */
    UINT32              SysmemStage;      /* TTWIND_SYSMEM_STAGE_*      */
    UINT32              SysmemLastStatus; /* NTSTATUS of the last arm   */
    UINT32              SysmemTierResult[TTWIND_SYSMEM_ALLOC_TIERS];
    UINT32              SysmemNocIdRaw;
    TTWIND_SYSMEM_PROBE SysmemProbes[TTWIND_SYSMEM_LOOPBACK_PROBES];

    /*
     * Outbound iATU bookkeeping - what each region was last programmed
     * to (v1 uses region 0 only; kept per-region like tt-kmd's
     * outbound_iatus array for when pinning arrives). Written under
     * ArcLock.
     */
    struct {
        UINT64  Base;
        UINT64  Limit;
        UINT64  Target;
        BOOLEAN Enabled;
    } OutboundIatu[TTWIND_BH_IATU_OUTBOUND_REGIONS];

    /*
     * NeedsHwInit - TRUE from the moment RESET_DEVICE arms a reset
     * until POST_RESET completes the recovery (config restore + first
     * bounded MMIO readback), and also when the NOC is already hung as
     * the driver starts (arc.c TtWindArcBringUp). While TRUE the device
     * is in the RESTRICTED state: the ioctl dispatcher (queue.c) allows
     * only the ioctls that do not need the hardware; every other
     * ioctl fails with STATUS_REINITIALIZATION_NEEDED BEFORE touching
     * hardware, and the ARC mailbox path (arc.c, which also serves the
     * start and the stop of the device) refuses likewise under ArcLock.
     * A PnP start of the device clears it.
     *
     * Why MMIO is forbidden while restricted (incident 2026-08-30):
     * with a wedged chip, a reset was issued; the DBI arm write landed,
     * the chip dropped off the bus, and a subsequent driver-side MMIO
     * read hit the link-down window. This platform STALLS such reads
     * instead of synthesizing all-1s - the CPU sticks at an
     * uninterruptible MMIO access and the machine hard-freezes with no
     * bugcheck (Kernel-Power 41, no minidump). Config-space accesses
     * (GetBusData/SetBusData) remain safe - config reads to a missing
     * device return all-1s from the root complex - so the whole
     * arm-to-recovery window is config-space-only by construction.
     *
     * Synchronization: written and read under ArcLock. Whoever changes
     * NeedsHwInit, FirmwarePending or Stopping calls
     * TtWindUpdateTlbGate before letting go of the lock.
     *
     * ResetByOthers belongs to it: the armed reset does not come from this
     * driver (TTWIND_RESET_BY_OTHERS), so it can be called off.
     */
    BOOLEAN NeedsHwInit;
    BOOLEAN ResetByOthers;

    /*
     * CardFailed - TRUE from the moment the card has stopped answering
     * while it was in use (arc.c TtWindCardFailed): the driver has seen it
     * itself, or a program has told it with REPORT_HANG. The programs have
     * lost their views of the card by then, and the dispatcher lets
     * through what it does while NeedsHwInit is TRUE.
     *
     * The difference is what RESET_DEVICE may do. The card is on the bus,
     * and perhaps only one of its two NOCs is hung, so on a p150 the
     * firmware may still be asked for a reset. A start of the firmware
     * (TtWindArcExpectFirmware) clears this. Guarded like NeedsHwInit.
     */
    BOOLEAN CardFailed;

    /*
     * Waiting for the firmware. After power-on the ARC firmware needs up
     * to a minute (it trains the GDDR memory), and the driver must not
     * hold up the start of Windows for that long: SelfManagedIoInit
     * waits half a second, then FirmwareTimer looks every
     * TTWIND_ARC_BOOT_POLL_MS until the firmware is ready or
     * FirmwareDeadline (interrupt time) has passed.
     *
     * FirmwarePending is TRUE from D0 entry until then; the dispatcher
     * meanwhile answers STATUS_DEVICE_NOT_READY to everything that needs
     * the hardware. POST_RESET sets it again and does the waiting
     * itself. Stopping is TRUE from SelfManagedIoSuspend until the next
     * D0 entry and ends every wait early. All guarded by ArcLock.
     */
    BOOLEAN  FirmwarePending;
    BOOLEAN  Stopping;
    UINT64   FirmwareDeadline;
    WDFTIMER FirmwareTimer;

    /*
     * Which parts of the card have power (arc.c TtWindPowerUpdate).
     * OpenHandles lists the TTWIND_FILE_CONTEXT of every open handle;
     * each says what its program needs. PowerFlags is what the firmware
     * was last told, or TTWIND_POWER_UNKNOWN.
     *
     * PowerManaged is TRUE once the firmware has taken the first power
     * message after a start. Without that the card is left as it is.
     * PowerFailed is TRUE when it did not take a later one that a program
     * depends on; the dispatcher then lets nothing reach the card, because
     * a read of a tile without a clock can stop the PC. IdleTimer puts the
     * card to rest a while after the last program is done with it. All
     * guarded by ArcLock.
     */
    LIST_ENTRY OpenHandles;
    UINT32     PowerFlags;
    BOOLEAN    PowerManaged;
    BOOLEAN    PowerFailed;
    WDFTIMER   IdleTimer;

    /*
     * Reset generation. Bumped (under StateLock) every time
     * RESET_DEVICE arms a reset, and when the card loses its power or its
     * driver (TtWindExpireHandles). Each open handle captures the value
     * current at create time (TTWIND_FILE_CONTEXT); the dispatcher
     * fails every ioctl from a stale-generation handle with
     * STATUS_DEVICE_REMOVED. The handle that issued the reset is
     * carried forward to the new generation and stays usable.
     */
    UINT64 ResetGeneration;

    /*
     * Saved PCI config space (first TTWIND_PCI_CFG_SAVE_BYTES: header +
     * capability chain) for POST_RESET to restore. Captured at every D0
     * entry (pci.c) and by RESET_DEVICE just before arming (only when
     * not already restricted, so a re-arm never overwrites the good save
     * with post-reset defaults), and refreshed after every successful
     * restore. Guarded by ArcLock.
     */
    UINT32  SavedConfig[TTWIND_PCI_CFG_SAVE_BYTES / 4];
    BOOLEAN SavedConfigValid;

    /*
     * Config-space access to this function via the parent bus driver.
     * Queried (referenced) at PrepareHardware, dereferenced at
     * ReleaseHardware. Valid only while BusIfValid.
     */
    BUS_INTERFACE_STANDARD BusIf;
    BOOLEAN BusIfValid;

    /*
     * A Wormhole card (wormhole.c): the ARC's memory and its reset unit,
     * mapped at PrepareHardware, unmapped at ReleaseHardware and used under
     * ArcLock. Such a card uses the locks, the identity, the BARs, the saved
     * config space and the state of a reset above, and nothing else of this
     * structure. Both are NULL for a Blackhole card.
     */
    PUCHAR WormholeCsm;
    PUCHAR WormholeReset;

    /*
     * Shared mapping/TLB state, guarded by StateLock (all users run at
     * PASSIVE_LEVEL: sequential-queue ioctl handlers, the direct path of
     * CONFIGURE_TLB, file cleanup, D0Exit, and ReleaseHardware).
     *
     * TlbGateOpen lets CONFIGURE_TLB run on the caller's own thread
     * instead of waiting in the queue (tlb.c TtWindConfigureTlbDirect).
     * It is TRUE only while the card is powered, started and not
     * restricted. TlbStridedClear has one bit for each window with a
     * strided-multicast register: set once that register is known to
     * hold 0 for the window's present owner.
     */
    WDFWAITLOCK   StateLock;
    LIST_ENTRY    MappingList;                        /* TTWIND_USER_MAPPING */
    RTL_BITMAP    TlbBitmap;                          /* 2M window allocator */
    ULONG         TlbBitmapBits[(TTWIND_BH_TLB_2M_COUNT + 31) / 32];
    WDFFILEOBJECT TlbOwner[TTWIND_BH_TLB_2M_COUNT];   /* NULL if free        */
    BOOLEAN       TlbGateOpen;
    UINT32        TlbStridedClear;
} TTWIND_DEVICE_CONTEXT, *PTTWIND_DEVICE_CONTEXT;

C_ASSERT(TTWIND_BH_TLB_STRIDED_COUNT <= 32); /* bits of TlbStridedClear */

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(TTWIND_DEVICE_CONTEXT, TtWindGetDeviceContext)

/*
 * Per-handle (WDFFILEOBJECT) context.
 *
 * ResetGeneration is the device's reset generation captured when the
 * handle was opened (EvtDeviceFileCreate, driver.c). A RESET_DEVICE
 * bumps the device generation, making every other open handle stale:
 * the dispatcher (queue.c) fails all their ioctls with
 * STATUS_DEVICE_REMOVED so no stale handle can touch the device across
 * a reset. The resetting handle itself is moved to the new generation.
 * A sleep makes every handle stale.
 *
 * Closed is set by EvtFileCleanup, under StateLock. Another thread can
 * close a handle while a request on it is still at work; that request
 * must not leave a mapping or a window behind, because nobody would clean
 * it up.
 *
 * PowerFlags is what this handle asks for (TTWIND_POWER_*), and OpenEntry
 * its place in the device's OpenHandles from create until EvtFileClose;
 * both are guarded by ArcLock.
 *
 * Monitor is set for a handle that only watches (TTWIND_MONITOR_SUFFIX). It
 * is never in OpenHandles. ProcessId says who opened the handle. Neither
 * changes after create.
 *
 * MemoryUsed and BusyPerMille are what the program told with SET_USE, and
 * UseTold when (KeQueryInterruptTime); guarded by ArcLock.
 */
typedef struct _TTWIND_FILE_CONTEXT {
    UINT64     ResetGeneration;
    BOOLEAN    Closed;
    BOOLEAN    Listed;
    BOOLEAN    Monitor;
    UINT32     ProcessId;
    UINT32     PowerFlags;
    LIST_ENTRY OpenEntry;
    UINT64     MemoryUsed;
    UINT64     UseTold;
    UINT32     BusyPerMille;
} TTWIND_FILE_CONTEXT, *PTTWIND_FILE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(TTWIND_FILE_CONTEXT, TtWindGetFileContext)

/* driver.c */
DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD TtWindEvtDeviceAdd;
EVT_WDF_DEVICE_FILE_CREATE TtWindEvtDeviceFileCreate;
EVT_WDF_FILE_CLOSE TtWindEvtFileClose;
VOID TtWindDescribeHandle(_In_ WDFFILEOBJECT FileObject,
                          _In_ WDFREQUEST Request);

/* wormhole.c */
BOOLEAN TtWindIsWormhole(_In_ PWDFDEVICE_INIT DeviceInit);
NTSTATUS TtWindWormholeDeviceAdd(_In_ PWDFDEVICE_INIT DeviceInit);

/* device.c */
NTSTATUS TtWindReadPciIdentity(_In_ WDFDEVICE Device,
                               _Inout_ PTTWIND_DEVICE_CONTEXT Ctx);
VOID TtWindRecordBars(_Inout_ PTTWIND_DEVICE_CONTEXT Ctx,
                      _In_ WDFCMRESLIST ResourcesRaw,
                      _In_ WDFCMRESLIST ResourcesTranslated);
EVT_WDF_DEVICE_PREPARE_HARDWARE TtWindEvtDevicePrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE TtWindEvtDeviceReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY TtWindEvtDeviceD0Entry;
EVT_WDF_DEVICE_D0_EXIT TtWindEvtDeviceD0Exit;

/* pci.c */
BOOLEAN TtWindCfgRead(_In_ PTTWIND_DEVICE_CONTEXT Ctx, _In_ ULONG Offset,
                      _Out_writes_bytes_(Length) PVOID Buffer,
                      _In_ ULONG Length);
BOOLEAN TtWindCfgWrite(_In_ PTTWIND_DEVICE_CONTEXT Ctx, _In_ ULONG Offset,
                       _In_reads_bytes_(Length) PVOID Buffer,
                       _In_ ULONG Length);
BOOLEAN TtWindDevicePresent(_In_ PTTWIND_DEVICE_CONTEXT Ctx);
UINT32 TtWindPciBarNumber(_In_ PTTWIND_DEVICE_CONTEXT Ctx,
                          _In_ UINT64 BusAddress);
VOID TtWindPciSetup(_In_ PTTWIND_DEVICE_CONTEXT Ctx);
VOID TtWindPciBusMaster(_In_ PTTWIND_DEVICE_CONTEXT Ctx, _In_ BOOLEAN On);
NTSTATUS TtWindIoctlLinkStatus(_In_ WDFDEVICE Device, _In_ WDFREQUEST Request,
                               _Out_ size_t *BytesWritten);

/* queue.c */
NTSTATUS TtWindQueueInitialize(_In_ WDFDEVICE Device);
NTSTATUS TtWindGetDeviceInfo(_In_ WDFDEVICE Device, _In_ WDFREQUEST Request,
                             _Out_ size_t *BytesWritten);
BOOLEAN TtWindIoctlOnlyWatches(_In_ ULONG IoControlCode);
EVT_WDF_IO_IN_CALLER_CONTEXT TtWindEvtIoInCallerContext;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL TtWindEvtIoDeviceControl;

/* mapping.c */
NTSTATUS TtWindMappingInitDevice(_In_ WDFDEVICE Device);
EVT_WDF_FILE_CLEANUP TtWindEvtFileCleanup;
VOID TtWindRevokeAllMappings(_In_ WDFDEVICE Device);
VOID TtWindRevokeCard(_In_ PTTWIND_DEVICE_CONTEXT Ctx);
VOID TtWindExpireHandles(_In_ PTTWIND_DEVICE_CONTEXT Ctx);
NTSTATUS TtWindRecordMapping(_In_ PTTWIND_DEVICE_CONTEXT Ctx,
                             _In_ PTTWIND_USER_MAPPING Mapping);
VOID TtWindDestroyMapping(_In_ PTTWIND_USER_MAPPING Mapping);
NTSTATUS TtWindMapMdlToUser(_In_ PMDL Mdl, _In_ MEMORY_CACHING_TYPE CacheType,
                            _In_ PEPROCESS Process, _Out_ PVOID *OutVa);
VOID TtWindRevokePins(_In_ PTTWIND_DEVICE_CONTEXT Ctx, _In_ HANDLE ProcessId);
NTSTATUS TtWindIoctlMapBar(_In_ WDFDEVICE Device, _In_ WDFREQUEST Request,
                           _Out_ size_t *BytesWritten);
NTSTATUS TtWindIoctlUnmapBar(_In_ WDFDEVICE Device, _In_ WDFREQUEST Request);
NTSTATUS TtWindCreateUserMapping(_In_ WDFDEVICE Device, _In_ WDFREQUEST Request,
                                 _In_ PHYSICAL_ADDRESS Phys, _In_ SIZE_T Length,
                                 _In_ UINT32 CacheMode, _In_ INT32 TlbId,
                                 _Out_ PVOID *OutUserVa);
BOOLEAN TtWindTlbHasMappings(_In_ PTTWIND_DEVICE_CONTEXT Ctx, _In_ INT32 TlbId);

/* dma.c */
VOID TtWindDmaDriverInit(VOID);
EVT_WDF_DRIVER_UNLOAD TtWindEvtDriverUnload;
VOID TtWindDmaStart(_In_ WDFDEVICE Device);
VOID TtWindDmaStop(_In_ WDFDEVICE Device);
NTSTATUS TtWindDmaMap(_In_ PDMA_ADAPTER Adapter, _In_ PMDL Mdl,
                      _In_ BOOLEAN ReadOnly,
                      _Out_ PHYSICAL_ADDRESS *CardAddress);
VOID TtWindDmaUnmap(_In_ PDMA_ADAPTER Adapter, _In_ PMDL Mdl,
                    _In_ PHYSICAL_ADDRESS CardAddress);
VOID TtWindDestroyPin(_In_ PTTWIND_USER_MAPPING Pin);
NTSTATUS TtWindIoctlPinMemory(_In_ WDFDEVICE Device, _In_ WDFREQUEST Request,
                              _Out_ size_t *BytesWritten);
NTSTATUS TtWindIoctlUnpinMemory(_In_ WDFDEVICE Device,
                                _In_ WDFREQUEST Request);

/* tlb.c */
NTSTATUS TtWindIoctlAllocateTlb(_In_ WDFDEVICE Device, _In_ WDFREQUEST Request,
                                _Out_ size_t *BytesWritten);
NTSTATUS TtWindIoctlFreeTlb(_In_ WDFDEVICE Device, _In_ WDFREQUEST Request);
NTSTATUS TtWindIoctlConfigureTlb(_In_ WDFDEVICE Device, _In_ WDFREQUEST Request);
NTSTATUS TtWindIoctlMapTlb(_In_ WDFDEVICE Device, _In_ WDFREQUEST Request,
                           _Out_ size_t *BytesWritten);
VOID TtWindProgramTlb2M(_In_ PTTWIND_DEVICE_CONTEXT Ctx, _In_ UINT32 TlbId,
                        _In_ const TTWIND_NOC_TLB_CONFIG *Cfg);
NTSTATUS TtWindKernelTlbSanityCheck(_In_ PTTWIND_DEVICE_CONTEXT Ctx);
BOOLEAN TtWindConfigureTlbDirect(_In_ WDFDEVICE Device,
                                 _In_ WDFREQUEST Request);
VOID TtWindUpdateTlbGate(_In_ PTTWIND_DEVICE_CONTEXT Ctx);

/* arc.c */
EVT_WDF_DEVICE_SELF_MANAGED_IO_INIT TtWindEvtDeviceSelfManagedIoInit;
EVT_WDF_DEVICE_SELF_MANAGED_IO_RESTART TtWindEvtDeviceSelfManagedIoRestart;
EVT_WDF_DEVICE_SELF_MANAGED_IO_SUSPEND TtWindEvtDeviceSelfManagedIoSuspend;
EVT_WDF_TIMER TtWindEvtFirmwareTimer;
EVT_WDF_TIMER TtWindEvtIdleTimer;
NTSTATUS TtWindPowerUpdate(_In_ PTTWIND_DEVICE_CONTEXT Ctx,
                           _In_ BOOLEAN RestNow);
NTSTATUS TtWindIoctlSetPowerState(_In_ WDFDEVICE Device,
                                  _In_ WDFREQUEST Request);
NTSTATUS TtWindIoctlTelemetry(_In_ WDFDEVICE Device, _In_ WDFREQUEST Request,
                              _Out_ size_t *BytesWritten);
NTSTATUS TtWindIoctlTelemetryList(_In_ WDFDEVICE Device,
                                  _In_ WDFREQUEST Request,
                                  _Out_ size_t *BytesWritten);
NTSTATUS TtWindIoctlTraffic(_In_ WDFDEVICE Device, _In_ WDFREQUEST Request,
                            _Out_ size_t *BytesWritten);
VOID TtWindListProcesses(_In_ PTTWIND_DEVICE_CONTEXT Ctx,
                         _Inout_ TTWIND_TELEMETRY_OUT *Out);
VOID TtWindArcExpectFirmware(_In_ PTTWIND_DEVICE_CONTEXT Ctx);
VOID TtWindCardFailed(_In_ PTTWIND_DEVICE_CONTEXT Ctx);
VOID TtWindCheckCard(_In_ PTTWIND_DEVICE_CONTEXT Ctx, _In_ ULONG Looks);
BOOLEAN TtWindArcBringUp(_In_ WDFDEVICE Device);
NTSTATUS TtWindArcMsgSendSync(_In_ WDFDEVICE Device,
                              _Inout_ PTTWIND_ARC_MSG Msg);
NTSTATUS TtWindArcFirmwareAnswers(_In_ PTTWIND_DEVICE_CONTEXT Ctx);
NTSTATUS TtWindArcTriggerReset(_In_ PTTWIND_DEVICE_CONTEXT Ctx);
NTSTATUS TtWindArcPowerUp(_In_ WDFDEVICE Device);
VOID TtWindArcPowerDown(_In_ WDFDEVICE Device);
NTSTATUS TtWindIoctlSmcMsg(_In_ WDFDEVICE Device, _In_ WDFREQUEST Request,
                           _Out_ size_t *BytesWritten);
NTSTATUS TtWindIoctlArcStatus(_In_ WDFDEVICE Device, _In_ WDFREQUEST Request,
                              _Out_ size_t *BytesWritten);

/* reset.c */
NTSTATUS TtWindIoctlResetDevice(_In_ WDFDEVICE Device, _In_ WDFREQUEST Request);
NTSTATUS TtWindIoctlPostReset(_In_ WDFDEVICE Device, _In_ WDFREQUEST Request);
NTSTATUS TtWindResetFence(_In_ PTTWIND_DEVICE_CONTEXT Ctx,
                          _In_opt_ WDFFILEOBJECT FileObject);
NTSTATUS TtWindResetReturn(_In_ PTTWIND_DEVICE_CONTEXT Ctx,
                           _In_ BOOLEAN Cancel);

/* sysmem.c */
VOID TtWindSysmemAllocate(_In_ WDFDEVICE Device);
VOID TtWindSysmemFree(_In_ WDFDEVICE Device);
NTSTATUS TtWindSysmemArm(_In_ WDFDEVICE Device);
VOID TtWindSysmemInvalidate(_In_ WDFDEVICE Device);
VOID TtWindSysmemDisarm(_In_ WDFDEVICE Device);
NTSTATUS TtWindIoctlQuerySysmem(_In_ WDFDEVICE Device, _In_ WDFREQUEST Request,
                                _Out_ size_t *BytesWritten);
NTSTATUS TtWindIoctlMapSysmem(_In_ WDFDEVICE Device, _In_ WDFREQUEST Request,
                              _Out_ size_t *BytesWritten);
NTSTATUS TtWindIoctlSysmemStatus(_In_ WDFDEVICE Device,
                                 _In_ WDFREQUEST Request,
                                 _Out_ size_t *BytesWritten);
