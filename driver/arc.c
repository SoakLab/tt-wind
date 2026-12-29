/* SPDX-License-Identifier: Apache-2.0 */
/*
 * arc.c - ARC (SMC) firmware messaging and power management for
 * Tenstorrent Blackhole.
 *
 * Changed in the p150 fork, 2026-12-25 and 2026-12-26: routes b and c
 * below are used on p100 boards only, the driver waits for a firmware
 * that is still starting, every reply is matched to its request, and
 * short waits really are short.
 *
 * Protocol (all facts taken from tt-kmd; file:line refer to the
 * reference tree):
 *
 *  - The ARC management processor sits at NOC0 tile (8, 0)
 *    (blackhole.c:60-61 ARC_X/ARC_Y). Its "reset scratch" registers are
 *    at NOC address 0x80030400 + 4*N (blackhole.c:62 RESET_SCRATCH).
 *  - Scratch 2 is the boot status; bit 0 means the firmware is ready
 *    for mailbox messages (blackhole.c:77-78). tt-kmd polls it for up
 *    to 500 ms (blackhole.c:69, 573-584) before each message. When it
 *    takes over a card it waits longer, up to 60 s, until bits 2:1 no
 *    longer say 1 ("hardware init started") either: the firmware is
 *    still training the GDDR memory until then, which can take 40 s.
 *  - Scratch 4 is the error status; bit 1 reports a power plug that is
 *    missing or not pushed in all the way.
 *  - Scratch 11 holds a pointer (an address inside the ARC CSM SRAM,
 *    0x10000000..+512 KiB, telemetry.h:82-83) to the Queue Control
 *    Block: u32[0] = queue base address, u32[1] & 0xFF = number of
 *    entries (blackhole.c:67, 586-596).
 *  - Queue layout (msgqueue.h:17-23, msgqueue.c): a 32-byte header at
 *    the base (request write pointer at +0x00, response read pointer at
 *    +0x04, request read pointer at +0x10, response write pointer at
 *    +0x14), then num_entries 32-byte request slots, then num_entries
 *    32-byte response slots. Pointers run 0..2*num_entries-1 so
 *    occupancy is (wptr - rptr) mod 2n and the slot index is ptr mod n.
 *  - A message is eight u32s: header word (message type in the low
 *    byte), then seven payload words (msgqueue.h:12-15).
 *  - After pushing a request, writing 0 to NOC address 0x800B0000 on
 *    the ARC tile triggers the firmware's queue processor
 *    (blackhole.c:68, 599-604).
 *  - Responses are polled with a 1000 ms timeout, sleeping 100-200 us
 *    between polls (msgqueue.h:18, msgqueue.c:197-210). An all-1s read
 *    of any queue pointer means the device is gone or the NOC path is
 *    hung (msgqueue.c:27-38).
 *  - The firmware takes requests in order and posts exactly one
 *    response for each, so the response to the request at position p
 *    of the request ring is at position p of the response ring.
 *
 * How the ARC's registers and memory are addressed (why there is a
 * route probe): the protocol touches two distinct ARC resources.
 *
 * 1. The CSM SRAM (the message rings and queue control block), 32-bit
 *    addresses 0x10000000..+512K. It is reached over the NOC at its
 *    plain address (NOC address == CSM address) - tt-kmd's addressing
 *    (blackhole.c:328-344 with telemetry.h:82-83), and verified on
 *    this hardware (a NOC0 (8,0) read of 0x10000100 returns live CSM
 *    data). CSM access is therefore always NOC, low alias.
 *
 * 2. The APB block (reset-unit scratch registers at APB offset
 *    0x304xx, the doorbells) has THREE known routes, and which ones
 *    decode varies with board/firmware - on this machine's card both
 *    NOC routes read as zero while the same TLB path reads Tensix
 *    tiles and CSM correctly, so the aperture route matters:
 *     a. NOC low alias: NOC address = 0x80000000 + APB offset. What
 *        tt-kmd uses (blackhole.c:62-68, scratch at 0x80030400+4N) and
 *        tt-umd's Blackhole NOC fallback (blackhole_arc_apb.cpp:45-48,
 *        ARC_NOC_XBAR_ADDRESS_START = 0x80000000 +
 *        SCRATCH_RAM_N 0x304xx, blackhole_implementation.hpp:234,244).
 *     b. NOC high window: NOC address = 0x8_80000000 + APB offset.
 *        Wormhole's ARC-over-NOC addressing (scratch at 0x880030060,
 *        wormhole_implementation.hpp:292-312,
 *        test_cluster_wh.cpp:1060-1084); Blackhole declares the
 *        matching 0x8_00000000 XBAR map base as
 *        ARC_NOC_TO_ARC_XBAR_MAP_ADDRESS_START
 *        (blackhole_implementation.hpp:235). Only tried on p100
 *        boards, on which the original author tested it; tt-kmd does
 *        not use it on any Blackhole board.
 *     c. BAR0 AXI aperture: BAR0 offset 0x1FF00000 + APB offset, no
 *        NOC at all. This is what tt-umd's read_from_arc_apb actually
 *        uses over PCIe where available (blackhole_tt_device.cpp:
 *        252-271, ARC_APB_BAR0_XBAR_OFFSET_START = 0x1FF00000,
 *        blackhole_implementation.hpp:219) - e.g. the boot-status wait
 *        at blackhole_tt_device.cpp:190-220. Only p100 boards have it:
 *        on p150 boards this part of BAR0 is reserved, so route c is
 *        skipped there, by the same PCIe tile check that tt-umd makes
 *        (blackhole_arc_apb.cpp, is_arc_available_over_axi). See
 *        TtWindArcOnPcie1.
 * p150 boards use route a. On p100 boards discovery probes a->b->c with
 * reads only and selects the first route whose boot status answers with
 * the ready bit. The choice is cached in Ctx->ArcRoute and used for
 * every APB access. APB writes (doorbell) happen only through a route
 * that already answered.
 *
 * All kernel NOC access goes through the reserved topmost 2 MiB TLB
 * window (tt-kmd reserves the same one, blackhole.c:43, 702-703),
 * reprogrammed for each access exactly like tt-kmd's
 * bh_configure_kernel_tlb (blackhole.c:238-251). ArcLock serializes the
 * window and the mailbox; everything here runs at PASSIVE_LEVEL and
 * every wait is bounded: a millisecond of short stalls, then
 * KeDelayExecutionThread (TtWindArcWait) - the mailbox path can never
 * spin at elevated IRQL or wait unboundedly.
 *
 * Power management (the reason this file exists): with no power
 * management, a NOC access to a powered-down tile (e.g. an ETH tile)
 * hangs the chip's NOC<->PCIe path until reboot. tt-kmd raises the ASIC
 * to the A0 state at probe (ARC_MSG_TYPE_ASIC_STATE0, blackhole.c:70,
 * 732-736) and raises tile power at open by sending the aggregated
 * POWER_SETTING message (message 0x21; header carries a validity byte
 * and the 15-bit power flags, blackhole.c:74, 919-929; aggregation and
 * the legacy-open default flags in chardev.c:626-693, 1075-1077). We
 * mirror that at device start, and send the corresponding power-down
 * (flags = 0, then ASIC_STATE3, blackhole.c:71, 803-825) at stop.
 */

#include "ttwind.h"

/* ARC tile NOC coordinates (NOC0). */
#define TTWIND_ARC_X 8u
#define TTWIND_ARC_Y 0u

/*
 * APB-relative register offsets (add a route base; see file header).
 * Scratch bank per tt-umd SCRATCH_RAM_N = 0x30400 + 4N
 * (blackhole_implementation.hpp:244,257-265), matching tt-kmd's
 * RESET_SCRATCH(N) = 0x80030400 + 4N less the 0x80000000 window base.
 */
#define TTWIND_ARC_APB_SCRATCH(n)       (0x30400u + ((n) * 4u))
#define TTWIND_ARC_BOOT_STATUS          TTWIND_ARC_APB_SCRATCH(2)
#define TTWIND_ARC_BOOT_STATUS_READY    0x1u
#define TTWIND_ARC_BOOT_HW_INIT_MASK    0x6u  /* bits 2:1                */
#define TTWIND_ARC_BOOT_HW_INIT_STARTED 0x2u  /* bits 2:1 == 1           */
#define TTWIND_ARC_ERROR_STATUS         TTWIND_ARC_APB_SCRATCH(4)
#define TTWIND_ARC_MSG_QCB_PTR          TTWIND_ARC_APB_SCRATCH(11)
#define TTWIND_ARC_TELEMETRY_DATA       TTWIND_ARC_APB_SCRATCH(12)
#define TTWIND_ARC_TELEMETRY_TAGS       TTWIND_ARC_APB_SCRATCH(13)

/* The telemetry value with one bit for each working column of cores. */
#define TTWIND_TELEMETRY_TENSIX_COLUMNS 34u
#define TTWIND_TELEMETRY_BUNDLE_VERSION 28u

/*
 * From this firmware on POWER_SETTING also stops the clock of the compute
 * cores. 18.12 has the message, but only for the clock speed and the GDDR
 * (tt-system-firmware, bh_arc/power.c of v18.12.2 and v19.0.0).
 */
#define TTWIND_ARC_BUNDLE_19_0          0x13000000u
#define TTWIND_TELEMETRY_MAX_ENTRIES    1024u

/* The NOC interface of a GDDR tile; that for NOC 1 is 64 KiB further. */
#define TTWIND_BH_GDDR_NIU              0xFFB20000ull
/* A counter wraps after 2^32 words, one per clock: 3.18 s at 1350 MHz. */
#define TTWIND_TRAFFIC_FRESH_MS         3000u

/*
 * The compute cores (Tensix tiles), and the registers in each of them that
 * tell whether its processors are stopped and that stop its clock. Values
 * as in the card's own firmware: noc_init.c and reset.c in
 * tt-system-firmware.
 */
#define TTWIND_TENSIX_COLUMNS           14u
#define TTWIND_TENSIX_FIRST_Y           2u
#define TTWIND_TENSIX_LAST_Y            11u
#define TTWIND_TENSIX_NIU_CFG_0         0xFFB20100u
#define TTWIND_NIU_TILE_CLK_OFF         (1u << 12)
#define TTWIND_NIU_NOC_ID_TRANSLATE     (1u << 14)
#define TTWIND_TENSIX_SOFT_RESET_0      0xFFB121B0u
#define TTWIND_TENSIX_ALL_RISC_RESET    0x47800u

/* The firmware's answer to a message type that it does not know. */
#define TTWIND_ARC_ANSWER_UNKNOWN       0xFFu

/*
 * Doorbells that make the firmware service the message queue. On the
 * NOC routes: tt-kmd's MSI FIFO, XBAR address 0x800B0000 = APB offset
 * 0xB0000, written with 0 (blackhole.c:68, 599-604). On the AXI route:
 * tt-umd's ARC_MISC_CNTL IRQ0 trigger, APB offset 0x30100 written with
 * 1<<16 (blackhole_implementation.hpp:252-253 ARC_FW_INT_ADDR/VAL,
 * used route-independently by blackhole_arc_message_queue.cpp:64-66) -
 * each route uses the doorbell its reference implementation validated.
 */
#define TTWIND_ARC_MSI_FIFO             0xB0000u
#define TTWIND_ARC_MISC_CNTL            0x30100u
#define TTWIND_ARC_MISC_CNTL_IRQ0       (1u << 16)

/* ARC CSM SRAM; the queue and its control block must lie inside it. */
#define TTWIND_ARC_CSM_BASE             0x10000000u
#define TTWIND_ARC_CSM_SIZE             (1u << 19)

/* NOC window bases for the two NOC routes to the APB block. */
#define TTWIND_ARC_APB_NOC_LOW_BASE     0x80000000ull
#define TTWIND_ARC_APB_NOC_HIGH_BASE    0x880000000ull

/* Probe order: tt-kmd's route first, then the alternatives. */
static const UINT32 TtWindArcRouteOrder[] = {
    TTWIND_ARC_ROUTE_NOC_LOW,
    TTWIND_ARC_ROUTE_NOC_HIGH,
    TTWIND_ARC_ROUTE_AXI,
};
/* The ARC_STATUS report slots (low/high/axi) map to this order. */
C_ASSERT(ARRAYSIZE(TtWindArcRouteOrder) == 3);

/* Queue geometry (msgqueue.h). */
#define TTWIND_ARC_QUEUE_HEADER_SIZE    32u
#define TTWIND_ARC_REQ_WPTR(base)       ((base) + 0x00u)
#define TTWIND_ARC_RES_RPTR(base)       ((base) + 0x04u)
#define TTWIND_ARC_REQ_RPTR(base)       ((base) + 0x10u)
#define TTWIND_ARC_RES_WPTR(base)       ((base) + 0x14u)

/* Timeouts (ms), from tt-kmd. */
#define TTWIND_ARC_READY_TIMEOUT_MS     500u
#define TTWIND_ARC_MSG_TIMEOUT_MS       1000u

/*
 * POWER_SETTING may take longer: firmware 19.18 gives the GDDR chips 6 s to
 * wake up before it answers (tt-system-firmware,
 * TT_BH_ARC_MRISC_POWER_SETTING_TIMEOUT_MS). Healthy ones need a few ms.
 */
#define TTWIND_ARC_POWER_TIMEOUT_MS     7000u

/*
 * How long the start of the device itself waits for the firmware before
 * it leaves the rest of the waiting to a timer.
 */
#define TTWIND_ARC_START_WAIT_MS        500u
#define TTWIND_ARC_START_POLL_US        10000u

/* TtWindArcWait: this many short stalls, then real sleeps. */
#define TTWIND_ARC_SHORT_WAITS          100u
#define TTWIND_ARC_SHORT_WAIT_US        10u
#define TTWIND_ARC_LONG_WAIT_US         200u

/* Message types used by the driver itself (blackhole.c:70-74). */
#define TTWIND_ARC_MSG_ASIC_STATE0      0xA0u
#define TTWIND_ARC_MSG_ASIC_STATE3     0xA3u
#define TTWIND_ARC_MSG_POWER_SETTING    0x21u
#define TTWIND_ARC_MSG_AICLK_LONG_IDLE  0x54u
#define TTWIND_ARC_MSG_TEST             0x90u
#define TTWIND_ARC_MSG_TRIGGER_RESET    0x56u

/* TRIGGER_RESET argument: the chip and the board controller. */
#define TTWIND_ARC_RESET_ASIC_AND_DMC   3u

/*
 * POWER_SETTING header: type | validity << 8 | power_flags << 16
 * (blackhole_set_power_state, blackhole.c:924). Validity 0x0F = 15
 * valid flags, 0 valid settings; flags 0x7FFE = everything except
 * MAX_AI_CLK, which is what a legacy tt-kmd open contributes
 * (chardev.c:1075-1077 with the aggregation in chardev.c:626-681).
 */
#define TTWIND_ARC_POWER_VALIDITY       0x0Fu
#define TTWIND_ARC_POWER_FLAGS_UP       TTWIND_POWER_DEFAULT
#define TTWIND_ARC_POWER_FLAGS_DOWN     0x0000u

/* How long nobody needs the card before it is put to rest (tt-kmd's
 * idle_power_down_grace_ms). */
#define TTWIND_POWER_REST_AFTER_MS      5000u

/* Sleep for Microseconds at PASSIVE_LEVEL. */
static VOID
TtWindArcStall(
    _In_ ULONG Microseconds
    )
{
    LARGE_INTEGER interval;

    interval.QuadPart = -((LONGLONG)Microseconds * 10); /* 100 ns units */
    KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

/* Deadline helpers over the monotonic interrupt-time clock (100 ns). */
static UINT64
TtWindArcDeadline(
    _In_ ULONG Milliseconds
    )
{
    return KeQueryInterruptTime() + ((UINT64)Milliseconds * 10000ull);
}

static BOOLEAN
TtWindArcPastDeadline(
    _In_ UINT64 Deadline
    )
{
    return KeQueryInterruptTime() > Deadline;
}

/*
 * Wait a moment before looking again at something the firmware is about
 * to do. *Waits starts at 0 and counts the calls.
 *
 * However short a sleep is meant to be, Windows ends it at a clock tick,
 * which can be 15.6 ms away. So the first calls stall for a few
 * microseconds instead, 1 ms in all, and only after that does this give
 * the CPU away.
 */
static VOID
TtWindArcWait(
    _Inout_ ULONG *Waits
    )
{
    if (*Waits < TTWIND_ARC_SHORT_WAITS) {
        (*Waits)++;
        KeStallExecutionProcessor(TTWIND_ARC_SHORT_WAIT_US);
    } else {
        TtWindArcStall(TTWIND_ARC_LONG_WAIT_US);
    }
}

/*
 * Aim the kernel TLB window at the 2 MiB block of tile (X, Y) on NOC0
 * containing Addr and return a pointer to Addr
 * within the window. Caller holds ArcLock and has verified that
 * Ctx->KernelTlb and Ctx->TlbRegs are mapped. Mirrors tt-kmd's
 * bh_configure_kernel_tlb (strict ordering, unicast, NOC0).
 *
 * StaticVc must stay 0: this window carries reads and writes, and with
 * both on one static virtual channel the card can hang the PC (tt-umd).
 */
static volatile ULONG *
TtWindNocPtr(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_ UINT32 X,
    _In_ UINT32 Y,
    _In_ UINT64 Addr
    )
{
    TTWIND_NOC_TLB_CONFIG cfg;

    RtlZeroMemory(&cfg, sizeof(cfg));
    cfg.Addr = Addr & ~((UINT64)TTWIND_BH_TLB_2M_SIZE - 1);
    cfg.XEnd = (unsigned short)X;
    cfg.YEnd = (unsigned short)Y;
    cfg.Noc = 0;
    cfg.Ordering = TTWIND_NOC_ORDERING_STRICT;

    TtWindProgramTlb2M(Ctx, TTWIND_BH_KERNEL_TLB_INDEX, &cfg);

    return (volatile ULONG *)
        (Ctx->KernelTlb + (Addr & (TTWIND_BH_TLB_2M_SIZE - 1)));
}

/* 32-bit NOC read/write on the ARC tile. Caller holds ArcLock. */
static UINT32
TtWindArcNocRead32(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_ UINT64 Addr
    )
{
    return READ_REGISTER_ULONG(
        TtWindNocPtr(Ctx, TTWIND_ARC_X, TTWIND_ARC_Y, Addr));
}

static VOID
TtWindArcNocWrite32(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_ UINT64 Addr,
    _In_ UINT32 Value
    )
{
    WRITE_REGISTER_ULONG(
        TtWindNocPtr(Ctx, TTWIND_ARC_X, TTWIND_ARC_Y, Addr), Value);
}

/*
 * Bounds-checked accesses to the ARC CSM SRAM, mirroring tt-kmd's
 * csm_read32/csm_write32 (blackhole.c:328-344): every firmware-supplied
 * address (queue control block, queue base, ring pointers) is validated
 * against the CSM range before use so a corrupt pointer can never send
 * the kernel's NOC access somewhere unexpected.
 */
/*
 * APB accessors over an explicit route (probing) or the discovered one.
 * ApbOffset is an offset within the ARC APB block (< 1 MiB). The AXI
 * route requires the aperture mapping; callers pass ROUTE_AXI only
 * when Ctx->ArcApbAxi is non-NULL. Callers hold ArcLock.
 */
static UINT32
TtWindArcApbRead32Via(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_ UINT32 Route,
    _In_ UINT32 ApbOffset
    )
{
    NT_ASSERT(ApbOffset < TTWIND_BH_ARC_APB_BAR0_LEN);

    switch (Route) {
    case TTWIND_ARC_ROUTE_NOC_LOW:
        return TtWindArcNocRead32(Ctx,
                                  TTWIND_ARC_APB_NOC_LOW_BASE + ApbOffset);
    case TTWIND_ARC_ROUTE_NOC_HIGH:
        return TtWindArcNocRead32(Ctx,
                                  TTWIND_ARC_APB_NOC_HIGH_BASE + ApbOffset);
    case TTWIND_ARC_ROUTE_AXI:
        NT_ASSERT(Ctx->ArcApbAxi != NULL);
        return READ_REGISTER_ULONG(
            (volatile ULONG *)(Ctx->ArcApbAxi + ApbOffset));
    default:
        NT_ASSERT(FALSE);
        return 0xFFFFFFFFu;
    }
}

static VOID
TtWindArcApbWrite32Via(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_ UINT32 Route,
    _In_ UINT32 ApbOffset,
    _In_ UINT32 Value
    )
{
    NT_ASSERT(ApbOffset < TTWIND_BH_ARC_APB_BAR0_LEN);

    switch (Route) {
    case TTWIND_ARC_ROUTE_NOC_LOW:
        TtWindArcNocWrite32(Ctx, TTWIND_ARC_APB_NOC_LOW_BASE + ApbOffset,
                            Value);
        break;
    case TTWIND_ARC_ROUTE_NOC_HIGH:
        TtWindArcNocWrite32(Ctx, TTWIND_ARC_APB_NOC_HIGH_BASE + ApbOffset,
                            Value);
        break;
    case TTWIND_ARC_ROUTE_AXI:
        NT_ASSERT(Ctx->ArcApbAxi != NULL);
        WRITE_REGISTER_ULONG(
            (volatile ULONG *)(Ctx->ArcApbAxi + ApbOffset), Value);
        break;
    default:
        NT_ASSERT(FALSE);
        break;
    }
}

static UINT32
TtWindArcApbRead32(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_ UINT32 ApbOffset
    )
{
    return TtWindArcApbRead32Via(Ctx, Ctx->ArcRoute, ApbOffset);
}

static NTSTATUS
TtWindArcCsmRead32(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_ UINT32 Addr,
    _Out_ UINT32 *Value
    )
{
    *Value = 0;
    if (Addr < TTWIND_ARC_CSM_BASE ||
        Addr > TTWIND_ARC_CSM_BASE + TTWIND_ARC_CSM_SIZE - sizeof(UINT32) ||
        (Addr & 3) != 0) {
        return STATUS_INVALID_ADDRESS;
    }
    /* CSM is always NOC at its plain address; see the file header. */
    *Value = TtWindArcNocRead32(Ctx, Addr);
    return STATUS_SUCCESS;
}

static NTSTATUS
TtWindArcCsmWrite32(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_ UINT32 Addr,
    _In_ UINT32 Value
    )
{
    if (Addr < TTWIND_ARC_CSM_BASE ||
        Addr > TTWIND_ARC_CSM_BASE + TTWIND_ARC_CSM_SIZE - sizeof(UINT32) ||
        (Addr & 3) != 0) {
        return STATUS_INVALID_ADDRESS;
    }
    /* CSM is always NOC at its plain address; see the file header. */
    TtWindArcNocWrite32(Ctx, Addr, Value);
    return STATUS_SUCCESS;
}

/*
 * TtWindArcOnPcie1 - TRUE on boards that link the host to PCIe tile 1.
 *
 * Blackhole has two PCIe tiles, and only PCIe 1 connects directly to the
 * ARC tile. p100 boards link the host to PCIe 1. p150 boards link it to
 * PCIe 0, where BAR0 0x1FE00000..0x1FFFFFFF is reserved and must not be
 * accessed (tt-isa-documentation, BlackholeA0/PCIExpressTile/README.md).
 *
 * The tile's x-coordinate comes from its NOC_ID register and is kept in
 * Ctx->PcieTileX. Anything but PCIe 1, including an unmapped NOC_ID page
 * and an all-1s read, counts as FALSE. Caller holds ArcLock.
 */
static BOOLEAN
TtWindArcOnPcie1(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx
    )
{
    if (Ctx->PcieTileX == 0 && Ctx->NocIdRegs != NULL) {
        const UINT32 x = READ_REGISTER_ULONG((volatile ULONG *)
            (Ctx->NocIdRegs + (TTWIND_BH_NOC_ID_OFFSET & 0xFFFu))) & 0x3Fu;

        if (x == TTWIND_BH_PCIE0_X || x == TTWIND_BH_PCIE1_X) {
            Ctx->PcieTileX = x;
        }
    }

    return Ctx->PcieTileX == TTWIND_BH_PCIE1_X;
}

/*
 * TtWindArcLookAtBoot - look once at the firmware's boot status, over
 * every route this board has. Never waits.
 *
 *   STATUS_SUCCESS                the firmware takes messages, and
 *                                 Ctx->ArcRoute is the route that said so
 *   STATUS_DEVICE_NOT_READY       not yet
 *   STATUS_DEVICE_DOES_NOT_EXIST  the card is off the bus, or its NOC is
 *                                 hung: every route reads all-1s
 *
 * *BootStatus is the value that decided, on success. Report, when
 * non-NULL, receives the raw value of each route for the ARC_STATUS
 * ioctl; a route that was not tried reports all-1s.
 *
 * The route is a fixed property of the board, so with a fixed probe
 * order Ctx->ArcRoute never flip-flops. Caller holds ArcLock.
 */
static NTSTATUS
TtWindArcLookAtBoot(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _Out_ UINT32 *BootStatus,
    _Inout_opt_ TTWIND_ARC_STATUS_OUT *Report
    )
{
    UINT32 seen[ARRAYSIZE(TtWindArcRouteOrder)];
    NTSTATUS status = STATUS_DEVICE_DOES_NOT_EXIST;
    ULONG routes;
    ULONG i;

    *BootStatus = 0xFFFFFFFFu;

    /*
     * Ask config space first: a card that has fallen off the bus must
     * not see a BAR access (reset.c, incident 2026-08-30).
     */
    if (!TtWindDevicePresent(Ctx)) {
        return STATUS_DEVICE_DOES_NOT_EXIST;
    }

    for (i = 0; i < ARRAYSIZE(TtWindArcRouteOrder); i++) {
        seen[i] = 0xFFFFFFFFu;
    }

    routes = TtWindArcOnPcie1(Ctx) ? ARRAYSIZE(TtWindArcRouteOrder) : 1;
    for (i = 0; i < routes; i++) {
        const UINT32 route = TtWindArcRouteOrder[i];

        if (route == TTWIND_ARC_ROUTE_AXI && Ctx->ArcApbAxi == NULL) {
            continue;
        }

        seen[i] = TtWindArcApbRead32Via(Ctx, route, TTWIND_ARC_BOOT_STATUS);
        if (seen[i] == 0xFFFFFFFFu) {
            continue;
        }
        if (seen[i] & TTWIND_ARC_BOOT_STATUS_READY) {
            Ctx->ArcRoute = route;
            *BootStatus = seen[i];
            status = STATUS_SUCCESS;
            break;
        }
        status = STATUS_DEVICE_NOT_READY;
    }

    if (Report != NULL) {
        Report->BootStatusLow = seen[0];
        Report->BootStatusHigh = seen[1];
        Report->BootStatusAxi = seen[2];
        if (NT_SUCCESS(status)) {
            Report->Route = Ctx->ArcRoute;
        }
    }

    return status;
}

/*
 * TtWindCardFailed - the card has stopped answering while it was in use:
 * keep everybody away from it, without another access.
 *
 * On a PC like the one of the incident 2026-08-30 (reset.c) reads of such
 * a card take 200 ms each, and one of them can stop the PC for good. So
 * the programs lose their views of the card, as they do when the PC goes
 * to sleep, and from now on the dispatcher refuses what needs the card
 * (Ctx->CardFailed). What is left is to look at what the driver knows, and
 * RESET_DEVICE. Caller holds ArcLock, and not StateLock.
 */
VOID
TtWindCardFailed(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx
    )
{
    if (Ctx->NeedsHwInit || Ctx->CardFailed) {
        return;
    }
    KdPrint(("ttwind: the card has stopped answering; only identification "
             "and reset are available\n"));
    Ctx->CardFailed = TRUE;
    Ctx->SysmemVerified = FALSE;
    TtWindUpdateTlbGate(Ctx);
    TtWindRevokeCard(Ctx);
}

/*
 * TtWindCheckCard - see whether the card still answers. It counts as failed
 * if the boot status reads as all-1s Looks times in a row; the first look
 * that finds anything else ends this. Does nothing while the card starts,
 * stops, resets or has failed already. Caller holds ArcLock.
 */
VOID
TtWindCheckCard(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_ ULONG Looks
    )
{
    UINT32 bootStatus;

    if (Ctx->NeedsHwInit || Ctx->CardFailed || Ctx->FirmwarePending ||
        Ctx->Stopping || Ctx->KernelTlb == NULL || Ctx->TlbRegs == NULL) {
        return;
    }
    while (Looks-- != 0) {
        if (TtWindArcLookAtBoot(Ctx, &bootStatus, NULL) !=
            STATUS_DEVICE_DOES_NOT_EXIST) {
            return;
        }
    }
    TtWindCardFailed(Ctx);
}

/*
 * Discover the firmware message queue. Mirrors
 * blackhole_arc_msg_locate_queue (blackhole.c:566-597), with the route
 * to the APB block found by TtWindArcLookAtBoot.
 *
 * Report, when non-NULL, receives the raw observations for the
 * ARC_STATUS diagnostic ioctl (boot status per route, QCB pointer,
 * decoded queue); its Stage/LastStatus are filled by the caller.
 *
 * Waits are bounded (500 ms, tt-kmd's ARC_MSG_READY_MS). Caller holds
 * ArcLock.
 */
static NTSTATUS
TtWindArcLocateQueue(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _Out_ UINT32 *QueueBase,
    _Out_ UINT32 *NumEntries,
    _Inout_opt_ TTWIND_ARC_STATUS_OUT *Report
    )
{
    const UINT64 deadline = TtWindArcDeadline(TTWIND_ARC_READY_TIMEOUT_MS);
    UINT32 bootStatus;
    UINT32 qcbAddr;
    UINT32 base;
    UINT32 queueInfo;
    ULONG waits = 0;
    NTSTATUS status;

    *QueueBase = 0;
    *NumEntries = 0;

    for (;;) {
        status = TtWindArcLookAtBoot(Ctx, &bootStatus, Report);
        if (status != STATUS_DEVICE_NOT_READY ||
            TtWindArcPastDeadline(deadline)) {
            break;
        }
        TtWindArcWait(&waits);
    }
    if (!NT_SUCCESS(status)) {
        KdPrint(("ttwind: ARC does not take messages: 0x%08X\n", status));
        return status;
    }

    qcbAddr = TtWindArcApbRead32(Ctx, TTWIND_ARC_MSG_QCB_PTR);
    if (Report != NULL) {
        Report->QcbPtr = qcbAddr;
    }

    status = TtWindArcCsmRead32(Ctx, qcbAddr + 0, &base);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = TtWindArcCsmRead32(Ctx, qcbAddr + 4, &queueInfo);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    *QueueBase = base;
    *NumEntries = queueInfo & 0xFFu;

    if (Report != NULL) {
        Report->QueueBase = base;
        Report->NumEntries = *NumEntries;
    }

    /* A zero-length queue would divide by zero in the ring math. */
    if (*NumEntries == 0) {
        return STATUS_NOT_SUPPORTED;
    }

    /*
     * The whole ring (header + requests + responses) must fit in CSM;
     * checking here makes the per-word accesses below unfailable in
     * the bounds sense.
     */
    if (base < TTWIND_ARC_CSM_BASE ||
        (UINT64)base + TTWIND_ARC_QUEUE_HEADER_SIZE +
            (2ull * *NumEntries * sizeof(TTWIND_ARC_MSG)) >
            (UINT64)TTWIND_ARC_CSM_BASE + TTWIND_ARC_CSM_SIZE) {
        return STATUS_INVALID_ADDRESS;
    }

    return STATUS_SUCCESS;
}

/* Read one pointer of the message rings, which run from 0 to 2n - 1. */
static NTSTATUS
TtWindArcReadPointer(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_ UINT32 Addr,
    _In_ UINT32 NumEntries,
    _Out_ UINT32 *Pointer
    )
{
    NTSTATUS status = TtWindArcCsmRead32(Ctx, Addr, Pointer);

    if (!NT_SUCCESS(status)) {
        return status;
    }
    if (*Pointer == 0xFFFFFFFFu) {
        return STATUS_DEVICE_DOES_NOT_EXIST;
    }
    if (*Pointer >= 2 * NumEntries) {
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }
    return STATUS_SUCCESS;
}

/*
 * How far To is ahead of From on a ring. Adding 2n first keeps the
 * difference from going below zero; (To - From) % 2n by itself is only
 * right when 2n is a power of two.
 */
static UINT32
TtWindArcRingDistance(
    _In_ UINT32 From,
    _In_ UINT32 To,
    _In_ UINT32 NumEntries
    )
{
    return (To + 2 * NumEntries - From) % (2 * NumEntries);
}

/*
 * Try to put a request into the ring. STATUS_SUCCESS, STATUS_DEVICE_BUSY
 * when the ring is full, or an error. *Position is where it went, which
 * is also where its reply will be. Caller holds ArcLock.
 */
static NTSTATUS
TtWindArcTryPush(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_ const TTWIND_ARC_MSG *Msg,
    _In_ UINT32 QueueBase,
    _In_ UINT32 NumEntries,
    _Out_ UINT32 *Position
    )
{
    UINT32 wptr, rptr, replyWptr;
    UINT32 slotAddr;
    UINT32 i;
    NTSTATUS status;

    *Position = 0;

    status = TtWindArcReadPointer(Ctx, TTWIND_ARC_REQ_WPTR(QueueBase),
                                  NumEntries, &wptr);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = TtWindArcReadPointer(Ctx, TTWIND_ARC_REQ_RPTR(QueueBase),
                                  NumEntries, &rptr);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = TtWindArcReadPointer(Ctx, TTWIND_ARC_RES_WPTR(QueueBase),
                                  NumEntries, &replyWptr);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    if (TtWindArcRingDistance(rptr, wptr, NumEntries) >= NumEntries) {
        return STATUS_DEVICE_BUSY; /* ring full */
    }

    /*
     * Waiting for a reply are at most the requests still in the ring and
     * the one the firmware is working on. A larger distance means there
     * were more replies than requests, and positions prove nothing.
     */
    if (TtWindArcRingDistance(replyWptr, wptr, NumEntries) > NumEntries) {
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    slotAddr = QueueBase + TTWIND_ARC_QUEUE_HEADER_SIZE +
               ((wptr % NumEntries) * sizeof(TTWIND_ARC_MSG));
    for (i = 0; i < 8; i++) {
        UINT32 value = (i == 0) ? Msg->Header : Msg->Payload[i - 1];

        status = TtWindArcCsmWrite32(Ctx, slotAddr + (i * sizeof(UINT32)),
                                     value);
        if (!NT_SUCCESS(status)) {
            return status;
        }
    }

    *Position = wptr;
    return TtWindArcCsmWrite32(Ctx, TTWIND_ARC_REQ_WPTR(QueueBase),
                               (wptr + 1) % (2 * NumEntries));
}

/*
 * Try to take a reply out of the ring. STATUS_SUCCESS, STATUS_DEVICE_BUSY
 * when there is none, or an error. *Position is where it was: the
 * position of the request it answers. Caller holds ArcLock.
 */
static NTSTATUS
TtWindArcTryPop(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _Out_ PTTWIND_ARC_MSG Msg,
    _In_ UINT32 QueueBase,
    _In_ UINT32 NumEntries,
    _Out_ UINT32 *Position
    )
{
    UINT32 wptr, rptr;
    UINT32 slotAddr;
    UINT32 i;
    NTSTATUS status;

    RtlZeroMemory(Msg, sizeof(*Msg));
    *Position = 0;

    status = TtWindArcReadPointer(Ctx, TTWIND_ARC_RES_RPTR(QueueBase),
                                  NumEntries, &rptr);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = TtWindArcReadPointer(Ctx, TTWIND_ARC_RES_WPTR(QueueBase),
                                  NumEntries, &wptr);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    if (wptr == rptr) {
        return STATUS_DEVICE_BUSY; /* nothing ready */
    }

    slotAddr = QueueBase + TTWIND_ARC_QUEUE_HEADER_SIZE +
               ((NumEntries + (rptr % NumEntries)) * sizeof(TTWIND_ARC_MSG));
    for (i = 0; i < 8; i++) {
        status = TtWindArcCsmRead32(Ctx, slotAddr + (i * sizeof(UINT32)),
                                    (i == 0) ? &Msg->Header
                                             : &Msg->Payload[i - 1]);
        if (!NT_SUCCESS(status)) {
            return status;
        }
    }

    *Position = rptr;
    return TtWindArcCsmWrite32(Ctx, TTWIND_ARC_RES_RPTR(QueueBase),
                               (rptr + 1) % (2 * NumEntries));
}

/*
 * Ring the doorbell: the firmware's queue processor runs on this.
 * Mechanism per route - see the doorbell comment at the top.
 */
static VOID
TtWindArcRingDoorbell(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx
    )
{
    if (Ctx->ArcRoute == TTWIND_ARC_ROUTE_AXI) {
        TtWindArcApbWrite32Via(Ctx, Ctx->ArcRoute, TTWIND_ARC_MISC_CNTL,
                               TTWIND_ARC_MISC_CNTL_IRQ0);
    } else {
        TtWindArcApbWrite32Via(Ctx, Ctx->ArcRoute, TTWIND_ARC_MSI_FIFO, 0);
    }
}

/*
 * TtWindArcSend - put one message into the firmware's queue and ring the
 * doorbell. Nothing touches the card after the doorbell, so this can
 * also send the message that resets it.
 *
 * On failure the message is not in the queue. Caller holds ArcLock and
 * has made sure that the card may be touched.
 */
static NTSTATUS
TtWindArcSend(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_ const TTWIND_ARC_MSG *Msg,
    _Out_ UINT32 *QueueBase,
    _Out_ UINT32 *NumEntries,
    _Out_ UINT32 *Position
    )
{
    TTWIND_ARC_MSG stale;
    UINT32 i;
    NTSTATUS status;

    *Position = 0;

    status = TtWindArcLocateQueue(Ctx, QueueBase, NumEntries, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /*
     * Throw away replies that nobody waits for any more. The ring can be
     * full of them, and while it is being emptied the firmware can add
     * one for every request it still has.
     */
    status = STATUS_SUCCESS;
    for (i = 0; i < 2 * *NumEntries + 2 && NT_SUCCESS(status); i++) {
        status = TtWindArcTryPop(Ctx, &stale, *QueueBase, *NumEntries,
                                 Position);
    }
    if (status != STATUS_DEVICE_BUSY) {
        /* A real error, or a ring that never runs empty. */
        return NT_SUCCESS(status) ? STATUS_DEVICE_PROTOCOL_ERROR : status;
    }

    status = TtWindArcTryPush(Ctx, Msg, *QueueBase, *NumEntries, Position);
    if (NT_SUCCESS(status)) {
        TtWindArcRingDoorbell(Ctx);
    }
    return status;
}

/*
 * TtWindArcExchange - send one message and wait for its own reply, at most
 * 1000 ms, or 7000 ms for POWER_SETTING.
 *
 * "Its own" matters after a timeout. The firmware may still answer the
 * old message later, and that must not be taken for the answer to the
 * next one, or every exchange from then on would be off by one. The
 * position in the ring tells them apart (see the file header).
 *
 * On success *Msg holds the raw reply; the firmware status in
 * Msg->Header is NOT interpreted here. Caller holds ArcLock and has made
 * sure that the card may be touched.
 */
static NTSTATUS
TtWindArcExchange(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _Inout_ PTTWIND_ARC_MSG Msg
    )
{
    TTWIND_ARC_MSG reply;
    UINT32 queueBase;
    UINT32 numEntries;
    UINT32 position;
    UINT32 replyPosition;
    UINT32 late = 0;
    const UINT32 type = Msg->Header & 0xFFu;
    ULONG waits = 0;
    UINT64 deadline;
    NTSTATUS status;

    status = TtWindArcSend(Ctx, Msg, &queueBase, &numEntries, &position);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    deadline = TtWindArcDeadline(type == TTWIND_ARC_MSG_POWER_SETTING
                                     ? TTWIND_ARC_POWER_TIMEOUT_MS
                                     : TTWIND_ARC_MSG_TIMEOUT_MS);
    for (;;) {
        status = TtWindArcTryPop(Ctx, &reply, queueBase, numEntries,
                                 &replyPosition);
        if (status == STATUS_DEVICE_BUSY) {
            if (TtWindArcPastDeadline(deadline)) {
                KdPrint(("ttwind: no answer to ARC message 0x%08X\n",
                         Msg->Header));
                return STATUS_IO_TIMEOUT;
            }
            TtWindArcWait(&waits);
            continue;
        }
        if (!NT_SUCCESS(status)) {
            return status;
        }
        if (replyPosition == position) {
            *Msg = reply;
            return STATUS_SUCCESS;
        }

        /*
         * The late answer to an earlier message. The firmware takes no
         * request while the reply ring is full and only looks again when
         * the doorbell rings; there is room now, so ring.
         */
        if (++late > numEntries) {
            return STATUS_DEVICE_PROTOCOL_ERROR;
        }
        TtWindArcRingDoorbell(Ctx);
    }
}

/*
 * TtWindArcMsgSendSync - one synchronous request/response exchange.
 *
 * The firmware status in Msg->Header is passed through: kernel callers
 * that require success check it themselves, and the SMC_MSG ioctl hands
 * it to userspace (matching tt-kmd's SMC_MSG POLL semantics, ioctl.h).
 *
 * Runs at PASSIVE_LEVEL. ArcLock serializes the mailbox; the caller holds
 * it (TtWindArcMsgSendSync takes it).
 */
static NTSTATUS
TtWindArcMsgSendLocked(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _Inout_ PTTWIND_ARC_MSG Msg
    )
{
    NTSTATUS status;

    /*
     * Restricted state (armed reset not yet recovered, see reset.c):
     * every access in an exchange is MMIO through BAR0 (kernel TLB
     * window / TLB registers / APB aperture), and while the reset is in
     * flight the device may be off the bus - on this platform such a
     * read stalls the CPU uninterruptibly (incident 2026-08-30). Fail
     * cleanly without touching the BARs. The ioctl dispatcher already
     * blocks SMC_MSG etc.; this check is the guard for the paths that do
     * NOT go through dispatch - power-up and power-down.
     */
    if (Ctx->NeedsHwInit || Ctx->CardFailed) {
        return STATUS_REINITIALIZATION_NEEDED;
    }
    if (Ctx->KernelTlb == NULL || Ctx->TlbRegs == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }
    status = TtWindArcExchange(Ctx, Msg);
    if (status == STATUS_DEVICE_DOES_NOT_EXIST) {
        TtWindCheckCard(Ctx, 1); /* all-1s once already */
    }
    return status;
}

NTSTATUS
TtWindArcMsgSendSync(
    _In_ WDFDEVICE Device,
    _Inout_ PTTWIND_ARC_MSG Msg
    )
{
    PTTWIND_DEVICE_CONTEXT ctx = TtWindGetDeviceContext(Device);
    const UINT32 type = Msg->Header & 0xFFu; /* the reply overwrites it */
    NTSTATUS status;

    WdfWaitLockAcquire(ctx->ArcLock, NULL);
    status = TtWindArcMsgSendLocked(ctx, Msg);
    if (type == TTWIND_ARC_MSG_POWER_SETTING) {
        ctx->PowerFlags = TTWIND_POWER_UNKNOWN;
    }
    WdfWaitLockRelease(ctx->ArcLock);
    return status;
}

/*
 * TtWindArcFirmwareAnswers - STATUS_SUCCESS if the firmware answers its
 * TEST message. tt-kmd asks the same before it lets the firmware reset
 * the card. Caller holds ArcLock and has checked NeedsHwInit.
 */
NTSTATUS
TtWindArcFirmwareAnswers(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx
    )
{
    TTWIND_ARC_MSG msg;
    NTSTATUS status;

    RtlZeroMemory(&msg, sizeof(msg));
    msg.Header = TTWIND_ARC_MSG_TEST;

    status = TtWindArcExchange(Ctx, &msg);
    if (NT_SUCCESS(status) && msg.Header != 0) {
        status = STATUS_DEVICE_PROTOCOL_ERROR;
    }
    if (status == STATUS_DEVICE_DOES_NOT_EXIST) {
        TtWindCheckCard(Ctx, 1);
    }
    return status;
}

/*
 * TtWindArcTriggerReset - tell the firmware to reset the chip and the
 * board controller, and do not wait for an answer: after the doorbell
 * the card can leave the bus at any moment, so nothing may touch it.
 * On failure no reset is coming. Caller holds ArcLock.
 */
NTSTATUS
TtWindArcTriggerReset(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx
    )
{
    TTWIND_ARC_MSG msg;
    UINT32 queueBase;
    UINT32 numEntries;
    UINT32 position;

    RtlZeroMemory(&msg, sizeof(msg));
    msg.Header = TTWIND_ARC_MSG_TRIGGER_RESET;
    msg.Payload[0] = TTWIND_ARC_RESET_ASIC_AND_DMC;

    return TtWindArcSend(Ctx, &msg, &queueBase, &numEntries, &position);
}

/*
 * Send one kernel-internal message. A firmware that answers but refuses it
 * is only logged: firmware before 18.12 does not know POWER_SETTING. It
 * leaves everything on then, and nothing depends on the message.
 */
static NTSTATUS
TtWindArcSendLogged(
    _In_ WDFDEVICE Device,
    _In_ UINT32 Header,
    _In_ const char *What
    )
{
    TTWIND_ARC_MSG msg;
    NTSTATUS status;

    /* What feeds KdPrint only, which compiles out in free builds. */
    UNREFERENCED_PARAMETER(What);

    RtlZeroMemory(&msg, sizeof(msg));
    msg.Header = Header;

    status = TtWindArcMsgSendSync(Device, &msg);
    if (!NT_SUCCESS(status)) {
        KdPrint(("ttwind: ARC message %s (0x%08X) failed 0x%08X\n",
                 What, Header, status));
        return status;
    }
    if (msg.Header != 0) {
        KdPrint(("ttwind: ARC message %s (0x%08X): firmware status "
                 "0x%08X\n", What, Header, msg.Header));
    }
    return STATUS_SUCCESS;
}

/*
 * Find the firmware's telemetry table. It is a version, a count, then one
 * word for each value: its tag, and where it is (tt-kmd,
 * blackhole_populate_telemetry_cache). FALSE when there is none that this
 * driver knows. Caller holds ArcLock.
 */
static BOOLEAN
TtWindTelemetryTable(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _Out_ UINT32 *Tags,
    _Out_ UINT32 *Data,
    _Out_ UINT32 *Count
    )
{
    UINT32 version;

    *Data = 0;
    *Count = 0;
    *Tags = TtWindArcApbRead32(Ctx, TTWIND_ARC_TELEMETRY_TAGS);
    if (*Tags == 0xFFFFFFFFu) {
        TtWindCheckCard(Ctx, 1);
        return FALSE;
    }
    *Data = TtWindArcApbRead32(Ctx, TTWIND_ARC_TELEMETRY_DATA);

    return NT_SUCCESS(TtWindArcCsmRead32(Ctx, *Tags, &version)) &&
           ((version >> 16) & 0xFF) <= 1 &&
           NT_SUCCESS(TtWindArcCsmRead32(Ctx, *Tags + 4, Count)) &&
           *Count <= TTWIND_TELEMETRY_MAX_ENTRIES;
}

/* The programs that have the card open, each once. Caller holds ArcLock. */
VOID
TtWindListProcesses(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _Inout_ TTWIND_TELEMETRY_OUT *Out
    )
{
    PLIST_ENTRY link;
    UINT32 i;

    for (link = Ctx->OpenHandles.Flink; link != &Ctx->OpenHandles;
         link = link->Flink) {
        const TTWIND_FILE_CONTEXT *file =
            CONTAINING_RECORD(link, TTWIND_FILE_CONTEXT, OpenEntry);

        for (i = 0; i < Out->ProcessCount; i++) {
            if (Out->ProcessIds[i] == file->ProcessId) {
                break;
            }
        }
        if (i == Out->ProcessCount && i < TTWIND_TELEMETRY_PROCESSES) {
            Out->ProcessIds[Out->ProcessCount++] = file->ProcessId;
        }
    }
}

/*
 * Handler for IOCTL_TTWIND_TELEMETRY. Reads only, and only the memory of
 * the ARC processor, which has power and its clock while the card is at
 * rest too.
 */
NTSTATUS
TtWindIoctlTelemetry(
    _In_ WDFDEVICE Device,
    _In_ WDFREQUEST Request,
    _Out_ size_t *BytesWritten
    )
{
    PTTWIND_DEVICE_CONTEXT ctx = TtWindGetDeviceContext(Device);
    TTWIND_TELEMETRY_OUT *out;
    UINT32 tags, data, count, entry, tag, i;
    NTSTATUS status;

    *BytesWritten = 0;

    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                            (PVOID *)&out, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    RtlZeroMemory(out, sizeof(*out));

    WdfWaitLockAcquire(ctx->ArcLock, NULL);

    if (ctx->NeedsHwInit || ctx->CardFailed || ctx->FirmwarePending ||
        ctx->Stopping ||
        ctx->KernelTlb == NULL || ctx->TlbRegs == NULL ||
        ctx->ArcRoute == TTWIND_ARC_ROUTE_NONE ||
        !TtWindTelemetryTable(ctx, &tags, &data, &count)) {
        WdfWaitLockRelease(ctx->ArcLock);
        return STATUS_DEVICE_NOT_READY;
    }

    for (i = 0; i < count && NT_SUCCESS(status); i++) {
        status = TtWindArcCsmRead32(ctx, tags + 8 + i * 4, &entry);
        if (NT_SUCCESS(status) && entry == 0xFFFFFFFFu) {
            TtWindCheckCard(ctx, 1);
            status = ctx->CardFailed ? STATUS_REINITIALIZATION_NEEDED : status;
        }
        tag = entry & 0xFFFF;
        if (NT_SUCCESS(status) && tag < TTWIND_TELEMETRY_TAGS) {
            status = TtWindArcCsmRead32(ctx, data + (entry >> 16) * 4,
                                        &out->Values[tag]);
            out->Valid |= 1ull << tag;
        }
    }

    if (ctx->PowerManaged && ctx->PowerFlags == 0) {
        out->Flags |= TTWIND_TELEMETRY_AT_REST;
    }

    TtWindListProcesses(ctx, out);
    WdfWaitLockRelease(ctx->ArcLock);

    if (NT_SUCCESS(status)) {
        *BytesWritten = sizeof(*out);
    }
    return status;
}

/*
 * Handler for IOCTL_TTWIND_TELEMETRY_LIST. Touches the same as
 * IOCTL_TTWIND_TELEMETRY.
 */
NTSTATUS
TtWindIoctlTelemetryList(
    _In_ WDFDEVICE Device,
    _In_ WDFREQUEST Request,
    _Out_ size_t *BytesWritten
    )
{
    PTTWIND_DEVICE_CONTEXT ctx = TtWindGetDeviceContext(Device);
    TTWIND_TELEMETRY_LIST_OUT *out;
    UINT32 tags, data, count, entry, i;
    NTSTATUS status;

    *BytesWritten = 0;

    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                            (PVOID *)&out, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    RtlZeroMemory(out, sizeof(*out));

    WdfWaitLockAcquire(ctx->ArcLock, NULL);

    if (ctx->NeedsHwInit || ctx->CardFailed || ctx->FirmwarePending ||
        ctx->Stopping ||
        ctx->KernelTlb == NULL || ctx->TlbRegs == NULL ||
        ctx->ArcRoute == TTWIND_ARC_ROUTE_NONE ||
        !TtWindTelemetryTable(ctx, &tags, &data, &count)) {
        WdfWaitLockRelease(ctx->ArcLock);
        return STATUS_DEVICE_NOT_READY;
    }

    for (i = 0; i < count && NT_SUCCESS(status); i++) {
        status = TtWindArcCsmRead32(ctx, tags + 8 + i * 4, &entry);
        if (NT_SUCCESS(status) && entry == 0xFFFFFFFFu) {
            TtWindCheckCard(ctx, 1);
            status = ctx->CardFailed ? STATUS_REINITIALIZATION_NEEDED : status;
        }
        if (NT_SUCCESS(status) && (entry & 0xFFFF) != 0 &&
            out->Count < TTWIND_TELEMETRY_LIST_MAX) {
            out->Entries[out->Count].Tag = entry & 0xFFFF;
            status = TtWindArcCsmRead32(ctx, data + (entry >> 16) * 4,
                                        &out->Entries[out->Count].Value);
            out->Count++;
        }
    }
    if (ctx->PowerManaged && ctx->PowerFlags == 0) {
        out->Flags |= TTWIND_TELEMETRY_AT_REST;
    }

    WdfWaitLockRelease(ctx->ArcLock);

    if (NT_SUCCESS(status)) {
        *BytesWritten = sizeof(*out);
    }
    return status;
}

/* What a counter has counted since it was last read. */
static UINT32
TtWindCountedSince(
    _Inout_ UINT32 *Last,
    _In_ UINT32 Now
    )
{
    UINT32 since = Now - *Last;

    *Last = Now;
    return since;
}

/*
 * Handler for IOCTL_TTWIND_TRAFFIC. Only reads, and only registers of the
 * network's interfaces, which run whenever the card does.
 *
 * The PCIe tile, which the PC reaches without a trip over the NOC, asks
 * (MST) on behalf of the PC and answers (SLV) the rest of the card. What a
 * program reads is counted in answers instead of words: the counter of the
 * words, number 3, must not be read (NoC/Counters.md), and the PC never
 * reads more than one word at once through a window.
 *
 * A GDDR tile mixes up the answers when it is asked for two of its
 * registers at the same time (NoC/MemoryMap.md, BH-50). This asks for one
 * after the other; nothing else in the driver asks for them at all.
 */
NTSTATUS
TtWindIoctlTraffic(
    _In_ WDFDEVICE Device,
    _In_ WDFREQUEST Request,
    _Out_ size_t *BytesWritten
    )
{
    static const UCHAR link[] = {
        8,   /* to the card: MST_NONPOSTED_WR_DATA_WORD_SENT */
        9,   /*              MST_POSTED_WR_DATA_WORD_SENT    */
        51,  /*              SLV_RD_DATA_WORD_SENT           */
        2,   /* from it:     MST_RD_RESP_RECEIVED            */
        56,  /*              SLV_NONPOSTED_WR_DATA_WORD_RECEIVED */
        57,  /*              SLV_POSTED_WR_DATA_WORD_RECEIVED    */
    };
    static const UCHAR memory[] = { 51, 56, 57 }; /* as above */
    PTTWIND_DEVICE_CONTEXT ctx = TtWindGetDeviceContext(Device);
    TTWIND_TRAFFIC_OUT *out;
    volatile ULONG *regs;
    UINT64 now, limit;
    UINT32 since, noc, tile, i;
    BOOLEAN fresh;
    NTSTATUS status;

    C_ASSERT(sizeof(link) == ARRAYSIZE(ctx->LinkCounters[0]));
    C_ASSERT(sizeof(memory) == ARRAYSIZE(ctx->MemoryCounters[0][0]));
    *BytesWritten = 0;

    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                            (PVOID *)&out, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WdfWaitLockAcquire(ctx->ArcLock, NULL);

    if (ctx->NeedsHwInit || ctx->CardFailed || ctx->FirmwarePending ||
        ctx->Stopping ||
        ctx->KernelTlb == NULL || ctx->TlbRegs == NULL ||
        ctx->NocIdRegs == NULL || ctx->Niu1Regs == NULL ||
        ctx->ArcRoute == TTWIND_ARC_ROUTE_NONE) {
        WdfWaitLockRelease(ctx->ArcLock);
        return STATUS_DEVICE_NOT_READY;
    }

    now = KeQueryInterruptTime();
    limit = TTWIND_TRAFFIC_FRESH_MS * 10000ull;

    fresh = ctx->LinkCounted != 0 && now - ctx->LinkCounted < limit;
    for (noc = 0; noc < 2; noc++) {
        regs = (volatile ULONG *)((noc == 0 ? ctx->NocIdRegs : ctx->Niu1Regs) +
                                  TTWIND_BH_NIU_COUNTERS);
        for (i = 0; i < sizeof(link); i++) {
            since = TtWindCountedSince(&ctx->LinkCounters[noc][i],
                                       READ_REGISTER_ULONG(regs + link[i]));
            if (fresh && i < 3) {
                ctx->Traffic.WordsToCard += since;
            } else if (fresh) {
                ctx->Traffic.WordsFromCard += since;
            }
        }
    }
    ctx->LinkCounted = now;

    /* What follows reads 144 registers across the NOC. */
    TtWindCheckCard(ctx, 2);
    if (ctx->CardFailed) {
        WdfWaitLockRelease(ctx->ArcLock);
        return STATUS_REINITIALIZATION_NEEDED;
    }

    if (!ctx->PowerManaged || ctx->PowerFlags != 0) {
        fresh = ctx->MemoryCounted != 0 && now - ctx->MemoryCounted < limit;
        for (tile = 0; tile < TTWIND_BH_GDDR_TILES; tile++) {
            for (noc = 0; noc < 2; noc++) {
                regs = TtWindNocPtr(ctx, tile < 12 ? 0 : 9, tile % 12,
                                    TTWIND_BH_GDDR_NIU + noc * 0x10000 +
                                        TTWIND_BH_NIU_COUNTERS);
                for (i = 0; i < sizeof(memory); i++) {
                    since = TtWindCountedSince(
                        &ctx->MemoryCounters[tile][noc][i],
                        READ_REGISTER_ULONG(regs + memory[i]));
                    if (fresh && i == 0) {
                        ctx->Traffic.WordsFromMemory += since;
                    } else if (fresh) {
                        ctx->Traffic.WordsToMemory += since;
                    }
                }
            }
        }
        ctx->MemoryCounted = now;
    }

    *out = ctx->Traffic;
    WdfWaitLockRelease(ctx->ArcLock);
    *BytesWritten = sizeof(*out);
    return STATUS_SUCCESS;
}

/*
 * One value of the firmware's telemetry; 0 when it does not say. Caller
 * holds ArcLock.
 */
static UINT32
TtWindTelemetryValue(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_ UINT32 Tag
    )
{
    UINT32 tags, data, count, entry, value, i;

    if (!TtWindTelemetryTable(Ctx, &tags, &data, &count)) {
        return 0;
    }
    for (i = 0; i < count; i++) {
        if (!NT_SUCCESS(TtWindArcCsmRead32(Ctx, tags + 8 + i * 4, &entry)) ||
            entry == 0xFFFFFFFFu) {
            return 0;
        }
        if ((entry & 0xFFFF) == Tag) {
            return NT_SUCCESS(TtWindArcCsmRead32(
                       Ctx, data + (entry >> 16) * 4, &value)) ? value : 0;
        }
    }
    return 0;
}

/*
 * How many columns of compute cores work, from the firmware's telemetry;
 * 0 when it does not say. Caller holds ArcLock.
 */
static UINT32
TtWindCoreColumns(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx
    )
{
    UINT32 mask = TtWindTelemetryValue(Ctx, TTWIND_TELEMETRY_TENSIX_COLUMNS);
    UINT32 columns;

    if ((mask >> TTWIND_TENSIX_COLUMNS) != 0) {
        return 0;
    }
    for (columns = 0; mask != 0; mask &= mask - 1) {
        columns++;
    }
    return columns;
}

/*
 * After the message for a rest: does this firmware leave the compute cores
 * to the driver? One that does not say its version counts as new, so the
 * driver keeps its hands off cores that may have no clock any more.
 */
static BOOLEAN
TtWindFirmwareLeavesCores(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_ UINT32 Answer
    )
{
    UINT32 version;

    if ((Answer & 0xFF) == TTWIND_ARC_ANSWER_UNKNOWN) {
        return TRUE;
    }
    version = TtWindTelemetryValue(Ctx, TTWIND_TELEMETRY_BUNDLE_VERSION);
    return version != 0 && version < TTWIND_ARC_BUNDLE_19_0;
}

/*
 * A register of compute core Index, counted along the working columns. The
 * NOC translates coordinates so that broken columns come last, whichever
 * they are (tt-umd, blackhole_coordinate_manager.cpp). Caller holds ArcLock.
 */
static volatile ULONG *
TtWindCoreRegister(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_ UINT32 Columns,
    _In_ UINT32 Index,
    _In_ UINT32 Addr
    )
{
    UINT32 column = Index % Columns;

    /* x = 1..7 and 10..16: columns 0, 8 and 9 hold other tiles. */
    return TtWindNocPtr(Ctx, column + (column < 7 ? 1u : 3u),
                        TTWIND_TENSIX_FIRST_Y + Index / Columns, Addr);
}

#define TTWIND_CORE_COUNT(Columns) \
    ((Columns) * (TTWIND_TENSIX_LAST_Y - TTWIND_TENSIX_FIRST_Y + 1))

/*
 * TtWindCoresOff - stop the clock of the compute cores (TILE_CLK_OFF), as
 * firmware from 19.0 on does for POWER_SETTING. For a card at rest with
 * older firmware; on a p150a with 18.10 it saves 29 W. The cores keep all
 * their state (tt-isa-documentation, BlackholeA0/NoC/MemoryMap.md, "Tile
 * clock disable").
 *
 * Changes nothing unless every core answers, is in the expected state and
 * has its processors stopped, as a program leaves them when it ends. After
 * a program was killed they go on with its work, and must not be stopped
 * from here: a Tensix coprocessor that loses its processors in the middle
 * of a calculation can wait forever, which only a reset of the chip ends.
 * Such a card stays on until the next program has ended properly.
 *
 * Caller holds ArcLock and has made sure that nobody needs the card.
 */
static VOID
TtWindCoresOff(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx
    )
{
    UINT32 columns, count, value, i;
    volatile ULONG *reg;

    if (Ctx->RestingColumns != 0) {
        return;
    }
    columns = TtWindCoreColumns(Ctx);
    if (columns == 0) {
        return;
    }
    count = TTWIND_CORE_COUNT(columns);

    for (i = 0; i < count; i++) {
        value = READ_REGISTER_ULONG(
            TtWindCoreRegister(Ctx, columns, i, TTWIND_TENSIX_NIU_CFG_0));
        /* All ones, from a card that is gone, fails this too. */
        if ((value & (TTWIND_NIU_NOC_ID_TRANSLATE |
                      TTWIND_NIU_TILE_CLK_OFF)) !=
            TTWIND_NIU_NOC_ID_TRANSLATE) {
            KdPrint(("ttwind: core %u: NIU_CFG_0 0x%08X, cores stay on\n",
                     i, value));
            return;
        }
        value = READ_REGISTER_ULONG(
            TtWindCoreRegister(Ctx, columns, i, TTWIND_TENSIX_SOFT_RESET_0));
        if (value == 0xFFFFFFFFu ||
            (value & TTWIND_TENSIX_ALL_RISC_RESET) !=
                TTWIND_TENSIX_ALL_RISC_RESET) {
            KdPrint(("ttwind: core %u still runs, cores stay on\n", i));
            return;
        }
    }

    Ctx->RestingColumns = columns;
    for (i = 0; i < count; i++) {
        reg = TtWindCoreRegister(Ctx, columns, i, TTWIND_TENSIX_NIU_CFG_0);
        value = READ_REGISTER_ULONG(reg);
        if (value == 0xFFFFFFFFu) {
            return; /* TtWindCoresOn finds out */
        }
        WRITE_REGISTER_ULONG(reg, value | TTWIND_NIU_TILE_CLK_OFF);
        (VOID)READ_REGISTER_ULONG(reg);
    }
}

/*
 * TtWindCoresOn - give the compute cores their clock back. Their processors
 * are still stopped then, as before. Fails when a core does not
 * follow; nothing may touch the cores then. Caller holds ArcLock.
 */
static NTSTATUS
TtWindCoresOn(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx
    )
{
    UINT32 columns = Ctx->RestingColumns;
    UINT32 value, i;
    volatile ULONG *reg;

    if (columns == 0) {
        return STATUS_SUCCESS;
    }
    if (Ctx->NeedsHwInit || Ctx->CardFailed || Ctx->KernelTlb == NULL ||
        Ctx->TlbRegs == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }
    for (i = 0; i < TTWIND_CORE_COUNT(columns); i++) {
        reg = TtWindCoreRegister(Ctx, columns, i, TTWIND_TENSIX_NIU_CFG_0);
        value = READ_REGISTER_ULONG(reg);
        if (value == 0xFFFFFFFFu) {
            TtWindCheckCard(Ctx, 1);
            return STATUS_IO_DEVICE_ERROR;
        }
        WRITE_REGISTER_ULONG(reg, value & ~TTWIND_NIU_TILE_CLK_OFF);
        if ((READ_REGISTER_ULONG(reg) & TTWIND_NIU_TILE_CLK_OFF) != 0) {
            return STATUS_IO_DEVICE_ERROR;
        }
    }
    Ctx->RestingColumns = 0;
    return STATUS_SUCCESS;
}

/*
 * TtWindArcPowerUp - what tt-kmd does at probe + first (legacy) open:
 * raise the ASIC to the A0 state (blackhole_init_hardware,
 * blackhole.c:732-736), then request tile power with the aggregated
 * POWER_SETTING message a legacy open would produce (chardev.c:1106,
 * 626-681): all power flags except MAX_AI_CLK. After this, previously
 * sleeping tiles (e.g. ETH) respond to NOC reads instead of hanging
 * the NOC<->PCIe path.
 *
 * tt-kmd also sends SET_WDT_TIMEOUT at probe (blackhole.c:738-742): if
 * the firmware hangs for that long (10 s by default), the board resets
 * the card by itself. Deliberately NOT sent here: such a reset would
 * take the card off the bus while Windows is using it.
 */
NTSTATUS
TtWindArcPowerUp(
    _In_ WDFDEVICE Device
    )
{
    NTSTATUS status;

    status = TtWindArcSendLogged(Device, TTWIND_ARC_MSG_ASIC_STATE0,
                                  "ASIC_STATE0");
    if (!NT_SUCCESS(status)) {
        return status;
    }

    return TtWindArcSendLogged(
        Device,
        TTWIND_ARC_MSG_POWER_SETTING |
            (TTWIND_ARC_POWER_VALIDITY << 8) |
            ((UINT32)TTWIND_ARC_POWER_FLAGS_UP << 16),
        "POWER_SETTING(up)");
}

/*
 * TtWindArcPowerDown - what tt-kmd does at last close + remove: drop
 * all power flags (the empty aggregation, chardev.c:1153-1179), then
 * put the ASIC in the A3 state (blackhole_cleanup_hardware,
 * blackhole.c:803-825). Best-effort by design: the device may already
 * be gone.
 */
VOID
TtWindArcPowerDown(
    _In_ WDFDEVICE Device
    )
{
    PTTWIND_DEVICE_CONTEXT ctx = TtWindGetDeviceContext(Device);

    /* Whoever uses the card next expects to find the cores running. */
    WdfWaitLockAcquire(ctx->ArcLock, NULL);
    (VOID)TtWindCoresOn(ctx);
    WdfWaitLockRelease(ctx->ArcLock);

    (VOID)TtWindArcSendLogged(
        Device,
        TTWIND_ARC_MSG_POWER_SETTING |
            (TTWIND_ARC_POWER_VALIDITY << 8) |
            ((UINT32)TTWIND_ARC_POWER_FLAGS_DOWN << 16),
        "POWER_SETTING(down)");

    (VOID)TtWindArcSendLogged(Device, TTWIND_ARC_MSG_ASIC_STATE3,
                               "ASIC_STATE3");
}

/*
 * TtWindPowerUpdate - give the card the power that the open handles ask
 * for together (tt-kmd: tenstorrent_update_power_state_locked, chardev.c).
 *
 * More power goes out at once, so a program that has just opened the card
 * finds it awake. When nobody needs anything, the card is put to rest only
 * after TTWIND_POWER_REST_AFTER_MS, by IdleTimer: programs often close the
 * card and open it again right away. RestNow is TRUE in that timer.
 *
 * Rest begins with AICLK_GO_LONG_IDLE. The firmware keeps the highest
 * clock from a program's AICLK_GO_BUSY until it gets this message, and a
 * program that was killed never sent it. (tt-kmd does not do this.) If the
 * firmware is older than 19.0, the driver then switches the compute cores
 * off by itself, and on again before anything else.
 *
 * Handles from before a reset or a sleep do not count. Nothing is sent
 * while the card starts, stops or resets; TtWindArcBringUp comes back
 * here when it is up. Caller holds ArcLock.
 */
NTSTATUS
TtWindPowerUpdate(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_ BOOLEAN RestNow
    )
{
    PLIST_ENTRY entry;
    TTWIND_ARC_MSG msg;
    UINT32 wanted = 0;
    NTSTATUS status;

    if (!Ctx->PowerManaged || Ctx->NeedsHwInit || Ctx->CardFailed ||
        Ctx->FirmwarePending || Ctx->Stopping) {
        return STATUS_SUCCESS;
    }

    for (entry = Ctx->OpenHandles.Flink; entry != &Ctx->OpenHandles;
         entry = entry->Flink) {
        const TTWIND_FILE_CONTEXT *file =
            CONTAINING_RECORD(entry, TTWIND_FILE_CONTEXT, OpenEntry);

        if (file->ResetGeneration == Ctx->ResetGeneration) {
            wanted |= file->PowerFlags;
        }
    }

    if (wanted == Ctx->PowerFlags) {
        return STATUS_SUCCESS;
    }
    if (wanted == 0) {
        if (!RestNow) {
            (VOID)WdfTimerStart(
                Ctx->IdleTimer,
                WDF_REL_TIMEOUT_IN_MS(TTWIND_POWER_REST_AFTER_MS));
            return STATUS_SUCCESS;
        }
        RtlZeroMemory(&msg, sizeof(msg));
        msg.Header = TTWIND_ARC_MSG_AICLK_LONG_IDLE;
        (VOID)TtWindArcMsgSendLocked(Ctx, &msg);
        status = STATUS_SUCCESS;
    } else {
        status = TtWindCoresOn(Ctx);
    }

    RtlZeroMemory(&msg, sizeof(msg));
    if (NT_SUCCESS(status)) {
        msg.Header = TTWIND_ARC_MSG_POWER_SETTING |
                     (TTWIND_ARC_POWER_VALIDITY << 8) | (wanted << 16);
        status = TtWindArcMsgSendLocked(Ctx, &msg);
    }
    if (wanted == 0 && NT_SUCCESS(status) &&
        TtWindFirmwareLeavesCores(Ctx, msg.Header)) {
        TtWindCoresOff(Ctx);
    }

    /*
     * An answer other than 0 means that some part did not follow, for
     * instance one GDDR chip that has failed, or that the firmware is
     * older than 18.12 and does not know this message. Either way the card
     * stays usable, as with tt-kmd.
     */
    KdPrint(("ttwind: power flags 0x%04X: 0x%08X, firmware status 0x%08X\n",
             wanted, status, msg.Header));
    Ctx->PowerFlags = NT_SUCCESS(status) ? wanted : TTWIND_POWER_UNKNOWN;
    Ctx->PowerFailed = !NT_SUCCESS(status) && wanted != 0;
    TtWindUpdateTlbGate(Ctx);
    return status;
}

/* Nobody has needed the card for a while, unless somebody has come back. */
VOID
TtWindEvtIdleTimer(
    _In_ WDFTIMER Timer
    )
{
    PTTWIND_DEVICE_CONTEXT ctx =
        TtWindGetDeviceContext((WDFDEVICE)WdfTimerGetParentObject(Timer));

    WdfWaitLockAcquire(ctx->ArcLock, NULL);
    (VOID)TtWindPowerUpdate(ctx, TRUE);
    WdfWaitLockRelease(ctx->ArcLock);
}

/*
 * Handler for IOCTL_TTWIND_SET_POWER_STATE - what this handle needs from
 * now on.
 */
NTSTATUS
TtWindIoctlSetPowerState(
    _In_ WDFDEVICE Device,
    _In_ WDFREQUEST Request
    )
{
    PTTWIND_DEVICE_CONTEXT ctx = TtWindGetDeviceContext(Device);
    WDFFILEOBJECT fileObject = WdfRequestGetFileObject(Request);
    TTWIND_SET_POWER_STATE_IN *in;
    NTSTATUS status;

    if (fileObject == NULL) {
        return STATUS_INVALID_HANDLE;
    }
    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in),
                                           (PVOID *)&in, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    if (in->PowerFlags > TTWIND_POWER_ALL || in->Reserved != 0) {
        return STATUS_INVALID_PARAMETER;
    }

    WdfWaitLockAcquire(ctx->ArcLock, NULL);
    TtWindGetFileContext(fileObject)->PowerFlags = in->PowerFlags;
    status = TtWindPowerUpdate(ctx, FALSE);
    WdfWaitLockRelease(ctx->ArcLock);
    return status;
}

/*
 * TtWindArcExpectFirmware - the card has just got power or come out of a
 * reset: give its firmware TTWIND_ARC_BOOT_TIMEOUT_MS from now to come
 * up. Whoever calls this also sees to it that TtWindArcBringUp runs until
 * it returns TRUE. Caller holds ArcLock.
 */
VOID
TtWindArcExpectFirmware(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx
    )
{
    Ctx->NeedsHwInit = FALSE;
    Ctx->CardFailed = FALSE;
    Ctx->FirmwarePending = TRUE;
    Ctx->PowerManaged = FALSE;
    Ctx->PowerFailed = FALSE;
    Ctx->RestingColumns = 0; /* the firmware starts them all */
    Ctx->LinkCounted = 0;
    Ctx->MemoryCounted = 0;
    Ctx->FirmwareDeadline = TtWindArcDeadline(TTWIND_ARC_BOOT_TIMEOUT_MS);
    TtWindUpdateTlbGate(Ctx);
}

/*
 * TtWindArcBringUp - look once whether the firmware has come up, and if
 * so do everything that has to wait for it: raise the power, open the
 * card's window to host memory, let requests through. Returns TRUE when
 * there is nothing left to wait for.
 *
 * Used in turn by the start of the device, by its timer, and by
 * POST_RESET; never by two of them at the same time.
 *
 * Failures are deliberately non-fatal (log and continue, like tt-kmd's
 * dev_err in blackhole_init_hardware):
 *  - Not ready at the deadline: go on without the firmware.
 *  - All-1s, so the NOC is hung or the card is gone: every further
 *    access could stall the CPU. Restrict the device, as tt-kmd does, to
 *    identification and reset.
 */
BOOLEAN
TtWindArcBringUp(
    _In_ WDFDEVICE Device
    )
{
    PTTWIND_DEVICE_CONTEXT ctx = TtWindGetDeviceContext(Device);
    UINT32 bootStatus;
    NTSTATUS status;

    WdfWaitLockAcquire(ctx->ArcLock, NULL);

    if (!ctx->FirmwarePending || ctx->Stopping) {
        /* A reset has taken over, or the device is on its way down. */
        WdfWaitLockRelease(ctx->ArcLock);
        return TRUE;
    }

    status = TtWindArcLookAtBoot(ctx, &bootStatus, NULL);
    if (NT_SUCCESS(status) &&
        (bootStatus & TTWIND_ARC_BOOT_HW_INIT_MASK) ==
            TTWIND_ARC_BOOT_HW_INIT_STARTED) {
        status = STATUS_DEVICE_NOT_READY; /* still training the GDDR */
    }

    if (status == STATUS_DEVICE_NOT_READY &&
        !TtWindArcPastDeadline(ctx->FirmwareDeadline)) {
        WdfWaitLockRelease(ctx->ArcLock);
        return FALSE;
    }

    if (status == STATUS_DEVICE_DOES_NOT_EXIST) {
        KdPrint(("ttwind: the NOC is hung or the card is gone; only "
                 "identification and reset are available\n"));
        ctx->NeedsHwInit = TRUE;
        ctx->FirmwarePending = FALSE;
        TtWindUpdateTlbGate(ctx);
        WdfWaitLockRelease(ctx->ArcLock);
        return TRUE;
    }

    WdfWaitLockRelease(ctx->ArcLock);

    if (NT_SUCCESS(status)) {
        status = TtWindArcPowerUp(Device);
    }
    KdPrint(("ttwind: firmware start: 0x%08X%s\n", status,
             NT_SUCCESS(status) ? ""
                 : " (continuing; sleeping tiles may hang NOC accesses)"));

    /*
     * Arm sysmem (program outbound iATU region 0 + loopback
     * verification, sysmem.c) only now - after the power-up raised
     * tile power, so the driver's first NOC data traffic runs against
     * a fully powered chip.
     */
    (VOID)TtWindSysmemArm(Device);

    WdfWaitLockAcquire(ctx->ArcLock, NULL);
    ctx->FirmwarePending = FALSE;
    ctx->PowerManaged = NT_SUCCESS(status);
    ctx->PowerFlags = TTWIND_ARC_POWER_FLAGS_UP;
    TtWindUpdateTlbGate(ctx);
    (VOID)TtWindPowerUpdate(ctx, FALSE); /* nobody may need it yet */
    WdfWaitLockRelease(ctx->ArcLock);

    return TRUE;
}

/* Look again in a moment. */
static VOID
TtWindArcStartTimer(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx
    )
{
    (VOID)WdfTimerStart(Ctx->FirmwareTimer,
                        WDF_REL_TIMEOUT_IN_MS(TTWIND_ARC_BOOT_POLL_MS));
}

VOID
TtWindEvtFirmwareTimer(
    _In_ WDFTIMER Timer
    )
{
    WDFDEVICE device = (WDFDEVICE)WdfTimerGetParentObject(Timer);

    if (!TtWindArcBringUp(device)) {
        TtWindArcStartTimer(TtWindGetDeviceContext(device));
    }
}

/*
 * Waiting for the firmware starts in EvtDeviceSelfManagedIoInit (not
 * PrepareHardware): SelfManagedIo callbacks are the KMDF stage that (a)
 * runs strictly after D0Entry with the device fully powered and started,
 * (b) runs at PASSIVE_LEVEL exactly once per start, and (c) has
 * symmetric Suspend/Restart counterparts that bracket every later stop,
 * rebalance, and system sleep. A failure in PrepareHardware would fail
 * the device start.
 *
 * Suspend only ends the waiting. It runs while the queue still works on
 * a request, and while programs still have views of the card. The
 * messages that turn the power down go out in D0Exit, after both.
 *
 * Usually the PC's own start-up has taken long enough and the firmware
 * is ready at the first look. When it is not, the timer goes on looking,
 * because a callback that waits here for a minute holds up Windows.
 */
NTSTATUS
TtWindEvtDeviceSelfManagedIoInit(
    _In_ WDFDEVICE Device
    )
{
    const UINT64 deadline = TtWindArcDeadline(TTWIND_ARC_START_WAIT_MS);

    while (!TtWindArcBringUp(Device)) {
        if (TtWindArcPastDeadline(deadline)) {
            TtWindArcStartTimer(TtWindGetDeviceContext(Device));
            break;
        }
        TtWindArcStall(TTWIND_ARC_START_POLL_US);
    }

    return STATUS_SUCCESS;
}

NTSTATUS
TtWindEvtDeviceSelfManagedIoRestart(
    _In_ WDFDEVICE Device
    )
{
    /* Same as Init: after a sleep the card starts from nothing. */
    return TtWindEvtDeviceSelfManagedIoInit(Device);
}

NTSTATUS
TtWindEvtDeviceSelfManagedIoSuspend(
    _In_ WDFDEVICE Device
    )
{
    PTTWIND_DEVICE_CONTEXT ctx = TtWindGetDeviceContext(Device);

    WdfWaitLockAcquire(ctx->ArcLock, NULL);
    ctx->Stopping = TRUE;
    TtWindUpdateTlbGate(ctx);
    WdfWaitLockRelease(ctx->ArcLock);

    /*
     * Flag only, no MMIO: stop advertising sysmem until Restart re-arms
     * it. D0Exit takes it away from the card.
     */
    TtWindSysmemInvalidate(Device);
    return STATUS_SUCCESS;
}

/*
 * Handler for IOCTL_TTWIND_SMC_MSG - one synchronous user-initiated
 * message exchange. The sequential IOCTL queue plus ArcLock give the
 * "one message at a time" semantics for free; the raw response
 * (firmware status included) is passed through uninterpreted, matching
 * tt-kmd's SMC_MSG POLL contract.
 *
 * Unlike tt-kmd it does not pass on a reset. The card would leave the
 * bus while the driver reads it to wait for the answer, which can stall
 * a CPU for good (see reset.c). RESET_DEVICE sends the same message.
 */
NTSTATUS
TtWindIoctlSmcMsg(
    _In_ WDFDEVICE Device,
    _In_ WDFREQUEST Request,
    _Out_ size_t *BytesWritten
    )
{
    TTWIND_SMC_MSG_INOUT *in;
    TTWIND_SMC_MSG_INOUT *out;
    TTWIND_ARC_MSG msg;
    UINT32 i;
    NTSTATUS status;

    *BytesWritten = 0;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in),
                                           (PVOID *)&in, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                            (PVOID *)&out, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    msg.Header = in->Message[0];
    for (i = 0; i < 7; i++) {
        msg.Payload[i] = in->Message[i + 1];
    }
    if ((msg.Header & 0xFFu) == TTWIND_ARC_MSG_TRIGGER_RESET) {
        return STATUS_NOT_SUPPORTED;
    }

    status = TtWindArcMsgSendSync(Device, &msg);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    RtlZeroMemory(out, sizeof(*out));
    out->Message[0] = msg.Header;
    for (i = 0; i < 7; i++) {
        out->Message[i + 1] = msg.Payload[i];
    }

    *BytesWritten = sizeof(*out);
    return STATUS_SUCCESS;
}

/*
 * Handler for IOCTL_TTWIND_ARC_STATUS - one live, bounded discovery
 * probe, reported raw. Reads only; always succeeds once the buffers
 * check out, with the outcome in the payload (see ttwind_ioctl.h).
 */
NTSTATUS
TtWindIoctlArcStatus(
    _In_ WDFDEVICE Device,
    _In_ WDFREQUEST Request,
    _Out_ size_t *BytesWritten
    )
{
    PTTWIND_DEVICE_CONTEXT ctx = TtWindGetDeviceContext(Device);
    TTWIND_ARC_STATUS_OUT *out;
    TTWIND_ARC_STATUS_OUT report;
    UINT32 queueBase = 0;
    UINT32 numEntries = 0;
    NTSTATUS status;

    *BytesWritten = 0;

    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                            (PVOID *)&out, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    RtlZeroMemory(&report, sizeof(report));
    report.Route = TTWIND_ARC_ROUTE_NONE;
    report.BootStatusLow = 0xFFFFFFFFu;
    report.BootStatusHigh = 0xFFFFFFFFu;
    report.BootStatusAxi = 0xFFFFFFFFu;
    report.ErrorStatus = 0xFFFFFFFFu;

    WdfWaitLockAcquire(ctx->ArcLock, NULL);

    if (ctx->NeedsHwInit || ctx->CardFailed) {
        /*
         * Restricted state: the discovery probe is MMIO and the device
         * may be off the bus - report without touching the BARs
         * (incident 2026-08-30, reset.c).
         */
        report.Stage = TTWIND_ARC_STAGE_NOT_STARTED;
        report.LastStatus = (unsigned int)STATUS_REINITIALIZATION_NEEDED;
    } else if (ctx->KernelTlb == NULL || ctx->TlbRegs == NULL) {
        report.Stage = TTWIND_ARC_STAGE_NOT_STARTED;
        report.LastStatus = (unsigned int)STATUS_DEVICE_NOT_READY;
    } else {
        status = TtWindArcLocateQueue(ctx, &queueBase, &numEntries,
                                      &report);
        report.LastStatus = (unsigned int)status;
        if (status == STATUS_DEVICE_DOES_NOT_EXIST) {
            TtWindCheckCard(ctx, 1);
        }
        if (NT_SUCCESS(status)) {
            report.Stage = TTWIND_ARC_STAGE_QUEUE_OK;
        } else if (report.Route != TTWIND_ARC_ROUTE_NONE) {
            /* A route answered ready, but the queue didn't check out. */
            report.Stage = TTWIND_ARC_STAGE_BAD_QUEUE;
        } else {
            report.Stage = TTWIND_ARC_STAGE_NO_BOOT_READY;
        }
        if (report.Route != TTWIND_ARC_ROUTE_NONE) {
            report.ErrorStatus =
                TtWindArcApbRead32(ctx, TTWIND_ARC_ERROR_STATUS);
        }
    }

    WdfWaitLockRelease(ctx->ArcLock);

    *out = report;
    *BytesWritten = sizeof(*out);
    return STATUS_SUCCESS;
}
