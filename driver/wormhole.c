/* SPDX-License-Identifier: Apache-2.0 */
/*
 * wormhole.c - Tenstorrent Wormhole cards: what they say about themselves,
 * and their reset. Nothing else.
 *
 * Programs that calculate need far more of the driver, and this fork has
 * that for Blackhole only. So a Wormhole card gets a device interface of its
 * own (GUID_DEVINTERFACE_TTWIND_WORMHOLE), which only tt-smi looks for, and
 * none of the code for Blackhole runs for it: no TLB windows, no view of the
 * card for programs, no access of the card to the memory of the PC. The
 * driver changes nothing on the card unless a program asks for a reset.
 *
 * NOT TRIED ON A REAL CARD. No Wormhole card was at hand. The code follows
 * the documents named below, and tests\board-sim runs it against a model of
 * the card that was written from the same documents.
 *
 * Where the card is touched, all through BAR0 (tt-isa-documentation,
 * WormholeB0/PCIExpressTile/Host-to-device TLBs, and ARCTile/README.md):
 *
 *   0x1FE80000  512 KiB  the ARC's own memory (CSM), ARC address 0x10000000:
 *                        read only, and only the telemetry table
 *   0x1FF30000    4 KiB  the ARC's reset unit (ARCTile/ResetUnit.md): the
 *                        registers named below, all of them safe to read
 *
 * Telemetry (ARCTile/Telemetry.md): the same table as on Blackhole, from
 * firmware 18.4 on. Older firmware only has an array without tags, whose
 * layout changed from version to version; it is not read.
 *
 * Reset: the firmware's message TRIGGER_RESET after ARC_STATE3, as tt-umd
 * sends them (Apache-2.0; src/warm_reset.cpp, warm_reset_wormhole_legacy, and
 * src/tt_device/firmware/wormhole_device_firmware.cpp). Before and after it
 * come the same steps as on a p150 (reset.c), for the same reasons: from the
 * moment the card can leave the bus until its config space is back, no
 * access to a BAR.
 */

#include "ttwind.h"

#ifdef ALLOC_PRAGMA
#pragma alloc_text(PAGE, TtWindWormholeDeviceAdd)
#endif

#define TTWIND_WH_CSM_BAR0       0x1FE80000u
#define TTWIND_WH_CSM_LEN        0x80000u
#define TTWIND_WH_CSM_ARC        0x10000000u /* what the ARC calls it */
#define TTWIND_WH_RESET_BAR0     0x1FF30000u
#define TTWIND_WH_RESET_LEN      0x1000u

/* Registers of the reset unit. */
#define TTWIND_WH_POST_CODE      0x060u /* SCRATCH[0]                       */
#define TTWIND_WH_MSG_ARGUMENT   0x06Cu /* SCRATCH[3]                       */
#define TTWIND_WH_MSG_STATUS     0x074u /* SCRATCH[5]                       */
#define TTWIND_WH_REFCLK_LOW     0x0E0u /* counts at 27 MHz                 */
#define TTWIND_WH_MISC_CNTL      0x100u /* ARC_MISC_CNTL                    */
#define TTWIND_WH_TELEMETRY_TAGS 0x1D0u /* NOC_NODEID_X_0, where the        */
#define TTWIND_WH_TELEMETRY_DATA 0x1D4u /* firmware leaves the two addresses */

#define TTWIND_WH_MISC_IRQ       0x10000u /* bit 16: look at the message    */
#define TTWIND_WH_MSG_PREFIX     0xAA00u
#define TTWIND_WH_MSG_NO_ARGS    0xFFFFFFFFu
#define TTWIND_WH_ARC_STATE3     0xA3u
#define TTWIND_WH_TRIGGER_RESET  0x56u
#define TTWIND_WH_IRQ_TAKEN_MS   5u
#define TTWIND_WH_ANSWER_MS      1000u

#define TTWIND_WH_TELEMETRY_MAX  256u /* entries; the firmware has under 100 */

static VOID
TtWindWhWaitMs(
    _In_ ULONG Milliseconds
    )
{
    LARGE_INTEGER interval;

    interval.QuadPart = -((LONGLONG)Milliseconds * 10000); /* 100 ns */
    KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

/* A register of the reset unit. Caller holds ArcLock, as for all below. */
static UINT32
TtWindWhRead(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_ UINT32 Offset
    )
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Ctx->WormholeReset + Offset));
}

static VOID
TtWindWhWrite(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_ UINT32 Offset,
    _In_ UINT32 Value
    )
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->WormholeReset + Offset), Value);
}

/*
 * May the driver read the card now? A look at config space first: a card
 * that has left the bus must not be read through a BAR (reset.c).
 */
static NTSTATUS
TtWindWhUsable(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx
    )
{
    if (Ctx->NeedsHwInit || Ctx->CardFailed) {
        return STATUS_REINITIALIZATION_NEEDED;
    }
    if (Ctx->Stopping || Ctx->WormholeCsm == NULL ||
        Ctx->WormholeReset == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }
    return TtWindDevicePresent(Ctx) ? STATUS_SUCCESS
                                    : STATUS_DEVICE_DOES_NOT_EXIST;
}

/*
 * The card gave all ones where that cannot be an answer. Each further read
 * could take the PC with it, so there is none until the driver starts anew.
 */
static NTSTATUS
TtWindWhFailed(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx
    )
{
    KdPrint(("ttwind: the Wormhole card has stopped answering\n"));
    Ctx->CardFailed = TRUE;
    return STATUS_REINITIALIZATION_NEEDED;
}

/*
 * Is the firmware ready for a message? What SCRATCH[5] and the post code
 * then say is from tt-umd, WormholeDeviceFirmware::wait_firmware_ready.
 */
static NTSTATUS
TtWindWhFirmwareReady(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx
    )
{
    const UINT32 status = TtWindWhRead(Ctx, TTWIND_WH_MSG_STATUS);
    UINT32 post;

    if (status == 0xFFFFFFFFu) {
        return TtWindWhFailed(Ctx);
    }
    if (status == 0) {
        /* No message since the start: the post code tells. */
        post = TtWindWhRead(Ctx, TTWIND_WH_POST_CODE);
        return post == 0xC0DE0001u ||
                       (post >= 0xC0DE003Fu && post <= 0xC0DE007Fu)
                   ? STATUS_SUCCESS
                   : STATUS_DEVICE_NOT_READY;
    }
    if (status == 0xDEADC0DEu ||               /* the firmware has crashed  */
        (status & 0xFFFFFF00u) == 0xAA00u ||   /* a message waits           */
        (status & 0xFF00FFFFu) == 0xAA000000u || /* one is at work          */
        status == 0x60u || status == 0x55u ||  /* still starting            */
        (status & 0xFFFFu) == 0) {
        return STATUS_DEVICE_NOT_READY;
    }
    return STATUS_SUCCESS;
}

/*
 * Has the firmware taken the last message? It then clears the bit that
 * called it. Changes nothing, so a reset can ask this in time.
 */
static NTSTATUS
TtWindWhListens(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _Out_ UINT32 *Misc
    )
{
    const UINT64 start = KeQueryInterruptTime();

    for (;;) {
        *Misc = TtWindWhRead(Ctx, TTWIND_WH_MISC_CNTL);
        if (*Misc == 0xFFFFFFFFu) {
            return TtWindWhFailed(Ctx);
        }
        if ((*Misc & TTWIND_WH_MISC_IRQ) == 0) {
            return STATUS_SUCCESS;
        }
        if (KeQueryInterruptTime() - start >
            TTWIND_WH_IRQ_TAKEN_MS * 10000ull) {
            return STATUS_DEVICE_HARDWARE_ERROR;
        }
        KeStallExecutionProcessor(10);
    }
}

/*
 * Give the firmware a message. Misc is what TtWindWhListens has read. There
 * is no read in here, because after TRIGGER_RESET the card can be gone at any
 * time.
 */
static VOID
TtWindWhPost(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_ UINT32 Code,
    _In_ UINT32 Misc
    )
{
    TtWindWhWrite(Ctx, TTWIND_WH_MSG_ARGUMENT, TTWIND_WH_MSG_NO_ARGS);
    TtWindWhWrite(Ctx, TTWIND_WH_MSG_STATUS, TTWIND_WH_MSG_PREFIX | Code);
    TtWindWhWrite(Ctx, TTWIND_WH_MISC_CNTL, Misc | TTWIND_WH_MISC_IRQ);
}

/*
 * ... and wait until it is done with it: the code without the prefix, and
 * what came of it in the upper half, which tt-umd does not look at either.
 */
static NTSTATUS
TtWindWhAnswer(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_ UINT32 Code
    )
{
    const UINT64 start = KeQueryInterruptTime();
    UINT32 status;

    for (;;) {
        status = TtWindWhRead(Ctx, TTWIND_WH_MSG_STATUS);
        if ((status & 0xFFFFu) == Code) {
            return STATUS_SUCCESS;
        }
        if (status == 0xFFFFFFFFu) { /* a hung card, or an unknown message */
            return STATUS_DEVICE_HARDWARE_ERROR;
        }
        if (KeQueryInterruptTime() - start > TTWIND_WH_ANSWER_MS * 10000ull) {
            return STATUS_DEVICE_HARDWARE_ERROR;
        }
        TtWindWhWaitMs(1);
    }
}

/* Is [Address, Address + Bytes) in the ARC's memory, on a word boundary? */
static BOOLEAN
TtWindWhInCsm(
    _In_ UINT32 Address,
    _In_ UINT32 Bytes
    )
{
    return (Address & 3) == 0 && Address >= TTWIND_WH_CSM_ARC &&
           Bytes <= TTWIND_WH_CSM_LEN &&
           Address - TTWIND_WH_CSM_ARC <= TTWIND_WH_CSM_LEN - Bytes;
}

static UINT32
TtWindWhCsmRead(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_ UINT32 Address
    )
{
    return READ_REGISTER_ULONG(
        (volatile ULONG *)(Ctx->WormholeCsm + (Address - TTWIND_WH_CSM_ARC)));
}

/*
 * Read the telemetry table into List. STATUS_NOT_SUPPORTED means that the
 * firmware is from before 18.4 and has none.
 */
static NTSTATUS
TtWindWhTelemetry(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _Out_ TTWIND_TELEMETRY_LIST_OUT *List
    )
{
    UINT32 tags, data, count, entry, i;
    NTSTATUS status;

    RtlZeroMemory(List, sizeof(*List));

    status = TtWindWhUsable(Ctx);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    tags = TtWindWhRead(Ctx, TTWIND_WH_TELEMETRY_TAGS);
    if (tags == 0xFFFFFFFFu) {
        return TtWindWhFailed(Ctx);
    }
    data = TtWindWhRead(Ctx, TTWIND_WH_TELEMETRY_DATA);
    if (tags == 0 || data == 0) {
        status = TtWindWhFirmwareReady(Ctx);
        return NT_SUCCESS(status) ? STATUS_NOT_SUPPORTED : status;
    }
    if (!TtWindWhInCsm(tags, 8)) {
        return STATUS_DEVICE_DATA_ERROR;
    }

    count = TtWindWhCsmRead(Ctx, tags + 4);
    if (count == 0xFFFFFFFFu) {
        return TtWindWhFailed(Ctx);
    }
    if (count > TTWIND_WH_TELEMETRY_MAX ||
        !TtWindWhInCsm(tags, 8 + count * 4)) {
        return STATUS_DEVICE_DATA_ERROR;
    }

    for (i = 0; i < count; i++) {
        entry = TtWindWhCsmRead(Ctx, tags + 8 + i * 4); /* tag, index << 16 */
        if (entry == 0xFFFFFFFFu) {
            return TtWindWhFailed(Ctx);
        }
        if (!TtWindWhInCsm(data, ((entry >> 16) + 1) * 4)) {
            return STATUS_DEVICE_DATA_ERROR;
        }
        List->Entries[i].Tag = entry & 0xFFFF;
        List->Entries[i].Value = TtWindWhCsmRead(Ctx, data + (entry >> 16) * 4);
    }
    List->Count = count;
    return STATUS_SUCCESS;
}

/* Handler for IOCTL_TTWIND_TELEMETRY_LIST. */
static NTSTATUS
TtWindWhIoctlTelemetryList(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_ WDFREQUEST Request,
    _Out_ size_t *BytesWritten
    )
{
    TTWIND_TELEMETRY_LIST_OUT *out;
    NTSTATUS status;

    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                            (PVOID *)&out, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WdfWaitLockAcquire(Ctx->ArcLock, NULL);
    status = TtWindWhTelemetry(Ctx, out);
    WdfWaitLockRelease(Ctx->ArcLock);

    if (NT_SUCCESS(status)) {
        *BytesWritten = sizeof(*out);
    }
    return status;
}

/*
 * Handler for IOCTL_TTWIND_TELEMETRY: the tags below 64, and who has the
 * card open. There is no state of rest.
 */
static NTSTATUS
TtWindWhIoctlTelemetry(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_ WDFREQUEST Request,
    _Out_ size_t *BytesWritten
    )
{
    TTWIND_TELEMETRY_LIST_OUT *list;
    TTWIND_TELEMETRY_OUT *out;
    NTSTATUS status;
    UINT32 i;

    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                            (PVOID *)&out, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    /* 2 KiB: more than a kernel stack should carry. */
    list = (TTWIND_TELEMETRY_LIST_OUT *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*list), TTWIND_POOL_TAG);
    if (list == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(out, sizeof(*out));
    WdfWaitLockAcquire(Ctx->ArcLock, NULL);
    status = TtWindWhTelemetry(Ctx, list);
    TtWindListProcesses(Ctx, out);
    WdfWaitLockRelease(Ctx->ArcLock);

    if (NT_SUCCESS(status)) {
        for (i = 0; i < list->Count; i++) {
            const UINT32 tag = list->Entries[i].Tag;

            if (tag < TTWIND_TELEMETRY_TAGS) {
                out->Values[tag] = list->Entries[i].Value;
                out->Valid |= 1ull << tag;
            }
        }
        *BytesWritten = sizeof(*out);
    }
    ExFreePoolWithTag(list, TTWIND_POOL_TAG);
    return status;
}

/*
 * Handler for IOCTL_TTWIND_RESET_DEVICE; the steps are those of
 * TtWindIoctlResetDevice (reset.c). An n300 has a second chip behind the
 * first one, without a driver of its own, and the message restarts both.
 */
static NTSTATUS
TtWindWhIoctlReset(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_ WDFREQUEST Request
    )
{
    WDFFILEOBJECT fileObject = WdfRequestGetFileObject(Request);
    TTWIND_RESET_DEVICE_IN *in;
    BOOLEAN byOthers;
    UINT32 misc = 0;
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

    WdfWaitLockAcquire(Ctx->ArcLock, NULL);

    if (!TtWindDevicePresent(Ctx)) {
        status = STATUS_DEVICE_DOES_NOT_EXIST;
        goto out;
    }

    if (!byOthers) {
        /* The firmware has to do it: is it there? Nothing is changed yet. */
        status = TtWindWhUsable(Ctx);
        if (NT_SUCCESS(status)) {
            status = TtWindWhFirmwareReady(Ctx);
        }
        if (NT_SUCCESS(status)) {
            status = TtWindWhListens(Ctx, &misc);
        }
        if (NT_SUCCESS(status)) {
            TtWindWhPost(Ctx, TTWIND_WH_ARC_STATE3, misc);
            status = TtWindWhAnswer(Ctx, TTWIND_WH_ARC_STATE3);
        }
        if (NT_SUCCESS(status)) {
            TtWindWhWaitMs(30); /* as tt-umd does */
            status = TtWindWhListens(Ctx, &misc);
        }
        if (!NT_SUCCESS(status)) {
            status = STATUS_DEVICE_HARDWARE_ERROR;
            goto out;
        }
    }

    status = TtWindResetFence(Ctx, fileObject);
    if (!NT_SUCCESS(status)) {
        goto out;
    }
    Ctx->ResetByOthers = byOthers;

    if (!byOthers) {
        /* The last access to the card until POST_RESET. */
        TtWindWhPost(Ctx, TTWIND_WH_TRIGGER_RESET, misc);
    }
    KdPrint(("ttwind: Wormhole reset armed; poll POST_RESET\n"));

out:
    WdfWaitLockRelease(Ctx->ArcLock);
    return status;
}

/*
 * Handler for IOCTL_TTWIND_POST_RESET; the steps are those of
 * TtWindIoctlPostReset (reset.c).
 */
static NTSTATUS
TtWindWhIoctlPostReset(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_ WDFREQUEST Request
    )
{
    TTWIND_POST_RESET_IN *in;
    UINT64 start;
    NTSTATUS status;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in),
                                           (PVOID *)&in, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    if ((in->Flags & ~TTWIND_POST_RESET_CANCEL) != 0 || in->Reserved != 0) {
        return STATUS_INVALID_PARAMETER;
    }

    WdfWaitLockAcquire(Ctx->ArcLock, NULL);
    if (!Ctx->NeedsHwInit) {
        status = Ctx->CardFailed ? STATUS_IO_DEVICE_ERROR : STATUS_SUCCESS;
        goto out;
    }
    if (Ctx->WormholeReset == NULL) {
        status = STATUS_DEVICE_NOT_READY;
        goto out;
    }

    status = TtWindResetReturn(
        Ctx, (in->Flags & TTWIND_POST_RESET_CANCEL) != 0);
    if (!NT_SUCCESS(status)) {
        goto out;
    }

    /* The first look at the card itself: a counter that always runs. */
    if (TtWindWhRead(Ctx, TTWIND_WH_REFCLK_LOW) == 0xFFFFFFFFu) {
        status = STATUS_IO_DEVICE_ERROR;
        goto out;
    }
    Ctx->NeedsHwInit = FALSE;
    Ctx->CardFailed = FALSE;
    WdfWaitLockRelease(Ctx->ArcLock);

    /* As after power-on; a firmware that does not come is not an error. */
    start = KeQueryInterruptTime();
    for (;;) {
        WdfWaitLockAcquire(Ctx->ArcLock, NULL);
        status = TtWindWhUsable(Ctx);
        if (NT_SUCCESS(status)) {
            status = TtWindWhFirmwareReady(Ctx);
        }
        if (status != STATUS_DEVICE_NOT_READY || Ctx->Stopping) {
            break;
        }
        WdfWaitLockRelease(Ctx->ArcLock);
        if (KeQueryInterruptTime() - start >
            TTWIND_ARC_BOOT_TIMEOUT_MS * 10000ull) {
            return STATUS_SUCCESS;
        }
        if (WdfRequestIsCanceled(Request)) {
            return STATUS_CANCELLED;
        }
        TtWindWhWaitMs(TTWIND_ARC_BOOT_POLL_MS);
    }

out:
    WdfWaitLockRelease(Ctx->ArcLock);
    return status;
}

/* All requests; one at a time, like for Blackhole (queue.c). */
static VOID
TtWindWhEvtIoDeviceControl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode
    )
{
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PTTWIND_DEVICE_CONTEXT ctx = TtWindGetDeviceContext(device);
    WDFFILEOBJECT fileObject = WdfRequestGetFileObject(Request);
    size_t bytesWritten = 0;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    if (fileObject != NULL &&
        TtWindGetFileContext(fileObject)->ResetGeneration !=
            ctx->ResetGeneration) {
        WdfRequestComplete(Request, STATUS_DEVICE_REMOVED);
        return;
    }
    if (fileObject != NULL && TtWindGetFileContext(fileObject)->Monitor &&
        !TtWindIoctlOnlyWatches(IoControlCode)) {
        WdfRequestComplete(Request, STATUS_ACCESS_DENIED);
        return;
    }

    switch (IoControlCode) {
    case IOCTL_TTWIND_GET_DEVICE_INFO:
        status = TtWindGetDeviceInfo(device, Request, &bytesWritten);
        break;

    case IOCTL_TTWIND_LINK_STATUS:
        status = TtWindIoctlLinkStatus(device, Request, &bytesWritten);
        break;

    case IOCTL_TTWIND_TELEMETRY:
        status = TtWindWhIoctlTelemetry(ctx, Request, &bytesWritten);
        break;

    case IOCTL_TTWIND_TELEMETRY_LIST:
        status = TtWindWhIoctlTelemetryList(ctx, Request, &bytesWritten);
        break;

    case IOCTL_TTWIND_RESET_DEVICE:
        status = TtWindWhIoctlReset(ctx, Request);
        break;

    case IOCTL_TTWIND_POST_RESET:
        status = TtWindWhIoctlPostReset(ctx, Request);
        break;

    default:
        status = STATUS_NOT_SUPPORTED;
        break;
    }

    WdfRequestCompleteWithInformation(Request, status, bytesWritten);
}

/* A handle: who opened it, and from which side of the last reset it is. */
static VOID
TtWindWhEvtFileCreate(
    _In_ WDFDEVICE Device,
    _In_ WDFREQUEST Request,
    _In_ WDFFILEOBJECT FileObject
    )
{
    PTTWIND_DEVICE_CONTEXT ctx = TtWindGetDeviceContext(Device);
    PTTWIND_FILE_CONTEXT file = TtWindGetFileContext(FileObject);

    TtWindDescribeHandle(FileObject, Request);

    WdfWaitLockAcquire(ctx->ArcLock, NULL);
    file->ResetGeneration = ctx->ResetGeneration;
    if (!file->Monitor) {
        file->Listed = TRUE;
        InsertTailList(&ctx->OpenHandles, &file->OpenEntry);
    }
    WdfWaitLockRelease(ctx->ArcLock);

    WdfRequestComplete(Request, STATUS_SUCCESS);
}

static VOID
TtWindWhEvtFileClose(
    _In_ WDFFILEOBJECT FileObject
    )
{
    PTTWIND_DEVICE_CONTEXT ctx =
        TtWindGetDeviceContext(WdfFileObjectGetDevice(FileObject));
    PTTWIND_FILE_CONTEXT file = TtWindGetFileContext(FileObject);

    WdfWaitLockAcquire(ctx->ArcLock, NULL);
    if (file->Listed) {
        RemoveEntryList(&file->OpenEntry);
        file->Listed = FALSE;
    }
    WdfWaitLockRelease(ctx->ArcLock);
}

/* Map one of the two places in BAR0 that the driver looks at. */
static PUCHAR
TtWindWhMap(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_ UINT32 Offset,
    _In_ UINT32 Length
    )
{
    PHYSICAL_ADDRESS address;

    address.QuadPart = Ctx->Bars[0].Phys.QuadPart + Offset;
    return (PUCHAR)MmMapIoSpaceEx(address, Length,
                                  PAGE_READWRITE | PAGE_NOCACHE);
}

static VOID
TtWindWhUnmap(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx
    )
{
    if (Ctx->WormholeCsm != NULL) {
        MmUnmapIoSpace(Ctx->WormholeCsm, TTWIND_WH_CSM_LEN);
        Ctx->WormholeCsm = NULL;
    }
    if (Ctx->WormholeReset != NULL) {
        MmUnmapIoSpace(Ctx->WormholeReset, TTWIND_WH_RESET_LEN);
        Ctx->WormholeReset = NULL;
    }
}

static NTSTATUS
TtWindWhEvtPrepareHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesRaw,
    _In_ WDFCMRESLIST ResourcesTranslated
    )
{
    PTTWIND_DEVICE_CONTEXT ctx = TtWindGetDeviceContext(Device);
    NTSTATUS status;

    ctx->NeedsHwInit = FALSE;
    ctx->CardFailed = FALSE;
    ctx->ResetByOthers = FALSE;

    status = TtWindReadPciIdentity(Device, ctx);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    TtWindRecordBars(ctx, ResourcesRaw, ResourcesTranslated);

    if (ctx->DeviceId != TTWIND_WORMHOLE_DEVICE_ID ||
        ctx->Bars[0].Size < (UINT64)TTWIND_WH_RESET_BAR0 + TTWIND_WH_RESET_LEN) {
        KdPrint(("ttwind: not a Wormhole card, or its BAR0 is too small\n"));
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    ctx->WormholeCsm = TtWindWhMap(ctx, TTWIND_WH_CSM_BAR0, TTWIND_WH_CSM_LEN);
    ctx->WormholeReset =
        TtWindWhMap(ctx, TTWIND_WH_RESET_BAR0, TTWIND_WH_RESET_LEN);
    if (ctx->WormholeCsm == NULL || ctx->WormholeReset == NULL) {
        TtWindWhUnmap(ctx);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
TtWindWhEvtReleaseHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesTranslated
    )
{
    PTTWIND_DEVICE_CONTEXT ctx = TtWindGetDeviceContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);

    WdfWaitLockAcquire(ctx->ArcLock, NULL);
    TtWindWhUnmap(ctx);
    WdfWaitLockRelease(ctx->ArcLock);

    if (ctx->BusIfValid) {
        ctx->BusIf.InterfaceDereference(ctx->BusIf.Context);
        ctx->BusIfValid = FALSE;
    }
    ctx->BarCount = 0;
    RtlZeroMemory(ctx->Bars, sizeof(ctx->Bars));
    return STATUS_SUCCESS;
}

/*
 * The card has power. It gets no access to the memory of the PC, because
 * nothing here gives it an address there. A card in the middle of a reset
 * keeps its marker, which is in the same register.
 */
static NTSTATUS
TtWindWhEvtD0Entry(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE PreviousState
    )
{
    PTTWIND_DEVICE_CONTEXT ctx = TtWindGetDeviceContext(Device);

    UNREFERENCED_PARAMETER(PreviousState);

    WdfWaitLockAcquire(ctx->ArcLock, NULL);
    TtWindPciBusMaster(ctx, FALSE);
    ctx->Stopping = FALSE;
    if (!ctx->NeedsHwInit) {
        ctx->CardFailed = FALSE;
        ctx->SavedConfigValid =
            TtWindDevicePresent(ctx) &&
            TtWindCfgRead(ctx, 0, ctx->SavedConfig, sizeof(ctx->SavedConfig));
    }
    WdfWaitLockRelease(ctx->ArcLock);
    return STATUS_SUCCESS;
}

/* Nothing to start: the framework wants this one beside the next. */
static NTSTATUS
TtWindWhEvtIoStart(
    _In_ WDFDEVICE Device
    )
{
    UNREFERENCED_PARAMETER(Device);
    return STATUS_SUCCESS;
}

/* Before the queue stops: ends the wait of a POST_RESET. */
static NTSTATUS
TtWindWhEvtIoSuspend(
    _In_ WDFDEVICE Device
    )
{
    PTTWIND_DEVICE_CONTEXT ctx = TtWindGetDeviceContext(Device);

    WdfWaitLockAcquire(ctx->ArcLock, NULL);
    ctx->Stopping = TRUE;
    WdfWaitLockRelease(ctx->ArcLock);
    return STATUS_SUCCESS;
}

/*
 * TtWindIsWormhole - which card is it? Asked before there is a device, so
 * from the first of the hardware IDs that the PCI driver has made:
 * PCI\VEN_1E52&DEV_401E&SUBSYS_...
 */
BOOLEAN
TtWindIsWormhole(
    _In_ PWDFDEVICE_INIT DeviceInit
    )
{
    WCHAR ids[512];
    ULONG length = 0;

    RtlZeroMemory(ids, sizeof(ids));
    if (!NT_SUCCESS(WdfFdoInitQueryProperty(DeviceInit,
                                            DevicePropertyHardwareID,
                                            sizeof(ids) - sizeof(WCHAR), ids,
                                            &length))) {
        return FALSE; /* PrepareHardware looks at the ID once more */
    }
    return wcsstr(ids, L"DEV_401E") != NULL;
}

/* The part of EvtDeviceAdd for these cards. */
NTSTATUS
TtWindWormholeDeviceAdd(
    _In_ PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnpCallbacks;
    WDF_FILEOBJECT_CONFIG fileConfig;
    WDF_IO_QUEUE_CONFIG queueConfig;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDFDEVICE device;
    NTSTATUS status;

    PAGED_CODE();

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpCallbacks);
    pnpCallbacks.EvtDevicePrepareHardware = TtWindWhEvtPrepareHardware;
    pnpCallbacks.EvtDeviceReleaseHardware = TtWindWhEvtReleaseHardware;
    pnpCallbacks.EvtDeviceD0Entry = TtWindWhEvtD0Entry;
    pnpCallbacks.EvtDeviceSelfManagedIoInit = TtWindWhEvtIoStart;
    pnpCallbacks.EvtDeviceSelfManagedIoRestart = TtWindWhEvtIoStart;
    pnpCallbacks.EvtDeviceSelfManagedIoSuspend = TtWindWhEvtIoSuspend;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnpCallbacks);
    WdfDeviceInitSetIoType(DeviceInit, WdfDeviceIoBuffered);

    WDF_FILEOBJECT_CONFIG_INIT(&fileConfig, TtWindWhEvtFileCreate,
                               TtWindWhEvtFileClose,
                               WDF_NO_EVENT_CALLBACK);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, TTWIND_FILE_CONTEXT);
    WdfDeviceInitSetFileObjectConfig(DeviceInit, &fileConfig, &attributes);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, TTWIND_DEVICE_CONTEXT);
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = TtWindMappingInitDevice(device); /* the locks and lists */
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig,
                                           WdfIoQueueDispatchSequential);
    queueConfig.EvtIoDeviceControl = TtWindWhEvtIoDeviceControl;
    status = WdfIoQueueCreate(device, &queueConfig, WDF_NO_OBJECT_ATTRIBUTES,
                              WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    return WdfDeviceCreateDeviceInterface(
        device, &GUID_DEVINTERFACE_TTWIND_WORMHOLE, NULL);
}
