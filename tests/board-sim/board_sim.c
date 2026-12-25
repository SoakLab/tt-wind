/* SPDX-License-Identifier: Apache-2.0 */
/*
 * board_sim.c - runs the driver's device start and stop path against a
 * simulated Blackhole card, wired once like a p100 and once like a p150.
 *
 * The card model follows Tenstorrent's public sources and not the driver's
 * own constants, so a wrong offset, a wrong register layout or an access to
 * a reserved range shows up as a failure:
 *
 *   tt-isa-documentation, BlackholeA0/PCIExpressTile/README.md
 *       BAR maps, which PCIe tile each board uses, NOC-to-host windows
 *   tt-isa-documentation, BlackholeA0/PCIExpressTile/HostToDeviceTLBs.md
 *       TLB window registers
 *   tt-isa-documentation, BlackholeA0/NoC/MemoryMap.md
 *       NOC_NODE_ID
 *   tt-system-firmware, soc/tenstorrent/tt_blackhole/include/status_reg.h
 *       boot status
 *
 * This checks which addresses the driver uses, and in which order. It says
 * nothing about how the real chip reacts to them.
 *
 * setup\build.ps1 runs this before it builds the driver. By hand, from an x64
 * Native Tools prompt in this directory:
 *
 *   mkdir build
 *   cl /nologo /W4 /WX /wd4201 /wd4324 /Istubs /I..\..\driver /Fobuild\
 *      /Febuild\board_sim.exe board_sim.c ..\..\driver\device.c
 *      ..\..\driver\arc.c ..\..\driver\tlb.c ..\..\driver\sysmem.c
 *   build\board_sim.exe
 */

#include "ttwind.h"
#include <stdio.h>

const GUID GUID_BUS_INTERFACE_STANDARD = { 0 };

/* --- Card ---------------------------------------------------------------- */

#define P150_X 2u  /* host on PCIe 0 */
#define P100_X 11u /* host on PCIe 1 */

#define BAR0_PHYS 0xF000000000ull
#define BAR0_SIZE 0x20000000ull  /* 512 MiB */
#define BAR2_PHYS 0xF020000000ull
#define BAR2_SIZE 0x100000ull    /* 1 MiB */
#define BAR4_PHYS 0xE800000000ull
#define BAR4_SIZE 0x800000000ull /* 32 GiB */

#define HOST_PHYS 0x300000000ull /* where the host buffer sits */
#define HOST_SIZE 0x10000000ull  /* 256 MiB, the driver's last fallback */

#define CSM           0x10000000u /* ARC memory holding the message queue */
#define CSM_SIZE      0x80000u
#define QUEUE_CONTROL 0x1002EE20u
#define QUEUE         0x1002F000u
#define QUEUE_ENTRIES 4u

typedef struct {
    const char *Name;
    UINT32 PcieX;
    UINT32 SubsystemId;
    UINT32 ReadyAtMs;    /* when the firmware finishes booting           */
    BOOLEAN ApbNotOnNoc; /* ARC registers read as zero over the NOC      */
    BOOLEAN Gone;        /* every read returns all ones                  */
    BOOLEAN NoNocIdPage; /* the driver cannot map the NOC_ID page        */
    UINT32 Route;        /* expected route to the ARC registers          */
    BOOLEAN SysmemOk;    /* expected: host memory reachable from the NOC */
} TEST_CASE;

static const TEST_CASE Cases[] = {
    /* name                              x       subsys ready  apb    gone   nopage route                     sysmem */
    { "p150a, firmware ready",           P150_X, 0x40,  0,     FALSE, FALSE, FALSE, TTWIND_ARC_ROUTE_NOC_LOW, TRUE  },
    { "p150a, firmware still booting",   P150_X, 0x40,  20000, FALSE, FALSE, FALSE, TTWIND_ARC_ROUTE_NONE,    TRUE  },
    { "p150a, ARC registers not on NOC", P150_X, 0x40,  0,     TRUE,  FALSE, FALSE, TTWIND_ARC_ROUTE_NONE,    TRUE  },
    { "p150a, card not answering",       P150_X, 0x40,  0,     FALSE, TRUE,  FALSE, TTWIND_ARC_ROUTE_NONE,    FALSE },
    { "p100a, firmware ready",           P100_X, 0x43,  0,     FALSE, FALSE, FALSE, TTWIND_ARC_ROUTE_NOC_LOW, TRUE  },
    { "p100a, ARC registers not on NOC", P100_X, 0x43,  0,     TRUE,  FALSE, FALSE, TTWIND_ARC_ROUTE_AXI,     TRUE  },
    { "board unknown, not on NOC",       P100_X, 0x43,  0,     TRUE,  FALSE, TRUE,  TTWIND_ARC_ROUTE_NONE,    FALSE },
};

static struct {
    const TEST_CASE *Case;
    UINT64 Now;               /* 100 ns units                            */
    UINT32 Tlb[0xA58 / 4];    /* BAR0 0x1FC00000: window configuration   */
    UINT32 Iatu[0x2000 / 4];  /* BAR2 0x1000: 16 regions, out and in     */
    UINT32 Csm[CSM_SIZE / 4];
    UINT32 Messages[16];      /* headers the firmware received, in order */
    UINT32 MessageCount;
    UINT32 ReservedHits;      /* p150: BAR0 0x1FE00000..0x1FFFFFFF       */
} Card;

static PUCHAR HostVa;
static struct { PUCHAR Va; UINT64 Phys; SIZE_T Length; } Maps[8];
static int Failures;

void SimFail(const char *What, const char *File, int Line)
{
    printf("    FAIL %s (%s:%d)\n", What, File, Line);
    Failures++;
}

#define CHECK(e) ((e) ? (void)0 : SimFail(#e, "board_sim.c", __LINE__))

static void Undocumented(const char *Where, UINT64 Address, BOOLEAN Write)
{
    printf("    FAIL undocumented %s: %s 0x%llX\n",
           Write ? "write" : "read", Where, Address);
    Failures++;
}

/* msg_queue_ready:1, hw_init_status:2 (1 = started, 2 = done) */
static UINT32 BootStatus(void)
{
    return Card.Now >= Card.Case->ReadyAtMs * 10000ull ? 0x5u : 0x2u;
}

/*
 * The firmware's side of the message queue. Header words: request write 0,
 * response read 1, request read 4, response write 5; then the request
 * slots, then the response slots, eight words each.
 */
static void RunFirmware(void)
{
    UINT32 *q = &Card.Csm[(QUEUE - CSM) / 4];

    while ((BootStatus() & 1) && q[4] != q[0]) {
        UINT32 *request = q + 8 + (q[4] % QUEUE_ENTRIES) * 8;
        UINT32 *response = q + 8 + (QUEUE_ENTRIES + q[5] % QUEUE_ENTRIES) * 8;

        if (Card.MessageCount < ARRAYSIZE(Card.Messages)) {
            Card.Messages[Card.MessageCount++] = request[0];
        }
        memset(response, 0, 32); /* header 0 = success */
        q[4] = (q[4] + 1) % (2 * QUEUE_ENTRIES);
        q[5] = (q[5] + 1) % (2 * QUEUE_ENTRIES);
    }
}

static void ArcRegister(UINT32 Offset, BOOLEAN Write, UINT32 *Value)
{
    if (!Write && Offset == 0x30408) {
        *Value = BootStatus();
    } else if (!Write && Offset == 0x3042C) {
        *Value = QUEUE_CONTROL;
    } else if (Write && Offset == 0xB0000) {
        RunFirmware(); /* MSI FIFO */
    } else if (Write && Offset == 0x30100 && *Value == 1u << 16) {
        RunFirmware(); /* ARC_MISC_CNTL, IRQ0 */
    } else {
        Undocumented("ARC register", Offset, Write);
    }
}

/* A device access to host memory, through the outbound iATU. */
static void HostAccess(UINT64 Address, BOOLEAN Write, UINT32 *Value)
{
    UINT32 n;

    for (n = 0; n < 16; n++) {
        const UINT32 *r = &Card.Iatu[n * 0x200 / 4]; /* outbound half */
        UINT64 base = r[2] | ((UINT64)r[3] << 32);
        UINT64 limit = r[4] | ((UINT64)r[8] << 32);
        UINT64 target = r[5] | ((UINT64)r[6] << 32);
        UINT64 phys = Address - base + target;

        if ((r[1] >> 31) && Address >= base && Address <= limit) {
            if (Write || phys < HOST_PHYS || phys + 4 > HOST_PHYS + HOST_SIZE) {
                break;
            }
            *Value = *(UINT32 *)(HostVa + (phys - HOST_PHYS));
            return;
        }
    }
    Undocumented("host address", Address, Write);
}

/* An access through TLB window 201, the one reserved for the kernel. */
static void WindowAccess(UINT32 Offset, BOOLEAN Write, UINT32 *Value)
{
    const UINT32 *r = &Card.Tlb[201 * 3];
    UINT64 low = r[0] | ((UINT64)r[1] << 32);
    UINT64 address = ((low & 0x7FFFFFFFFFFull) << 21) | Offset;
    UINT32 x = (UINT32)(low >> 43) & 0x3F;
    UINT32 y = (UINT32)(low >> 49) & 0x3F;

    /* Strict ordering (bits 70-71 = 1); NOC 0, unicast, not linked. */
    if (r[2] != 1u << 6) {
        Undocumented("window setting", r[2], Write);
    }

    if (x == 8 && y == 0 && address >= CSM && address < CSM + CSM_SIZE) {
        UINT32 *word = &Card.Csm[(address - CSM) / 4];

        if (Write) {
            *word = *Value;
        } else {
            *Value = *word;
        }
    } else if (x == 8 && y == 0 &&
               ((address >> 20) == 0x800 || (address >> 20) == 0x8800)) {
        if (!Card.Case->ApbNotOnNoc) {
            ArcRegister((UINT32)address & 0xFFFFF, Write, Value);
        } else if (!Write) {
            *Value = 0;
        }
    } else if (x == Card.Case->PcieX && y == 0 && (address >> 58) == 4) {
        HostAccess(address & ((1ull << 58) - 1), Write, Value);
    } else {
        printf("    tile (%u, %u): ", x, y);
        Undocumented("NOC address", address, Write);
    }
}

static void BarAccess(volatile ULONG *Register, BOOLEAN Write, UINT32 *Value)
{
    PUCHAR va = (PUCHAR)Register;
    UINT64 phys = 0;
    UINT32 offset;
    UINT32 i;

    Card.Now += 10; /* 1 us */

    for (i = 0; i < ARRAYSIZE(Maps); i++) {
        if (Maps[i].Va != NULL && va >= Maps[i].Va &&
            va + 4 <= Maps[i].Va + Maps[i].Length) {
            phys = Maps[i].Phys + (va - Maps[i].Va);
        }
    }

    if (phys >= BAR0_PHYS && phys < BAR0_PHYS + BAR0_SIZE) {
        offset = (UINT32)(phys - BAR0_PHYS);

        if (offset >= 0x1FE00000 && Card.Case->PcieX == P150_X) {
            Card.ReservedHits++;
            if (!Write) {
                *Value = 0xFFFFFFFFu;
            }
        } else if (Card.Case->Gone) {
            if (!Write) {
                *Value = 0xFFFFFFFFu;
            }
        } else if (offset >= 0x19200000 && offset < 0x19400000) {
            WindowAccess(offset - 0x19200000, Write, Value);
        } else if (offset >= 0x1FC00000 && offset < 0x1FC00A58) {
            if (Write) {
                Card.Tlb[(offset - 0x1FC00000) / 4] = *Value;
            } else {
                *Value = Card.Tlb[(offset - 0x1FC00000) / 4];
            }
        } else if (offset == 0x1FD04044 && !Write) {
            /* NOC_NODE_ID: x, y = 0, then the NOC's size, 17 by 12 */
            *Value = Card.Case->PcieX | (17u << 12) | (12u << 19);
        } else if (offset >= 0x1FF00000) {
            ArcRegister(offset - 0x1FF00000, Write, Value);
        } else {
            Undocumented("BAR0 offset", offset, Write);
        }
    } else if (phys >= BAR2_PHYS + 0x1000 && phys < BAR2_PHYS + 0x3000) {
        offset = (UINT32)(phys - BAR2_PHYS - 0x1000);

        if (Write) {
            Card.Iatu[offset / 4] = *Value;
        } else {
            *Value = Card.Iatu[offset / 4];
        }
    } else {
        Undocumented("address", phys, Write);
    }
}

/* --- Kernel and KMDF ------------------------------------------------------ */

ULONG READ_REGISTER_ULONG(volatile ULONG *Register)
{
    UINT32 value = 0;

    BarAccess(Register, FALSE, &value);
    return value;
}

VOID WRITE_REGISTER_ULONG(volatile ULONG *Register, ULONG Value)
{
    UINT32 value = Value;

    BarAccess(Register, TRUE, &value);
}

/* Reserved but not accessible, so a direct access would crash the test. */
PVOID MmMapIoSpaceEx(PHYSICAL_ADDRESS Phys, SIZE_T Length, ULONG Protect)
{
    UINT32 i;

    CHECK(Protect == (PAGE_READWRITE | PAGE_NOCACHE));
    if (Card.Case->NoNocIdPage && Phys.QuadPart == BAR0_PHYS + 0x1FD04000) {
        return NULL;
    }
    for (i = 0; i < ARRAYSIZE(Maps); i++) {
        if (Maps[i].Va == NULL) {
            Maps[i].Va = VirtualAlloc(NULL, Length, MEM_RESERVE, PAGE_NOACCESS);
            Maps[i].Phys = (UINT64)Phys.QuadPart;
            Maps[i].Length = Length;
            return Maps[i].Va;
        }
    }
    CHECK(!"out of map slots");
    return NULL;
}

VOID MmUnmapIoSpace(PVOID Va, SIZE_T Length)
{
    UINT32 i;

    for (i = 0; i < ARRAYSIZE(Maps); i++) {
        if (Maps[i].Va == Va && Maps[i].Length == Length) {
            VirtualFree(Va, 0, MEM_RELEASE);
            Maps[i].Va = NULL;
            return;
        }
    }
    CHECK(!"unmap of something not mapped");
}

ULONG64 KeQueryInterruptTime(VOID)
{
    return Card.Now;
}

NTSTATUS KeDelayExecutionThread(int Mode, BOOLEAN Alertable,
                                PLARGE_INTEGER Interval)
{
    CHECK(Mode == KernelMode && !Alertable && Interval->QuadPart < 0);
    Card.Now += (UINT64)-Interval->QuadPart;
    return STATUS_SUCCESS;
}

/* The larger sizes fail, as they can on a PC with fragmented memory. */
PVOID MmAllocateContiguousMemorySpecifyCacheNode(
    SIZE_T Bytes, PHYSICAL_ADDRESS Lowest, PHYSICAL_ADDRESS Highest,
    PHYSICAL_ADDRESS Boundary, int CacheType, NODE_REQUIREMENT Node)
{
    CHECK(Lowest.QuadPart == 0 && Boundary.QuadPart == 0 && Node == 0);
    CHECK(Highest.QuadPart == (1ll << 58) - 1 && CacheType == MmCached);
    if (Bytes != HOST_SIZE) {
        return NULL;
    }
    HostVa = VirtualAlloc(NULL, Bytes, MEM_RESERVE | MEM_COMMIT,
                          PAGE_READWRITE);
    return HostVa;
}

VOID MmFreeContiguousMemorySpecifyCache(PVOID Va, SIZE_T Bytes, int CacheType)
{
    CHECK(Va == HostVa && Bytes == HOST_SIZE && CacheType == MmCached);
    VirtualFree(Va, 0, MEM_RELEASE);
    HostVa = NULL;
}

PHYSICAL_ADDRESS MmGetPhysicalAddress(PVOID Va)
{
    PHYSICAL_ADDRESS phys;

    phys.QuadPart = HOST_PHYS + ((PUCHAR)Va - HostVa);
    return phys;
}

NTSTATUS IoGetDeviceNumaNode(PVOID Pdo, PUSHORT Node)
{
    UNREFERENCED_PARAMETER(Pdo);
    *Node = 0;
    return STATUS_SUCCESS;
}

VOID WdfWaitLockAcquire(WDFWAITLOCK Lock, PLONGLONG Timeout)
{
    CHECK(Timeout == NULL && !Lock->Held);
    Lock->Held = 1;
}

VOID WdfWaitLockRelease(WDFWAITLOCK Lock)
{
    CHECK(Lock->Held);
    Lock->Held = 0;
}

ULONG WdfCmResourceListGetCount(WDFCMRESLIST List)
{
    return List->Count;
}

PCM_PARTIAL_RESOURCE_DESCRIPTOR WdfCmResourceListGetDescriptor(
    WDFCMRESLIST List, ULONG Index)
{
    return &List->Items[Index];
}

static VOID InterfaceDereference(PVOID Context)
{
    UNREFERENCED_PARAMETER(Context);
}

static ULONG GetBusData(PVOID Context, ULONG Space, PVOID Buffer,
                        ULONG Offset, ULONG Length)
{
    PCI_COMMON_HEADER *header = Buffer;

    UNREFERENCED_PARAMETER(Context);
    CHECK(Space == 0 && Offset == 0 && Length == sizeof(*header));
    memset(header, 0, sizeof(*header));
    header->VendorID = 0x1E52;
    header->DeviceID = 0xB140;
    header->u.type0.SubVendorID = 0x1E52;
    header->u.type0.SubSystemID = (USHORT)Card.Case->SubsystemId;
    return Length;
}

NTSTATUS WdfFdoQueryForInterface(WDFDEVICE Device, const GUID *Type,
                                 PINTERFACE Interface, USHORT Size,
                                 USHORT Version, PVOID Data)
{
    BUS_INTERFACE_STANDARD *bus = (BUS_INTERFACE_STANDARD *)Interface;

    UNREFERENCED_PARAMETER(Device);
    CHECK(Type == &GUID_BUS_INTERFACE_STANDARD && Size == sizeof(*bus));
    CHECK(Version == 1 && Data == NULL);
    memset(bus, 0, sizeof(*bus));
    bus->InterfaceDereference = InterfaceDereference;
    bus->GetBusData = GetBusData;
    return STATUS_SUCCESS;
}

NTSTATUS WdfDeviceQueryProperty(WDFDEVICE Device, int Property, ULONG Length,
                                PVOID Buffer, PULONG ResultLength)
{
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(Property);
    memset(Buffer, 0, Length);
    *ResultLength = Length;
    return STATUS_SUCCESS;
}

NTSTATUS WdfRequestRetrieveOutputBuffer(WDFREQUEST Request, size_t Minimum,
                                        PVOID *Buffer, size_t *Length)
{
    CHECK(Length == NULL && Request->OutLength >= Minimum);
    *Buffer = Request->Out;
    return STATUS_SUCCESS;
}

/* Used only by user mappings and messages, which this test does not make. */
#define NOT_REACHED CHECK(!"reached code outside the start path")
PVOID WdfDeviceWdmGetPhysicalDevice(WDFDEVICE d) { return d; }
NTSTATUS WdfRequestRetrieveInputBuffer(WDFREQUEST r, size_t m, PVOID *b, size_t *l) { (void)r; (void)m; (void)l; *b = NULL; NOT_REACHED; return STATUS_NOT_IMPLEMENTED; }
WDFFILEOBJECT WdfRequestGetFileObject(WDFREQUEST r) { (void)r; NOT_REACHED; return NULL; }
NTSTATUS ZwOpenSection(PHANDLE s, ACCESS_MASK a, POBJECT_ATTRIBUTES o) { (void)s; (void)a; (void)o; NOT_REACHED; return STATUS_NOT_IMPLEMENTED; }
NTSTATUS ZwMapViewOfSection(HANDLE s, HANDLE p, PVOID *b, ULONG_PTR z, SIZE_T c, PLARGE_INTEGER o, PSIZE_T v, int i, ULONG t, ULONG w) { (void)s; (void)p; (void)b; (void)z; (void)c; (void)o; (void)v; (void)i; (void)t; (void)w; NOT_REACHED; return STATUS_NOT_IMPLEMENTED; }
NTSTATUS ZwClose(HANDLE h) { (void)h; NOT_REACHED; return STATUS_NOT_IMPLEMENTED; }
VOID KeStackAttachProcess(PRKPROCESS p, KAPC_STATE *s) { (void)p; (void)s; NOT_REACHED; }
VOID KeUnstackDetachProcess(KAPC_STATE *s) { (void)s; NOT_REACHED; }
PEPROCESS PsGetCurrentProcess(VOID) { NOT_REACHED; return NULL; }
PEPROCESS IoGetRequestorProcess(PIRP i) { (void)i; NOT_REACHED; return NULL; }
PIRP WdfRequestWdmGetIrp(WDFREQUEST r) { (void)r; NOT_REACHED; return NULL; }
PVOID ExAllocatePool2(ULONG64 f, SIZE_T b, ULONG t) { (void)f; (void)b; (void)t; NOT_REACHED; return NULL; }
VOID ExFreePoolWithTag(PVOID p, ULONG t) { (void)p; (void)t; NOT_REACHED; }
ULONG RtlFindClearBitsAndSet(PRTL_BITMAP b, ULONG c, ULONG h) { (void)b; (void)c; (void)h; NOT_REACHED; return 0xFFFFFFFFu; }
VOID RtlClearBit(PRTL_BITMAP b, ULONG n) { (void)b; (void)n; NOT_REACHED; }
BOOLEAN TtWindTlbHasMappings(PTTWIND_DEVICE_CONTEXT c, INT32 i) { (void)c; (void)i; NOT_REACHED; return FALSE; }
NTSTATUS TtWindCreateUserMapping(WDFDEVICE d, WDFREQUEST r, PHYSICAL_ADDRESS p, SIZE_T l, UINT32 c, INT32 t, PVOID *v) { (void)d; (void)r; (void)p; (void)l; (void)c; (void)t; *v = NULL; NOT_REACHED; return STATUS_NOT_IMPLEMENTED; }
VOID TtWindRevokeAllMappings(WDFDEVICE d) { (void)d; }

/* --- Test ------------------------------------------------------------------ */

static void AddMemory(struct SIM_RESOURCES *List, UINT64 Start, UINT64 Size)
{
    CM_PARTIAL_RESOURCE_DESCRIPTOR *item = &List->Items[List->Count++];

    item->u.Memory.Start.QuadPart = (LONGLONG)Start;
    if (Size <= 0xFFFFFFFFull) {
        item->Type = CmResourceTypeMemory;
        item->u.Memory.Length = (ULONG)Size;
    } else {
        item->Type = CmResourceTypeMemoryLarge;
        item->Flags = CM_RESOURCE_MEMORY_LARGE_40;
        item->u.Memory40.Length40 = (ULONG)(Size >> 8);
    }
}

static void RunCase(const TEST_CASE *Case)
{
    static TTWIND_DEVICE_CONTEXT ctx;
    struct SIM_LOCK arcLock = { 0 }, stateLock = { 0 };
    struct SIM_RESOURCES resources = { 0 };
    struct SIM_REQUEST request;
    TTWIND_ARC_STATUS_OUT arc;
    TTWIND_SYSMEM_STATUS_OUT sysmem;
    WDFDEVICE device = (WDFDEVICE)&ctx;
    BOOLEAN talks = Case->Route != TTWIND_ARC_ROUTE_NONE;
    size_t written;
    int before = Failures;
    UINT32 i;

    memset(&Card, 0, sizeof(Card));
    Card.Case = Case;
    Card.Csm[(QUEUE_CONTROL - CSM) / 4] = QUEUE;
    Card.Csm[(QUEUE_CONTROL - CSM) / 4 + 1] = QUEUE_ENTRIES;

    memset(&ctx, 0, sizeof(ctx));
    ctx.ArcLock = &arcLock;
    ctx.StateLock = &stateLock;
    AddMemory(&resources, BAR0_PHYS, BAR0_SIZE);
    AddMemory(&resources, BAR2_PHYS, BAR2_SIZE);
    AddMemory(&resources, BAR4_PHYS, BAR4_SIZE);
    resources.Items[resources.Count++].Type = CmResourceTypeInterrupt;

    /* Start, as PnP does when the driver is installed. */
    CHECK(NT_SUCCESS(TtWindEvtDevicePrepareHardware(device, &resources,
                                                    &resources)));
    CHECK(ctx.BarCount == 3 && ctx.Bars[2].Size == BAR4_SIZE);
    CHECK(ctx.SubsystemId == Case->SubsystemId);
    CHECK(NT_SUCCESS(TtWindEvtDeviceSelfManagedIoInit(device)));
    CHECK(ctx.ArcRoute == Case->Route);
    CHECK(Card.MessageCount == (talks ? 2u : 0u));
    if (talks) {
        CHECK(Card.Messages[0] == 0xA0);       /* ASIC state 0            */
        CHECK(Card.Messages[1] == 0x7FFE0F21); /* power on, 15 flags valid */
    }
    CHECK(Card.Now < 3 * 10000000ull); /* never holds PnP for long */

    /* What "ttwind-info arcstatus" and "ttwind-info sysmem" report. */
    request.Out = &arc;
    request.OutLength = sizeof(arc);
    CHECK(TtWindIoctlArcStatus(device, &request, &written) == STATUS_SUCCESS);
    CHECK(arc.Route == Case->Route);
    CHECK((arc.Stage == TTWIND_ARC_STAGE_QUEUE_OK) == talks);
    if (Case->PcieX == P150_X) {
        CHECK(arc.BootStatusAxi == 0xFFFFFFFFu);
    }
    request.Out = &sysmem;
    request.OutLength = sizeof(sysmem);
    CHECK(TtWindIoctlSysmemStatus(device, &request, &written) ==
          STATUS_SUCCESS);
    CHECK((sysmem.Verified != 0) == Case->SysmemOk);
    if (Case->SysmemOk) {
        CHECK(sysmem.PcieTileX == Case->PcieX);
    }

    /* Stop, as at shutdown or when the driver is removed. */
    Card.MessageCount = 0;
    CHECK(NT_SUCCESS(TtWindEvtDeviceSelfManagedIoSuspend(device)));
    if (talks) {
        CHECK(Card.MessageCount == 2);
        CHECK(Card.Messages[0] == 0x00000F21); /* power off    */
        CHECK(Card.Messages[1] == 0xA3);       /* ASIC state 3 */
    }
    CHECK(NT_SUCCESS(TtWindEvtDeviceReleaseHardware(device, &resources)));
    for (i = 0; i < ARRAYSIZE(Maps); i++) {
        CHECK(Maps[i].Va == NULL);
    }
    CHECK(HostVa == NULL && !arcLock.Held && !stateLock.Held);

    /* The point of the test. */
    CHECK(Card.ReservedHits == 0);

    printf("%-4s %-34s route %u, reserved range touched %u times\n",
           Failures == before ? "ok" : "FAIL", Case->Name, arc.Route,
           Card.ReservedHits);
}

int main(void)
{
    UINT32 i;

    for (i = 0; i < ARRAYSIZE(Cases); i++) {
        RunCase(&Cases[i]);
    }
    printf("%d failure(s)\n", Failures);
    return Failures != 0;
}
