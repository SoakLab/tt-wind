/* SPDX-License-Identifier: Apache-2.0 */
/*
 * ttwind_ioctl.h - public user/kernel interface of the tt-wind driver.
 *
 * Changed in the p150 fork, 2026-12-25 and 2026-12-26; the git history says what.
 *
 * This header is shared between the driver and the Windows backend of
 * tt-kmd-lib (tt-umd). It must compile in both kernel mode (wdm.h) and
 * user mode (windows.h / winioctl.h), so it uses only fixed-width types
 * and defines nothing beyond the wire format.
 *
 * The IOCTL wire format is private to tt-wind and tt-umd's tt-kmd-lib
 * backend; the stable cross-project contract is the tt_kmd_lib.h API.
 *
 * Changed in the p150 fork, 2026-12-26: LINK_STATUS is new, ARC_STATUS
 * reports the firmware's error register, Bars[] and BarIndex are PCI BAR
 * numbers (as this header always said), RESET_DEVICE uses the firmware's
 * own reset on p150 boards, and a TLB window can be declared for reads or
 * for writes (Direction, a reserved byte before). No structure changed
 * its size. SET_POWER_STATE is new in 100.4.3.0, TELEMETRY and handles that
 * only watch in 100.4.5.0, SET_USE and GET_USE in 100.4.7.0,
 * TELEMETRY_LIST and TRAFFIC in 100.4.8.0, REPORT_HANG, PIN_MEMORY,
 * UNPIN_MEMORY and DEVICE_INFO's Flags in 100.4.10.1, the interface of
 * Wormhole cards and the flags of the two reset ioctls in 100.4.11.0.
 */

#pragma once

/*
 * Device interface class GUID.
 *
 * Exactly one translation unit per binary must #include <initguid.h>
 * before this header so the GUID below is instantiated rather than
 * merely declared.
 *
 * User mode enumerates Tenstorrent devices with
 * CM_Get_Device_Interface_List(&GUID_DEVINTERFACE_TTWIND, ...) and opens
 * the returned symbolic links with CreateFile.
 *
 * {1f26945f-8d80-4dbe-b4af-7c60eb3c630f}
 */
DEFINE_GUID(GUID_DEVINTERFACE_TTWIND,
    0x1f26945f, 0x8d80, 0x4dbe, 0xb4, 0xaf, 0x7c, 0x60, 0xeb, 0x3c, 0x63, 0x0f);

/*
 * The interface of Wormhole cards, a class of its own so that no program
 * takes such a card for a Blackhole one. It has only these ioctls, with the
 * same numbers and structures: GET_DEVICE_INFO, LINK_STATUS, TELEMETRY and
 * TELEMETRY_LIST (firmware 18.4 or newer; STATUS_NOT_SUPPORTED before that),
 * RESET_DEVICE and POST_RESET. All others give STATUS_NOT_SUPPORTED.
 * Written from Tenstorrent's documents and never tried on a real card.
 *
 * {2467a0f6-bf42-4601-8fbe-8f91adf7c5fc}
 */
DEFINE_GUID(GUID_DEVINTERFACE_TTWIND_WORMHOLE,
    0x2467a0f6, 0xbf42, 0x4601, 0x8f, 0xbe, 0x8f, 0x91, 0xad, 0xf7, 0xc5, 0xfc);

/*
 * IOCTL codes.
 *
 * Device type: values 0x8000-0xFFFF are reserved for vendors. Function
 * codes likewise start at 0x800. METHOD_BUFFERED and FILE_ANY_ACCESS
 * throughout; access control is done at open time via the device's
 * security descriptor.
 */
#define TTWIND_DEVICE_TYPE 0x8D80u /* arbitrary vendor value, from the GUID */

#define IOCTL_TTWIND_GET_DEVICE_INFO \
    CTL_CODE(TTWIND_DEVICE_TYPE, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_TTWIND_MAP_BAR \
    CTL_CODE(TTWIND_DEVICE_TYPE, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_TTWIND_UNMAP_BAR \
    CTL_CODE(TTWIND_DEVICE_TYPE, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_TTWIND_ALLOCATE_TLB \
    CTL_CODE(TTWIND_DEVICE_TYPE, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_TTWIND_FREE_TLB \
    CTL_CODE(TTWIND_DEVICE_TYPE, 0x804, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_TTWIND_CONFIGURE_TLB \
    CTL_CODE(TTWIND_DEVICE_TYPE, 0x805, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_TTWIND_MAP_TLB \
    CTL_CODE(TTWIND_DEVICE_TYPE, 0x806, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_TTWIND_SMC_MSG \
    CTL_CODE(TTWIND_DEVICE_TYPE, 0x807, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_TTWIND_RESET_DEVICE \
    CTL_CODE(TTWIND_DEVICE_TYPE, 0x808, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_TTWIND_ARC_STATUS \
    CTL_CODE(TTWIND_DEVICE_TYPE, 0x809, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_TTWIND_POST_RESET \
    CTL_CODE(TTWIND_DEVICE_TYPE, 0x80A, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_TTWIND_QUERY_SYSMEM \
    CTL_CODE(TTWIND_DEVICE_TYPE, 0x80B, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_TTWIND_MAP_SYSMEM \
    CTL_CODE(TTWIND_DEVICE_TYPE, 0x80C, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_TTWIND_SYSMEM_STATUS \
    CTL_CODE(TTWIND_DEVICE_TYPE, 0x80D, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_TTWIND_LINK_STATUS \
    CTL_CODE(TTWIND_DEVICE_TYPE, 0x80E, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_TTWIND_SET_POWER_STATE \
    CTL_CODE(TTWIND_DEVICE_TYPE, 0x80F, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define IOCTL_TTWIND_TELEMETRY \
    CTL_CODE(TTWIND_DEVICE_TYPE, 0x810, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define IOCTL_TTWIND_SET_USE \
    CTL_CODE(TTWIND_DEVICE_TYPE, 0x811, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_TTWIND_GET_USE \
    CTL_CODE(TTWIND_DEVICE_TYPE, 0x812, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define IOCTL_TTWIND_TELEMETRY_LIST \
    CTL_CODE(TTWIND_DEVICE_TYPE, 0x813, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_TTWIND_TRAFFIC \
    CTL_CODE(TTWIND_DEVICE_TYPE, 0x814, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define IOCTL_TTWIND_REPORT_HANG \
    CTL_CODE(TTWIND_DEVICE_TYPE, 0x815, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define IOCTL_TTWIND_PIN_MEMORY \
    CTL_CODE(TTWIND_DEVICE_TYPE, 0x816, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_TTWIND_UNPIN_MEMORY \
    CTL_CODE(TTWIND_DEVICE_TYPE, 0x817, METHOD_BUFFERED, FILE_ANY_ACCESS)

/*
 * A handle that only watches. Add this to the symbolic link of the device
 * and open that. Such a handle does not wake a card at rest and does not
 * keep it awake, so a monitor can stay open all day. It can send
 * GET_DEVICE_INFO, LINK_STATUS, TELEMETRY, TELEMETRY_LIST, TRAFFIC and
 * GET_USE; everything else fails with STATUS_ACCESS_DENIED.
 */
#define TTWIND_MONITOR_SUFFIX L"\\monitor"

/* A PCI device decodes at most six 32-bit BARs. */
#define TTWIND_MAX_BARS 6u

/*
 * One PCI base address register as seen by the kernel.
 *
 * Phys/Size are zero for BARs the device does not implement. Phys is the
 * translated CPU physical address of the region; Size its length in
 * bytes. 64-bit BARs occupy one slot (the index of their low half).
 */
typedef struct _TTWIND_BAR_DESC {
    unsigned __int64 Phys;
    unsigned __int64 Size;
} TTWIND_BAR_DESC;

/*
 * TTWIND_DEVICE_INFO_OUT.Flags: the IOMMU stands between the card and the
 * memory of the PC, so PIN_MEMORY works.
 */
#define TTWIND_DEVICE_CAN_PIN 0x1u

/*
 * Output of IOCTL_TTWIND_GET_DEVICE_INFO. No input buffer.
 *
 * All padding is explicit so the layout is identical for every compiler
 * and packing setting: 24-byte fixed header + 6 * 16-byte BAR table =
 * 120 bytes total.
 */
typedef struct _TTWIND_DEVICE_INFO_OUT {
    unsigned short VendorId;            /* PCI config 0x00 (0x1E52)      */
    unsigned short DeviceId;            /* PCI config 0x02               */
    unsigned short SubsystemVendorId;   /* PCI config 0x2C               */
    unsigned short SubsystemId;         /* PCI config 0x2E               */
    unsigned char  Bus;                 /* PCI location: bus             */
    unsigned char  Device;              /* PCI location: device          */
    unsigned char  Function;            /* PCI location: function        */
    unsigned char  Reserved0;           /* explicit pad, zero            */
    unsigned short PciDomain;           /* PCI segment/domain            */
    unsigned short Reserved1;           /* explicit pad, zero            */
    unsigned int   BarCount;            /* number of BARs with Size != 0 */
    unsigned int   Flags;               /* TTWIND_DEVICE_*; 0 before 100.4.10.1 */
    TTWIND_BAR_DESC Bars[TTWIND_MAX_BARS]; /* indexed by BAR number:
                                            * 0, 2 and 4 on Blackhole    */
} TTWIND_DEVICE_INFO_OUT;

/* --- BAR / TLB window mapping ---------------------------------------- */

/*
 * Cache modes for user mappings of device memory.
 *
 * UC (MmNonCached) for register access, WC (MmWriteCombined) for bulk
 * data movement through TLB windows.
 */
#define TTWIND_CACHE_UC 0u
#define TTWIND_CACHE_WC 1u

/*
 * Upper bound on a single MAP_BAR request. A user mapping is described
 * by one MDL, and an MDL's PFN array shares a 16-bit size field with its
 * header, which caps a single MDL at roughly 32 MiB on x64. 8 MiB keeps
 * a wide margin while covering every register block and TLB window;
 * larger BAR regions must be mapped in chunks.
 */
#define TTWIND_MAX_MAP_BYTES (8ull * 1024ull * 1024ull)

/* Blackhole exposes 202 2 MiB TLB windows at the bottom of BAR0. */
#define TTWIND_TLB_WINDOW_SIZE_2M   (2ull * 1024ull * 1024ull)
#define TTWIND_TLB_2M_WINDOW_COUNT  202u

/*
 * Input of IOCTL_TTWIND_MAP_BAR.
 *
 * Maps [Offset, Offset+Length) of the given BAR into the calling
 * process. Offset and Length must be page aligned, Length nonzero and
 * at most TTWIND_MAX_MAP_BYTES. CacheMode is TTWIND_CACHE_*.
 */
typedef struct _TTWIND_MAP_BAR_IN {
    unsigned int     BarIndex;   /* PCI BAR number: 0, 2 or 4 on Blackhole   */
    unsigned int     CacheMode;  /* TTWIND_CACHE_UC / TTWIND_CACHE_WC        */
    unsigned __int64 Offset;     /* byte offset into the BAR, page aligned   */
    unsigned __int64 Length;     /* bytes to map, page aligned, nonzero      */
} TTWIND_MAP_BAR_IN;

/* Output of IOCTL_TTWIND_MAP_BAR. */
typedef struct _TTWIND_MAP_BAR_OUT {
    unsigned __int64 UserVa;     /* base of the new user mapping */
    unsigned __int64 Length;     /* bytes actually mapped        */
} TTWIND_MAP_BAR_OUT;

/*
 * Input of IOCTL_TTWIND_UNMAP_BAR. No output buffer.
 *
 * UserVa must be the exact base address returned by a prior MAP_BAR or
 * MAP_TLB on the same handle. (Despite the name, this unmaps any user
 * mapping the driver created for this handle.) All mappings that are
 * still live when the handle closes are unmapped automatically.
 *
 * Mappings of the card (MAP_BAR, MAP_TLB) also end when the card loses
 * its power or its driver, for example when the PC goes to sleep. An
 * access after that is an access violation. The handle ends with them:
 * every request on it fails with STATUS_DEVICE_REMOVED, as after a reset.
 * Close it and open the card again.
 */
typedef struct _TTWIND_UNMAP_BAR_IN {
    unsigned __int64 UserVa;
} TTWIND_UNMAP_BAR_IN;

/*
 * Input of IOCTL_TTWIND_ALLOCATE_TLB.
 *
 * Size selects the window kind; only TTWIND_TLB_WINDOW_SIZE_2M is
 * accepted for now (Blackhole's 4 GiB windows come later). The returned
 * TlbId is owned by the issuing handle: only that handle may configure,
 * map, or free it, and it is freed automatically when the handle closes.
 */
typedef struct _TTWIND_ALLOCATE_TLB_IN {
    unsigned __int64 Size;
} TTWIND_ALLOCATE_TLB_IN;

/* Output of IOCTL_TTWIND_ALLOCATE_TLB. */
typedef struct _TTWIND_ALLOCATE_TLB_OUT {
    unsigned int TlbId;
    unsigned int Reserved;       /* zero */
} TTWIND_ALLOCATE_TLB_OUT;

/*
 * Input of IOCTL_TTWIND_FREE_TLB. No output buffer.
 *
 * Fails with STATUS_INVALID_DEVICE_STATE while a user mapping of the
 * window is still live; unmap first (IOCTL_TTWIND_UNMAP_BAR).
 */
typedef struct _TTWIND_FREE_TLB_IN {
    unsigned int TlbId;
    unsigned int Reserved;       /* zero */
} TTWIND_FREE_TLB_IN;

/* TTWIND_NOC_TLB_CONFIG.Ordering, named as in tt_kmd_lib.h. */
#define TTWIND_NOC_ORDERING_RELAXED       0u
#define TTWIND_NOC_ORDERING_STRICT        1u
#define TTWIND_NOC_ORDERING_POSTED        2u
#define TTWIND_NOC_ORDERING_POSTED_STRICT 3u /* unicast only */

/* What a window will be used for (TTWIND_NOC_TLB_CONFIG.Direction). */
#define TTWIND_TLB_BOTH  0u /* reads and writes, or not known */
#define TTWIND_TLB_WRITE 1u
#define TTWIND_TLB_READ  2u

/*
 * NOC addressing configuration for a TLB window. Semantics mirror the
 * Linux driver's struct tenstorrent_noc_tlb_config.
 *
 * Addr must be aligned to the window size. For unicast, (XEnd, YEnd) is
 * the target core and XStart/YStart are 0; for multicast, the Start/End
 * pairs bound the target rectangle and Mcast is 1. Reserved fields must
 * be zero.
 *
 * Three settings can stop the card or the whole PC. On Linux the driver
 * writes them as they are, and the libraries above it avoid them. Here
 * every program has to go through the driver, so the driver applies the
 * libraries' rules. It refuses none of them, but programs the nearest
 * setting that is safe:
 *
 * - POSTED_STRICT with Mcast (luwen asserts against it) becomes STRICT,
 *   which keeps at least as much order. After such a multicast write the
 *   card answers every read with 0 until it is reset (hardware bug BH-13
 *   in tt-isa-documentation).
 * - Linked (tt_kmd_lib.h has no way to ask for it) counts as 0. It would
 *   tie the driver's own accesses, to other tiles, to the caller's;
 *   tt-isa-documentation calls it never safe.
 * - StaticVc needs a window with one direction: Mcast, or a Direction.
 *   Reads and writes then get the separate channels that tt-umd gives
 *   them on Linux. Without a direction it counts as 0, and the card
 *   chooses the channel of each access. Reads and writes that share one
 *   static channel can crash the PC (hardware bug, tt-umd issue 2735).
 */
typedef struct _TTWIND_NOC_TLB_CONFIG {
    unsigned __int64 Addr;
    unsigned short   XEnd;
    unsigned short   YEnd;
    unsigned short   XStart;
    unsigned short   YStart;
    unsigned char    Noc;        /* 0 or 1        */
    unsigned char    Mcast;      /* 0 or 1        */
    unsigned char    Ordering;   /* TTWIND_NOC_ORDERING_* */
    unsigned char    Linked;     /* 0 or 1        */
    unsigned char    StaticVc;   /* 0 or 1        */
    unsigned char    Direction;  /* TTWIND_TLB_*  */
    unsigned char    Reserved0[2];
    unsigned int     Reserved1[2];
} TTWIND_NOC_TLB_CONFIG;

/* Input of IOCTL_TTWIND_CONFIGURE_TLB. No output buffer. */
typedef struct _TTWIND_CONFIGURE_TLB_IN {
    unsigned int          TlbId;
    unsigned int          Reserved;  /* zero */
    TTWIND_NOC_TLB_CONFIG Config;
} TTWIND_CONFIGURE_TLB_IN;

/*
 * Input of IOCTL_TTWIND_MAP_TLB.
 *
 * Maps the window's 2 MiB slice of BAR0 into the calling process. The
 * window may be (re)configured while mapped.
 */
typedef struct _TTWIND_MAP_TLB_IN {
    unsigned int TlbId;
    unsigned int CacheMode;      /* TTWIND_CACHE_UC / TTWIND_CACHE_WC */
} TTWIND_MAP_TLB_IN;

/* Output of IOCTL_TTWIND_MAP_TLB. */
typedef struct _TTWIND_MAP_TLB_OUT {
    unsigned __int64 UserVa;
} TTWIND_MAP_TLB_OUT;

/* --- Host system memory (sysmem) ------------------------------------- */

/*
 * Output of IOCTL_TTWIND_QUERY_SYSMEM. No input buffer.
 *
 * The driver allocates one cached host buffer, contiguous for the card, at
 * device start and exposes it to the chip through outbound iATU region 0
 * of the PCIe controller: NOC reads/writes addressed to
 * [NocAddress, NocAddress + TotalSize) on the PCIe tile land in the
 * buffer. This is the backing store for tt-metal's command queue.
 *
 * @TotalSize: bytes of sysmem, 0 when sysmem is unavailable (allocation
 *      failed, the iATU could not be programmed, or the loopback
 *      self-verification failed - including transiently while a reset
 *      is in flight). All other fields are 0 whenever TotalSize is 0.
 * @NocAddress: NOC address of byte 0 of the buffer as seen by any tile
 *      issuing a request to the PCIe tile (Blackhole noc_pcie_offset,
 *      4 << 58).
 * @DeviceIoAddr: device-PCIe-space (iATU region base) address of byte 0
 *      (0 in this version; NocAddress = noc_pcie_offset + DeviceIoAddr).
 * @ChannelSize: bytes per channel; ChannelCount * ChannelSize ==
 *      TotalSize. One channel in this version.
 * @MaxMapBytes: largest Length a single MAP_SYSMEM accepts (the whole
 *      buffer in this version - section mapping has no MDL size cap).
 * @PcieTileX: NOC0 x-coordinate of the active PCIe tile (2 or 11 on
 *      Blackhole, read from the tile's NOC_ID register), y is 0. This
 *      is the tile to target when reaching sysmem through a TLB window.
 */
typedef struct _TTWIND_QUERY_SYSMEM_OUT {
    unsigned __int64 TotalSize;    /* 0 = sysmem unavailable            */
    unsigned __int64 NocAddress;   /* 4 << 58                           */
    unsigned __int64 DeviceIoAddr; /* iATU region base (0)              */
    unsigned __int64 ChannelSize;  /* == TotalSize (one channel)        */
    unsigned int     ChannelCount; /* 1                                 */
    unsigned int     MaxMapBytes;  /* per-MAP_SYSMEM cap (== TotalSize) */
    unsigned int     PcieTileX;    /* active PCIe tile NOC0 x (y = 0)   */
    unsigned int     Reserved;     /* zero                              */
} TTWIND_QUERY_SYSMEM_OUT;

/*
 * Largest Length of one PIN_MEMORY: what one MDL can describe
 * (learn.microsoft.com, IoAllocateMdl).
 */
#define TTWIND_MAX_PIN_BYTES 0xFFFFF000u

/* TTWIND_PIN_MEMORY_IN.Flags: the card may read the memory, not write it. */
#define TTWIND_PIN_READ_ONLY 0x1u

/*
 * Input of IOCTL_TTWIND_PIN_MEMORY.
 *
 * Holds [UserVa, UserVa + Length) of the calling process in place and lets
 * the card reach it. UserVa and Length must be page aligned, Length
 * nonzero and at most TTWIND_MAX_PIN_BYTES. The program must be allowed to
 * write the memory itself, unless Flags say READ_ONLY. A handle cannot pin
 * the same UserVa twice (STATUS_OBJECT_NAME_COLLISION).
 *
 * STATUS_NOT_SUPPORTED without TTWIND_DEVICE_CAN_PIN, and
 * STATUS_DEVICE_NOT_READY without a sysmem buffer (QUERY_SYSMEM gives 0):
 * the card may use the bus only while its way to the buffer is proven.
 *
 * The pin ends with UNPIN_MEMORY, or at the latest when the handle is
 * closed or the process ends. What the card still sends to the address
 * after that is stopped by the IOMMU and does no harm, but wait for the
 * end of a transfer before unpinning, or its data is lost.
 */
typedef struct _TTWIND_PIN_MEMORY_IN {
    unsigned __int64 UserVa;
    unsigned __int64 Length;
    unsigned int     Flags;        /* TTWIND_PIN_READ_ONLY or 0         */
    unsigned int     Reserved;     /* must be 0                         */
} TTWIND_PIN_MEMORY_IN;

/*
 * Output of IOCTL_TTWIND_PIN_MEMORY.
 *
 * @CardAddress: the NOC address of the first byte on the PCIe tile, below
 *      1 << 58. The rest follows in one piece. It has nothing to do with
 *      the NocAddress of the sysmem buffer.
 */
typedef struct _TTWIND_PIN_MEMORY_OUT {
    unsigned __int64 CardAddress;
} TTWIND_PIN_MEMORY_OUT;

/* Input of IOCTL_TTWIND_UNPIN_MEMORY: as given to PIN_MEMORY. No output. */
typedef struct _TTWIND_UNPIN_MEMORY_IN {
    unsigned __int64 UserVa;
    unsigned __int64 Length;
} TTWIND_UNPIN_MEMORY_IN;

/*
 * Input of IOCTL_TTWIND_MAP_SYSMEM.
 *
 * Maps [Offset, Offset+Length) of the sysmem buffer into the calling
 * process as one contiguous, CACHED, read/write view (the buffer itself
 * is cached host RAM; PCIe DMA is cache-coherent on x64). Offset and
 * Length must be page aligned, Length nonzero, and the range in bounds.
 * Unmap with IOCTL_TTWIND_UNMAP_BAR (exact UserVa); mappings still live
 * when the handle closes are torn down automatically.
 */
typedef struct _TTWIND_MAP_SYSMEM_IN {
    unsigned __int64 Offset;       /* byte offset, page aligned         */
    unsigned __int64 Length;       /* bytes, page aligned, nonzero      */
} TTWIND_MAP_SYSMEM_IN;

/* Output of IOCTL_TTWIND_MAP_SYSMEM. */
typedef struct _TTWIND_MAP_SYSMEM_OUT {
    unsigned __int64 UserVa;       /* base of the new user mapping      */
    unsigned __int64 Length;       /* bytes actually mapped             */
} TTWIND_MAP_SYSMEM_OUT;

/*
 * Output of IOCTL_TTWIND_SYSMEM_STATUS. No input buffer.
 *
 * Diagnostic (the ARC_STATUS pattern): reports exactly how far the last
 * sysmem arm attempt got and what it observed, so a "sysmem
 * unavailable" QUERY_SYSMEM can be attributed to a stage. Everything
 * except the live iATU register readback is bookkeeping recorded by the
 * allocation/arm paths - reading it changes no driver or device state.
 * The iATU readback itself is read-only MMIO and is skipped (IatuValid
 * = 0) while the device is restricted or BAR2 is unmapped. Always
 * completes with STATUS_SUCCESS once the buffer checks out; the outcome
 * is in the payload.
 *
 * @Stage: TTWIND_SYSMEM_STAGE_* - the stage the last arm attempt was in
 *      when it stopped: the FAILING stage on failure (LastStatus says
 *      how), VERIFIED on success, NOT_RUN before the first attempt.
 * @LastStatus: NTSTATUS of the last arm attempt (0 = success; also 0
 *      when no arm has run yet - see Stage).
 * @TotalSize / @SysmemPhys: the achieved allocation and its address for the
 *      card (both 0 when every tier failed). Valid even when unverified.
 * @TierBytes / @TierResult: the allocation fallback ladder and each
 *      tier's outcome (Mm returns no NTSTATUS for a failed allocation, so
 *      the per-tier result is an enum, not a status).
 * @NocIdRaw: raw NOC_ID register value read by the last PCIe-instance
 *      detection (0 when detection never ran; 0xFFFFFFFF = dead read).
 * @PcieTileX: detected active PCIe tile x (0 = not detected).
 * @Verified: current SysmemVerified - 1 iff QUERY_SYSMEM reports the
 *      buffer.
 * @IatuValid: 1 when Iatu[] holds a live readback of outbound region
 *      0's registers, in the write order of the arm path: LOWER_BASE,
 *      UPPER_BASE, LOWER_TARGET, UPPER_TARGET, LOWER_LIMIT,
 *      UPPER_LIMIT, REGION_CTRL_1, REGION_CTRL_2, REGION_CTRL_3.
 * @Probes: the loopback observations of the last arm attempt: per probe
 *      the buffer offset, the two dwords written through the kernel VA,
 *      and the two dwords read back over the NOC. All-zero entries were
 *      not reached (an earlier probe failed first); Read1 is 0 when the
 *      all-1s early-out on Read0 skipped it.
 */
#define TTWIND_SYSMEM_STAGE_NOT_RUN         0u /* arm never attempted   */
#define TTWIND_SYSMEM_STAGE_NO_ALLOC        1u /* no buffer (all tiers) */
#define TTWIND_SYSMEM_STAGE_NO_REGS         2u /* BAR2/NOC_ID/TLB unmapped */
#define TTWIND_SYSMEM_STAGE_TILE_DETECT     3u /* failed detecting PCIe x */
#define TTWIND_SYSMEM_STAGE_IATU            4u /* iATU programming failed */
#define TTWIND_SYSMEM_STAGE_LOOPBACK        5u /* loopback failed       */
#define TTWIND_SYSMEM_STAGE_VERIFIED        6u /* fully armed           */

#define TTWIND_SYSMEM_TIER_NOT_TRIED 0u /* earlier tier succeeded       */
#define TTWIND_SYSMEM_TIER_FAILED    1u
#define TTWIND_SYSMEM_TIER_OK        2u

#define TTWIND_SYSMEM_ALLOC_TIERS 3u /* 1 GiB, 512 MiB, 256 MiB */
#define TTWIND_SYSMEM_LOOPBACK_PROBES 3u
#define TTWIND_SYSMEM_IATU_REGS 9u

typedef struct _TTWIND_SYSMEM_PROBE {
    unsigned __int64 Offset;     /* byte offset into the buffer         */
    unsigned int     Wrote0;
    unsigned int     Read0;
    unsigned int     Wrote1;
    unsigned int     Read1;
} TTWIND_SYSMEM_PROBE;

typedef struct _TTWIND_SYSMEM_STATUS_OUT {
    unsigned int     Stage;      /* TTWIND_SYSMEM_STAGE_*               */
    unsigned int     LastStatus; /* NTSTATUS of the last arm attempt    */
    unsigned __int64 TotalSize;  /* achieved allocation                 */
    unsigned __int64 SysmemPhys; /* the card's address (diagnostic)    */
    unsigned __int64 TierBytes[TTWIND_SYSMEM_ALLOC_TIERS];
    unsigned int     TierResult[TTWIND_SYSMEM_ALLOC_TIERS];
    unsigned int     NocIdRaw;   /* raw NOC_ID at last detection        */
    unsigned int     PcieTileX;  /* detected x, 0 if none               */
    unsigned int     Verified;   /* current SysmemVerified              */
    unsigned int     IatuValid;  /* 1 = Iatu[] is a live readback       */
    unsigned int     Iatu[TTWIND_SYSMEM_IATU_REGS]; /* region 0 regs    */
    TTWIND_SYSMEM_PROBE Probes[TTWIND_SYSMEM_LOOPBACK_PROBES];
    unsigned int     Reserved[2]; /* zero                               */
} TTWIND_SYSMEM_STATUS_OUT;

/* --- ARC (SMC) firmware messaging / reset ---------------------------- */

/*
 * Input and output of IOCTL_TTWIND_SMC_MSG.
 *
 * One synchronous 8x32-bit message exchange with the ARC (SMC) firmware,
 * the same wire format as tt-kmd's TENSTORRENT_IOCTL_SMC_MSG (msgqueue.c
 * `struct arc_msg`): Message[0] is the header (message type in the low
 * byte; type-specific fields above it), Message[1..7] the payload. The
 * response overwrites all eight words.
 *
 * Unlike the Linux POST/POLL/ABANDON interface this call blocks (bounded
 * by the driver's internal ~1.5 s timeout) and returns the response
 * directly; the driver's sequential IOCTL queue serializes concurrent
 * callers. The driver does NOT interpret the firmware status in the
 * response Message[0]; a response with a nonzero status still completes
 * successfully. Errors:
 *   STATUS_NOT_SUPPORTED         no usable message queue (old firmware),
 *                                or the message is TRIGGER_RESET (0x56);
 *                                use IOCTL_TTWIND_RESET_DEVICE
 *   STATUS_IO_TIMEOUT            firmware never produced a response
 *   STATUS_DEVICE_DOES_NOT_EXIST all-1s reads; device is gone/hung
 *   STATUS_DEVICE_NOT_READY      device not started / firmware not ready
 *   STATUS_DEVICE_PROTOCOL_ERROR the message queue holds impossible
 *                                values; only a reset cures that
 */
typedef struct _TTWIND_SMC_MSG_INOUT {
    unsigned int Message[8];
} TTWIND_SMC_MSG_INOUT;

/*
 * Input of IOCTL_TTWIND_SET_POWER_STATE. No output buffer.
 *
 * Which parts of the card this handle needs. The card gets what all open
 * handles together ask for, as with tt-kmd. A new handle asks for
 * TTWIND_POWER_DEFAULT, so a program that never sends this ioctl finds
 * everything on. When nobody asks for anything any more, because the last
 * handle has closed or by this ioctl, the driver waits five seconds and
 * then puts the card to rest: lowest clock, compute cores and GDDR
 * interface off. The next handle wakes it before its open returns.
 *
 * A handle that has given up a part must not touch it: an access to a
 * tile without a clock can freeze the PC. Reading the firmware's telemetry
 * is safe in any state.
 *
 * When the firmware does not take the message that wakes the card, this
 * call fails, and everything that could reach the card fails with
 * STATUS_DEVICE_NOT_READY until a later try succeeds.
 */
#define TTWIND_POWER_MAX_AI_CLK       (1u << 0) /* the highest AI clock  */
#define TTWIND_POWER_MRISC_PHY_WAKEUP (1u << 1) /* the GDDR interface    */
#define TTWIND_POWER_TENSIX_ENABLE    (1u << 2) /* the compute cores     */
#define TTWIND_POWER_L2CPU_ENABLE     (1u << 3) /* the big RISC-V cores  */
#define TTWIND_POWER_ALL              0x7FFFu   /* and what may follow   */
#define TTWIND_POWER_DEFAULT (TTWIND_POWER_ALL & ~TTWIND_POWER_MAX_AI_CLK)

typedef struct _TTWIND_SET_POWER_STATE_IN {
    unsigned int PowerFlags;     /* TTWIND_POWER_*, at most POWER_ALL */
    unsigned int Reserved;       /* must be 0 */
} TTWIND_SET_POWER_STATE_IN;

/*
 * Input of IOCTL_TTWIND_RESET_DEVICE. No output buffer.
 *
 * Split reset model (v2, hardened after the 2026-08-30 hard-freeze;
 * mirrors tt-kmd's arm-then-recover flow): RESET_DEVICE only ARMS the
 * reset and returns immediately - it never sleeps, polls, or touches
 * BAR/MMIO space after the arm writes, because on this platform a
 * driver-side MMIO read during the momentary link-down window stalls
 * the CPU uninterruptibly and hard-freezes the machine. Recovery is
 * the separate IOCTL_TTWIND_POST_RESET below.
 *
 * What RESET_DEVICE does: refuse-if-busy checks -> bump the reset
 * generation (invalidating every OTHER open handle; the resetting
 * handle carries forward) -> reclaim all TLB window allocations ->
 * save config space -> set the reset marker (PCI COMMAND parity bit,
 * config write) -> enter the RESTRICTED state -> tell the chip to reset
 * -> return. The parent bridge is never touched. If the config-space
 * vendor ID reads all-1s the device is already off the bus:
 * STATUS_DEVICE_DOES_NOT_EXIST, nothing armed.
 *
 * How the chip is told depends on the board:
 *  - p100: the DBI interface timer (two config writes that make the chip
 *    reset itself; tt-kmd's "ASIC reset"). Nothing is probed first, so
 *    it also works when MMIO is wedged.
 *  - p150: the firmware's own reset message (tt-kmd's "ASIC + DMC
 *    reset"). On a real p150a under Windows the interface timer took the
 *    PCIe link down for good, until the PC was switched off; the
 *    firmware message worked. It needs a firmware that answers. If it
 *    does not, the call fails with STATUS_DEVICE_HARDWARE_ERROR and has
 *    changed nothing: switch the PC off and on again.
 *  - p300: not at all, STATUS_NOT_SUPPORTED. That message would restart
 *    both chips of the board, and the other one has its own driver.
 *
 * It is refused with STATUS_DEVICE_BUSY while ANY user mapping of
 * device memory exists on any handle (no user-PTE revocation on
 * Windows yet, and a user read of BAR space during the link-down
 * window would stall the machine exactly like a kernel one). Unmap
 * everything first. Re-arming while already restricted is permitted
 * and idempotent on a p100 (the original config save is kept); a p150
 * refuses it, because its firmware cannot be asked in that state.
 *
 * RESTRICTED state: until POST_RESET succeeds, only the ioctls that do
 * not need the hardware are accepted: GET_DEVICE_INFO, LINK_STATUS,
 * UNMAP_BAR, RESET_DEVICE, POST_RESET, SET_USE, GET_USE, REPORT_HANG, and
 * QUERY_SYSMEM, ARC_STATUS and SYSMEM_STATUS (which then report without
 * touching the card). Every other ioctl fails with
 * STATUS_REINITIALIZATION_NEEDED before touching hardware. Stale handles (opened before the reset) fail everything with
 * STATUS_DEVICE_REMOVED. A card whose NOC is already hung when the
 * driver starts is put in the same state, as tt-kmd does, and so is one
 * that stops answering later (REPORT_HANG).
 *
 * STARTING state: after power-on the firmware can need up to a minute.
 * Until it is ready (or 60 s have passed) the same short list is
 * accepted and everything else fails with STATUS_DEVICE_NOT_READY; try
 * again.
 *
 * With TTWIND_RESET_BY_OTHERS the driver does everything but tell the chip:
 * the caller does that by other means, for example through the controller of
 * a Galaxy server, which restarts all of its cards at once. No firmware is
 * asked, so it also works on a card that does not answer.
 *
 * Reserved must be 0.
 */
#define TTWIND_RESET_BY_OTHERS 0x1u

typedef struct _TTWIND_RESET_DEVICE_IN {
    unsigned int Flags;          /* TTWIND_RESET_BY_OTHERS or 0 */
    unsigned int Reserved;       /* must be 0 */
} TTWIND_RESET_DEVICE_IN;

/*
 * Input of IOCTL_TTWIND_POST_RESET. No output buffer.
 *
 * Completes a reset armed by RESET_DEVICE. Cheap and retryable: give
 * the DBI timer a ~1-2 s grace period after RESET_DEVICE (tt-kmd's
 * userspace sleeps ~2 s before polling, warm_reset.cpp), then call
 * this repeatedly (e.g. every 100 ms, total budget ~15 s) until it
 * stops returning a retryable status. It performs, in order:
 * config-space probe for the device's return (vendor ID) ->
 * reset-marker check -> full config-space restore (BARs, MSI, PCIe
 * DevCtl incl. MaxPayload/MaxReadRequest; COMMAND register last) ->
 * re-save of the restored config -> ONE bounded MMIO sanity readback
 * (the first MMIO touch since the arm) -> wait for the firmware, up to
 * 60 s (training the GDDR memory can take 40 s), so this call can block
 * for that long; CancelIoEx ends the wait -> leave the RESTRICTED state
 * -> ARC firmware power-up (failures logged, not fatal - diagnose with
 * ARC_STATUS). A firmware that is still not ready after 60 s is not an
 * error: the device then works without it, as with tt-kmd.
 *
 * Statuses:
 *  - STATUS_SUCCESS: recovered (or nothing was pending).
 *  - STATUS_DEVICE_DOES_NOT_EXIST: device not back on the bus yet;
 *    still restricted - keep polling.
 *  - STATUS_DEVICE_BUSY: reset pending - the device answers config
 *    cycles but the reset marker is still set, i.e. the DBI timer has
 *    not fired yet; still restricted - keep polling. If the FULL
 *    polling budget expires with every poll returning this, the chip
 *    ignored the trigger - that terminal diagnosis is the caller's,
 *    never the driver's (a single early sample cannot tell "not yet"
 *    from "never", and v100.3.4's in-driver verdict un-restricted the
 *    device just before a late-firing reset). Recover by re-arming
 *    RESET_DEVICE (allowed while restricted) or PnP disable/enable.
 *  - STATUS_DEVICE_DATA_ERROR: config restore failed/incomplete;
 *    still restricted - retry.
 *  - STATUS_IO_DEVICE_ERROR: the device answers config cycles but the
 *    MMIO sanity readback failed or the NOC is hung; still restricted -
 *    retry, or re-arm RESET_DEVICE.
 *  - STATUS_CANCELLED / STATUS_DEVICE_NOT_READY: the wait for the
 *    firmware was cancelled by the caller / cut short because the PC is
 *    going to sleep or the driver is stopping. The device is in the
 *    STARTING state then, and the driver goes on waiting by itself.
 * The restricted state is never permanent: POST_RESET can always be
 * retried, RESET_DEVICE can always re-arm, and only PnP removal makes
 * the device dead.
 *
 * TTWIND_POST_RESET_CANCEL ends a RESET_BY_OTHERS that is certain not to
 * come, because whoever was to trigger it has refused: the card is then used
 * again without waiting. If it does come after all, the driver reads a card
 * that leaves the bus, which can stop the PC. Any other reset cannot be
 * called off: STATUS_INVALID_DEVICE_STATE.
 *
 * Reserved must be 0.
 */
#define TTWIND_POST_RESET_CANCEL 0x1u

typedef struct _TTWIND_POST_RESET_IN {
    unsigned int Flags;          /* TTWIND_POST_RESET_CANCEL or 0 */
    unsigned int Reserved;       /* must be 0 */
} TTWIND_POST_RESET_IN;

/*
 * Output of IOCTL_TTWIND_ARC_STATUS. No input buffer.
 *
 * Diagnostic: performs one live, bounded ARC message-queue discovery
 * probe and reports what it observed. Read-only on the device (NOC
 * reads of the ARC tile only); always completes with STATUS_SUCCESS
 * when the device is started - the outcome is in the payload.
 *
 * The ARC APB block (reset-unit scratch registers and the doorbell) is
 * probed through three candidate routes on tile (8,0):
 *   1. NOC, low alias: NOC address = 0x80000000 + APB offset (what
 *      tt-kmd uses; boot status at 0x80030408),
 *   2. NOC, high window: NOC address = 0x8_80000000 + APB offset
 *      (Wormhole's ARC-over-NOC addressing),
 *   3. BAR0 AXI aperture: BAR0 offset 0x1FF00000 + APB offset (what
 *      tt-umd's read_from_arc_apb uses over PCIe when available).
 * The CSM (message ring memory) is always accessed via the NOC low
 * alias (NOC address = CSM address, 0x100xxxxx), which is what tt-kmd
 * does and is verified to decode on this hardware.
 *
 * @Stage: TTWIND_ARC_STAGE_*.
 * @LastStatus: NTSTATUS of the probe (0 on full success).
 * @BootStatusLow / @BootStatusHigh / @BootStatusAxi: raw single reads
 *      of SCRATCH_RAM_2 (boot status) through routes 1 / 2 / 3.
 *      BootStatusAxi is 0xFFFFFFFF when the aperture is unmapped
 *      (BAR0 too small).
 * @Route: TTWIND_ARC_ROUTE_* the driver selected for APB access.
 * @QcbPtr: raw SCRATCH_RAM_11 (queue control block pointer) read
 *      through the selected route; 0 if none selected.
 * @QueueBase / @NumEntries: decoded firmware queue, when Stage is
 *      TTWIND_ARC_STAGE_QUEUE_OK.
 * @ErrorStatus: the firmware's error register (SCRATCH_RAM_4), a set of
 *      TTWIND_ARC_ERROR_* bits; 0xFFFFFFFF when it could not be read.
 *
 * Routes 2 and 3 are only tried on boards that use PCIe tile 1 (p100).
 * On p150 boards the BAR0 range behind route 3 is reserved, and both
 * boot-status fields read 0xFFFFFFFF.
 */
/* The 12V-2x6 power plug is missing or not pushed in all the way. */
#define TTWIND_ARC_ERROR_CABLE_FAULT (1u << 1)

#define TTWIND_ARC_STAGE_NOT_STARTED   0u /* device/hw not ready       */
#define TTWIND_ARC_STAGE_NO_BOOT_READY 1u /* no route showed ready     */
#define TTWIND_ARC_STAGE_BAD_QUEUE     2u /* ready, but QCB/queue bad  */
#define TTWIND_ARC_STAGE_QUEUE_OK      3u /* queue located             */

#define TTWIND_ARC_ROUTE_NONE     0u
#define TTWIND_ARC_ROUTE_NOC_LOW  1u /* NOC 0x80000000 + APB offset    */
#define TTWIND_ARC_ROUTE_NOC_HIGH 2u /* NOC 0x8_80000000 + APB offset  */
#define TTWIND_ARC_ROUTE_AXI      3u /* BAR0 0x1FF00000 + APB offset   */

typedef struct _TTWIND_ARC_STATUS_OUT {
    unsigned int Stage;
    unsigned int LastStatus;     /* NTSTATUS of the probe              */
    unsigned int BootStatusLow;  /* SCRATCH_RAM_2 via NOC low alias    */
    unsigned int BootStatusHigh; /* SCRATCH_RAM_2 via NOC high window  */
    unsigned int BootStatusAxi;  /* SCRATCH_RAM_2 via BAR0 aperture    */
    unsigned int Route;          /* TTWIND_ARC_ROUTE_* selected        */
    unsigned int QcbPtr;         /* SCRATCH_RAM_11 via selection       */
    unsigned int QueueBase;
    unsigned int NumEntries;
    unsigned int ErrorStatus;    /* SCRATCH_RAM_4 via selection        */
} TTWIND_ARC_STATUS_OUT;

/*
 * Output of IOCTL_TTWIND_LINK_STATUS. No input buffer.
 *
 * The PCIe settings that decide how fast the card can move data, read
 * live from the card's config space. No BAR is touched, so this works in
 * every state of the device. The fields are the raw registers of the PCI
 * Express capability; ttwind-info shows how to decode them.
 */
typedef struct _TTWIND_LINK_STATUS_OUT {
    unsigned int   DeviceCapabilities; /* + 0x04: what the card can do   */
    unsigned int   LinkCapabilities;   /* + 0x0C: its top speed, width   */
    unsigned short DeviceControl;      /* + 0x08: payload, read request  */
    unsigned short LinkStatus;         /* + 0x12: speed, width in use    */
    unsigned short Command;            /* PCI COMMAND register           */
    unsigned short CapabilityOffset;   /* where the capability starts    */
} TTWIND_LINK_STATUS_OUT;

/*
 * Output of IOCTL_TTWIND_TELEMETRY. No input buffer.
 *
 * What the firmware says about the card (clock, power, temperatures), read
 * from its telemetry table without a message to it. Values[] is indexed by
 * the firmware's own tag numbers (tt-umd's TelemetryTag); bit n of Valid is
 * set when the firmware reports tag n. ProcessIds[] are the programs that
 * have the card open, each once, without handles that only watch.
 */
#define TTWIND_TELEMETRY_TAGS      64u
#define TTWIND_TELEMETRY_PROCESSES 16u

#define TTWIND_TELEMETRY_AT_REST   0x1u /* Flags: the card is at rest */

typedef struct _TTWIND_TELEMETRY_OUT {
    unsigned __int64 Valid;
    unsigned int     Flags;        /* TTWIND_TELEMETRY_AT_REST          */
    unsigned int     ProcessCount; /* entries of ProcessIds[] in use    */
    unsigned int     ProcessIds[TTWIND_TELEMETRY_PROCESSES];
    unsigned int     Values[TTWIND_TELEMETRY_TAGS];
} TTWIND_TELEMETRY_OUT;

/*
 * Input of IOCTL_TTWIND_SET_USE and output of IOCTL_TTWIND_GET_USE.
 *
 * How much of the card is in use, for people who watch it. Neither the
 * firmware nor the driver can know this: programs hand out the card's
 * memory themselves and start the cores through their windows. So a program
 * tells it about itself with SET_USE, about once a second, and GET_USE
 * adds up what the open handles have told. What a handle told ends with
 * it, and its Busy counts for TTWIND_USE_FRESH_MS only.
 *
 * The driver bases no decision on these numbers. Neither ioctl touches
 * the card.
 *
 * @MemoryUsed: bytes of the card's memory (GDDR).
 * @BusyPerMille: share of the time in which cores were at work, 0..1000.
 * @Reserved: must be 0.
 */
#define TTWIND_USE_FRESH_MS 3000u

typedef struct _TTWIND_USE {
    unsigned __int64 MemoryUsed;
    unsigned int     BusyPerMille;
    unsigned int     Reserved;
} TTWIND_USE;

/*
 * Input of IOCTL_TTWIND_REPORT_HANG. No output buffer.
 *
 * A program that has the card mapped tells the driver that the card has
 * stopped answering: reads give all-1s after the completion timeout. The
 * driver does not look for itself, because each read of a hung card can
 * stop the PC. It takes the views of the card away from every program (an
 * access after that is an access violation; views of sysmem stay) and
 * makes all other handles stale. The device is then RESTRICTED, see
 * RESET_DEVICE. The handle that reports stays valid and can ask for a
 * reset. On a p150 the firmware has to do that, and to ask it takes a read
 * of the card, with the risk above: to switch the PC fully off and on is
 * the safe way. A stop and start of the device, and a sleep of the PC,
 * end the state too.
 *
 * The driver comes to the same end by itself when one of its own reads
 * gives all-1s and another look confirms it, and it looks when a program
 * opens a card that nobody else has open.
 *
 * Succeeds without doing anything if the device is restricted already or
 * its firmware is still starting. Flags and Reserved must be 0.
 */
typedef struct _TTWIND_REPORT_HANG_IN {
    unsigned int Flags;          /* must be 0 */
    unsigned int Reserved;       /* must be 0 */
} TTWIND_REPORT_HANG_IN;

/*
 * Output of IOCTL_TTWIND_TELEMETRY_LIST. No input buffer.
 *
 * Everything in the firmware's telemetry table, in its order, with the
 * firmware's own tag numbers. TELEMETRY only has room for the tags below 64;
 * firmware 19.x has more.
 */
#define TTWIND_TELEMETRY_LIST_MAX 256u

typedef struct _TTWIND_TELEMETRY_LIST_OUT {
    unsigned int Count;            /* entries of Entries[] in use       */
    unsigned int Flags;            /* TTWIND_TELEMETRY_AT_REST          */
    struct {
        unsigned int Tag;
        unsigned int Value;
    } Entries[TTWIND_TELEMETRY_LIST_MAX];
} TTWIND_TELEMETRY_LIST_OUT;

/*
 * Output of IOCTL_TTWIND_TRAFFIC. No input buffer.
 *
 * What has passed between the PC and the card, and in and out of the card's
 * memory, whoever started it: counters of the PCI Express tile and of the
 * GDDR tiles (tt-isa-documentation, NoC/Counters.md). They count words of
 * TTWIND_TRAFFIC_WORD_BYTES, and a word that is only partly used counts as
 * one, so reading single registers looks like more than it is.
 *
 * The counters of the card wrap around after 3 s at full speed. The driver
 * adds up what is new each time somebody asks, so ask about once a second;
 * after a longer break it starts from there and leaves out what was before.
 * The memory of a card at rest is not asked, and has nothing to say.
 */
#define TTWIND_TRAFFIC_WORD_BYTES 64u

typedef struct _TTWIND_TRAFFIC_OUT {
    unsigned __int64 WordsToCard;
    unsigned __int64 WordsFromCard;
    unsigned __int64 WordsFromMemory;
    unsigned __int64 WordsToMemory;
} TTWIND_TRAFFIC_OUT;

#ifdef __cplusplus
static_assert(sizeof(TTWIND_DEVICE_INFO_OUT) == 120,
              "TTWIND_DEVICE_INFO_OUT wire size changed");
static_assert(sizeof(TTWIND_MAP_BAR_IN) == 24, "wire size");
static_assert(sizeof(TTWIND_MAP_BAR_OUT) == 16, "wire size");
static_assert(sizeof(TTWIND_UNMAP_BAR_IN) == 8, "wire size");
static_assert(sizeof(TTWIND_ALLOCATE_TLB_IN) == 8, "wire size");
static_assert(sizeof(TTWIND_ALLOCATE_TLB_OUT) == 8, "wire size");
static_assert(sizeof(TTWIND_FREE_TLB_IN) == 8, "wire size");
static_assert(sizeof(TTWIND_NOC_TLB_CONFIG) == 32, "wire size");
static_assert(sizeof(TTWIND_CONFIGURE_TLB_IN) == 40, "wire size");
static_assert(sizeof(TTWIND_MAP_TLB_IN) == 8, "wire size");
static_assert(sizeof(TTWIND_MAP_TLB_OUT) == 8, "wire size");
static_assert(sizeof(TTWIND_QUERY_SYSMEM_OUT) == 48, "wire size");
static_assert(sizeof(TTWIND_SYSMEM_PROBE) == 24, "wire size");
static_assert(sizeof(TTWIND_SYSMEM_STATUS_OUT) == 192, "wire size");
static_assert(sizeof(TTWIND_MAP_SYSMEM_IN) == 16, "wire size");
static_assert(sizeof(TTWIND_MAP_SYSMEM_OUT) == 16, "wire size");
static_assert(sizeof(TTWIND_SMC_MSG_INOUT) == 32, "wire size");
static_assert(sizeof(TTWIND_RESET_DEVICE_IN) == 8, "wire size");
static_assert(sizeof(TTWIND_POST_RESET_IN) == 8, "wire size");
static_assert(sizeof(TTWIND_ARC_STATUS_OUT) == 40, "wire size");
static_assert(sizeof(TTWIND_LINK_STATUS_OUT) == 16, "wire size");
static_assert(sizeof(TTWIND_TELEMETRY_OUT) == 336, "wire size");
static_assert(sizeof(TTWIND_USE) == 16, "wire size");
static_assert(sizeof(TTWIND_TELEMETRY_LIST_OUT) == 2056, "wire size");
static_assert(sizeof(TTWIND_TRAFFIC_OUT) == 32, "wire size");
static_assert(sizeof(TTWIND_REPORT_HANG_IN) == 8, "wire size");
#else
C_ASSERT(sizeof(TTWIND_DEVICE_INFO_OUT) == 120);
C_ASSERT(sizeof(TTWIND_MAP_BAR_IN) == 24);
C_ASSERT(sizeof(TTWIND_MAP_BAR_OUT) == 16);
C_ASSERT(sizeof(TTWIND_UNMAP_BAR_IN) == 8);
C_ASSERT(sizeof(TTWIND_ALLOCATE_TLB_IN) == 8);
C_ASSERT(sizeof(TTWIND_ALLOCATE_TLB_OUT) == 8);
C_ASSERT(sizeof(TTWIND_FREE_TLB_IN) == 8);
C_ASSERT(sizeof(TTWIND_NOC_TLB_CONFIG) == 32);
C_ASSERT(sizeof(TTWIND_CONFIGURE_TLB_IN) == 40);
C_ASSERT(sizeof(TTWIND_MAP_TLB_IN) == 8);
C_ASSERT(sizeof(TTWIND_MAP_TLB_OUT) == 8);
C_ASSERT(sizeof(TTWIND_QUERY_SYSMEM_OUT) == 48);
C_ASSERT(sizeof(TTWIND_SYSMEM_PROBE) == 24);
C_ASSERT(sizeof(TTWIND_SYSMEM_STATUS_OUT) == 192);
C_ASSERT(sizeof(TTWIND_MAP_SYSMEM_IN) == 16);
C_ASSERT(sizeof(TTWIND_MAP_SYSMEM_OUT) == 16);
C_ASSERT(sizeof(TTWIND_SMC_MSG_INOUT) == 32);
C_ASSERT(sizeof(TTWIND_RESET_DEVICE_IN) == 8);
C_ASSERT(sizeof(TTWIND_POST_RESET_IN) == 8);
C_ASSERT(sizeof(TTWIND_ARC_STATUS_OUT) == 40);
C_ASSERT(sizeof(TTWIND_LINK_STATUS_OUT) == 16);
C_ASSERT(sizeof(TTWIND_TELEMETRY_OUT) == 336);
C_ASSERT(sizeof(TTWIND_USE) == 16);
C_ASSERT(sizeof(TTWIND_TELEMETRY_LIST_OUT) == 2056);
C_ASSERT(sizeof(TTWIND_TRAFFIC_OUT) == 32);
C_ASSERT(sizeof(TTWIND_REPORT_HANG_IN) == 8);
#endif
