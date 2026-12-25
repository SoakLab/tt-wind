/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Just enough of the kernel and KMDF API to compile the driver's device
 * start path (device.c, arc.c, tlb.c, sysmem.c) as an ordinary program
 * for board_sim.c. ntifs.h, wdf.h and wdmguid.h here forward to this file.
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

typedef LARGE_INTEGER PHYSICAL_ADDRESS;

/* --- Checks ----------------------------------------------------------- */

void SimFail(const char *What, const char *File, int Line);

#undef NT_ASSERT
#define NT_ASSERT(e)  ((e) ? (void)0 : SimFail(#e, __FILE__, __LINE__))
#define PAGED_CODE()  ((void)0)
#define KdPrint(args) ((void)0)

/* --- Device memory: every access goes to the simulated card ------------ */

ULONG READ_REGISTER_ULONG(volatile ULONG *Register);
VOID WRITE_REGISTER_ULONG(volatile ULONG *Register, ULONG Value);
PVOID MmMapIoSpaceEx(PHYSICAL_ADDRESS Phys, SIZE_T Length, ULONG Protect);
VOID MmUnmapIoSpace(PVOID Va, SIZE_T Length);

/* --- Time: virtual, advanced by waits and register accesses ------------ */

enum { KernelMode, UserMode };
ULONG64 KeQueryInterruptTime(VOID);
NTSTATUS KeDelayExecutionThread(int Mode, BOOLEAN Alertable,
                                PLARGE_INTEGER Interval);
#define KeMemoryBarrier() MemoryBarrier()

/* --- Host memory ------------------------------------------------------- */

enum { MmNonCached, MmCached };
typedef ULONG NODE_REQUIREMENT;
#define MM_ANY_NODE_OK 0x80000000u
PVOID MmAllocateContiguousMemorySpecifyCacheNode(
    SIZE_T Bytes, PHYSICAL_ADDRESS Lowest, PHYSICAL_ADDRESS Highest,
    PHYSICAL_ADDRESS Boundary, int CacheType, NODE_REQUIREMENT Node);
VOID MmFreeContiguousMemorySpecifyCache(PVOID Va, SIZE_T Bytes, int CacheType);
PHYSICAL_ADDRESS MmGetPhysicalAddress(PVOID Va);
NTSTATUS IoGetDeviceNumaNode(PVOID Pdo, PUSHORT Node);

/* --- PnP resources and PCI identity ------------------------------------ */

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

/* --- KMDF -------------------------------------------------------------- */

typedef struct WDFDEVICE__ *WDFDEVICE;
typedef struct WDFFILEOBJECT__ *WDFFILEOBJECT;
typedef struct WDFQUEUE__ *WDFQUEUE;
typedef struct WDFDRIVER__ *WDFDRIVER;
typedef struct WDFDEVICE_INIT *PWDFDEVICE_INIT;
typedef struct SIM_LOCK { int Held; } *WDFWAITLOCK;
typedef struct SIM_REQUEST { PVOID Out; size_t OutLength; } *WDFREQUEST;
typedef struct SIM_RESOURCES {
    ULONG Count;
    CM_PARTIAL_RESOURCE_DESCRIPTOR Items[4];
} *WDFCMRESLIST;

/* A device handle is a pointer to its context. */
#define WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(type, accessor) \
    static __inline type *accessor(PVOID Handle) { return (type *)Handle; }

typedef NTSTATUS DRIVER_INITIALIZE(PVOID DriverObject, PUNICODE_STRING Path);
typedef NTSTATUS EVT_WDF_DRIVER_DEVICE_ADD(WDFDRIVER, PWDFDEVICE_INIT);
typedef VOID EVT_WDF_DEVICE_FILE_CREATE(WDFDEVICE, WDFREQUEST, WDFFILEOBJECT);
typedef VOID EVT_WDF_FILE_CLEANUP(WDFFILEOBJECT);
typedef VOID EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL(WDFQUEUE, WDFREQUEST, size_t,
                                                size_t, ULONG);
typedef NTSTATUS EVT_WDF_DEVICE_PREPARE_HARDWARE(WDFDEVICE, WDFCMRESLIST,
                                                 WDFCMRESLIST);
typedef NTSTATUS EVT_WDF_DEVICE_RELEASE_HARDWARE(WDFDEVICE, WDFCMRESLIST);
typedef NTSTATUS EVT_WDF_DEVICE_SELF_MANAGED_IO_INIT(WDFDEVICE);
typedef NTSTATUS EVT_WDF_DEVICE_SELF_MANAGED_IO_RESTART(WDFDEVICE);
typedef NTSTATUS EVT_WDF_DEVICE_SELF_MANAGED_IO_SUSPEND(WDFDEVICE);

enum { DevicePropertyBusNumber, DevicePropertyAddress };

VOID WdfWaitLockAcquire(WDFWAITLOCK Lock, PLONGLONG Timeout);
VOID WdfWaitLockRelease(WDFWAITLOCK Lock);
ULONG WdfCmResourceListGetCount(WDFCMRESLIST List);
PCM_PARTIAL_RESOURCE_DESCRIPTOR WdfCmResourceListGetDescriptor(
    WDFCMRESLIST List, ULONG Index);
NTSTATUS WdfFdoQueryForInterface(WDFDEVICE Device, const GUID *Type,
                                 PINTERFACE Interface, USHORT Size,
                                 USHORT Version, PVOID Data);
NTSTATUS WdfDeviceQueryProperty(WDFDEVICE Device, int Property, ULONG Length,
                                PVOID Buffer, PULONG ResultLength);
PVOID WdfDeviceWdmGetPhysicalDevice(WDFDEVICE Device);
NTSTATUS WdfRequestRetrieveInputBuffer(WDFREQUEST Request, size_t Minimum,
                                       PVOID *Buffer, size_t *Length);
NTSTATUS WdfRequestRetrieveOutputBuffer(WDFREQUEST Request, size_t Minimum,
                                        PVOID *Buffer, size_t *Length);
WDFFILEOBJECT WdfRequestGetFileObject(WDFREQUEST Request);

/* --- User mappings: the start path never gets here --------------------- */

typedef struct EPROCESS__ *PEPROCESS;
typedef struct KPROCESS__ *PRKPROCESS;
typedef struct MDL__ *PMDL;
typedef struct IRP__ *PIRP;
typedef struct { ULONG Unused; } KAPC_STATE;
typedef struct { ULONG SizeOfBitMap; PULONG Buffer; } RTL_BITMAP, *PRTL_BITMAP;

#define PAGE_SIZE 0x1000
#define ViewUnmap 2
#define POOL_FLAG_NON_PAGED 0x40ull
#ifndef OBJ_KERNEL_HANDLE
#define OBJ_KERNEL_HANDLE 0x200L
#endif
#ifndef RTL_CONSTANT_STRING
#define RTL_CONSTANT_STRING(s) \
    { sizeof(s) - sizeof((s)[0]), sizeof(s), (PWSTR)(s) }
#endif
#define ZwCurrentProcess()     ((HANDLE)(LONG_PTR)-1)
#define ObReferenceObject(o)   ((void)(o))
#define ObDereferenceObject(o) ((void)(o))
#define InsertTailList(h, e)   ((void)(h), (void)(e))

NTSTATUS ZwOpenSection(PHANDLE Section, ACCESS_MASK Access,
                       POBJECT_ATTRIBUTES Attributes);
NTSTATUS ZwMapViewOfSection(HANDLE Section, HANDLE Process, PVOID *Base,
                            ULONG_PTR ZeroBits, SIZE_T Commit,
                            PLARGE_INTEGER Offset, PSIZE_T Size, int Inherit,
                            ULONG Type, ULONG Protect);
NTSTATUS ZwClose(HANDLE Handle);
VOID KeStackAttachProcess(PRKPROCESS Process, KAPC_STATE *State);
VOID KeUnstackDetachProcess(KAPC_STATE *State);
PEPROCESS PsGetCurrentProcess(VOID);
PEPROCESS IoGetRequestorProcess(PIRP Irp);
PIRP WdfRequestWdmGetIrp(WDFREQUEST Request);
PVOID ExAllocatePool2(ULONG64 Flags, SIZE_T Bytes, ULONG Tag);
VOID ExFreePoolWithTag(PVOID Block, ULONG Tag);
ULONG RtlFindClearBitsAndSet(PRTL_BITMAP Bitmap, ULONG Count, ULONG Hint);
VOID RtlClearBit(PRTL_BITMAP Bitmap, ULONG Bit);
