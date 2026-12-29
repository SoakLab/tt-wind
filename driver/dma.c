/* SPDX-License-Identifier: Apache-2.0 */
/*
 * dma.c - the card reads and writes the memory of a program itself.
 *
 * Written for the p150 fork, 2026-12-29.
 *
 * Everything between a program and the card can go through the sysmem
 * buffer (sysmem.c), but then the PC copies it once more. PIN_MEMORY
 * saves that copy: it holds a range of the program's memory in place and
 * gives the program one address under which the card reaches all of it.
 * Such an address goes to the PCIe tile as it is, without 4 << 58 and
 * without an iATU window (tt-isa-documentation, BlackholeA0/
 * PCIExpressTile, "NoC to host").
 *
 * This works only behind the IOMMU. ttwind.inf tells Windows that this
 * driver asks for the card's addresses (RemappingSupported), and Windows
 * then gives the card an address space of its own. That is needed twice:
 *
 * - The pages of a program lie anywhere, and the card needs them in one
 *   piece.
 * - When a program is killed, Windows takes its memory back at once, but
 *   the cores of the card go on with the transfers they have been given.
 *   The IOMMU stops those. The card then reads all-1s, its writes go
 *   nowhere, and Windows writes event 15 of "HAL" into the system log.
 *   Without the IOMMU they would hit whoever has the memory next.
 *
 * So without it PIN_MEMORY fails, and programs go through the buffer.
 *
 * A pin is a record on the same list as the user mappings (mapping.c),
 * so it ends when they do: with UNPIN_MEMORY, with its handle, or with
 * the device. The address always goes first, and the pages after it.
 */

/* ntifs.h first for the process-attach APIs. */
#include <ntifs.h>
#include "ttwind.h"

/*
 * All started devices that can pin, for TtWindProcessNotify. The lock is
 * taken before a StateLock, never while holding one.
 */
static WDFWAITLOCK TtWindDmaLock;
static LIST_ENTRY TtWindDmaDevices;
static BOOLEAN TtWindDmaReady;
static volatile LONG TtWindPins; /* of all devices */

/*
 * A process is about to lose its address space. Its handles are usually
 * closed right after this, and its pins end with them, but a handle can
 * have a duplicate in another process. Windows stops the PC (bug check
 * 0x76) when a process goes away while its pages are still locked.
 *
 * Runs for every process of the PC, so it leaves early.
 */
static VOID
TtWindProcessNotify(
    _In_ HANDLE ParentId,
    _In_ HANDLE ProcessId,
    _In_ BOOLEAN Create
    )
{
    PLIST_ENTRY entry;

    UNREFERENCED_PARAMETER(ParentId);

    if (Create || TtWindPins == 0) {
        return;
    }
    WdfWaitLockAcquire(TtWindDmaLock, NULL);
    for (entry = TtWindDmaDevices.Flink; entry != &TtWindDmaDevices;
         entry = entry->Flink) {
        TtWindRevokePins(CONTAINING_RECORD(entry, TTWIND_DEVICE_CONTEXT,
                                           DmaEntry), ProcessId);
    }
    WdfWaitLockRelease(TtWindDmaLock);
}

/* Called once from DriverEntry. A failure only means that nobody can pin. */
VOID
TtWindDmaDriverInit(VOID)
{
    InitializeListHead(&TtWindDmaDevices);
    TtWindDmaReady =
        NT_SUCCESS(WdfWaitLockCreate(WDF_NO_OBJECT_ATTRIBUTES,
                                     &TtWindDmaLock)) &&
        NT_SUCCESS(PsSetCreateProcessNotifyRoutine(TtWindProcessNotify,
                                                   FALSE));
}

VOID
TtWindEvtDriverUnload(
    _In_ WDFDRIVER Driver
    )
{
    UNREFERENCED_PARAMETER(Driver);

    if (TtWindDmaReady) {
        (VOID)PsSetCreateProcessNotifyRoutine(TtWindProcessNotify, TRUE);
    }
}

/*
 * TtWindDmaMap - give the card one address for the pages of Mdl, which
 * are locked, mapped for the kernel, and whole pages. PASSIVE_LEVEL.
 */
NTSTATUS
TtWindDmaMap(
    _In_ PDMA_ADAPTER Adapter,
    _In_ PMDL Mdl,
    _In_ BOOLEAN ReadOnly,
    _Out_ PHYSICAL_ADDRESS *CardAddress
    )
{
    DMA_COMMON_BUFFER_EXTENDED_CONFIGURATION access;
    NTSTATUS status;

    CardAddress->QuadPart = 0;
    RtlZeroMemory(&access, sizeof(access));
    access.ConfigType = CommonBufferConfigTypeHardwareAccessPermissions;
    access.HardwareAccessType = ReadOnly ? CommonBufferHardwareAccessReadOnly
                                         : CommonBufferHardwareAccessReadWrite;

    status = Adapter->DmaOperations->CreateCommonBufferFromMdl(
        Adapter, Mdl, &access, 1, CardAddress);
    if (NT_SUCCESS(status) &&
        (UINT64)CardAddress->QuadPart + MmGetMdlByteCount(Mdl) - 1 >
            TTWIND_BH_DMA_ADDRESS_LIMIT) {
        TtWindDmaUnmap(Adapter, Mdl, *CardAddress);
        status = STATUS_INVALID_ADDRESS;
    }
    return status;
}

/* When this returns, the card cannot reach the pages any more. */
VOID
TtWindDmaUnmap(
    _In_ PDMA_ADAPTER Adapter,
    _In_ PMDL Mdl,
    _In_ PHYSICAL_ADDRESS CardAddress
    )
{
    Adapter->DmaOperations->FreeCommonBuffer(
        Adapter, MmGetMdlByteCount(Mdl), CardAddress,
        MmGetSystemAddressForMdlSafe(Mdl, NormalPagePriority |
                                          MdlMappingNoExecute),
        TRUE);
}

/*
 * Does the IOMMU stand between this card and the memory? Windows has no
 * plain question for that. But it can forbid the card to write to a
 * buffer only with the IOMMU, and refuses to create such a buffer without
 * it (learn.microsoft.com, DMA_COMMON_BUFFER_EXTENDED_CONFIGURATION).
 */
static BOOLEAN
TtWindDmaIsRemapped(
    _In_ PDMA_ADAPTER Adapter
    )
{
    PHYSICAL_ADDRESS cardAddress;
    BOOLEAN remapped = FALSE;
    PVOID page;
    PMDL mdl;

    page = ExAllocatePool2(POOL_FLAG_NON_PAGED, PAGE_SIZE, TTWIND_POOL_TAG);
    if (page == NULL) {
        return FALSE;
    }
    mdl = IoAllocateMdl(page, PAGE_SIZE, FALSE, FALSE, NULL);
    if (mdl != NULL) {
        MmBuildMdlForNonPagedPool(mdl);
        if (NT_SUCCESS(TtWindDmaMap(Adapter, mdl, TRUE, &cardAddress))) {
            TtWindDmaUnmap(Adapter, mdl, cardAddress);
            remapped = TRUE;
        }
        IoFreeMdl(mdl);
    }
    ExFreePoolWithTag(page, TTWIND_POOL_TAG);
    return remapped;
}

/*
 * TtWindDmaStart - from PrepareHardware, before the sysmem buffer is
 * allocated. Leaves DmaAdapter NULL when the card sees physical addresses:
 * no IOMMU, one that is switched off in the BIOS, or a Windows that does
 * not know RemappingSupported (before Windows 11 24H2).
 */
VOID
TtWindDmaStart(
    _In_ WDFDEVICE Device
    )
{
    PTTWIND_DEVICE_CONTEXT ctx = TtWindGetDeviceContext(Device);
    DEVICE_DESCRIPTION description;
    PDMA_ADAPTER adapter;
    ULONG registers = 0;

    NT_ASSERT(ctx->DmaAdapter == NULL);
    if (!TtWindDmaReady) {
        return;
    }

    RtlZeroMemory(&description, sizeof(description));
    description.Version = DEVICE_DESCRIPTION_VERSION3;
    description.Master = TRUE;
    description.ScatterGather = TRUE;
    description.Dma64BitAddresses = TRUE;
    description.InterfaceType = PCIBus;
    description.MaximumLength = TTWIND_MAX_PIN_BYTES;
    description.DmaAddressWidth = TTWIND_BH_DMA_ADDRESS_BITS;
    adapter = IoGetDmaAdapter(WdfDeviceWdmGetPhysicalDevice(Device),
                              &description, &registers);
    if (adapter == NULL) {
        return;
    }
    if (adapter->DmaOperations->Size <
            RTL_SIZEOF_THROUGH_FIELD(DMA_OPERATIONS,
                                     CreateCommonBufferFromMdl) ||
        adapter->DmaOperations->CreateCommonBufferFromMdl == NULL ||
        !TtWindDmaIsRemapped(adapter)) {
        adapter->DmaOperations->PutDmaAdapter(adapter);
        return;
    }

    KdPrint(("ttwind: the card is behind the IOMMU\n"));
    ctx->DmaAdapter = adapter;
    WdfWaitLockAcquire(TtWindDmaLock, NULL);
    InsertTailList(&TtWindDmaDevices, &ctx->DmaEntry);
    WdfWaitLockRelease(TtWindDmaLock);
}

/*
 * TtWindDmaStop - from ReleaseHardware, after the pins (with the user
 * mappings) and the sysmem buffer are gone.
 */
VOID
TtWindDmaStop(
    _In_ WDFDEVICE Device
    )
{
    PTTWIND_DEVICE_CONTEXT ctx = TtWindGetDeviceContext(Device);

    if (ctx->DmaAdapter == NULL) {
        return;
    }
    WdfWaitLockAcquire(TtWindDmaLock, NULL);
    RemoveEntryList(&ctx->DmaEntry);
    WdfWaitLockRelease(TtWindDmaLock);
    ctx->DmaAdapter->DmaOperations->PutDmaAdapter(ctx->DmaAdapter);
    ctx->DmaAdapter = NULL;
}

/*
 * Lock [Va, Va + Length) of Process and map it for the kernel, which
 * CreateCommonBufferFromMdl asks for. Fails if the program itself may not
 * read the memory, or not write it unless ReadOnly.
 */
static NTSTATUS
TtWindLockMemory(
    _In_ PEPROCESS Process,
    _In_ PVOID Va,
    _In_ ULONG Length,
    _In_ BOOLEAN ReadOnly,
    _Out_ PMDL *OutMdl
    )
{
    NTSTATUS status = STATUS_SUCCESS;
    KAPC_STATE apcState;
    BOOLEAN attached = FALSE;
    PMDL mdl;

    *OutMdl = NULL;
    mdl = IoAllocateMdl(Va, Length, FALSE, FALSE, NULL);
    if (mdl == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /* The queue can run this on another thread (mapping.c). */
    if (Process != PsGetCurrentProcess()) {
        KeStackAttachProcess((PRKPROCESS)Process, &apcState);
        attached = TRUE;
    }
    __try {
        MmProbeAndLockPages(mdl, UserMode,
                            ReadOnly ? IoReadAccess : IoWriteAccess);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        status = GetExceptionCode();
    }
    if (attached) {
        KeUnstackDetachProcess(&apcState);
    }
    if (!NT_SUCCESS(status)) {
        IoFreeMdl(mdl);
        return status;
    }

    if (MmGetSystemAddressForMdlSafe(
            mdl, NormalPagePriority | MdlMappingNoExecute |
                     (ReadOnly ? MdlMappingNoWrite : 0)) == NULL) {
        MmUnlockPages(mdl);
        IoFreeMdl(mdl);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    *OutMdl = mdl;
    return STATUS_SUCCESS;
}

/*
 * TtWindDestroyPin - the counterpart, for TtWindDestroyMapping. Unlike a
 * view, a pin can and must be undone from any process, also when its own
 * is already ending.
 */
VOID
TtWindDestroyPin(
    _In_ PTTWIND_USER_MAPPING Pin
    )
{
    TtWindDmaUnmap(Pin->DmaAdapter, Pin->Mdl, Pin->CardAddress);
    MmUnlockPages(Pin->Mdl); /* takes the kernel's mapping along */
    IoFreeMdl(Pin->Mdl);
    InterlockedDecrement(&TtWindPins);
}

/* The pin of FileObject that starts at Va, or NULL. Caller holds StateLock. */
static PTTWIND_USER_MAPPING
TtWindFindPin(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_ WDFFILEOBJECT FileObject,
    _In_ UINT64 Va
    )
{
    PLIST_ENTRY entry;

    for (entry = Ctx->MappingList.Flink; entry != &Ctx->MappingList;
         entry = entry->Flink) {
        PTTWIND_USER_MAPPING m =
            CONTAINING_RECORD(entry, TTWIND_USER_MAPPING, ListEntry);

        if (m->Kind == TTWIND_MAPPING_KIND_PIN &&
            m->FileObject == FileObject &&
            (UINT64)(ULONG_PTR)m->UserVa == Va) {
            return m;
        }
    }
    return NULL;
}

/* Handler for IOCTL_TTWIND_PIN_MEMORY. */
NTSTATUS
TtWindIoctlPinMemory(
    _In_ WDFDEVICE Device,
    _In_ WDFREQUEST Request,
    _Out_ size_t *BytesWritten
    )
{
    PTTWIND_DEVICE_CONTEXT ctx = TtWindGetDeviceContext(Device);
    WDFFILEOBJECT fileObject = WdfRequestGetFileObject(Request);
    PTTWIND_USER_MAPPING pin;
    TTWIND_PIN_MEMORY_IN *buffer;
    TTWIND_PIN_MEMORY_IN in;
    TTWIND_PIN_MEMORY_OUT *out;
    PHYSICAL_ADDRESS cardAddress;
    PEPROCESS process;
    BOOLEAN readOnly;
    BOOLEAN ready;
    BOOLEAN there;
    PMDL mdl;
    NTSTATUS status;

    *BytesWritten = 0;

    if (fileObject == NULL) {
        return STATUS_INVALID_HANDLE;
    }
    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*buffer),
                                           (PVOID *)&buffer, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    in = *buffer; /* out is the same memory */
    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                            (PVOID *)&out, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    if ((in.Flags & ~TTWIND_PIN_READ_ONLY) != 0 || in.Reserved != 0 ||
        (in.UserVa & (PAGE_SIZE - 1)) != 0 ||
        (in.Length & (PAGE_SIZE - 1)) != 0 ||
        in.Length == 0 || in.Length > TTWIND_MAX_PIN_BYTES) {
        return STATUS_INVALID_PARAMETER;
    }
    if (ctx->DmaAdapter == NULL) {
        return STATUS_NOT_SUPPORTED;
    }
    WdfWaitLockAcquire(ctx->ArcLock, NULL);
    ready = ctx->SysmemVerified;
    WdfWaitLockRelease(ctx->ArcLock);
    if (!ready) {
        return STATUS_DEVICE_NOT_READY; /* the card may not use the bus */
    }
    readOnly = (in.Flags & TTWIND_PIN_READ_ONLY) != 0;

    /* UNPIN_MEMORY could not tell two of them apart. */
    WdfWaitLockAcquire(ctx->StateLock, NULL);
    there = TtWindFindPin(ctx, fileObject, in.UserVa) != NULL;
    WdfWaitLockRelease(ctx->StateLock);
    if (there) {
        return STATUS_OBJECT_NAME_COLLISION;
    }

    process = IoGetRequestorProcess(WdfRequestWdmGetIrp(Request));
    if (process == NULL) {
        process = PsGetCurrentProcess();
    }
    pin = (PTTWIND_USER_MAPPING)
        ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*pin), TTWIND_POOL_TAG);
    if (pin == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    status = TtWindLockMemory(process, (PVOID)(ULONG_PTR)in.UserVa,
                              (ULONG)in.Length, readOnly, &mdl);
    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(pin, TTWIND_POOL_TAG);
        return status;
    }
    status = TtWindDmaMap(ctx->DmaAdapter, mdl, readOnly, &cardAddress);
    if (!NT_SUCCESS(status)) {
        MmUnlockPages(mdl);
        IoFreeMdl(mdl);
        ExFreePoolWithTag(pin, TTWIND_POOL_TAG);
        return status;
    }

    ObReferenceObject(process); /* until the pin is destroyed */
    InterlockedIncrement(&TtWindPins);
    pin->FileObject = fileObject;
    pin->Process = process;
    pin->Kind = TTWIND_MAPPING_KIND_PIN;
    pin->Mdl = mdl;
    pin->UserVa = (PVOID)(ULONG_PTR)in.UserVa;
    pin->Length = (SIZE_T)in.Length;
    pin->TlbId = -1;
    pin->DmaAdapter = ctx->DmaAdapter;
    pin->CardAddress = cardAddress;

    status = TtWindRecordMapping(ctx, pin); /* pin is not ours any more */
    if (NT_SUCCESS(status)) {
        out->CardAddress = (unsigned __int64)cardAddress.QuadPart;
        *BytesWritten = sizeof(*out);
    }
    return status;
}

/* Handler for IOCTL_TTWIND_UNPIN_MEMORY. */
NTSTATUS
TtWindIoctlUnpinMemory(
    _In_ WDFDEVICE Device,
    _In_ WDFREQUEST Request
    )
{
    PTTWIND_DEVICE_CONTEXT ctx = TtWindGetDeviceContext(Device);
    WDFFILEOBJECT fileObject = WdfRequestGetFileObject(Request);
    TTWIND_UNPIN_MEMORY_IN *in;
    PTTWIND_USER_MAPPING pin;
    NTSTATUS status;

    if (fileObject == NULL) {
        return STATUS_INVALID_HANDLE;
    }
    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in),
                                           (PVOID *)&in, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WdfWaitLockAcquire(ctx->StateLock, NULL);
    pin = TtWindFindPin(ctx, fileObject, in->UserVa);
    if (pin != NULL && pin->Length == in->Length) {
        RemoveEntryList(&pin->ListEntry);
        TtWindDestroyMapping(pin); /* under the lock, see TtWindRevokeViews */
        status = STATUS_SUCCESS;
    } else {
        status = STATUS_NOT_FOUND;
    }
    WdfWaitLockRelease(ctx->StateLock);
    return status;
}
