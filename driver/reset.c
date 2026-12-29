/* SPDX-License-Identifier: Apache-2.0 */
/*
 * reset.c - IOCTL_TTWIND_RESET_DEVICE / IOCTL_TTWIND_POST_RESET for
 * Tenstorrent Blackhole.
 *
 * Changed in the p150 fork, 2026-12-26: p150 boards are reset by their
 * firmware instead of the interface timer, and POST_RESET waits until
 * the firmware is back. The config-space helpers moved to pci.c.
 * 2026-12-29: a reset that somebody else triggers (TTWIND_RESET_BY_OTHERS),
 * and the steps that Wormhole cards share (wormhole.c) in functions.
 *
 * Reset mechanism: the device resets itself, not the parent bridge
 * ------------------------------------------------------------------
 * tt-kmd knows two ways to make the chip reset itself. Afterwards it
 * restores the endpoint's saved config space and re-runs the hardware
 * init messages (POST_RESET, chardev.c:336-354). Which way is used here
 * depends on the board (TtWindResetByTimer):
 *
 *  - p100: TENSTORRENT_RESET_DEVICE_ASIC_RESET (chardev.c:322-328),
 *    which is pcie_timer_interrupt (pcie.c:133-138): two writes to the
 *    DEVICE'S own config space - DBI "interface timer" registers at
 *    0x934 (target = 1) and 0x930 (enable | force pending). It works
 *    regardless of the firmware, and the main reason to reset is a
 *    wedged NOC/firmware. The original author tested it on a p100a.
 *
 *  - p150: TENSTORRENT_RESET_DEVICE_ASIC_DMC_RESET, the firmware message
 *    TRIGGER_RESET for the chip and the board controller. The tt-win-kmd
 *    project (Enigma-Labs-Technology on GitHub) tried both ways on a
 *    real p150a under Windows. After the interface timer the PCIe link
 *    stayed down until the PC was switched off, and the PC crashed with
 *    bug check 0x124. The firmware message brought the card back. It
 *    needs a firmware that answers, so it is no cure for a wedged card:
 *    RESET_DEVICE then changes nothing and says so, and only switching
 *    the PC off and on again helps.
 *
 * Not used, and why:
 *  - Secondary-bus hot reset (tt-kmd pcie.c:61-90) needs the PARENT
 *    bridge's Bridge Control register. A KMDF function driver has no
 *    supported way to reach the parent's config space; hacking there
 *    (HalGetBusData on the parent's bus/slot, or a private devnode
 *    walk) risks fighting the PCI driver's ownership of the bridge, and
 *    a wrong bus reset can hang the root port. Rejected.
 *  - FLR: not used anywhere by tt-kmd for these devices, so it is not
 *    the vendor-validated path even if advertised. Rejected.
 * Both ways touch only this function, which the PCI driver tolerates
 * from its FDO, and never the bridge.
 *
 * A p300 is not reset at all. It has two chips, each a PCI device of its
 * own, and one board controller. The firmware message restarts that
 * controller (tt-system-firmware, app/dmc/src/main.c,
 * process_cm2dm_message) and with it both chips. The other chip has its
 * own instance of this driver, which would go on reading a device that has
 * left the bus. RESET_DEVICE says STATUS_NOT_SUPPORTED until somebody can
 * try on such a board how to do it for both together.
 *
 * Split arm / recover model (v2) - incident 2026-08-30
 * ----------------------------------------------------
 * On 2026-08-30 the previous single-ioctl reset was issued against a
 * wedged chip (all MMIO reads 0xFFFFFFFF with ~200 ms completion-
 * timeout latency, config space still readable). The ioctl returned a
 * failure status, and moments later the machine hard-froze
 * (Kernel-Power 41, no minidump). Analysis: the DBI reset-timer arm
 * write had landed, the chip dropped off the bus, and a subsequent
 * driver-side MMIO (BAR-mapped) read hit the link-down window. THIS
 * PLATFORM STALLS SUCH READS instead of synthesizing all-1s: the CPU
 * sticks at an uninterruptible MMIO access and the machine freezes
 * without a bugcheck. Config-space accesses (BUS_INTERFACE_STANDARD
 * GetBusData/SetBusData) stay safe - config reads to a missing device
 * return all-1s from the root complex.
 *
 * The fix mirrors tt-kmd's production flow: the reset ioctl ARMS and
 * RETURNS - no sleep, no poll, and above all no MMIO after the arm
 * writes. Recovery is the separate POST_RESET ioctl, which user mode
 * polls (bounded, ~10 s at 100 ms) until the device answers config
 * cycles again. Between arm and successful recovery the device context
 * is in the RESTRICTED state (Ctx->NeedsHwInit): the dispatcher
 * (queue.c) allows only the ioctls that do not need the hardware, the
 * direct path of CONFIGURE_TLB is closed (tlb.c), and the ARC mailbox
 * path (arc.c, which also serves the start and the stop of the device)
 * refuses under ArcLock - so NOTHING in the driver can touch MMIO while
 * the link may be down. POST_RESET is retryable; a failed recovery
 * leaves the device restricted.
 *
 * Deliberately NOT probed before arming the timer on a p100: any
 * MMIO/ARC liveness. The reset must be available precisely when MMIO is
 * wedged, so triage is config-space-only (vendor ID all-1s => device
 * already off the bus => refuse; nothing we arm via config space can
 * reach it). tt-kmd likewise probes nothing before a plain ASIC reset.
 *
 * Reset generation: each armed reset bumps Ctx->ResetGeneration (every
 * other open handle becomes stale and gets STATUS_DEVICE_REMOVED from
 * the dispatcher; the resetting handle is carried forward), and all
 * TLB window allocations are reclaimed - stale handles must not hold
 * hardware resources across a reset, and their EvtFileCleanup finding
 * nothing later is harmless.
 *
 * A USER-mode mapping of BAR space would stall the same way if it were
 * read during link-down. RESET_DEVICE therefore refuses
 * (STATUS_DEVICE_BUSY) while any user mapping exists, and MAP_BAR and
 * MAP_TLB are blocked while restricted. When the card stops answering by
 * itself, TtWindCardFailed (arc.c) takes the user mappings away as soon
 * as the driver or a program notices it. Only a read that is under way
 * at that moment cannot be called back.
 *
 * Known risks (documented, accepted for a dev-machine v1):
 *  - Only the first 256 bytes of config space are saved/restored (the
 *    standard header plus the capability chain where Blackhole keeps
 *    MSI/PCIe caps). Extended (>0x100) capabilities revert to reset
 *    defaults.
 *  - If the platform reports the momentary link-down as a surprise
 *    removal, PnP may tear the device down mid-reset; tt-kmd suppresses
 *    hotplug for the bridge, we cannot. On the original author's PC the
 *    link of the p100a stays up through this reset.
 *  - On a p150 the link does go down. In the test mentioned above,
 *    Windows' own PCIe error handling had been turned off (bcdedit /set
 *    pciexpress forcedisable). What a Windows that handles the link loss
 *    itself does has not been tested.
 */

#include "ttwind.h"

/*
 * Blackhole DBI interface-timer registers, exposed in config space
 * (tt-kmd pcie.c:17-22, pcie_timer_interrupt pcie.c:133-138).
 */
#define TTWIND_BH_IFC_TIMER_CONTROL_OFF 0x930u
#define TTWIND_BH_IFC_TIMER_TARGET_OFF  0x934u
#define TTWIND_BH_IFC_TIMER_TARGET      0x1u
#define TTWIND_BH_IFC_TIMER_EN          0x1u
#define TTWIND_BH_IFC_FORCE_PENDING     0x10u

/* PCI subsystem IDs (tt-kmd telemetry.c, tt_show_card_type). */
#define TTWIND_SUBSYSTEM_P100A 0x0043u
#define TTWIND_SUBSYSTEM_P300B 0x0044u
#define TTWIND_SUBSYSTEM_P300A 0x0045u
#define TTWIND_SUBSYSTEM_P300C 0x0046u

static VOID
TtWindResetStallMs(
    _In_ ULONG Milliseconds
    )
{
    LARGE_INTEGER interval;

    interval.QuadPart = -((LONGLONG)Milliseconds * 10000); /* 100 ns */
    KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

/* TRUE for a chip that shares its board with another one. */
static BOOLEAN
TtWindTwoChipBoard(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx
    )
{
    return Ctx->SubsystemId == TTWIND_SUBSYSTEM_P300A ||
           Ctx->SubsystemId == TTWIND_SUBSYSTEM_P300B ||
           Ctx->SubsystemId == TTWIND_SUBSYSTEM_P300C;
}

/*
 * TRUE on boards that are reset by the interface timer, FALSE on those
 * whose firmware has to do it (see the file header). The PCIe tile in
 * use tells p100 from p150; it is not known yet if the card was hung
 * from the start, and then the subsystem ID has to do. Every board that
 * is not known to be a p100 gets the way that cannot lose the link for
 * good. Caller holds ArcLock.
 */
static BOOLEAN
TtWindResetByTimer(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx
    )
{
    if (Ctx->PcieTileX != 0) {
        return Ctx->PcieTileX == TTWIND_BH_PCIE1_X;
    }
    return Ctx->SubsystemId == TTWIND_SUBSYSTEM_P100A;
}

/*
 * Restore the saved 256 bytes of config space, command register last so
 * memory/IO decode comes back only after the BARs and capabilities hold
 * their pre-reset values. Bus mastering comes back with the window to
 * host memory (TtWindSysmemArm). Read-only registers ignore the writes;
 * status-register RW1C bits at worst clear stale status.
 */
static BOOLEAN
TtWindResetRestoreConfig(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_reads_(TTWIND_PCI_CFG_SAVE_BYTES / 4) const UINT32 *Saved
    )
{
    BOOLEAN ok = TRUE;
    ULONG i;

    for (i = 0; i < TTWIND_PCI_CFG_SAVE_BYTES / 4; i++) {
        UINT32 dword = Saved[i];

        if (i == TTWIND_PCI_CFG_COMMAND / 4) {
            continue; /* command/status last */
        }
        if (!TtWindCfgWrite(Ctx, i * 4, &dword, sizeof(dword))) {
            ok = FALSE;
        }
    }

    {
        UINT32 cmdStatus = Saved[TTWIND_PCI_CFG_COMMAND / 4] &
                           ~(UINT32)TTWIND_PCI_CMD_BUS_MASTER;

        if (!TtWindCfgWrite(Ctx, TTWIND_PCI_CFG_COMMAND, &cmdStatus,
                            sizeof(cmdStatus))) {
            ok = FALSE;
        }
    }

    return ok;
}

/*
 * TtWindResetFence - the steps "fence" and "RESTRICT" of a reset, see
 * TtWindIoctlResetDevice. FileObject is the handle that asks for it. After a
 * failure the device is as it was, but for the marker, which only POST_RESET
 * looks at. Caller holds ArcLock and has seen that the card is on the bus.
 */
NTSTATUS
TtWindResetFence(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_opt_ WDFFILEOBJECT FileObject
    )
{
    UINT16 command;

    /*
     * Save config space - only when not already restricted: on a
     * re-arm the live config is post-reset junk and the ORIGINAL save
     * is the one worth restoring (back-to-back resets idempotent).
     */
    if (!Ctx->NeedsHwInit) {
        if (!TtWindCfgRead(Ctx, 0, Ctx->SavedConfig,
                           sizeof(Ctx->SavedConfig))) {
            return STATUS_DEVICE_DATA_ERROR;
        }
        Ctx->SavedConfigValid = TRUE;
    }
    if (!Ctx->SavedConfigValid) {
        /* POST_RESET would have nothing to restore. */
        return STATUS_DEVICE_NOT_READY;
    }

    /*
     * Reset marker (tt-kmd set_reset_marker, pcie.c:140-149): set the
     * COMMAND parity-error-response bit on the LIVE value; a real reset
     * clears it, and POST_RESET reads it to tell "chip reset" from
     * "chip ignored the trigger". Nothing may touch the COMMAND
     * register between here and that check.
     */
    if (!TtWindCfgRead(Ctx, TTWIND_PCI_CFG_COMMAND, &command,
                       sizeof(command))) {
        return STATUS_DEVICE_DATA_ERROR;
    }
    command |= TTWIND_PCI_CMD_PARITY;
    if (!TtWindCfgWrite(Ctx, TTWIND_PCI_CFG_COMMAND, &command,
                        sizeof(command))) {
        return STATUS_DEVICE_DATA_ERROR;
    }

    /*
     * Generation fence: every OTHER open handle becomes stale (their
     * ioctls fail with STATUS_DEVICE_REMOVED at dispatch, queue.c);
     * this handle carries forward. Reclaim every TLB window allocation
     * now - stale handles must not hold hardware resources across the
     * reset, and we verified above that none of them is user-mapped.
     * Their later EvtFileCleanup finding nothing is harmless.
     */
    WdfWaitLockAcquire(Ctx->StateLock, NULL);
    NT_ASSERT(IsListEmpty(&Ctx->MappingList));
    TtWindExpireHandles(Ctx);
    WdfWaitLockRelease(Ctx->StateLock);

    if (FileObject != NULL) {
        TtWindGetFileContext(FileObject)->ResetGeneration =
            Ctx->ResetGeneration;
    }

    /*
     * RESTRICT before ARM: from the instant the trigger can take
     * effect, no driver path may issue an MMIO access (file header).
     * Sysmem goes dark with it (the chip's reset clears the iATU;
     * POST_RESET re-arms after its MMIO gate) - flag only, no MMIO.
     * The buffer and any surviving user views are host-side and are
     * untouched; there are no user views here anyway (mapping check
     * above).
     */
    Ctx->NeedsHwInit = TRUE;
    Ctx->FirmwarePending = FALSE;
    Ctx->SysmemVerified = FALSE;
    TtWindUpdateTlbGate(Ctx);
    return STATUS_SUCCESS;
}

/*
 * TtWindResetReturn - the steps "PROBE", "MARKER" and "RESTORE" of
 * TtWindIoctlPostReset. STATUS_SUCCESS: the card is on the bus with its old
 * config space, and may be touched again. Cancel: the reset that somebody
 * else was to trigger is not coming, so there is no marker to wait for.
 * Caller holds ArcLock.
 */
NTSTATUS
TtWindResetReturn(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_ BOOLEAN Cancel
    )
{
    UINT16 command;

    /* PROBE: is the device back on the bus? Config space only. */
    if (!TtWindDevicePresent(Ctx)) {
        return STATUS_DEVICE_DOES_NOT_EXIST; /* keep polling */
    }

    /*
     * MARKER: untouched since the arm (nothing writes COMMAND between
     * RESET_DEVICE's marker write and this read). Still set means the
     * reset has not happened YET - or the chip is ignoring the
     * trigger; the two are indistinguishable from one sample, so stay
     * restricted and report "reset pending" (retryable). The terminal
     * "ignored the trigger" diagnosis belongs to the CALLER, after its
     * whole polling budget expires with the marker never clearing.
     *
     * v100.3.4 got this wrong: it treated the first marker-still-set
     * poll (~100 ms after arm) as terminal, un-restricted the device,
     * and the timer then fired moments later - leaving a freshly reset
     * chip unrestored and unguarded. tt-kmd's userspace sleeps ~2 s
     * before even starting to poll (warm_reset.cpp); our grace period
     * lives in the caller too, but the driver must stay safe against
     * any polling cadence.
     */
    if (!TtWindCfgRead(Ctx, TTWIND_PCI_CFG_COMMAND, &command,
                       sizeof(command))) {
        return STATUS_DEVICE_DOES_NOT_EXIST; /* flaky; keep polling */
    }
    if (Cancel) {
        if (!Ctx->ResetByOthers) {
            return STATUS_INVALID_DEVICE_STATE; /* this one is coming */
        }
        command = (UINT16)(command & ~TTWIND_PCI_CMD_PARITY);
        if (!TtWindCfgWrite(Ctx, TTWIND_PCI_CFG_COMMAND, &command,
                            sizeof(command))) {
            return STATUS_DEVICE_DATA_ERROR;
        }
    }
    if (command & TTWIND_PCI_CMD_PARITY) {
        return STATUS_DEVICE_BUSY; /* reset pending; keep polling */
    }

    /* RESTORE (BARs, MSI, PCIe DevCtl incl. MPS/MRRS; COMMAND last). */
    if (!TtWindResetRestoreConfig(Ctx, Ctx->SavedConfig)) {
        KdPrint(("ttwind: config space restore incomplete; still "
                 "restricted - retry POST_RESET\n"));
        return STATUS_DEVICE_DATA_ERROR;
    }

    /*
     * Re-save the restored state so a future reset restores from the
     * freshest known-good image (tt-kmd re-saves after restore too).
     * Best-effort: on a short read keep the existing (equal) save.
     */
    if (!TtWindCfgRead(Ctx, 0, Ctx->SavedConfig,
                       sizeof(Ctx->SavedConfig))) {
        KdPrint(("ttwind: post-restore config re-save failed; keeping "
                 "previous save\n"));
    }

    return STATUS_SUCCESS;
}

/*
 * Handler for IOCTL_TTWIND_RESET_DEVICE - ARM ONLY.
 *
 * Sequence:
 *
 *   checks     input, device started, one chip on the board, no user
 *      |       mappings, live vendor ID;
 *      |       on a p150 also a firmware that answers
 *      |
 *   fence      save config space (skipped on a re-arm - the original
 *      |       save is the good one), set the reset marker, bump reset
 *      |       generation (stale-ify other handles; carry this one
 *      |       forward), reclaim all TLB allocations
 *      |
 *   RESTRICT   NeedsHwInit = TRUE (dispatcher + ARC path now refuse
 *      |       everything MMIO-shaped BEFORE touching hardware)
 *      |
 *   ARM        p100: DBI interface-timer config writes (no MMIO in the
 *              whole sequence); p150: the reset message to the firmware.
 *              Return SUCCESS at once: no sleep, no poll, NO MMIO.
 *
 * Ordering matters: the RESTRICT flag goes up BEFORE the arm writes,
 * so from the instant the chip can drop off the bus, no driver path
 * will issue an MMIO access (see the file header for the incident this
 * prevents). ArcLock is held so that a start of the firmware that is
 * under way (arc.c TtWindArcBringUp) finishes its mailbox traffic before
 * we arm.
 */
NTSTATUS
TtWindIoctlResetDevice(
    _In_ WDFDEVICE Device,
    _In_ WDFREQUEST Request
    )
{
    PTTWIND_DEVICE_CONTEXT ctx = TtWindGetDeviceContext(Device);
    WDFFILEOBJECT fileObject = WdfRequestGetFileObject(Request);
    TTWIND_RESET_DEVICE_IN *in;
    UINT16 command;
    UINT32 dword;
    BOOLEAN busy;
    BOOLEAN byTimer;
    BOOLEAN byOthers;
    BOOLEAN sysmemWasVerified;
    NTSTATUS status;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in),
                                           (PVOID *)&in, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    if ((in->Flags & ~TTWIND_RESET_BY_OTHERS) != 0 || in->Reserved != 0) {
        return STATUS_INVALID_PARAMETER;
    }
    byOthers = (in->Flags & TTWIND_RESET_BY_OTHERS) != 0;

    if (!ctx->BusIfValid || ctx->BarCount == 0) {
        return STATUS_DEVICE_NOT_READY;
    }

    if (TtWindTwoChipBoard(ctx)) {
        return STATUS_NOT_SUPPORTED; /* see the file header */
    }

    /*
     * Conservative v1 rule, kept: refuse while any user mapping exists,
     * on any handle. The sequential queue guarantees no MAP ioctl can
     * create a new one while this handler runs (file cleanup only
     * removes). This is machine-safety, not just API hygiene: a user
     * read of BAR space during the link-down window stalls the CPU
     * exactly like a kernel one (file header). The mappings could be
     * taken away (TtWindRevokeCard), but that ends the programs that use
     * them, which a reset must not do to somebody else's calculation.
     */
    WdfWaitLockAcquire(ctx->StateLock, NULL);
    busy = !IsListEmpty(&ctx->MappingList);
    WdfWaitLockRelease(ctx->StateLock);
    if (busy) {
        return STATUS_DEVICE_BUSY;
    }

    /*
     * ArcLock: wait out any in-flight kernel mailbox use (the timer that
     * waits for the firmware - ioctls are behind us on the sequential
     * queue) so its MMIO completes while the device is still up, and
     * serialize NeedsHwInit/SavedConfig against arc.c's readers.
     */
    WdfWaitLockAcquire(ctx->ArcLock, NULL);

    /* Config-space-only triage. */
    if (!TtWindDevicePresent(ctx)) {
        /*
         * Vendor ID all-1s/wrong: the device is already off the bus.
         * Nothing we arm via its config space can reach it - refuse
         * with a distinct status and change no state (if a previous
         * reset is mid-flight, POST_RESET polling remains the path).
         */
        status = STATUS_DEVICE_DOES_NOT_EXIST;
        goto out;
    }

    /*
     * On a p100 deliberately no MMIO/ARC liveness probe of any kind (see
     * file header): a wedged-MMIO chip with live config space is exactly
     * what the timer reset exists to recover. On a p150 the firmware
     * has to do the reset, so ask it first, before anything is changed.
     * Who triggers the reset from outside needs neither.
     */
    byTimer = TtWindResetByTimer(ctx);
    if (!byTimer && !byOthers) {
        if (ctx->FirmwarePending) {
            status = STATUS_DEVICE_NOT_READY; /* still starting */
            goto out;
        }
        if (ctx->NeedsHwInit ||
            !NT_SUCCESS(TtWindArcFirmwareAnswers(ctx))) {
            status = STATUS_DEVICE_HARDWARE_ERROR;
            goto out;
        }
    }

    sysmemWasVerified = ctx->SysmemVerified;
    status = TtWindResetFence(ctx, fileObject);
    if (!NT_SUCCESS(status)) {
        goto out;
    }
    ctx->ResetByOthers = byOthers;

    /*
     * ARM. NOTHING that touches the card may follow a trigger that was
     * sent: no sleep, no poll, no MMIO - the chip will drop off the bus
     * any moment now.
     */
    if (byOthers) {
        /* The caller goes on from here (a Galaxy: its board controller). */
    } else if (byTimer) {
        /*
         * The interface-timer config writes (pcie.c:133-138). Written
         * blind like tt-kmd does - there is no meaningful failure check,
         * and POST_RESET's marker test detects a trigger that never took.
         */
        dword = TTWIND_BH_IFC_TIMER_TARGET;
        (VOID)TtWindCfgWrite(ctx, TTWIND_BH_IFC_TIMER_TARGET_OFF, &dword,
                             sizeof(dword));
        dword = TTWIND_BH_IFC_TIMER_EN | TTWIND_BH_IFC_FORCE_PENDING;
        (VOID)TtWindCfgWrite(ctx, TTWIND_BH_IFC_TIMER_CONTROL_OFF, &dword,
                             sizeof(dword));
    } else if (!NT_SUCCESS(TtWindArcTriggerReset(ctx))) {
        /*
         * The message did not get into the queue, so no reset is coming.
         * Take the marker and the restriction back.
         */
        if (TtWindCfgRead(ctx, TTWIND_PCI_CFG_COMMAND, &command,
                          sizeof(command))) {
            command = (UINT16)(command & ~TTWIND_PCI_CMD_PARITY);
            (VOID)TtWindCfgWrite(ctx, TTWIND_PCI_CFG_COMMAND, &command,
                                 sizeof(command));
        }
        ctx->NeedsHwInit = FALSE;
        ctx->SysmemVerified = sysmemWasVerified;
        TtWindUpdateTlbGate(ctx);
        status = STATUS_IO_DEVICE_ERROR;
        goto out;
    }

    KdPrint(("ttwind: reset armed (generation %I64u); poll POST_RESET\n",
             ctx->ResetGeneration));
    status = STATUS_SUCCESS;

out:
    WdfWaitLockRelease(ctx->ArcLock);

    if (NT_SUCCESS(status)) {
        /*
         * A p100 can be reset while its firmware is still starting, and
         * then the timer still waits for it. From here on that is the
         * job of POST_RESET alone. A callback that is under way finds
         * FirmwarePending cleared and leaves the card alone.
         */
        (VOID)WdfTimerStop(ctx->FirmwareTimer, TRUE);
    }
    return status;
}

/*
 * Handler for IOCTL_TTWIND_POST_RESET - the recovery half.
 *
 * Idempotent and retryable; user mode polls it (~100 ms period) after
 * RESET_DEVICE until it stops answering "not back yet". It answers at
 * once until the card is back on the bus, and then waits for the
 * firmware, up to TTWIND_ARC_BOOT_TIMEOUT_MS.
 *
 *   PROBE      config vendor ID; not back -> DOES_NOT_EXIST (retry)
 *      |
 *   MARKER     COMMAND parity bit still set -> the reset has not
 *      |       happened yet (or never will): stay restricted, return
 *      |       DEVICE_BUSY ("reset pending" - retry). The caller owns
 *      |       the "ignored the trigger" diagnosis, made only after
 *      |       its whole budget expires with the marker still set.
 *      |
 *   RESTORE    full config restore (BARs, MSI, PCIe DevCtl incl.
 *      |       MaxPayload/MaxReadRequest - the MaxReadRequest re-init
 *      |       comes with the restore; COMMAND last), then re-save the
 *      |       restored config for the next reset
 *      |          \- failure -> DATA_ERROR, still restricted (retry)
 *      |
 *   MMIO GATE  ONE bounded BAR0 register write+readback
 *      |       (TtWindKernelTlbSanityCheck) - the FIRST MMIO touch
 *      |       since the arm; the link is confirmed up at the config
 *      |       level so the read completes (worst case all-1s), and
 *      |       an unusable link fails cleanly here instead of being
 *      |       discovered by the ARC path mid-message.
 *      |          \- failure -> IO_DEVICE_ERROR, still restricted
 *      |
 *   START      from here on the same as after power-on: wait for the
 *              firmware, raise the power, arm sysmem (arc.c
 *              TtWindArcBringUp). A firmware that does not come up or
 *              refuses a message is logged, not returned (tt-kmd logs
 *              and continues likewise; diagnose via ARC_STATUS). A hung
 *              NOC restricts the device again -> IO_DEVICE_ERROR.
 */
NTSTATUS
TtWindIoctlPostReset(
    _In_ WDFDEVICE Device,
    _In_ WDFREQUEST Request
    )
{
    PTTWIND_DEVICE_CONTEXT ctx = TtWindGetDeviceContext(Device);
    TTWIND_POST_RESET_IN *in;
    BOOLEAN restored = FALSE;
    NTSTATUS status;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in),
                                           (PVOID *)&in, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    if ((in->Flags & ~TTWIND_POST_RESET_CANCEL) != 0 || in->Reserved != 0) {
        return STATUS_INVALID_PARAMETER;
    }

    if (!ctx->BusIfValid || ctx->BarCount == 0) {
        return STATUS_DEVICE_NOT_READY;
    }

    WdfWaitLockAcquire(ctx->ArcLock, NULL);

    if (ctx->FirmwarePending) {
        /* The timer is waiting for the firmware already. */
        status = STATUS_DEVICE_NOT_READY;
        goto out;
    }
    if (!ctx->NeedsHwInit) {
        /*
         * Nothing pending (or already recovered): idempotent success. A
         * card that has stopped answering needs RESET_DEVICE first.
         */
        status = ctx->CardFailed ? STATUS_IO_DEVICE_ERROR : STATUS_SUCCESS;
        goto out;
    }

    if (ctx->TlbRegs == NULL || ctx->KernelTlb == NULL ||
        !ctx->SavedConfigValid) {
        status = STATUS_DEVICE_NOT_READY;
        goto out;
    }

    /* PROBE, MARKER, RESTORE. */
    status = TtWindResetReturn(ctx, (in->Flags & TTWIND_POST_RESET_CANCEL) != 0);
    if (!NT_SUCCESS(status)) {
        goto out;
    }

    /*
     * MMIO GATE: the first MMIO touch since the arm - one bounded BAR0
     * TLB-register write+readback. Only after this passes is any other
     * MMIO (kernel TLB reprogramming, ARC traffic) allowed again.
     */
    status = TtWindKernelTlbSanityCheck(ctx);
    if (!NT_SUCCESS(status)) {
        KdPrint(("ttwind: post-reset MMIO sanity readback failed; still "
                 "restricted - retry POST_RESET or re-arm RESET_DEVICE\n"));
        status = STATUS_IO_DEVICE_ERROR;
        goto out;
    }

    /*
     * START: MMIO proved out end to end. The kernel mappings (TlbRegs,
     * KernelTlb) map BAR0, whose address was just restored, so they are
     * valid again; the TLB window registers themselves reset, but every
     * kernel NOC access reprograms the kernel window, and user windows
     * hold no mappings (reclaimed at arm, mappings refused since).
     */
    KdPrint(("ttwind: the card is back after its reset; waiting for the "
             "firmware\n"));
    TtWindArcExpectFirmware(ctx);
    restored = TRUE;
    status = STATUS_SUCCESS;

out:
    WdfWaitLockRelease(ctx->ArcLock);

    if (!restored) {
        return status;
    }

    while (!TtWindArcBringUp(Device)) {
        if (WdfRequestIsCanceled(Request)) {
            /* Nobody waits here any more; the timer takes over. */
            (VOID)WdfTimerStart(ctx->FirmwareTimer,
                                WDF_REL_TIMEOUT_IN_MS(
                                    TTWIND_ARC_BOOT_POLL_MS));
            return STATUS_CANCELLED;
        }
        TtWindResetStallMs(TTWIND_ARC_BOOT_POLL_MS);
    }

    WdfWaitLockAcquire(ctx->ArcLock, NULL);
    if (ctx->NeedsHwInit) {
        status = STATUS_IO_DEVICE_ERROR;  /* hung: restricted again */
    } else if (ctx->FirmwarePending) {
        status = STATUS_DEVICE_NOT_READY; /* cut short by SelfManagedIoSuspend */
    }
    WdfWaitLockRelease(ctx->ArcLock);

    return status;
}
