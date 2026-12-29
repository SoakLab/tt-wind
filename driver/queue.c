/* SPDX-License-Identifier: Apache-2.0 */
/*
 * queue.c - I/O queue and IOCTL dispatch for tt-wind.
 *
 * Changed in the p150 fork, 2026-12-25 and 2026-12-26; the git history says what.
 *
 * A single sequential default queue handles IOCTL_TTWIND_* requests.
 * Sequential dispatch keeps the handlers trivially race-free, which is
 * plenty for the low-rate control-plane traffic this interface carries
 * (bulk data moves through user-mapped BARs, never through IOCTLs).
 *
 * The one exception is CONFIGURE_TLB. A program that works on many cores
 * aims its window anew for nearly every access, so this ioctl is part of
 * the data path. TtWindEvtIoInCallerContext handles it right on the
 * caller's thread. It then costs no trip through the queue, and it never
 * waits behind a request that takes long (a firmware message, a reset, a
 * mapping of the sysmem buffer in some other program).
 *
 * Changed in the p150 fork, 2026-12-26: that direct path, the state in
 * which the driver still waits for the firmware, LINK_STATUS, TELEMETRY,
 * TELEMETRY_LIST, TRAFFIC,
 * SET_USE and GET_USE, and the handles that only watch.
 */

#include "ttwind.h"

#ifdef ALLOC_PRAGMA
#pragma alloc_text(PAGE, TtWindQueueInitialize)
#endif

/*
 * TtWindQueueInitialize - create the default I/O queue.
 *
 * Only DeviceControl is handled; create/close are managed by the
 * framework defaults and read/write are not part of the interface (the
 * Linux driver rejects them likewise).
 */
NTSTATUS
TtWindQueueInitialize(
    _In_ WDFDEVICE Device
    )
{
    WDF_IO_QUEUE_CONFIG queueConfig;
    NTSTATUS status;

    PAGED_CODE();

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig,
                                           WdfIoQueueDispatchSequential);
    queueConfig.EvtIoDeviceControl = TtWindEvtIoDeviceControl;

    status = WdfIoQueueCreate(Device,
                              &queueConfig,
                              WDF_NO_OBJECT_ATTRIBUTES,
                              WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) {
        KdPrint(("ttwind: WdfIoQueueCreate failed 0x%08X\n", status));
    }

    return status;
}

/*
 * TtWindEvtIoInCallerContext - first look at every request, on the
 * thread that sent it and before the queue.
 *
 * TtWindConfigureTlbDirect either did the whole job or touched nothing.
 * In the second case, and for every other request, the queue and its
 * dispatcher below decide, and also find the right error code.
 */
VOID
TtWindEvtIoInCallerContext(
    _In_ WDFDEVICE Device,
    _In_ WDFREQUEST Request
    )
{
    WDF_REQUEST_PARAMETERS params;
    NTSTATUS status;

    WDF_REQUEST_PARAMETERS_INIT(&params);
    WdfRequestGetParameters(Request, &params);

    if (params.Type == WdfRequestTypeDeviceControl &&
        params.Parameters.DeviceIoControl.IoControlCode ==
            IOCTL_TTWIND_CONFIGURE_TLB &&
        TtWindConfigureTlbDirect(Device, Request)) {
        WdfRequestComplete(Request, STATUS_SUCCESS);
        return;
    }

    status = WdfDeviceEnqueueRequest(Device, Request);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
    }
}

/*
 * Handler for IOCTL_TTWIND_GET_DEVICE_INFO.
 *
 * Copies the identity and BAR table recorded at PrepareHardware into the
 * caller's buffer. Requires the full output struct; a short buffer is
 * rejected rather than truncated so the wire format can only evolve by
 * versioned extension.
 */
static NTSTATUS
TtWindGetDeviceInfo(
    _In_ WDFDEVICE Device,
    _In_ WDFREQUEST Request,
    _Out_ size_t *BytesWritten
    )
{
    const TTWIND_DEVICE_CONTEXT *ctx = TtWindGetDeviceContext(Device);
    TTWIND_DEVICE_INFO_OUT *out;
    UINT32 i;
    NTSTATUS status;

    *BytesWritten = 0;

    status = WdfRequestRetrieveOutputBuffer(Request,
                                            sizeof(*out),
                                            (PVOID *)&out,
                                            NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    RtlZeroMemory(out, sizeof(*out));

    out->VendorId = ctx->VendorId;
    out->DeviceId = ctx->DeviceId;
    out->SubsystemVendorId = ctx->SubsystemVendorId;
    out->SubsystemId = ctx->SubsystemId;
    out->Bus = ctx->Bus;
    out->Device = ctx->Device;
    out->Function = ctx->Function;
    out->PciDomain = ctx->PciDomain;
    out->BarCount = ctx->BarCount;
    out->Flags = ctx->DmaAdapter != NULL ? TTWIND_DEVICE_CAN_PIN : 0;

    for (i = 0; i < TTWIND_MAX_BARS; i++) {
        out->Bars[i].Phys = (unsigned __int64)ctx->Bars[i].Phys.QuadPart;
        out->Bars[i].Size = ctx->Bars[i].Size;
    }

    *BytesWritten = sizeof(*out);
    return STATUS_SUCCESS;
}

/*
 * The ioctls that are answered while the card cannot be used, because it
 * is in the middle of a reset, hung, or its firmware is still starting.
 * None of them needs the tiles: some only look at what the driver
 * knows or at config space, the status reports leave out the registers,
 * UNMAP_BAR takes away a view of the card and UNPIN_MEMORY a pin
 * (RESET_DEVICE is refused while there is one), and the two reset ioctls
 * are the way out.
 */
static BOOLEAN
TtWindIoctlNeedsNoHardware(
    _In_ ULONG IoControlCode
    )
{
    switch (IoControlCode) {
    case IOCTL_TTWIND_GET_DEVICE_INFO:
    case IOCTL_TTWIND_LINK_STATUS:
    case IOCTL_TTWIND_UNMAP_BAR:
    case IOCTL_TTWIND_UNPIN_MEMORY:
    case IOCTL_TTWIND_QUERY_SYSMEM:
    case IOCTL_TTWIND_ARC_STATUS:
    case IOCTL_TTWIND_SYSMEM_STATUS:
    case IOCTL_TTWIND_RESET_DEVICE:
    case IOCTL_TTWIND_POST_RESET:
    case IOCTL_TTWIND_SET_USE:
    case IOCTL_TTWIND_GET_USE:
    case IOCTL_TTWIND_REPORT_HANG:
        return TRUE;
    default:
        return FALSE;
    }
}

/* What a handle that only watches may ask for (TTWIND_MONITOR_SUFFIX). */
static BOOLEAN
TtWindIoctlOnlyWatches(
    _In_ ULONG IoControlCode
    )
{
    return IoControlCode == IOCTL_TTWIND_GET_DEVICE_INFO ||
           IoControlCode == IOCTL_TTWIND_LINK_STATUS ||
           IoControlCode == IOCTL_TTWIND_TELEMETRY ||
           IoControlCode == IOCTL_TTWIND_TELEMETRY_LIST ||
           IoControlCode == IOCTL_TTWIND_TRAFFIC ||
           IoControlCode == IOCTL_TTWIND_GET_USE;
}

/* Handler for IOCTL_TTWIND_SET_USE: the note stays with the handle. */
static NTSTATUS
TtWindIoctlSetUse(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_ WDFREQUEST Request
    )
{
    WDFFILEOBJECT fileObject = WdfRequestGetFileObject(Request);
    PTTWIND_FILE_CONTEXT file;
    TTWIND_USE *in;
    NTSTATUS status;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in),
                                           (PVOID *)&in, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    if (fileObject == NULL || in->Reserved != 0 || in->BusyPerMille > 1000) {
        return STATUS_INVALID_PARAMETER;
    }

    file = TtWindGetFileContext(fileObject);
    WdfWaitLockAcquire(Ctx->ArcLock, NULL);
    file->MemoryUsed = in->MemoryUsed;
    file->BusyPerMille = in->BusyPerMille;
    file->UseTold = KeQueryInterruptTime();
    WdfWaitLockRelease(Ctx->ArcLock);
    return STATUS_SUCCESS;
}

/*
 * Handler for IOCTL_TTWIND_REPORT_HANG: a program reads the card through
 * its own view, so it is the first to notice that the card has stopped
 * answering. Takes its word for it and does not touch the card: every
 * further read of a hung NOC can take the PC with it.
 */
static NTSTATUS
TtWindIoctlReportHang(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_ WDFREQUEST Request
    )
{
    WDFFILEOBJECT fileObject = WdfRequestGetFileObject(Request);
    TTWIND_REPORT_HANG_IN *in;
    NTSTATUS status;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in),
                                           (PVOID *)&in, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    if (fileObject == NULL || in->Flags != 0 || in->Reserved != 0) {
        return STATUS_INVALID_PARAMETER;
    }

    WdfWaitLockAcquire(Ctx->ArcLock, NULL);
    if (!Ctx->NeedsHwInit && !Ctx->FirmwarePending && !Ctx->Stopping) {
        TtWindCardFailed(Ctx);
        /* It may go on to ask for a reset. */
        TtWindGetFileContext(fileObject)->ResetGeneration =
            Ctx->ResetGeneration;
    }
    WdfWaitLockRelease(Ctx->ArcLock);
    return STATUS_SUCCESS;
}

/* Handler for IOCTL_TTWIND_GET_USE. */
static NTSTATUS
TtWindIoctlGetUse(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_ WDFREQUEST Request,
    _Out_ size_t *BytesWritten
    )
{
    UINT64 now = KeQueryInterruptTime();
    PLIST_ENTRY link;
    TTWIND_USE *out;
    NTSTATUS status;

    *BytesWritten = 0;
    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                            (PVOID *)&out, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    RtlZeroMemory(out, sizeof(*out));

    WdfWaitLockAcquire(Ctx->ArcLock, NULL);
    for (link = Ctx->OpenHandles.Flink; link != &Ctx->OpenHandles;
         link = link->Flink) {
        const TTWIND_FILE_CONTEXT *file =
            CONTAINING_RECORD(link, TTWIND_FILE_CONTEXT, OpenEntry);

        /* A program can tell any number: do not run over. */
        out->MemoryUsed += min(file->MemoryUsed,
                               0xFFFFFFFFFFFFFFFFull - out->MemoryUsed);
        if (now < file->UseTold + TTWIND_USE_FRESH_MS * 10000ull) {
            out->BusyPerMille = min(1000, out->BusyPerMille +
                                              file->BusyPerMille);
        }
    }
    WdfWaitLockRelease(Ctx->ArcLock);

    *BytesWritten = sizeof(*out);
    return STATUS_SUCCESS;
}

/*
 * TtWindEvtIoDeviceControl - IOCTL dispatch.
 */
VOID
TtWindEvtIoDeviceControl(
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
    BOOLEAN restricted;
    BOOLEAN starting;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    /*
     * Reset-generation fence: a handle opened before the most recent
     * armed reset is stale - the reset reclaimed its TLB windows and
     * invalidated its view of the device. Every ioctl from it fails as
     * device-gone; the handle that issued the reset was carried forward
     * to the current generation and passes. The same goes for a handle
     * from before a sleep. Reading the generation without a lock is
     * safe: it is only written by RESET_DEVICE, which runs on this same
     * sequential queue, and while the queue is stopped.
     */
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

    /*
     * Restricted state (armed reset not yet recovered, see reset.c, or
     * a chip that was hung when the driver started, or that has stopped
     * answering since): the device may be
     * off the bus, and on this platform an MMIO read during link-down
     * stalls the machine (incident 2026-08-30). Anything that could
     * touch MMIO or hand out a mapping of it fails BEFORE touching
     * hardware, with a distinct, retryable status. Recovery: poll
     * IOCTL_TTWIND_POST_RESET.
     *
     * While the firmware is still starting, the card must be left alone
     * as well; tt-kmd does not even show the device before that is over.
     * The same goes for a card that did not wake up from its rest.
     */
    WdfWaitLockAcquire(ctx->ArcLock, NULL);
    restricted = ctx->NeedsHwInit || ctx->CardFailed;
    starting = ctx->FirmwarePending || ctx->PowerFailed;
    WdfWaitLockRelease(ctx->ArcLock);

    if ((restricted || starting) &&
        !TtWindIoctlNeedsNoHardware(IoControlCode)) {
        WdfRequestComplete(Request,
                           restricted ? STATUS_REINITIALIZATION_NEEDED
                                      : STATUS_DEVICE_NOT_READY);
        return;
    }

    switch (IoControlCode) {
    case IOCTL_TTWIND_GET_DEVICE_INFO:
        status = TtWindGetDeviceInfo(device, Request, &bytesWritten);
        break;

    case IOCTL_TTWIND_MAP_BAR:
        status = TtWindIoctlMapBar(device, Request, &bytesWritten);
        break;

    case IOCTL_TTWIND_UNMAP_BAR:
        status = TtWindIoctlUnmapBar(device, Request);
        break;

    case IOCTL_TTWIND_ALLOCATE_TLB:
        status = TtWindIoctlAllocateTlb(device, Request, &bytesWritten);
        break;

    case IOCTL_TTWIND_FREE_TLB:
        status = TtWindIoctlFreeTlb(device, Request);
        break;

    case IOCTL_TTWIND_CONFIGURE_TLB:
        status = TtWindIoctlConfigureTlb(device, Request);
        break;

    case IOCTL_TTWIND_MAP_TLB:
        status = TtWindIoctlMapTlb(device, Request, &bytesWritten);
        break;

    case IOCTL_TTWIND_SMC_MSG:
        status = TtWindIoctlSmcMsg(device, Request, &bytesWritten);
        break;

    case IOCTL_TTWIND_SET_POWER_STATE:
        status = TtWindIoctlSetPowerState(device, Request);
        break;

    case IOCTL_TTWIND_RESET_DEVICE:
        status = TtWindIoctlResetDevice(device, Request);
        break;

    case IOCTL_TTWIND_POST_RESET:
        status = TtWindIoctlPostReset(device, Request);
        break;

    case IOCTL_TTWIND_QUERY_SYSMEM:
        status = TtWindIoctlQuerySysmem(device, Request, &bytesWritten);
        break;

    case IOCTL_TTWIND_MAP_SYSMEM:
        status = TtWindIoctlMapSysmem(device, Request, &bytesWritten);
        break;

    case IOCTL_TTWIND_SYSMEM_STATUS:
        status = TtWindIoctlSysmemStatus(device, Request, &bytesWritten);
        break;

    case IOCTL_TTWIND_ARC_STATUS:
        status = TtWindIoctlArcStatus(device, Request, &bytesWritten);
        break;

    case IOCTL_TTWIND_LINK_STATUS:
        status = TtWindIoctlLinkStatus(device, Request, &bytesWritten);
        break;

    case IOCTL_TTWIND_TELEMETRY:
        status = TtWindIoctlTelemetry(device, Request, &bytesWritten);
        break;

    case IOCTL_TTWIND_TELEMETRY_LIST:
        status = TtWindIoctlTelemetryList(device, Request, &bytesWritten);
        break;

    case IOCTL_TTWIND_TRAFFIC:
        status = TtWindIoctlTraffic(device, Request, &bytesWritten);
        break;

    case IOCTL_TTWIND_SET_USE:
        status = TtWindIoctlSetUse(ctx, Request);
        break;

    case IOCTL_TTWIND_GET_USE:
        status = TtWindIoctlGetUse(ctx, Request, &bytesWritten);
        break;

    case IOCTL_TTWIND_REPORT_HANG:
        status = TtWindIoctlReportHang(ctx, Request);
        break;

    case IOCTL_TTWIND_PIN_MEMORY:
        status = TtWindIoctlPinMemory(device, Request, &bytesWritten);
        break;

    case IOCTL_TTWIND_UNPIN_MEMORY:
        status = TtWindIoctlUnpinMemory(device, Request);
        break;

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    WdfRequestCompleteWithInformation(Request, status, bytesWritten);
}
