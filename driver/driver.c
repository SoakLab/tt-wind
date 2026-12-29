/* SPDX-License-Identifier: Apache-2.0 */
/*
 * driver.c - DriverEntry and device creation for tt-wind.
 *
 * Changed in the p150 fork, 2026-12-25 and 2026-12-26; the git history says what.
 *
 * tt-wind is a KMDF PnP function driver for Tenstorrent PCIe accelerators
 * (Blackhole for now). This file wires up the framework driver object and
 * creates the per-device WDFDEVICE with its interface and I/O queue.
 */

#include <initguid.h> /* instantiate GUID_DEVINTERFACE_TTWIND here */
/* ntifs.h first, for IoGetRequestorProcessId. */
#include <ntifs.h>
#include "ttwind.h"

#ifdef ALLOC_PRAGMA
#pragma alloc_text(INIT, DriverEntry)
#pragma alloc_text(PAGE, TtWindEvtDeviceAdd)
#endif

/*
 * DriverEntry - framework driver object creation.
 *
 * WDF tears down its own objects at unload; the unload routine is only for
 * the notification of dma.c.
 */
NTSTATUS
DriverEntry(
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG config;
    NTSTATUS status;

    KdPrint(("ttwind: DriverEntry\n"));

    WDF_DRIVER_CONFIG_INIT(&config, TtWindEvtDeviceAdd);
    config.EvtDriverUnload = TtWindEvtDriverUnload;

    status = WdfDriverCreate(DriverObject,
                             RegistryPath,
                             WDF_NO_OBJECT_ATTRIBUTES,
                             &config,
                             WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) {
        KdPrint(("ttwind: WdfDriverCreate failed 0x%08X\n", status));
        return status;
    }

    TtWindDmaDriverInit();
    return STATUS_SUCCESS;
}

/*
 * TtWindEvtDeviceAdd - called by the framework for each matching PCI
 * function. Creates the WDFDEVICE, its context, the default I/O queue,
 * and registers the device interface user mode enumerates by.
 */
NTSTATUS
TtWindEvtDeviceAdd(
    _In_ WDFDRIVER Driver,
    _Inout_ PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnpCallbacks;
    WDF_FILEOBJECT_CONFIG fileConfig;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_TIMER_CONFIG timerConfig;
    WDFDEVICE device;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);
    PAGED_CODE();

    if (TtWindIsWormhole(DeviceInit)) {
        return TtWindWormholeDeviceAdd(DeviceInit); /* all of it is there */
    }

    /*
     * Hardware arrival/departure. Prepare/Release record the PCI BARs
     * and device identity; D0 entry/exit switch the card's access to
     * host memory on and off (device.c).
     */
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpCallbacks);
    pnpCallbacks.EvtDevicePrepareHardware = TtWindEvtDevicePrepareHardware;
    pnpCallbacks.EvtDeviceReleaseHardware = TtWindEvtDeviceReleaseHardware;
    pnpCallbacks.EvtDeviceD0Entry = TtWindEvtDeviceD0Entry;
    pnpCallbacks.EvtDeviceD0Exit = TtWindEvtDeviceD0Exit;

    /*
     * Init/Restart wait for the ARC firmware and raise the ASIC and tile
     * power after every (re)start, Suspend ends that waiting, and D0Exit
     * lowers the power again. See arc.c for why this stage (and not
     * PrepareHardware) was chosen.
     */
    pnpCallbacks.EvtDeviceSelfManagedIoInit =
        TtWindEvtDeviceSelfManagedIoInit;
    pnpCallbacks.EvtDeviceSelfManagedIoRestart =
        TtWindEvtDeviceSelfManagedIoRestart;
    pnpCallbacks.EvtDeviceSelfManagedIoSuspend =
        TtWindEvtDeviceSelfManagedIoSuspend;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnpCallbacks);

    /*
     * IOCTL buffers are copied by the I/O manager (METHOD_BUFFERED), and
     * nothing here touches user addresses directly, so buffered I/O is
     * the right default.
     */
    WdfDeviceInitSetIoType(DeviceInit, WdfDeviceIoBuffered);

    /*
     * Sees every request on the caller's own thread before the queue
     * does, so that CONFIGURE_TLB need not wait in line (queue.c).
     */
    WdfDeviceInitSetIoInCallerContextCallback(DeviceInit,
                                              TtWindEvtIoInCallerContext);

    /*
     * Per-handle state: every user mapping and TLB window is owned by
     * the file object that created it, and EvtFileCleanup tears down
     * whatever the closing handle still holds. EvtDeviceFileCreate
     * stamps the handle with the device's current reset generation
     * (see ttwind.h TTWIND_FILE_CONTEXT).
     */
    WDF_FILEOBJECT_CONFIG_INIT(&fileConfig,
                               TtWindEvtDeviceFileCreate,
                               TtWindEvtFileClose,
                               TtWindEvtFileCleanup);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes,
                                            TTWIND_FILE_CONTEXT);
    WdfDeviceInitSetFileObjectConfig(DeviceInit,
                                     &fileConfig,
                                     &attributes);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, TTWIND_DEVICE_CONTEXT);

    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status)) {
        KdPrint(("ttwind: WdfDeviceCreate failed 0x%08X\n", status));
        return status;
    }

    /*
     * Context starts zeroed by the framework; set up the mapping/TLB
     * bookkeeping (lists, allocator bitmap, state lock).
     */
    status = TtWindMappingInitDevice(device);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /*
     * The timer that looks for the firmware after power-on (arc.c). Its
     * callback takes wait locks, so it must run at PASSIVE_LEVEL; it
     * does its own locking, so it must not be serialized with the
     * device's other callbacks.
     */
    WDF_TIMER_CONFIG_INIT(&timerConfig, TtWindEvtFirmwareTimer);
    timerConfig.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    attributes.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfTimerCreate(&timerConfig, &attributes,
                            &TtWindGetDeviceContext(device)->FirmwareTimer);
    if (!NT_SUCCESS(status)) {
        KdPrint(("ttwind: WdfTimerCreate failed 0x%08X\n", status));
        return status;
    }

    /* And the one that puts the card to rest; the same rules apply. */
    timerConfig.EvtTimerFunc = TtWindEvtIdleTimer;
    status = WdfTimerCreate(&timerConfig, &attributes,
                            &TtWindGetDeviceContext(device)->IdleTimer);
    if (!NT_SUCCESS(status)) {
        KdPrint(("ttwind: WdfTimerCreate failed 0x%08X\n", status));
        return status;
    }

    status = TtWindQueueInitialize(device);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /*
     * Register the device interface. Each Tenstorrent function gets one
     * instance; user mode lists them with CM_Get_Device_Interface_List
     * and opens the symbolic links with CreateFile.
     */
    status = WdfDeviceCreateDeviceInterface(device,
                                            &GUID_DEVINTERFACE_TTWIND,
                                            NULL /* no reference string */);
    if (!NT_SUCCESS(status)) {
        KdPrint(("ttwind: WdfDeviceCreateDeviceInterface failed 0x%08X\n",
                 status));
        return status;
    }

    return STATUS_SUCCESS;
}

/* What a new handle says about itself: who opens it, and what for. */
VOID
TtWindDescribeHandle(
    _In_ WDFFILEOBJECT FileObject,
    _In_ WDFREQUEST Request
    )
{
    static const UNICODE_STRING monitor =
        RTL_CONSTANT_STRING(TTWIND_MONITOR_SUFFIX);
    PTTWIND_FILE_CONTEXT file = TtWindGetFileContext(FileObject);
    PUNICODE_STRING name = WdfFileObjectGetFileName(FileObject);

    file->Monitor = name != NULL && RtlEqualUnicodeString(name, &monitor, TRUE);
    file->ProcessId = IoGetRequestorProcessId(WdfRequestWdmGetIrp(Request));
}

/*
 * TtWindEvtDeviceFileCreate - stamp the new handle with the device's
 * current reset generation. A handle is "current" until RESET_DEVICE
 * bumps the device generation; the ioctl dispatcher (queue.c) then
 * fails everything from stale handles with STATUS_DEVICE_REMOVED.
 *
 * It also wakes the card if that is at rest, before the program can do
 * anything with it. If this fails, the open still succeeds, and the
 * dispatcher refuses what needs the card (Ctx->PowerFailed): the status
 * reports stay available to find out why.
 *
 * The first program after a while also gets a card that still answers, or
 * one that is out of reach: what the last program did to it may have hung
 * it without anybody noticing.
 *
 * A handle that only watches leaves the card as it is.
 */
VOID
TtWindEvtDeviceFileCreate(
    _In_ WDFDEVICE Device,
    _In_ WDFREQUEST Request,
    _In_ WDFFILEOBJECT FileObject
    )
{
    PTTWIND_DEVICE_CONTEXT ctx = TtWindGetDeviceContext(Device);
    PTTWIND_FILE_CONTEXT file = TtWindGetFileContext(FileObject);

    TtWindDescribeHandle(FileObject, Request);

    WdfWaitLockAcquire(ctx->ArcLock, NULL);
    if (!file->Monitor && IsListEmpty(&ctx->OpenHandles)) {
        TtWindCheckCard(ctx, 2);
    }
    file->ResetGeneration = ctx->ResetGeneration;
    if (!file->Monitor) {
        file->PowerFlags = TTWIND_POWER_DEFAULT;
        file->Listed = TRUE;
        InsertTailList(&ctx->OpenHandles, &file->OpenEntry);
        (VOID)TtWindPowerUpdate(ctx, FALSE);
    }
    WdfWaitLockRelease(ctx->ArcLock);

    WdfRequestComplete(Request, STATUS_SUCCESS);
}

/*
 * TtWindEvtFileClose - the handle is gone, and so are its requests and
 * its views of the card (EvtFileCleanup came first). From now on it does
 * not count when the card's power is decided.
 */
VOID
TtWindEvtFileClose(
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
        (VOID)TtWindPowerUpdate(ctx, FALSE);
    }
    WdfWaitLockRelease(ctx->ArcLock);
}
