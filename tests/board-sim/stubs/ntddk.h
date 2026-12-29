/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Just enough of the kernel and KMDF API to compile the whole driver as an
 * ordinary program for board_sim.c. ntifs.h, wdf.h and wdmguid.h here
 * forward to this file.
 */

#pragma once

#define WIN32_LEAN_AND_MEAN
#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
#include <ntstatus.h>
#include <winternl.h>
#include <winioctl.h>
#include <guiddef.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>

typedef LARGE_INTEGER PHYSICAL_ADDRESS;
typedef struct DRIVER_OBJECT__ *PDRIVER_OBJECT;

/* --- Checks ------------------------------------------------------------- */

void SimFail(const char *What, const char *File, int Line);
extern int SimVerbose;

#undef NT_ASSERT
#define NT_ASSERT(e)  ((e) ? (void)0 : SimFail(#e, __FILE__, __LINE__))
#define KdPrint(args) ((void)(SimVerbose && printf args))
#define PASSIVE_LEVEL 0
#define KeGetCurrentIrql() ((UCHAR)PASSIVE_LEVEL)
#define PAGED_CODE()  ((void)0)

/* --- Device memory: every access goes to the simulated card -------------- */

ULONG READ_REGISTER_ULONG(volatile ULONG *Register);
VOID WRITE_REGISTER_ULONG(volatile ULONG *Register, ULONG Value);
VOID SimWriteInOrder(volatile ULONG *Register, ULONG Value);
#define TTWIND_WRITE_REGISTER_IN_ORDER(Register, Value) \
    SimWriteInOrder((volatile ULONG *)(Register), (ULONG)(Value))
PVOID MmMapIoSpaceEx(PHYSICAL_ADDRESS Phys, SIZE_T Length, ULONG Protect);
VOID MmUnmapIoSpace(PVOID Va, SIZE_T Length);

/* --- Time: virtual, advanced by waits and register accesses -------------- */

typedef enum { KernelMode, UserMode } KPROCESSOR_MODE;
ULONG64 KeQueryInterruptTime(VOID);
NTSTATUS KeDelayExecutionThread(KPROCESSOR_MODE Mode, BOOLEAN Alertable,
                                PLARGE_INTEGER Interval);
VOID KeStallExecutionProcessor(ULONG Microseconds);
#define KeMemoryBarrier() MemoryBarrier()

/* --- Host memory --------------------------------------------------------- */

typedef enum { MmNonCached, MmCached, MmWriteCombined } MEMORY_CACHING_TYPE;
typedef ULONG NODE_REQUIREMENT;
#define MM_ANY_NODE_OK 0x80000000u
PVOID MmAllocateContiguousMemorySpecifyCacheNode(
    SIZE_T Bytes, PHYSICAL_ADDRESS Lowest, PHYSICAL_ADDRESS Highest,
    PHYSICAL_ADDRESS Boundary, MEMORY_CACHING_TYPE CacheType,
    NODE_REQUIREMENT Node);
VOID MmFreeContiguousMemorySpecifyCache(PVOID Va, SIZE_T Bytes,
                                        MEMORY_CACHING_TYPE CacheType);
PHYSICAL_ADDRESS MmGetPhysicalAddress(PVOID Va);
NTSTATUS IoGetDeviceNumaNode(PVOID Pdo, PUSHORT Node);
#define POOL_FLAG_NON_PAGED 0x40ull
PVOID ExAllocatePool2(ULONG64 Flags, SIZE_T Bytes, ULONG Tag);
VOID ExFreePoolWithTag(PVOID Block, ULONG Tag);
VOID ExFreePool(PVOID Block); /* only for the MDL of allocated pages */

/* --- Lists and bitmaps --------------------------------------------------- */

static __inline VOID InitializeListHead(PLIST_ENTRY Head)
{
    Head->Flink = Head->Blink = Head;
}

static __inline BOOLEAN IsListEmpty(const LIST_ENTRY *Head)
{
    return Head->Flink == Head;
}

static __inline VOID InsertTailList(PLIST_ENTRY Head, PLIST_ENTRY Entry)
{
    Entry->Flink = Head;
    Entry->Blink = Head->Blink;
    Head->Blink->Flink = Entry;
    Head->Blink = Entry;
}

static __inline BOOLEAN RemoveEntryList(PLIST_ENTRY Entry)
{
    Entry->Blink->Flink = Entry->Flink;
    Entry->Flink->Blink = Entry->Blink;
    return Entry->Flink == Entry->Blink;
}

static __inline PLIST_ENTRY RemoveHeadList(PLIST_ENTRY Head)
{
    PLIST_ENTRY first = Head->Flink;

    RemoveEntryList(first);
    return first;
}

typedef struct { ULONG SizeOfBitMap; PULONG Buffer; } RTL_BITMAP, *PRTL_BITMAP;

static __inline VOID RtlInitializeBitMap(PRTL_BITMAP Bitmap, PULONG Buffer,
                                         ULONG Bits)
{
    Bitmap->Buffer = Buffer;
    Bitmap->SizeOfBitMap = Bits;
}

static __inline VOID RtlClearAllBits(PRTL_BITMAP Bitmap)
{
    memset(Bitmap->Buffer, 0, (Bitmap->SizeOfBitMap + 31) / 32 * 4);
}

static __inline VOID RtlSetBit(PRTL_BITMAP Bitmap, ULONG Bit)
{
    Bitmap->Buffer[Bit / 32] |= 1u << (Bit % 32);
}

static __inline VOID RtlClearBit(PRTL_BITMAP Bitmap, ULONG Bit)
{
    Bitmap->Buffer[Bit / 32] &= ~(1u << (Bit % 32));
}

/* The driver only ever asks for one bit, from the start. */
static __inline ULONG RtlFindClearBitsAndSet(PRTL_BITMAP Bitmap, ULONG Count,
                                             ULONG Hint)
{
    ULONG i;

    NT_ASSERT(Count == 1 && Hint == 0);
    for (i = 0; i < Bitmap->SizeOfBitMap; i++) {
        if ((Bitmap->Buffer[i / 32] & (1u << (i % 32))) == 0) {
            RtlSetBit(Bitmap, i);
            return i;
        }
    }
    return 0xFFFFFFFFu;
}

/* --- Mappings into the calling process ------------------------------------ */

#define PAGE_SIZE  0x1000
#define PAGE_SHIFT 12
#define MDL_PAGES_LOCKED    0x0002
#define MDL_SOURCE_IS_NONPAGED_POOL 0x0004
#define NormalPagePriority  16
#define MdlMappingNoExecute 0x40000000
#define MdlMappingNoWrite   0x80000000

typedef struct EPROCESS__ *PEPROCESS;
typedef struct KPROCESS__ *PRKPROCESS;
typedef struct IRP__ *PIRP;
typedef struct { ULONG Unused; } KAPC_STATE;
typedef ULONG_PTR PFN_NUMBER, *PPFN_NUMBER;
typedef struct _MDL {
    SHORT      MdlFlags;
    ULONG      ByteCount;
    PVOID      StartVa;
    PFN_NUMBER Pfns[1];
} MDL, *PMDL;

PMDL IoAllocateMdl(PVOID Va, ULONG Length, BOOLEAN Secondary, BOOLEAN Quota,
                   PIRP Irp);
VOID IoFreeMdl(PMDL Mdl);
#define MmGetMdlPfnArray(m) ((m)->Pfns)
PVOID MmMapLockedPagesSpecifyCache(PMDL Mdl, KPROCESSOR_MODE Mode,
                                   MEMORY_CACHING_TYPE CacheType, PVOID Va,
                                   ULONG BugCheck, ULONG Priority);
VOID MmUnmapLockedPages(PVOID Va, PMDL Mdl);

/* --- Memory for the card, and the IOMMU ------------------------------------ */

typedef enum { IoReadAccess, IoWriteAccess, IoModifyAccess } LOCK_OPERATION;
VOID MmBuildMdlForNonPagedPool(PMDL Mdl);
VOID MmProbeAndLockPages(PMDL Mdl, KPROCESSOR_MODE Mode, LOCK_OPERATION Operation);
VOID MmUnlockPages(PMDL Mdl);
PVOID MmGetSystemAddressForMdlSafe(PMDL Mdl, ULONG Priority);
#define MM_ALLOCATE_FULLY_REQUIRED 0x4
PMDL MmAllocateNodePagesForMdlEx(PHYSICAL_ADDRESS Lowest, PHYSICAL_ADDRESS Highest,
                                 PHYSICAL_ADDRESS Skip, SIZE_T Bytes,
                                 MEMORY_CACHING_TYPE CacheType, ULONG Node,
                                 ULONG Flags);
VOID MmFreePagesFromMdl(PMDL Mdl);
#define MmGetMdlByteCount(m) ((m)->ByteCount)

typedef VOID CREATE_PROCESS_NOTIFY(HANDLE ParentId, HANDLE ProcessId, BOOLEAN Create);
NTSTATUS PsSetCreateProcessNotifyRoutine(CREATE_PROCESS_NOTIFY *Routine, BOOLEAN Remove);

#define DEVICE_DESCRIPTION_VERSION3 3
enum { PCIBus = 5 };
typedef struct {
    ULONG   Version;
    BOOLEAN Master, ScatterGather, Dma64BitAddresses;
    ULONG   InterfaceType, MaximumLength, DmaAddressWidth;
} DEVICE_DESCRIPTION;
enum { CommonBufferConfigTypeHardwareAccessPermissions = 2 };
enum { CommonBufferHardwareAccessReadOnly, CommonBufferHardwareAccessWriteOnly,
       CommonBufferHardwareAccessReadWrite };
typedef struct {
    int ConfigType, HardwareAccessType;
    ULONGLONG Reserved[4];
} DMA_COMMON_BUFFER_EXTENDED_CONFIGURATION;
typedef struct _DMA_ADAPTER *PDMA_ADAPTER;
typedef struct _DMA_OPERATIONS {
    ULONG Size;
    VOID (*PutDmaAdapter)(PDMA_ADAPTER Adapter);
    VOID (*FreeCommonBuffer)(PDMA_ADAPTER Adapter, ULONG Length,
                             PHYSICAL_ADDRESS Logical, PVOID Va, BOOLEAN Cache);
    NTSTATUS (*CreateCommonBufferFromMdl)(
        PDMA_ADAPTER Adapter, PMDL Mdl,
        DMA_COMMON_BUFFER_EXTENDED_CONFIGURATION *Configs, ULONG Count,
        PHYSICAL_ADDRESS *Logical);
} DMA_OPERATIONS;
typedef struct _DMA_ADAPTER {
    USHORT Version, Size;
    DMA_OPERATIONS *DmaOperations;
} DMA_ADAPTER;
PDMA_ADAPTER IoGetDmaAdapter(PVOID Pdo, DEVICE_DESCRIPTION *Description,
                             PULONG Registers);

#define ViewUnmap 2
#ifndef OBJ_KERNEL_HANDLE
#define OBJ_KERNEL_HANDLE 0x200L
#endif
#ifndef RTL_CONSTANT_STRING
#define RTL_CONSTANT_STRING(s) \
    { sizeof(s) - sizeof((s)[0]), sizeof(s), (PWSTR)(s) }
#endif
#define ZwCurrentProcess() ((HANDLE)(LONG_PTR)-1)
NTSTATUS ZwOpenSection(PHANDLE Section, ACCESS_MASK Access,
                       POBJECT_ATTRIBUTES Attributes);
NTSTATUS ZwMapViewOfSection(HANDLE Section, HANDLE Process, PVOID *Base,
                            ULONG_PTR ZeroBits, SIZE_T Commit,
                            PLARGE_INTEGER Offset, PSIZE_T Size, int Inherit,
                            ULONG Type, ULONG Protect);
NTSTATUS ZwUnmapViewOfSection(HANDLE Process, PVOID Base);
NTSTATUS ZwClose(HANDLE Handle);

/* One process, which is always the current one. */
#define SIM_PROCESS ((PEPROCESS)(ULONG_PTR)0x1000)
#define PsGetCurrentProcess()     SIM_PROCESS
#define IoGetRequestorProcess(i)  ((void)(i), SIM_PROCESS)
#define PsGetProcessExitStatus(p) ((void)(p), STATUS_PENDING)
#define PsGetProcessId(p)         ((void)(p), (HANDLE)(ULONG_PTR)1001)
#define ObReferenceObject(o)      ((void)(o))
#define ObDereferenceObject(o)    ((void)(o))
static __inline VOID KeStackAttachProcess(PRKPROCESS Process, KAPC_STATE *State)
{
    UNREFERENCED_PARAMETER(Process);
    State->Unused = 0;
    NT_ASSERT(!"attached to another process");
}
#define KeUnstackDetachProcess(s) ((void)(s))

/* --- PnP resources and PCI identity --------------------------------------- */

#define CmResourceTypeInterrupt     2
#define CmResourceTypeMemory        3
#define CmResourceTypeMemoryLarge   7
#define CM_RESOURCE_MEMORY_LARGE_40 0x0200
#define CM_RESOURCE_MEMORY_LARGE_48 0x0400
#define CM_RESOURCE_MEMORY_LARGE_64 0x0800

typedef struct _CM_PARTIAL_RESOURCE_DESCRIPTOR {
    UCHAR  Type;
    UCHAR  ShareDisposition;
    USHORT Flags;
    union {
        struct { PHYSICAL_ADDRESS Start; ULONG Length; }   Memory;
        struct { PHYSICAL_ADDRESS Start; ULONG Length40; } Memory40;
        struct { PHYSICAL_ADDRESS Start; ULONG Length48; } Memory48;
        struct { PHYSICAL_ADDRESS Start; ULONG Length64; } Memory64;
    } u;
} CM_PARTIAL_RESOURCE_DESCRIPTOR, *PCM_PARTIAL_RESOURCE_DESCRIPTOR;

#define PCI_DEVICE_TYPE 0
#define PCI_CONFIGURATION_TYPE(h) ((h)->HeaderType & 0x7F)

typedef struct _PCI_COMMON_HEADER {
    USHORT VendorID, DeviceID, Command, Status;
    UCHAR  RevisionID, ProgIf, SubClass, BaseClass;
    UCHAR  CacheLineSize, LatencyTimer, HeaderType, BIST;
    union {
        struct {
            ULONG  BaseAddresses[6];
            ULONG  CIS;
            USHORT SubVendorID, SubSystemID;
            ULONG  Rest[4];
        } type0;
    } u;
} PCI_COMMON_HEADER;

typedef struct _SIM_INTERFACE *PINTERFACE;
typedef struct _BUS_INTERFACE_STANDARD {
    USHORT Size, Version;
    PVOID  Context;
    VOID (*InterfaceReference)(PVOID Context);
    VOID (*InterfaceDereference)(PVOID Context);
    PVOID  TranslateBusAddress;
    PVOID  GetDmaAdapter;
    ULONG (*SetBusData)(PVOID Context, ULONG Space, PVOID Buffer,
                        ULONG Offset, ULONG Length);
    ULONG (*GetBusData)(PVOID Context, ULONG Space, PVOID Buffer,
                        ULONG Offset, ULONG Length);
} BUS_INTERFACE_STANDARD;
extern const GUID GUID_BUS_INTERFACE_STANDARD;

/* --- KMDF: handles --------------------------------------------------------- */

/*
 * A device or file handle is a pointer to its context. A request has one
 * buffer for input and output, as with METHOD_BUFFERED.
 */
typedef struct WDFDEVICE__ *WDFDEVICE;
typedef struct WDFFILEOBJECT__ *WDFFILEOBJECT;
typedef struct WDFDRIVER__ *WDFDRIVER;
typedef struct WDFDEVICE_INIT *PWDFDEVICE_INIT;
typedef struct SIM_LOCK { int Held; } *WDFWAITLOCK;
typedef struct SIM_REQUEST {
    ULONG         Code;
    WDFFILEOBJECT File;
    UCHAR         Buffer[4096];
    size_t        InLength, OutLength;
    ULONG64       CancelAt; /* the caller loses patience; 0 = never */
    BOOLEAN       Queued;
    int           Completed;
    NTSTATUS      Status;
    ULONG_PTR     Information;
    ULONG         ProcessId;
} *WDFREQUEST;
typedef struct SIM_RESOURCES {
    ULONG Count;
    CM_PARTIAL_RESOURCE_DESCRIPTOR Items[4];
} *WDFCMRESLIST;
typedef struct SIM_QUEUE *WDFQUEUE;
typedef struct SIM_TIMER *WDFTIMER;

#define WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(type, accessor) \
    static __inline type *accessor(PVOID Handle) { return (type *)Handle; }

/* --- KMDF: callbacks -------------------------------------------------------- */

typedef enum {
    WdfPowerDeviceD0 = 1,
    WdfPowerDeviceD3 = 4,
    WdfPowerDeviceD3Final = 5
} WDF_POWER_DEVICE_STATE;

typedef NTSTATUS DRIVER_INITIALIZE(PDRIVER_OBJECT, PUNICODE_STRING);
typedef NTSTATUS EVT_WDF_DRIVER_DEVICE_ADD(WDFDRIVER, PWDFDEVICE_INIT);
typedef VOID EVT_WDF_DRIVER_UNLOAD(WDFDRIVER);
typedef VOID EVT_WDF_DEVICE_FILE_CREATE(WDFDEVICE, WDFREQUEST, WDFFILEOBJECT);
typedef VOID EVT_WDF_FILE_CLOSE(WDFFILEOBJECT);
typedef VOID EVT_WDF_FILE_CLEANUP(WDFFILEOBJECT);
typedef VOID EVT_WDF_IO_IN_CALLER_CONTEXT(WDFDEVICE, WDFREQUEST);
typedef VOID EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL(WDFQUEUE, WDFREQUEST, size_t,
                                                size_t, ULONG);
typedef VOID EVT_WDF_TIMER(WDFTIMER);
typedef NTSTATUS EVT_WDF_DEVICE_PREPARE_HARDWARE(WDFDEVICE, WDFCMRESLIST,
                                                 WDFCMRESLIST);
typedef NTSTATUS EVT_WDF_DEVICE_RELEASE_HARDWARE(WDFDEVICE, WDFCMRESLIST);
typedef NTSTATUS EVT_WDF_DEVICE_D0_ENTRY(WDFDEVICE, WDF_POWER_DEVICE_STATE);
typedef NTSTATUS EVT_WDF_DEVICE_D0_EXIT(WDFDEVICE, WDF_POWER_DEVICE_STATE);
typedef NTSTATUS EVT_WDF_DEVICE_SELF_MANAGED_IO_INIT(WDFDEVICE);
typedef NTSTATUS EVT_WDF_DEVICE_SELF_MANAGED_IO_RESTART(WDFDEVICE);
typedef NTSTATUS EVT_WDF_DEVICE_SELF_MANAGED_IO_SUSPEND(WDFDEVICE);

struct SIM_QUEUE {
    EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL *EvtIoDeviceControl;
};
struct SIM_TIMER {
    EVT_WDF_TIMER *Callback;
    PVOID          Parent;
    BOOLEAN        Armed;
    ULONG64        Due;
};

/* --- KMDF: setup ------------------------------------------------------------ */

#define WDF_NO_OBJECT_ATTRIBUTES NULL
#define WDF_NO_HANDLE            NULL
#define WDF_NO_EVENT_CALLBACK    NULL

enum { WdfExecutionLevelPassive = 2 };
enum { WdfDeviceIoBuffered = 2 };
enum { WdfIoQueueDispatchSequential = 1 };
enum { WdfRequestTypeDeviceControl = 14 };

typedef struct {
    PVOID  ParentObject;
    int    ExecutionLevel;
    size_t ContextSize;
} WDF_OBJECT_ATTRIBUTES;
#define WDF_OBJECT_ATTRIBUTES_INIT(a) memset((a), 0, sizeof(*(a)))
#define WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(a, type) \
    (memset((a), 0, sizeof(*(a))), (a)->ContextSize = sizeof(type))

typedef struct {
    EVT_WDF_DRIVER_DEVICE_ADD *EvtDriverDeviceAdd;
    EVT_WDF_DRIVER_UNLOAD     *EvtDriverUnload;
} WDF_DRIVER_CONFIG;
#define WDF_DRIVER_CONFIG_INIT(c, add) \
    ((c)->EvtDriverDeviceAdd = (add), (c)->EvtDriverUnload = NULL)

typedef struct {
    EVT_WDF_DEVICE_PREPARE_HARDWARE        *EvtDevicePrepareHardware;
    EVT_WDF_DEVICE_RELEASE_HARDWARE        *EvtDeviceReleaseHardware;
    EVT_WDF_DEVICE_D0_ENTRY                *EvtDeviceD0Entry;
    EVT_WDF_DEVICE_D0_EXIT                 *EvtDeviceD0Exit;
    EVT_WDF_DEVICE_SELF_MANAGED_IO_INIT    *EvtDeviceSelfManagedIoInit;
    EVT_WDF_DEVICE_SELF_MANAGED_IO_RESTART *EvtDeviceSelfManagedIoRestart;
    EVT_WDF_DEVICE_SELF_MANAGED_IO_SUSPEND *EvtDeviceSelfManagedIoSuspend;
} WDF_PNPPOWER_EVENT_CALLBACKS;
#define WDF_PNPPOWER_EVENT_CALLBACKS_INIT(c) memset((c), 0, sizeof(*(c)))

typedef struct {
    EVT_WDF_DEVICE_FILE_CREATE *EvtDeviceFileCreate;
    EVT_WDF_FILE_CLOSE *EvtFileClose;
    EVT_WDF_FILE_CLEANUP       *EvtFileCleanup;
} WDF_FILEOBJECT_CONFIG;
#define WDF_FILEOBJECT_CONFIG_INIT(c, create, close, cleanup) \
    ((c)->EvtDeviceFileCreate = (create), (c)->EvtFileClose = (close), \
     (c)->EvtFileCleanup = (cleanup))

typedef struct {
    int DispatchType;
    EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL *EvtIoDeviceControl;
} WDF_IO_QUEUE_CONFIG;
#define WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(c, type) \
    ((c)->DispatchType = (type), (c)->EvtIoDeviceControl = NULL)

typedef struct {
    EVT_WDF_TIMER *EvtTimerFunc;
    ULONG          Period;
    BOOLEAN        AutomaticSerialization;
} WDF_TIMER_CONFIG;
#define WDF_TIMER_CONFIG_INIT(c, f) \
    ((c)->EvtTimerFunc = (f), (c)->Period = 0, \
     (c)->AutomaticSerialization = TRUE)
#define WDF_REL_TIMEOUT_IN_MS(ms) (-(LONGLONG)(ms) * 10000)

typedef struct {
    int Type;
    struct { struct { ULONG IoControlCode; } DeviceIoControl; } Parameters;
} WDF_REQUEST_PARAMETERS;
#define WDF_REQUEST_PARAMETERS_INIT(p) memset((p), 0, sizeof(*(p)))

NTSTATUS WdfDriverCreate(PDRIVER_OBJECT Object, PUNICODE_STRING Path,
                         WDF_OBJECT_ATTRIBUTES *Attributes,
                         WDF_DRIVER_CONFIG *Config, WDFDRIVER *Driver);
VOID WdfDeviceInitSetPnpPowerEventCallbacks(
    PWDFDEVICE_INIT Init, WDF_PNPPOWER_EVENT_CALLBACKS *Callbacks);
VOID WdfDeviceInitSetIoInCallerContextCallback(
    PWDFDEVICE_INIT Init, EVT_WDF_IO_IN_CALLER_CONTEXT *Callback);
VOID WdfDeviceInitSetFileObjectConfig(PWDFDEVICE_INIT Init,
                                      WDF_FILEOBJECT_CONFIG *Config,
                                      WDF_OBJECT_ATTRIBUTES *Attributes);
#define WdfDeviceInitSetIoType(i, t) ((void)(i), (void)(t))
NTSTATUS WdfDeviceCreate(PWDFDEVICE_INIT *Init, WDF_OBJECT_ATTRIBUTES *Attributes,
                         WDFDEVICE *Device);
NTSTATUS WdfDeviceCreateDeviceInterface(WDFDEVICE Device, const GUID *Class,
                                        PUNICODE_STRING Reference);
NTSTATUS WdfWaitLockCreate(WDF_OBJECT_ATTRIBUTES *Attributes, WDFWAITLOCK *Lock);
NTSTATUS WdfIoQueueCreate(WDFDEVICE Device, WDF_IO_QUEUE_CONFIG *Config,
                          WDF_OBJECT_ATTRIBUTES *Attributes, WDFQUEUE *Queue);
NTSTATUS WdfTimerCreate(WDF_TIMER_CONFIG *Config,
                        WDF_OBJECT_ATTRIBUTES *Attributes, WDFTIMER *Timer);

/* --- KMDF: use --------------------------------------------------------------- */

enum { DevicePropertyBusNumber, DevicePropertyAddress, DevicePropertyHardwareID };
NTSTATUS WdfFdoInitQueryProperty(PWDFDEVICE_INIT Init, int Property, ULONG Length,
                                 PVOID Buffer, PULONG ResultLength);

VOID WdfWaitLockAcquire(WDFWAITLOCK Lock, PLONGLONG Timeout);
VOID WdfWaitLockRelease(WDFWAITLOCK Lock);
BOOLEAN WdfTimerStart(WDFTIMER Timer, LONGLONG DueTime);
BOOLEAN WdfTimerStop(WDFTIMER Timer, BOOLEAN Wait);
#define WdfTimerGetParentObject(t) ((t)->Parent)
ULONG WdfCmResourceListGetCount(WDFCMRESLIST List);
PCM_PARTIAL_RESOURCE_DESCRIPTOR WdfCmResourceListGetDescriptor(
    WDFCMRESLIST List, ULONG Index);
NTSTATUS WdfFdoQueryForInterface(WDFDEVICE Device, const GUID *Type,
                                 PINTERFACE Interface, USHORT Size,
                                 USHORT Version, PVOID Data);
NTSTATUS WdfDeviceQueryProperty(WDFDEVICE Device, int Property, ULONG Length,
                                PVOID Buffer, PULONG ResultLength);
#define WdfDeviceWdmGetPhysicalDevice(d) ((PVOID)(d))
WDFDEVICE WdfFileObjectGetDevice(WDFFILEOBJECT File);
WDFDEVICE WdfIoQueueGetDevice(WDFQUEUE Queue);
NTSTATUS WdfDeviceEnqueueRequest(WDFDEVICE Device, WDFREQUEST Request);
VOID WdfRequestGetParameters(WDFREQUEST Request, WDF_REQUEST_PARAMETERS *Params);
NTSTATUS WdfRequestRetrieveInputBuffer(WDFREQUEST Request, size_t Minimum,
                                       PVOID *Buffer, size_t *Length);
NTSTATUS WdfRequestRetrieveOutputBuffer(WDFREQUEST Request, size_t Minimum,
                                        PVOID *Buffer, size_t *Length);
#define WdfRequestGetFileObject(r) ((r)->File)
#define WdfRequestWdmGetIrp(r)     ((PIRP)(r))
#define IoGetRequestorProcessId(i) (((WDFREQUEST)(i))->ProcessId)
PUNICODE_STRING WdfFileObjectGetFileName(WDFFILEOBJECT File);
#ifndef RTL_CONSTANT_STRING
#define RTL_CONSTANT_STRING(s) \
    { sizeof(s) - sizeof((s)[0]), sizeof(s), (PWSTR)(s) }
#endif
#define RtlEqualUnicodeString(a, b, fold) \
    ((void)(fold), (a)->Length == (b)->Length && \
     _wcsnicmp((a)->Buffer, (b)->Buffer, (a)->Length / 2) == 0)
BOOLEAN WdfRequestIsCanceled(WDFREQUEST Request);
VOID WdfRequestComplete(WDFREQUEST Request, NTSTATUS Status);
VOID WdfRequestCompleteWithInformation(WDFREQUEST Request, NTSTATUS Status,
                                       ULONG_PTR Information);
