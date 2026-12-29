/* SPDX-License-Identifier: Apache-2.0 */
/*
 * device.c - hardware arrival/departure for tt-wind.
 *
 * EvtDevicePrepareHardware records the PCI memory BARs assigned by PnP,
 * reads the device's PCI identity through the bus interface and maps the
 * register blocks the driver itself uses. D0 entry and exit switch the
 * card's own access to host memory on and off.
 *
 * Changed in the p150 fork, 2026-12-26: BARs are known by their PCI BAR
 * number, and D0 entry/exit are new.
 */

#include "ttwind.h"

#ifdef ALLOC_PRAGMA
#pragma alloc_text(PAGE, TtWindEvtDevicePrepareHardware)
#pragma alloc_text(PAGE, TtWindEvtDeviceReleaseHardware)
#endif

/*
 * WhichSpace value for BUS_INTERFACE_STANDARD.GetBusData selecting PCI
 * configuration space. Documented as PCI_WHICH_SPACE_CONFIG but only
 * defined in legacy miniport headers, so define it here.
 */
#define PCI_WHICH_SPACE_CONFIG 0x0u

/*
 * Length of a CM_PARTIAL_RESOURCE_DESCRIPTOR memory descriptor in bytes,
 * handling the CmResourceTypeMemoryLarge encodings (40/48/64-bit lengths
 * stored shifted in the 32-bit Length field).
 */
static UINT64
TtWindMemoryDescriptorLength(
    _In_ const CM_PARTIAL_RESOURCE_DESCRIPTOR *Desc
    )
{
    if (Desc->Type == CmResourceTypeMemory) {
        return Desc->u.Memory.Length;
    }

    /* CmResourceTypeMemoryLarge */
    if (Desc->Flags & CM_RESOURCE_MEMORY_LARGE_40) {
        return ((UINT64)Desc->u.Memory40.Length40) << 8;
    }
    if (Desc->Flags & CM_RESOURCE_MEMORY_LARGE_48) {
        return ((UINT64)Desc->u.Memory48.Length48) << 16;
    }
    if (Desc->Flags & CM_RESOURCE_MEMORY_LARGE_64) {
        return ((UINT64)Desc->u.Memory64.Length64) << 32;
    }

    return 0;
}

/*
 * Read PCI identity (vendor/device/subsystem IDs) from config space via
 * the parent bus driver's BUS_INTERFACE_STANDARD, and the B/D/F location
 * from the PnP device properties.
 */
NTSTATUS
TtWindReadPciIdentity(
    _In_ WDFDEVICE Device,
    _Inout_ PTTWIND_DEVICE_CONTEXT Ctx
    )
{
    PCI_COMMON_HEADER pciHeader;
    ULONG bytesRead;
    ULONG busNumber = 0;
    ULONG address = 0;
    ULONG resultLength;
    NTSTATUS status;

    PAGED_CODE();

    /*
     * The PCI bus driver implements BUS_INTERFACE_STANDARD; GetBusData/
     * SetBusData access raw config space. The interface is kept
     * (referenced) in the device context for the device's started
     * lifetime: RESET_DEVICE needs config space access long after
     * PrepareHardware. Dereferenced at ReleaseHardware.
     */
    if (!Ctx->BusIfValid) {
        status = WdfFdoQueryForInterface(Device,
                                         &GUID_BUS_INTERFACE_STANDARD,
                                         (PINTERFACE)&Ctx->BusIf,
                                         sizeof(Ctx->BusIf),
                                         1, /* version */
                                         NULL);
        if (!NT_SUCCESS(status)) {
            KdPrint(("ttwind: BUS_INTERFACE_STANDARD query failed 0x%08X\n",
                     status));
            return status;
        }
        Ctx->BusIfValid = TRUE;
    }

    bytesRead = Ctx->BusIf.GetBusData(Ctx->BusIf.Context,
                                      PCI_WHICH_SPACE_CONFIG,
                                      &pciHeader,
                                      0,
                                      sizeof(pciHeader));

    if (bytesRead != sizeof(pciHeader)) {
        KdPrint(("ttwind: short config space read (%lu bytes)\n", bytesRead));
        return STATUS_DEVICE_DATA_ERROR;
    }

    Ctx->VendorId = pciHeader.VendorID;
    Ctx->DeviceId = pciHeader.DeviceID;

    /* Subsystem IDs live in the type 0 header only. */
    if (PCI_CONFIGURATION_TYPE(&pciHeader) == PCI_DEVICE_TYPE) {
        Ctx->SubsystemVendorId = pciHeader.u.type0.SubVendorID;
        Ctx->SubsystemId = pciHeader.u.type0.SubSystemID;
    }

    /*
     * PCI location. DevicePropertyAddress packs device number in the
     * high word and function number in the low word. The PCI segment
     * (domain) is not exposed through these legacy properties; this
     * machine (and the vast majority of client systems) has a single
     * segment 0, so report 0 until multi-segment support is needed.
     */
    status = WdfDeviceQueryProperty(Device,
                                    DevicePropertyBusNumber,
                                    sizeof(busNumber),
                                    &busNumber,
                                    &resultLength);
    if (!NT_SUCCESS(status)) {
        KdPrint(("ttwind: bus number query failed 0x%08X\n", status));
        return status;
    }

    status = WdfDeviceQueryProperty(Device,
                                    DevicePropertyAddress,
                                    sizeof(address),
                                    &address,
                                    &resultLength);
    if (!NT_SUCCESS(status)) {
        KdPrint(("ttwind: device address query failed 0x%08X\n", status));
        return status;
    }

    Ctx->Bus = (UINT8)busNumber;
    Ctx->Device = (UINT8)((address >> 16) & 0xFFFF);
    Ctx->Function = (UINT8)(address & 0xFFFF);
    Ctx->PciDomain = 0;

    return STATUS_SUCCESS;
}

/*
 * TtWindRecordBars - walk the resources and record every memory descriptor
 * under its PCI BAR number. The raw list holds the bus addresses, which are
 * what the BAR registers contain; the translated list, entry for entry the
 * same, holds the addresses the CPU uses. Interrupt and other resource types
 * are skipped.
 */
VOID
TtWindRecordBars(
    _Inout_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_ WDFCMRESLIST ResourcesRaw,
    _In_ WDFCMRESLIST ResourcesTranslated
    )
{
    ULONG count;
    ULONG i;

    Ctx->BarCount = 0;
    RtlZeroMemory(Ctx->Bars, sizeof(Ctx->Bars));

    count = WdfCmResourceListGetCount(ResourcesTranslated);
    for (i = 0; i < count; i++) {
        const CM_PARTIAL_RESOURCE_DESCRIPTOR *desc =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        const CM_PARTIAL_RESOURCE_DESCRIPTOR *raw =
            WdfCmResourceListGetDescriptor(ResourcesRaw, i);
        UINT32 bar;

        if (desc == NULL || raw == NULL ||
            (desc->Type != CmResourceTypeMemory &&
             desc->Type != CmResourceTypeMemoryLarge)) {
            continue;
        }

        bar = TtWindPciBarNumber(Ctx, (UINT64)raw->u.Memory.Start.QuadPart);
        if (bar >= TTWIND_MAX_BARS || Ctx->Bars[bar].Size != 0) {
            KdPrint(("ttwind: memory resource at 0x%I64X belongs to no "
                     "BAR; ignored\n",
                     (UINT64)raw->u.Memory.Start.QuadPart));
            continue;
        }

        Ctx->Bars[bar].Phys = desc->u.Memory.Start;
        Ctx->Bars[bar].Size = TtWindMemoryDescriptorLength(desc);

        KdPrint(("ttwind: BAR%u phys 0x%I64X size 0x%I64X\n",
                 bar,
                 (UINT64)Ctx->Bars[bar].Phys.QuadPart,
                 Ctx->Bars[bar].Size));

        Ctx->BarCount++;
    }
}

/*
 * TtWindEvtDevicePrepareHardware - record the translated memory
 * resources (the PCIe BARs), read the PCI identity, map the driver's own
 * register blocks and allocate the sysmem buffer.
 */
NTSTATUS
TtWindEvtDevicePrepareHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesRaw,
    _In_ WDFCMRESLIST ResourcesTranslated
    )
{
    PTTWIND_DEVICE_CONTEXT ctx = TtWindGetDeviceContext(Device);
    NTSTATUS status;

    PAGED_CODE();

    /*
     * Each PnP start is a new beginning, whatever state a failed reset
     * or a hung chip left behind before the device was stopped.
     */
    ctx->NeedsHwInit = FALSE;
    ctx->ResetByOthers = FALSE;
    ctx->FirmwarePending = FALSE;
    ctx->PcieTileX = 0;

    status = TtWindReadPciIdentity(Device, ctx);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    if (ctx->DeviceId != TTWIND_BLACKHOLE_DEVICE_ID) {
        /* Another card has other things at the addresses used below. */
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /*
     * Windows can have given the card the bus already, and allocating the
     * sysmem buffer takes a while. What a killed program left running on
     * the card does not wait for that (see pci.c).
     */
    WdfWaitLockAcquire(ctx->ArcLock, NULL);
    TtWindPciBusMaster(ctx, FALSE);
    WdfWaitLockRelease(ctx->ArcLock);

    KdPrint(("ttwind: device %04X:%04X (subsystem %04X:%04X) at "
             "%04X:%02X:%02X.%X\n",
             ctx->VendorId, ctx->DeviceId,
             ctx->SubsystemVendorId, ctx->SubsystemId,
             ctx->PciDomain, ctx->Bus, ctx->Device, ctx->Function));

    TtWindRecordBars(ctx, ResourcesRaw, ResourcesTranslated);

    /*
     * Map the Blackhole TLB configuration registers (a 4 KiB block high
     * in BAR0) for kernel use. A device whose BAR0 cannot hold them is
     * not a device this driver can operate.
     */
    if (ctx->Bars[0].Size <
            (UINT64)TTWIND_BH_TLB_REGS_START + TTWIND_BH_TLB_REGS_LEN) {
        KdPrint(("ttwind: BAR0 missing or too small for TLB registers\n"));
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    {
        PHYSICAL_ADDRESS regsPhys;

        regsPhys.QuadPart = ctx->Bars[0].Phys.QuadPart +
                            TTWIND_BH_TLB_REGS_START;
        ctx->TlbRegs = (PUCHAR)MmMapIoSpaceEx(regsPhys,
                                              TTWIND_BH_TLB_REGS_LEN,
                                              PAGE_READWRITE | PAGE_NOCACHE);
        if (ctx->TlbRegs == NULL) {
            KdPrint(("ttwind: MmMapIoSpaceEx(TLB regs) failed\n"));
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    /*
     * Map the reserved kernel TLB window (topmost 2 MiB window of BAR0)
     * for kernel-initiated NOC access - the ARC firmware mailbox and
     * scratch registers (arc.c). Its start lies below the TLB register
     * block, so the BAR0 size check above already covers it.
     */
    {
        PHYSICAL_ADDRESS winPhys;

        winPhys.QuadPart = ctx->Bars[0].Phys.QuadPart +
                           (LONGLONG)TTWIND_BH_KERNEL_TLB_START;
        ctx->KernelTlb = (PUCHAR)MmMapIoSpaceEx(winPhys,
                                                TTWIND_BH_TLB_2M_SIZE,
                                                PAGE_READWRITE | PAGE_NOCACHE);
        if (ctx->KernelTlb == NULL) {
            KdPrint(("ttwind: MmMapIoSpaceEx(kernel TLB window) failed\n"));
            MmUnmapIoSpace(ctx->TlbRegs, TTWIND_BH_TLB_REGS_LEN);
            ctx->TlbRegs = NULL;
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    /*
     * Map the ARC APB AXI aperture (BAR0 + 0x1FF00000, 1 MiB) - one of
     * the candidate routes to the ARC scratch registers (arc.c).
     * Best-effort: without it the NOC routes are still probed.
     */
    if (ctx->Bars[0].Size >=
        (UINT64)TTWIND_BH_ARC_APB_BAR0_START + TTWIND_BH_ARC_APB_BAR0_LEN) {
        PHYSICAL_ADDRESS apbPhys;

        apbPhys.QuadPart = ctx->Bars[0].Phys.QuadPart +
                           TTWIND_BH_ARC_APB_BAR0_START;
        ctx->ArcApbAxi = (PUCHAR)MmMapIoSpaceEx(apbPhys,
                                                TTWIND_BH_ARC_APB_BAR0_LEN,
                                                PAGE_READWRITE | PAGE_NOCACHE);
        if (ctx->ArcApbAxi == NULL) {
            KdPrint(("ttwind: MmMapIoSpaceEx(ARC APB aperture) failed; "
                     "continuing with NOC routes only\n"));
        }
    }

    /*
     * Sysmem support (sysmem.c) - all best-effort: any failure below
     * leaves sysmem unavailable (QUERY_SYSMEM reports size 0) but never
     * fails device start.
     *
     * 1. The BAR0 page holding the PCIe tile's NOC_ID register (active
     *    PCIe instance detection). BAR0 covers it whenever it covers
     *    the TLB registers checked above, but check anyway.
     */
    if (ctx->Bars[0].Size >=
        (UINT64)TTWIND_BH_NOC_ID_PAGE_START + TTWIND_BH_NOC_ID_PAGE_LEN) {
        PHYSICAL_ADDRESS idPhys;

        idPhys.QuadPart = ctx->Bars[0].Phys.QuadPart +
                          TTWIND_BH_NOC_ID_PAGE_START;
        ctx->NocIdRegs = (PUCHAR)MmMapIoSpaceEx(idPhys,
                                                TTWIND_BH_NOC_ID_PAGE_LEN,
                                                PAGE_READWRITE | PAGE_NOCACHE);
        if (ctx->NocIdRegs == NULL) {
            KdPrint(("ttwind: MmMapIoSpaceEx(NOC_ID page) failed; "
                     "sysmem will be unavailable\n"));
        }
    }
    if (ctx->Bars[0].Size >=
        (UINT64)TTWIND_BH_NIU1_PAGE_START + TTWIND_BH_NOC_ID_PAGE_LEN) {
        PHYSICAL_ADDRESS niuPhys;

        /* Without it only IOCTL_TTWIND_TRAFFIC is missing. */
        niuPhys.QuadPart = ctx->Bars[0].Phys.QuadPart +
                           TTWIND_BH_NIU1_PAGE_START;
        ctx->Niu1Regs = (PUCHAR)MmMapIoSpaceEx(niuPhys,
                                               TTWIND_BH_NOC_ID_PAGE_LEN,
                                               PAGE_READWRITE | PAGE_NOCACHE);
    }

    /* 2. The outbound iATU register block in BAR2. */
    if (ctx->Bars[TTWIND_BH_BAR2].Size >= TTWIND_BH_IATU_REGS_LEN) {
        PHYSICAL_ADDRESS iatuPhys;

        iatuPhys.QuadPart = ctx->Bars[TTWIND_BH_BAR2].Phys.QuadPart;
        ctx->Bar2Iatu = (PUCHAR)MmMapIoSpaceEx(iatuPhys,
                                               TTWIND_BH_IATU_REGS_LEN,
                                               PAGE_READWRITE | PAGE_NOCACHE);
        if (ctx->Bar2Iatu == NULL) {
            KdPrint(("ttwind: MmMapIoSpaceEx(BAR2 iATU) failed; "
                     "sysmem will be unavailable\n"));
        }
    } else {
        KdPrint(("ttwind: BAR2 missing or too small for the iATU; "
                 "sysmem will be unavailable\n"));
    }

    /*
     * 3. The contiguous sysmem buffer itself (1 GiB -> 512 -> 256), and
     *    before it whoever gives the card its addresses.
     */
    TtWindDmaStart(Device);
    TtWindSysmemAllocate(Device);

    return STATUS_SUCCESS;
}

/*
 * TtWindEvtDeviceD0Entry - the card has power: at start, and again after
 * every sleep. Everything set here was lost with the power.
 *
 * The queue starts to dispatch before SelfManagedIoRestart runs, so the
 * "firmware is not ready yet" state has to begin here, not there. A
 * restricted device (see NeedsHwInit) stays restricted through a sleep;
 * POST_RESET finishes its recovery.
 */
NTSTATUS
TtWindEvtDeviceD0Entry(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE PreviousState
    )
{
    PTTWIND_DEVICE_CONTEXT ctx = TtWindGetDeviceContext(Device);

    UNREFERENCED_PARAMETER(PreviousState);

    WdfWaitLockAcquire(ctx->ArcLock, NULL);
    TtWindPciBusMaster(ctx, FALSE); /* Windows may restore it; see pci.c */
    ctx->Stopping = FALSE;
    if (!ctx->NeedsHwInit) {
        TtWindPciSetup(ctx);
        TtWindArcExpectFirmware(ctx);
    }
    WdfWaitLockRelease(ctx->ArcLock);

    return STATUS_SUCCESS;
}

/*
 * TtWindEvtDeviceD0Exit - the card is about to lose its power or its
 * driver. SelfManagedIoSuspend is done and the queue is stopped, so no
 * request is at work any more. After a surprise removal the card is gone;
 * everything below sees that for itself.
 */
NTSTATUS
TtWindEvtDeviceD0Exit(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE TargetState
    )
{
    PTTWIND_DEVICE_CONTEXT ctx = TtWindGetDeviceContext(Device);

    UNREFERENCED_PARAMETER(TargetState);

    /*
     * Wait for a callback that is running; Stopping makes it the last one.
     * RESET_DEVICE waits for the timer too, and KMDF does not allow two of
     * these at a time. That is why this one waits until the queue has
     * stopped.
     */
    (VOID)WdfTimerStop(ctx->FirmwareTimer, TRUE);
    (VOID)WdfTimerStop(ctx->IdleTimer, TRUE);

    /*
     * Windows does not promise to stop programs before a device goes to
     * sleep, and an access to a tile without power can hang the PC. So
     * first take the card away from the programs that have it open. They
     * get an access violation if they go on using a view of it, and
     * STATUS_DEVICE_REMOVED for every request until they open it again:
     * nothing they had on the card is there after the sleep.
     */
    TtWindRevokeCard(ctx);
    TtWindArcPowerDown(Device);

    /* ReleaseHardware may give the sysmem buffer back to Windows next. */
    TtWindSysmemDisarm(Device);

    return STATUS_SUCCESS;
}

/*
 * TtWindEvtDeviceReleaseHardware - undo PrepareHardware.
 *
 * Force-unmap every user mapping first (the BAR physical ranges are
 * being taken away, so no user view may survive), then drop the kernel
 * TLB register mapping and forget the recorded resources; identity is
 * left in place for late queries during removal.
 */
NTSTATUS
TtWindEvtDeviceReleaseHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesTranslated
    )
{
    PTTWIND_DEVICE_CONTEXT ctx = TtWindGetDeviceContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);
    PAGED_CODE();

    KdPrint(("ttwind: release hardware\n"));

    TtWindRevokeAllMappings(Device);

    /*
     * The ARC mailbox path checks KernelTlb/TlbRegs under ArcLock; the
     * queue purge and the power-down in D0Exit have already happened,
     * so nothing can be mid-exchange, but take the lock so the pointers
     * never change under a reader.
     */
    WdfWaitLockAcquire(ctx->ArcLock, NULL);
    if (ctx->KernelTlb != NULL) {
        MmUnmapIoSpace(ctx->KernelTlb, TTWIND_BH_TLB_2M_SIZE);
        ctx->KernelTlb = NULL;
    }
    if (ctx->ArcApbAxi != NULL) {
        MmUnmapIoSpace(ctx->ArcApbAxi, TTWIND_BH_ARC_APB_BAR0_LEN);
        ctx->ArcApbAxi = NULL;
    }
    if (ctx->Bar2Iatu != NULL) {
        MmUnmapIoSpace(ctx->Bar2Iatu, TTWIND_BH_IATU_REGS_LEN);
        ctx->Bar2Iatu = NULL;
    }
    if (ctx->NocIdRegs != NULL) {
        MmUnmapIoSpace(ctx->NocIdRegs, TTWIND_BH_NOC_ID_PAGE_LEN);
        ctx->NocIdRegs = NULL;
    }
    if (ctx->Niu1Regs != NULL) {
        MmUnmapIoSpace(ctx->Niu1Regs, TTWIND_BH_NOC_ID_PAGE_LEN);
        ctx->Niu1Regs = NULL;
    }
    ctx->SysmemVerified = FALSE;
    ctx->ArcRoute = TTWIND_ARC_ROUTE_NONE;
    WdfWaitLockRelease(ctx->ArcLock);

    /*
     * Free the sysmem buffer - AFTER TtWindRevokeAllMappings above has
     * torn down every user view of it (sysmem.c TtWindSysmemFree).
     */
    TtWindSysmemFree(Device);
    TtWindDmaStop(Device);

    /*
     * The power-managed default queue is already purged here, and the
     * direct path of CONFIGURE_TLB was closed by SelfManagedIoSuspend;
     * it runs under this lock and looks at the gate first, so no
     * CONFIGURE_TLB can be using TlbRegs.
     */
    WdfWaitLockAcquire(ctx->StateLock, NULL);
    ctx->TlbGateOpen = FALSE;
    if (ctx->TlbRegs != NULL) {
        MmUnmapIoSpace(ctx->TlbRegs, TTWIND_BH_TLB_REGS_LEN);
        ctx->TlbRegs = NULL;
    }
    WdfWaitLockRelease(ctx->StateLock);

    if (ctx->BusIfValid) {
        ctx->BusIf.InterfaceDereference(ctx->BusIf.Context);
        ctx->BusIfValid = FALSE;
    }

    ctx->BarCount = 0;
    RtlZeroMemory(ctx->Bars, sizeof(ctx->Bars));

    return STATUS_SUCCESS;
}
