// SPDX-License-Identifier: Apache-2.0
//
// ttwind-taskmgr - puts every card into Task Manager and keeps its percentage moving
//
// A Windows service with two jobs:
//
// - One device per card, for ttwindtm.sys to run on. A card that is added or
//   taken away is noticed. The devices stay when this program ends.
// - Windows counts an engine as busy only while it has work from a program.
//   For each of those devices, this submits a packet ten times a second;
//   ttwindtm.sys keeps each one for as long as the load of the card calls
//   for. Likewise it holds as much of the device's memory as is in use on
//   the card. Nothing is stored there.
//
// From a command window:
//
//   ttwind-taskmgr info     shows what Windows knows about the devices
//   ttwind-taskmgr remove   removes the devices (administrator, service stopped)
//   ttwind-taskmgr run [N]  does the work of the service, for N seconds (administrator)

#include <windows.h>
#include <winioctl.h>
#include <winternl.h>
#include <initguid.h>
#include <devpropdef.h>
#include <devpkey.h>
#include <cfgmgr32.h>
#include <setupapi.h>
#include <newdev.h>
#include <d3dkmthk.h>
#include <stdio.h>
#include <stdarg.h>
#include "ttwindtm.h"
#include "..\driver\ttwind_ioctl.h"

#define NAME L"Tenstorrent"
#define SERVICE L"ttwind-taskmgr"
#define MAX_CARDS 32
#define LOOK_AGAIN_MS 2000
#define GONE_AFTER 5            // looks; a card is away for a moment while its driver is updated
#define TRY_AGAIN_MS 60000      // after Windows has refused a device

#define NOT_FOUND ((NTSTATUS)0xC0000139)    // STATUS_ENTRYPOINT_NOT_FOUND in ntstatus.h

static SERVICE_STATUS_HANDLE service;       // NULL in a command window

// To the command window, or to the Application log of Windows.
static void Say(WORD Type, PCWSTR Format, ...)
{
    WCHAR text[512];
    PCWSTR strings = text;
    va_list values;

    va_start(values, Format);
    _vsnwprintf_s(text, ARRAYSIZE(text), _TRUNCATE, Format, values);
    va_end(values);
    if (service) {
        HANDLE log = RegisterEventSourceW(NULL, SERVICE);
        if (log) {
            ReportEventW(log, Type, 0, 1, NULL, 1, 0, &strings, NULL);
            DeregisterEventSource(log);
        }
    } else {
        printf("%ls\n", text);
    }
}

static WORD Kind(DWORD Error) { return Error ? EVENTLOG_WARNING_TYPE : EVENTLOG_INFORMATION_TYPE; }

// ---- one device per card ----

// Root-enumerated devices. Software devices (SwDeviceCreate) would vanish by
// themselves, but the graphics kernel refuses them: STATUS_NOT_SUPPORTED after
// AddDevice, seen on Windows 11 build 26300.
#define ENUMERATOR L"ROOT\\TTWIND"

static const GUID computeAccelerator = { 0xf01a9d53, 0x3ff6, 0x48d2, { 0x9f, 0x97, 0xc8, 0xa7, 0x00, 0x4b, 0xe1, 0x0c } };

// The card's own place in the PC makes the ID: PCI slot and serial, so each
// card keeps its device whatever is added next to it.
static void DeviceId(PCWSTR Link, WCHAR Id[MAX_DEVICE_ID_LEN])
{
    PCWSTR from = wcsncmp(Link, L"\\\\?\\", 4) ? Link : Link + 4;
    size_t at;

    wcscpy_s(Id, MAX_DEVICE_ID_LEN, ENUMERATOR L"\\");
    for (at = wcslen(Id); *from && wcsncmp(from, L"#{", 2) && at < MAX_DEVICE_ID_LEN - 1; from++) {
        Id[at++] = *from == L'#' || *from == L'\\' || *from == L',' ? L'.' : *from;
    }
    Id[at] = 0;
}

// "&DEV_B140&SUBSYS_00401E52" of the card makes the first hardware ID, the plain one follows.
static DWORD HardwareIds(PCWSTR Link, WCHAR Ids[2 * MAX_DEVICE_ID_LEN])
{
    PCWSTR board = wcsstr(Link, L"&DEV_"), end = board ? wcsstr(board, L"&REV_") : NULL;
    WCHAR *at = Ids;

    ZeroMemory(Ids, 2 * MAX_DEVICE_ID_LEN * sizeof *Ids);
    if (end && end - board < 60) {
        at += swprintf_s(at, MAX_DEVICE_ID_LEN, L"%ls%.*ls", TTWINDTM_HARDWARE_ID, (int)(end - board), board) + 1;
    }
    at += swprintf_s(at, MAX_DEVICE_ID_LEN, L"%ls", TTWINDTM_HARDWARE_ID) + 2;
    return (DWORD)(at - Ids) * sizeof *Ids;
}

// Where the card sits, in the words of Windows ("PCI bus 2, device 0, function 0").
static void CopyLocation(PCWSTR Link, HDEVINFO Set, SP_DEVINFO_DATA *Device)
{
    WCHAR id[MAX_DEVICE_ID_LEN], location[200];
    ULONG idSize = sizeof id, size = sizeof location;
    DEVPROPTYPE type;
    DEVINST card;

#ifdef TTWINDTM_DEMO
    static const WCHAR made[] = L"PCI bus 2, device 0, function 0";
    SetupDiSetDeviceRegistryPropertyW(Set, Device, SPDRP_LOCATION_INFORMATION, (const BYTE *)made, sizeof made);
#endif
    if (CM_Get_Device_Interface_PropertyW(Link, &DEVPKEY_Device_InstanceId, &type, (PBYTE)id, &idSize, 0) == CR_SUCCESS
        && CM_Locate_DevNodeW(&card, id, CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS
        && CM_Get_DevNode_Registry_PropertyW(card, CM_DRP_LOCATION_INFORMATION, NULL, location, &size, 0) == CR_SUCCESS) {
        SetupDiSetDeviceRegistryPropertyW(Set, Device, SPDRP_LOCATION_INFORMATION, (const BYTE *)location, size);
    }
}

static DWORD AddCard(PCWSTR Link, PCWSTR Id)
{
    WCHAR hardware[2 * MAX_DEVICE_ID_LEN];
    DWORD hardwareSize = HardwareIds(Link, hardware);
    HDEVINFO set = SetupDiCreateDeviceInfoList(&computeAccelerator, NULL);
    SP_DEVINFO_DATA device = { .cbSize = sizeof device };
    BOOL restart, registered = FALSE;
    BOOL ok = set != INVALID_HANDLE_VALUE
        && SetupDiCreateDeviceInfoW(set, Id, &computeAccelerator, NAME, NULL, 0, &device)
        && SetupDiSetDeviceRegistryPropertyW(set, &device, SPDRP_HARDWAREID, (const BYTE *)hardware, hardwareSize)
        && (CopyLocation(Link, set, &device), TRUE)
        && (registered = SetupDiCallClassInstaller(DIF_REGISTERDEVICE, set, &device)) != FALSE
        && SetupDiSetDevicePropertyW(set, &device, &DEVPKEY_TTWindTM_Card, DEVPROP_TYPE_STRING, (PBYTE)Link,
                                     (DWORD)(wcslen(Link) + 1) * sizeof(WCHAR), 0)
        && DiInstallDevice(NULL, set, &device, NULL, 0, &restart);    // the best driver Windows has in store
    DWORD error = ok ? 0 : GetLastError();

    if (!ok && registered) {
        DiUninstallDevice(NULL, set, &device, 0, NULL);
    }
    if (set != INVALID_HANDLE_VALUE) {
        SetupDiDestroyDeviceInfoList(set);
    }
    return error;
}

static DWORD RemoveCard(PCWSTR Id)
{
    HDEVINFO set = SetupDiCreateDeviceInfoList(NULL, NULL);
    SP_DEVINFO_DATA device = { .cbSize = sizeof device };
    BOOL ok = set != INVALID_HANDLE_VALUE && SetupDiOpenDeviceInfoW(set, Id, NULL, 0, &device)
        && DiUninstallDevice(NULL, set, &device, 0, NULL);
    DWORD error = ok ? 0 : GetLastError();

    if (set != INVALID_HANDLE_VALUE) {
        SetupDiDestroyDeviceInfoList(set);
    }
    return error;
}

// The devices made so far, as a list of strings.
static void ListDevices(WCHAR *List, ULONG Chars)
{
    if (CM_Get_Device_ID_ListW(ENUMERATOR, List, Chars, CM_GETIDLIST_FILTER_ENUMERATOR) != CR_SUCCESS) {
        *List = 0;                          // also the answer when there are none
    }
}

static int RemoveAll(void)
{
    static WCHAR devices[MAX_CARDS * MAX_DEVICE_ID_LEN];
    int failed = 0;

    ListDevices(devices, ARRAYSIZE(devices));
    for (PCWSTR id = devices; *id; id += wcslen(id) + 1) {
        DWORD error = RemoveCard(id);
        Say(Kind(error), L"remove %ls: %lu", id, error);
        failed |= error != 0;
    }
    return failed;
}

// What the driver of the cards offers, as a list of strings.
static BOOL ListCards(WCHAR *List, ULONG Chars, int Pretend)
{
#ifdef TTWINDTM_DEMO
    int at = 0;
    for (int i = 0; i < Pretend; i++) {
        at += swprintf_s(List + at, Chars - at, L"\\\\?\\PCI#VEN_1E52&DEV_B140&SUBSYS_00401E52&REV_00#4&218bd16b&0&%04X#{0}", i) + 1;
    }
    List[at] = 0;
    return TRUE;
#else
    UNREFERENCED_PARAMETER(Pretend);
    return CM_Get_Device_Interface_ListW((LPGUID)&GUID_DEVINTERFACE_TTWIND, NULL, List, Chars, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) == CR_SUCCESS;
#endif
}

static BOOL Has(PCWSTR List, PCWSTR Id)
{
    while (*List && _wcsicmp(List, Id)) {
        List += wcslen(List) + 1;
    }
    return *List != 0;
}

static void MatchCards(int Pretend)
{
    static WCHAR links[MAX_CARDS * TTWINDTM_LINK_CHARS], devices[MAX_CARDS * MAX_DEVICE_ID_LEN], wanted[MAX_CARDS * MAX_DEVICE_ID_LEN];
    static struct { WCHAR Id[MAX_DEVICE_ID_LEN]; int Looks; } gone[MAX_CARDS];
    static ULONGLONG notBefore;
    static DWORD lastError;
    WCHAR *end = wanted;
    int cards = 0, g = 0;

    if (!ListCards(links, ARRAYSIZE(links), Pretend)) {
        return;                             // changing right now: look again next time
    }
    ListDevices(devices, ARRAYSIZE(devices));
    for (PCWSTR link = links; *link && cards < MAX_CARDS; link += wcslen(link) + 1, cards++) {
        DeviceId(link, end);
        if (!Has(devices, end) && wcslen(link) < TTWINDTM_LINK_CHARS && GetTickCount64() >= notBefore) {
            DWORD error = AddCard(link, end);
            if (error != lastError || !error) {     // the same trouble only once
                Say(Kind(error), L"add %ls: %lu", end, error);
            }
            lastError = error;
            if (error) {
                notBefore = GetTickCount64() + TRY_AGAIN_MS;
            }
        }
        end += wcslen(end) + 1;
    }
    *end = 0;
    for (PCWSTR id = devices; *id && g < MAX_CARDS; id += wcslen(id) + 1, g++) {
        // The list keeps its order, so a slot is normally still about the same device.
        if (_wcsicmp(gone[g].Id, id) || Has(wanted, id)) {
            wcscpy_s(gone[g].Id, MAX_DEVICE_ID_LEN, id);
            gone[g].Looks = 0;
        }
        if (!Has(wanted, id) && ++gone[g].Looks >= GONE_AFTER) {
            DWORD error = RemoveCard(id);
            Say(Kind(error), L"remove %ls: %lu", id, error);
            gone[g].Looks = 0;
        }
    }
}

// ---- the adapters Windows makes of them ----

static BOOL Query(D3DKMT_HANDLE Adapter, KMTQUERYADAPTERINFOTYPE Type, void *Data, UINT Size)
{
    D3DKMT_QUERYADAPTERINFO q = { .hAdapter = Adapter, .Type = Type, .pPrivateDriverData = Data, .PrivateDriverDataSize = Size };
    return NT_SUCCESS(D3DKMTQueryAdapterInfo(&q));
}

static void CloseAdapter(D3DKMT_HANDLE Adapter)
{
    D3DKMT_CLOSEADAPTER c = { Adapter };
    D3DKMTCloseAdapter(&c);
}

// Ours are compute-only and carry the name from the INF. The caller closes them.
static ULONG FindAdapters(D3DKMT_ADAPTERINFO *Found, ULONG Max)
{
    typedef NTSTATUS (APIENTRY ENUMERATE)(D3DKMT_ENUMADAPTERS3 *);
    static D3DKMT_ADAPTERINFO list[MAX_ENUM_ADAPTERS * 4];
    static D3DKMT_DRIVER_DESCRIPTION name;
    // d3dkmthk.h: compute-only adapters are left out unless they are asked for.
    D3DKMT_ENUMADAPTERS3 e = { .Filter = { .IncludeComputeOnly = 1 }, .NumAdapters = ARRAYSIZE(list), .pAdapters = list };
    // In gdi32.dll, but not in the SDK's gdi32.lib.
    ENUMERATE *enumerate = (ENUMERATE *)GetProcAddress(GetModuleHandleW(L"gdi32.dll"), "D3DKMTEnumAdapters3");
    NTSTATUS status = enumerate ? enumerate(&e) : NOT_FOUND;
    ULONG count = 0;

    if (!NT_SUCCESS(status)) {
        static NTSTATUS last;
        if (status != last) {
            Say(EVENTLOG_WARNING_TYPE, L"adapters: %08lx", status);
        }
        last = status;
        return 0;
    }
    for (ULONG i = 0; i < e.NumAdapters; i++) {
        D3DKMT_ADAPTERTYPE type = { 0 };
        if (count < Max && Query(list[i].hAdapter, KMTQAITYPE_ADAPTERTYPE, &type, sizeof type) && type.ComputeOnly
            && Query(list[i].hAdapter, KMTQAITYPE_DRIVER_DESCRIPTION, &name, sizeof name)
            && !wcsncmp(name.DriverDescription, NAME, wcslen(NAME))) {
            Found[count++] = list[i];
        } else {
            CloseAdapter(list[i].hAdapter);
        }
    }
    return count;
}

static int Info(void)
{
    D3DKMT_ADAPTERINFO found[MAX_CARDS];
    ULONG count = FindAdapters(found, MAX_CARDS);

    for (ULONG i = 0; i < count; i++) {
        D3DKMT_HANDLE a = found[i].hAdapter;
        D3DKMT_ADAPTER_PERFDATA p = { 0 };
        D3DKMT_ADAPTER_PERFDATACAPS caps = { 0 };
        D3DKMT_NODE_PERFDATA n = { 0 };
        printf("%lu:", i);
        if (Query(a, KMTQAITYPE_ADAPTERPERFDATA, &p, sizeof p)) {
            printf(" power %.1f %%, temperature %.1f C, fan %lu rpm;", p.Power / 10.0, p.Temperature / 10.0, p.FanRPM);
        }
        if (Query(a, KMTQAITYPE_ADAPTERPERFDATA_CAPS, &caps, sizeof caps)) {
            printf(" warning at %.1f C, limit %.1f C;", caps.TemperatureWarning / 10.0, caps.TemperatureMax / 10.0);
        }
        if (Query(a, KMTQAITYPE_NODEPERFDATA, &n, sizeof n)) {
            printf(" clock %llu of %llu MHz", n.Frequency / 1000000, n.MaxFrequency / 1000000);
        }
        printf("\n");
        CloseAdapter(a);
    }
    if (!count) {
        printf("no adapter found\n");
    }
    return !count;
}

// ---- work for each adapter ----

typedef struct {
    HANDLE Thread;                          // NULL: free slot
    D3DKMT_ADAPTERINFO Adapter;
} FEEDER;

static FEEDER feeders[MAX_CARDS];

// Memory is held in pieces: up to 32 of the largest size, then one of each
// half as large, down to 16 MB. Which ones follows from the amount alone.
#define LARGE_PIECES 32
#define LARGE_PIECE (1ull << 30)
#define PIECES (LARGE_PIECES + 6)

//
// Windows wants a place in this process to page a piece out to, and would
// set memory of the PC aside for all of it. An empty (sparse) file takes its
// place: nothing is ever written there.
typedef struct {
    D3DKMT_HANDLE Allocation;               // 0: not held
    void *Place;
} PIECE;

static HANDLE EmptyFile(void)
{
    static HANDLE mapping;
    WCHAR folder[MAX_PATH], path[MAX_PATH];
    LARGE_INTEGER size = { .QuadPart = LARGE_PIECE };
    DWORD done;

    if (!mapping && GetTempPathW(MAX_PATH, folder) && GetTempFileNameW(folder, L"ttw", 0, path)) {
        HANDLE file = CreateFileW(path, GENERIC_READ | GENERIC_WRITE | DELETE, 0, NULL, CREATE_ALWAYS,
                                  FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, NULL);
        if (file != INVALID_HANDLE_VALUE) {
            if (DeviceIoControl(file, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &done, NULL)
                && SetFilePointerEx(file, size, NULL, FILE_BEGIN) && SetEndOfFile(file)) {
                mapping = CreateFileMappingW(file, NULL, PAGE_READWRITE, 0, 0, NULL);
            }
            if (!mapping) {
                CloseHandle(file);          // else it stays open, and the file with it, to the end of the program
            }
        }
    }
    return mapping;
}

static void Release(D3DKMT_HANDLE Device, PIECE *Piece)
{
    if (Piece->Allocation) {
        D3DKMTDestroyAllocation2(&(D3DKMT_DESTROYALLOCATION2){ .hDevice = Device, .phAllocationList = &Piece->Allocation, .AllocationCount = 1 });
    }
    if (Piece->Place) {
        UnmapViewOfFile(Piece->Place);
    }
    *Piece = (PIECE){ 0 };
}

static NTSTATUS Hold(D3DKMT_HANDLE Device, D3DKMT_HANDLE Queue, PIECE *Piece, UINT64 Size)
{
    TTWINDTM_ALLOCATION data = { Size };
    D3DDDI_ALLOCATIONINFO2 info = { .pPrivateDriverData = &data, .PrivateDriverDataSize = sizeof data };
    D3DKMT_CREATEALLOCATION create = { .hDevice = Device, .NumAllocations = 1, .pAllocationInfo2 = &info };
    D3DDDI_MAKERESIDENT resident = { .hPagingQueue = Queue, .NumAllocations = 1, .AllocationList = &Piece->Allocation };
    HANDLE file = EmptyFile();
    NTSTATUS status;

    info.pSystemMem = Piece->Place = file ? MapViewOfFile(file, FILE_MAP_WRITE, 0, 0, (SIZE_T)Size) : NULL;
    status = Piece->Place ? D3DKMTCreateAllocation2(&create) : NOT_FOUND;
    if (NT_SUCCESS(status)) {
        Piece->Allocation = info.hAllocation;
        status = D3DKMTMakeResident(&resident); // success also means "soon"
    }
    if (!NT_SUCCESS(status)) {
        Release(Device, Piece);
    }
    return status;
}

static void HoldMemory(D3DKMT_HANDLE Device, D3DKMT_HANDLE Queue, PIECE Pieces[PIECES], UINT64 Used)
{
    static NTSTATUS last;

    for (int i = 0; i < PIECES; i++) {
        UINT64 size = i < LARGE_PIECES ? LARGE_PIECE : LARGE_PIECE >> (i - LARGE_PIECES + 1);
        BOOL wanted = i < LARGE_PIECES ? Used / LARGE_PIECE > (UINT64)i : (Used & size) != 0;

        if (wanted && !Pieces[i].Allocation) {
            NTSTATUS status = Hold(Device, Queue, &Pieces[i], size);
            if (!NT_SUCCESS(status)) {
                if (status != last) {
                    Say(EVENTLOG_WARNING_TYPE, L"memory of the card: %08lx", status);
                }
                last = status;
                return;
            }
        } else if (!wanted) {
            Release(Device, &Pieces[i]);
        }
    }
}

static DWORD WINAPI Feed(LPVOID Context)
{
    D3DKMT_HANDLE adapter = ((FEEDER *)Context)->Adapter.hAdapter;
    D3DKMT_CREATEDEVICE device = { .hAdapter = adapter };
    D3DKMT_HANDLE contexts[TTWINDTM_ENGINES];
    D3DKMT_CREATEPAGINGQUEUE queue = { .Priority = D3DDDI_PAGINGQUEUE_PRIORITY_NORMAL };
    PIECE pieces[PIECES] = { 0 };
    unsigned round = 0;
    NTSTATUS status = D3DKMTCreateDevice(&device);

    if (NT_SUCCESS(status)) {
        queue.hDevice = device.hDevice;
        for (UINT i = 0; i < TTWINDTM_ENGINES && NT_SUCCESS(status); i++) {
            D3DKMT_CREATECONTEXTVIRTUAL context = { .hDevice = device.hDevice, .NodeOrdinal = i, .EngineAffinity = 1,
                                                    .ClientHint = D3DKMT_CLIENTHINT_UNKNOWN };
            status = D3DKMTCreateContextVirtual(&context);
            contexts[i] = context.hContext;
        }
        BOOL memory = NT_SUCCESS(D3DKMTCreatePagingQueue(&queue));
        // Ends when the card, its device or the driver goes away.
        while (NT_SUCCESS(status)) {
            // Nothing reads the commands, but Windows drops a submission of length 0.
            for (int i = 0; i < TTWINDTM_ENGINES && NT_SUCCESS(status); i++) {
                D3DKMT_SUBMITCOMMAND s = { .Commands = 0x10000, .CommandLength = 16, .BroadcastContextCount = 1,
                                           .BroadcastContext = { contexts[i] } };
                status = D3DKMTSubmitCommand(&s);
            }
            if (memory && ++round % 10 == 0) {
                TTWINDTM_STATE state;
                if (Query(adapter, KMTQAITYPE_UMDRIVERPRIVATE, &state, sizeof state)) {
                    HoldMemory(device.hDevice, queue.hPagingQueue, pieces, state.MemoryUsed);
                }
            }
            Sleep(TTWINDTM_PERIOD_MS);
        }
        // Takes the contexts, what is still queued with it and the memory.
        D3DKMTDestroyDevice(&(D3DKMT_DESTROYDEVICE){ .hDevice = device.hDevice });
        for (int i = 0; i < PIECES; i++) {
            pieces[i].Allocation = 0;
            Release(0, &pieces[i]);
        }
    }
    CloseAdapter(adapter);
    return status;
}

static void MatchFeeders(void)
{
    D3DKMT_ADAPTERINFO found[MAX_CARDS];
    ULONG count = FindAdapters(found, MAX_CARDS);

    for (int i = 0; i < MAX_CARDS; i++) {
        if (feeders[i].Thread && WaitForSingleObject(feeders[i].Thread, 0) == WAIT_OBJECT_0) {
            CloseHandle(feeders[i].Thread);
            feeders[i].Thread = NULL;
        }
    }
    for (ULONG f = 0; f < count; f++) {
        FEEDER *slot = NULL;
        BOOL known = FALSE;
        for (int i = 0; i < MAX_CARDS && !known; i++) {
            if (!feeders[i].Thread) {
                slot = slot ? slot : &feeders[i];
            } else {
                known = !memcmp(&feeders[i].Adapter.AdapterLuid, &found[f].AdapterLuid, sizeof(LUID));
            }
        }
        if (!known && slot) {
            slot->Adapter = found[f];
            slot->Thread = CreateThread(NULL, 0, Feed, slot, 0, NULL);
            known = !slot->Thread;
        }
        if (known || !slot) {
            CloseAdapter(found[f].hAdapter);
        }
    }
}

// ---- the program ----

static HANDLE stop;

static int Run(ULONGLONG Length, int Pretend)
{
    ULONGLONG start = GetTickCount64();

    do {
        // Test version: halfway through, one of the made-up cards is taken away.
        MatchCards(Length && Pretend > 1 && GetTickCount64() - start > Length / 2 ? Pretend - 1 : Pretend);
        MatchFeeders();
    } while (WaitForSingleObject(stop, LOOK_AGAIN_MS) == WAIT_TIMEOUT && (!Length || GetTickCount64() - start < Length));
    return 0;                               // the end of the program ends the feeders
}

static void Report(DWORD State)
{
    SERVICE_STATUS s = { .dwServiceType = SERVICE_WIN32_OWN_PROCESS, .dwCurrentState = State };

    s.dwControlsAccepted = State == SERVICE_RUNNING ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN : 0;
    // Making or removing a device takes a few seconds.
    s.dwWaitHint = State == SERVICE_STOP_PENDING ? 30000 : 0;
    SetServiceStatus(service, &s);
}

static DWORD WINAPI Control(DWORD Code, DWORD Event, LPVOID Data, LPVOID Context)
{
    UNREFERENCED_PARAMETER(Event);
    UNREFERENCED_PARAMETER(Data);
    UNREFERENCED_PARAMETER(Context);
    if (Code == SERVICE_CONTROL_STOP || Code == SERVICE_CONTROL_SHUTDOWN) {
        Report(SERVICE_STOP_PENDING);
        SetEvent(stop);
        return NO_ERROR;
    }
    return Code == SERVICE_CONTROL_INTERROGATE ? NO_ERROR : ERROR_CALL_NOT_IMPLEMENTED;
}

static void WINAPI ServiceMain(DWORD Count, LPWSTR *Arguments)
{
    UNREFERENCED_PARAMETER(Count);
    UNREFERENCED_PARAMETER(Arguments);
    service = RegisterServiceCtrlHandlerExW(SERVICE, Control, NULL);
    if (service) {
        Report(SERVICE_RUNNING);
        Run(0, 2);
        Report(SERVICE_STOPPED);
    }
}

int wmain(int argc, wchar_t **argv)
{
    static const SERVICE_TABLE_ENTRYW table[] = { { SERVICE, ServiceMain }, { 0 } };

    stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!stop) {
        return 1;
    }
    if (argc == 1 && StartServiceCtrlDispatcherW(table)) {
        return 0;                           // Windows had started it as a service
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc > 1 && !wcscmp(argv[1], L"info")) {
        return Info();
    }
    if (argc > 1 && !wcscmp(argv[1], L"remove")) {
        return RemoveAll();
    }
    if (argc > 1 && !wcscmp(argv[1], L"run")) {
        return Run(argc > 2 ? wcstoul(argv[2], NULL, 10) * 1000ull : 0, argc > 3 ? _wtoi(argv[3]) : 1);
    }
    printf("usage: ttwind-taskmgr info | remove | run [seconds]\n"
           "Keeps the Tenstorrent cards in Task Manager. Windows runs it as a service.\n");
    return 2;
}
