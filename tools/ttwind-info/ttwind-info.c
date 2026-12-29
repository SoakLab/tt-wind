/* SPDX-License-Identifier: Apache-2.0 */
/*
 * ttwind-info.c - user-mode test CLI for the tt-wind driver.
 *
 * With no arguments: enumerates device interfaces of
 * GUID_DEVINTERFACE_TTWIND, opens each one, and prints what
 * IOCTL_TTWIND_GET_DEVICE_INFO and IOCTL_TTWIND_LINK_STATUS say. Exits
 * 0 if at least one device was queried successfully, 1 if no devices
 * are present, 2 on error.
 *
 * Changed in the p150 fork, 2026-12-26: prints the PCIe link and the
 * firmware's error register, explains the errors a user can do
 * something about, and has a benchmark.
 *
 * Subcommands (all operate on the first enumerated device):
 *   bar0read <offset>      MAP_BAR(bar0, page around offset, UC), read
 *                          a u32, print it, unmap.
 *   tlbread <x> <y> <addr> Allocate a 2 MiB TLB window, configure it
 *                          for a NOC0 unicast to (x, y) at addr's 2 MiB
 *                          block, MAP_TLB UC, read a u32 at addr within
 *                          the window, print it, unmap, free.
 *   arcmsg <hdr> [w1..w7]  Send a raw 8x u32 ARC (SMC) firmware message
 *                          (missing words are 0), print the response.
 *   arcstatus              Run one ARC discovery probe and print the raw
 *                          observations (boot status via all candidate
 *                          routes, selected route, QCB pointer, queue
 *                          geometry, firmware errors). Exit 0 when the
 *                          queue is there and nothing failed, else 1.
 *   status                 Clock, power, temperatures and the programs that
 *                          use the card, without waking it when it rests.
 *   check                  Look for problems: PCIe link, hardware errors in
 *                          the Windows log, firmware, memory, temperature,
 *                          and every tile of the NOC. Writes nothing.
 *   telemetry [ids]        All values of the firmware's telemetry table,
 *                          without waking the card. With ids also those that
 *                          identify this one card.
 *   sysmem                 QUERY_SYSMEM: print the host sysmem buffer's
 *                          size/NOC address/PCIe tile (or "unavailable").
 *   sysmemtest             MAP_SYSMEM the first 1 MiB, write a pattern
 *                          at offset 0x100 through the cached view, read
 *                          it back over the NOC via a TLB window at the
 *                          PCIe tile (4<<58 + 0x100), PASS/FAIL. Then
 *                          the same with this program's own memory
 *                          (PIN_MEMORY), if the driver can do that.
 *   bench                  Measure the way into the card's memory: aim
 *                          a TLB window, read 4 bytes, copy in both
 *                          directions. Uses 2 MiB of GDDR and puts
 *                          their contents back. Only while no other
 *                          program uses the card.
 *   reset                  IOCTL_TTWIND_RESET_DEVICE (arm; refused while
 *                          any user mapping exists) then poll
 *                          IOCTL_TTWIND_POST_RESET until recovery,
 *                          which can take a minute.
 * Numeric arguments accept 0x-prefixed hex.
 */

#include <windows.h>
#include <winioctl.h>
#include <cfgmgr32.h>
#include <initguid.h>
#include <intrin.h>
#include <winevt.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#include "../../driver/ttwind_ioctl.h"

/* Print "<prefix>: <err> (<message>)" using FormatMessage, and what to
 * do about the errors with which the driver protects the card. */
static void print_win32_error(const char *prefix, DWORD err)
{
    char msg[512];
    DWORD n;

    n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                       NULL, err, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
                       msg, sizeof(msg), NULL);
    if (n != 0) {
        /* Strip trailing CR/LF that FormatMessage appends. */
        while (n > 0 && (msg[n - 1] == '\r' || msg[n - 1] == '\n'))
            msg[--n] = '\0';
        fprintf(stderr, "%s: error %lu (%s)\n", prefix, err, msg);
    } else {
        fprintf(stderr, "%s: error %lu\n", prefix, err);
    }

    switch (err) {
    case ERROR_NOT_READY: /* STATUS_DEVICE_NOT_READY */
        fprintf(stderr, "The card's firmware is still starting. After "
                "power-on this can take a minute.\n");
        break;
    case ERROR_DEVICE_REINITIALIZATION_NEEDED:
        fprintf(stderr, "The driver keeps away from the card: it has stopped "
                "answering, or a reset is\nnot finished. If this stays, "
                "shut the PC down and switch its power off and on.\n");
        break;
    case ERROR_DEVICE_HARDWARE_ERROR:
        fprintf(stderr, "The card's firmware does not answer, so it cannot "
                "reset the card. Nothing was\nchanged. Shut the PC down and "
                "switch its power off and on.\n");
        break;
    }
}

/* Format a byte count into "16.0 MiB (0x1000000)" style. buf must be
 * at least 64 chars. */
static const char *format_size(unsigned __int64 bytes, char *buf, size_t buflen)
{
    static const char *const units[] = { "B", "KiB", "MiB", "GiB", "TiB" };
    double v = (double)bytes;
    size_t u = 0;

    while (v >= 1024.0 && u + 1 < ARRAYSIZE(units)) {
        v /= 1024.0;
        u++;
    }
    if (u == 0)
        snprintf(buf, buflen, "%llu %s", bytes, units[u]);
    else
        snprintf(buf, buflen, "%.1f %s (0x%llx)", v, units[u], bytes);
    return buf;
}

/* Print the PCIe settings that limit how fast data gets to the card. */
static void print_link(HANDLE h)
{
    /* GB/s per lane and direction, by generation */
    static const double lane[] = { 0, 0.25, 0.5, 0.985, 1.969, 3.938 };
    TTWIND_LINK_STATUS_OUT link;
    DWORD returned = 0;
    unsigned gen, width, max_gen, max_width;

    if (!DeviceIoControl(h, IOCTL_TTWIND_LINK_STATUS, NULL, 0,
                         &link, sizeof(link), &returned, NULL) ||
        returned < sizeof(link)) {
        printf("  PCIe link     : not known\n");
        return;
    }
    gen = link.LinkStatus & 0xF;
    width = (link.LinkStatus >> 4) & 0x3F;
    max_gen = link.LinkCapabilities & 0xF;
    max_width = (link.LinkCapabilities >> 4) & 0x3F;

    printf("  PCIe link     : Gen%u x%u", gen, width);
    if (gen < ARRAYSIZE(lane) && max_gen < ARRAYSIZE(lane))
        printf(", %.1f GB/s (the card can do Gen%u x%u, %.1f GB/s)",
               lane[gen] * width, max_gen, max_width,
               lane[max_gen] * max_width);
    printf("\n  PCIe packets  : payload %u B, read requests %u B\n",
           128u << ((link.DeviceControl >> 5) & 7),
           128u << ((link.DeviceControl >> 12) & 7));
}

/* Open one interface path and print its device info. Returns 0 on
 * success, nonzero on failure. */
static int query_device(const wchar_t *path, unsigned index)
{
    TTWIND_DEVICE_INFO_OUT info;
    HANDLE h;
    DWORD returned = 0;
    char sizebuf[64];
    unsigned i;

    printf("Device %u: %ls\n", index, path);

    h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                    OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        print_win32_error("  CreateFile failed", GetLastError());
        return 1;
    }

    if (!DeviceIoControl(h, IOCTL_TTWIND_GET_DEVICE_INFO, NULL, 0,
                         &info, sizeof(info), &returned, NULL)) {
        print_win32_error("  DeviceIoControl(IOCTL_TTWIND_GET_DEVICE_INFO) failed",
                          GetLastError());
        CloseHandle(h);
        return 1;
    }

    if (returned < sizeof(info)) {
        fprintf(stderr, "  short IOCTL reply: %lu bytes, expected %zu\n",
                returned, sizeof(info));
        CloseHandle(h);
        return 1;
    }

    printf("  Vendor ID     : 0x%04x\n", info.VendorId);
    printf("  Device ID     : 0x%04x\n", info.DeviceId);
    printf("  Subsystem     : 0x%04x:0x%04x\n",
           info.SubsystemVendorId, info.SubsystemId);
    printf("  PCI location  : %04x:%02x:%02x.%x\n",
           info.PciDomain, info.Bus, info.Device, info.Function);
    printf("  BAR count     : %u\n", info.BarCount);
    printf("  Own memory    : %s\n", (info.Flags & TTWIND_DEVICE_CAN_PIN) != 0
           ? "the card can reach the memory of programs directly"
           : "no, everything goes through the sysmem buffer");
    for (i = 0; i < TTWIND_MAX_BARS; i++) {
        if (info.Bars[i].Phys == 0 && info.Bars[i].Size == 0)
            continue;
        printf("  BAR%u          : phys 0x%016llx  size %s\n", i,
               info.Bars[i].Phys,
               format_size(info.Bars[i].Size, sizebuf, sizeof(sizebuf)));
    }
    print_link(h);
    CloseHandle(h);
    return 0;
}

/* Return the interface path list (caller frees) or NULL on error. */
static wchar_t *get_interface_list(void)
{
    wchar_t *list = NULL;
    ULONG chars = 0;
    CONFIGRET cr;

    /* The list size can change between the two calls if devices arrive;
     * retry in that case. */
    for (;;) {
        cr = CM_Get_Device_Interface_List_SizeW(
                &chars, (LPGUID)&GUID_DEVINTERFACE_TTWIND, NULL,
                CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
        if (cr != CR_SUCCESS) {
            fprintf(stderr, "CM_Get_Device_Interface_List_Size failed: CR 0x%x\n", cr);
            return NULL;
        }

        free(list);
        list = calloc(chars, sizeof(wchar_t));
        if (list == NULL) {
            fprintf(stderr, "out of memory\n");
            return NULL;
        }

        cr = CM_Get_Device_Interface_ListW(
                (LPGUID)&GUID_DEVINTERFACE_TTWIND, NULL, list, chars,
                CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
        if (cr == CR_SUCCESS)
            return list;
        if (cr != CR_BUFFER_SMALL) {
            fprintf(stderr, "CM_Get_Device_Interface_List failed: CR 0x%x\n", cr);
            free(list);
            return NULL;
        }
    }
}

/* Which card the commands are for: card=<n>, counted from 1. */
static unsigned g_card = 1;

/* That card's entry in the list, or NULL. */
static wchar_t *pick_interface(wchar_t *list)
{
    unsigned i;

    for (i = 1; *list != L'\0'; i++, list += wcslen(list) + 1) {
        if (i == g_card)
            return list;
    }
    return NULL;
}

/* Open the chosen tt-wind device, or INVALID_HANDLE_VALUE. */
static HANDLE open_device(void)
{
    wchar_t *list = get_interface_list();
    wchar_t *path;
    HANDLE h = INVALID_HANDLE_VALUE;

    if (list == NULL)
        return INVALID_HANDLE_VALUE;
    path = pick_interface(list);
    if (path == NULL) {
        if (*list == L'\0')
            fprintf(stderr, "No tt-wind devices found.\n");
        else
            fprintf(stderr, "There is no card %u.\n", g_card);
        free(list);
        return INVALID_HANDLE_VALUE;
    }

    printf("Using device: %ls\n", path);
    h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                    OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE)
        print_win32_error("CreateFile failed", GetLastError());
    free(list);
    return h;
}

/* strtoull with 0x support and error checking; returns 0 on success. */
static int parse_u64(const char *s, unsigned __int64 *out)
{
    char *end = NULL;

    *out = _strtoui64(s, &end, 0);
    if (end == s || *end != '\0') {
        fprintf(stderr, "bad number: '%s'\n", s);
        return 1;
    }
    return 0;
}

/*
 * bar0read <offset>: map the 4 KiB page of BAR0 containing offset (UC),
 * read the u32 at offset, print, unmap.
 */
static int cmd_bar0read(const char *offset_arg)
{
    TTWIND_MAP_BAR_IN map_in;
    TTWIND_MAP_BAR_OUT map_out;
    TTWIND_UNMAP_BAR_IN unmap_in;
    unsigned __int64 offset;
    volatile unsigned int *reg;
    unsigned int value;
    DWORD returned = 0;
    HANDLE h;
    int rc = 2;

    if (parse_u64(offset_arg, &offset))
        return 2;
    if (offset % 4 != 0) {
        fprintf(stderr, "offset must be 4-byte aligned\n");
        return 2;
    }

    h = open_device();
    if (h == INVALID_HANDLE_VALUE)
        return 2;

    memset(&map_in, 0, sizeof(map_in));
    map_in.BarIndex = 0;
    map_in.CacheMode = TTWIND_CACHE_UC;
    map_in.Offset = offset & ~0xFFFull;
    map_in.Length = 0x1000;

    if (!DeviceIoControl(h, IOCTL_TTWIND_MAP_BAR, &map_in, sizeof(map_in),
                         &map_out, sizeof(map_out), &returned, NULL)) {
        print_win32_error("MAP_BAR failed", GetLastError());
        goto out_close;
    }

    reg = (volatile unsigned int *)(ULONG_PTR)
          (map_out.UserVa + (offset & 0xFFFull));
    value = *reg;
    printf("BAR0[0x%llx] = 0x%08x\n", offset, value);
    rc = 0;

    memset(&unmap_in, 0, sizeof(unmap_in));
    unmap_in.UserVa = map_out.UserVa;
    if (!DeviceIoControl(h, IOCTL_TTWIND_UNMAP_BAR, &unmap_in,
                         sizeof(unmap_in), NULL, 0, &returned, NULL)) {
        print_win32_error("UNMAP_BAR failed", GetLastError());
        rc = 2;
    }

out_close:
    CloseHandle(h);
    return rc;
}

/*
 * tlbread <x> <y> <addr>: allocate a 2 MiB TLB window, aim it at core
 * (x, y) on NOC0 (unicast, strict ordering) covering addr's 2 MiB
 * block, map it UC, read the u32 at addr, print, unmap, free.
 */
static int cmd_tlbread(const char *x_arg, const char *y_arg,
                       const char *addr_arg)
{
    static const unsigned __int64 win_mask = TTWIND_TLB_WINDOW_SIZE_2M - 1;
    TTWIND_ALLOCATE_TLB_IN alloc_in;
    TTWIND_ALLOCATE_TLB_OUT alloc_out;
    TTWIND_CONFIGURE_TLB_IN cfg_in;
    TTWIND_MAP_TLB_IN map_in;
    TTWIND_MAP_TLB_OUT map_out;
    TTWIND_UNMAP_BAR_IN unmap_in;
    TTWIND_FREE_TLB_IN free_in;
    unsigned __int64 x, y, addr;
    volatile unsigned int *reg;
    unsigned int value;
    DWORD returned = 0;
    HANDLE h;
    int rc = 2;

    if (parse_u64(x_arg, &x) || parse_u64(y_arg, &y) ||
        parse_u64(addr_arg, &addr))
        return 2;
    if (x > 0x3F || y > 0x3F) {
        fprintf(stderr, "coordinates must be 0..63\n");
        return 2;
    }
    if (addr % 4 != 0) {
        fprintf(stderr, "addr must be 4-byte aligned\n");
        return 2;
    }

    h = open_device();
    if (h == INVALID_HANDLE_VALUE)
        return 2;

    memset(&alloc_in, 0, sizeof(alloc_in));
    alloc_in.Size = TTWIND_TLB_WINDOW_SIZE_2M;
    if (!DeviceIoControl(h, IOCTL_TTWIND_ALLOCATE_TLB, &alloc_in,
                         sizeof(alloc_in), &alloc_out, sizeof(alloc_out),
                         &returned, NULL)) {
        print_win32_error("ALLOCATE_TLB failed", GetLastError());
        goto out_close;
    }
    printf("Allocated TLB window %u\n", alloc_out.TlbId);

    memset(&cfg_in, 0, sizeof(cfg_in));
    cfg_in.TlbId = alloc_out.TlbId;
    cfg_in.Config.Addr = addr & ~win_mask;
    cfg_in.Config.XEnd = (unsigned short)x;
    cfg_in.Config.YEnd = (unsigned short)y;
    cfg_in.Config.Noc = 0;
    cfg_in.Config.Ordering = 1; /* strict, like tt-kmd's kernel TLB */
    if (!DeviceIoControl(h, IOCTL_TTWIND_CONFIGURE_TLB, &cfg_in,
                         sizeof(cfg_in), NULL, 0, &returned, NULL)) {
        print_win32_error("CONFIGURE_TLB failed", GetLastError());
        goto out_free;
    }

    memset(&map_in, 0, sizeof(map_in));
    map_in.TlbId = alloc_out.TlbId;
    map_in.CacheMode = TTWIND_CACHE_UC;
    if (!DeviceIoControl(h, IOCTL_TTWIND_MAP_TLB, &map_in, sizeof(map_in),
                         &map_out, sizeof(map_out), &returned, NULL)) {
        print_win32_error("MAP_TLB failed", GetLastError());
        goto out_free;
    }

    reg = (volatile unsigned int *)(ULONG_PTR)
          (map_out.UserVa + (addr & win_mask));
    value = *reg;
    printf("NOC0 (%llu, %llu) [0x%llx] = 0x%08x\n", x, y, addr, value);
    rc = 0;

    memset(&unmap_in, 0, sizeof(unmap_in));
    unmap_in.UserVa = map_out.UserVa;
    if (!DeviceIoControl(h, IOCTL_TTWIND_UNMAP_BAR, &unmap_in,
                         sizeof(unmap_in), NULL, 0, &returned, NULL)) {
        print_win32_error("UNMAP_BAR failed", GetLastError());
        rc = 2;
    }

out_free:
    memset(&free_in, 0, sizeof(free_in));
    free_in.TlbId = alloc_out.TlbId;
    if (!DeviceIoControl(h, IOCTL_TTWIND_FREE_TLB, &free_in,
                         sizeof(free_in), NULL, 0, &returned, NULL)) {
        print_win32_error("FREE_TLB failed", GetLastError());
        rc = 2;
    }
out_close:
    CloseHandle(h);
    return rc;
}

/*
 * tlbreadx: like tlbread, but every CONFIGURE_TLB field is settable via
 * key=value arguments so window configurations can be A/B tested from
 * user mode without touching the driver. Defaults reproduce tlbread's
 * configuration (NOC0 unicast, strict ordering, UC mapping). The driver
 * replaces settings that can stop the card, see TTWIND_NOC_TLB_CONFIG:
 * linked= has no effect, and staticvc=1 takes the channel for reads.
 *
 *   ttwind-info tlbreadx addr=<addr> xend=<x> yend=<y> [xstart=] [ystart=]
 *               [noc=] [mcast=] [ordering=] [linked=] [staticvc=] [wc=0|1]
 */
static int cmd_tlbreadx(int argc, char **argv)
{
    static const unsigned __int64 win_mask = TTWIND_TLB_WINDOW_SIZE_2M - 1;
    TTWIND_ALLOCATE_TLB_IN alloc_in;
    TTWIND_ALLOCATE_TLB_OUT alloc_out;
    TTWIND_CONFIGURE_TLB_IN cfg_in;
    TTWIND_MAP_TLB_IN map_in;
    TTWIND_MAP_TLB_OUT map_out;
    TTWIND_UNMAP_BAR_IN unmap_in;
    TTWIND_FREE_TLB_IN free_in;
    unsigned __int64 addr = 0, xend = 0, yend = 0, xstart = 0, ystart = 0;
    unsigned __int64 noc = 0, mcast = 0, ordering = 1, linked = 0;
    unsigned __int64 staticvc = 0, wc = 0;
    int have_addr = 0;
    volatile unsigned int *reg;
    unsigned int value;
    DWORD returned = 0;
    HANDLE h;
    int i;
    int rc = 2;

    for (i = 0; i < argc; i++) {
        const char *eq = strchr(argv[i], '=');
        unsigned __int64 *dst = NULL;

        if (eq == NULL) {
            fprintf(stderr, "expected key=value, got '%s'\n", argv[i]);
            return 2;
        }
        if (strncmp(argv[i], "addr=", 5) == 0) {
            dst = &addr;
            have_addr = 1;
        } else if (strncmp(argv[i], "xend=", 5) == 0) {
            dst = &xend;
        } else if (strncmp(argv[i], "yend=", 5) == 0) {
            dst = &yend;
        } else if (strncmp(argv[i], "xstart=", 7) == 0) {
            dst = &xstart;
        } else if (strncmp(argv[i], "ystart=", 7) == 0) {
            dst = &ystart;
        } else if (strncmp(argv[i], "noc=", 4) == 0) {
            dst = &noc;
        } else if (strncmp(argv[i], "mcast=", 6) == 0) {
            dst = &mcast;
        } else if (strncmp(argv[i], "ordering=", 9) == 0) {
            dst = &ordering;
        } else if (strncmp(argv[i], "linked=", 7) == 0) {
            dst = &linked;
        } else if (strncmp(argv[i], "staticvc=", 9) == 0) {
            dst = &staticvc;
        } else if (strncmp(argv[i], "wc=", 3) == 0) {
            dst = &wc;
        } else {
            fprintf(stderr, "unknown key in '%s'\n", argv[i]);
            return 2;
        }
        if (parse_u64(eq + 1, dst))
            return 2;
    }

    if (!have_addr) {
        fprintf(stderr, "tlbreadx: addr= is required\n");
        return 2;
    }
    if (addr % 4 != 0) {
        fprintf(stderr, "addr must be 4-byte aligned\n");
        return 2;
    }
    if (xend > 0x3F || yend > 0x3F || xstart > 0x3F || ystart > 0x3F ||
        noc > 1 || mcast > 1 || ordering > 3 || linked > 1 ||
        staticvc > 1 || wc > 1) {
        fprintf(stderr, "field out of range\n");
        return 2;
    }

    h = open_device();
    if (h == INVALID_HANDLE_VALUE)
        return 2;

    memset(&alloc_in, 0, sizeof(alloc_in));
    alloc_in.Size = TTWIND_TLB_WINDOW_SIZE_2M;
    if (!DeviceIoControl(h, IOCTL_TTWIND_ALLOCATE_TLB, &alloc_in,
                         sizeof(alloc_in), &alloc_out, sizeof(alloc_out),
                         &returned, NULL)) {
        print_win32_error("ALLOCATE_TLB failed", GetLastError());
        goto out_close;
    }

    memset(&cfg_in, 0, sizeof(cfg_in));
    cfg_in.TlbId = alloc_out.TlbId;
    cfg_in.Config.Addr = addr & ~win_mask;
    cfg_in.Config.XEnd = (unsigned short)xend;
    cfg_in.Config.YEnd = (unsigned short)yend;
    cfg_in.Config.XStart = (unsigned short)xstart;
    cfg_in.Config.YStart = (unsigned short)ystart;
    cfg_in.Config.Noc = (unsigned char)noc;
    cfg_in.Config.Mcast = (unsigned char)mcast;
    cfg_in.Config.Ordering = (unsigned char)ordering;
    cfg_in.Config.Linked = (unsigned char)linked;
    cfg_in.Config.StaticVc = (unsigned char)staticvc;
    if (staticvc)
        cfg_in.Config.Direction = TTWIND_TLB_READ;

    printf("TLB %u <- addr=0x%llx end=(%llu,%llu) start=(%llu,%llu) "
           "noc=%llu mcast=%llu ordering=%llu linked=%llu staticvc=%llu "
           "cache=%s\n",
           alloc_out.TlbId, cfg_in.Config.Addr, xend, yend, xstart, ystart,
           noc, mcast, ordering, linked, staticvc, wc ? "WC" : "UC");

    if (!DeviceIoControl(h, IOCTL_TTWIND_CONFIGURE_TLB, &cfg_in,
                         sizeof(cfg_in), NULL, 0, &returned, NULL)) {
        print_win32_error("CONFIGURE_TLB failed", GetLastError());
        goto out_free;
    }

    memset(&map_in, 0, sizeof(map_in));
    map_in.TlbId = alloc_out.TlbId;
    map_in.CacheMode = wc ? TTWIND_CACHE_WC : TTWIND_CACHE_UC;
    if (!DeviceIoControl(h, IOCTL_TTWIND_MAP_TLB, &map_in, sizeof(map_in),
                         &map_out, sizeof(map_out), &returned, NULL)) {
        print_win32_error("MAP_TLB failed", GetLastError());
        goto out_free;
    }

    reg = (volatile unsigned int *)(ULONG_PTR)
          (map_out.UserVa + (addr & win_mask));
    value = *reg;
    printf("NOC%llu (%llu, %llu) [0x%llx] = 0x%08x\n",
           noc, xend, yend, addr, value);
    rc = 0;

    memset(&unmap_in, 0, sizeof(unmap_in));
    unmap_in.UserVa = map_out.UserVa;
    if (!DeviceIoControl(h, IOCTL_TTWIND_UNMAP_BAR, &unmap_in,
                         sizeof(unmap_in), NULL, 0, &returned, NULL)) {
        print_win32_error("UNMAP_BAR failed", GetLastError());
        rc = 2;
    }

out_free:
    memset(&free_in, 0, sizeof(free_in));
    free_in.TlbId = alloc_out.TlbId;
    if (!DeviceIoControl(h, IOCTL_TTWIND_FREE_TLB, &free_in,
                         sizeof(free_in), NULL, 0, &returned, NULL)) {
        print_win32_error("FREE_TLB failed", GetLastError());
        rc = 2;
    }
out_close:
    CloseHandle(h);
    return rc;
}

/*
 * arcmsg <hdr> [w1..w7]: one synchronous ARC (SMC) firmware message.
 * Word 0 is the header (message type in the low byte); unspecified
 * words are zero. Prints the raw 8-word response; the firmware status
 * is response word 0 (0 = success).
 *
 * A safe read-only smoke test is the firmware's TEST message, type
 * 0x90 (tt-kmd uses it as a pure liveness check): `arcmsg 0x90`
 * should return status 0.
 */
static int cmd_arcmsg(int argc, char **argv)
{
    TTWIND_SMC_MSG_INOUT msg_in;
    TTWIND_SMC_MSG_INOUT msg_out;
    DWORD returned = 0;
    HANDLE h;
    int i;
    int rc = 2;

    memset(&msg_in, 0, sizeof(msg_in));
    for (i = 0; i < argc; i++) {
        unsigned __int64 word;

        if (parse_u64(argv[i], &word))
            return 2;
        if (word > 0xFFFFFFFFull) {
            fprintf(stderr, "word %d ('%s') does not fit in 32 bits\n",
                    i, argv[i]);
            return 2;
        }
        msg_in.Message[i] = (unsigned int)word;
    }

    h = open_device();
    if (h == INVALID_HANDLE_VALUE)
        return 2;

    printf("request : ");
    for (i = 0; i < 8; i++)
        printf("%08x%s", msg_in.Message[i], i == 7 ? "\n" : " ");

    if (!DeviceIoControl(h, IOCTL_TTWIND_SMC_MSG, &msg_in, sizeof(msg_in),
                         &msg_out, sizeof(msg_out), &returned, NULL)) {
        print_win32_error("SMC_MSG failed", GetLastError());
        goto out_close;
    }
    if (returned < sizeof(msg_out)) {
        fprintf(stderr, "short SMC_MSG reply: %lu bytes\n", returned);
        goto out_close;
    }

    printf("response: ");
    for (i = 0; i < 8; i++)
        printf("%08x%s", msg_out.Message[i], i == 7 ? "\n" : " ");
    printf("firmware status: 0x%08x (%s)\n", msg_out.Message[0],
           msg_out.Message[0] == 0 ? "ok" : "error");
    rc = 0;

out_close:
    CloseHandle(h);
    return rc;
}

/*
 * Print what the firmware could not start (enum init_stage_id in
 * tt-system-firmware) and whether it is still at it. Returns nonzero if
 * something failed.
 */
static int print_firmware_errors(const TTWIND_ARC_STATUS_OUT *st)
{
    static const char *const names[] = {
        "voltage regulator", "power cable", "Tensix cores",
        "GDDR firmware", "GDDR training",
    };
    unsigned int boot = st->BootStatusLow;
    unsigned i;

    if (st->Route == TTWIND_ARC_ROUTE_NOC_HIGH)
        boot = st->BootStatusHigh;
    else if (st->Route == TTWIND_ARC_ROUTE_AXI)
        boot = st->BootStatusAxi;
    if (((boot >> 1) & 3) == 1)
        printf("The firmware is still starting. After power-on this can "
               "take a minute.\n");

    if (st->ErrorStatus == 0 || st->ErrorStatus == 0xFFFFFFFFu) {
        printf("Firmware errors : %s\n",
               st->ErrorStatus == 0 ? "none" : "not read");
        return 0;
    }
    printf("Firmware errors : 0x%08x", st->ErrorStatus);
    for (i = 0; i < ARRAYSIZE(names); i++) {
        if (st->ErrorStatus & (1u << i))
            printf(", %s", names[i]);
    }
    printf("\n");
    if (st->ErrorStatus & TTWIND_ARC_ERROR_CABLE_FAULT)
        printf("The card's 12V-2x6 power plug is missing or not pushed in "
               "all the way, so its\nfirmware keeps the cores and the "
               "memory switched off. Shut the PC down and check\n"
               "the plug.\n");
    return 1;
}

/*
 * arcstatus: IOCTL_TTWIND_ARC_STATUS - one live, bounded discovery
 * probe, printed raw. Safe: reads only.
 */
static int cmd_arcstatus(void)
{
    static const char *const stage_names[] = {
        "0 (device not started)",
        "1 (no route showed boot-ready)",
        "2 (ready, but queue control block/queue invalid)",
        "3 (message queue located)",
    };
    static const char *const route_names[] = {
        "none",
        "NOC low alias (0x80000000 + APB offset)",
        "NOC high window (0x8_80000000 + APB offset)",
        "BAR0 AXI aperture (0x1FF00000 + APB offset)",
    };
    TTWIND_ARC_STATUS_OUT st;
    DWORD returned = 0;
    HANDLE h;
    int failed;
    int rc = 2;

    h = open_device();
    if (h == INVALID_HANDLE_VALUE)
        return 2;

    if (!DeviceIoControl(h, IOCTL_TTWIND_ARC_STATUS, NULL, 0,
                         &st, sizeof(st), &returned, NULL)) {
        print_win32_error("ARC_STATUS failed", GetLastError());
        goto out_close;
    }
    if (returned < sizeof(st)) {
        fprintf(stderr, "short ARC_STATUS reply: %lu bytes\n", returned);
        goto out_close;
    }

    printf("Stage           : %s\n",
           st.Stage < 4 ? stage_names[st.Stage] : "?");
    printf("Probe NTSTATUS  : 0x%08x\n", st.LastStatus);
    printf("Boot status     : noc-low=0x%08x  noc-high=0x%08x  "
           "axi=0x%08x\n",
           st.BootStatusLow, st.BootStatusHigh, st.BootStatusAxi);
    printf("Selected route  : %s\n",
           st.Route < 4 ? route_names[st.Route] : "?");
    printf("QCB pointer     : 0x%08x\n", st.QcbPtr);
    printf("Queue           : base 0x%08x, %u entries\n",
           st.QueueBase, st.NumEntries);
    failed = print_firmware_errors(&st);
    rc = (st.Stage == TTWIND_ARC_STAGE_QUEUE_OK && !failed) ? 0 : 1;

out_close:
    CloseHandle(h);
    return rc;
}

/*
 * reset: the split arm/recover flow (driver 100.3.4.0+). RESET_DEVICE
 * only ARMS the chip's self-reset and returns immediately (the driver
 * never sleeps or touches MMIO while the device may be off the bus -
 * the 2026-08-30 hard-freeze fix); this tool then polls POST_RESET
 * (config-space probe + config restore + MMIO gate + firmware
 * power-up) about every 100 ms until it succeeds, ~15 s bound. The
 * last of these calls waits for the firmware, up to 60 s. RESET_DEVICE
 * is refused with ERROR_BUSY while any user mapping of device memory
 * exists, and on a p150 with ERROR_DEVICE_HARDWARE_ERROR when the
 * firmware, which does the reset there, does not answer.
 */
static int cmd_reset(void)
{
    TTWIND_RESET_DEVICE_IN reset_in;
    TTWIND_POST_RESET_IN post_in;
    DWORD returned = 0;
    DWORD err;
    DWORD waited;
    HANDLE h;
    int rc = 2;

    h = open_device();
    if (h == INVALID_HANDLE_VALUE)
        return 2;

    memset(&reset_in, 0, sizeof(reset_in));
    printf("Arming device reset...\n");
    if (!DeviceIoControl(h, IOCTL_TTWIND_RESET_DEVICE, &reset_in,
                         sizeof(reset_in), NULL, 0, &returned, NULL)) {
        print_win32_error("RESET_DEVICE failed", GetLastError());
        goto out_close;
    }

    /* Grace period before the first poll: the reset takes a moment to
     * start, and an immediate poll would just see the reset marker
     * still set ("pending"). tt-kmd's userspace sleeps ~2 s here
     * (warm_reset.cpp); 1 s has been ample for one Blackhole. */
    memset(&post_in, 0, sizeof(post_in));
    printf("Waiting for the device to return, up to a minute "
           "(polling POST_RESET)...\n");
    Sleep(1000);

    err = 0;
    for (waited = 0; ; waited += 100) {
        if (DeviceIoControl(h, IOCTL_TTWIND_POST_RESET, &post_in,
                            sizeof(post_in), NULL, 0, &returned, NULL)) {
            printf("Reset complete.\n");
            rc = 0;
            break;
        }
        err = GetLastError();
        /* ERROR_BUSY = reset pending (marker not cleared yet) and
         * ERROR_BAD_UNIT = device not back on the bus yet: both are
         * keep-polling statuses. Other errors are retried too - a
         * restore/MMIO-gate failure is retryable by contract. */
        if (waited >= 15000) {
            if (err == ERROR_BUSY) {
                /* Every poll in the whole budget saw the marker still
                 * set: the chip ignored the trigger. This terminal
                 * diagnosis is deliberately made HERE, not in the
                 * driver - one early sample cannot tell "has not started
                 * yet" from "never will" (the v100.3.4 bug). */
                fprintf(stderr, "device ignored the reset trigger "
                        "(marker never cleared in %lu ms)\n", waited);
                rc = 1;
            } else {
                print_win32_error("POST_RESET failed", err);
            }
            break;
        }
        Sleep(100);
    }

out_close:
    CloseHandle(h);
    return rc;
}

/* Print one IOCTL_TTWIND_SYSMEM_STATUS report. */
static void print_sysmem_status(const TTWIND_SYSMEM_STATUS_OUT *st)
{
    static const char *const stage_names[] = {
        "0 (arm never attempted)",
        "1 (allocation failed - no buffer at any tier)",
        "2 (BAR2 iATU / NOC_ID / kernel TLB mapping missing)",
        "3 (PCIe tile detection failed)",
        "4 (iATU programming failed)",
        "5 (loopback verification failed)",
        "6 (verified - sysmem armed)",
    };
    static const char *const tier_names[] = {
        "not tried", "FAILED", "ok",
    };
    char sizebuf[64];
    unsigned i;

    printf("Arm stage       : %s\n",
           st->Stage < 7 ? stage_names[st->Stage] : "?");
    printf("Arm NTSTATUS    : 0x%08x\n", st->LastStatus);
    printf("Allocation      : %s at phys 0x%016llx\n",
           st->TotalSize != 0
               ? format_size(st->TotalSize, sizebuf, sizeof(sizebuf))
               : "none",
           st->SysmemPhys);
    for (i = 0; i < TTWIND_SYSMEM_ALLOC_TIERS; i++) {
        printf("  tier %u        : %-24s %s\n", i,
               format_size(st->TierBytes[i], sizebuf, sizeof(sizebuf)),
               st->TierResult[i] < 3 ? tier_names[st->TierResult[i]] : "?");
    }
    printf("NOC_ID raw      : 0x%08x (x=%u)  -> PCIe tile x = %u\n",
           st->NocIdRaw, st->NocIdRaw & 0x3F, st->PcieTileX);
    printf("Verified        : %s\n", st->Verified ? "yes" : "no");
    if (st->IatuValid) {
        printf("iATU region 0   : base 0x%08x_%08x  target 0x%08x_%08x\n",
               st->Iatu[1], st->Iatu[0], st->Iatu[3], st->Iatu[2]);
        printf("                  limit 0x%08x_%08x  ctrl1 0x%08x  "
               "ctrl2 0x%08x  ctrl3 0x%08x\n",
               st->Iatu[5], st->Iatu[4], st->Iatu[6], st->Iatu[7],
               st->Iatu[8]);
    } else {
        printf("iATU region 0   : not read (restricted or BAR2 unmapped)\n");
    }
    for (i = 0; i < TTWIND_SYSMEM_LOOPBACK_PROBES; i++) {
        const TTWIND_SYSMEM_PROBE *p = &st->Probes[i];

        /* Wrote0 is 0x74744D30+i whenever the probe ran. */
        if (p->Wrote0 == 0) {
            printf("  probe %u       : not reached\n", i);
            continue;
        }
        printf("  probe %u       : off 0x%09llx  wrote %08x %08x  "
               "read %08x %08x  %s\n",
               i, p->Offset, p->Wrote0, p->Wrote1, p->Read0, p->Read1,
               (p->Read0 == p->Wrote0 && p->Read1 == p->Wrote1)
                   ? "ok" : "MISMATCH");
    }
}

/*
 * sysmem: IOCTL_TTWIND_QUERY_SYSMEM plus the SYSMEM_STATUS diagnostic
 * (which stage of the arm the driver got to, allocation tiers, NOC_ID,
 * iATU readback, loopback probes). Exit 0 when sysmem is available, 1
 * when the driver reports it unavailable, 2 on error.
 */
static int cmd_sysmem(void)
{
    TTWIND_QUERY_SYSMEM_OUT q;
    TTWIND_SYSMEM_STATUS_OUT st;
    DWORD returned = 0;
    char sizebuf[64];
    HANDLE h;
    int rc = 2;

    h = open_device();
    if (h == INVALID_HANDLE_VALUE)
        return 2;

    if (!DeviceIoControl(h, IOCTL_TTWIND_QUERY_SYSMEM, NULL, 0,
                         &q, sizeof(q), &returned, NULL)) {
        print_win32_error("QUERY_SYSMEM failed", GetLastError());
        goto out_close;
    }
    if (returned < sizeof(q)) {
        fprintf(stderr, "short QUERY_SYSMEM reply: %lu bytes\n", returned);
        goto out_close;
    }

    if (q.TotalSize == 0) {
        printf("Sysmem          : unavailable\n");
        rc = 1;
    } else {
        printf("Sysmem          : %s\n",
               format_size(q.TotalSize, sizebuf, sizeof(sizebuf)));
        printf("NOC address     : 0x%016llx\n", q.NocAddress);
        printf("Device I/O addr : 0x%016llx\n", q.DeviceIoAddr);
        printf("Channels        : %u x %s\n", q.ChannelCount,
               format_size(q.ChannelSize, sizebuf, sizeof(sizebuf)));
        printf("Max map bytes   : %s\n",
               format_size(q.MaxMapBytes, sizebuf, sizeof(sizebuf)));
        printf("PCIe tile       : NOC0 (%u, 0)\n", q.PcieTileX);
        rc = 0;
    }

    if (!DeviceIoControl(h, IOCTL_TTWIND_SYSMEM_STATUS, NULL, 0,
                         &st, sizeof(st), &returned, NULL)) {
        /* Diagnostic only; a v100.4.0 driver has no SYSMEM_STATUS. */
        print_win32_error("SYSMEM_STATUS failed", GetLastError());
        goto out_close;
    }
    if (returned < sizeof(st)) {
        fprintf(stderr, "short SYSMEM_STATUS reply: %lu bytes\n",
                returned);
        goto out_close;
    }
    print_sysmem_status(&st);

out_close:
    CloseHandle(h);
    return rc;
}

/*
 * The second half of sysmemtest: the card reads and writes memory of this
 * program that lies in 16 separate pages. Config and window are the TLB
 * window of sysmemtest. Returns 0 if all of it was right, 1 if not, and 2
 * if a request failed.
 */
static int test_own_memory(HANDLE h, TTWIND_CONFIGURE_TLB_IN *config,
                           unsigned __int64 window)
{
    static const unsigned __int64 win_mask = TTWIND_TLB_WINDOW_SIZE_2M - 1;
    enum { PAGES = 16, PAGE = 4096, AT = 0x100 / 4 };
    TTWIND_DEVICE_INFO_OUT info;
    TTWIND_PIN_MEMORY_IN in;
    TTWIND_PIN_MEMORY_OUT out;
    TTWIND_UNPIN_MEMORY_IN unpin;
    volatile unsigned int *memory;
    DWORD returned = 0;
    int page, right = 0, rc = 2;

    if (!DeviceIoControl(h, IOCTL_TTWIND_GET_DEVICE_INFO, NULL, 0,
                         &info, sizeof(info), &returned, NULL)) {
        print_win32_error("GET_DEVICE_INFO failed", GetLastError());
        return 2;
    }
    if ((info.Flags & TTWIND_DEVICE_CAN_PIN) == 0) {
        printf("Own memory: not possible here (Windows has not put the card "
               "behind the IOMMU)\n");
        return 0;
    }

    memory = VirtualAlloc(NULL, PAGES * PAGE, MEM_RESERVE | MEM_COMMIT,
                          PAGE_READWRITE);
    if (memory == NULL)
        return 2;
    memset(&in, 0, sizeof(in));
    in.UserVa = (unsigned __int64)(ULONG_PTR)memory;
    in.Length = PAGES * PAGE;
    if (!DeviceIoControl(h, IOCTL_TTWIND_PIN_MEMORY, &in, sizeof(in),
                         &out, sizeof(out), &returned, NULL)) {
        print_win32_error("PIN_MEMORY failed", GetLastError());
        goto out_free;
    }

    for (page = 0; page < PAGES; page++) {
        unsigned __int64 at = out.CardAddress + (unsigned)page * PAGE;
        volatile unsigned int *mine = memory + page * PAGE / 4 + AT;
        volatile unsigned int *card = (volatile unsigned int *)(ULONG_PTR)
                                      (window + (at & win_mask)) + AT;
        unsigned int value = 0x70696E00u + (unsigned)page;

        config->Config.Addr = at & ~win_mask;
        if (!DeviceIoControl(h, IOCTL_TTWIND_CONFIGURE_TLB, config,
                             sizeof(*config), NULL, 0, &returned, NULL)) {
            print_win32_error("CONFIGURE_TLB failed", GetLastError());
            goto out_unpin;
        }
        mine[0] = value;
        mine[1] = 0;
        MemoryBarrier();
        if (card[0] == value) {
            card[1] = ~value;
            /* This read cannot overtake the write before it. */
            if (card[1] == ~value && mine[1] == ~value)
                right++;
        }
    }
    printf("Own memory: %d of %d pages right, both ways, at NOC 0x%016llx\n",
           right, PAGES, out.CardAddress);
    rc = right == PAGES ? 0 : 1;

out_unpin:
    unpin.UserVa = in.UserVa;
    unpin.Length = in.Length;
    if (!DeviceIoControl(h, IOCTL_TTWIND_UNPIN_MEMORY, &unpin, sizeof(unpin),
                         NULL, 0, &returned, NULL)) {
        print_win32_error("UNPIN_MEMORY failed", GetLastError());
        rc = 2;
    }
out_free:
    VirtualFree((void *)memory, 0, MEM_RELEASE);
    return rc;
}

/*
 * sysmemtest: the end-to-end sysmem acceptance test. QUERY_SYSMEM, MAP
 * the first 1 MiB, write a pattern at offset 0x100 through the cached
 * user view, then read it back OVER THE NOC - through a user TLB window
 * aimed at the PCIe tile at NOC address 4<<58 + 0x100 (the outbound
 * iATU loops it back into the same buffer) - compare, then the same for
 * this program's own memory, PASS/FAIL, unmap/free everything.
 */
static int cmd_sysmemtest(void)
{
    static const unsigned __int64 test_off = 0x100;
    static const unsigned __int64 win_mask = TTWIND_TLB_WINDOW_SIZE_2M - 1;
    TTWIND_QUERY_SYSMEM_OUT q;
    TTWIND_MAP_SYSMEM_IN smap_in;
    TTWIND_MAP_SYSMEM_OUT smap_out;
    TTWIND_ALLOCATE_TLB_IN alloc_in;
    TTWIND_ALLOCATE_TLB_OUT alloc_out;
    TTWIND_CONFIGURE_TLB_IN cfg_in;
    TTWIND_MAP_TLB_IN tmap_in;
    TTWIND_MAP_TLB_OUT tmap_out;
    TTWIND_UNMAP_BAR_IN unmap_in;
    TTWIND_FREE_TLB_IN free_in;
    volatile unsigned int *sysva;
    volatile unsigned int *nocva;
    unsigned __int64 noc_addr;
    unsigned int expect[4];
    unsigned int got[4];
    int mismatch = 0;
    DWORD returned = 0;
    char sizebuf[64];
    HANDLE h;
    int i;
    int rc = 2;
    int have_tlbmap = 0;

    memset(&smap_out, 0, sizeof(smap_out));
    memset(&tmap_out, 0, sizeof(tmap_out));
    memset(&alloc_out, 0, sizeof(alloc_out));

    h = open_device();
    if (h == INVALID_HANDLE_VALUE)
        return 2;

    if (!DeviceIoControl(h, IOCTL_TTWIND_QUERY_SYSMEM, NULL, 0,
                         &q, sizeof(q), &returned, NULL)) {
        print_win32_error("QUERY_SYSMEM failed", GetLastError());
        goto out_close;
    }
    if (q.TotalSize == 0) {
        fprintf(stderr, "sysmem unavailable - FAIL\n");
        goto out_close;
    }
    printf("Sysmem %s at NOC 0x%016llx, PCIe tile (%u, 0)\n",
           format_size(q.TotalSize, sizebuf, sizeof(sizebuf)),
           q.NocAddress, q.PcieTileX);

    /* Map the first 1 MiB of sysmem (cached, contiguous user VA). */
    memset(&smap_in, 0, sizeof(smap_in));
    smap_in.Offset = 0;
    smap_in.Length = 1024 * 1024;
    if (!DeviceIoControl(h, IOCTL_TTWIND_MAP_SYSMEM, &smap_in,
                         sizeof(smap_in), &smap_out, sizeof(smap_out),
                         &returned, NULL)) {
        print_win32_error("MAP_SYSMEM failed", GetLastError());
        goto out_close;
    }
    printf("Mapped %s at user VA 0x%llx\n",
           format_size(smap_out.Length, sizebuf, sizeof(sizebuf)),
           smap_out.UserVa);

    /* Write the pattern through the cached view. */
    sysva = (volatile unsigned int *)(ULONG_PTR)
            (smap_out.UserVa + test_off);
    for (i = 0; i < 4; i++) {
        expect[i] = 0x74747335u + (unsigned int)i * 0x01010101u;
        sysva[i] = expect[i];
    }

    /* TLB window at the PCIe tile covering NOC 4<<58 + test_off. */
    noc_addr = q.NocAddress + test_off;

    memset(&alloc_in, 0, sizeof(alloc_in));
    alloc_in.Size = TTWIND_TLB_WINDOW_SIZE_2M;
    if (!DeviceIoControl(h, IOCTL_TTWIND_ALLOCATE_TLB, &alloc_in,
                         sizeof(alloc_in), &alloc_out, sizeof(alloc_out),
                         &returned, NULL)) {
        print_win32_error("ALLOCATE_TLB failed", GetLastError());
        goto out_unmap_sysmem;
    }

    memset(&cfg_in, 0, sizeof(cfg_in));
    cfg_in.TlbId = alloc_out.TlbId;
    cfg_in.Config.Addr = noc_addr & ~win_mask;
    cfg_in.Config.XEnd = (unsigned short)q.PcieTileX;
    cfg_in.Config.YEnd = 0;
    cfg_in.Config.Noc = 0;
    cfg_in.Config.Ordering = 1; /* strict */
    if (!DeviceIoControl(h, IOCTL_TTWIND_CONFIGURE_TLB, &cfg_in,
                         sizeof(cfg_in), NULL, 0, &returned, NULL)) {
        print_win32_error("CONFIGURE_TLB failed", GetLastError());
        goto out_free_tlb;
    }

    memset(&tmap_in, 0, sizeof(tmap_in));
    tmap_in.TlbId = alloc_out.TlbId;
    tmap_in.CacheMode = TTWIND_CACHE_UC;
    if (!DeviceIoControl(h, IOCTL_TTWIND_MAP_TLB, &tmap_in,
                         sizeof(tmap_in), &tmap_out, sizeof(tmap_out),
                         &returned, NULL)) {
        print_win32_error("MAP_TLB failed", GetLastError());
        goto out_free_tlb;
    }
    have_tlbmap = 1;

    /* Read back over the NOC and compare. */
    nocva = (volatile unsigned int *)(ULONG_PTR)
            (tmap_out.UserVa + (noc_addr & win_mask));
    for (i = 0; i < 4; i++) {
        got[i] = nocva[i];
        printf("  [0x%llx] wrote 0x%08x  NOC(0x%016llx) read 0x%08x  %s\n",
               test_off + 4ull * i, expect[i], noc_addr + 4ull * i,
               got[i], got[i] == expect[i] ? "ok" : "MISMATCH");
        if (got[i] != expect[i])
            mismatch = 1;
    }

    /* Clean the probe bytes up again. */
    for (i = 0; i < 4; i++)
        sysva[i] = 0;

    rc = test_own_memory(h, &cfg_in, tmap_out.UserVa);
    if (mismatch && rc == 0)
        rc = 1;
    printf("sysmemtest: %s\n", rc == 0 ? "PASS" : "FAIL");

    memset(&unmap_in, 0, sizeof(unmap_in));
    unmap_in.UserVa = tmap_out.UserVa;
    if (!DeviceIoControl(h, IOCTL_TTWIND_UNMAP_BAR, &unmap_in,
                         sizeof(unmap_in), NULL, 0, &returned, NULL)) {
        print_win32_error("UNMAP_BAR(tlb) failed", GetLastError());
        rc = 2;
    }
    have_tlbmap = 0;

out_free_tlb:
    if (have_tlbmap) {
        memset(&unmap_in, 0, sizeof(unmap_in));
        unmap_in.UserVa = tmap_out.UserVa;
        DeviceIoControl(h, IOCTL_TTWIND_UNMAP_BAR, &unmap_in,
                        sizeof(unmap_in), NULL, 0, &returned, NULL);
    }
    memset(&free_in, 0, sizeof(free_in));
    free_in.TlbId = alloc_out.TlbId;
    if (!DeviceIoControl(h, IOCTL_TTWIND_FREE_TLB, &free_in,
                         sizeof(free_in), NULL, 0, &returned, NULL)) {
        print_win32_error("FREE_TLB failed", GetLastError());
        rc = 2;
    }

out_unmap_sysmem:
    memset(&unmap_in, 0, sizeof(unmap_in));
    unmap_in.UserVa = smap_out.UserVa;
    if (!DeviceIoControl(h, IOCTL_TTWIND_UNMAP_BAR, &unmap_in,
                         sizeof(unmap_in), NULL, 0, &returned, NULL)) {
        print_win32_error("UNMAP_BAR(sysmem) failed", GetLastError());
        rc = 2;
    }

out_close:
    CloseHandle(h);
    return rc;
}

/* The numbers of what the firmware reports, see g_tags. */
enum {
    TAG_SHUTDOWN_TEMP = 10, TAG_CHIP_TEMP = 11,
    TAG_GDDR_STATUS = 22, TAG_FIRMWARE = 28, TAG_HEARTBEAT = 32,
    TAG_ENABLED_GDDR = 36, TAG_CORRECTED = 46,
    TAG_UNCORRECTED = 50, TAG_GDDR_TEMP = 51, TAG_POWER_LIMIT = 53,
    TAG_POWER = 54, TAG_THROTTLE_TEMP = 56, TAG_THERM_TRIPS = 60,
    TAG_GDDR_ROWS = 87, TAG_MRISC_SILENT = 99,
};
static BOOL read_list(HANDLE h, TTWIND_TELEMETRY_LIST_OUT *list);
static BOOL find_tag(const TTWIND_TELEMETRY_LIST_OUT *list, unsigned tag,
                     unsigned *value);

/* --- bench --------------------------------------------------------------- */

#define WINDOW_SIZE ((size_t)TTWIND_TLB_WINDOW_SIZE_2M)

/* The benchmark's memory: 1 GiB into the first GDDR tile. */
#define BENCH_X    17
#define BENCH_Y    12
#define BENCH_ADDR 0x40000000ull

/*
 * The way into each GDDR chip, as TAG_GDDR_ROWS has it: a chip has three
 * tiles, hexadecimal digit i is the one to use for chip i, and 15 says that
 * there is no chip. tt-metal closes the others for NOC 0 until the card is
 * reset: what is written there is lost (tt-metal, drisc_mode.h). Firmware
 * before 19.12 does not report it. The value here is what tt-metal uses then
 * (blackhole_140_arch.yaml), right for a card with all eight chips.
 */
#define GDDR_ROWS_BEFORE_19_12 0x22220002u
static unsigned g_gddr_rows = GDDR_ROWS_BEFORE_19_12;

static unsigned gddr_row(unsigned chip)
{
    return g_gddr_rows >> 4 * chip & 0xF;
}

typedef struct {
    unsigned int TlbId;
    char        *Va;
} WINDOW;

static double seconds(void)
{
    LARGE_INTEGER now, rate;

    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&rate);
    return (double)now.QuadPart / (double)rate.QuadPart;
}

static unsigned int read32(const char *card)
{
    return *(const volatile unsigned int *)card;
}

static BOOL aim_at(HANDLE h, const WINDOW *w, unsigned x, unsigned y,
                   unsigned __int64 addr, unsigned char ordering)
{
    TTWIND_CONFIGURE_TLB_IN in;
    DWORD returned = 0;

    memset(&in, 0, sizeof(in));
    in.TlbId = w->TlbId;
    in.Config.Addr = addr & ~(unsigned __int64)(WINDOW_SIZE - 1);
    in.Config.XEnd = (unsigned short)x;
    in.Config.YEnd = (unsigned short)y;
    in.Config.Ordering = ordering;
    return DeviceIoControl(h, IOCTL_TTWIND_CONFIGURE_TLB, &in, sizeof(in),
                           NULL, 0, &returned, NULL);
}

static BOOL aim(HANDLE h, const WINDOW *w, unsigned __int64 addr,
                unsigned char ordering)
{
    return aim_at(h, w, BENCH_X, BENCH_Y + gddr_row(0) % 3, addr, ordering);
}

/* Closing the handle takes the window and its mapping away again. */
static BOOL open_window(HANDLE h, unsigned int cache_mode, WINDOW *w)
{
    TTWIND_ALLOCATE_TLB_IN alloc_in;
    TTWIND_ALLOCATE_TLB_OUT alloc_out;
    TTWIND_MAP_TLB_IN map_in;
    TTWIND_MAP_TLB_OUT map_out;
    DWORD returned = 0;

    memset(&alloc_in, 0, sizeof(alloc_in));
    alloc_in.Size = TTWIND_TLB_WINDOW_SIZE_2M;
    if (!DeviceIoControl(h, IOCTL_TTWIND_ALLOCATE_TLB, &alloc_in,
                         sizeof(alloc_in), &alloc_out, sizeof(alloc_out),
                         &returned, NULL))
        return FALSE;
    w->TlbId = alloc_out.TlbId;
    if (!aim(h, w, BENCH_ADDR, TTWIND_NOC_ORDERING_STRICT))
        return FALSE;

    memset(&map_in, 0, sizeof(map_in));
    map_in.TlbId = w->TlbId;
    map_in.CacheMode = cache_mode;
    if (!DeviceIoControl(h, IOCTL_TTWIND_MAP_TLB, &map_in, sizeof(map_in),
                         &map_out, sizeof(map_out), &returned, NULL))
        return FALSE;
    w->Va = (char *)(ULONG_PTR)map_out.UserVa;
    return TRUE;
}

/* Copy one window's worth into write-combined memory. Streaming stores
 * leave the CPU as whole 64-byte packets. */
static void copy_to_card(char *card, const char *buffer)
{
    size_t i;

    for (i = 0; i < WINDOW_SIZE; i += 16)
        _mm_stream_si128((__m128i *)(card + i),
                         _mm_load_si128((const __m128i *)(buffer + i)));
    _mm_sfence();
}

/* The way back. From write-combined memory, streaming loads fetch 64 bytes
 * at a time, ordinary ones 16. */
static void copy_from_card(char *buffer, char *card)
{
    static int streaming = -1;
    size_t i;

    if (streaming < 0)
        streaming = IsProcessorFeaturePresent(PF_SSE4_1_INSTRUCTIONS_AVAILABLE);

    _mm_mfence();
    if (streaming) {
        for (i = 0; i < WINDOW_SIZE; i += 16)
            _mm_store_si128((__m128i *)(buffer + i),
                            _mm_stream_load_si128((__m128i *)(card + i)));
    } else {
        for (i = 0; i < WINDOW_SIZE; i += 16)
            _mm_store_si128((__m128i *)(buffer + i),
                            _mm_load_si128((const __m128i *)(card + i)));
    }
    _mm_mfence();
}

/*
 * Does each GDDR chip keep what is written to it? Writes 2 MiB, reads them
 * back and restores them. Returns one bit for each chip that does not.
 */
static unsigned memory_that_forgets(HANDLE h, const WINDOW *wc,
                                    char *saved, char *pattern, char *back)
{
    unsigned chip, bad = 0;
    size_t i;

    for (chip = 0; chip < 8; chip++) {
        if (gddr_row(chip) > 2)
            continue;
        if (!aim_at(h, wc, BENCH_X + chip / 4,
                    BENCH_Y + chip % 4 * 3 + gddr_row(chip), BENCH_ADDR, TTWIND_NOC_ORDERING_RELAXED)) {
            bad |= 1u << chip;
            continue;
        }
        copy_from_card(saved, wc->Va);
        /* never what is there already */
        for (i = 0; i < WINDOW_SIZE / 8; i++)
            ((unsigned __int64 *)pattern)[i] =
                ~((unsigned __int64 *)saved)[i] ^ (i + chip) * 0x9E3779B97F4A7C15ull;
        copy_to_card(wc->Va, pattern);
        (void)read32(wc->Va + WINDOW_SIZE - 4);
        copy_from_card(back, wc->Va);
        if (memcmp(back, pattern, WINDOW_SIZE) != 0)
            bad |= 1u << chip;
        copy_to_card(wc->Va, saved);
        (void)read32(wc->Va + WINDOW_SIZE - 4);
    }
    return bad;
}

/*
 * bench: time the operations that programs like tt-umd are made of. Both
 * windows show the same 2 MiB, one uncached and one write-combined.
 */
static int cmd_bench(void)
{
    enum { CALLS = 20000, WRITES = 128, READS = 8 };
    static const struct {
        unsigned char ordering;
        const char   *name;
    } modes[] = {
        { TTWIND_NOC_ORDERING_RELAXED, "relaxed" },
        { TTWIND_NOC_ORDERING_STRICT,  "strict " },
    };
    TTWIND_ARC_STATUS_OUT st;
    WINDOW uc, wc;
    DWORD returned = 0;
    char *saved = _aligned_malloc(WINDOW_SIZE, 64);
    char *pattern = _aligned_malloc(WINDOW_SIZE, 64);
    char *back = _aligned_malloc(WINDOW_SIZE, 64);
    double start, took;
    size_t i;
    unsigned m;
    static TTWIND_TELEMETRY_LIST_OUT list;
    unsigned enabled = 0, chips = 0, bad;
    BOOL known = FALSE;
    int wrong = 0;
    int rc = 2;
    HANDLE h;

    if (saved == NULL || pattern == NULL || back == NULL) {
        fprintf(stderr, "out of memory\n");
        return 2;
    }

    h = open_device();
    if (h == INVALID_HANDLE_VALUE)
        return 2;

    /* A tile without a clock, as after a power cable fault, never answers
     * a read. So first ask whether everything has started. */
    if (!DeviceIoControl(h, IOCTL_TTWIND_ARC_STATUS, NULL, 0,
                         &st, sizeof(st), &returned, NULL)) {
        print_win32_error("ARC_STATUS failed", GetLastError());
        goto out_close;
    }
    if (st.Stage != TTWIND_ARC_STAGE_QUEUE_OK || st.ErrorStatus != 0) {
        fprintf(stderr, "The card is not ready, see ttwind-info arcstatus. "
                "Its memory was not touched.\n");
        goto out_close;
    }

    if (read_list(h, &list)) {
        find_tag(&list, TAG_ENABLED_GDDR, &enabled);
        for (enabled &= 0xFF, i = enabled; i != 0; i &= i - 1)
            chips++;
        known = find_tag(&list, TAG_GDDR_ROWS, &g_gddr_rows) || enabled == 0xFF;
    }

    if (!open_window(h, TTWIND_CACHE_UC, &uc) ||
        !open_window(h, TTWIND_CACHE_WC, &wc)) {
        print_win32_error("No TLB window", GetLastError());
        goto out_close;
    }
    copy_from_card(saved, wc.Va);

    print_link(h);
    printf("  Times and speeds to GDDR tile (%d, %d):\n", BENCH_X,
           BENCH_Y + gddr_row(0) % 3);

    start = seconds();
    for (i = 0; i < CALLS; i++) {
        if (!aim(h, &uc, BENCH_ADDR + (~i & 1) * WINDOW_SIZE,
                 TTWIND_NOC_ORDERING_STRICT)) {
            print_win32_error("CONFIGURE_TLB failed", GetLastError());
            goto out_close;
        }
    }
    took = seconds() - start;
    printf("  Aim a window  : %.2f us\n", took / CALLS * 1e6);

    start = seconds();
    for (i = 0; i < CALLS; i++)
        (void)read32(uc.Va + i * 64 % WINDOW_SIZE);
    took = seconds() - start;
    printf("  Read 4 bytes  : %.2f us\n", took / CALLS * 1e6);

    for (m = 0; m < ARRAYSIZE(modes); m++) {
        for (i = 0; i < WINDOW_SIZE / 8; i++)
            ((unsigned __int64 *)pattern)[i] =
                (i + 1 + m) * 0x9E3779B97F4A7C15ull;
        if (!aim(h, &wc, BENCH_ADDR, modes[m].ordering)) {
            print_win32_error("CONFIGURE_TLB failed", GetLastError());
            goto out_restore;
        }

        /* The read at the end returns once the writes have arrived. */
        start = seconds();
        for (i = 0; i < WRITES; i++)
            copy_to_card(wc.Va, pattern);
        (void)read32(wc.Va + WINDOW_SIZE - 4);
        took = seconds() - start;
        printf("  Write, %s: %.2f GB/s\n", modes[m].name,
               WRITES * (double)WINDOW_SIZE / took / 1e9);

        start = seconds();
        for (i = 0; i < READS; i++)
            copy_from_card(back, wc.Va);
        took = seconds() - start;
        printf("  Read,  %s: %.2f GB/s\n", modes[m].name,
               READS * (double)WINDOW_SIZE / took / 1e9);
        wrong |= memcmp(back, pattern, WINDOW_SIZE) != 0;
    }
    rc = 0;

out_restore:
    copy_to_card(wc.Va, saved);
    copy_from_card(back, wc.Va);
    wrong |= memcmp(back, saved, WINDOW_SIZE) != 0;
    printf("  Data          : %s\n",
           wrong ? "WRONG, not what was written" : "correct");
    if (known) {
        bad = memory_that_forgets(h, &wc, saved, pattern, back);
        wrong |= bad != 0;
        if (bad != 0)
            printf("  Memory chips  : 0x%02x of %u DO NOT KEEP what is written. Do not compute\n"
                   "                  with the card; shut the PC down and start it again\n", bad, chips);
        else
            printf("  Memory chips  : all %u keep what is written\n", chips);
    }
    printf("  For comparison, a p150a under Linux in a Gen5 x16 slot: write 7.99 "
           "GB/s,\n  read 4 bytes 0.74 us (measured by the tt-win-kmd project).\n");
    if (wrong)
        rc = 1;

out_close:
    CloseHandle(h);
    _aligned_free(saved);
    _aligned_free(pattern);
    _aligned_free(back);
    return rc;
}

/* --- telemetry ------------------------------------------------------------ */

/* The names in tenstorrent/tt-system-firmware, lib/tenstorrent/bh_arc/
 * telemetry.h (release 19.18), without the TAG_ in front. */
static const char *const g_tags[] = {
    NULL, "BOARD_ID_HIGH", "BOARD_ID_LOW", "ASIC_ID", "HARVESTING_STATE",
    "UPDATE_TELEM_SPEED", "VCORE", "VCORE_POWER", "TDC", "VDD_LIMITS",
    "THM_LIMIT_SHUTDOWN", "ASIC_TEMPERATURE", "VREG_TEMPERATURE",
    "BOARD_TEMPERATURE", "AICLK", "AXICLK", "ARCCLK", "L2CPUCLK0",
    "L2CPUCLK1", "L2CPUCLK2", "L2CPUCLK3", "ETH_LIVE_STATUS", "GDDR_STATUS",
    "GDDR_SPEED", "ETH_FW_VERSION", "GDDR_FW_VERSION", "DM_APP_FW_VERSION",
    "DM_BL_FW_VERSION", "FLASH_BUNDLE_VERSION", "CM_FW_VERSION",
    "L2CPU_FW_VERSION", "FAN_SPEED", "TIMER_HEARTBEAT", "TELEM_ENUM_COUNT",
    "ENABLED_TENSIX_COL", "ENABLED_ETH", "ENABLED_GDDR", "ENABLED_L2CPU",
    "PCIE_USAGE", "INPUT_CURRENT", "NOC_TRANSLATION", "FAN_RPM",
    "GDDR_0_1_TEMP", "GDDR_2_3_TEMP", "GDDR_4_5_TEMP", "GDDR_6_7_TEMP",
    "GDDR_0_1_CORR_ERRS", "GDDR_2_3_CORR_ERRS", "GDDR_4_5_CORR_ERRS",
    "GDDR_6_7_CORR_ERRS", "GDDR_UNCORR_ERRS", "MAX_GDDR_TEMP",
    "ASIC_LOCATION", "BOARD_POWER_LIMIT", "INPUT_POWER", "TDC_LIMIT_MAX",
    "THM_LIMIT_THROTTLE", "FW_BUILD_DATE", "TT_FLASH_VERSION",
    "ENABLED_TENSIX_ROW", "THERM_TRIP_COUNT", "ASIC_ID_HIGH", "ASIC_ID_LOW",
    "AICLK_LIMIT_MAX", "VCORE_POWER_LIMIT_MAX", "AICLK_ARB_MIN",
    "AICLK_ARB_MAX", "ENABLED_MIN_ARB", "ENABLED_MAX_ARB", "AICLK_PPM_INFO",
    "HOST_AICLK_LIMIT", "SMBUS_ERRORS", "GDDR_MRISC_NOC2AXI_PORT",
    "GDDR_WEST_IO_POWER", "GDDR_EAST_IO_POWER", "KERNEL_THROTTLER",
    "NOP_START_COUNT", "NOP_ON_DURATION", "FW_CAPABILITIES_0",
    "FW_ACTIVE_CONFIG_0", "FLASH_JEDEC_ID", "CCFGOVR_STATE", "CCFGOVR_SEQ",
    "BOARD_ID_EXT_HIGH", "BOARD_ID_EXT_MIDDLE", "BOARD_ID_EXT_LOW",
    "EVENT_RING_ADDR", "GDDR_MRISC_TRANSLATED_ROW", "VCOREM_POWER",
    "SERDES_VDDL_POWER", "SERDES_VDD_POWER", "SERDES_VDDH_POWER",
    "GDDR_VDDR_POWER", "GDDR_VDDA_EAST_POWER", "GDDR_VDDA_WEST_POWER",
    "EFUSE_HARVESTED_TENSIX_COL", "EFUSE_HARVESTED_GDDR",
    "EFUSE_HARVESTED_ETH", "EFUSE_HARVESTED_L2CPU",
    "GDDR_MRISC_UNRESPONSIVE", "SUBSTRATE_VERSION",
};

/* Numbers that belong to one single card. */
static BOOL identifies_card(unsigned tag)
{
    return tag == 1 || tag == 2 || tag == 61 || tag == 62 ||
           (tag >= 83 && tag <= 85);
}

/* Open the card only to watch: a card at rest stays at rest. */
static HANDLE open_monitor(void)
{
    wchar_t *list = get_interface_list();
    wchar_t *card;
    wchar_t path[512];
    HANDLE h;

    if (list == NULL)
        return INVALID_HANDLE_VALUE;
    card = pick_interface(list);
    if (card == NULL) {
        fprintf(stderr, *list == L'\0' ? "No tt-wind devices found.\n" : "There is no such card.\n");
        free(list);
        return INVALID_HANDLE_VALUE;
    }
    swprintf(path, ARRAYSIZE(path), L"%ls%ls", card, TTWIND_MONITOR_SUFFIX);
    free(list);
    h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                    OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE)
        print_win32_error("CreateFile failed", GetLastError());
    return h;
}

static BOOL read_list(HANDLE h, TTWIND_TELEMETRY_LIST_OUT *list)
{
    DWORD returned;

    return DeviceIoControl(h, IOCTL_TTWIND_TELEMETRY_LIST, NULL, 0, list,
                           sizeof(*list), &returned, NULL);
}

/* FALSE when the firmware does not report the tag. */
static BOOL find_tag(const TTWIND_TELEMETRY_LIST_OUT *list, unsigned tag,
                     unsigned *value)
{
    unsigned i;

    *value = 0;
    for (i = 0; i < list->Count && i < TTWIND_TELEMETRY_LIST_MAX; i++) {
        if (list->Entries[i].Tag == tag) {
            *value = list->Entries[i].Value;
            return TRUE;
        }
    }
    return FALSE;
}

/* telemetry: everything the firmware says about the card. */
static int cmd_telemetry(BOOL ids)
{
    TTWIND_TELEMETRY_LIST_OUT list;
    HANDLE h = open_monitor();
    unsigned i;

    if (h == INVALID_HANDLE_VALUE)
        return 2;
    if (!read_list(h, &list)) {
        print_win32_error("IOCTL_TTWIND_TELEMETRY_LIST failed", GetLastError());
        CloseHandle(h);
        return 2;
    }
    CloseHandle(h);
    for (i = 0; i < list.Count && i < TTWIND_TELEMETRY_LIST_MAX; i++) {
        unsigned tag = list.Entries[i].Tag;
        const char *name = tag < ARRAYSIZE(g_tags) && g_tags[tag] ? g_tags[tag] : "(new)";

        if (identifies_card(tag) && !ids)
            printf("%3u  %-27s (identifies your card; shown by telemetry ids)\n", tag, name);
        else
            printf("%3u  %-27s 0x%08x  %u\n", tag, name,
                   list.Entries[i].Value, list.Entries[i].Value);
    }
    return 0;
}

/* One telemetry value, or "-" when the firmware does not report it. */
static void print_value(const TTWIND_TELEMETRY_OUT *t, unsigned tag,
                        double scale, const char *name, const char *unit)
{
    if ((t->Valid >> tag & 1) == 0 || t->Values[tag] == 0xFFFFFFFF)
        printf("%-16s: -\n", name);
    else
        printf("%-16s: %.0f %s\n", name, (int)t->Values[tag] / scale, unit);
}

static int cmd_status(void)
{
    TTWIND_TELEMETRY_OUT t;
    TTWIND_TRAFFIC_OUT before = { 0 }, after = { 0 };
    TTWIND_USE use;
    DWORD returned;
    BOOL told, moved;
    HANDLE h;
    unsigned i;

    h = open_monitor();
    if (h == INVALID_HANDLE_VALUE)
        return 1;
    if (!DeviceIoControl(h, IOCTL_TTWIND_TELEMETRY, NULL, 0, &t, sizeof(t),
                         &returned, NULL)) {
        print_win32_error("IOCTL_TTWIND_TELEMETRY failed", GetLastError());
        CloseHandle(h);
        return 1;
    }
    /* New in 100.4.7.0. */
    told = DeviceIoControl(h, IOCTL_TTWIND_GET_USE, NULL, 0, &use, sizeof(use),
                           &returned, NULL);
    /* New in 100.4.8.0. */
    moved = DeviceIoControl(h, IOCTL_TTWIND_TRAFFIC, NULL, 0, &before,
                            sizeof(before), &returned, NULL);
    if (moved) {
        /* The first answer may only be the start. */
        Sleep(500);
        moved = DeviceIoControl(h, IOCTL_TTWIND_TRAFFIC, NULL, 0, &after,
                                sizeof(after), &returned, NULL);
    }
    CloseHandle(h);

    /* Tag numbers: tt-umd, TelemetryTag. */
    printf("%-16s: %s\n", "State",
           t.Flags & TTWIND_TELEMETRY_AT_REST ? "at rest" : "awake");
    if (told) {
        printf("%-16s: %u %%\n", "Load", (use.BusyPerMille + 5) / 10);
        printf("%-16s: %.2f GB\n", "Memory in use",
               (double)use.MemoryUsed / (1u << 30));
    }
    if (moved) {
        printf("%-16s: %.2f GB/s\n", "To the card", 2e-9 * TTWIND_TRAFFIC_WORD_BYTES *
               (after.WordsToCard - before.WordsToCard));
        printf("%-16s: %.2f GB/s\n", "From the card", 2e-9 * TTWIND_TRAFFIC_WORD_BYTES *
               (after.WordsFromCard - before.WordsFromCard));
        printf("%-16s: %.2f GB/s\n", "Memory traffic", 2e-9 * TTWIND_TRAFFIC_WORD_BYTES *
               (after.WordsFromMemory - before.WordsFromMemory +
                after.WordsToMemory - before.WordsToMemory));
    }
    print_value(&t, 54, 1, "Board power", "W");
    print_value(&t, 7, 1, "Chip power", "W");
    print_value(&t, 14, 1, "Clock", "MHz");
    print_value(&t, 11, 65536, "Chip temp.", "C");
    print_value(&t, 51, 1, "Memory temp.", "C");
    printf("%-16s:", "Used by process");
    for (i = 0; i < t.ProcessCount && i < TTWIND_TELEMETRY_PROCESSES; i++)
        printf(" %u", t.ProcessIds[i]);
    printf("%s\n", t.ProcessCount == 0 ? " none" : "");
    return 0;
}

/* --- check ----------------------------------------------------------------- */

/*
 * check: is the card healthy? The checks that Tenstorrent's Linux tools make
 * and that mean something for a card in a Windows PC: tt-metal's
 * tools/scaleout/kmd_triage (heartbeat, NOC, PCIe, memory training) and
 * tools/triage (memory errors). Nothing is written to the card.
 */
static unsigned g_problems;

static void report(int bad, const char *what, const char *format, ...)
{
    va_list values;

    printf("%-8s %-18s ", bad > 0 ? "PROBLEM" : bad < 0 ? "note" : "ok", what);
    va_start(values, format);
    vprintf(format, values);
    va_end(values);
    printf("\n");
    g_problems += bad > 0;
}

/* Every second bit of a word that has two bits per memory chip. */
static unsigned every_second(unsigned word, unsigned first)
{
    unsigned i, mask = 0;

    for (i = 0; i < 8; i++)
        mask |= (word >> (first + 2 * i) & 1) << i;
    return mask;
}

/* PCI Express and other hardware errors that Windows has written down. */
static void check_events(void)
{
    static const wchar_t query[] =
        L"*[System[Provider[@Name='Microsoft-Windows-WHEA-Logger'] and "
        L"TimeCreated[timediff(@SystemTime) <= 604800000]]]";
    static wchar_t xml[16384];
    unsigned ours = 0, others = 0;
    EVT_HANDLE events, event;
    DWORD got, used, props;

    events = EvtQuery(NULL, L"System", query, EvtQueryChannelPath);
    if (events == NULL) {
        report(-1, "Windows events", "could not be read (error %lu)", GetLastError());
        return;
    }
    while (EvtNext(events, 1, &event, 1000, 0, &got) && got == 1) {
        xml[0] = L'\0';
        if (EvtRender(NULL, event, EvtRenderEventXml, sizeof(xml), xml, &used, &props) &&
            wcsstr(xml, L"VEN_1E52") != NULL)
            ours++;
        else
            others++;
        EvtClose(event);
    }
    EvtClose(events);
    report(ours != 0, "Windows events", "%u hardware errors of the card in 7 days, %u of other parts",
           ours, others);
}

static void check_link(HANDLE h)
{
    TTWIND_LINK_STATUS_OUT link;
    DWORD returned;
    unsigned gen, width, max_gen, max_width;

    if (!DeviceIoControl(h, IOCTL_TTWIND_LINK_STATUS, NULL, 0, &link,
                         sizeof(link), &returned, NULL)) {
        report(1, "PCI Express", "the driver cannot say (error %lu)", GetLastError());
        return;
    }
    gen = link.LinkStatus & 0xF;
    width = link.LinkStatus >> 4 & 0x3F;
    max_gen = link.LinkCapabilities & 0xF;
    max_width = link.LinkCapabilities >> 4 & 0x3F;
    if (gen == max_gen && width == max_width)
        report(0, "PCI Express", "Gen%u x%u", gen, width);
    else
        report(-1, "PCI Express", "Gen%u x%u; the card can do Gen%u x%u, so this is as "
               "fast as the slot allows,\n%28sor the card does not sit well in it",
               gen, width, max_gen, max_width, "");
}

static void check_telemetry(HANDLE h)
{
    static TTWIND_TELEMETRY_LIST_OUT t, later;
    unsigned v, w, firmware, enabled, i, wrong;
    int degrees;

    if (!read_list(h, &t)) {
        report(1, "Firmware", "no telemetry (error %lu); the driver may be older than 100.4.8.0",
               GetLastError());
        return;
    }
    find_tag(&t, TAG_FIRMWARE, &firmware);
    Sleep(500);
    if (!find_tag(&t, TAG_HEARTBEAT, &v) || !read_list(h, &later) ||
        !find_tag(&later, TAG_HEARTBEAT, &w))
        report(1, "Firmware", "no heartbeat");
    else
        report(v == w, "Firmware", "%u.%u.%u, its heartbeat %s", firmware >> 24,
               firmware >> 16 & 0xFF, firmware >> 8 & 0xFF, v == w ? "stands still" : "goes on");

    if (!find_tag(&t, TAG_ENABLED_GDDR, &enabled))
        enabled = 0xFF;
    enabled &= 0xFF;
    if (find_tag(&t, TAG_GDDR_STATUS, &v)) {
        wrong = enabled & (~every_second(v, 0) | every_second(v, 1));
        /* The self test is reported since 19.7 (tt-umd). */
        if (firmware >= 0x13070000)
            wrong |= enabled & (~every_second(v, 16) | every_second(v, 17));
        report(wrong != 0, "Memory start", wrong ? "chips 0x%02x of 0x%02x did not start well"
               : "all chips are ready", wrong, enabled);
    }
    if (find_tag(&t, TAG_UNCORRECTED, &v)) {
        unsigned corrected = 0;

        for (i = 0; i < 4; i++) {
            find_tag(&t, TAG_CORRECTED + i, &w);
            corrected += (w & 0xFF) + (w >> 8 & 0xFF) + (w >> 16 & 0xFF) + (w >> 24);
        }
        report((v & 0xFFFF) != 0, "Memory errors", "%s, %u corrected since the card started",
               (v & 0xFFFF) != 0 ? "DATA WAS WRONG at least once" : "none that did harm", corrected);
    }
    if (find_tag(&t, TAG_MRISC_SILENT, &v))
        report(v != 0, "Memory control", v == 0 ? "all answer" :
               "chips 0x%02x no longer answer. They take more power at rest and may\n"
               "%28slose data: see \"ttwind-info bench\". Shut the PC down and start it\n"
               "%28sagain; a program that does not know this firmware may have caused it", v, "", "");

    find_tag(&t, TAG_CHIP_TEMP, &v);
    degrees = (int)v / 65536;
    find_tag(&t, TAG_GDDR_TEMP, &w);
    find_tag(&t, TAG_THROTTLE_TEMP, &i);
    report(i != 0 && degrees >= (int)i, "Temperature", "chip %d C, memory %u C (slows down at %u C)",
           degrees, w, i);
    if (find_tag(&t, TAG_THERM_TRIPS, &v))
        report(v != 0, "Overheated", "%u times", v);
    if (find_tag(&t, TAG_POWER, &v) && find_tag(&t, TAG_POWER_LIMIT, &w))
        report(0, "Power", "%u W, may take %u W", v, w);
    /* Not the Ethernet status, 21: what it means differs between versions of
     * the firmware, so kmd_triage does not judge it either. */
}

/*
 * Ask every place on the chip's network who it is. The map and the addresses
 * are those of kmd_triage's noc_sanity; an address that a tile does not know
 * can take the card off the bus, so only these are used, and the first
 * silence ends it.
 */
static void check_noc(HANDLE h)
{
    static const char *const map[] = {
        "D.P.....AD.P.....", "DEEEEEEE.DEEEEEEE", "DTTTTTTTSDTTTTTTT",
        "DTTTTTTTCDTTTTTTT", "DTTTTTTT.DTTTTTTT", "DTTTTTTTCDTTTTTTT",
        "DTTTTTTT.DTTTTTTT", "DTTTTTTTCDTTTTTTT", "DTTTTTTT.DTTTTTTT",
        "DTTTTTTTCDTTTTTTT", "DTTTTTTT.DTTTTTTT", "DTTTTTTT.DTTTTTTT",
    };
    static const char kinds[] = "TEPADCS";
    static const unsigned types[] = { 0x100, 0x200, 0x300, 0x500, 0x800, 0x901, 0xA00 };
    unsigned char seen[12][17] = { 0 };
    unsigned x, y, wrong = 0, first_x = 0, first_y = 0;
    WINDOW w;

    if (!open_window(h, TTWIND_CACHE_UC, &w)) {
        report(1, "Network on chip", "no window (error %lu)", GetLastError());
        return;
    }
    for (y = 0; y < 12; y++) {
        for (x = 0; x < 17; x++) {
            char tile = map[y][x];
            const char *kind = strchr(kinds, tile);
            unsigned __int64 base =
                tile == '.' ? 0xFF000000ull :
                strchr("APCS", tile) ? 0xFFFFFFFFFF000000ull : 0xFFB20000ull;
            unsigned id, type, to_x, to_y, tries;
            BOOL good;

            if (!aim_at(h, &w, x, y, base, TTWIND_NOC_ORDERING_STRICT)) {
                report(1, "Network on chip", "no window (error %lu)", GetLastError());
                return;
            }
            /* The driver may ask a memory tile at this moment, for Task
             * Manager (BH-50, see below): then ask once more. */
            tries = 0;
            do {
                id = read32(w.Va + (base & (WINDOW_SIZE - 1)) + 0x44);
                type = id == 0xFFFFFFFF ? id : read32(w.Va + (base & (WINDOW_SIZE - 1)) + 0x48);
            } while (tile == 'D' && (id & 0xFFF) != (y << 6 | x) && id != 0xFFFFFFFF && ++tries < 5);
            if (type == 0xFFFFFFFF) {
                report(1, "Network on chip", "no answer from (%u, %u); not asked any further", x, y);
                return;
            }
            to_x = id & 0x3F;
            to_y = id >> 6 & 0x3F;
            good = to_y == y && to_x < 17 && (id >> 12 & 0x7F) == 17 && (id >> 19 & 0x7F) == 12 &&
                   (kind == NULL || ((type >> 8 & 0xFFFF) == types[kind - kinds] && type >> 24 == 0)) &&
                   /* The firmware renumbers the columns of cores, to put broken ones last. */
                   (tile == 'T' ? map[y][to_x] == 'T' : to_x == x) && seen[y][to_x]++ == 0;
            if (!good && wrong++ == 0) {
                first_x = x;
                first_y = y;
            }
        }
    }
    if (wrong)
        report(1, "Network on chip", "%u of 204 places answer wrongly, the first is (%u, %u)",
               wrong, first_x, first_y);
    else
        report(0, "Network on chip", "all 204 places answer");
}

static int cmd_check(void)
{
    TTWIND_TELEMETRY_OUT t;
    TTWIND_ARC_STATUS_OUT st;
    DWORD returned;
    HANDLE h;
    BOOL used = FALSE;

    h = open_monitor();
    if (h == INVALID_HANDLE_VALUE)
        return 2;
    check_link(h);
    check_events();
    check_telemetry(h);
    if (DeviceIoControl(h, IOCTL_TTWIND_TELEMETRY, NULL, 0, &t, sizeof(t), &returned, NULL))
        used = t.ProcessCount != 0;
    CloseHandle(h);

    h = open_device();
    if (h == INVALID_HANDLE_VALUE)
        return 2;
    if (!DeviceIoControl(h, IOCTL_TTWIND_ARC_STATUS, NULL, 0, &st, sizeof(st), &returned, NULL) ||
        st.Stage != TTWIND_ARC_STAGE_QUEUE_OK || st.ErrorStatus != 0) {
        report(1, "Card", "not ready, see ttwind-info arcstatus; its network was not asked");
    } else {
        report(0, "Card", "ready, no errors when it started");
        /* A memory tile mixes up the answers when two ask it at the same
         * time (tt-isa-documentation, NoC/MemoryMap.md, BH-50). */
        if (used)
            report(-1, "Network on chip", "not asked, because a program is using the card");
        else
            check_noc(h);
    }
    CloseHandle(h);
    printf("\n%s\n", g_problems == 0 ? "No problem found." : "There are problems, see above.");
    return g_problems != 0;
}

static int usage(void)
{
    fprintf(stderr,
            "usage: ttwind-info                       list devices\n"
            "       ttwind-info bar0read <offset>     read u32 from BAR0\n"
            "       ttwind-info tlbread <x> <y> <addr> read u32 via TLB window\n"
            "       ttwind-info tlbreadx addr=<a> xend=<x> yend=<y> [xstart=] [ystart=]\n"
            "                   [noc=] [mcast=] [ordering=] [linked=] [staticvc=] [wc=]\n"
            "                                         read u32, every TLB field settable\n"
            "       ttwind-info arcmsg <hdr> [w1..w7] send any message to the firmware;\n"
            "                                         only those whose meaning you know\n"
            "       ttwind-info arcstatus             probe ARC queue discovery\n"
            "       ttwind-info status                clock, power, temperatures\n"
            "       ttwind-info check                 look for problems with the card\n"
            "       ttwind-info telemetry [ids]       everything the firmware reports\n"
            "       ttwind-info sysmem                query host sysmem buffer\n"
            "       ttwind-info sysmemtest            sysmem write + NOC-readback test\n"
            "       ttwind-info bench                 measure the way into the card's memory\n"
            "       ttwind-info reset                 restart the card, unless a program uses it\n"
            "With more than one card, card=<n> before the command chooses the one it is for\n"
            "(ttwind-info card=2 status); without it, that is the first.\n");
    return 2;
}

int main(int argc, char **argv)
{
    wchar_t *list;
    wchar_t *p;
    unsigned found = 0, failed = 0;

    if (argc >= 2 && strncmp(argv[1], "card=", 5) == 0) {
        unsigned __int64 n;

        if (parse_u64(argv[1] + 5, &n) || n == 0 || n > 1000 || argc == 2)
            return usage();
        g_card = (unsigned)n;
        argc--;
        argv++;
    }
    if (argc >= 2) {
        if (strcmp(argv[1], "bar0read") == 0 && argc == 3)
            return cmd_bar0read(argv[2]);
        if (strcmp(argv[1], "tlbread") == 0 && argc == 5)
            return cmd_tlbread(argv[2], argv[3], argv[4]);
        if (strcmp(argv[1], "tlbreadx") == 0 && argc >= 3)
            return cmd_tlbreadx(argc - 2, argv + 2);
        if (strcmp(argv[1], "arcmsg") == 0 && argc >= 3 && argc <= 10)
            return cmd_arcmsg(argc - 2, argv + 2);
        if (strcmp(argv[1], "arcstatus") == 0 && argc == 2)
            return cmd_arcstatus();
        if (strcmp(argv[1], "check") == 0 && argc == 2)
            return cmd_check();
        if (strcmp(argv[1], "telemetry") == 0 &&
            (argc == 2 || (argc == 3 && strcmp(argv[2], "ids") == 0)))
            return cmd_telemetry(argc == 3);
        if (strcmp(argv[1], "status") == 0 && argc == 2)
            return cmd_status();
        if (strcmp(argv[1], "sysmem") == 0 && argc == 2)
            return cmd_sysmem();
        if (strcmp(argv[1], "sysmemtest") == 0 && argc == 2)
            return cmd_sysmemtest();
        if (strcmp(argv[1], "bench") == 0 && argc == 2)
            return cmd_bench();
        if (strcmp(argv[1], "reset") == 0 && argc == 2)
            return cmd_reset();
        return usage();
    }

    list = get_interface_list();
    if (list == NULL)
        return 2;

    /* The list is a sequence of NUL-terminated strings ended by an
     * empty string. */
    for (p = list; *p != L'\0'; p += wcslen(p) + 1) {
        if (query_device(p, found) != 0)
            failed++;
        found++;
    }
    free(list);

    if (found == 0) {
        printf("No tt-wind devices found.\n");
        return 1;
    }
    return failed != 0 ? 2 : 0;
}
