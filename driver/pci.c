/* SPDX-License-Identifier: Apache-2.0 */
/*
 * pci.c - the card's own PCI config space.
 *
 * Added in the p150 fork, 2026-12-26. TtWindCfgRead, TtWindCfgWrite and
 * TtWindDevicePresent were moved here from reset.c.
 *
 * Everything in this file goes through BUS_INTERFACE_STANDARD and never
 * through a BAR, so it is safe in every state the card can be in: a
 * config read of a card that is off the bus returns all-1s, it does not
 * stall the CPU the way a BAR read can (see reset.c).
 *
 * TtWindPciEnable sets what tt-kmd sets when it takes over the card
 * (enumerate.c, blackhole.c blackhole_init_hardware):
 *
 *  - Bus mastering. Without it the card cannot reach host memory at all.
 *  - A PCIe read request size of 4096 bytes. Windows leaves it at 512,
 *    so the card would have to ask eight times as often while it copies
 *    commands and data out of host memory. Only a limited number of
 *    requests can be on their way at once, which makes this a cap on the
 *    speed of a fast link.
 *
 * Not changed on purpose: the payload size (it must fit every bridge on
 * the way, and the PCI driver works that out) and link power saving (the
 * card's link capabilities do not offer it).
 */

#include "ttwind.h"

/* WhichSpace selector for PCI config space (see device.c). */
#define TTWIND_PCI_WHICH_SPACE_CONFIG 0x0u

/* Standard config-space offsets used only here. */
#define TTWIND_PCI_CFG_STATUS       0x06u
#define TTWIND_PCI_STATUS_CAP_LIST  0x0010u
#define TTWIND_PCI_CFG_BARS         0x10u
#define TTWIND_PCI_CFG_CAP_POINTER  0x34u
#define TTWIND_PCI_CAP_FIRST        0x40u  /* capabilities start here   */
#define TTWIND_PCI_CAP_MAX_HOPS     48u    /* (256 - 64) / 4            */

/* PCI Express capability and its registers. */
#define TTWIND_PCIE_CAP_ID          0x10u
#define TTWIND_PCIE_DEVICE_CAPS     0x04u
#define TTWIND_PCIE_DEVICE_CONTROL  0x08u
#define TTWIND_PCIE_LINK_CAPS       0x0Cu
#define TTWIND_PCIE_LINK_STATUS     0x12u
#define TTWIND_PCIE_READ_REQ_MASK   0x7000u
#define TTWIND_PCIE_READ_REQ_4096   0x5000u /* 128 << 5 bytes           */

/* Config space accessors over the cached BUS_INTERFACE_STANDARD. */
BOOLEAN
TtWindCfgRead(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_ ULONG Offset,
    _Out_writes_bytes_(Length) PVOID Buffer,
    _In_ ULONG Length
    )
{
    return Ctx->BusIf.GetBusData(Ctx->BusIf.Context,
                                 TTWIND_PCI_WHICH_SPACE_CONFIG,
                                 Buffer, Offset, Length) == Length;
}

BOOLEAN
TtWindCfgWrite(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_ ULONG Offset,
    _In_reads_bytes_(Length) PVOID Buffer,
    _In_ ULONG Length
    )
{
    return Ctx->BusIf.SetBusData(Ctx->BusIf.Context,
                                 TTWIND_PCI_WHICH_SPACE_CONFIG,
                                 Buffer, Offset, Length) == Length;
}

/* One live config-space vendor-ID probe. TRUE when the device answers. */
BOOLEAN
TtWindDevicePresent(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx
    )
{
    UINT16 vendor = 0xFFFF;

    return Ctx->BusIfValid &&
           TtWindCfgRead(Ctx, TTWIND_PCI_CFG_VENDOR_ID, &vendor,
                         sizeof(vendor)) &&
           vendor == Ctx->VendorId;
}

/*
 * TtWindPciBarNumber - which BAR (0..5) decodes BusAddress, the bus
 * address of one memory resource. TTWIND_MAX_BARS if none does.
 *
 * PnP lists the resources without saying which BAR each one came from,
 * so compare them with the BAR registers. A 64-bit BAR takes two
 * registers and is known by the number of the first: Blackhole's three
 * BARs are 0, 2 and 4.
 */
UINT32
TtWindPciBarNumber(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_ UINT64 BusAddress
    )
{
    UINT32 bars[TTWIND_MAX_BARS];
    UINT32 i;

    if (!TtWindCfgRead(Ctx, TTWIND_PCI_CFG_BARS, bars, sizeof(bars))) {
        return TTWIND_MAX_BARS;
    }

    for (i = 0; i < TTWIND_MAX_BARS; i++) {
        const UINT32 number = i;
        UINT64 address;

        if (bars[i] & 0x1u) {
            continue; /* I/O space */
        }

        address = bars[i] & ~0xFu;
        if ((bars[i] & 0x6u) == 0x4u && i + 1 < TTWIND_MAX_BARS) {
            i++;
            address |= (UINT64)bars[i] << 32;
        }

        if (address != 0 && address == BusAddress) {
            return number;
        }
    }

    return TTWIND_MAX_BARS;
}

/* Config offset of the capability with this ID, 0 if there is none. */
static ULONG
TtWindPciFindCapability(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx,
    _In_ UINT8 Id
    )
{
    UINT16 deviceStatus = 0;
    UINT8 next = 0;
    ULONG hops;

    if (!TtWindCfgRead(Ctx, TTWIND_PCI_CFG_STATUS, &deviceStatus,
                       sizeof(deviceStatus)) ||
        (deviceStatus & TTWIND_PCI_STATUS_CAP_LIST) == 0 ||
        !TtWindCfgRead(Ctx, TTWIND_PCI_CFG_CAP_POINTER, &next,
                       sizeof(next))) {
        return 0;
    }

    /* The hop limit ends the walk even if the list runs in a circle. */
    for (hops = 0; hops < TTWIND_PCI_CAP_MAX_HOPS; hops++) {
        UINT8 header[2]; /* capability ID, pointer to the next one */

        next &= 0xFC;
        if (next < TTWIND_PCI_CAP_FIRST ||
            !TtWindCfgRead(Ctx, next, header, sizeof(header))) {
            return 0;
        }
        if (header[0] == Id) {
            return next;
        }
        next = header[1];
    }

    return 0;
}

/*
 * TtWindPciEnable - let the card use the bus (see the file header) and
 * save its config space for a later reset.
 *
 * Runs at every D0 entry, before the first BAR access. Caller holds
 * ArcLock, which guards SavedConfig. A failure is only logged: the card
 * still answers through its BARs, it is just slower or cannot reach host
 * memory, and the sysmem loopback test (sysmem.c) finds out about that.
 */
VOID
TtWindPciEnable(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx
    )
{
    UINT16 command;
    UINT16 control;
    ULONG pcie;

    if (!TtWindDevicePresent(Ctx)) {
        KdPrint(("ttwind: the card does not answer config reads\n"));
        return;
    }

    if (TtWindCfgRead(Ctx, TTWIND_PCI_CFG_COMMAND, &command,
                      sizeof(command)) &&
        (command & TTWIND_PCI_CMD_BUS_MASTER) == 0) {
        command |= TTWIND_PCI_CMD_BUS_MASTER;
        (VOID)TtWindCfgWrite(Ctx, TTWIND_PCI_CFG_COMMAND, &command,
                             sizeof(command));
    }

    pcie = TtWindPciFindCapability(Ctx, TTWIND_PCIE_CAP_ID);
    if (pcie != 0 &&
        TtWindCfgRead(Ctx, pcie + TTWIND_PCIE_DEVICE_CONTROL, &control,
                      sizeof(control)) &&
        (control & TTWIND_PCIE_READ_REQ_MASK) != TTWIND_PCIE_READ_REQ_4096) {
        control = (UINT16)((control & ~TTWIND_PCIE_READ_REQ_MASK) |
                           TTWIND_PCIE_READ_REQ_4096);
        (VOID)TtWindCfgWrite(Ctx, pcie + TTWIND_PCIE_DEVICE_CONTROL,
                             &control, sizeof(control));
    }

    Ctx->SavedConfigValid = TtWindCfgRead(Ctx, 0, Ctx->SavedConfig,
                                          sizeof(Ctx->SavedConfig));
    if (!Ctx->SavedConfigValid) {
        KdPrint(("ttwind: could not save the config space\n"));
    }
}

/*
 * TtWindPciDisable - stop the card from reading and writing host memory.
 *
 * Runs at D0 exit, before the sysmem buffer goes back to Windows. The
 * rest of COMMAND stays as it is; the config access also makes sure that
 * the BAR writes before it have arrived.
 */
VOID
TtWindPciDisable(
    _In_ PTTWIND_DEVICE_CONTEXT Ctx
    )
{
    UINT16 command;

    if (!TtWindDevicePresent(Ctx) ||
        !TtWindCfgRead(Ctx, TTWIND_PCI_CFG_COMMAND, &command,
                       sizeof(command))) {
        return;
    }

    command = (UINT16)(command & ~TTWIND_PCI_CMD_BUS_MASTER);
    (VOID)TtWindCfgWrite(Ctx, TTWIND_PCI_CFG_COMMAND, &command,
                         sizeof(command));
}

/*
 * Handler for IOCTL_TTWIND_LINK_STATUS. Reads config space only, so it
 * is allowed in every state.
 */
NTSTATUS
TtWindIoctlLinkStatus(
    _In_ WDFDEVICE Device,
    _In_ WDFREQUEST Request,
    _Out_ size_t *BytesWritten
    )
{
    PTTWIND_DEVICE_CONTEXT ctx = TtWindGetDeviceContext(Device);
    TTWIND_LINK_STATUS_OUT *out;
    TTWIND_LINK_STATUS_OUT report;
    ULONG pcie;
    NTSTATUS status;

    *BytesWritten = 0;

    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                            (PVOID *)&out, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    if (!TtWindDevicePresent(ctx)) {
        return STATUS_DEVICE_DOES_NOT_EXIST;
    }

    pcie = TtWindPciFindCapability(ctx, TTWIND_PCIE_CAP_ID);
    if (pcie == 0) {
        return STATUS_NOT_SUPPORTED;
    }

    RtlZeroMemory(&report, sizeof(report));
    report.CapabilityOffset = (unsigned short)pcie;
    if (!TtWindCfgRead(ctx, TTWIND_PCI_CFG_COMMAND, &report.Command,
                       sizeof(report.Command)) ||
        !TtWindCfgRead(ctx, pcie + TTWIND_PCIE_DEVICE_CAPS,
                       &report.DeviceCapabilities,
                       sizeof(report.DeviceCapabilities)) ||
        !TtWindCfgRead(ctx, pcie + TTWIND_PCIE_DEVICE_CONTROL,
                       &report.DeviceControl,
                       sizeof(report.DeviceControl)) ||
        !TtWindCfgRead(ctx, pcie + TTWIND_PCIE_LINK_CAPS,
                       &report.LinkCapabilities,
                       sizeof(report.LinkCapabilities)) ||
        !TtWindCfgRead(ctx, pcie + TTWIND_PCIE_LINK_STATUS,
                       &report.LinkStatus,
                       sizeof(report.LinkStatus))) {
        return STATUS_DEVICE_DATA_ERROR;
    }

    RtlCopyMemory(out, &report, sizeof(report));
    *BytesWritten = sizeof(report);
    return STATUS_SUCCESS;
}
