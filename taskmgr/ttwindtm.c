// SPDX-License-Identifier: Apache-2.0
//
// ttwindtm.sys - shows a Tenstorrent card in the Windows Task Manager.
//
// Task Manager lists only what the graphics kernel (dxgkrnl) manages. The
// driver of the card, ttwind.sys, is not part of that, and programs talk to
// it directly. This second driver is: a compute-only (MCDM) adapter without
// hardware of its own. It never touches the card. Once a second it asks
// ttwind.sys for the card's telemetry, over the kind of handle that only
// watches, and hands the numbers on. There is one such adapter per card; the
// helper program makes them and tells each one which card is its own.
//
// Task Manager's percentage is the share of time the busiest engine is busy.
// Work for the card does not pass through here, so there is one engine,
// "Compute", which is kept busy for the share of time that the cores of the
// card compute. A helper program has to submit one packet per PERIOD_MS for
// that; what is in the packet does not matter. The memory of the card is a
// segment that nothing is stored in; the helper program fills it as far as
// the memory of the card is in use.
//
// The engine runs in software, on a thread of its own. Nothing here reads or
// writes memory through the page tables that Windows sets up for the adapter.

#include <initguid.h>
#include <ntddk.h>
#include <ntstrsafe.h>
#include <dispmprt.h>
#include "..\driver\ttwind_ioctl.h"
#include "ttwindtm.h"

#define TAG         'mTtT'
#define PERIOD_MS   TTWINDTM_PERIOD_MS
#define QUEUE       64          // more than Windows ever has waiting

// The segments. Windows puts system memory after those of the driver: with
// one segment it is 2, as in Microsoft's compute-only sample
// (github.com/microsoft/graphics-driver-samples, compute-only-sample).
enum { SEGMENT_APERTURE = 1, SEGMENT_CARD, SEGMENTS = SEGMENT_CARD, SEGMENT_SYSTEM };

// A bank of the card's memory without its top 16 MiB, which the network on the
// chip cannot reach (tt-isa-documentation, BlackholeA0/DRAMTiles).
#define BANK_BYTES 0xFF000000ull

// Values Windows does not explain, from the same sample.
#define APERTURE_BASE 0xC0000000ull
#define APERTURE_CPU_ADDRESS 0xFFFFFFFE00000000ull

#define APERTURE_SIZE (16u * 1024 * 1024)
#define PAGE_TABLE_BITS 10      // two levels: 32-bit GPU addresses
#define PAGE_TABLE_BYTES ((1u << PAGE_TABLE_BITS) * sizeof(DXGK_PTE))
#define MAX_ALLOCATION (1ull << 30)

// The engines: each is a graph in Task Manager, in this order. The number at
// the top there is that of the busiest one, so all of them are at 0 when the
// card has nothing to do. Windows' own paging work shares the first, or an
// engine that never does anything would be there as well.
enum { NODE_COMPUTE, NODE_MEMORY_READ, NODE_MEMORY_WRITE, NODE_TO_CARD, NODE_FROM_CARD, NODES };
C_ASSERT(NODES == TTWINDTM_ENGINES);

// The firmware's telemetry tags used here: telemetry.h in tenstorrent's
// tt-system-firmware, the same numbers as in tools/ttwind-monitor.
enum { TagVoltage = 6, TagTemperature = 11, TagClock = 14, TagMemorySpeed = 23,
       TagMemoryChips = 36, TagFanRpm = 41, TagPowerLimit = 53, TagPower = 54, TagClockLimit = 63 };

typedef struct {
    UINT Fence;
    BOOLEAN Timed;              // from a program, not from Windows itself
} PACKET;

typedef struct _ADAPTER ADAPTER;

typedef struct {
    ADAPTER *Adapter;
    UINT Ordinal;
    PKTHREAD Thread;
    KEVENT Wake;                // something below has changed
    KEVENT ResetDone;
    KSPIN_LOCK Lock;            // guards the rest
    PACKET Queue[QUEUE];
    UINT Head, Count;
    UINT LastSubmitted, LastCompleted;
    UINT PreemptFence;
    BOOLEAN Preempt, Reset, Exit;
    volatile LONG LoadPerMille; // written by the poller alone
    LONGLONG Owed;              // busy time still due, in 100 ns
    DXGKARGCB_NOTIFY_INTERRUPT_DATA Notice;     // only the node's thread
} NODE;

struct _ADAPTER {
    WCHAR Card[TTWINDTM_LINK_CHARS];    // from AddDevice on; the rest is set up by StartDevice
    DXGKRNL_INTERFACE Dxgk;
    NODE Nodes[NODES];
    PKTHREAD Poller;
    KEVENT StopPolling;
    BOOLEAN Started;
    // Written by the poller alone; each is read as one value.
    volatile LONG PowerPerMille, Temperature, ClockMhz, MaxClockMhz, MilliVolts, FanRpm;
    volatile LONG64 MemoryUsed;
    UINT64 MemorySize;          // set by StartDevice
    TTWIND_TRAFFIC_OUT Traffic; // what the card said last, and when; only the poller's
    ULONG64 TrafficTime;
};

// ---- telemetry ----

typedef struct {
    TTWIND_TELEMETRY_OUT Telemetry;
    TTWIND_USE Use;
    TTWIND_TRAFFIC_OUT Traffic;
    TTWIND_LINK_STATUS_OUT Link;
    BOOLEAN HasTraffic;
} ANSWERS;

static BOOLEAN Ask(HANDLE Card, ULONG Code, PVOID Out, ULONG Size)
{
    IO_STATUS_BLOCK io;

    return NT_SUCCESS(ZwDeviceIoControlFile(Card, NULL, NULL, NULL, &io, Code, NULL, 0, Out, Size))
        && io.Information == Size;
}

static NTSTATUS AskCard(PCWSTR Link, ANSWERS *A)
{
    WCHAR name[300];
    UNICODE_STRING path;
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK io;
    HANDLE file;
    NTSTATUS status = RtlStringCbPrintfW(name, sizeof name, L"%ws%ws", Link, TTWIND_MONITOR_SUFFIX);

    if (!NT_SUCCESS(status)) {
        return status;
    }
    RtlInitUnicodeString(&path, name);
    InitializeObjectAttributes(&attributes, &path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);

    // Opened anew each time: a handle kept open would get in the way of
    // updating or removing the driver of the card.
    status = ZwCreateFile(&file, FILE_READ_DATA | SYNCHRONIZE, &attributes, &io, NULL, 0,
                          FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    if (!Ask(file, IOCTL_TTWIND_TELEMETRY, &A->Telemetry, sizeof A->Telemetry)) {
        status = STATUS_DEVICE_NOT_READY;
    }
    // New in 100.4.7.0; with an earlier driver of the card it stays at 0.
    if (!Ask(file, IOCTL_TTWIND_GET_USE, &A->Use, sizeof A->Use)) {
        RtlZeroMemory(&A->Use, sizeof A->Use);
    }
    // And this in 100.4.8.0.
    A->HasTraffic = Ask(file, IOCTL_TTWIND_TRAFFIC, &A->Traffic, sizeof A->Traffic)
        && Ask(file, IOCTL_TTWIND_LINK_STATUS, &A->Link, sizeof A->Link);
    ZwClose(file);
    return status;
}

static ULONG Value(const TTWIND_TELEMETRY_OUT *T, UINT Tag, ULONG Missing)
{
    return (T->Valid >> Tag) & 1 ? T->Values[Tag] : Missing;
}

static LONG Share(ULONG64 Part, ULONG64 Whole)
{
    return Whole ? (LONG)min(1000, Part * 1000 / Whole) : 0;
}

// Bytes a second that the slot can move in one direction. A lane does 2.5,
// 5, 8, 16 or 32 GT/s; two bits of ten, then of 130, are not data.
static ULONG64 LinkSpeed(const TTWIND_LINK_STATUS_OUT *L)
{
    static const USHORT lane[] = { 0, 250, 500, 985, 1969, 3938 };  // MB/s
    UINT generation = L->LinkStatus & 0xf, width = L->LinkStatus >> 4 & 0x3f;

    return generation < ARRAYSIZE(lane) ? lane[generation] * 1000000ull * width : 0;
}

// The same for the memory: 32 lines to each chip, and the firmware says how
// many Mbit a second pass through one line.
static ULONG64 MemorySpeed(const TTWIND_TELEMETRY_OUT *T)
{
    return Value(T, TagMemorySpeed, 0) * 4000000ull * RtlNumberOfSetBitsUlongPtr(Value(T, TagMemoryChips, 0xff) & 0xff);
}

// How busy the ways into the card and into its memory were since last time.
static void PollTraffic(ADAPTER *A, const ANSWERS *N)
{
    ULONG64 now = KeQueryInterruptTime(), passed = (now - A->TrafficTime) / 10000; // ms
    const TTWIND_TRAFFIC_OUT *t = &N->Traffic, *last = &A->Traffic;
    BOOLEAN known = N->HasTraffic && A->TrafficTime && passed;
    // Bytes that could have passed. 64-bit numbers hold this for a month.
    ULONG64 link = known ? LinkSpeed(&N->Link) / 1000 * passed : 0;
    ULONG64 memory = known ? MemorySpeed(&N->Telemetry) / 1000 * passed : 0;

    A->Nodes[NODE_MEMORY_READ].LoadPerMille = Share((t->WordsFromMemory - last->WordsFromMemory) * TTWIND_TRAFFIC_WORD_BYTES, memory);
    A->Nodes[NODE_MEMORY_WRITE].LoadPerMille = Share((t->WordsToMemory - last->WordsToMemory) * TTWIND_TRAFFIC_WORD_BYTES, memory);
    A->Nodes[NODE_TO_CARD].LoadPerMille = Share((t->WordsToCard - last->WordsToCard) * TTWIND_TRAFFIC_WORD_BYTES, link);
    A->Nodes[NODE_FROM_CARD].LoadPerMille = Share((t->WordsFromCard - last->WordsFromCard) * TTWIND_TRAFFIC_WORD_BYTES, link);
    A->Traffic = *t;
    A->TrafficTime = N->HasTraffic ? now : 0;
}

static void Poll(ADAPTER *A)
{
    ANSWERS answers = { 0 };
    TTWIND_TELEMETRY_OUT *t = &answers.Telemetry;

#ifdef TTWINDTM_DEMO
    // Made-up numbers, for a test PC without a card.
    LARGE_INTEGER now;
    KeQuerySystemTime(&now);
    // Every made-up card is at another point of the same curve.
    ULONG limit = (ULONG)((now.QuadPart / 10000000 + (A->Card[0] ? A->Card[wcslen(A->Card) - 5] : 0) * 9) % 40);
    limit = limit < 20 ? limit : 40 - limit;
    t->Valid = 1ull << TagTemperature | 1ull << TagMemorySpeed | 1ull << TagClock | 1ull << TagPower | 1ull << TagPowerLimit | 1ull << TagClockLimit;
    answers.Use.BusyPerMille = limit * 50;
    answers.Use.MemoryUsed = limit * 1500000000ull;
    t->Values[TagClockLimit] = 1350;
    t->Values[TagPower] = 110 + limit * 9;
    t->Values[TagPowerLimit] = 300;
    t->Values[TagTemperature] = (50 + limit) << 16;
    t->Values[TagClock] = 800 + limit * 25;
    t->Values[TagMemorySpeed] = 16000;
    answers.Link.LinkStatus = 16 << 4 | 4;
    answers.HasTraffic = TRUE;
    answers.Traffic = A->Traffic;
    answers.Traffic.WordsFromMemory += limit * 300000000ull;
    answers.Traffic.WordsToMemory += limit * 100000000ull;
    answers.Traffic.WordsToCard += (20 - limit) * 20000000ull;
    answers.Traffic.WordsFromCard += limit * 5000000ull;
#else
    if (!NT_SUCCESS(AskCard(A->Card, &answers))) {
        RtlZeroMemory(&answers, sizeof answers);    // no card: everything reads 0
    }
#endif
    PollTraffic(A, &answers);
    A->PowerPerMille = Share(Value(t, TagPower, 0), Value(t, TagPowerLimit, 0));
    A->Nodes[NODE_COMPUTE].LoadPerMille = (LONG)min(answers.Use.BusyPerMille, 1000);
    A->MemoryUsed = (LONG64)min(answers.Use.MemoryUsed, A->MemorySize);
    A->Temperature = (LONG)max(0, (LONG64)(LONG)Value(t, TagTemperature, 0) * 10 / 65536);
    A->ClockMhz = (LONG)Value(t, TagClock, 0);
    A->MaxClockMhz = (LONG)Value(t, TagClockLimit, 0);
    A->MilliVolts = (LONG)Value(t, TagVoltage, 0);
    A->FanRpm = (LONG)Value(t, TagFanRpm, 0);
}

static KSTART_ROUTINE Poller;
static void Poller(PVOID Context)
{
    ADAPTER *a = Context;
    LARGE_INTEGER second = { .QuadPart = -10000000 };

    do {
        Poll(a);
    } while (KeWaitForSingleObject(&a->StopPolling, Executive, KernelMode, FALSE, &second) == STATUS_TIMEOUT);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

// ---- the engine ----

static KSYNCHRONIZE_ROUTINE Announce;
static BOOLEAN Announce(PVOID Context)
{
    NODE *n = Context;
    DXGKRNL_INTERFACE *dxgk = &n->Adapter->Dxgk;

    dxgk->DxgkCbNotifyInterrupt(dxgk->DeviceHandle, &n->Notice);
    return dxgk->DxgkCbQueueDpc(dxgk->DeviceHandle);
}

// Windows wants to hear this at the level of the adapter's interrupt.
static void Notify(NODE *N)
{
    DXGKRNL_INTERFACE *dxgk = &N->Adapter->Dxgk;
    BOOLEAN queued;
    NTSTATUS status = dxgk->DxgkCbSynchronizeExecution(dxgk->DeviceHandle, Announce, N, 0, &queued);

    if (!NT_SUCCESS(status)) {
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL, "ttwindtm: node %u, notice %u failed: %08x\n",
                   N->Ordinal, N->Notice.InterruptType, status);
    }
}

static void NotifyCompleted(NODE *N, UINT Fence)
{
    RtlZeroMemory(&N->Notice, sizeof N->Notice);
    N->Notice.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;
    N->Notice.DmaCompleted.SubmissionFenceId = Fence;
    N->Notice.DmaCompleted.NodeOrdinal = N->Ordinal;
    Notify(N);
}

static void NotifyPreempted(NODE *N, UINT PreemptFence, UINT LastCompleted)
{
    RtlZeroMemory(&N->Notice, sizeof N->Notice);
    N->Notice.InterruptType = DXGK_INTERRUPT_DMA_PREEMPTED;
    N->Notice.DmaPreempted.PreemptionFenceId = PreemptFence;
    N->Notice.DmaPreempted.LastCompletedFenceId = LastCompleted;
    N->Notice.DmaPreempted.NodeOrdinal = N->Ordinal;
    Notify(N);
}

static BOOLEAN Interrupted(NODE *N)
{
    return *(volatile BOOLEAN *)&N->Preempt || *(volatile BOOLEAN *)&N->Reset || *(volatile BOOLEAN *)&N->Exit;
}

// Stays busy for the engine's share of the time. The timer is coarse,
// so what one packet runs too long or too short, the next ones make up for.
static void RunPacket(NODE *N)
{
    LARGE_INTEGER wait;
    ULONG64 start = KeQueryInterruptTimePrecise(&(ULONG64){ 0 });

    N->Owed = min(N->Owed + (LONGLONG)N->LoadPerMille * PERIOD_MS * 10, PERIOD_MS * 10000ll);
    if (N->Owed <= 0 || N->Count > 1) {
        return;                 // nothing due, or falling behind
    }
    wait.QuadPart = -N->Owed;
    while (!Interrupted(N) && KeWaitForSingleObject(&N->Wake, Executive, KernelMode, FALSE, &wait) != STATUS_TIMEOUT) {
        // woken by another submission: wait for the rest
        wait.QuadPart = (LONGLONG)(KeQueryInterruptTimePrecise(&(ULONG64){ 0 }) - start) - N->Owed;
        if (wait.QuadPart >= 0) {
            break;
        }
    }
    N->Owed -= (LONGLONG)(KeQueryInterruptTimePrecise(&(ULONG64){ 0 }) - start);
}

static KSTART_ROUTINE NodeThread;
static void NodeThread(PVOID Context)
{
    NODE *n = Context;
    KIRQL irql;

    for (;;) {
        PACKET packet = { 0 };
        UINT preempt, last;
        enum { DO_NOTHING, DO_RUN, DO_PREEMPT, DO_RESET, DO_EXIT } todo = DO_NOTHING;

        KeAcquireSpinLock(&n->Lock, &irql);
        if (n->Exit) {
            todo = DO_EXIT;
        } else if (n->Reset) {
            // Windows takes everything submitted so far as finished.
            n->Reset = n->Preempt = FALSE;
            n->Count = 0;
            n->LastCompleted = n->LastSubmitted;
            todo = DO_RESET;
        } else if (n->Preempt) {
            n->Preempt = FALSE;
            n->Count = 0;       // Windows submits these again
            todo = DO_PREEMPT;
        } else if (n->Count) {
            packet = n->Queue[n->Head];
            n->Head = (n->Head + 1) % QUEUE;
            n->Count--;
            todo = DO_RUN;
        }
        preempt = n->PreemptFence;
        last = n->LastCompleted;
        KeReleaseSpinLock(&n->Lock, irql);

        switch (todo) {
        case DO_NOTHING:
            KeWaitForSingleObject(&n->Wake, Executive, KernelMode, FALSE, NULL);
            break;
        case DO_RUN:
            if (packet.Timed) {
                RunPacket(n);
            }
            KeAcquireSpinLock(&n->Lock, &irql);
            if (n->Reset) {     // hopeless by now; the reset accounts for it
                KeReleaseSpinLock(&n->Lock, irql);
                break;
            }
            n->LastCompleted = packet.Fence;
            KeReleaseSpinLock(&n->Lock, irql);
            NotifyCompleted(n, packet.Fence);
            break;
        case DO_PREEMPT:
            NotifyPreempted(n, preempt, last);
            break;
        case DO_RESET:
            KeSetEvent(&n->ResetDone, IO_NO_INCREMENT, FALSE);
            break;
        case DO_EXIT:
            PsTerminateSystemThread(STATUS_SUCCESS);
        }
    }
}

static NTSTATUS Submit(ADAPTER *A, UINT Ordinal, UINT Fence, BOOLEAN Timed)
{
    NODE *n;
    KIRQL irql;

    if (Ordinal >= NODES) {
        return STATUS_INVALID_PARAMETER;
    }
    n = &A->Nodes[Ordinal];
    KeAcquireSpinLock(&n->Lock, &irql);
    if (n->Count == QUEUE) {
        // Fences complete in order, so the last packet can stand for both.
        n->Queue[(n->Head + n->Count - 1) % QUEUE].Fence = Fence;
    } else {
        n->Queue[(n->Head + n->Count) % QUEUE] = (PACKET){ Fence, Timed };
        n->Count++;
    }
    n->LastSubmitted = Fence;
    KeReleaseSpinLock(&n->Lock, irql);
    KeSetEvent(&n->Wake, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

static UINT ResetNode(NODE *N)
{
    KIRQL irql;
    UINT last;

    KeClearEvent(&N->ResetDone);
    KeAcquireSpinLock(&N->Lock, &irql);
    N->Reset = TRUE;
    last = N->LastSubmitted;
    KeReleaseSpinLock(&N->Lock, irql);
    KeSetEvent(&N->Wake, IO_NO_INCREMENT, FALSE);
    KeWaitForSingleObject(&N->ResetDone, Executive, KernelMode, FALSE, NULL);
    return last;
}

static NTSTATUS StartThread(PKSTART_ROUTINE Routine, PVOID Context, PKTHREAD *Thread)
{
    OBJECT_ATTRIBUTES attributes;
    HANDLE handle;
    NTSTATUS status;

    InitializeObjectAttributes(&attributes, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    status = PsCreateSystemThread(&handle, THREAD_ALL_ACCESS, &attributes, NULL, NULL, Routine, Context);
    if (NT_SUCCESS(status)) {
        // Cannot fail for a kernel handle that was just made.
        status = ObReferenceObjectByHandle(handle, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID *)Thread, NULL);
        ZwClose(handle);
    }
    return status;
}

static void JoinThread(PKTHREAD *Thread, PKEVENT Wake)
{
    if (*Thread) {
        KeSetEvent(Wake, IO_NO_INCREMENT, FALSE);
        KeWaitForSingleObject(*Thread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(*Thread);
        *Thread = NULL;
    }
}

// ---- the adapter ----

static DXGKDDI_ADD_DEVICE AddDevice;
static NTSTATUS AddDevice(IN_CONST_PDEVICE_OBJECT Device, OUT_PPVOID Context)
{
    ADAPTER *a = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(ADAPTER), TAG);
    DEVPROPTYPE type;
    ULONG size;
    NTSTATUS status;

    if (!a) {
        return STATUS_NO_MEMORY;
    }
    status = IoGetDevicePropertyData((PDEVICE_OBJECT)Device, &DEVPKEY_TTWindTM_Card, LOCALE_NEUTRAL, 0,
                                     sizeof a->Card - sizeof(WCHAR), a->Card, &size, &type);
    if (NT_SUCCESS(status) && (type != DEVPROP_TYPE_STRING || wcsncmp(a->Card, L"\\\\?\\", 4))) {
        status = STATUS_INVALID_PARAMETER;
    }
    if (!NT_SUCCESS(status)) {          // not made by the helper
        ExFreePoolWithTag(a, TAG);
        return status;
    }
    a->Card[1] = L'?';                  // \\?\ is \??\ inside the kernel
    *Context = a;
    return STATUS_SUCCESS;
}

static DXGKDDI_REMOVE_DEVICE RemoveDevice;
static NTSTATUS RemoveDevice(IN_CONST_PVOID Context)
{
    ExFreePoolWithTag(Context, TAG);
    return STATUS_SUCCESS;
}

static DXGKDDI_STOP_DEVICE StopDevice;
static NTSTATUS StopDevice(IN_CONST_PVOID Context)
{
    ADAPTER *a = Context;
    KIRQL irql;

    if (!a->Started) {
        return STATUS_SUCCESS;
    }
    a->Started = FALSE;
    JoinThread(&a->Poller, &a->StopPolling);
    for (UINT i = 0; i < NODES; i++) {
        KeAcquireSpinLock(&a->Nodes[i].Lock, &irql);
        a->Nodes[i].Exit = TRUE;
        KeReleaseSpinLock(&a->Nodes[i].Lock, irql);
        JoinThread(&a->Nodes[i].Thread, &a->Nodes[i].Wake);
    }
    return STATUS_SUCCESS;
}

static DXGKDDI_START_DEVICE StartDevice;
static NTSTATUS StartDevice(IN_CONST_PVOID Context, IN_PDXGK_START_INFO Info, IN_PDXGKRNL_INTERFACE Dxgk,
                            OUT_PULONG Sources, OUT_PULONG Children)
{
    ADAPTER *a = Context;
    NTSTATUS status = STATUS_SUCCESS;

    UNREFERENCED_PARAMETER(Info);
    *Sources = *Children = 0;   // no display outputs
    RtlZeroMemory(&a->Dxgk, sizeof *a - FIELD_OFFSET(ADAPTER, Dxgk));
    a->Dxgk = *Dxgk;
    // Banks of memory on the board: 7 on a p100a, 8 on the others. Not asked
    // of the card, which may start later than this device when the PC does.
    a->MemorySize = (wcsstr(a->Card, L"SUBSYS_00431E52") || wcsstr(a->Card, L"subsys_00431e52") ? 7 : 8) * BANK_BYTES;
    a->Started = TRUE;
    KeInitializeEvent(&a->StopPolling, NotificationEvent, FALSE);
    for (UINT i = 0; i < NODES; i++) {
        NODE *n = &a->Nodes[i];
        n->Adapter = a;
        n->Ordinal = i;
        KeInitializeSpinLock(&n->Lock);
        KeInitializeEvent(&n->Wake, SynchronizationEvent, FALSE);
        KeInitializeEvent(&n->ResetDone, NotificationEvent, FALSE);
    }
    for (UINT i = 0; i < NODES && NT_SUCCESS(status); i++) {
        status = StartThread(NodeThread, &a->Nodes[i], &a->Nodes[i].Thread);
    }
    if (NT_SUCCESS(status)) {
        status = StartThread(Poller, a, &a->Poller);
    }
    if (!NT_SUCCESS(status)) {
        StopDevice(a);
    }
    return status;
}

static NTSTATUS FillCaps(DXGK_DRIVERCAPS *C)
{
    RtlZeroMemory(C, sizeof *C);
    C->HighestAcceptableAddress.QuadPart = -1;
    C->WDDMVersion = DXGKDDI_WDDMv2_6;
    C->MiscCaps.ComputeOnly = 1;
    C->GpuEngineTopology.NbAsymetricProcessingNodes = NODES;
    C->SchedulingCaps.MultiEngineAware = 1;
    C->SchedulingCaps.PreemptionAware = 1;
    C->SchedulingCaps.LowIrqlPreemptCommand = 1;
    C->MemoryManagementCaps.VirtualAddressingSupported = 1;
    C->MemoryManagementCaps.GpuMmuSupported = 1;
    C->MemoryManagementCaps.ParavirtualizationSupported = 1;
    C->MemoryManagementCaps.PagingNode = NODE_COMPUTE;
    C->PreemptionCaps.GraphicsPreemptionGranularity = D3DKMDT_GRAPHICS_PREEMPTION_DMA_BUFFER_BOUNDARY;
    C->PreemptionCaps.ComputePreemptionGranularity = D3DKMDT_COMPUTE_PREEMPTION_DMA_BUFFER_BOUNDARY;
    C->SupportPerEngineTDR = TRUE;
    return STATUS_SUCCESS;
}

// Windows asks twice: first for the number of segments, then for them.
static NTSTATUS FillSegments(const ADAPTER *A, DXGK_QUERYSEGMENTOUT4 *S)
{
    if (!S->pSegmentDescriptor) {
        S->NbSegment = SEGMENTS;
        return STATUS_SUCCESS;
    }
    DXGK_SEGMENTDESCRIPTOR4 *d = (DXGK_SEGMENTDESCRIPTOR4 *)S->pSegmentDescriptor;
    RtlZeroMemory(d, sizeof *d);
    d->Flags.Aperture = 1;
    d->Flags.CpuVisible = 1;
    d->Flags.CacheCoherent = 1;
    d->Flags.PreservedDuringStandby = 1;
    d->Flags.PreservedDuringHibernate = 1;
    d->BaseAddress.QuadPart = APERTURE_BASE;
    d->CpuTranslatedAddress.QuadPart = (LONGLONG)APERTURE_CPU_ADDRESS;
    d->Size = APERTURE_SIZE;
    d->CommitLimit = APERTURE_SIZE;
    // "Dedicated memory" in Task Manager.
    d = (DXGK_SEGMENTDESCRIPTOR4 *)(S->pSegmentDescriptor + S->SegmentDescriptorStride);
    RtlZeroMemory(d, sizeof *d);
    d->Flags.PreservedDuringStandby = 1;
    d->Flags.PreservedDuringHibernate = 1;
    d->Size = d->CommitLimit = A->MemorySize;
    S->PagingBufferSegmentId = 0;
    S->PagingBufferSize = PAGE_SIZE;
    S->PagingBufferPrivateDataSize = sizeof(PACKET);
    return STATUS_SUCCESS;
}

static DXGKDDI_QUERYADAPTERINFO QueryAdapterInfo;
static NTSTATUS QueryAdapterInfo(IN_CONST_HANDLE Adapter, IN_CONST_PDXGKARG_QUERYADAPTERINFO Q)
{
    ADAPTER *a = Adapter;
    void *out = Q->pOutputData;

#define NEED(type) if (Q->OutputDataSize < sizeof(type)) return STATUS_BUFFER_TOO_SMALL
    switch (Q->Type) {
    case DXGKQAITYPE_DRIVERCAPS:
        NEED(DXGK_DRIVERCAPS);
        return FillCaps(out);
    case DXGKQAITYPE_QUERYSEGMENT4:
        NEED(DXGK_QUERYSEGMENTOUT4);
        return FillSegments(a, out);
    case DXGKQAITYPE_UMDRIVERPRIVATE:
        NEED(TTWINDTM_STATE);
        ((TTWINDTM_STATE *)out)->MemoryUsed = (UINT64)a->MemoryUsed;
        return STATUS_SUCCESS;
    case DXGKQAITYPE_NUMPOWERCOMPONENTS:
        NEED(UINT);
        *(UINT *)out = 0;
        return STATUS_SUCCESS;
    case DXGKQAITYPE_HISTORYBUFFERPRECISION:
        for (UINT i = 0; i < Q->OutputDataSize / sizeof(DXGKARG_HISTORYBUFFERPRECISION); i++) {
            ((DXGKARG_HISTORYBUFFERPRECISION *)out)[i].PrecisionBits = 64;
        }
        return STATUS_SUCCESS;
    case DXGKQAITYPE_GPUMMUCAPS: {
        NEED(DXGK_GPUMMUCAPS);
        DXGK_GPUMMUCAPS *c = out;
        RtlZeroMemory(c, sizeof *c);
        c->ZeroInPteSupported = 1;
        c->CacheCoherentMemorySupported = 1;
        c->PageTableUpdateMode = DXGK_PAGETABLEUPDATE_CPU_VIRTUAL;
        c->VirtualAddressBitCount = 12 + 2 * PAGE_TABLE_BITS;
        c->PageTableLevelCount = 2;
        return STATUS_SUCCESS;
    }
    case DXGKQAITYPE_PAGETABLELEVELDESC: {
        NEED(DXGK_PAGE_TABLE_LEVEL_DESC);
        *(DXGK_PAGE_TABLE_LEVEL_DESC *)out = (DXGK_PAGE_TABLE_LEVEL_DESC){
            PAGE_TABLE_BITS, SEGMENT_SYSTEM, SEGMENT_SYSTEM, PAGE_TABLE_BYTES, 0 };
        return STATUS_SUCCESS;
    }
    case DXGKQAITYPE_NODEPERFDATA: {
        NEED(DXGK_NODE_PERFDATA);
        DXGK_NODE_PERFDATA *p = out;
        RtlZeroMemory(p, sizeof *p);
        p->Frequency = a->ClockMhz * 1000000ull;
        p->MaxFrequency = a->MaxClockMhz * 1000000ull;
        p->Voltage = a->MilliVolts;
        return STATUS_SUCCESS;
    }
    case DXGKQAITYPE_ADAPTERPERFDATA: {
        NEED(DXGK_ADAPTER_PERFDATA);
        DXGK_ADAPTER_PERFDATA *p = out;
        RtlZeroMemory(p, sizeof *p);
        p->FanRPM = a->FanRpm;
        p->Power = a->PowerPerMille;
        p->Temperature = a->Temperature;
        p->PowerStateOverride = 1;
        return STATUS_SUCCESS;
    }
    case DXGKQAITYPE_ADAPTERPERFDATA_CAPS: {
        NEED(DXGK_ADAPTER_PERFDATACAPS);
        DXGK_ADAPTER_PERFDATACAPS *p = out;
        RtlZeroMemory(p, sizeof *p);
        p->TemperatureMax = 1100;       // the firmware switches off here,
        p->TemperatureWarning = 900;    // and slows the card down from here
        return STATUS_SUCCESS;
    }
    default:
        return STATUS_NOT_SUPPORTED;
    }
#undef NEED
}

static DXGKDDI_GETNODEMETADATA GetNodeMetadata;
static NTSTATUS GetNodeMetadata(IN_CONST_HANDLE Adapter, UINT NodeAndAdapter, OUT_PDXGKARG_GETNODEMETADATA M)
{
    static const PCWSTR names[NODES] = { L"Compute", L"Memory read", L"Memory write", L"Copy to card", L"Copy from card" };
    UINT node = NodeAndAdapter & 0xffff;

    UNREFERENCED_PARAMETER(Adapter);
    if (node >= NODES) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(M, sizeof *M);
    M->EngineType = DXGK_ENGINE_TYPE_OTHER;
    M->GpuMmuSupported = 1;
    return RtlStringCbCopyW(M->FriendlyName, sizeof M->FriendlyName, names[node]);
}

// ---- processes, devices, contexts, memory: only bookkeeping ----

static DXGKDDI_CREATEPROCESS CreateProcess;
static NTSTATUS CreateProcess(IN_CONST_HANDLE Adapter, INOUT_PDXGKARG_CREATEPROCESS P)
{
    P->hKmdProcess = Adapter;   // nothing to remember about it
    return STATUS_SUCCESS;
}
static DXGKDDI_DESTROYPROCESS DestroyProcess;
static NTSTATUS DestroyProcess(IN_CONST_HANDLE Adapter, IN_CONST_HANDLE Process)
{
    UNREFERENCED_PARAMETER(Adapter); UNREFERENCED_PARAMETER(Process);
    return STATUS_SUCCESS;
}
static DXGKDDI_CREATEDEVICE CreateDevice;
static NTSTATUS CreateDevice(IN_CONST_HANDLE Adapter, INOUT_PDXGKARG_CREATEDEVICE D)
{
    D->hDevice = Adapter;
    return STATUS_SUCCESS;
}
static DXGKDDI_DESTROYDEVICE DestroyDevice;
static NTSTATUS DestroyDevice(IN_CONST_HANDLE Device)
{
    UNREFERENCED_PARAMETER(Device);
    return STATUS_SUCCESS;
}

static DXGKDDI_CREATECONTEXT CreateContext;
static NTSTATUS CreateContext(IN_CONST_HANDLE Device, INOUT_PDXGKARG_CREATECONTEXT C)
{
    ADAPTER *a = Device;

    if (C->NodeOrdinal >= NODES) {
        return STATUS_INVALID_PARAMETER;
    }
    C->hContext = &a->Nodes[C->NodeOrdinal];
    RtlZeroMemory(&C->ContextInfo, sizeof C->ContextInfo);
    C->ContextInfo.DmaBufferPrivateDataSize = sizeof(PACKET);
    if (C->Flags.VirtualAddressing) {
        C->ContextInfo.Caps.NoPatchingRequired = 1;
        C->ContextInfo.Caps.DriverManagesResidency = 1;
    } else {
        C->ContextInfo.DmaBufferSize = PAGE_SIZE;
        C->ContextInfo.AllocationListSize = 1;
        C->ContextInfo.PatchLocationListSize = 1;
    }
    C->ContextInfo.PagingCompanionNodeId = NODE_COMPUTE;
    return STATUS_SUCCESS;
}
static DXGKDDI_DESTROYCONTEXT DestroyContext;
static NTSTATUS DestroyContext(IN_CONST_HANDLE Context)
{
    UNREFERENCED_PARAMETER(Context);
    return STATUS_SUCCESS;
}

static DXGKDDI_CREATEALLOCATION CreateAllocation;
static NTSTATUS CreateAllocation(IN_CONST_HANDLE Adapter, INOUT_PDXGKARG_CREATEALLOCATION C)
{
    // The sizes come from a program: check them all before using any.
    for (UINT i = 0; i < C->NumAllocations; i++) {
        const DXGK_ALLOCATIONINFO *info = &C->pAllocationInfo[i];
        const TTWINDTM_ALLOCATION *data = info->pPrivateDriverData;
        if (!data || info->PrivateDriverDataSize < sizeof *data || !data->Size || data->Size > MAX_ALLOCATION) {
            return STATUS_INVALID_PARAMETER;
        }
    }
    for (UINT i = 0; i < C->NumAllocations; i++) {
        DXGK_ALLOCATIONINFO *info = &C->pAllocationInfo[i];
        info->Size = (SIZE_T)ROUND_TO_PAGES(((TTWINDTM_ALLOCATION *)info->pPrivateDriverData)->Size);
        info->Alignment = 0;
        info->PitchAlignedSize = 0;
        info->HintedBank.Value = 0;
        info->PreferredSegment.Value = 0;
        info->PreferredSegment.SegmentId0 = SEGMENT_CARD;
        info->SupportedReadSegmentSet = 1 << (SEGMENT_CARD - 1);
        info->SupportedWriteSegmentSet = 1 << (SEGMENT_CARD - 1);
        info->EvictionSegmentSet = 0;
        info->PhysicalAdapterIndex = 0;
        info->hAllocation = Adapter;
        info->FlagsWddm2.Value = 0;
        info->FlagsWddm2.ExistingSysMem = 1;    // the helper brings the place to page out to
        info->pAllocationUsageHint = NULL;
        info->AllocationPriority = D3DDDI_ALLOCATIONPRIORITY_NORMAL;
    }
    if (C->Flags.Resource && !C->hResource) {
        C->hResource = Adapter;
    }
    return STATUS_SUCCESS;
}
static DXGKDDI_DESTROYALLOCATION DestroyAllocation;
static NTSTATUS DestroyAllocation(IN_CONST_HANDLE Adapter, IN_CONST_PDXGKARG_DESTROYALLOCATION D)
{
    UNREFERENCED_PARAMETER(Adapter); UNREFERENCED_PARAMETER(D);
    return STATUS_SUCCESS;
}
static DXGKDDI_OPENALLOCATIONINFO OpenAllocation;
static NTSTATUS OpenAllocation(IN_CONST_HANDLE Device, IN_CONST_PDXGKARG_OPENALLOCATION O)
{
    for (UINT i = 0; i < O->NumAllocations; i++) {
        O->pOpenAllocation[i].hDeviceSpecificAllocation = Device;
    }
    return STATUS_SUCCESS;
}
static DXGKDDI_CLOSEALLOCATION CloseAllocation;
static NTSTATUS CloseAllocation(IN_CONST_HANDLE Device, IN_CONST_PDXGKARG_CLOSEALLOCATION C)
{
    UNREFERENCED_PARAMETER(Device); UNREFERENCED_PARAMETER(C);
    return STATUS_SUCCESS;
}
static DXGKDDI_DESCRIBEALLOCATION DescribeAllocation;
static NTSTATUS DescribeAllocation(IN_CONST_HANDLE Adapter, INOUT_PDXGKARG_DESCRIBEALLOCATION D)
{
    UNREFERENCED_PARAMETER(Adapter);
    D->Width = D->Height = 1;
    D->Format = D3DDDIFMT_UNKNOWN;
    return STATUS_SUCCESS;
}
static DXGKDDI_GETSTANDARDALLOCATIONDRIVERDATA GetStandardAllocationDriverData;
static NTSTATUS GetStandardAllocationDriverData(IN_CONST_HANDLE Adapter, INOUT_PDXGKARG_GETSTANDARDALLOCATIONDRIVERDATA S)
{
    UNREFERENCED_PARAMETER(Adapter); UNREFERENCED_PARAMETER(S);
    return STATUS_NOT_SUPPORTED;    // surfaces for display and GDI
}

static DXGKDDI_SETROOTPAGETABLE SetRootPageTable;
static void SetRootPageTable(IN_CONST_HANDLE Adapter, IN_CONST_PDXGKARG_SETROOTPAGETABLE P)
{
    UNREFERENCED_PARAMETER(Adapter); UNREFERENCED_PARAMETER(P);
}
static DXGKDDI_GETROOTPAGETABLESIZE GetRootPageTableSize;
static SIZE_T GetRootPageTableSize(IN_CONST_HANDLE Adapter, INOUT_PDXGKARG_GETROOTPAGETABLESIZE P)
{
    UNREFERENCED_PARAMETER(Adapter);
    P->NumberOfPte = 1u << PAGE_TABLE_BITS;
    return PAGE_TABLE_BYTES;
}

// No engine ever reads the page tables or the memory behind them, so there
// is nothing to do. What Windows asks for is noted, to see if that holds.
static DXGKDDI_BUILDPAGINGBUFFER BuildPagingBuffer;
static NTSTATUS BuildPagingBuffer(IN_CONST_HANDLE Adapter, IN_PDXGKARG_BUILDPAGINGBUFFER B)
{
    UNREFERENCED_PARAMETER(Adapter);
    switch (B->Operation) {
    case DXGK_OPERATION_UPDATE_PAGE_TABLE:
    case DXGK_OPERATION_FLUSH_TLB:
    case DXGK_OPERATION_MAP_APERTURE_SEGMENT:
    case DXGK_OPERATION_UNMAP_APERTURE_SEGMENT:
        break;
    default:
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL, "ttwindtm: paging operation %u ignored\n", B->Operation);
    }
    return STATUS_SUCCESS;
}

// ---- scheduling ----

static DXGKDDI_SUBMITCOMMANDVIRTUAL SubmitCommandVirtual;
static NTSTATUS SubmitCommandVirtual(IN_CONST_HANDLE Adapter, IN_CONST_PDXGKARG_SUBMITCOMMANDVIRTUAL S)
{
    return Submit(Adapter, S->NodeOrdinal, S->SubmissionFenceId, !S->Flags.Paging);
}
static DXGKDDI_SUBMITCOMMAND SubmitCommand;
static NTSTATUS SubmitCommand(IN_CONST_HANDLE Adapter, IN_CONST_PDXGKARG_SUBMITCOMMAND S)
{
    return Submit(Adapter, S->NodeOrdinal, S->SubmissionFenceId, FALSE);
}
static DXGKDDI_PREEMPTCOMMAND PreemptCommand;
static NTSTATUS PreemptCommand(IN_CONST_HANDLE Adapter, IN_CONST_PDXGKARG_PREEMPTCOMMAND P)
{
    ADAPTER *a = Adapter;
    NODE *n;
    KIRQL irql;

    if (P->NodeOrdinal >= NODES) {
        return STATUS_INVALID_PARAMETER;
    }
    n = &a->Nodes[P->NodeOrdinal];
    KeAcquireSpinLock(&n->Lock, &irql);
    n->PreemptFence = P->PreemptionFenceId;
    n->Preempt = TRUE;
    KeReleaseSpinLock(&n->Lock, irql);
    KeSetEvent(&n->Wake, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}
static DXGKDDI_QUERYDEPENDENTENGINEGROUP QueryDependentEngineGroup;
static NTSTATUS QueryDependentEngineGroup(IN_CONST_HANDLE Adapter, INOUT_DXGKARG_QUERYDEPENDENTENGINEGROUP Q)
{
    UNREFERENCED_PARAMETER(Adapter);
    Q->DependentNodeOrdinalMask = 1ull << Q->NodeOrdinal;
    return STATUS_SUCCESS;
}
static DXGKDDI_QUERYENGINESTATUS QueryEngineStatus;
static NTSTATUS QueryEngineStatus(IN_CONST_HANDLE Adapter, INOUT_PDXGKARG_QUERYENGINESTATUS Q)
{
    UNREFERENCED_PARAMETER(Adapter);
    Q->EngineStatus.Responsive = 1;
    return STATUS_SUCCESS;
}
static DXGKDDI_RESETENGINE ResetEngine;
static NTSTATUS ResetEngine(IN_CONST_HANDLE Adapter, INOUT_PDXGKARG_RESETENGINE R)
{
    ADAPTER *a = Adapter;

    if (R->NodeOrdinal >= NODES) {
        return STATUS_INVALID_PARAMETER;
    }
    R->LastAbortedFenceId = ResetNode(&a->Nodes[R->NodeOrdinal]);
    return STATUS_SUCCESS;
}
static DXGKDDI_RESETFROMTIMEOUT ResetFromTimeout;
static NTSTATUS ResetFromTimeout(IN_CONST_HANDLE Adapter)
{
    ADAPTER *a = Adapter;

    for (UINT i = 0; i < NODES; i++) {
        ResetNode(&a->Nodes[i]);
    }
    return STATUS_SUCCESS;
}
static DXGKDDI_RESTARTFROMTIMEOUT RestartFromTimeout;
static NTSTATUS RestartFromTimeout(IN_CONST_HANDLE Adapter)
{
    UNREFERENCED_PARAMETER(Adapter);
    return STATUS_SUCCESS;
}
static DXGKDDI_COLLECTDBGINFO CollectDbgInfo;
static NTSTATUS CollectDbgInfo(IN_CONST_HANDLE Adapter, IN_CONST_PDXGKARG_COLLECTDBGINFO C)
{
    UNREFERENCED_PARAMETER(Adapter);
    RtlZeroMemory(C->pBuffer, C->BufferSize);
    return STATUS_SUCCESS;
}
static DXGKDDI_CALIBRATEGPUCLOCK CalibrateGpuClock;
static NTSTATUS CalibrateGpuClock(IN_CONST_HANDLE Adapter, IN UINT32 Node, IN UINT32 Engine, OUT_PDXGKARG_CALIBRATEGPUCLOCK C)
{
    LARGE_INTEGER frequency, now = KeQueryPerformanceCounter(&frequency);

    UNREFERENCED_PARAMETER(Adapter); UNREFERENCED_PARAMETER(Node); UNREFERENCED_PARAMETER(Engine);
    RtlZeroMemory(C, sizeof *C);
    C->GpuFrequency = frequency.QuadPart;
    C->GpuClockCounter = C->CpuClockCounter = now.QuadPart;
    return STATUS_SUCCESS;
}
static DXGKDDI_FORMATHISTORYBUFFER FormatHistoryBuffer;
static NTSTATUS FormatHistoryBuffer(IN_CONST_HANDLE Context, IN DXGKARG_FORMATHISTORYBUFFER *F)
{
    UNREFERENCED_PARAMETER(Context); UNREFERENCED_PARAMETER(F);
    return STATUS_NOT_SUPPORTED;
}
static DXGKDDI_SETVIRTUALMACHINEDATA SetVirtualMachineData;
static NTSTATUS SetVirtualMachineData(IN_CONST_HANDLE Adapter, IN_CONST_PDXGKARG_SETVIRTUALMACHINEDATA V)
{
    UNREFERENCED_PARAMETER(Adapter); UNREFERENCED_PARAMETER(V);
    return STATUS_SUCCESS;
}
static DXGKDDI_SETSTABLEPOWERSTATE SetStablePowerState;
static void SetStablePowerState(IN_CONST_HANDLE Adapter, IN_CONST_PDXGKARG_SETSTABLEPOWERSTATE S)
{
    UNREFERENCED_PARAMETER(Adapter); UNREFERENCED_PARAMETER(S);
}

// ---- the rest of the port ----

static DXGKDDI_INTERRUPT_ROUTINE InterruptRoutine;
static BOOLEAN InterruptRoutine(IN_CONST_PVOID Context, IN_ULONG Message)
{
    UNREFERENCED_PARAMETER(Context); UNREFERENCED_PARAMETER(Message);
    return FALSE;               // there is no hardware
}
static DXGKDDI_DPC_ROUTINE DpcRoutine;
static void DpcRoutine(IN_CONST_PVOID Context)
{
    const ADAPTER *a = Context;
    a->Dxgk.DxgkCbNotifyDpc(a->Dxgk.DeviceHandle);
}
static DXGKDDI_SET_POWER_STATE SetPowerState;
static NTSTATUS SetPowerState(IN_CONST_PVOID Context, IN_ULONG Uid, IN_DEVICE_POWER_STATE State, IN_POWER_ACTION Action)
{
    UNREFERENCED_PARAMETER(Context); UNREFERENCED_PARAMETER(Uid); UNREFERENCED_PARAMETER(State); UNREFERENCED_PARAMETER(Action);
    return STATUS_SUCCESS;
}
static DXGKDDI_QUERY_CHILD_RELATIONS QueryChildRelations;
static NTSTATUS QueryChildRelations(IN_CONST_PVOID Context, INOUT_PDXGK_CHILD_DESCRIPTOR Children, IN_ULONG Size)
{
    UNREFERENCED_PARAMETER(Context); UNREFERENCED_PARAMETER(Children); UNREFERENCED_PARAMETER(Size);
    return STATUS_SUCCESS;
}
static DXGKDDI_QUERY_CHILD_STATUS QueryChildStatus;
static NTSTATUS QueryChildStatus(IN_CONST_PVOID Context, INOUT_PDXGK_CHILD_STATUS Status, IN_BOOLEAN NonDestructive)
{
    UNREFERENCED_PARAMETER(Context); UNREFERENCED_PARAMETER(Status); UNREFERENCED_PARAMETER(NonDestructive);
    return STATUS_NOT_SUPPORTED;
}
static DXGKDDI_QUERY_DEVICE_DESCRIPTOR QueryDeviceDescriptor;
static NTSTATUS QueryDeviceDescriptor(IN_CONST_PVOID Context, IN_ULONG Uid, INOUT_PDXGK_DEVICE_DESCRIPTOR D)
{
    UNREFERENCED_PARAMETER(Context); UNREFERENCED_PARAMETER(Uid); UNREFERENCED_PARAMETER(D);
    return STATUS_NOT_SUPPORTED;
}
static DXGKDDI_RESET_DEVICE ResetDevice;
static void ResetDevice(IN_CONST_PVOID Context) { UNREFERENCED_PARAMETER(Context); }
static DXGKDDI_UNLOAD Unload;
static void Unload(void) { }

// Without this one DxgkInitialize answers STATUS_REVISION_MISMATCH (seen on
// Windows 11 build 26300), although the guidelines list it as "IOCTL support".
// This driver has no IOCTLs of its own.
static DXGKDDI_DISPATCH_IO_REQUEST DispatchIoRequest;
static NTSTATUS DispatchIoRequest(IN_CONST_PVOID Context, ULONG Source, IN_PVIDEO_REQUEST_PACKET Packet)
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(Source);
    UNREFERENCED_PARAMETER(Packet);
    return STATUS_NOT_SUPPORTED;
}

DRIVER_INITIALIZE DriverEntry;
NTSTATUS DriverEntry(PDRIVER_OBJECT Driver, PUNICODE_STRING RegistryPath)
{
    DRIVER_INITIALIZATION_DATA d = { 0 };

    d.Version = DXGKDDI_INTERFACE_VERSION;
    // Which functions and caps: "MCDM kernel-mode driver implementation
    // guidelines" in Microsoft's documentation. It lists QueryConnectionChange
    // both as required and as prohibited; it is about monitors, and
    // Microsoft's sample does without.
#define SET(name) d.DxgkDdi##name = name
    SET(AddDevice); SET(StartDevice); SET(StopDevice); SET(RemoveDevice); SET(ResetDevice); SET(Unload);
    SET(DispatchIoRequest); SET(InterruptRoutine); SET(DpcRoutine); SET(SetPowerState);
    SET(QueryChildRelations); SET(QueryChildStatus); SET(QueryDeviceDescriptor);
    SET(QueryAdapterInfo); SET(GetNodeMetadata);
    SET(CreateProcess); SET(DestroyProcess); SET(CreateDevice); SET(DestroyDevice); SET(CreateContext); SET(DestroyContext);
    SET(CreateAllocation); SET(DestroyAllocation); SET(OpenAllocation); SET(CloseAllocation); SET(DescribeAllocation);
    SET(GetStandardAllocationDriverData); SET(SetRootPageTable); SET(GetRootPageTableSize); SET(BuildPagingBuffer);
    SET(SubmitCommand); SET(SubmitCommandVirtual); SET(PreemptCommand);
    SET(QueryDependentEngineGroup); SET(QueryEngineStatus); SET(ResetEngine); SET(ResetFromTimeout); SET(RestartFromTimeout);
    SET(CollectDbgInfo); SET(CalibrateGpuClock); SET(FormatHistoryBuffer); SET(SetStablePowerState); SET(SetVirtualMachineData);
#undef SET
    return DxgkInitialize(Driver, RegistryPath, &d);
}
