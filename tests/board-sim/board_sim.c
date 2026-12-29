/* SPDX-License-Identifier: Apache-2.0 */
/*
 * board_sim.c - runs the whole driver against a simulated Blackhole card,
 * wired like a p100 or like a p150, and the small part of it that is for
 * Wormhole against a simulated Wormhole card.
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
 *       boot status, error status
 *   tt-kmd
 *       what the firmware's message queue does, how a reset is triggered,
 *       how long the firmware may take
 *
 *   tt-isa-documentation, WormholeB0/ARCTile/README.md, ResetUnit.md and
 *   Telemetry.md, and tt-umd, wormhole_device_firmware.cpp
 *       the Wormhole card: where BAR0 leads, the telemetry, the messages
 *
 * It also checks rules that hold at every moment, whatever is being tested:
 * no BAR access while the card is off the bus or on its way there, nothing
 * within the card's reach on the PC but the driver's buffer, no program with
 * a view of a card without power, no TLB window set in a way the documents
 * warn about, no lock taken in the wrong order or left behind, nothing
 * leaked.
 *
 * Time is virtual. Register accesses, stalls and sleeps move it on, and a
 * sleep lasts until a clock tick, as in Windows.
 *
 * This checks which addresses the driver uses, in which order and when. It
 * says nothing about how the real chip reacts to them.
 *
 * setup\build.ps1 runs this before it builds the driver. By hand, from an x64
 * Native Tools prompt in this directory (board_sim -v shows the driver's
 * debug output):
 *
 *   mkdir build
 *   cl /nologo /W4 /WX /wd4201 /wd4324 /Istubs /I..\..\driver /Fobuild\
 *      /Febuild\board_sim.exe board_sim.c ..\..\driver\*.c
 *   build\board_sim.exe
 */

#include "ttwind.h"

const GUID GUID_BUS_INTERFACE_STANDARD = { 0 };
int SimVerbose;

#define MS   10000ull   /* a millisecond, in the driver's 100 ns units */
#define TICK 156250ull  /* 15.625 ms, the clock tick that ends a sleep */

/* --- Boards ---------------------------------------------------------------- */

#define P150_X 2u  /* host on PCIe 0 */
#define P100_X 11u /* host on PCIe 1 */

#define BAR0_PHYS 0xF000000000ull
#define BAR0_SIZE 0x20000000ull  /* 512 MiB */
#define BAR2_PHYS 0xF020000000ull
#define BAR2_SIZE 0x100000ull    /* 1 MiB */
#define BAR4_PHYS 0xE800000000ull
#define BAR4_SIZE 0x800000000ull /* 32 GiB */
#define BUS(phys) ((phys) - 0x8000000000ull) /* bus address of a BAR */

#define HOST_PHYS 0x300000000ull /* where the first host buffer sits */
#define HOST_SIZE 0x10000000ull  /* 256 MiB, the driver's last fallback */

#define CSM           0x10000000u /* ARC memory holding the message queue */
#define CSM_SIZE      0x80000u
#define QUEUE_CONTROL 0x1002EE20u
#define QUEUE         0x1002F000u
#define TELEMETRY     0x10030000u /* version, count, tags      */
#define TELEMETRY_AT  0x10030400u /* the values                */
#define STRIDED       (210 * 3) /* words before the strided registers */

typedef struct {
    UINT32  X;           /* NOC x of the PCIe tile the host is linked to  */
    UINT32  SubsystemId;
    UINT32  Entries;     /* slots in each ring of the message queue       */
    UINT32  QueueAtMs;   /* after power-on: the firmware takes messages   */
    UINT32  ReadyAtMs;   /* ... and is done with its own start            */
    UINT32  AnswerUs;    /* how long it works on one message              */
    BOOLEAN ApbNotOnNoc; /* ARC registers read as zero over the NOC       */
    BOOLEAN NoNocIdPage; /* the driver cannot map the NOC_ID page         */
    BOOLEAN BadWindow;   /* the window leads somewhere else in host memory */
    BOOLEAN CableFault;
    BOOLEAN OtherOrder;  /* Windows lists the BARs in another order       */
    UINT32  LostColumns; /* columns of compute cores that are off         */
    UINT32  LostMask;    /* which ones, for the telemetry; 0 = 3 and 9    */
    BOOLEAN NoTranslate; /* the NOC does not translate coordinates        */
    UINT32  Telemetry;   /* version of the table; 0 = 1.0.0               */
    BOOLEAN Wormhole;
} BOARD;

/*                          x       subsys n  queue  ready  answer                        */
static const BOARD P150 = { P150_X, 0x40,  4, 0,     0,     50 };
/* From firmware 19.5 on, a p150 has 120 cores: if none is broken, the last two
   columns are off (tt-system-firmware, harvesting.c, CalculateHarvesting). */
static const BOARD P150_120 = { P150_X, 0x40, 4, 0,   0,     50, .LostColumns = 2, .LostMask = 0x3000 };
static const BOARD P150_130 = { P150_X, 0x40, 4, 0,   0,     50, .LostColumns = 1, .LostMask = 0x0010 };
static const BOARD P100 = { P100_X, 0x43,  4, 0,     0,     50, .LostColumns = 2 };
/* The two chips of a p300c. The left one is linked to the host through the PCIe
   tile that a p100 uses (tt-system-firmware, P300C_L and P300C_R/fw_table.txt). */
static const BOARD P300_L = { P100_X, 0x46, 4, 0,    0,     50, .LostColumns = 2 };
static const BOARD P300_R = { P150_X, 0x46, 4, 0,    0,     50, .LostColumns = 2 };
static const BOARD N150 = { 0, 0x18, 0, 0, 0, 200, .Wormhole = TRUE };

/* --- Card ------------------------------------------------------------------ */

static struct {
    BOARD   Board;
    UINT64  Now;
    UINT64  PowerOnAt;
    BOOLEAN Hung;             /* every BAR read returns all ones           */
    BOOLEAN Gone;             /* pulled out: off the bus for good          */
    UINT64  ResetAt;          /* a triggered reset takes effect; 0 = none  */
    UINT32  Resets;
    BOOLEAN HungAfterReset;
    BOOLEAN IgnoresReset;

    UINT8   Config[256];
    UINT32  TimerTarget;      /* config 0x934 */
    UINT32  Tlb[0xA58 / 4];   /* BAR0 0x1FC00000: window configuration     */
    UINT32  TlbWrites;
    UINT32  StridedWrites;
    BOOLEAN Unfenced;         /* a write whose arrival nothing guarantees  */
    UINT32  Iatu[0x2000 / 4]; /* BAR2 0x1000: 16 regions, out and in       */
    UINT32  Csm[CSM_SIZE / 4];
    UINT32  Niu[2][64];  /* counters of the PCIe tile, by NOC */
    UINT32  Gddr[24][2][3]; /* counters 51, 56, 57 of the GDDR tiles */
    UINT32  GddrReads;

    BOOLEAN Working;          /* firmware: on this message, until DoneAt   */
    UINT64  DoneAt;
    UINT32  Request[8];
    UINT32  Messages[64];     /* headers it received, in order             */
    UINT32  MessageCount;
    BOOLEAN OldFirmware;      /* before 18.12: no message 0x21           */
    BOOLEAN Firmware1812;     /* has it, but leaves the cores alone      */
    BOOLEAN NoVersion;        /* telemetry without the bundle version    */
    BOOLEAN Busy;             /* 0x52 came, and no 0x54 since            */
    UINT32  Power;            /* flags of the last 0x21                  */
    struct { UINT32 Niu, Reset; } Cores[14][10];
    UINT32  CoreWrites;
    BOOLEAN CoreStuck;        /* one core keeps its clock off            */

    UINT32  Reads;            /* BAR accesses                              */
    UINT32  Accesses;
    UINT32  ReservedHits;     /* p150: BAR0 0x1FE00000..0x1FFFFFFF         */

    /* A Wormhole card only: the reset unit, and what the firmware does. */
    UINT32  Unit[0x1000 / 4];
    UINT32  UnitWrites;
    BOOLEAN NoTelemetry;      /* firmware from before 18.4                 */
    BOOLEAN Crashed;          /* the firmware takes no message             */
} Card;

static int Failures;

void SimFail(const char *What, const char *File, int Line)
{
    const char *name = strrchr(File, '\\');

    printf("    FAIL %s (%s:%d)\n", What, name ? name + 1 : File, Line);
    Failures++;
}

#define CHECK(e) ((e) ? (void)0 : SimFail(#e, __FILE__, __LINE__))

static void Undocumented(const char *Where, UINT64 Address, BOOLEAN Write)
{
    printf("    FAIL undocumented %s: %s 0x%llX\n",
           Write ? "write" : "read", Where, Address);
    Failures++;
}

/* --- Card: config space ----------------------------------------------------- */

#define COMMAND        0x04u
#define PCIE_CAP       0x70u
#define DEVICE_CONTROL (PCIE_CAP + 0x08u)

static UINT32 Config32(UINT32 Offset)
{
    return *(UINT32 *)&Card.Config[Offset];
}

static UINT16 Config16(UINT32 Offset)
{
    return *(UINT16 *)&Card.Config[Offset];
}

/* What the card holds after power-on, before anybody has set it up. */
static void ConfigDefaults(void)
{
    static const struct { UINT8 Offset, Bytes; UINT32 Value; } defaults[] = {
        { 0x00, 4, 0xB1401E52 }, { 0x04, 4, 0x00100000 },
        { 0x08, 4, 0x12000000 }, { 0x0C, 4, 0 },
        { 0x10, 4, 0xC }, { 0x18, 4, 0xC }, { 0x20, 4, 0xC },
        { 0x34, 1, 0x40 },
        { 0x40, 4, 0x00035001 },             /* power management */
        { 0x50, 4, 0x01807005 },             /* MSI              */
        { PCIE_CAP + 0x00, 4, 0x00020010 },  /* PCI Express      */
        { PCIE_CAP + 0x04, 4, 0x10008FE3 },
        { DEVICE_CONTROL,  4, 0x00002810 },
        { PCIE_CAP + 0x0C, 4, 0x00400105 },  /* can do Gen5 x16  */
        { PCIE_CAP + 0x10, 4, 0x10440000 },  /* runs at Gen4 x4  */
    };
    UINT32 i;

    memset(Card.Config, 0, sizeof(Card.Config));
    for (i = 0; i < ARRAYSIZE(defaults); i++) {
        memcpy(&Card.Config[defaults[i].Offset], &defaults[i].Value,
               defaults[i].Bytes);
    }
    *(UINT32 *)&Card.Config[0x2C] = 0x1E52u | (Card.Board.SubsystemId << 16);
    if (Card.Board.Wormhole) {
        *(UINT32 *)&Card.Config[0x00] = 0x401E1E52;
        Card.Config[0x08] = 1; /* revision B0 */
    }
}

/* What the PCI driver sets before a device gets power, and after a sleep. */
static void ConfigByWindows(void)
{
    static const UINT64 bars[3] = { BUS(BAR0_PHYS), BUS(BAR2_PHYS),
                                    BUS(BAR4_PHYS) };
    UINT32 i;

    for (i = 0; i < 3; i++) {
        *(UINT64 *)&Card.Config[0x10 + i * 8] = bars[i] | 0xC;
    }
    /* Memory decode, and maybe bus mastering: assume the worse. */
    *(UINT16 *)&Card.Config[COMMAND] = 0x0006;
    *(UINT16 *)&Card.Config[DEVICE_CONTROL] = 0x215F; /* reads of 512  */
}

static void WormholeReset(void);

/* Everything on the chip is lost: power-on, or a reset. */
static void ChipReset(void)
{
    UINT32 x, y;

    ConfigDefaults();
    if (Card.Board.Wormhole) {
        WormholeReset();
        return;
    }
    memset(Card.Tlb, 0x5A, sizeof(Card.Tlb)); /* unknown contents */
    memset(Card.Iatu, 0, sizeof(Card.Iatu));
    memset(Card.Csm, 0, sizeof(Card.Csm));
    Card.Csm[(QUEUE_CONTROL - CSM) / 4] = QUEUE;
    Card.Csm[(QUEUE_CONTROL - CSM) / 4 + 1] = Card.Board.Entries;
    Card.Working = FALSE;
    Card.TimerTarget = 0;
    Card.Csm[(TELEMETRY - CSM) / 4] =
        Card.Board.Telemetry ? Card.Board.Telemetry : 0x10000;
    Card.Csm[(TELEMETRY - CSM) / 4 + 1] = Card.NoVersion ? 3 : 4;
    Card.Csm[(TELEMETRY - CSM) / 4 + 5] = 0x0008001C; /* tag 28, value 8 */
    Card.Csm[(TELEMETRY_AT - CSM) / 4 + 8] = Card.OldFirmware ? 0x120A0000
        : Card.Firmware1812 ? 0x120C0200 : 0x13000000;
    Card.Csm[(TELEMETRY - CSM) / 4 + 2] = 0x00000001;
    Card.Csm[(TELEMETRY - CSM) / 4 + 3] = 0x00070022; /* tag 34, value 7 */
    Card.Csm[(TELEMETRY - CSM) / 4 + 4] = 0x00020023;
    Card.Csm[(TELEMETRY_AT - CSM) / 4 + 7] =
        Card.Board.LostMask ? 0x3FFF & ~Card.Board.LostMask
        : Card.Board.LostColumns ? 0x3FFF & ~0x208u : 0x3FFF;
    for (x = 0; x < 14; x++) {
        for (y = 0; y < 10; y++) {
            Card.Cores[x][y].Niu =
                (Card.Board.NoTranslate ? 0x2001u : 0x6001u) |
                (x >= 14 - Card.Board.LostColumns ? 0x1000u : 0);
            Card.Cores[x][y].Reset = 0x47800; /* so the firmware starts */
        }
    }
}

/* Compute cores that have their clock. */
static UINT32 CoresRunning(void)
{
    UINT32 x, y, n = 0;

    for (x = 0; x < 14; x++) {
        for (y = 0; y < 10; y++) {
            n += !(Card.Cores[x][y].Niu & 0x1000);
        }
    }
    return n;
}

static BOOLEAN OffBus(void)
{
    if (Card.ResetAt != 0 && Card.Now >= Card.ResetAt) {
        Card.ResetAt = 0;
        Card.Resets++;
        Card.Hung = Card.HungAfterReset;
        ChipReset();
    }
    return Card.Gone || (Card.ResetAt == 0 && Card.Now < Card.PowerOnAt);
}

/* The chip leaves the bus 150 ms after the trigger, for 400 ms. */
static void TriggerReset(void)
{
    CHECK(Card.ResetAt == 0);
    if (Card.IgnoresReset) {
        return;
    }
    Card.ResetAt = Card.Now + 150 * MS;
    Card.PowerOnAt = Card.ResetAt + 400 * MS;
}

static PUCHAR HostVa;            /* the driver's buffer in host memory */
static UINT64 HostPhys;          /* every new one sits somewhere else  */
static int CardViews, HostViews; /* what programs have mapped          */

/*
 * The IOMMU between the card and the memory. main runs every test without
 * it and with it. The driver may give the card only addresses from here,
 * and everything else is stopped.
 */
static struct {
    BOOLEAN On;
    BOOLEAN Fail;  /* no address for memory of this size or more */
    SIZE_T  FailSize;
    BOOLEAN High;  /* addresses that the card cannot send */
    int     Adapters, Locked;
    UINT64  Next;
    struct { PMDL Mdl; UINT64 At; BOOLEAN ReadOnly; } Maps[8];
} Iommu;

static UINT32 IommuMaps(void)
{
    UINT32 i, n = 0;

    for (i = 0; i < ARRAYSIZE(Iommu.Maps); i++) {
        n += Iommu.Maps[i].Mdl != NULL;
    }
    return n;
}

/* The memory behind an address of the card, or NULL if that is stopped. */
static PUCHAR IommuFind(UINT64 Address, BOOLEAN Write)
{
    UINT32 i;

    for (i = 0; i < ARRAYSIZE(Iommu.Maps); i++) {
        PMDL mdl = Iommu.Maps[i].Mdl;

        if (mdl != NULL && Address >= Iommu.Maps[i].At &&
            Address + 4 <= Iommu.Maps[i].At + mdl->ByteCount) {
            return Write && Iommu.Maps[i].ReadOnly
                       ? NULL
                       : (PUCHAR)mdl->StartVa + (Address - Iommu.Maps[i].At);
        }
    }
    return NULL;
}

/* Where the card has to look for the driver's buffer. */
static UINT64 HostTarget(void)
{
    UINT32 i;

    if (!Iommu.On) {
        return HostPhys;
    }
    for (i = 0; i < ARRAYSIZE(Iommu.Maps); i++) {
        if (Iommu.Maps[i].Mdl != NULL && Iommu.Maps[i].Mdl->StartVa == HostVa) {
            return Iommu.Maps[i].At;
        }
    }
    return 0;
}

/*
 * While the card may use the bus, its window has to lead to the driver's
 * buffer. Addresses that match no window of the outbound iATU go out
 * unchanged, so without it the card would write to other memory.
 */
static void CheckReach(void)
{
    const UINT32 *r = Card.Iatu; /* outbound region 0 */

    if (Config16(COMMAND) & 4) {
        CHECK(HostVa != NULL && (r[1] >> 31) && r[2] == 0 && r[3] == 0);
        CHECK(r[4] == HOST_SIZE - 1 && r[8] == 0);
        CHECK((r[5] | ((UINT64)r[6] << 32)) == HostTarget());
    }
}

static void ConfigWrite(UINT32 Offset, UINT8 Value)
{
    static const struct { UINT8 First, Last; } writable[] = {
        { 0x04, 0x05 }, { 0x0C, 0x0C }, { 0x10, 0x27 }, { 0x3C, 0x3C },
        { 0x44, 0x45 }, { 0x52, 0x5F }, { DEVICE_CONTROL, DEVICE_CONTROL + 1 },
        { PCIE_CAP + 0x10, PCIE_CAP + 0x11 },
    };
    UINT32 i;

    for (i = 0; i < ARRAYSIZE(writable); i++) {
        if (Offset >= writable[i].First && Offset <= writable[i].Last) {
            Card.Config[Offset] = Value;
        }
    }
    Card.Config[0x10] = Card.Config[0x18] = Card.Config[0x20] = 0xC;
}

static ULONG GetBusData(PVOID Context, ULONG Space, PVOID Buffer,
                        ULONG Offset, ULONG Length)
{
    CHECK(Context == &Card && Space == 0);
    CHECK(Offset + Length <= sizeof(Card.Config));
    Card.Now += 10;
    if (OffBus()) {
        memset(Buffer, 0xFF, Length);
    } else {
        memcpy(Buffer, &Card.Config[Offset], Length);
    }
    return Length;
}

static ULONG SetBusData(PVOID Context, ULONG Space, PVOID Buffer,
                        ULONG Offset, ULONG Length)
{
    ULONG i;

    CHECK(Context == &Card && Space == 0);
    Card.Now += 10;
    if (OffBus()) {
        return Length;
    }
    if (Offset == 0x934 && Length == 4) {
        Card.TimerTarget = *(UINT32 *)Buffer;
    } else if (Offset == 0x930 && Length == 4) {
        CHECK(Card.TimerTarget == 1 && *(UINT32 *)Buffer == 0x11);
        /* On a p150 this way loses the link until the PC is switched off. */
        CHECK(Card.Board.X == P100_X);
        TriggerReset();
    } else {
        CHECK(Offset + Length <= sizeof(Card.Config));
        for (i = 0; i < Length; i++) {
            ConfigWrite(Offset + i, ((PUCHAR)Buffer)[i]);
        }
        CheckReach();
    }
    return Length;
}

/* --- Card: firmware ----------------------------------------------------------- */

/* msg_queue_ready:1, hw_init_status:2 (1 = started, 2 = done) */
static UINT32 BootStatus(void)
{
    UINT64 up = Card.Now - Card.PowerOnAt;

    if (Card.ResetAt != 0) {
        return 5; /* on its way down, but still running */
    }
    return (up >= Card.Board.QueueAtMs * MS ? 1u : 0u) |
           (up >= Card.Board.ReadyAtMs * MS ? 4u : 2u);
}

/*
 * The firmware's side of the message queue. Header words: request write 0,
 * response read 1, request read 4, response write 5; then the request
 * slots, then the response slots, eight words each. It takes the requests in
 * order, answers each one, and takes none while the response ring is full.
 * The doorbell sets it going.
 */
static void RunFirmware(BOOLEAN Doorbell)
{
    const UINT32 n = Card.Board.Entries;
    UINT32 *q = &Card.Csm[(QUEUE - CSM) / 4];
    UINT64 start = Card.Now;
    UINT32 *response;

    for (;;) {
        if (Card.Working) {
            if (Card.Now < Card.DoneAt) {
                return;
            }
            start = Card.DoneAt;
            Card.Working = FALSE;
            response = q + 8 + (n + q[5] % n) * 8;
            memset(response, 0, 32);           /* header 0 = success     */
            response[1] = Card.Request[1] + 1;
            if (Card.OldFirmware && (Card.Request[0] & 0xFF) == 0x21) {
                response[0] = 0xFF;            /* unknown message       */
            }
            response[7] = Card.Request[0];     /* which one this answers */
            q[5] = (q[5] + 1) % (2 * n);
            Doorbell = TRUE;                   /* and on to the next one */
        }
        if (!Doorbell || !(BootStatus() & 1) || q[4] == q[0] ||
            (q[5] + 2 * n - q[1]) % (2 * n) == n) {
            return;
        }
        memcpy(Card.Request, q + 8 + (q[4] % n) * 8, 32);
        q[4] = (q[4] + 1) % (2 * n);
        if (Card.MessageCount < ARRAYSIZE(Card.Messages)) {
            Card.Messages[Card.MessageCount++] = Card.Request[0];
        }
        switch (Card.Request[0] & 0xFF) {
        case 0x52: Card.Busy = TRUE;  break;
        case 0x54: Card.Busy = FALSE; break;
        case 0x21:
            Card.Power = Card.OldFirmware ? 0x7FFF : Card.Request[0] >> 16;
            break;
        }
        if (Card.Request[0] == 0xA3) {
            CHECK(CardViews == 0); /* the power goes next */
        }
        if (Card.Request[0] == 0x56) {
            /* TRIGGER_RESET; 3 = the chip and the board controller. */
            CHECK(Card.Request[1] == 3 && Card.Board.X == P150_X);
            TriggerReset();
            return;
        }
        Card.Working = TRUE;
        Card.DoneAt = start + Card.Board.AnswerUs * 10ull;
    }
}

static void ArcRegister(UINT32 Offset, BOOLEAN Write, UINT32 *Value)
{
    if (!Write && Offset == 0x30408) {
        *Value = BootStatus();
    } else if (!Write && Offset == 0x30410) {
        *Value = Card.Board.CableFault ? 2u : 0u;
    } else if (!Write && Offset == 0x3042C) {
        *Value = QUEUE_CONTROL;
    } else if (!Write && Offset == 0x30430) {
        *Value = TELEMETRY_AT;
    } else if (!Write && Offset == 0x30434) {
        *Value = TELEMETRY;
    } else if (Write && Offset == 0xB0000) {
        RunFirmware(TRUE); /* MSI FIFO */
    } else if (Write && Offset == 0x30100 && *Value == 1u << 16) {
        RunFirmware(TRUE); /* ARC_MISC_CNTL, IRQ0 */
    } else {
        Undocumented("ARC register", Offset, Write);
    }
}

/* --- Card: memory ---------------------------------------------------------------- */

static struct { PUCHAR Va; UINT64 Phys; SIZE_T Length; } Maps[8];

/* A device access to host memory, through the outbound iATU. */
static void HostAccess(UINT64 Address, BOOLEAN Write, UINT32 *Value)
{
    UINT32 n;

    CHECK(Config16(COMMAND) & 4); /* bus master */
    for (n = 0; n < 16; n++) {
        const UINT32 *r = &Card.Iatu[n * 0x200 / 4]; /* outbound half */
        UINT64 base = r[2] | ((UINT64)r[3] << 32);
        UINT64 limit = r[4] | ((UINT64)r[8] << 32);
        UINT64 target = r[5] | ((UINT64)r[6] << 32);
        UINT64 phys = Address - base + target;

        if ((r[1] >> 31) && Address >= base && Address <= limit) {
            if (Iommu.On) {
                CHECK(IommuFind(phys, FALSE) == HostVa + (phys - HostTarget()));
            }
            phys -= HostTarget();
            if (Write || phys + 4 > HOST_SIZE) {
                break;
            }
            *Value = Card.Board.BadWindow ? 0 : *(UINT32 *)(HostVa + phys);
            return;
        }
    }
    Undocumented("host address", Address, Write);
}

/*
 * A compute core. Without a clock only its NOC registers answer. The clock
 * may stop only while the processors are stopped, and the driver never stops
 * them itself: what they were calculating would hang. Broken columns are
 * never touched.
 */
static void CoreAccess(UINT32 X, UINT32 Y, UINT64 Address, BOOLEAN Write,
                       UINT32 *Value)
{
    UINT32 column = X < 8 ? X - 1 : X - 3;
    BOOLEAN off;

    CHECK(column < 14 - Card.Board.LostColumns);
    off = (Card.Cores[column][Y - 2].Niu >> 12) & 1;
    if (Address == 0xFFB20100) {
        UINT32 *niu = &Card.Cores[column][Y - 2].Niu;

        if (!Write) {
            *Value = *niu;
            return;
        }
        Card.CoreWrites++;
        CHECK((*Value & ~0x1000u) == (*niu & ~0x1000u));
        if ((*Value & 0x1000) && !off) {
            CHECK(CardViews == 0);
            CHECK(Card.Cores[column][Y - 2].Reset == 0x47800);
        }
        if (!(Card.CoreStuck && column == 13 && Y == 11)) {
            *niu = *Value;
        }
    } else if (Address == 0xFFB121B0 && !off && !Write) {
        *Value = Card.Cores[column][Y - 2].Reset;
    } else {
        Undocumented("core address", Address, Write);
    }
}

/* An access through TLB window 201, the one reserved for the kernel. */
static void WindowAccess(UINT32 Offset, BOOLEAN Write, UINT32 *Value)
{
    const UINT32 *r = &Card.Tlb[201 * 3];
    UINT64 low = r[0] | ((UINT64)r[1] << 32);
    UINT64 address = ((low & 0x7FFFFFFFFFFull) << 21) | Offset;
    UINT32 x = (UINT32)(low >> 43) & 0x3F;
    UINT32 y = (UINT32)(low >> 49) & 0x3F;

    CHECK(!Card.Unfenced);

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
               ((address >> 20) == 0x800 ||
                /* the high alias: tested by its author on a p100a only */
                ((address >> 20) == 0x8800 && Card.Board.X == P100_X))) {
        if (!Card.Board.ApbNotOnNoc) {
            ArcRegister((UINT32)address & 0xFFFFF, Write, Value);
        } else if (!Write) {
            *Value = 0;
        }
    } else if (x == Card.Board.X && y == 0 && (address >> 58) == 4) {
        HostAccess(address & ((1ull << 58) - 1), Write, Value);
    } else if (y >= 2 && y <= 11 &&
               ((x >= 1 && x <= 7) || (x >= 10 && x <= 16))) {
        CoreAccess(x, y, address, Write, Value);
    } else if ((x == 0 || x == 9) && y < 12 && !Write &&
               (address == 0xFFB202CC || address == 0xFFB202E0 || address == 0xFFB202E4 ||
                address == 0xFFB302CC || address == 0xFFB302E0 || address == 0xFFB302E4)) {
        /* The counters 51, 56 and 57 of a GDDR tile. */
        UINT32 counter = ((UINT32)address & 0xFF) / 4;

        Card.GddrReads++;
        *Value = Card.Gddr[(x == 9 ? 12 : 0) + y][(address >> 16) & 1]
                          [counter == 51 ? 0 : counter - 55];
    } else {
        printf("    tile (%u, %u): ", x, y);
        Undocumented("NOC address", address, Write);
    }
}

/*
 * Window settings that stop the card, whoever asked for them. The rules are
 * those of Tenstorrent's own Linux libraries: luwen asserts the first one
 * (crates/luwen-kmd/src/tlb/blackhole.rs), tt_kmd_lib.h cannot ask for a
 * linked window, and tt-umd picks the static channels like this
 * (architecture_tlbs.cpp, get_static_vc).
 */
static void CheckWindowSetting(UINT32 High)
{
    BOOLEAN multicast = (High >> 5) & 1;
    BOOLEAN staticChannel = (High >> 9) & 1;
    UINT32 class = (High >> 12) & 3;

    CHECK(!multicast ||
          ((High >> 6) & 3) != TTWIND_NOC_ORDERING_POSTED_STRICT);
    CHECK(((High >> 8) & 1) == 0); /* linked */
    CHECK(!staticChannel || (multicast ? class == 2 : class < 2));
}

static void Bar0Access(UINT32 Offset, BOOLEAN Write, UINT32 *Value)
{
    if (Offset >= 0x1FE00000 && Card.Board.X == P150_X) {
        Card.ReservedHits++;
    } else if (Offset >= 0x19200000 && Offset < 0x19400000) {
        WindowAccess(Offset - 0x19200000, Write, Value);
    } else if (Offset >= 0x1FC00000 && Offset < 0x1FC00A58) {
        Offset -= 0x1FC00000;
        if (Write) {
            Card.Tlb[Offset / 4] = *Value;
            Card.TlbWrites++;
            Card.StridedWrites += Offset >= STRIDED * 4;
            if (Offset < STRIDED * 4 && Offset % 12 == 8) {
                CheckWindowSetting(*Value);
            }
        } else {
            *Value = Card.Tlb[Offset / 4];
        }
    } else if (Offset == 0x1FD04044 && !Write) {
        /* NOC_NODE_ID: x, y = 0, then the NOC's size, 17 by 12 */
        *Value = Card.Board.X | (17u << 12) | (12u << 19);
    } else if (!Write && (Offset & ~0x100FFu) == 0x1FD04200 &&
               strchr("\x08\x20\x24\xCC\xE0\xE4", Offset & 0xFF) != NULL &&
               (Offset & 0xFF) != 0) {
        /* The PCIe tile's NIU counters that may be read, on both NOCs */
        *Value = Card.Niu[(Offset >> 16) & 1][(Offset & 0xFF) / 4];
    } else if (Offset >= 0x1FF00000) {
        ArcRegister(Offset - 0x1FF00000, Write, Value);
    } else {
        Undocumented("BAR0 offset", Offset, Write);
    }
}

/* --- Card: Wormhole ---------------------------------------------------------------- */

#define WH_CSM  0x1FE80000u /* BAR0: the ARC's memory, 0x10000000 to the ARC */
#define WH_UNIT 0x1FF30000u /* BAR0: its reset unit                          */
#define WH_TAGS 0x10012340u /* where this firmware put the table             */
#define WH_DATA 0x10015000u
#define UNIT(offset) Card.Unit[(offset) / 4]

static const struct { UINT16 Tag, Index; UINT32 Value; } WhTable[] = {
    { 1, 0, 0x00000180 }, { 2, 1, 0x00001234 }, { 14, 4, 1000 },
    { 11, 2, 0x00358000 }, { 31, 3, 0xFFFFFFFF }, /* a card without a fan */
    { 28, 6, 0x12070000 }, { 63, 5, 1000 }, { 72, 7, 0x40000000 },
};

static void WormholeReset(void)
{
    memset(Card.Csm, 0, sizeof(Card.Csm));
    memset(Card.Unit, 0, sizeof(Card.Unit));
    UNIT(0x100) = 0x00000005; /* bits that the driver must leave alone */
    Card.Working = FALSE;
}

/* What the firmware has done by now. */
static void WormholeFirmware(void)
{
    UINT32 i;

    if (Card.Now < Card.PowerOnAt + Card.Board.ReadyAtMs * MS || Card.Crashed) {
        UNIT(0x060) = 0xC0DE0011; /* still starting */
        return;
    }
    if (UNIT(0x060) != 0xC0DE003F) {
        UNIT(0x060) = 0xC0DE003F;
        if (!Card.NoTelemetry) {
            UINT32 *table = &Card.Csm[(WH_TAGS - CSM) / 4];

            table[0] = 0x10000;
            table[1] = ARRAYSIZE(WhTable);
            for (i = 0; i < ARRAYSIZE(WhTable); i++) {
                table[2 + i] = WhTable[i].Tag | ((UINT32)WhTable[i].Index << 16);
                Card.Csm[(WH_DATA - CSM) / 4 + WhTable[i].Index] =
                    WhTable[i].Value;
            }
            UNIT(0x1D0) = WH_TAGS;
            UNIT(0x1D4) = WH_DATA;
        }
    }
    if (Card.Working && Card.Now >= Card.DoneAt) {
        Card.Working = FALSE;
        i = Card.Request[0] & 0xFF;
        UNIT(0x074) = i == 0xA3 || i == 0x90 ? i : 0xFFFFFFFF;
    } else if (UNIT(0x100) & 0x10000) {
        UNIT(0x100) &= ~0x10000u; /* it has seen the call */
        CHECK((UNIT(0x074) & 0xFFFFFF00) == 0xAA00);
        CHECK(UNIT(0x06C) == 0xFFFFFFFF); /* no arguments */
        Card.Request[0] = UNIT(0x074);
        if (Card.MessageCount < ARRAYSIZE(Card.Messages)) {
            Card.Messages[Card.MessageCount++] = Card.Request[0];
        }
        if (Card.Request[0] == 0xAA56) {
            TriggerReset();
            return;
        }
        UNIT(0x074) = 0xAA000000 | (Card.Request[0] & 0xFF) << 16;
        Card.Working = TRUE;
        Card.DoneAt = Card.Now + Card.Board.AnswerUs * 10ull;
    }
}

static void WormholeAccess(UINT32 Offset, BOOLEAN Write, UINT32 *Value)
{
    static const UINT16 readable[] = { 0x060, 0x06C, 0x070, 0x074, 0x0E0,
                                       0x0E4, 0x100, 0x1D0, 0x1D4 };
    UINT32 i;

    WormholeFirmware();
    if (!Write && Offset >= WH_CSM + (WH_TAGS - CSM) &&
        Offset < WH_CSM + (WH_DATA - CSM) + 0x100) {
        *Value = Card.Csm[(Offset - WH_CSM) / 4];
        return;
    }
    if (Offset >= WH_UNIT && Offset < WH_UNIT + 0x1000) {
        Offset -= WH_UNIT;
        UNIT(0x0E0) = (UINT32)((Card.Now - Card.PowerOnAt) * 27 / 10);
        for (i = 0; !Write && i < ARRAYSIZE(readable); i++) {
            if (Offset == readable[i]) {
                *Value = UNIT(Offset);
                return;
            }
        }
        if (Write && (Offset == 0x06C || Offset == 0x074 || Offset == 0x100)) {
            Card.UnitWrites++;
            CHECK(Offset != 0x100 || (*Value & ~0x10000u) == 0x00000005);
            CHECK(!(UNIT(0x100) & 0x10000) && !Card.Working);
            UNIT(Offset) = *Value;
            if (Offset == 0x100) {
                WormholeFirmware();
            }
            return;
        }
        Offset += WH_UNIT;
    }
    Undocumented("Wormhole BAR0 offset", Offset, Write);
}

static void BarAccess(volatile ULONG *Register, BOOLEAN Write, UINT32 *Value)
{
    PUCHAR va = (PUCHAR)Register;
    UINT64 phys = 0;
    UINT32 i;

    Card.Now += Write ? 1 : 10; /* a write is posted, a read takes 1 us */
    Card.Accesses++;
    Card.Reads += !Write;
    if (!Card.Board.Wormhole) {
        RunFirmware(FALSE);
    }

    /* On a real PC each of these can stall a CPU for good. */
    if (OffBus() || Card.ResetAt != 0 || !(Config16(COMMAND) & 2) ||
        Config32(0x14) == 0) {
        CHECK(!"BAR access while the card cannot answer");
        *Value = 0xFFFFFFFFu;
        return;
    }

    for (i = 0; i < ARRAYSIZE(Maps); i++) {
        if (Maps[i].Va != NULL && va >= Maps[i].Va &&
            va + 4 <= Maps[i].Va + Maps[i].Length) {
            phys = Maps[i].Phys + (va - Maps[i].Va);
        }
    }

    if (Card.Hung) {
        if (!Write) {
            *Value = 0xFFFFFFFFu;
            Card.Now += 200 * MS; /* the completion timeout */
        }
    } else if (phys >= BAR0_PHYS && phys < BAR0_PHYS + BAR0_SIZE &&
               Card.Board.Wormhole) {
        WormholeAccess((UINT32)(phys - BAR0_PHYS), Write, Value);
    } else if (phys >= BAR0_PHYS && phys < BAR0_PHYS + BAR0_SIZE) {
        Bar0Access((UINT32)(phys - BAR0_PHYS), Write, Value);
    } else if (phys >= BAR2_PHYS + 0x1000 && phys < BAR2_PHYS + 0x3000) {
        i = (UINT32)(phys - BAR2_PHYS - 0x1000) / 4;
        if (Write) {
            Card.Iatu[i] = *Value;
            CheckReach();
        } else {
            *Value = Card.Iatu[i];
        }
    } else {
        Undocumented("address", phys, Write);
    }
}

/* --- Kernel -------------------------------------------------------------------------- */

static WDFDEVICE Device;
static PTTWIND_DEVICE_CONTEXT Ctx;
static struct SIM_LOCK Locks[2];
static struct SIM_LOCK DriverLock; /* of dma.c, for all cards */
static struct SIM_TIMER Timers[2];
#define Timer (Timers[0]) /* waits for the firmware  */
#define Rest  (Timers[1]) /* puts the card to rest   */
static UINT32 TimersCreated;
static struct SIM_QUEUE Queue;
static BOOLEAN QueueRunning;
static BOOLEAN QueueBusy;  /* a request from the queue is at work */
static WDFREQUEST Waiting; /* arrived while the queue was stopped */
static int PoolBlocks, Mdls;
static UINT64 LastUserPhys;
static MEMORY_CACHING_TYPE LastUserCache;

/*
 * What another thread does while the driver works on a request, and at
 * which of the places that call OtherThreads: 0 is the next one.
 */
static void (*Meanwhile)(void);
static UINT32 MeanwhileAfter;

static void OtherThreads(void)
{
    void (*act)(void) = Meanwhile;

    if (act != NULL && !Locks[0].Held && !Locks[1].Held &&
        MeanwhileAfter-- == 0) {
        Meanwhile = NULL;
        act();
    }
}

ULONG READ_REGISTER_ULONG(volatile ULONG *Register)
{
    UINT32 value = 0;

    BarAccess(Register, FALSE, &value);
    return value;
}

VOID WRITE_REGISTER_ULONG(volatile ULONG *Register, ULONG Value)
{
    UINT32 value = Value;

    Card.Unfenced = FALSE; /* the fence is behind the store */
    BarAccess(Register, TRUE, &value);
}

VOID SimWriteInOrder(volatile ULONG *Register, ULONG Value)
{
    UINT32 value = Value;

    BarAccess(Register, TRUE, &value);
    Card.Unfenced = TRUE;
}

/* Reserved but not accessible, so a direct access would crash the test. */
PVOID MmMapIoSpaceEx(PHYSICAL_ADDRESS Phys, SIZE_T Length, ULONG Protect)
{
    UINT32 i;

    CHECK(Protect == (PAGE_READWRITE | PAGE_NOCACHE));
    if (Card.Board.NoNocIdPage && Phys.QuadPart == BAR0_PHYS + 0x1FD04000) {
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

NTSTATUS KeDelayExecutionThread(KPROCESSOR_MODE Mode, BOOLEAN Alertable,
                                PLARGE_INTEGER Interval)
{
    CHECK(Mode == KernelMode && !Alertable && Interval->QuadPart < 0);
    Card.Now = (Card.Now - Interval->QuadPart + TICK - 1) / TICK * TICK;
    OtherThreads();
    return STATUS_SUCCESS;
}

VOID KeStallExecutionProcessor(ULONG Microseconds)
{
    CHECK(Microseconds <= 50);
    Card.Now += Microseconds * 10;
}

/* The larger sizes fail, as they can on a PC with fragmented memory. */
PVOID MmAllocateContiguousMemorySpecifyCacheNode(
    SIZE_T Bytes, PHYSICAL_ADDRESS Lowest, PHYSICAL_ADDRESS Highest,
    PHYSICAL_ADDRESS Boundary, MEMORY_CACHING_TYPE CacheType,
    NODE_REQUIREMENT Node)
{
    CHECK(Lowest.QuadPart == 0 && Boundary.QuadPart == 0 && Node == 0);
    CHECK(Highest.QuadPart == (1ll << 58) - 1 && CacheType == MmCached);
    CHECK((Config16(COMMAND) & 4) == 0); /* this can take a while */
    if (Bytes != HOST_SIZE) {
        return NULL;
    }
    CHECK(HostVa == NULL);
    HostVa = VirtualAlloc(NULL, Bytes, MEM_RESERVE | MEM_COMMIT,
                          PAGE_READWRITE);
    HostPhys = HostPhys == 0 ? HOST_PHYS : HostPhys + HOST_SIZE;
    return HostVa;
}

/* The buffer goes back to Windows. */
static void FreeHostMemory(void)
{
    UINT32 n;

    /*
     * From here on this memory belongs to somebody else. A window can
     * stay open only after a reset that has not come (yet), or on a card
     * that has stopped answering.
     */
    if (!OffBus()) {
        CHECK((Config16(COMMAND) & 4) == 0);
        for (n = 0; n < 16 && !Ctx->NeedsHwInit && !Ctx->CardFailed; n++) {
            CHECK((Card.Iatu[n * 0x200 / 4 + 1] >> 31) == 0);
        }
    }
    CHECK(CardViews == 0 && HostViews == 0 && !(Iommu.On && HostTarget() != 0));
    VirtualFree(HostVa, 0, MEM_RELEASE);
    HostVa = NULL;
}

VOID MmFreeContiguousMemorySpecifyCache(PVOID Va, SIZE_T Bytes,
                                        MEMORY_CACHING_TYPE CacheType)
{
    CHECK(Va == HostVa && Bytes == HOST_SIZE && CacheType == MmCached);
    CHECK(!Iommu.On);
    FreeHostMemory();
}

/* Behind the IOMMU the buffer needs no memory in one piece. */
PMDL MmAllocateNodePagesForMdlEx(PHYSICAL_ADDRESS Lowest, PHYSICAL_ADDRESS Highest,
                                 PHYSICAL_ADDRESS Skip, SIZE_T Bytes,
                                 MEMORY_CACHING_TYPE CacheType, ULONG Node,
                                 ULONG Flags)
{
    PMDL mdl;
    UINT32 i;

    CHECK(Iommu.On && Lowest.QuadPart == 0 && Highest.QuadPart == MAXLONGLONG);
    CHECK(Skip.QuadPart == 0 && CacheType == MmCached && Node == 0);
    CHECK(Flags == MM_ALLOCATE_FULLY_REQUIRED);
    CHECK((Config16(COMMAND) & 4) == 0);
    if (Bytes != HOST_SIZE) {
        return NULL;
    }
    CHECK(HostVa == NULL);
    HostVa = VirtualAlloc(NULL, Bytes, MEM_RESERVE | MEM_COMMIT,
                          PAGE_READWRITE);
    HostPhys = HostPhys == 0 ? HOST_PHYS : HostPhys + HOST_SIZE;
    mdl = calloc(1, sizeof(MDL) + (Bytes / PAGE_SIZE) * sizeof(PFN_NUMBER));
    mdl->MdlFlags = MDL_PAGES_LOCKED;
    mdl->ByteCount = (ULONG)Bytes;
    for (i = 0; i < Bytes / PAGE_SIZE; i++) {
        mdl->Pfns[i] = (HostPhys >> PAGE_SHIFT) + i;
    }
    Mdls++;
    return mdl;
}

VOID MmFreePagesFromMdl(PMDL Mdl)
{
    CHECK(Mdl->ByteCount == HOST_SIZE && Mdl->StartVa == NULL);
    FreeHostMemory();
}

VOID ExFreePool(PVOID Block)
{
    CHECK(HostVa == NULL && ((PMDL)Block)->ByteCount == HOST_SIZE);
    Mdls--;
    free(Block);
}

PHYSICAL_ADDRESS MmGetPhysicalAddress(PVOID Va)
{
    PHYSICAL_ADDRESS phys;

    phys.QuadPart = HostPhys + ((PUCHAR)Va - HostVa);
    return phys;
}

NTSTATUS IoGetDeviceNumaNode(PVOID Pdo, PUSHORT Node)
{
    UNREFERENCED_PARAMETER(Pdo);
    *Node = 0;
    return STATUS_SUCCESS;
}

PVOID ExAllocatePool2(ULONG64 Flags, SIZE_T Bytes, ULONG Tag)
{
    PVOID block = _aligned_malloc(Bytes, PAGE_SIZE); /* a page is aligned */

    CHECK(Flags == POOL_FLAG_NON_PAGED && Tag != 0);
    PoolBlocks++;
    return memset(block, 0, Bytes);
}

VOID ExFreePoolWithTag(PVOID Block, ULONG Tag)
{
    CHECK(Block != NULL && Tag != 0);
    PoolBlocks--;
    _aligned_free(Block);
}

PMDL IoAllocateMdl(PVOID Va, ULONG Length, BOOLEAN Secondary, BOOLEAN Quota,
                   PIRP Irp)
{
    PMDL mdl = calloc(1, sizeof(MDL) + (Length / PAGE_SIZE) * sizeof(PFN_NUMBER));

    CHECK(((ULONG_PTR)Va & 0xFFF) == 0 && !Secondary && !Quota && Irp == NULL);
    mdl->ByteCount = Length;
    mdl->StartVa = Va;
    Mdls++;
    return mdl;
}

VOID IoFreeMdl(PMDL Mdl)
{
    CHECK((Mdl->MdlFlags & MDL_PAGES_LOCKED) == 0);
    Mdls--;
    free(Mdl);
}

VOID MmBuildMdlForNonPagedPool(PMDL Mdl)
{
    CHECK(Mdl->MdlFlags == 0);
    Mdl->MdlFlags = MDL_SOURCE_IS_NONPAGED_POOL;
}

/* Raises, as Windows does, if the program may not use the memory itself. */
VOID MmProbeAndLockPages(PMDL Mdl, KPROCESSOR_MODE Mode, LOCK_OPERATION Operation)
{
    MEMORY_BASIC_INFORMATION info;

    CHECK(Mode == UserMode && Mdl->MdlFlags == 0);
    if (VirtualQuery(Mdl->StartVa, &info, sizeof(info)) == 0 ||
        info.State != MEM_COMMIT || info.RegionSize < Mdl->ByteCount ||
        (info.Protect != PAGE_READWRITE &&
         (info.Protect != PAGE_READONLY || Operation != IoReadAccess))) {
        RaiseException((DWORD)STATUS_ACCESS_VIOLATION, 0, 0, NULL);
    }
    Mdl->MdlFlags = MDL_PAGES_LOCKED;
    Iommu.Locked++;
    OtherThreads();
}

VOID MmUnlockPages(PMDL Mdl)
{
    UINT32 i;

    CHECK(Mdl->MdlFlags & MDL_PAGES_LOCKED);
    for (i = 0; i < ARRAYSIZE(Iommu.Maps); i++) {
        CHECK(Iommu.Maps[i].Mdl != Mdl); /* the card's address goes first */
    }
    Mdl->MdlFlags = 0;
    Iommu.Locked--;
}

PVOID MmGetSystemAddressForMdlSafe(PMDL Mdl, ULONG Priority)
{
    CHECK(Mdl->MdlFlags != 0 && (Priority & MdlMappingNoExecute));
    if (Mdl->StartVa == NULL) {
        Mdl->StartVa = HostVa; /* the buffer, until it is unmapped */
    }
    return Mdl->StartVa;
}

static CREATE_PROCESS_NOTIFY *Notify;

NTSTATUS PsSetCreateProcessNotifyRoutine(CREATE_PROCESS_NOTIFY *Routine,
                                         BOOLEAN Remove)
{
    CHECK(Notify == (Remove ? Routine : NULL));
    Notify = Remove ? NULL : Routine;
    return STATUS_SUCCESS;
}

static VOID SimPutDmaAdapter(PDMA_ADAPTER Adapter)
{
    CHECK(Adapter != NULL && IommuMaps() == 0);
    Iommu.Adapters--;
}

static VOID SimFreeCommonBuffer(PDMA_ADAPTER Adapter, ULONG Length,
                                PHYSICAL_ADDRESS Logical, PVOID Va,
                                BOOLEAN Cache)
{
    UINT32 i;

    CHECK(Adapter != NULL && Cache);
    for (i = 0; i < ARRAYSIZE(Iommu.Maps); i++) {
        PMDL mdl = Iommu.Maps[i].Mdl;

        if (mdl != NULL && Iommu.Maps[i].At == (UINT64)Logical.QuadPart) {
            CHECK(mdl->ByteCount == Length && mdl->StartVa == Va);
            Iommu.Maps[i].Mdl = NULL;
            return;
        }
    }
    CHECK(!"freed an address that the card does not have");
}

/* Without the IOMMU only what lies in one piece, and no permissions. */
static NTSTATUS SimCreateCommonBufferFromMdl(
    PDMA_ADAPTER Adapter, PMDL Mdl,
    DMA_COMMON_BUFFER_EXTENDED_CONFIGURATION *Configs, ULONG Count,
    PHYSICAL_ADDRESS *Logical)
{
    UINT32 i;

    CHECK(Adapter != NULL && Mdl->MdlFlags != 0 && Count == 1);
    CHECK(Configs->ConfigType == CommonBufferConfigTypeHardwareAccessPermissions);
    if (!Iommu.On) {
        CHECK(Configs->HardwareAccessType == CommonBufferHardwareAccessReadOnly);
        return STATUS_INVALID_PARAMETER;
    }
    if (Iommu.Fail && Mdl->ByteCount >= Iommu.FailSize) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    for (i = 0; i < ARRAYSIZE(Iommu.Maps); i++) {
        if (Iommu.Maps[i].Mdl == NULL) {
            Iommu.Maps[i].Mdl = Mdl;
            Iommu.Next += 0x100000000ull;
            Iommu.Maps[i].At = Iommu.Next + (Iommu.High ? 1ull << 58 : 0);
            Iommu.Maps[i].ReadOnly =
                Configs->HardwareAccessType == CommonBufferHardwareAccessReadOnly;
            Logical->QuadPart = (LONGLONG)Iommu.Maps[i].At;
            return STATUS_SUCCESS;
        }
    }
    CHECK(!"out of IOMMU slots");
    return STATUS_INSUFFICIENT_RESOURCES;
}

PDMA_ADAPTER IoGetDmaAdapter(PVOID Pdo, DEVICE_DESCRIPTION *Description,
                             PULONG Registers)
{
    static DMA_OPERATIONS ops = { sizeof(ops), SimPutDmaAdapter,
                                  SimFreeCommonBuffer,
                                  SimCreateCommonBufferFromMdl };
    static DMA_ADAPTER adapter = { 1, sizeof(adapter), &ops };

    CHECK(Pdo != NULL && Description->Version == DEVICE_DESCRIPTION_VERSION3);
    CHECK(Description->Master && Description->DmaAddressWidth == 58);
    *Registers = 16;
    Iommu.Adapters++;
    return &adapter;
}

PVOID MmMapLockedPagesSpecifyCache(PMDL Mdl, KPROCESSOR_MODE Mode,
                                   MEMORY_CACHING_TYPE CacheType, PVOID Va,
                                   ULONG BugCheck, ULONG Priority)
{
    static ULONG_PTR next = 0x10000000;

    CHECK(Mode == UserMode && Va == NULL && !BugCheck);
    CHECK(Priority & MdlMappingNoExecute);
    LastUserPhys = (UINT64)Mdl->Pfns[0] << PAGE_SHIFT;
    LastUserCache = CacheType;
    if (CacheType == MmCached) {
        CHECK(Iommu.On && LastUserPhys >= HostPhys);
        CHECK(((UINT64)Mdl->Pfns[Mdl->ByteCount / PAGE_SIZE - 1] << PAGE_SHIFT) ==
              LastUserPhys + Mdl->ByteCount - PAGE_SIZE);
        CHECK(LastUserPhys + Mdl->ByteCount <= HostPhys + HOST_SIZE);
        HostViews++;
    } else {
        CardViews++;
    }
    next += 0x1000000;
    OtherThreads();
    return (PVOID)next;
}

/*
 * Outside the queue the lock is held until a view is gone. Otherwise its
 * owner could exit in the middle of it, or the card could lose its power
 * while the view is there and no longer in the list.
 */
static void CheckViewLock(void)
{
    CHECK(QueueBusy || Ctx->StateLock->Held);
}

VOID MmUnmapLockedPages(PVOID Va, PMDL Mdl)
{
    CHECK(Va != NULL && Mdl != NULL);
    if (Va == HostVa) {
        CHECK(Mdl->StartVa == Va && IommuFind(HostTarget(), FALSE) == NULL);
        Mdl->StartVa = NULL;
        return;
    }
    CheckViewLock();
    if (Iommu.On && Mdl->Pfns[0] >= HostPhys >> PAGE_SHIFT &&
        Mdl->Pfns[0] < (HostPhys + HOST_SIZE) >> PAGE_SHIFT) {
        HostViews--;
    } else {
        CardViews--;
    }
}

NTSTATUS ZwOpenSection(PHANDLE Section, ACCESS_MASK Access,
                       POBJECT_ATTRIBUTES Attributes)
{
    CHECK(Access != 0 && Attributes->Attributes & OBJ_KERNEL_HANDLE);
    *Section = (HANDLE)(ULONG_PTR)0x44;
    return STATUS_SUCCESS;
}

NTSTATUS ZwMapViewOfSection(HANDLE Section, HANDLE Process, PVOID *Base,
                            ULONG_PTR ZeroBits, SIZE_T Commit,
                            PLARGE_INTEGER Offset, PSIZE_T Size, int Inherit,
                            ULONG Type, ULONG Protect)
{
    UNREFERENCED_PARAMETER(Commit);
    CHECK(Section == (HANDLE)(ULONG_PTR)0x44 && Process == ZwCurrentProcess());
    CHECK(ZeroBits == 0 && Inherit == ViewUnmap && Type == 0);
    CHECK(Protect == PAGE_READWRITE && (Offset->QuadPart & 0xFFFF) == 0);
    CHECK((UINT64)Offset->QuadPart >= HostPhys);
    CHECK((UINT64)Offset->QuadPart + *Size <= HostPhys + HOST_SIZE);
    LastUserPhys = (UINT64)Offset->QuadPart;
    LastUserCache = MmCached;
    HostViews++;
    *Base = (PVOID)(ULONG_PTR)0x7000000000;
    OtherThreads();
    return STATUS_SUCCESS;
}

NTSTATUS ZwUnmapViewOfSection(HANDLE Process, PVOID Base)
{
    CHECK(Process == ZwCurrentProcess());
    CHECK(Base == (PVOID)(ULONG_PTR)0x7000000000);
    CheckViewLock();
    HostViews--;
    return STATUS_SUCCESS;
}

NTSTATUS ZwClose(HANDLE Handle)
{
    CHECK(Handle == (HANDLE)(ULONG_PTR)0x44);
    return STATUS_SUCCESS;
}

/* --- KMDF ------------------------------------------------------------------------------ */

static WDF_PNPPOWER_EVENT_CALLBACKS Pnp;
static WDF_FILEOBJECT_CONFIG FileConfig;
static EVT_WDF_IO_IN_CALLER_CONTEXT *InCallerContext;
static EVT_WDF_DRIVER_DEVICE_ADD *DeviceAdd;
static EVT_WDF_DRIVER_UNLOAD *Unload;
static UINT32 LocksCreated;

NTSTATUS WdfDriverCreate(PDRIVER_OBJECT Object, PUNICODE_STRING Path,
                         WDF_OBJECT_ATTRIBUTES *Attributes,
                         WDF_DRIVER_CONFIG *Config, WDFDRIVER *Driver)
{
    CHECK(Object == NULL && Path == NULL && Attributes == NULL && Driver == NULL);
    DeviceAdd = Config->EvtDriverDeviceAdd;
    Unload = Config->EvtDriverUnload;
    return STATUS_SUCCESS;
}

VOID WdfDeviceInitSetPnpPowerEventCallbacks(
    PWDFDEVICE_INIT Init, WDF_PNPPOWER_EVENT_CALLBACKS *Callbacks)
{
    UNREFERENCED_PARAMETER(Init);
    Pnp = *Callbacks;
}

VOID WdfDeviceInitSetIoInCallerContextCallback(
    PWDFDEVICE_INIT Init, EVT_WDF_IO_IN_CALLER_CONTEXT *Callback)
{
    UNREFERENCED_PARAMETER(Init);
    InCallerContext = Callback;
}

VOID WdfDeviceInitSetFileObjectConfig(PWDFDEVICE_INIT Init,
                                      WDF_FILEOBJECT_CONFIG *Config,
                                      WDF_OBJECT_ATTRIBUTES *Attributes)
{
    UNREFERENCED_PARAMETER(Init);
    CHECK(Attributes->ContextSize == sizeof(TTWIND_FILE_CONTEXT));
    FileConfig = *Config;
}

NTSTATUS WdfDeviceCreate(PWDFDEVICE_INIT *Init, WDF_OBJECT_ATTRIBUTES *Attributes,
                         WDFDEVICE *NewDevice)
{
    UNREFERENCED_PARAMETER(Init);
    CHECK(Attributes->ContextSize == sizeof(TTWIND_DEVICE_CONTEXT));
    Ctx = calloc(1, Attributes->ContextSize);
    *NewDevice = Device = (WDFDEVICE)Ctx;
    return STATUS_SUCCESS;
}

NTSTATUS WdfDeviceCreateDeviceInterface(WDFDEVICE d, const GUID *Class,
                                        PUNICODE_STRING Reference)
{
    CHECK(d == Device && Reference == NULL);
    CHECK(Class->Data1 == (Card.Board.Wormhole ? 0x2467a0f6u : 0x1f26945fu));
    return STATUS_SUCCESS;
}

/* The first of the names that Windows gives the card. */
NTSTATUS WdfFdoInitQueryProperty(PWDFDEVICE_INIT Init, int Property, ULONG Length,
                                 PVOID Buffer, PULONG ResultLength)
{
    UNREFERENCED_PARAMETER(Init);
    CHECK(Property == DevicePropertyHardwareID);
    *ResultLength = 2 * swprintf_s(Buffer, Length / 2,
                                   L"PCI\\VEN_1E52&DEV_%04X&SUBSYS_%04X1E52&REV_01",
                                   Card.Board.Wormhole ? 0x401E : 0xB140,
                                   Card.Board.SubsystemId);
    return STATUS_SUCCESS;
}

NTSTATUS WdfWaitLockCreate(WDF_OBJECT_ATTRIBUTES *Attributes, WDFWAITLOCK *Lock)
{
    if (Attributes == NULL) { /* the driver's own */
        memset(&DriverLock, 0, sizeof(DriverLock));
        *Lock = &DriverLock;
        return STATUS_SUCCESS;
    }
    CHECK(Attributes->ParentObject == Device);
    CHECK(LocksCreated < ARRAYSIZE(Locks));
    *Lock = &Locks[LocksCreated++];
    return STATUS_SUCCESS;
}

NTSTATUS WdfIoQueueCreate(WDFDEVICE d, WDF_IO_QUEUE_CONFIG *Config,
                          WDF_OBJECT_ATTRIBUTES *Attributes, WDFQUEUE *NewQueue)
{
    CHECK(d == Device && Attributes == NULL && NewQueue == NULL);
    CHECK(Config->DispatchType == WdfIoQueueDispatchSequential);
    Queue.EvtIoDeviceControl = Config->EvtIoDeviceControl;
    return STATUS_SUCCESS;
}

NTSTATUS WdfTimerCreate(WDF_TIMER_CONFIG *Config,
                        WDF_OBJECT_ATTRIBUTES *Attributes, WDFTIMER *NewTimer)
{
    /* The callback takes wait locks, and must not wait for the queue. */
    CHECK(Attributes->ExecutionLevel == WdfExecutionLevelPassive);
    CHECK(!Config->AutomaticSerialization && Config->Period == 0);
    CHECK(TimersCreated < ARRAYSIZE(Timers));
    Timers[TimersCreated].Callback = Config->EvtTimerFunc;
    Timers[TimersCreated].Parent = Attributes->ParentObject;
    *NewTimer = &Timers[TimersCreated++];
    return STATUS_SUCCESS;
}

VOID WdfWaitLockAcquire(WDFWAITLOCK Lock, PLONGLONG Timeout)
{
    CHECK(Timeout == NULL && !Lock->Held);
    CHECK(Lock != Ctx->ArcLock || !Ctx->StateLock->Held); /* the order */
    CHECK(Lock != &DriverLock || (!Locks[0].Held && !Locks[1].Held));
    Lock->Held = 1;
}

VOID WdfWaitLockRelease(WDFWAITLOCK Lock)
{
    CHECK(Lock->Held);
    Lock->Held = 0;
}

BOOLEAN WdfTimerStart(WDFTIMER t, LONGLONG DueTime)
{
    CHECK(DueTime < 0);
    t->Armed = TRUE;
    t->Due = Card.Now - DueTime;
    return FALSE;
}

BOOLEAN WdfTimerStop(WDFTIMER t, BOOLEAN Wait)
{
    BOOLEAN was = t->Armed;

    /*
     * Waiting for a callback that waits for this lock never ends, and
     * only one thread at a time may wait: a request does it, so the stop
     * of the device must not before the queue has stopped.
     */
    CHECK(!Wait || (!Locks[0].Held && !Locks[1].Held));
    CHECK(!Wait || QueueBusy || !QueueRunning);
    t->Armed = FALSE;
    return was;
}

ULONG WdfCmResourceListGetCount(WDFCMRESLIST List)
{
    return List->Count;
}

PCM_PARTIAL_RESOURCE_DESCRIPTOR WdfCmResourceListGetDescriptor(
    WDFCMRESLIST List, ULONG Index)
{
    return Index < List->Count ? &List->Items[Index] : NULL;
}

static VOID InterfaceDereference(PVOID Context)
{
    CHECK(Context == &Card);
}

NTSTATUS WdfFdoQueryForInterface(WDFDEVICE d, const GUID *Type,
                                 PINTERFACE Interface, USHORT Size,
                                 USHORT Version, PVOID Data)
{
    BUS_INTERFACE_STANDARD *bus = (BUS_INTERFACE_STANDARD *)Interface;

    CHECK(d == Device && Type == &GUID_BUS_INTERFACE_STANDARD);
    CHECK(Size == sizeof(*bus) && Version == 1 && Data == NULL);
    memset(bus, 0, sizeof(*bus));
    bus->Context = &Card;
    bus->InterfaceDereference = InterfaceDereference;
    bus->GetBusData = GetBusData;
    bus->SetBusData = SetBusData;
    return STATUS_SUCCESS;
}

NTSTATUS WdfDeviceQueryProperty(WDFDEVICE d, int Property, ULONG Length,
                                PVOID Buffer, PULONG ResultLength)
{
    UNREFERENCED_PARAMETER(d);
    UNREFERENCED_PARAMETER(Property);
    memset(Buffer, 0, Length);
    *ResultLength = Length;
    return STATUS_SUCCESS;
}

WDFDEVICE WdfFileObjectGetDevice(WDFFILEOBJECT File)
{
    UNREFERENCED_PARAMETER(File);
    return Device;
}

WDFDEVICE WdfIoQueueGetDevice(WDFQUEUE q)
{
    CHECK(q == &Queue);
    return Device;
}

NTSTATUS WdfDeviceEnqueueRequest(WDFDEVICE d, WDFREQUEST Request)
{
    CHECK(d == Device);
    Request->Queued = TRUE;
    if (!QueueRunning) {
        CHECK(Waiting == NULL);
        Waiting = Request;
        return STATUS_SUCCESS;
    }
    QueueBusy = TRUE;
    Queue.EvtIoDeviceControl(&Queue, Request, Request->OutLength,
                             Request->InLength, Request->Code);
    QueueBusy = FALSE;
    return STATUS_SUCCESS;
}

VOID WdfRequestGetParameters(WDFREQUEST Request, WDF_REQUEST_PARAMETERS *Params)
{
    Params->Type = WdfRequestTypeDeviceControl;
    Params->Parameters.DeviceIoControl.IoControlCode = Request->Code;
}

NTSTATUS WdfRequestRetrieveInputBuffer(WDFREQUEST Request, size_t Minimum,
                                       PVOID *Buffer, size_t *Length)
{
    CHECK(Length == NULL);
    *Buffer = Request->Buffer;
    return Request->InLength < Minimum ? STATUS_BUFFER_TOO_SMALL
                                       : STATUS_SUCCESS;
}

NTSTATUS WdfRequestRetrieveOutputBuffer(WDFREQUEST Request, size_t Minimum,
                                        PVOID *Buffer, size_t *Length)
{
    CHECK(Length == NULL);
    OtherThreads();
    *Buffer = Request->Buffer;
    return Request->OutLength < Minimum ? STATUS_BUFFER_TOO_SMALL
                                        : STATUS_SUCCESS;
}

BOOLEAN WdfRequestIsCanceled(WDFREQUEST Request)
{
    return Request->CancelAt != 0 && Card.Now >= Request->CancelAt;
}

VOID WdfRequestComplete(WDFREQUEST Request, NTSTATUS Status)
{
    WdfRequestCompleteWithInformation(Request, Status, 0);
}

VOID WdfRequestCompleteWithInformation(WDFREQUEST Request, NTSTATUS Status,
                                       ULONG_PTR Information)
{
    CHECK(Information <= Request->OutLength);
    Request->Completed++;
    Request->Status = Status;
    Request->Information = Information;
}

/* --- PnP, programs and time, as Windows drives them ---------------------------- */

static struct SIM_RESOURCES Raw, Translated;
static TTWIND_FILE_CONTEXT Files[3];
#define A ((WDFFILEOBJECT)&Files[0]) /* two programs that have it open */
#define B ((WDFFILEOBJECT)&Files[1])
#define M ((WDFFILEOBJECT)&Files[2]) /* one that only watches it   */
static BOOLEAN LastQueued;
static UINT64 LastTook;
static UINT64 CancelNextAfter;

static void Quiet(void) /* true whenever the driver has returned */
{
    CHECK(!Locks[0].Held && !Locks[1].Held);
    CHECK(!Card.Unfenced);
}

static void Advance(UINT64 Milliseconds)
{
    UINT64 end = Card.Now + Milliseconds * MS;

    for (;;) {
        struct SIM_TIMER *next = &Timers[0];

        if (!next->Armed || (Timers[1].Armed && Timers[1].Due < next->Due)) {
            next = &Timers[1];
        }
        if (!next->Armed || next->Due > end) {
            break;
        }
        Card.Now = max(Card.Now, next->Due);
        next->Armed = FALSE;
        next->Callback(next);
        Quiet();
    }
    Card.Now = max(Card.Now, end);
    if (!OffBus() && !Card.Board.Wormhole) {
        RunFirmware(FALSE);
    }
}

static void AddMemory(UINT64 Start, UINT64 Size)
{
    CM_PARTIAL_RESOURCE_DESCRIPTOR *item = &Translated.Items[Translated.Count];

    item->u.Memory.Start.QuadPart = (LONGLONG)Start;
    if (Size <= 0xFFFFFFFFull) {
        item->Type = CmResourceTypeMemory;
        item->u.Memory.Length = (ULONG)Size;
    } else {
        item->Type = CmResourceTypeMemoryLarge;
        item->Flags = CM_RESOURCE_MEMORY_LARGE_40;
        item->u.Memory40.Length40 = (ULONG)(Size >> 8);
    }
    Raw.Items[Translated.Count] = *item;
    Raw.Items[Translated.Count].u.Memory.Start.QuadPart = (LONGLONG)BUS(Start);
    Raw.Count = ++Translated.Count;
}

/* A PC with this card in it, and the driver loaded but not started. */
static void Install(const BOARD *Board)
{
    memset(&Card, 0, sizeof(Card));
    memset(Locks, 0, sizeof(Locks));
    memset(Timers, 0, sizeof(Timers));
    TimersCreated = 0;
    memset(&Raw, 0, sizeof(Raw));
    memset(&Translated, 0, sizeof(Translated));
    LocksCreated = 0;
    InCallerContext = NULL;
    Card.Board = *Board;
    Card.Now = Card.PowerOnAt = 1000 * MS;
    ChipReset();
    ConfigByWindows();
    if (Board->OtherOrder) {
        AddMemory(BAR4_PHYS, BAR4_SIZE);
        AddMemory(BAR0_PHYS, BAR0_SIZE);
        AddMemory(BAR2_PHYS, BAR2_SIZE);
    } else {
        AddMemory(BAR0_PHYS, BAR0_SIZE);
        AddMemory(BAR2_PHYS, BAR2_SIZE);
        AddMemory(BAR4_PHYS, BAR4_SIZE);
    }
    Raw.Items[Raw.Count++].Type = CmResourceTypeInterrupt;
    Translated.Items[Translated.Count++].Type = CmResourceTypeInterrupt;

    CHECK(NT_SUCCESS(DriverEntry(NULL, NULL)));
    CHECK(NT_SUCCESS(DeviceAdd(NULL, NULL)));
}

static void PowerUp(BOOLEAN FirstTime)
{
    UINT64 before = Card.Now;

    CHECK(NT_SUCCESS(Pnp.EvtDeviceD0Entry(Device, WdfPowerDeviceD3Final)));
    Quiet();
    QueueRunning = TRUE;
    if (Waiting != NULL) {
        WDFREQUEST request = Waiting;

        Waiting = NULL;
        CHECK(WdfDeviceEnqueueRequest(Device, request) == STATUS_SUCCESS);
        Quiet();
    }
    CHECK(NT_SUCCESS(FirstTime ? Pnp.EvtDeviceSelfManagedIoInit(Device)
                               : Pnp.EvtDeviceSelfManagedIoRestart(Device)));
    Quiet();
    CHECK(Card.Now - before < 1000 * MS); /* Windows waits for this */
}

static void Suspend(void)
{
    CHECK(NT_SUCCESS(Pnp.EvtDeviceSelfManagedIoSuspend(Device)));
}

static void PowerOff(void)
{
    QueueRunning = FALSE;
    CHECK(NT_SUCCESS(Pnp.EvtDeviceD0Exit(Device, WdfPowerDeviceD3)));
    Quiet();
    CHECK(!Timer.Armed && !Rest.Armed && CardViews == 0);
    CHECK(OffBus() || (Config16(COMMAND) & 4) == 0);
    CHECK(OffBus() || Card.Hung || Card.CoreStuck ||
          CoresRunning() == 140 - 10 * Card.Board.LostColumns);
}

static void PowerDown(void)
{
    Suspend();
    Quiet();
    PowerOff();
}

static void Close(WDFFILEOBJECT File)
{
    FileConfig.EvtFileCleanup(File);
    Quiet();
    FileConfig.EvtFileClose(File);
    Quiet();
}

static UNICODE_STRING OpenName; /* what follows the device's name */

PUNICODE_STRING WdfFileObjectGetFileName(WDFFILEOBJECT File)
{
    UNREFERENCED_PARAMETER(File);
    return OpenName.Buffer == NULL ? NULL : &OpenName;
}

static void Open(WDFFILEOBJECT File)
{
    struct SIM_REQUEST request = { 0 };

    if (((TTWIND_FILE_CONTEXT *)File)->Listed) {
        Close(File);
    }
    memset(File, 0, sizeof(TTWIND_FILE_CONTEXT)); /* as KMDF does */
    request.ProcessId = File == A ? 1001 : 1002;
    FileConfig.EvtDeviceFileCreate(Device, &request, File);
    CHECK(request.Completed == 1 && request.Status == STATUS_SUCCESS);
    Quiet();
}

static void OpenAs(WDFFILEOBJECT File, PCWSTR Name)
{
    OpenName.Buffer = (PWSTR)Name;
    OpenName.Length = (USHORT)(wcslen(Name) * sizeof(WCHAR));
    Open(File);
    memset(&OpenName, 0, sizeof(OpenName));
}

/* Windows sends the close only when no request of the handle is left. */
static void CloseA(void)
{
    FileConfig.EvtFileCleanup(A);
    Quiet();
}

static void Start(const BOARD *Board)
{
    Install(Board);
    CHECK(NT_SUCCESS(Pnp.EvtDevicePrepareHardware(Device, &Raw, &Translated)));
    PowerUp(TRUE);
    Open(A);
    Open(B);
}

/* Windows stops the device and starts it again, with a new buffer. */
static void Restart(void)
{
    PowerDown();
    CHECK(NT_SUCCESS(Pnp.EvtDeviceReleaseHardware(Device, &Translated)));
    Quiet();
    ConfigByWindows();
    CHECK(NT_SUCCESS(Pnp.EvtDevicePrepareHardware(Device, &Raw, &Translated)));
    PowerUp(FALSE);
}

/* Remove the driver, and see that nothing of it is left. */
static void Stop(void)
{
    UINT32 i;

    PowerDown();
    CHECK(NT_SUCCESS(Pnp.EvtDeviceReleaseHardware(Device, &Translated)));
    Quiet();
    Close(A);
    Close(B);
    for (i = 0; i < ARRAYSIZE(Maps); i++) {
        CHECK(Maps[i].Va == NULL);
    }
    CHECK(HostVa == NULL && !Timer.Armed && !Rest.Armed);
    CHECK(PoolBlocks == 0 && Mdls == 0 && CardViews == 0 && HostViews == 0);
    CHECK(Card.ReservedHits == 0);
    CHECK(Iommu.Adapters == 0 && Iommu.Locked == 0 && IommuMaps() == 0);
    Unload(NULL);
    CHECK(Notify == NULL);
    free(Ctx);
}

static NTSTATUS Ioctl(WDFFILEOBJECT File, ULONG Code, const void *In,
                      size_t InLength, void *Out, size_t OutLength)
{
    struct SIM_REQUEST request = { 0 };
    UINT64 before = Card.Now;

    request.Code = Code;
    request.File = File;
    request.InLength = InLength;
    request.OutLength = OutLength;
    request.CancelAt = CancelNextAfter ? Card.Now + CancelNextAfter * MS : 0;
    CancelNextAfter = 0;
    CHECK(InLength <= sizeof(request.Buffer) && OutLength <= sizeof(request.Buffer));
    memset(request.Buffer, 0xCC, sizeof(request.Buffer));
    memcpy(request.Buffer, In, InLength);
    if (InCallerContext != NULL) {
        InCallerContext(Device, &request);
    } else {
        WdfDeviceEnqueueRequest(Device, &request);
    }
    Quiet();
    CHECK(request.Completed == 1);
    CHECK(NT_SUCCESS(request.Status) ? request.Information == OutLength
                                     : request.Information == 0);
    if (OutLength != 0) {
        memcpy(Out, request.Buffer, OutLength);
    }
    LastQueued = request.Queued;
    LastTook = Card.Now - before;
    return request.Status;
}

static NTSTATUS Message(UINT32 Header, UINT32 Argument, UINT32 *AnswerTo)
{
    TTWIND_SMC_MSG_INOUT message = { 0 };
    NTSTATUS status;

    message.Message[0] = Header;
    message.Message[1] = Argument;
    status = Ioctl(A, IOCTL_TTWIND_SMC_MSG, &message, sizeof(message),
                   &message, sizeof(message));
    *AnswerTo = message.Message[7];
    if (NT_SUCCESS(status)) {
        CHECK(message.Message[0] == 0 && message.Message[1] == Argument + 1);
    }
    return status;
}

static NTSTATUS AllocateTlb(WDFFILEOBJECT File, UINT32 *TlbId)
{
    TTWIND_ALLOCATE_TLB_IN in = { 0x200000 };
    TTWIND_ALLOCATE_TLB_OUT out;
    NTSTATUS status = Ioctl(File, IOCTL_TTWIND_ALLOCATE_TLB, &in, sizeof(in),
                            &out, sizeof(out));

    *TlbId = out.TlbId;
    return status;
}

static NTSTATUS FreeTlb(WDFFILEOBJECT File, UINT32 TlbId)
{
    TTWIND_FREE_TLB_IN in = { TlbId };

    return Ioctl(File, IOCTL_TTWIND_FREE_TLB, &in, sizeof(in), NULL, 0);
}

static NTSTATUS ConfigureTlb(WDFFILEOBJECT File, UINT32 TlbId, UINT64 Address)
{
    TTWIND_CONFIGURE_TLB_IN in = { TlbId };

    in.Config.Addr = Address;
    in.Config.XEnd = 17; /* the first GDDR tile */
    in.Config.YEnd = 12;
    in.Config.Ordering = 2;
    return Ioctl(File, IOCTL_TTWIND_CONFIGURE_TLB, &in, sizeof(in), NULL, 0);
}

static NTSTATUS MapBar(WDFFILEOBJECT File, UINT32 Bar, UINT64 Offset,
                       UINT64 *UserVa)
{
    TTWIND_MAP_BAR_IN in = { Bar, TTWIND_CACHE_WC, Offset, 0x10000 };
    TTWIND_MAP_BAR_OUT out;
    NTSTATUS status = Ioctl(File, IOCTL_TTWIND_MAP_BAR, &in, sizeof(in), &out,
                            sizeof(out));

    *UserVa = out.UserVa;
    return status;
}

static NTSTATUS MapTlb(WDFFILEOBJECT File, UINT32 TlbId, UINT64 *UserVa)
{
    TTWIND_MAP_TLB_IN in = { TlbId, TTWIND_CACHE_UC };
    TTWIND_MAP_TLB_OUT out;
    NTSTATUS status = Ioctl(File, IOCTL_TTWIND_MAP_TLB, &in, sizeof(in), &out,
                            sizeof(out));

    *UserVa = out.UserVa;
    return status;
}

static NTSTATUS MapSysmem(WDFFILEOBJECT File, UINT64 Offset, UINT64 *UserVa)
{
    TTWIND_MAP_SYSMEM_IN in = { Offset, 0x3000 };
    TTWIND_MAP_SYSMEM_OUT out;
    NTSTATUS status = Ioctl(File, IOCTL_TTWIND_MAP_SYSMEM, &in, sizeof(in),
                            &out, sizeof(out));

    CHECK(!NT_SUCCESS(status) || out.Length == 0x3000);
    *UserVa = out.UserVa;
    return status;
}

static NTSTATUS Pin(WDFFILEOBJECT File, const void *Va, UINT64 Length,
                    UINT32 Flags, UINT64 *CardAddress)
{
    TTWIND_PIN_MEMORY_IN in = { (UINT64)(ULONG_PTR)Va, Length, Flags, 0 };
    TTWIND_PIN_MEMORY_OUT out = { 0 };
    NTSTATUS status = Ioctl(File, IOCTL_TTWIND_PIN_MEMORY, &in, sizeof(in),
                            &out, sizeof(out));

    *CardAddress = out.CardAddress;
    return status;
}

static NTSTATUS Unpin(WDFFILEOBJECT File, const void *Va, UINT64 Length)
{
    TTWIND_UNPIN_MEMORY_IN in = { (UINT64)(ULONG_PTR)Va, Length };

    return Ioctl(File, IOCTL_TTWIND_UNPIN_MEMORY, &in, sizeof(in), NULL, 0);
}

static NTSTATUS Unmap(WDFFILEOBJECT File, UINT64 UserVa)
{
    return Ioctl(File, IOCTL_TTWIND_UNMAP_BAR, &UserVa, sizeof(UserVa), NULL, 0);
}

static NTSTATUS ResetDevice(WDFFILEOBJECT File)
{
    TTWIND_RESET_DEVICE_IN in = { 0 };

    return Ioctl(File, IOCTL_TTWIND_RESET_DEVICE, &in, sizeof(in), NULL, 0);
}

static NTSTATUS PostReset(WDFFILEOBJECT File)
{
    TTWIND_POST_RESET_IN in = { 0 };

    return Ioctl(File, IOCTL_TTWIND_POST_RESET, &in, sizeof(in), NULL, 0);
}

/* Another one triggers the reset, or has not done it after all. */
static NTSTATUS ResetByOthers(WDFFILEOBJECT File)
{
    TTWIND_RESET_DEVICE_IN in = { TTWIND_RESET_BY_OTHERS };

    return Ioctl(File, IOCTL_TTWIND_RESET_DEVICE, &in, sizeof(in), NULL, 0);
}

static NTSTATUS CancelReset(WDFFILEOBJECT File)
{
    TTWIND_POST_RESET_IN in = { TTWIND_POST_RESET_CANCEL };

    return Ioctl(File, IOCTL_TTWIND_POST_RESET, &in, sizeof(in), NULL, 0);
}

static NTSTATUS SetPower(WDFFILEOBJECT File, UINT32 Flags)
{
    TTWIND_SET_POWER_STATE_IN in = { Flags, 0 };

    return Ioctl(File, IOCTL_TTWIND_SET_POWER_STATE, &in, sizeof(in), NULL, 0);
}

static NTSTATUS ReportHang(WDFFILEOBJECT File, UINT32 Flags, UINT32 Reserved)
{
    TTWIND_REPORT_HANG_IN in = { Flags, Reserved };

    return Ioctl(File, IOCTL_TTWIND_REPORT_HANG, &in, sizeof(in), NULL, 0);
}

static TTWIND_ARC_STATUS_OUT ArcStatus(void)
{
    TTWIND_ARC_STATUS_OUT out;

    CHECK(Ioctl(A, IOCTL_TTWIND_ARC_STATUS, NULL, 0, &out, sizeof(out)) ==
          STATUS_SUCCESS);
    return out;
}

static TTWIND_QUERY_SYSMEM_OUT QuerySysmem(void)
{
    TTWIND_QUERY_SYSMEM_OUT out;

    CHECK(Ioctl(A, IOCTL_TTWIND_QUERY_SYSMEM, NULL, 0, &out, sizeof(out)) ==
          STATUS_SUCCESS);
    return out;
}

/* After a sleep the programs find their handles dead and open new ones. */
static void Reopen(void)
{
    const WDFFILEOBJECT files[] = { A, B };
    TTWIND_DEVICE_INFO_OUT info;
    UINT32 i;

    for (i = 0; i < ARRAYSIZE(files); i++) {
        CHECK(Ioctl(files[i], IOCTL_TTWIND_GET_DEVICE_INFO, NULL, 0, &info,
                    sizeof(info)) == STATUS_DEVICE_REMOVED);
        Close(files[i]);
        Open(files[i]);
    }
    CHECK(CardViews == 0 && HostViews == 0);
}

/* The card is set up and usable, with its power on. */
static void CheckUp(BOOLEAN FirmwareTalks)
{
    TTWIND_QUERY_SYSMEM_OUT sysmem = QuerySysmem();
    TTWIND_ARC_STATUS_OUT arc;
    UINT32 id;

    CHECK((Config16(COMMAND) & 6) == 6);
    CHECK(Config16(DEVICE_CONTROL) == 0x515F); /* reads of 4096 */
    CHECK(sysmem.TotalSize == HOST_SIZE && sysmem.PcieTileX == Card.Board.X);
    CHECK(sysmem.NocAddress == 4ull << 58);
    arc = ArcStatus();
    CHECK((arc.Stage == TTWIND_ARC_STAGE_QUEUE_OK) == FirmwareTalks);
    if (Card.Board.X == P150_X) {
        CHECK(arc.BootStatusHigh == 0xFFFFFFFFu);
        CHECK(arc.BootStatusAxi == 0xFFFFFFFFu);
    }
    if (FirmwareTalks) {
        CHECK(Card.MessageCount >= 2);
        CHECK(Card.Messages[Card.MessageCount - 2] == 0xA0); /* ASIC state 0 */
        /* power on, 15 flags valid */
        CHECK(Card.Messages[Card.MessageCount - 1] == 0x7FFE0F21);
    }
    CHECK(AllocateTlb(A, &id) == STATUS_SUCCESS);
    CHECK(ConfigureTlb(A, id, 0) == STATUS_SUCCESS && !LastQueued);
    CHECK(FreeTlb(A, id) == STATUS_SUCCESS);
}

/* Usable, whatever messages the firmware has had. */
static void CheckUpAgain(void)
{
    UINT32 id;

    CHECK(QuerySysmem().TotalSize == HOST_SIZE);
    CHECK(AllocateTlb(A, &id) == STATUS_SUCCESS);
    CHECK(ConfigureTlb(A, id, 0) == STATUS_SUCCESS && !LastQueued);
    CHECK(FreeTlb(A, id) == STATUS_SUCCESS);
}

/* Only the requests that do not need the card, and no access to it. */
static void CheckRefused(NTSTATUS Expected)
{
    TTWIND_DEVICE_INFO_OUT info;
    TTWIND_LINK_STATUS_OUT link;
    UINT32 accesses = Card.Accesses;
    UINT64 va;
    UINT32 id;

    CHECK(AllocateTlb(A, &id) == Expected);
    CHECK(ConfigureTlb(A, 0, 0) == Expected && LastQueued);
    CHECK(MapBar(A, 0, 0, &va) == Expected);
    CHECK(Message(0x90, 0, &id) == Expected);
    /* A card at rest still has its window to the PC's memory. */
    CHECK(QuerySysmem().TotalSize == (Ctx->PowerFailed ? HOST_SIZE : 0));
    CHECK(Ioctl(A, IOCTL_TTWIND_GET_DEVICE_INFO, NULL, 0, &info,
                sizeof(info)) == STATUS_SUCCESS);
    CHECK(Unmap(A, 0x1234000) == STATUS_NOT_FOUND);
    CHECK(Unpin(A, (void *)0x1234000, 0x1000) == STATUS_NOT_FOUND);
    CHECK(Pin(A, (void *)0x1234000, 0x1000, 0, &va) == Expected);
    if (!OffBus()) {
        CHECK(Ioctl(A, IOCTL_TTWIND_LINK_STATUS, NULL, 0, &link,
                    sizeof(link)) == STATUS_SUCCESS);
    }
    CHECK(Card.Accesses == accesses);
}

/* --- Tests ----------------------------------------------------------------------- */

static void StartAndStop(const BOARD *Board, UINT32 Route)
{
    Start(Board);
    CHECK(Card.Now - Card.PowerOnAt < 100 * MS);
    CHECK(Ctx->SubsystemId == Board->SubsystemId);
    CHECK(ArcStatus().Route == Route);
    CheckUp(TRUE);
    Card.MessageCount = 0;
    Stop();
    CHECK(Card.MessageCount == 2);
    CHECK(Card.Messages[0] == 0x00000F21); /* power off    */
    CHECK(Card.Messages[1] == 0xA3);       /* ASIC state 3 */
}

static void TestStart150(void) { StartAndStop(&P150, TTWIND_ARC_ROUTE_NOC_LOW); }
static void TestStart100(void) { StartAndStop(&P100, TTWIND_ARC_ROUTE_NOC_LOW); }
static void TestStart300L(void) { StartAndStop(&P300_L, TTWIND_ARC_ROUTE_NOC_LOW); }
static void TestStart300R(void) { StartAndStop(&P300_R, TTWIND_ARC_ROUTE_NOC_LOW); }

static void TestStart100Axi(void)
{
    BOARD board = P100;

    board.ApbNotOnNoc = TRUE;
    StartAndStop(&board, TTWIND_ARC_ROUTE_AXI);
}

/* ARC registers cannot be reached: go on without the firmware. */
static void NoFirmware(const BOARD *Board)
{
    Start(Board);
    CheckRefused(STATUS_DEVICE_NOT_READY);
    Advance(59000);
    CheckRefused(STATUS_DEVICE_NOT_READY);
    CHECK(PostReset(A) == STATUS_DEVICE_NOT_READY);
    Advance(2000);
    CHECK(!Timer.Armed && Card.MessageCount == 0);
}

static void TestNoRoute150(void)
{
    BOARD board = P150;
    UINT32 answer;

    board.ApbNotOnNoc = TRUE;
    NoFirmware(&board);
    CheckUp(FALSE);
    CHECK(Message(0x90, 0, &answer) == STATUS_DEVICE_NOT_READY);
    CHECK(LastTook < 700 * MS);
    Stop();
}

static void TestUnknownTile(void)
{
    BOARD board = P100;

    board.ApbNotOnNoc = TRUE;
    board.NoNocIdPage = TRUE;
    NoFirmware(&board);
    CHECK(ArcStatus().Route == TTWIND_ARC_ROUTE_NONE);
    CHECK(QuerySysmem().TotalSize == 0);
    Stop();
}

static void TestSlowFirmware(void)
{
    BOARD board = P150;

    /* It takes messages after 5 s, but trains the GDDR until 20 s. */
    board.QueueAtMs = 5000;
    board.ReadyAtMs = 20000;
    Start(&board);
    CHECK(ArcStatus().Stage == TTWIND_ARC_STAGE_NO_BOOT_READY);
    CheckRefused(STATUS_DEVICE_NOT_READY);
    CHECK(ResetDevice(A) == STATUS_DEVICE_NOT_READY);
    Advance(10000);
    CHECK(ArcStatus().BootStatusLow == 3);
    CheckRefused(STATUS_DEVICE_NOT_READY);
    CHECK(Card.MessageCount == 0);
    Advance(10000);
    CheckUp(TRUE);
    CHECK(!Timer.Armed);
    Stop();
}

static void TestStopWhileWaiting(void)
{
    BOARD board = P150;
    UINT32 accesses;

    board.QueueAtMs = board.ReadyAtMs = 20000;
    Start(&board);
    Advance(3000);
    CHECK(Timer.Armed);
    Stop();
    accesses = Card.Accesses;
    Advance(100000);
    CHECK(Card.Accesses == accesses && Card.MessageCount == 0);
}

static void TestHungAtStart(const BOARD *Board)
{
    Install(Board);
    Card.Hung = TRUE;
    CHECK(NT_SUCCESS(Pnp.EvtDevicePrepareHardware(Device, &Raw, &Translated)));
    PowerUp(TRUE);
    Open(A);
    Open(B);
    CHECK(!Timer.Armed && Card.Reads <= 4);
    CheckRefused(STATUS_REINITIALIZATION_NEEDED);
    CHECK(ArcStatus().LastStatus == (UINT32)STATUS_REINITIALIZATION_NEEDED);
}

static void TestHung150(void)
{
    TestHungAtStart(&P150);
    CHECK(ResetDevice(A) == STATUS_DEVICE_HARDWARE_ERROR);
    CHECK((Config16(COMMAND) & 0x40) == 0); /* nothing was changed */
    CHECK(PostReset(A) == STATUS_IO_DEVICE_ERROR);
    CheckRefused(STATUS_REINITIALIZATION_NEEDED);
    Stop();
}

static void TestHung100(void)
{
    TestHungAtStart(&P100);
    CHECK(ResetDevice(A) == STATUS_SUCCESS);
    Advance(2000);
    CHECK(Card.Resets == 1);
    CHECK(PostReset(A) == STATUS_SUCCESS);
    CheckUp(TRUE);
    Stop();
}

/* Answers that come after the driver has given up on them. */
static void LateAnswers(UINT32 Entries)
{
    BOARD board = P150;
    UINT32 answer;
    UINT32 i;

    board.Entries = Entries;
    Start(&board);
    for (i = 0; i < 5 * Entries; i++) { /* a few times around the rings */
        CHECK(Message(0x90 | (i << 8), i, &answer) == STATUS_SUCCESS);
        CHECK(answer == (0x90 | (i << 8)));
        CHECK(LastTook < 200 * 10); /* 200 us; the firmware needs 50 */

        /* One that takes 1.5 s, and another one while it still runs. */
        Card.Board.AnswerUs = 1500000;
        CHECK(Message(0xAA0011, 0, &answer) == STATUS_IO_TIMEOUT);
        CHECK(LastTook >= 1000 * MS && LastTook < 1100 * MS);
        Card.Board.AnswerUs = 50;
        CHECK(Message(0xBB0011, 7, &answer) == STATUS_SUCCESS);
        CHECK(answer == 0xBB0011);
    }

    /*
     * n late answers within one sleep of the driver. They fill the ring,
     * so the firmware stops, with the driver's last message still waiting
     * for it, until the doorbell rings again.
     */
    Card.Board.AnswerUs = Entries * 1000000 + 500000;
    CHECK(Message(0xAB0011, 0, &answer) == STATUS_IO_TIMEOUT);
    Card.Board.AnswerUs = 50;
    for (i = 1; i < Entries; i++) {
        CHECK(Message(0xAB0011 + (i << 8), 0, &answer) == STATUS_IO_TIMEOUT);
    }
    CHECK(Message(0xBC0011, 8, &answer) == STATUS_SUCCESS);
    CHECK(answer == 0xBC0011);

    /* It works on one, the ring is full, and then all answers come. */
    Card.Board.AnswerUs = 10000000;
    for (i = 0; i < Entries + 1; i++) {
        CHECK(Message(0xCC0011 + (i << 8), 0, &answer) == STATUS_IO_TIMEOUT);
    }
    CHECK(Message(0xDD0011, 0, &answer) == STATUS_DEVICE_BUSY);
    Card.Board.AnswerUs = 50;
    Advance(20000);
    CHECK(Message(0xEE0011, 9, &answer) == STATUS_SUCCESS);
    CHECK(answer == 0xEE0011);
    Stop();
}

static void TestLateAnswers4(void) { LateAnswers(4); }
static void TestLateAnswers3(void) { LateAnswers(3); }

static void TestBrokenQueue(void)
{
    UINT32 *q = &Card.Csm[(QUEUE - CSM) / 4];
    UINT32 answer;

    Start(&P150);
    q[5] = (q[5] + 1) % 8; /* a reply that no request asked for */
    q[1] = q[5];
    CHECK(Message(0x90, 0, &answer) == STATUS_DEVICE_PROTOCOL_ERROR);
    q[0] = 1000;           /* not a position in the ring */
    CHECK(Message(0x90, 0, &answer) == STATUS_DEVICE_PROTOCOL_ERROR);
    q[0] = 0xFFFFFFFF;
    CHECK(Message(0x90, 0, &answer) == STATUS_DEVICE_DOES_NOT_EXIST);
    Stop();
}

static void TestPulledOut(void)
{
    TTWIND_LINK_STATUS_OUT link;
    TTWIND_SYSMEM_STATUS_OUT sysmem;
    UINT32 accesses, answer;
    UINT64 va;

    Start(&P150);
    CHECK(MapBar(A, 4, 0, &va) == STATUS_SUCCESS);
    Card.Gone = TRUE;
    accesses = Card.Accesses;
    CHECK(Message(0x90, 0, &answer) == STATUS_DEVICE_DOES_NOT_EXIST);
    CHECK(CardViews == 0); /* an access to it could stop the PC */
    CHECK(Unmap(A, va) == STATUS_DEVICE_REMOVED);
    Open(A);
    CHECK(ArcStatus().LastStatus == (UINT32)STATUS_REINITIALIZATION_NEEDED);
    CHECK(Ioctl(A, IOCTL_TTWIND_SYSMEM_STATUS, NULL, 0, &sysmem,
                sizeof(sysmem)) == STATUS_SUCCESS && !sysmem.IatuValid);
    CHECK(Ioctl(A, IOCTL_TTWIND_LINK_STATUS, NULL, 0, &link, sizeof(link)) ==
          STATUS_DEVICE_DOES_NOT_EXIST);
    CHECK(ResetDevice(A) == STATUS_DEVICE_DOES_NOT_EXIST);
    Stop();
    CHECK(Card.Accesses == accesses);
}

/* Both programs have the card mapped, and then it stops answering. */
static void HangInUse(const BOARD *Board)
{
    UINT64 va;
    UINT32 id;

    Start(Board);
    CHECK(AllocateTlb(A, &id) == STATUS_SUCCESS);
    CHECK(MapTlb(A, id, &va) == STATUS_SUCCESS);
    CHECK(MapBar(B, 4, 0, &va) == STATUS_SUCCESS);
    CHECK(MapSysmem(B, 0, &va) == STATUS_SUCCESS);
    CHECK(CardViews == 2 && HostViews == 1);
    Card.Hung = TRUE;
}

/* What the driver does on a thread of its own when it finds the card hung. */
static void NoticeHang(void)
{
    WdfWaitLockAcquire(Ctx->ArcLock, NULL);
    TtWindCheckCard(Ctx, 2);
    WdfWaitLockRelease(Ctx->ArcLock);
}

/* Nobody has the card any more, and nothing goes to it on its own. */
static void CheckLetGo(void)
{
    TTWIND_DEVICE_INFO_OUT info;
    UINT32 accesses = Card.Accesses;

    CHECK(CardViews == 0 && !Ctx->TlbGateOpen);
    CHECK(Ioctl(B, IOCTL_TTWIND_GET_DEVICE_INFO, NULL, 0, &info,
                sizeof(info)) == STATUS_DEVICE_REMOVED);
    Close(B);
    Open(B);
    CHECK(HostViews == 0);
    CheckRefused(STATUS_REINITIALIZATION_NEEDED);
    CHECK(ArcStatus().LastStatus == (UINT32)STATUS_REINITIALIZATION_NEEDED);
    CHECK(SetPower(A, 0) == STATUS_REINITIALIZATION_NEEDED);
    CHECK(PostReset(A) == STATUS_IO_DEVICE_ERROR);
    Advance(20000);
    CHECK(Card.Accesses == accesses);
}

/* A program notices it and says so: not one access after that. */
static void TestHangReported(void)
{
    UINT32 accesses, reads;

    HangInUse(&P150);
    OpenAs(M, L"\\monitor");
    accesses = Card.Accesses;
    CHECK(ReportHang(M, 0, 0) == STATUS_ACCESS_DENIED);
    CHECK(ReportHang(A, 1, 0) == STATUS_INVALID_PARAMETER);
    CHECK(ReportHang(A, 0, 1) == STATUS_INVALID_PARAMETER);
    CHECK(CardViews == 2);
    CHECK(ReportHang(A, 0, 0) == STATUS_SUCCESS);
    CheckLetGo();
    CHECK(ReportHang(A, 0, 0) == STATUS_SUCCESS); /* once more: nothing new */
    CheckRefused(STATUS_REINITIALIZATION_NEEDED);

    /* It ends, and somebody else opens the card. */
    Close(A);
    Close(B);
    Close(M);
    Advance(10000);
    Open(A);
    CheckRefused(STATUS_REINITIALIZATION_NEEDED);
    CHECK(Card.Accesses == accesses);

    /* The firmware would have to do the reset. It is asked only once. */
    reads = Card.Reads;
    CHECK(ResetDevice(A) == STATUS_DEVICE_HARDWARE_ERROR);
    CHECK(Card.Reads - reads <= 2 && Card.Resets == 0);
    CheckRefused(STATUS_REINITIALIZATION_NEEDED);

    /* A new start of the device brings it back, if the card has recovered. */
    Card.Hung = FALSE;
    Restart();
    Open(A);
    CheckUp(TRUE);
    Stop();
}

/* Only the NOC that the program used is hung: the firmware still answers. */
static void TestHangOtherNoc(void)
{
    HangInUse(&P150);
    Card.Hung = FALSE;
    CHECK(ReportHang(A, 0, 0) == STATUS_SUCCESS);
    CHECK(ResetDevice(A) == STATUS_DEVICE_BUSY); /* B still sees the buffer */
    CheckLetGo();
    CHECK(ResetDevice(A) == STATUS_SUCCESS);
    CHECK(ReportHang(A, 0, 0) == STATUS_SUCCESS); /* in the middle of it */
    Advance(2000);
    CHECK(Card.Resets == 1 && PostReset(A) == STATUS_SUCCESS);
    CheckUp(TRUE);
    Stop();
}

/* A p100 resets itself by its timer, however hung it is. */
static void TestHangReset100(void)
{
    HangInUse(&P100);
    CHECK(ReportHang(A, 0, 0) == STATUS_SUCCESS);
    CheckLetGo();
    CHECK(ResetDevice(A) == STATUS_SUCCESS);
    Advance(2000);
    CHECK(Card.Resets == 1 && PostReset(A) == STATUS_SUCCESS);
    CheckUp(TRUE);
    Stop();
}

/* The driver notices by itself, with each thing that it reads. */
static void TestHangNoticed(void)
{
    static TTWIND_TELEMETRY_LIST_OUT list;
    static TTWIND_TELEMETRY_OUT telemetry;
    TTWIND_TRAFFIC_OUT traffic;
    UINT32 how, reads, answer;

    for (how = 0; how < 5; how++) {
        HangInUse(&P150);
        OpenAs(M, L"\\monitor");
        reads = Card.Reads;
        switch (how) {
        case 0:
            CHECK(Message(0x90, 0, &answer) == STATUS_DEVICE_DOES_NOT_EXIST);
            break;
        case 1:
            CHECK(Ioctl(M, IOCTL_TTWIND_TELEMETRY, NULL, 0, &telemetry,
                        sizeof(telemetry)) != STATUS_SUCCESS);
            break;
        case 2:
            CHECK(Ioctl(M, IOCTL_TTWIND_TELEMETRY_LIST, NULL, 0, &list,
                        sizeof(list)) != STATUS_SUCCESS);
            break;
        case 3:
            CHECK(ArcStatus().LastStatus ==
                  (UINT32)STATUS_DEVICE_DOES_NOT_EXIST);
            break;
        default:
            CHECK(ResetDevice(A) == STATUS_DEVICE_BUSY); /* does not look */
            CHECK(Card.Reads == reads);
            CHECK(Ioctl(M, IOCTL_TTWIND_TRAFFIC, NULL, 0, &traffic,
                        sizeof(traffic)) == STATUS_REINITIALIZATION_NEEDED);
            reads += 12; /* the PCIe tile's own registers */
            break;
        }
        CHECK(Card.Reads - reads <= 2);
        Open(A);
        CheckLetGo();
        Close(M);
        Card.Hung = FALSE;
        Stop();
    }
}

/* Nobody says anything, as on 2026-12-28: the next program must not get it. */
static void TestHangUnreported(void)
{
    UINT32 reads, id;

    /* It opens the card right away... */
    HangInUse(&P150);
    Close(A);
    Close(B);
    reads = Card.Reads;
    Open(A);
    CHECK(Card.Reads - reads == 2);
    CheckRefused(STATUS_REINITIALIZATION_NEEDED);
    Card.Hung = FALSE;
    Stop();

    /* ... or after the driver has tried to put the card to rest. */
    HangInUse(&P150);
    Close(A);
    Close(B);
    reads = Card.Reads;
    Advance(6000);
    CHECK(Card.Reads - reads == 2);
    Open(A);
    CheckRefused(STATUS_REINITIALIZATION_NEEDED);
    CHECK(Card.Reads - reads == 2);
    Card.Hung = FALSE;
    Stop();

    /* A single wrong answer is no reason, and a healthy card costs one read. */
    Start(&P150);
    Close(A);
    Close(B);
    reads = Card.Reads;
    Open(A);
    CHECK(Card.Reads - reads == 1);
    Open(B);
    CHECK(Card.Reads - reads == 1); /* not for the second one */
    CHECK(AllocateTlb(A, &id) == STATUS_SUCCESS);
    Stop();
}

/*
 * One program is just mapping the card when the driver finds it hung because
 * of another one: no view may be left over.
 */
static void TestHangWhileMapping(void)
{
    NTSTATUS status;
    UINT64 va;
    UINT32 i;

    for (i = 0; i < 4; i++) {
        Start(&P150);
        Card.Hung = TRUE;
        Meanwhile = NoticeHang;
        MeanwhileAfter = i % 2; /* before the work, or in its middle */
        status = i < 2 ? MapBar(B, 0, 0, &va) : MapSysmem(B, 0, &va);
        CHECK(status == (i == 2 ? STATUS_DEVICE_NOT_READY
                                : STATUS_DEVICE_REMOVED));
        CHECK(Meanwhile == NULL && CardViews == 0 && HostViews == 0);
        Open(A);
        CheckLetGo();
        Card.Hung = FALSE;
        Stop();
    }
}

/* The sleep of the PC takes the card's power, and that brings it back. */
static void TestHangThenSleep(void)
{
    HangInUse(&P150);
    CHECK(ReportHang(A, 0, 0) == STATUS_SUCCESS);
    PowerDown();
    Advance(3600000);
    ChipReset();
    ConfigByWindows();
    Card.Hung = FALSE;
    Card.PowerOnAt = Card.Now;
    PowerUp(FALSE);
    Reopen();
    CheckUp(TRUE);
    Stop();
}

static void TestSleep(void)
{
    struct SIM_REQUEST late = { IOCTL_TTWIND_CONFIGURE_TLB, A };
    UINT64 bar, window, host;
    UINT32 accesses, id, again;

    Start(&P150);
    CHECK(AllocateTlb(A, &id) == STATUS_SUCCESS);
    CHECK(ConfigureTlb(A, id, 0) == STATUS_SUCCESS);
    CHECK(MapTlb(A, id, &window) == STATUS_SUCCESS);
    CHECK(MapBar(B, 4, 0, &bar) == STATUS_SUCCESS);
    CHECK(MapSysmem(B, 0, &host) == STATUS_SUCCESS);
    PowerDown();
    CHECK(HostViews == 1); /* the PC's own memory is still there */

    /* It had this window, but now the card has no power. */
    accesses = Card.Accesses;
    ((TTWIND_CONFIGURE_TLB_IN *)late.Buffer)->TlbId = id;
    late.InLength = sizeof(TTWIND_CONFIGURE_TLB_IN);
    InCallerContext(Device, &late);
    CHECK(!late.Completed && Card.Accesses == accesses);
    Advance(3600000);

    /* The card starts from nothing, and this time it needs 2 s. */
    ChipReset();
    ConfigByWindows();
    Card.PowerOnAt = Card.Now;
    Card.Board.QueueAtMs = Card.Board.ReadyAtMs = 2000;
    PowerUp(FALSE);
    CHECK(late.Completed == 1 && late.Status == STATUS_DEVICE_REMOVED);
    Reopen();
    CheckRefused(STATUS_DEVICE_NOT_READY);
    Advance(2000);
    CheckUp(TRUE);

    /* The same window again, and nothing is left of what was in it. */
    CHECK(AllocateTlb(A, &again) == STATUS_SUCCESS && again == id);
    CHECK(ConfigureTlb(A, id, 0) == STATUS_SUCCESS);
    CHECK(Card.Tlb[STRIDED + id] == 0);
    CHECK(MapTlb(A, id, &window) == STATUS_SUCCESS);

    Restart();
    Reopen();
    CheckUp(TRUE);
    Stop();
}

static void TestBars(void)
{
    static const struct { UINT64 Phys, Size; } bars[6] = {
        { BAR0_PHYS, BAR0_SIZE }, { 0 }, { BAR2_PHYS, BAR2_SIZE }, { 0 },
        { BAR4_PHYS, BAR4_SIZE }, { 0 },
    };
    BOARD board = P150;
    TTWIND_DEVICE_INFO_OUT info;
    UINT64 va;
    UINT32 i;

    for (board.OtherOrder = 0; board.OtherOrder < 2; board.OtherOrder++) {
        Start(&board);
        CHECK(Ioctl(B, IOCTL_TTWIND_GET_DEVICE_INFO, NULL, 0, &info,
                    sizeof(info)) == STATUS_SUCCESS);
        CHECK(info.VendorId == 0x1E52 && info.DeviceId == 0xB140);
        CHECK(info.SubsystemId == 0x40 && info.BarCount == 3);
        for (i = 0; i < 6; i++) {
            CHECK(info.Bars[i].Phys == bars[i].Phys);
            CHECK(info.Bars[i].Size == bars[i].Size);
            if (bars[i].Size != 0) {
                CHECK(MapBar(A, i, 0x20000, &va) == STATUS_SUCCESS);
                CHECK(LastUserPhys == bars[i].Phys + 0x20000);
                CHECK(LastUserCache == MmWriteCombined);
                CHECK(Unmap(B, va) == STATUS_NOT_FOUND);
                CHECK(Unmap(A, va) == STATUS_SUCCESS);
            } else {
                CHECK(MapBar(A, i, 0, &va) == STATUS_INVALID_PARAMETER);
            }
        }
        CHECK(MapBar(A, 6, 0, &va) == STATUS_INVALID_PARAMETER);
        CHECK(MapBar(A, 2, BAR2_SIZE - 0x1000, &va) == STATUS_INVALID_PARAMETER);

        CHECK(MapSysmem(A, 0x12000, &va) == STATUS_SUCCESS);
        if (Iommu.On) {
            CHECK(LastUserPhys == HostPhys + 0x12000);
        } else {
            CHECK(LastUserPhys == HostPhys + 0x10000 && (va & 0xFFFF) == 0x2000);
        }
        CHECK(LastUserCache == MmCached);
        CHECK(MapBar(B, 4, 0, &va) == STATUS_SUCCESS);
        Close(B); /* takes its own view along, and no other */
        CHECK(CardViews == 0 && HostViews == 1);
        Open(B); /* the view of A is left for Stop to take away */
        Stop();
    }
}

static void TestWindows(void)
{
    TTWIND_CONFIGURE_TLB_IN in = { 0 };
    const UINT32 *r;
    UINT32 id, other, i, reads, writes, strided;

    Start(&P150);
    CHECK(AllocateTlb(A, &id) == STATUS_SUCCESS && id < 32);
    CHECK(AllocateTlb(B, &other) == STATUS_SUCCESS && other != id);

    /* 1 GiB into GDDR: straight to the card, no queue, no reads. */
    r = &Card.Tlb[id * 3];
    reads = Card.Reads;
    writes = Card.TlbWrites;
    strided = Card.StridedWrites;
    CHECK(ConfigureTlb(A, id, 0x40000000) == STATUS_SUCCESS && !LastQueued);
    CHECK(r[0] == 0x200 && r[1] == ((17u << 11) | (12u << 17)));
    CHECK(r[2] == 2u << 6);
    CHECK(Card.Tlb[STRIDED + id] == 0);
    CHECK(Card.StridedWrites == strided + 1 && Card.TlbWrites == writes + 4);
    CHECK(ConfigureTlb(A, id, 0x40200000) == STATUS_SUCCESS && !LastQueued);
    CHECK(r[0] == 0x201);
    CHECK(Card.StridedWrites == strided + 1 && Card.TlbWrites == writes + 7);
    CHECK(Card.Reads == reads);

    /* Multicast to a rectangle on NOC 1, strictly ordered. */
    in.TlbId = id;
    in.Config.Addr = 0x7FFFFFFFFFFull << 21;
    in.Config.XStart = 1;
    in.Config.YStart = 10;
    in.Config.XEnd = 16;
    in.Config.YEnd = 11;
    in.Config.Noc = 1;
    in.Config.Mcast = 1;
    in.Config.Ordering = 1;
    CHECK(Ioctl(A, IOCTL_TTWIND_CONFIGURE_TLB, &in, sizeof(in), NULL, 0) ==
          STATUS_SUCCESS);
    CHECK(r[0] == 0xFFFFFFFF);
    CHECK(r[1] == (0x7FFu | (16u << 11) | (11u << 17) | (1u << 23) | (2u << 29)));
    CHECK(r[2] == ((10u >> 3) | (1u << 3) | (1u << 5) | (1u << 6)));

    /* What would stop the card is replaced, not refused. */
    in.Config.Ordering = TTWIND_NOC_ORDERING_POSTED_STRICT;
    in.Config.Linked = 1;
    in.Config.StaticVc = 1;
    CHECK(Ioctl(A, IOCTL_TTWIND_CONFIGURE_TLB, &in, sizeof(in), NULL, 0) ==
          STATUS_SUCCESS && !LastQueued);
    CHECK(r[2] == ((10u >> 3) | (1u << 3) | (1u << 5) | (1u << 6) |
                   (1u << 9) | (2u << 12)));

    /* POSTED_STRICT is fine for one tile. A static channel is used only for
     * a known direction, and reads get another one than writes. */
    in.Config.Mcast = 0;
    in.Config.XStart = in.Config.YStart = 0;
    for (i = TTWIND_TLB_BOTH; i <= TTWIND_TLB_READ; i++) {
        static const UINT32 channel[] = { 0, 1u << 9, (1u << 9) | (1u << 11) };

        in.Config.Direction = (UCHAR)i;
        CHECK(Ioctl(A, IOCTL_TTWIND_CONFIGURE_TLB, &in, sizeof(in), NULL, 0) ==
              STATUS_SUCCESS && !LastQueued);
        CHECK(r[2] == ((1u << 3) | (3u << 6) | channel[i]));
    }

    /* What is wrong takes the long way and gets its error there. */
    writes = Card.TlbWrites;
    CHECK(ConfigureTlb(B, id, 0) == STATUS_ACCESS_DENIED && LastQueued);
    CHECK(ConfigureTlb(A, id, 0x1000) == STATUS_INVALID_PARAMETER);
    CHECK(ConfigureTlb(A, 201, 0) == STATUS_ACCESS_DENIED);
    CHECK(ConfigureTlb(A, 202, 0) == STATUS_INVALID_PARAMETER);
    CHECK(ConfigureTlb(A, 0xFFFFFFFF, 0) == STATUS_INVALID_PARAMETER);
    in.Config.Direction = 3;
    CHECK(Ioctl(A, IOCTL_TTWIND_CONFIGURE_TLB, &in, sizeof(in), NULL, 0) ==
          STATUS_INVALID_PARAMETER);
    in.Config.Direction = 0;
    in.Config.XEnd = 64;
    CHECK(Ioctl(A, IOCTL_TTWIND_CONFIGURE_TLB, &in, sizeof(in), NULL, 0) ==
          STATUS_INVALID_PARAMETER);
    CHECK(Ioctl(A, IOCTL_TTWIND_CONFIGURE_TLB, &in, 8, NULL, 0) ==
          STATUS_BUFFER_TOO_SMALL);
    CHECK(Card.TlbWrites == writes);

    /* A new owner gets a clean strided register again. */
    CHECK(FreeTlb(A, id) == STATUS_SUCCESS);
    CHECK(ConfigureTlb(A, id, 0) == STATUS_ACCESS_DENIED);
    Card.Tlb[STRIDED + id] = 0x1234;
    CHECK(AllocateTlb(B, &i) == STATUS_SUCCESS && i == id);
    CHECK(ConfigureTlb(B, id, 0) == STATUS_SUCCESS && !LastQueued);
    CHECK(Card.Tlb[STRIDED + id] == 0);

    /* 202 windows, of which the last one is the driver's own. */
    for (i = 2; i < 201; i++) {
        CHECK(AllocateTlb(A, &id) == STATUS_SUCCESS && id < 201);
    }
    CHECK(!NT_SUCCESS(AllocateTlb(A, &id)));
    Close(A);
    CHECK(AllocateTlb(B, &id) == STATUS_SUCCESS);
    CHECK(ConfigureTlb(B, other, 0) == STATUS_SUCCESS);
    Stop();
}

/* A reset, up to the point where the card is back on the bus. */
static void ResetUntilBack(const BOARD *Board)
{
    UINT32 id;
    UINT64 va;

    Start(Board);
    CHECK(AllocateTlb(B, &id) == STATUS_SUCCESS);
    CHECK(MapBar(B, 4, 0, &va) == STATUS_SUCCESS);
    CHECK(ResetDevice(A) == STATUS_DEVICE_BUSY);
    CHECK(Unmap(B, va) == STATUS_SUCCESS);

    CHECK(ResetDevice(A) == STATUS_SUCCESS);
    CHECK(LastTook < 5 * MS);
    Card.Board.QueueAtMs = 3000; /* what the next start will take */
    Card.Board.ReadyAtMs = 8000;
    CHECK(Card.Messages[Card.MessageCount - 1] ==
          (Board->X == P150_X ? 0x56u : 0x7FFE0F21u));
    CHECK(PostReset(A) == STATUS_DEVICE_BUSY); /* has not happened yet */
    CHECK(ConfigureTlb(B, id, 0) == STATUS_DEVICE_REMOVED);
    Advance(200);
    CHECK(OffBus());
    CHECK(PostReset(A) == STATUS_DEVICE_DOES_NOT_EXIST);
    CheckRefused(STATUS_REINITIALIZATION_NEEDED);
    Advance(400);
    CHECK(!OffBus() && Card.Resets == 1);
    CheckRefused(STATUS_REINITIALIZATION_NEEDED);
}

static void ResetAndBack(const BOARD *Board)
{
    UINT32 id;

    ResetUntilBack(Board);
    CHECK(PostReset(A) == STATUS_SUCCESS);
    CHECK(LastTook > 7000 * MS && LastTook < 9000 * MS);
    CHECK(PostReset(A) == STATUS_SUCCESS); /* once more does no harm */
    CHECK(LastTook < MS);
    CHECK(AllocateTlb(B, &id) == STATUS_DEVICE_REMOVED); /* opened before */
    Open(B);
    CheckUp(TRUE);
    Stop();
}

static void TestReset150(void) { ResetAndBack(&P150); }
static void TestReset100(void) { ResetAndBack(&P100); }

/* A reset would take the other chip of the board along. */
static void TestReset300(void)
{
    const BOARD *boards[] = { &P300_L, &P300_R };
    UINT32 i, count, timer;

    for (i = 0; i < 2; i++) {
        Start(boards[i]);
        count = Card.MessageCount;
        timer = Card.TimerTarget;
        CHECK(ResetDevice(A) == STATUS_NOT_SUPPORTED);
        Advance(3000);
        CHECK(Card.Resets == 0 && Card.TimerTarget == timer && Card.MessageCount == count);
        CHECK(SetPower(B, TTWIND_POWER_DEFAULT) == STATUS_SUCCESS); /* still at work */
        Stop();
    }
}

static void TestResetEarly(void)
{
    BOARD board = P100;

    board.QueueAtMs = board.ReadyAtMs = 30000;
    Start(&board);
    CheckRefused(STATUS_DEVICE_NOT_READY);
    CHECK(ResetDevice(A) == STATUS_SUCCESS);
    CHECK(!Timer.Armed); /* only POST_RESET waits now */
    Advance(2000);
    CHECK(PostReset(A) == STATUS_SUCCESS);
    CHECK(LastTook > 28000 * MS && LastTook < 30000 * MS);
    CheckUp(TRUE);
    Stop();
}

static void TestResetNoAnswer(void)
{
    UINT32 id;

    Start(&P150);
    CHECK(AllocateTlb(B, &id) == STATUS_SUCCESS);
    Card.Board.AnswerUs = 8000000;
    CHECK(ResetDevice(A) == STATUS_DEVICE_HARDWARE_ERROR);
    CHECK((Config16(COMMAND) & 0x40) == 0 && Card.ResetAt == 0);
    CHECK(ConfigureTlb(B, id, 0) == STATUS_SUCCESS); /* nothing has changed */
    CHECK(QuerySysmem().TotalSize == HOST_SIZE);
    Card.Board.AnswerUs = 50;
    Advance(10000);
    CHECK(ResetDevice(A) == STATUS_SUCCESS);
    Advance(2000);
    CHECK(PostReset(A) == STATUS_SUCCESS);
    Open(B);
    CheckUp(TRUE);
    Stop();
}

static void TestResetCanceled(void)
{
    ResetUntilBack(&P150);
    Open(B);
    CancelNextAfter = 1000;
    CHECK(PostReset(A) == STATUS_CANCELLED);
    CHECK(LastTook < 1500 * MS && Timer.Armed);
    CheckRefused(STATUS_DEVICE_NOT_READY);
    CHECK(PostReset(A) == STATUS_DEVICE_NOT_READY);
    Advance(8000); /* the driver goes on by itself */
    CHECK(PostReset(A) == STATUS_SUCCESS);
    CheckUp(TRUE);
    Stop();
}

static void TestResetThenSleep(void)
{
    ResetUntilBack(&P150);
    Open(B);
    Meanwhile = Suspend;
    MeanwhileAfter = 0;
    CHECK(PostReset(A) == STATUS_DEVICE_NOT_READY);
    CHECK(LastTook < 2000 * MS);
    PowerOff();
    Advance(1000);
    ChipReset();
    ConfigByWindows();
    Card.PowerOnAt = Card.Now;
    PowerUp(FALSE);
    Reopen();
    CheckRefused(STATUS_DEVICE_NOT_READY);
    Advance(9000);
    CheckUp(TRUE);
    Stop();
}

static void TestResetHangs(void)
{
    ResetUntilBack(&P100);
    Card.Hung = TRUE;
    CHECK(PostReset(A) == STATUS_IO_DEVICE_ERROR);
    CheckRefused(STATUS_REINITIALIZATION_NEEDED);
    Card.Hung = FALSE;
    CHECK(PostReset(A) == STATUS_SUCCESS);
    Open(B);
    CheckUp(TRUE);
    Stop();
}

/* The card still has its window to the old buffer when it starts again. */
static void TestResetNeverComes(void)
{
    Start(&P100);
    Card.IgnoresReset = TRUE;
    CHECK(ResetDevice(A) == STATUS_SUCCESS);
    Advance(2000);
    CHECK(PostReset(A) == STATUS_DEVICE_BUSY);
    CheckRefused(STATUS_REINITIALIZATION_NEEDED);
    Restart();
    Reopen();
    CheckUp(TRUE);
    Stop();
}

/* The driver's own test shows that the card does not reach the buffer. */
static void TestBadWindow(void)
{
    BOARD board = P150;
    UINT32 answer;

    board.BadWindow = TRUE;
    Start(&board);
    CHECK(QuerySysmem().TotalSize == 0 && (Config16(COMMAND) & 4) == 0);
    CHECK(Message(0x90, 0, &answer) == STATUS_SUCCESS); /* the rest works */
    Stop();
}

/* One thread closes a handle while a request of another one is at work. */
static void TestClosedMeanwhile(void)
{
    NTSTATUS status = STATUS_SUCCESS;
    UINT32 id = 0, closed = 0, i;
    UINT64 va;

    Start(&P150);
    for (i = 0; i < 8; i++) {
        if (i / 2 == 1) {
            CHECK(AllocateTlb(A, &id) == STATUS_SUCCESS);
        }
        Meanwhile = CloseA;
        MeanwhileAfter = i % 2; /* before the work, or in its middle */
        switch (i / 2) {
        case 0: status = AllocateTlb(A, &id);      break;
        case 1: status = MapTlb(A, id, &va);       break;
        case 2: status = MapBar(A, 4, 0, &va);     break;
        case 3: status = MapSysmem(A, 0, &va);     break;
        }
        if (Meanwhile == NULL) {
            CHECK(!NT_SUCCESS(status));
            closed++;
        } else {
            Meanwhile = NULL;
            Close(A);
        }
        CHECK(CardViews == 0 && HostViews == 0 && PoolBlocks == 0);
        if (((TTWIND_FILE_CONTEXT *)A)->Listed) {
            FileConfig.EvtFileClose(A);
        }
        Open(A);
    }
    CHECK(closed == 7); /* ALLOCATE_TLB has no middle */
    for (i = 0; i < 201; i++) {
        CHECK(AllocateTlb(B, &id) == STATUS_SUCCESS);
    }
    Stop();
}

/* The card rests while nobody needs it, and is awake before anybody can. */
static void TestRest(void)
{
    UINT32 answer, count, id;

    /* Nobody opens it after the start. */
    Install(&P150);
    CHECK(NT_SUCCESS(Pnp.EvtDevicePrepareHardware(Device, &Raw, &Translated)));
    PowerUp(TRUE);
    CHECK(Card.Power == 0x7FFE && Rest.Armed);
    Advance(4900);
    CHECK(Card.Power == 0x7FFE);
    Advance(200);
    CHECK(Card.Power == 0);

    /* Awake as soon as the open returns, for as long as one is open. */
    Open(A);
    CHECK(Card.Power == 0x7FFE);
    CheckUpAgain();
    Open(B);
    CHECK(Message(0x52, 0, &answer) == STATUS_SUCCESS && Card.Busy);
    Close(A);
    Advance(60000);
    CHECK(Card.Power == 0x7FFE && Card.Busy && !Rest.Armed);

    /* B is killed: it never said that it is done. */
    Close(B);
    Advance(4000);
    CHECK(Card.Power == 0x7FFE && Card.Busy);
    count = Card.MessageCount;
    Open(A); /* back in time, so the firmware hears nothing of it */
    Advance(3000);
    CHECK(Card.MessageCount == count && Card.Power == 0x7FFE);
    Close(A);
    Advance(4900);
    CHECK(Card.Power == 0x7FFE); /* five seconds from the last close */
    Advance(200);
    CHECK(Card.Power == 0 && !Card.Busy);
    CHECK(Card.Messages[Card.MessageCount - 2] == 0x54);
    CHECK(Card.Messages[Card.MessageCount - 1] == 0x00000F21);

    /* A sleep of the PC, and the card is up again after it. */
    PowerDown();
    ChipReset();
    ConfigByWindows();
    Card.PowerOnAt = Card.Now;
    PowerUp(FALSE);
    CHECK(Card.Power == 0x7FFE);
    Advance(6000);
    CHECK(Card.Power == 0);
    Open(A);
    CHECK(AllocateTlb(A, &id) == STATUS_SUCCESS);

    /* A handle from before a reset does not keep the card awake. */
    Open(B);
    CHECK(ResetDevice(B) == STATUS_SUCCESS);
    Advance(2000);
    CHECK(PostReset(B) == STATUS_SUCCESS && Card.Power == 0x7FFE);
    Close(B);
    Advance(6000);
    CHECK(Card.Power == 0);
    CHECK(Card.CoreWrites == 0); /* this firmware does that by itself */
    Stop();
}

static void TestPowerRequests(void)
{
    TTWIND_SET_POWER_STATE_IN bad = { 2, 1 };
    UINT32 answer, count;

    Start(&P150);
    CHECK(SetPower(A, 0x8000) == STATUS_INVALID_PARAMETER);
    CHECK(Ioctl(A, IOCTL_TTWIND_SET_POWER_STATE, &bad, sizeof(bad), NULL, 0) ==
          STATUS_INVALID_PARAMETER);
    count = Card.MessageCount;
    CHECK(SetPower(A, 0) == STATUS_SUCCESS);
    CHECK(Card.MessageCount == count); /* B needs it all */
    CHECK(SetPower(B, TTWIND_POWER_TENSIX_ENABLE) == STATUS_SUCCESS);
    CHECK(Card.Power == 4);
    CHECK(SetPower(A, TTWIND_POWER_MRISC_PHY_WAKEUP) == STATUS_SUCCESS);
    CHECK(Card.Power == 6);
    CHECK(SetPower(A, 0) == STATUS_SUCCESS && Card.Power == 4);
    CHECK(SetPower(B, 0) == STATUS_SUCCESS && Card.Power == 4);
    Advance(5100);
    CHECK(Card.Power == 0);
    CHECK(Message(0x90, 0, &answer) == STATUS_SUCCESS); /* both still open */

    /* A power message that a program sends by itself. */
    CHECK(Message(0x7FFF0F21, 0, &answer) == STATUS_SUCCESS);
    CHECK(Card.Power == 0x7FFF);
    CHECK(SetPower(A, 0) == STATUS_SUCCESS);
    Advance(5100);
    CHECK(Card.Power == 0);
    Stop();
}

/* It does not wake up: nothing may reach a tile then. */
static void TestDoesNotWake(void)
{
    UINT32 id;

    Start(&P150);
    Close(A);
    Close(B);
    Advance(6000);
    CHECK(Card.Power == 0);
    Card.Board.AnswerUs = 8000000;
    Open(A);
    CheckRefused(STATUS_DEVICE_NOT_READY);
    CHECK(ArcStatus().Stage == TTWIND_ARC_STAGE_QUEUE_OK);
    Card.Board.AnswerUs = 50;
    Advance(10000);
    CheckRefused(STATUS_DEVICE_NOT_READY);
    Open(B); /* a second try */
    CHECK(Card.Power == 0x7FFE);
    CHECK(AllocateTlb(A, &id) == STATUS_SUCCESS);
    CHECK(ConfigureTlb(A, id, 0) == STATUS_SUCCESS && !LastQueued);

    /* The same for a program that has it open all the time. */
    CHECK(SetPower(A, 0) == STATUS_SUCCESS);
    CHECK(SetPower(B, 0) == STATUS_SUCCESS);
    Advance(6000);
    CHECK(Card.Power == 0);
    CHECK(ConfigureTlb(A, id, 0) == STATUS_SUCCESS && !LastQueued);
    Card.Board.AnswerUs = 8000000;
    CHECK(!NT_SUCCESS(SetPower(A, TTWIND_POWER_DEFAULT)));
    CHECK(ConfigureTlb(A, id, 0) == STATUS_DEVICE_NOT_READY);
    Card.Board.AnswerUs = 50;
    Advance(10000);
    Open(B);
    CHECK(ConfigureTlb(A, id, 0) == STATUS_SUCCESS && !LastQueued);
    Stop();
}

/*
 * Firmware 18.10 has no power message, but it keeps the clock up as well.
 * The driver switches the cores off by itself.
 */
static void RestOlderFirmware(const BOARD *Board, BOOLEAN Knows0x21)
{
    UINT32 cores = 140 - 10 * Board->LostColumns;
    UINT32 answer, id;

    Install(Board);
    Card.OldFirmware = !Knows0x21;
    Card.Firmware1812 = Knows0x21;
    ChipReset();
    ConfigByWindows();
    CHECK(NT_SUCCESS(Pnp.EvtDevicePrepareHardware(Device, &Raw, &Translated)));
    PowerUp(TRUE);
    Open(A);
    CheckUpAgain();
    CHECK(Message(0x52, 0, &answer) == STATUS_SUCCESS && Card.Busy);
    Close(A);
    Advance(4900);
    CHECK(CoresRunning() == cores && Card.CoreWrites == 0);
    Advance(1100);
    CHECK(!Card.Busy && CoresRunning() == 0);
    Open(A);
    CHECK(CoresRunning() == cores);
    CheckUpAgain();
    CHECK(Message(0x90, 0, &answer) == STATUS_SUCCESS);

    /* A killed program leaves its last core at work: that must go on. */
    Card.Cores[cores / 10 - 1][9].Reset = 0;
    Close(A);
    id = Card.CoreWrites;
    Advance(60000);
    CHECK(CoresRunning() == cores && Card.CoreWrites == id);
    Open(A);
    CheckUpAgain();
    Card.Cores[cores / 10 - 1][9].Reset = 0x47800;
    Close(A);
    Advance(6000);
    CHECK(CoresRunning() == 0);
    Open(A);

    /* A program that needs nothing for a while and then everything. */
    CHECK(SetPower(A, 0) == STATUS_SUCCESS);
    Advance(6000);
    CHECK(CoresRunning() == 0);
    CHECK(Message(0x90, 0, &answer) == STATUS_SUCCESS);
    CHECK(CoresRunning() == 0);
    CHECK(SetPower(A, TTWIND_POWER_DEFAULT) == STATUS_SUCCESS);
    CHECK(CoresRunning() == cores);
    CHECK(AllocateTlb(A, &id) == STATUS_SUCCESS);

    /* The driver leaves the cores running, also from a rest. */
    Close(A);
    Advance(6000);
    CHECK(CoresRunning() == 0);
    Restart();
    CHECK(CoresRunning() == cores);
    Advance(6000);
    CHECK(CoresRunning() == 0);
    Open(A);
    CHECK(CoresRunning() == cores);

    if (Board->X == P150_X) { /* a reset in the middle of a rest */
        CHECK(SetPower(A, 0) == STATUS_SUCCESS);
        Advance(6000);
        CHECK(CoresRunning() == 0);
        CHECK(ResetDevice(A) == STATUS_SUCCESS);
        Advance(2000);
        id = Card.CoreWrites;
        CHECK(PostReset(A) == STATUS_SUCCESS);
        CHECK(CoresRunning() == cores && Card.CoreWrites == id);
        Advance(6000);
        CHECK(CoresRunning() == 0); /* A is from before the reset */
        Open(A);
    }
    Stop();
}

static void RestOldFirmware(const BOARD *Board)
{
    RestOlderFirmware(Board, FALSE);
}

static void TestRestFirmware1812(void) { RestOlderFirmware(&P150, TRUE); }

/* Firmware that does not tell its version: the driver leaves the cores. */
static void TestRestNoVersion(void)
{
    Install(&P150);
    Card.NoVersion = TRUE;
    Card.Firmware1812 = TRUE;
    ChipReset();
    ConfigByWindows();
    CHECK(NT_SUCCESS(Pnp.EvtDevicePrepareHardware(Device, &Raw, &Translated)));
    PowerUp(TRUE);
    Advance(6000);
    CHECK(Card.Power == 0 && Card.CoreWrites == 0);
    Stop();
}

/* GDDR that takes its time to wake up: firmware 19.18 allows it 6 s. */
static void TestSlowWake(void)
{
    UINT32 id;

    Start(&P150);
    Close(A);
    Close(B);
    Advance(6000);
    CHECK(Card.Power == 0);
    Card.Board.AnswerUs = 6100000;
    Open(A);
    Card.Board.AnswerUs = 50;
    CHECK(Card.Power == 0x7FFE);
    CHECK(AllocateTlb(A, &id) == STATUS_SUCCESS);
    Stop();
}

static void TestRestOldFirmware150(void) { RestOldFirmware(&P150); }
static void TestRestOldFirmware100(void) { RestOldFirmware(&P100); }
static void TestRest120Cores(void) { RestOldFirmware(&P150_120); }
static void TestRest130Cores(void) { RestOldFirmware(&P150_130); }

/* Anything unexpected about the cores: they are left alone. */
static void TestCoresLeftAlone(void)
{
    UINT32 i;

    for (i = 0; i < 4; i++) {
        BOARD board = P150;

        board.NoTranslate = i == 0;
        board.Telemetry = i == 1 ? 0x20000 : 0;
        Install(&board);
        Card.OldFirmware = TRUE;
        CHECK(NT_SUCCESS(Pnp.EvtDevicePrepareHardware(Device, &Raw,
                                                      &Translated)));
        PowerUp(TRUE);
        if (i == 2) {
            Card.Csm[(TELEMETRY - CSM) / 4 + 3] = 0x00070024;
        } else if (i == 3) {
            Card.Csm[(TELEMETRY_AT - CSM) / 4 + 7] = 0x7FFF;
        }
        Advance(6000);
        CHECK(Card.CoreWrites == 0 && CoresRunning() == 140);
        Open(A);
        CheckUpAgain();
        Stop();
    }
}

/* One core does not get its clock back: nothing may reach the cores. */
static void TestCoreStaysOff(void)
{
    UINT32 id;

    Install(&P150);
    Card.OldFirmware = TRUE;
    CHECK(NT_SUCCESS(Pnp.EvtDevicePrepareHardware(Device, &Raw, &Translated)));
    PowerUp(TRUE);
    Advance(6000);
    CHECK(CoresRunning() == 0);
    Card.CoreStuck = TRUE;
    Open(A);
    CheckRefused(STATUS_DEVICE_NOT_READY);
    Card.CoreStuck = FALSE;
    Open(B); /* a second try */
    CHECK(CoresRunning() == 140);
    CHECK(AllocateTlb(A, &id) == STATUS_SUCCESS);
    Stop();
}

static void TestResetByMessage(void)
{
    UINT32 answer, count;

    Start(&P150);
    count = Card.MessageCount;
    CHECK(Message(0x56, 3, &answer) == STATUS_NOT_SUPPORTED);
    CHECK(Message(0x12340056, 3, &answer) == STATUS_NOT_SUPPORTED);
    CHECK(Card.MessageCount == count && Card.ResetAt == 0);
    CheckUp(TRUE);
    Stop();
}

static void TestReports(void)
{
    BOARD board = P150;
    TTWIND_LINK_STATUS_OUT link;
    TTWIND_SYSMEM_STATUS_OUT sysmem;

    board.CableFault = TRUE;
    Start(&board);
    CHECK(ArcStatus().ErrorStatus == TTWIND_ARC_ERROR_CABLE_FAULT);
    CHECK(Ioctl(A, IOCTL_TTWIND_LINK_STATUS, NULL, 0, &link, sizeof(link)) ==
          STATUS_SUCCESS);
    CHECK(link.LinkCapabilities == 0x00400105 && link.LinkStatus == 0x1044);
    CHECK(link.DeviceCapabilities == 0x10008FE3 && link.DeviceControl == 0x515F);
    CHECK(link.CapabilityOffset == PCIE_CAP && link.Command == 6);
    CHECK(Ioctl(A, IOCTL_TTWIND_SYSMEM_STATUS, NULL, 0, &sysmem,
                sizeof(sysmem)) == STATUS_SUCCESS);
    CHECK(sysmem.Stage == TTWIND_SYSMEM_STAGE_VERIFIED && sysmem.IatuValid);
    CHECK(sysmem.Iatu[2] == (HostTarget() & 0xFFFFFFFF));
    CHECK(sysmem.Iatu[3] == HostTarget() >> 32);
    CHECK(Ioctl(A, 0x12345678, NULL, 0, NULL, 0) != STATUS_SUCCESS);
    Stop();
}

static NTSTATUS Telemetry(WDFFILEOBJECT File, TTWIND_TELEMETRY_OUT *Out)
{
    return Ioctl(File, IOCTL_TTWIND_TELEMETRY, NULL, 0, Out, sizeof(*Out));
}

/* A monitor stays open all day, and the card does not notice. */
static void TestMonitor(void)
{
    TTWIND_TELEMETRY_OUT t;
    TTWIND_DEVICE_INFO_OUT info;
    TTWIND_LINK_STATUS_OUT link;
    UINT32 answer, count, id, version;
    UINT64 va;

    Start(&P150);
    CHECK(Telemetry(A, &t) == STATUS_SUCCESS);
    CHECK(t.Flags == 0 && t.ProcessCount == 2);
    CHECK(t.ProcessIds[0] == 1001 && t.ProcessIds[1] == 1002);
    CHECK(t.Valid == (1ull << 1 | 1ull << 28 | 1ull << 34 | 1ull << 35));
    CHECK(t.Values[34] == 0x3FFF && t.Values[33] == 0);
    Open(M); /* the same program as B, a second time */
    CHECK(Telemetry(A, &t) == STATUS_SUCCESS && t.ProcessCount == 2);
    Close(M);
    Close(A);
    Close(B);
    Advance(6000);
    CHECK(Card.Power == 0);

    count = Card.MessageCount;
    OpenAs(M, L"\\Monitor");
    CHECK(Telemetry(M, &t) == STATUS_SUCCESS);
    CHECK(t.Flags == TTWIND_TELEMETRY_AT_REST && t.ProcessCount == 0);
    CHECK(t.Values[34] == 0x3FFF);
    CHECK(Ioctl(M, IOCTL_TTWIND_GET_DEVICE_INFO, NULL, 0, &info,
                sizeof(info)) == STATUS_SUCCESS && info.SubsystemId == 0x40);
    CHECK(Ioctl(M, IOCTL_TTWIND_LINK_STATUS, NULL, 0, &link, sizeof(link)) ==
          STATUS_SUCCESS);
    Advance(60000);
    CHECK(Card.Power == 0 && Card.MessageCount == count);

    /* It cannot do anything to the card, and does not wake it by trying. */
    CHECK(SetPower(M, TTWIND_POWER_DEFAULT) == STATUS_ACCESS_DENIED);
    CHECK(AllocateTlb(M, &id) == STATUS_ACCESS_DENIED);
    CHECK(ConfigureTlb(M, 0, 0) == STATUS_ACCESS_DENIED);
    CHECK(MapBar(M, 0, 0, &va) == STATUS_ACCESS_DENIED);
    CHECK(MapSysmem(M, 0, &va) == STATUS_ACCESS_DENIED);
    CHECK(ResetDevice(M) == STATUS_ACCESS_DENIED);
    CHECK(PostReset(M) == STATUS_ACCESS_DENIED);
    CHECK(Card.Power == 0 && Card.MessageCount == count);

    /* A program comes and goes while it watches. */
    Open(A);
    CHECK(Card.Power == 0x7FFE);
    CHECK(Telemetry(M, &t) == STATUS_SUCCESS && t.Flags == 0);
    CHECK(t.ProcessCount == 1 && t.ProcessIds[0] == 1001);
    CHECK(Message(0x90, 0, &answer) == STATUS_SUCCESS);
    Close(A);
    Advance(6000);
    CHECK(Card.Power == 0);
    Close(M);
    CHECK(Card.Power == 0 && !Rest.Armed);

    /* Only this one name watches. */
    OpenAs(B, L"\\monitors");
    CHECK(Card.Power == 0x7FFE);

    /* A table that this driver does not know, and one that leads nowhere. */
    OpenAs(M, L"\\monitor");
    version = Card.Csm[(TELEMETRY - CSM) / 4];
    Card.Csm[(TELEMETRY - CSM) / 4] = 0xFFFFFFFF;
    CHECK(Telemetry(M, &t) == STATUS_DEVICE_NOT_READY);
    Card.Csm[(TELEMETRY - CSM) / 4] = version;
    Card.Csm[(TELEMETRY - CSM) / 4 + 2] = 0xFFFF0001;
    CHECK(Telemetry(M, &t) == STATUS_SUCCESS || t.Valid == 0xCCCCCCCCCCCCCCCCull);
    Card.Csm[(TELEMETRY - CSM) / 4 + 2] = 0x00000001;

    /* After a reset it has to open the card again, like everybody. */
    CHECK(ResetDevice(B) == STATUS_SUCCESS);
    CHECK(Telemetry(M, &t) == STATUS_DEVICE_REMOVED);
    OpenAs(M, L"\\monitor");
    CHECK(Telemetry(M, &t) == STATUS_REINITIALIZATION_NEEDED);
    Advance(2000);
    CHECK(PostReset(B) == STATUS_SUCCESS);
    CHECK(Telemetry(M, &t) == STATUS_SUCCESS);
    Close(M);
    Stop();
}

/* All tags, and what passes between the PC and the card. */
static void TestWatchMore(void)
{
    static TTWIND_TELEMETRY_LIST_OUT list;
    TTWIND_TRAFFIC_OUT traffic = { 0 };
    UINT32 i, count, saved[302];
    UINT32 *table = &Card.Csm[(TELEMETRY - CSM) / 4];

    Start(&P150);
    Close(A);
    Close(B);
    Advance(6000);
    count = Card.MessageCount;
    OpenAs(M, L"\\monitor");
    CHECK(Ioctl(M, IOCTL_TTWIND_TELEMETRY_LIST, NULL, 0, &list, sizeof(list)) == STATUS_SUCCESS);
    CHECK(list.Count == 4 && list.Flags == TTWIND_TELEMETRY_AT_REST);
    CHECK(list.Entries[0].Tag == 1 && list.Entries[1].Tag == 34 && list.Entries[1].Value == 0x3FFF);
    CHECK(list.Entries[3].Tag == 28 && list.Entries[4].Tag == 0);
    CHECK(Ioctl(M, IOCTL_TTWIND_TELEMETRY_LIST, NULL, 0, &list, sizeof(list) - 1) != STATUS_SUCCESS);

    /* A table longer than the answer; empty places are left out. */
    memcpy(saved, table, sizeof(saved));
    table[1] = 300;
    for (i = 4; i < 300; i++) {
        table[2 + i] = i < 6 ? 0 : 0x02000000 | (100 + i); /* behind the table */
    }
    Card.Csm[(TELEMETRY_AT - CSM) / 4 + 0x200] = 0x3FFF;
    CHECK(Ioctl(M, IOCTL_TTWIND_TELEMETRY_LIST, NULL, 0, &list, sizeof(list)) == STATUS_SUCCESS);
    CHECK(list.Count == TTWIND_TELEMETRY_LIST_MAX && list.Entries[4].Tag == 106);
    CHECK(list.Entries[255].Tag == 357 && list.Entries[255].Value == 0x3FFF);
    memcpy(table, saved, sizeof(saved));

    /* Every counter has its own digit, so none is missing or counted twice. */
    for (i = 0; i < 2; i++) {
        Card.Niu[i][8] = 0x1u << i;
        Card.Niu[i][9] = 0x10u << i;
        Card.Niu[i][51] = 0x100u << i;
        Card.Niu[i][2] = 0x1000u << i;
        Card.Niu[i][56] = 0x10000u << i;
        Card.Niu[i][57] = 0x100000u << i;
    }
    CHECK(Ioctl(M, IOCTL_TTWIND_TRAFFIC, NULL, 0, &traffic, sizeof(traffic)) == STATUS_SUCCESS);
    CHECK(traffic.WordsToCard == 0 && traffic.WordsFromCard == 0); /* only the start */
    memset(Card.Niu, 0, sizeof(Card.Niu)); /* as if they had wrapped around */
    Advance(1000);
    CHECK(Ioctl(M, IOCTL_TTWIND_TRAFFIC, NULL, 0, &traffic, sizeof(traffic)) == STATUS_SUCCESS);
    CHECK(traffic.WordsToCard == 6ull * 0x100000000 - 0x333);
    CHECK(traffic.WordsFromCard == 6ull * 0x100000000 - 0x333000);
    CHECK(traffic.WordsFromMemory == 0 && traffic.WordsToMemory == 0);
    Advance(3100);
    Card.Niu[0][8] = 5; /* too long ago to know */
    CHECK(Ioctl(M, IOCTL_TTWIND_TRAFFIC, NULL, 0, &traffic, sizeof(traffic)) == STATUS_SUCCESS);
    CHECK(traffic.WordsToCard == 6ull * 0x100000000 - 0x333);
    CHECK(Card.GddrReads == 0); /* at rest */
    CHECK(Ioctl(M, IOCTL_TTWIND_TRAFFIC, NULL, 0, &traffic, sizeof(traffic) - 1) != STATUS_SUCCESS);
    CHECK(Card.Power == 0 && Card.MessageCount == count);

    /* Not while the card cannot answer. */
    Open(A);
    CHECK(Ioctl(M, IOCTL_TTWIND_TRAFFIC, NULL, 0, &traffic, sizeof(traffic)) == STATUS_SUCCESS);
    CHECK(Card.GddrReads == 24 * 2 * 3 && traffic.WordsFromMemory == 0);
    for (i = 0; i < 24; i++) {
        Card.Gddr[i][0][0] += i * i; /* every tile another number: 4324 together */
        Card.Gddr[i][1][0] += 0x100;
        Card.Gddr[i][0][1] += 0x10000;
        Card.Gddr[i][1][2] += 0x1000000;
    }
    Advance(1000);
    CHECK(Ioctl(M, IOCTL_TTWIND_TRAFFIC, NULL, 0, &traffic, sizeof(traffic)) == STATUS_SUCCESS);
    CHECK(traffic.WordsFromMemory == 4324 + 24 * 0x100 && traffic.WordsToMemory == 24 * 0x1010000ull);
    CHECK(traffic.WordsToCard == 6ull * 0x100000000 - 0x333);
    CHECK(ResetDevice(A) == STATUS_SUCCESS);
    CHECK(Ioctl(A, IOCTL_TTWIND_TRAFFIC, NULL, 0, &traffic, sizeof(traffic)) == STATUS_REINITIALIZATION_NEEDED);
    CHECK(Ioctl(A, IOCTL_TTWIND_TELEMETRY_LIST, NULL, 0, &list, sizeof(list)) == STATUS_REINITIALIZATION_NEEDED);
    Advance(2000);
    CHECK(PostReset(A) == STATUS_SUCCESS);
    memset(Card.Gddr, 0, sizeof(Card.Gddr)); /* a reset clears them */
    CHECK(Ioctl(A, IOCTL_TTWIND_TRAFFIC, NULL, 0, &traffic, sizeof(traffic)) == STATUS_SUCCESS);
    CHECK(traffic.WordsFromMemory == 4324 + 24 * 0x100 && traffic.WordsToMemory == 24 * 0x1010000ull);
    Close(A);
    Close(M);
    Stop();
}

static NTSTATUS SetUse(WDFFILEOBJECT File, UINT64 Memory, UINT32 Busy, UINT32 Reserved)
{
    TTWIND_USE use = { Memory, Busy, Reserved };
    return Ioctl(File, IOCTL_TTWIND_SET_USE, &use, sizeof(use), NULL, 0);
}

static BOOLEAN UseIs(WDFFILEOBJECT File, UINT64 Memory, UINT32 Busy)
{
    TTWIND_USE use;
    return Ioctl(File, IOCTL_TTWIND_GET_USE, NULL, 0, &use, sizeof(use)) == STATUS_SUCCESS &&
           use.MemoryUsed == Memory && use.BusyPerMille == Busy && use.Reserved == 0;
}

/* What programs tell about their use of the card. */
static void TestUse(void)
{
    TTWIND_USE use = { 0 };
    UINT32 count;

    Start(&P150);
    OpenAs(M, L"\\monitor");
    CHECK(UseIs(M, 0, 0));
    CHECK(SetUse(A, 5ull << 30, 400, 0) == STATUS_SUCCESS);
    CHECK(UseIs(M, 5ull << 30, 400) && UseIs(B, 5ull << 30, 400));
    CHECK(SetUse(B, 1ull << 30, 700, 0) == STATUS_SUCCESS);
    CHECK(UseIs(M, 6ull << 30, 1000));

    /* Nonsense is refused and changes nothing. */
    CHECK(SetUse(A, 0, 1001, 0) == STATUS_INVALID_PARAMETER);
    CHECK(SetUse(A, 0, 0, 1) == STATUS_INVALID_PARAMETER);
    CHECK(Ioctl(A, IOCTL_TTWIND_SET_USE, &use, sizeof(use) - 1, NULL, 0) != STATUS_SUCCESS);
    CHECK(Ioctl(M, IOCTL_TTWIND_GET_USE, NULL, 0, &use, sizeof(use) - 1) != STATUS_SUCCESS);
    CHECK(SetUse(M, 0, 0, 0) == STATUS_ACCESS_DENIED);
    CHECK(UseIs(M, 6ull << 30, 1000));
    CHECK(SetUse(B, ~0ull, 0, 0) == STATUS_SUCCESS && UseIs(M, ~0ull, 400));

    /* A program that hangs keeps its memory, but is not busy for ever. */
    CHECK(SetUse(B, 1ull << 30, 100, 0) == STATUS_SUCCESS);
    Advance(2000);
    CHECK(SetUse(A, 5ull << 30, 400, 0) == STATUS_SUCCESS);
    CHECK(UseIs(M, 6ull << 30, 500));
    Advance(1500);
    CHECK(UseIs(M, 6ull << 30, 400));

    /* What it told goes with it, and the next one starts from nothing. */
    Close(A);
    CHECK(UseIs(M, 1ull << 30, 0));
    Open(A);
    CHECK(UseIs(M, 1ull << 30, 0));
    Close(A);
    Close(B);
    CHECK(UseIs(M, 0, 0));
    Advance(6000);
    count = Card.MessageCount;
    CHECK(Card.Power == 0 && UseIs(M, 0, 0) && Card.MessageCount == count);
    Close(M);
    Open(A);

    /* It works while the card cannot be used. */
    CHECK(ResetDevice(A) == STATUS_SUCCESS);
    CHECK(SetUse(A, 0, 0, 0) == STATUS_SUCCESS && UseIs(A, 0, 0));
    Advance(2000);
    CHECK(PostReset(A) == STATUS_SUCCESS);
    Stop();
}

/* --- Memory of programs ---------------------------------------------------- */

#define PINNED 0x10000u

/* What a core of the card gets: -1 if the IOMMU stops it, 0 if it is wrong. */
static int CardUses(UINT64 Address, const UINT32 *Memory, BOOLEAN Write)
{
    PUCHAR first = IommuFind(Address, Write);
    PUCHAR last = IommuFind(Address + PINNED - 4, Write);

    CHECK((first == NULL) == (last == NULL));
    if (first == NULL) {
        return -1;
    }
    CHECK(Config16(COMMAND) & 4);
    return first == (PUCHAR)Memory && last == (PUCHAR)Memory + PINNED - 4;
}

static UINT32 DeviceFlags(void)
{
    TTWIND_DEVICE_INFO_OUT info;

    CHECK(Ioctl(A, IOCTL_TTWIND_GET_DEVICE_INFO, NULL, 0, &info,
                sizeof(info)) == STATUS_SUCCESS);
    return info.Flags;
}

/* A request that comes in the middle of PIN_MEMORY. */
static void ExitOfProcess(void)
{
    Notify(NULL, (HANDLE)(ULONG_PTR)1002, FALSE); /* somebody else's */
}

static void TestPins(void)
{
    UINT32 *memory = VirtualAlloc(NULL, PINNED, MEM_RESERVE | MEM_COMMIT,
                                  PAGE_READWRITE);
    TTWIND_PIN_MEMORY_IN in = { (UINT64)(ULONG_PTR)memory, PINNED, 0, 1 };
    const UINT32 own = Iommu.On ? 1 : 0; /* the driver's buffer */
    UINT64 at, other, va = 0;
    DWORD old;
    UINT32 i;

    Start(&P150);
    CHECK(DeviceFlags() == (Iommu.On ? TTWIND_DEVICE_CAN_PIN : 0u));

    /* Wrong in any case. */
    CHECK(Pin(A, memory, 0, 0, &at) == STATUS_INVALID_PARAMETER);
    CHECK(Pin(A, memory, PINNED - 1, 0, &at) == STATUS_INVALID_PARAMETER);
    CHECK(Pin(A, (PUCHAR)memory + 4, PINNED, 0, &at) == STATUS_INVALID_PARAMETER);
    CHECK(Pin(A, memory, 1ull << 32, 0, &at) == STATUS_INVALID_PARAMETER);
    CHECK(Pin(A, memory, ~0xFFFull, 0, &at) == STATUS_INVALID_PARAMETER);
    CHECK(Pin(A, memory, PINNED, 2, &at) == STATUS_INVALID_PARAMETER);
    CHECK(Ioctl(A, IOCTL_TTWIND_PIN_MEMORY, &in, sizeof(in), &at,
                sizeof(at)) == STATUS_INVALID_PARAMETER);
    CHECK(Ioctl(A, IOCTL_TTWIND_PIN_MEMORY, &in, 8, &at, sizeof(at)) ==
          STATUS_BUFFER_TOO_SMALL);
    CHECK(Unpin(A, memory, PINNED) == STATUS_NOT_FOUND);

    if (!Iommu.On) {
        CHECK(Pin(A, memory, PINNED, 0, &at) == STATUS_NOT_SUPPORTED);
        CHECK(Iommu.Adapters == 0 && Iommu.Locked == 0);
        Stop();
        VirtualFree(memory, 0, MEM_RELEASE);
        return;
    }

    /* The card reaches it, and after UNPIN_MEMORY no more. */
    CHECK(Pin(A, memory, PINNED, 0, &at) == STATUS_SUCCESS);
    CHECK((at >> 58) == 0 && CardUses(at, memory, FALSE) == 1);
    CHECK(CardUses(at, memory, TRUE) == 1);
    CHECK(Pin(A, memory, PINNED, 0, &other) == STATUS_OBJECT_NAME_COLLISION);
    CHECK(Pin(B, memory, PINNED, 0, &other) == STATUS_SUCCESS && other != at);
    CHECK(Unpin(A, memory, PINNED - 0x1000) == STATUS_NOT_FOUND);
    CHECK(Unmap(A, (UINT64)(ULONG_PTR)memory) == STATUS_NOT_FOUND);
    CHECK(Unpin(A, memory, PINNED) == STATUS_SUCCESS);
    CHECK(CardUses(at, memory, FALSE) == -1);
    CHECK(CardUses(other, memory, TRUE) == 1);
    CHECK(Unpin(A, memory, PINNED) == STATUS_NOT_FOUND);
    CHECK(Unpin(B, memory, PINNED) == STATUS_SUCCESS);
    CHECK(Iommu.Locked == 0 && IommuMaps() == own && PoolBlocks == 0);

    /* Memory that the program itself may only read, or not even that. */
    CHECK(Pin(A, memory, PINNED, TTWIND_PIN_READ_ONLY, &at) == STATUS_SUCCESS);
    CHECK(CardUses(at, memory, FALSE) == 1 && CardUses(at, memory, TRUE) == -1);
    CHECK(Unpin(A, memory, PINNED) == STATUS_SUCCESS);
    CHECK(VirtualProtect(memory, PINNED, PAGE_READONLY, &old));
    CHECK(Pin(A, memory, PINNED, 0, &at) == STATUS_ACCESS_VIOLATION);
    CHECK(Pin(A, memory, PINNED, TTWIND_PIN_READ_ONLY, &at) == STATUS_SUCCESS);
    CHECK(Unpin(A, memory, PINNED) == STATUS_SUCCESS);
    CHECK(VirtualProtect(memory, PINNED, PAGE_READWRITE, &old));
    CHECK(Pin(A, memory, PINNED * 16, 0, &at) == STATUS_ACCESS_VIOLATION);
    CHECK(Mdls == 1 && PoolBlocks == 0);

    /* Windows has no address left, or one that is too high for the card. */
    Iommu.Fail = TRUE;
    CHECK(Pin(A, memory, PINNED, 0, &at) == STATUS_INSUFFICIENT_RESOURCES);
    Iommu.Fail = FALSE;
    Iommu.High = TRUE;
    CHECK(Pin(A, memory, PINNED, 0, &at) == STATUS_INVALID_ADDRESS);
    Iommu.High = FALSE;
    CHECK(Iommu.Locked == 0 && IommuMaps() == own && Mdls == 1 &&
          PoolBlocks == 0);

    /* The handle is closed: afterwards, before, and in the middle. */
    CHECK(Pin(A, memory, PINNED, 0, &at) == STATUS_SUCCESS);
    Close(A);
    CHECK(CardUses(at, memory, FALSE) == -1 && Iommu.Locked == 0);
    Open(A);
    for (i = 0; i < 2; i++) {
        Meanwhile = CloseA;
        MeanwhileAfter = i;
        CHECK(!NT_SUCCESS(Pin(A, memory, PINNED, 0, &at)));
        CHECK(Meanwhile == NULL && Iommu.Locked == 0 && PoolBlocks == 0);
        CHECK(IommuMaps() == own);
        FileConfig.EvtFileClose(A);
        Open(A);
    }

    /* The process ends, and another one still has the handle. */
    Meanwhile = ExitOfProcess;
    MeanwhileAfter = 1;
    CHECK(Pin(A, memory, PINNED, 0, &at) == STATUS_SUCCESS);
    CHECK(Meanwhile == NULL && MapSysmem(A, 0, &va) == STATUS_SUCCESS);
    Notify(NULL, (HANDLE)(ULONG_PTR)1001, TRUE);
    CHECK(CardUses(at, memory, FALSE) == 1);
    Notify(NULL, (HANDLE)(ULONG_PTR)1001, FALSE);
    CHECK(CardUses(at, memory, FALSE) == -1 && Iommu.Locked == 0);
    CHECK(HostViews == 1 && Unmap(A, va) == STATUS_SUCCESS);
    CHECK(Unpin(A, memory, PINNED) == STATUS_NOT_FOUND);
    CHECK(Pin(A, memory, PINNED, 0, &at) == STATUS_SUCCESS);

    /* No reset under a program that still uses the card. */
    CHECK(ResetDevice(A) == STATUS_DEVICE_BUSY);
    CHECK(Unpin(A, memory, PINNED) == STATUS_SUCCESS);
    CHECK(ResetDevice(A) == STATUS_SUCCESS);
    CHECK(Pin(A, memory, PINNED, 0, &at) == STATUS_REINITIALIZATION_NEEDED);
    Advance(2000);
    CHECK(PostReset(A) == STATUS_SUCCESS);

    /* Sleep leaves the memory alone, the stop of the device does not. */
    CHECK(Pin(A, memory, PINNED, 0, &at) == STATUS_SUCCESS);
    PowerDown();
    CHECK(Iommu.Locked == 1);
    PowerUp(FALSE);
    CHECK(Iommu.Locked == 1);
    Reopen();
    CHECK(Iommu.Locked == 0);
    CHECK(Pin(A, memory, PINNED, 0, &at) == STATUS_SUCCESS);
    Restart();
    CHECK(Iommu.Locked == 0 && IommuMaps() == own);
    Reopen();
    CHECK(Pin(A, memory, PINNED, 0, &at) == STATUS_SUCCESS);
    Stop();
    CHECK(VirtualFree(memory, 0, MEM_RELEASE));
}

/* The card can be used without the buffer, but it gets no memory. */
static void TestNoAddress(void)
{
    UINT64 at;
    UINT32 id;

    if (!Iommu.On) {
        return;
    }
    Iommu.Fail = TRUE;
    Iommu.FailSize = HOST_SIZE;
    Start(&P150);
    Iommu.Fail = FALSE;
    Iommu.FailSize = 0;
    CHECK(QuerySysmem().TotalSize == 0 && (Config16(COMMAND) & 4) == 0);
    CHECK(HostVa == NULL && IommuMaps() == 0 && Mdls == 0);
    CHECK(Pin(A, (void *)0x1234000, PINNED, 0, &at) == STATUS_DEVICE_NOT_READY);
    CHECK(AllocateTlb(A, &id) == STATUS_SUCCESS);
    CHECK(ConfigureTlb(A, id, 0) == STATUS_SUCCESS);
    CHECK(FreeTlb(A, id) == STATUS_SUCCESS);
    Restart();
    Reopen();
    CheckUpAgain();
    Stop();
}

/* The memory stays until the close, and the IOMMU stops the card then. */
static void TestHangWithPin(void)
{
    UINT32 *memory;
    UINT64 at;

    if (!Iommu.On) {
        return;
    }
    memory = VirtualAlloc(NULL, PINNED, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    Start(&P150);
    CHECK(Pin(B, memory, PINNED, 0, &at) == STATUS_SUCCESS);
    Card.Hung = TRUE;
    NoticeHang();
    Quiet();
    CHECK(Ctx->CardFailed && Iommu.Locked == 1);
    CHECK(Pin(A, memory, PINNED, 0, &at) == STATUS_DEVICE_REMOVED);
    Close(B);
    CHECK(Iommu.Locked == 0 && CardUses(at, memory, TRUE) == -1);
    Open(B);
    Card.Hung = FALSE;
    Stop();
    VirtualFree(memory, 0, MEM_RELEASE);
}

/* --- Resets from outside ----------------------------------------------------- */

/* The controller of a Galaxy server restarts the card. */
static void TestResetFromOutside(void)
{
    UINT32 count;

    Start(&P150);
    count = Card.MessageCount;
    CHECK(ResetByOthers(A) == STATUS_SUCCESS);
    CHECK(Card.MessageCount == count && Card.ResetAt == 0);
    CHECK(PostReset(A) == STATUS_DEVICE_BUSY);
    CheckRefused(STATUS_REINITIALIZATION_NEEDED);
    TriggerReset();
    Advance(200);
    CHECK(PostReset(A) == STATUS_DEVICE_DOES_NOT_EXIST);
    CHECK(CancelReset(A) == STATUS_DEVICE_DOES_NOT_EXIST);
    Advance(400);
    CHECK(PostReset(A) == STATUS_SUCCESS && Card.Resets == 1);
    Open(B);
    CheckUp(TRUE);
    Stop();
}

/* It has refused to, so the card goes on as it was. */
static void TestResetFromOutsideRefused(void)
{
    Start(&P150);
    CHECK(ResetByOthers(A) == STATUS_SUCCESS);
    CHECK(PostReset(A) == STATUS_DEVICE_BUSY);
    CHECK(CancelReset(A) == STATUS_SUCCESS && Card.Resets == 0);
    CHECK((Config16(COMMAND) & 0x40) == 0);
    Open(B);
    CheckUpAgain();
    CHECK(ResetDevice(A) == STATUS_SUCCESS); /* this one comes for certain */
    CHECK(CancelReset(A) == STATUS_INVALID_DEVICE_STATE);
    CHECK((Config16(COMMAND) & 0x40) != 0);
    Advance(600);
    CHECK(PostReset(A) == STATUS_SUCCESS && Card.Resets == 1);
    Open(B);
    CheckUpAgain();
    Stop();
}

/* A card that does not answer can be restarted this way too. */
static void TestResetFromOutsideHung(void)
{
    Card.Hung = FALSE;
    Start(&P150);
    Card.Hung = TRUE;
    CHECK(ReportHang(A, 0, 0) == STATUS_SUCCESS);
    CHECK(ResetByOthers(A) == STATUS_SUCCESS);
    TriggerReset();
    Advance(600);
    CHECK(PostReset(A) == STATUS_SUCCESS && !Card.Hung);
    Open(B);
    CheckUp(TRUE);
    Stop();
}

/* --- Wormhole ------------------------------------------------------------------ */

static NTSTATUS TelemetryList(WDFFILEOBJECT File, TTWIND_TELEMETRY_LIST_OUT *Out)
{
    return Ioctl(File, IOCTL_TTWIND_TELEMETRY_LIST, NULL, 0, Out, sizeof(*Out));
}

static void WhPowerUp(void)
{
    CHECK(NT_SUCCESS(Pnp.EvtDevicePrepareHardware(Device, &Raw, &Translated)));
    CHECK(NT_SUCCESS(Pnp.EvtDeviceD0Entry(Device, WdfPowerDeviceD3Final)));
    Quiet();
    QueueRunning = TRUE;
    CHECK(NT_SUCCESS(Pnp.EvtDeviceSelfManagedIoInit(Device)));
}

static void WhStart(void)
{
    Install(&N150);
    CHECK(InCallerContext == NULL && FileConfig.EvtFileCleanup == NULL);
    WhPowerUp();
    CHECK(Card.Accesses == 0 && (Config16(COMMAND) & 6) == 2);
    memset(Files, 0, sizeof(Files));
    Open(A);
    Open(B);
}

static void WhPowerDown(void)
{
    CHECK(NT_SUCCESS(Pnp.EvtDeviceSelfManagedIoSuspend(Device)));
    Quiet();
    QueueRunning = FALSE;
    CHECK(Pnp.EvtDeviceD0Exit == NULL);
    CHECK(NT_SUCCESS(Pnp.EvtDeviceReleaseHardware(Device, &Translated)));
    Quiet();
}

static void WhStop(void)
{
    UINT32 i;

    WhPowerDown();
    FileConfig.EvtFileClose(A);
    FileConfig.EvtFileClose(B);
    for (i = 0; i < ARRAYSIZE(Maps); i++) {
        CHECK(Maps[i].Va == NULL);
    }
    CHECK(TimersCreated == 0 && HostVa == NULL);
    CHECK(PoolBlocks == 0 && Mdls == 0 && CardViews == 0);
    CHECK(Iommu.Adapters == 0 && Iommu.Locked == 0 && IommuMaps() == 0);
    Unload(NULL);
    free(Ctx);
}

/* All that the card says, and the card is as before. */
static void WhCheckUp(WDFFILEOBJECT File)
{
    static TTWIND_TELEMETRY_LIST_OUT list;
    TTWIND_TELEMETRY_OUT out;
    TTWIND_DEVICE_INFO_OUT info;
    TTWIND_LINK_STATUS_OUT link;
    UINT32 writes = Card.UnitWrites, i;

    CHECK(TelemetryList(File, &list) == STATUS_SUCCESS);
    CHECK(list.Count == ARRAYSIZE(WhTable) && list.Flags == 0);
    for (i = 0; i < ARRAYSIZE(WhTable); i++) {
        CHECK(list.Entries[i].Tag == WhTable[i].Tag);
        CHECK(list.Entries[i].Value == WhTable[i].Value);
    }
    CHECK(Telemetry(File, &out) == STATUS_SUCCESS && out.Flags == 0);
    CHECK(out.Valid == (1ull << 1 | 1ull << 2 | 1ull << 14 | 1ull << 11 |
                        1ull << 31 | 1ull << 28 | 1ull << 63));
    CHECK(out.Values[14] == 1000 && out.Values[31] == 0xFFFFFFFF);
    CHECK(Ioctl(File, IOCTL_TTWIND_GET_DEVICE_INFO, NULL, 0, &info,
                sizeof(info)) == STATUS_SUCCESS);
    CHECK(info.DeviceId == 0x401E && info.SubsystemId == 0x18 && info.Flags == 0);
    CHECK(info.BarCount == 3 && info.Bars[0].Size == BAR0_SIZE);
    CHECK(Ioctl(File, IOCTL_TTWIND_LINK_STATUS, NULL, 0, &link, sizeof(link)) ==
          STATUS_SUCCESS);
    CHECK(Card.UnitWrites == writes && (Config16(COMMAND) & 6) == 2);
}

static void TestWormhole(void)
{
    TTWIND_TELEMETRY_OUT out;
    UINT32 function, accesses;

    WhStart();
    WhCheckUp(A);
    CHECK(Telemetry(A, &out) == STATUS_SUCCESS);
    CHECK(out.ProcessCount == 2 && out.ProcessIds[0] == 1001);

    /* Nothing for programs that calculate. */
    accesses = Card.Accesses;
    for (function = 0x800; function < 0x840; function++) {
        ULONG code = CTL_CODE(TTWIND_DEVICE_TYPE, function, METHOD_BUFFERED,
                              FILE_ANY_ACCESS);

        if (code != IOCTL_TTWIND_GET_DEVICE_INFO &&
            code != IOCTL_TTWIND_LINK_STATUS && code != IOCTL_TTWIND_TELEMETRY &&
            code != IOCTL_TTWIND_TELEMETRY_LIST &&
            code != IOCTL_TTWIND_RESET_DEVICE && code != IOCTL_TTWIND_POST_RESET) {
            CHECK(Ioctl(A, code, NULL, 0, NULL, 0) == STATUS_NOT_SUPPORTED);
        }
    }
    CHECK(Card.Accesses == accesses);

    /* One that only watches may not restart it. */
    memset(M, 0, sizeof(TTWIND_FILE_CONTEXT));
    OpenAs(M, TTWIND_MONITOR_SUFFIX);
    WhCheckUp(M);
    CHECK(ResetDevice(M) == STATUS_ACCESS_DENIED);
    CHECK(ResetByOthers(M) == STATUS_ACCESS_DENIED);
    FileConfig.EvtFileClose(M);

    WhPowerDown(); /* sleep, or a restart by Windows */
    ConfigByWindows();
    WhPowerUp();
    WhCheckUp(B);
    WhStop();
}

static void TestWormholeOldFirmware(void)
{
    static TTWIND_TELEMETRY_LIST_OUT list;

    WhStart();
    Card.NoTelemetry = TRUE;
    Card.Board.ReadyAtMs = 3000;
    CHECK(TelemetryList(A, &list) == STATUS_DEVICE_NOT_READY);
    CHECK(ResetDevice(A) == STATUS_DEVICE_HARDWARE_ERROR);
    Advance(3000);
    CHECK(TelemetryList(A, &list) == STATUS_NOT_SUPPORTED);
    CHECK(Card.UnitWrites == 0);
    WhStop();
}

/* A table that cannot be right leads the driver nowhere. */
static void TestWormholeBadTable(void)
{
    static TTWIND_TELEMETRY_LIST_OUT list;
    static const struct { UINT32 Tags, Data, Count, Entry; } bad[] = {
        { 0x0FFFFFFC, WH_DATA, 0, 0 },      { 0x10080000, WH_DATA, 0, 0 },
        { 0x1007FFFC, WH_DATA, 0, 0 },      { WH_TAGS + 2, WH_DATA, 0, 0 },
        { WH_TAGS, 0x20000000, 0, 0 },      { WH_TAGS, WH_DATA + 1, 0, 0 },
        { WH_TAGS, WH_DATA, 257, 0 },       { WH_TAGS, WH_DATA, 0x40000001, 0 },
        { WH_TAGS, 0x10070000, 0, 0xFFFE0001 },
    };
    UINT32 i, *table = &Card.Csm[(WH_TAGS - CSM) / 4];

    WhStart();
    WhCheckUp(A);
    for (i = 0; i < ARRAYSIZE(bad); i++) {
        UNIT(0x1D0) = bad[i].Tags;
        UNIT(0x1D4) = bad[i].Data;
        table[1] = bad[i].Count ? bad[i].Count : ARRAYSIZE(WhTable);
        table[2] = bad[i].Entry ? bad[i].Entry : 1;
        CHECK(TelemetryList(A, &list) == STATUS_DEVICE_DATA_ERROR);
        CHECK(!Ctx->CardFailed);
    }
    WhStop();
}

static void TestWormholeHung(void)
{
    static TTWIND_TELEMETRY_LIST_OUT list;
    TTWIND_DEVICE_INFO_OUT info;
    UINT32 accesses;

    WhStart();
    Card.Hung = TRUE;
    CHECK(TelemetryList(A, &list) == STATUS_REINITIALIZATION_NEEDED);
    CHECK(Card.Accesses == 1);
    accesses = Card.Accesses;
    CHECK(TelemetryList(B, &list) == STATUS_REINITIALIZATION_NEEDED);
    CHECK(ResetDevice(A) == STATUS_DEVICE_HARDWARE_ERROR);
    CHECK(PostReset(A) == STATUS_IO_DEVICE_ERROR);
    CHECK(Ioctl(A, IOCTL_TTWIND_GET_DEVICE_INFO, NULL, 0, &info, sizeof(info)) ==
          STATUS_SUCCESS);
    CHECK(Card.Accesses == accesses && (Config16(COMMAND) & 0x40) == 0);

    CHECK(ResetByOthers(A) == STATUS_SUCCESS); /* a Galaxy can do it */
    CHECK(Card.Accesses == accesses);
    TriggerReset();
    Advance(600);
    CHECK(PostReset(A) == STATUS_SUCCESS);
    WhCheckUp(A);

    Card.Gone = TRUE;
    accesses = Card.Accesses;
    CHECK(TelemetryList(A, &list) == STATUS_DEVICE_DOES_NOT_EXIST);
    CHECK(ResetDevice(A) == STATUS_DEVICE_DOES_NOT_EXIST);
    CHECK(Card.Accesses == accesses);
    WhStop();
}

static void TestWormholeReset(void)
{
    static TTWIND_TELEMETRY_LIST_OUT list;
    UINT32 accesses;
    UINT8 before[256];

    WhStart();
    memcpy(before, Card.Config, sizeof(before));
    CHECK(ResetDevice(A) == STATUS_SUCCESS && LastTook < 100 * MS);
    CHECK(Card.MessageCount == 2);
    CHECK(Card.Messages[0] == 0xAAA3 && Card.Messages[1] == 0xAA56);
    Card.Board.ReadyAtMs = 5000;
    accesses = Card.Accesses;
    CHECK(PostReset(A) == STATUS_DEVICE_BUSY);
    CHECK(TelemetryList(A, &list) == STATUS_REINITIALIZATION_NEEDED);
    CHECK(TelemetryList(B, &list) == STATUS_DEVICE_REMOVED); /* from before */
    CHECK(ResetDevice(A) == STATUS_DEVICE_HARDWARE_ERROR);
    CHECK(CancelReset(A) == STATUS_INVALID_DEVICE_STATE);
    Advance(200);
    CHECK(OffBus() && PostReset(A) == STATUS_DEVICE_DOES_NOT_EXIST);
    Advance(400);
    CHECK(Card.Resets == 1 && Card.Accesses == accesses);
    CHECK(PostReset(A) == STATUS_SUCCESS);
    CHECK(LastTook > 4000 * MS && LastTook < 6000 * MS); /* the firmware */
    CHECK(memcmp(before, Card.Config, sizeof(before)) == 0);
    CHECK(PostReset(A) == STATUS_SUCCESS && LastTook < MS);
    WhCheckUp(A);
    FileConfig.EvtFileClose(B);
    memset(B, 0, sizeof(TTWIND_FILE_CONTEXT));
    Open(B);
    WhCheckUp(B);

    /* It was not to come after all, and then it is asked for once more. */
    CHECK(ResetByOthers(A) == STATUS_SUCCESS && Card.MessageCount == 2);
    CHECK(PostReset(A) == STATUS_DEVICE_BUSY);
    CHECK(CancelReset(A) == STATUS_SUCCESS && Card.Resets == 1);
    CHECK(memcmp(before, Card.Config, sizeof(before)) == 0);
    WhCheckUp(A);
    CHECK(ResetDevice(A) == STATUS_SUCCESS);
    Advance(600);
    CancelNextAfter = 1000;
    CHECK(PostReset(A) == STATUS_CANCELLED);
    CHECK(TelemetryList(A, &list) == STATUS_DEVICE_NOT_READY);
    Advance(5000);
    WhCheckUp(A);
    WhStop();
}

/* A firmware that takes no message, or never answers. */
static void TestWormholeSilent(void)
{
    WhStart();
    WhCheckUp(A);
    Card.Board.AnswerUs = 5000000;
    CHECK(ResetDevice(A) == STATUS_DEVICE_HARDWARE_ERROR);
    CHECK(LastTook > 1000 * MS && LastTook < 1100 * MS);
    CHECK(Card.MessageCount == 1 && !Ctx->NeedsHwInit);
    CHECK((Config16(COMMAND) & 0x40) == 0);
    CHECK(ResetDevice(A) == STATUS_DEVICE_HARDWARE_ERROR && Card.MessageCount == 1);
    CHECK(LastTook < 10 * MS); /* a message is still at work */
    WhStop();
}

static void WhSuspend(void)
{
    CHECK(NT_SUCCESS(Pnp.EvtDeviceSelfManagedIoSuspend(Device)));
}

/* The PC goes to sleep while a program waits for the firmware. */
static void TestWormholeResetThenSleep(void)
{
    WhStart();
    CHECK(ResetDevice(A) == STATUS_SUCCESS);
    Card.Board.ReadyAtMs = 50000;
    Advance(600);
    Meanwhile = WhSuspend;
    MeanwhileAfter = 5;
    CHECK(PostReset(A) == STATUS_DEVICE_NOT_READY && LastTook < 2000 * MS);
    WhPowerDown();
    ConfigByWindows();
    Card.Board.ReadyAtMs = 0;
    WhPowerUp();
    WhCheckUp(A);
    WhStop();
}

static const struct { const char *Name; void (*Run)(void); } Tests[] = {
    { "reset by somebody else",                         TestResetFromOutside },
    { "reset by somebody else, who refuses",            TestResetFromOutsideRefused },
    { "reset by somebody else, of a hung card",         TestResetFromOutsideHung },
    { "Wormhole: telemetry, and nothing else",          TestWormhole },
    { "Wormhole: firmware from before 18.4",            TestWormholeOldFirmware },
    { "Wormhole: impossible telemetry table",           TestWormholeBadTable },
    { "Wormhole: hung, or pulled out",                  TestWormholeHung },
    { "Wormhole: reset",                                TestWormholeReset },
    { "Wormhole: reset, but the firmware is silent",    TestWormholeSilent },
    { "Wormhole: reset, and the PC goes to sleep",      TestWormholeResetThenSleep },
    { "memory of a program for the card",               TestPins },
    { "no address for the buffer",                      TestNoAddress },
    { "hangs in use, with memory of a program",         TestHangWithPin },
    { "p300: left chip, start and stop",                TestStart300L },
    { "p300: right chip, start and stop",               TestStart300R },
    { "p300: no reset",                                 TestReset300 },
    { "what programs tell about their use",             TestUse },
    { "all telemetry tags, and the traffic",            TestWatchMore },
    { "p150a: start and stop",                          TestStart150 },
    { "p100a: start and stop",                          TestStart100 },
    { "p100a: ARC registers only behind BAR0",          TestStart100Axi },
    { "p150a: ARC registers out of reach",              TestNoRoute150 },
    { "board unknown, ARC registers out of reach",      TestUnknownTile },
    { "firmware needs 20 s",                            TestSlowFirmware },
    { "stop while the firmware still starts",           TestStopWhileWaiting },
    { "p150a: hung from the start",                     TestHung150 },
    { "p100a: hung from the start, then reset",         TestHung100 },
    { "answers that come too late, ring of 4",          TestLateAnswers4 },
    { "answers that come too late, ring of 3",          TestLateAnswers3 },
    { "message queue with impossible contents",         TestBrokenQueue },
    { "card pulled out",                                TestPulledOut },
    { "hangs in use: a program reports it",             TestHangReported },
    { "hangs in use: the firmware still answers",       TestHangOtherNoc },
    { "p100a: hangs in use, then reset",                TestHangReset100 },
    { "hangs in use: the driver notices",               TestHangNoticed },
    { "hangs in use: nobody reports it",                TestHangUnreported },
    { "hangs in use, while a program maps it",          TestHangWhileMapping },
    { "hangs in use, and the PC goes to sleep",         TestHangThenSleep },
    { "sleep, and a restart by Windows",                TestSleep },
    { "BAR numbers and mappings",                       TestBars },
    { "TLB windows",                                    TestWindows },
    { "p150a: reset by the firmware",                   TestReset150 },
    { "p100a: reset by the interface timer",            TestReset100 },
    { "p100a: reset while the firmware still starts",   TestResetEarly },
    { "p150a: reset, but the firmware is silent",       TestResetNoAnswer },
    { "reset, and the caller gives up waiting",         TestResetCanceled },
    { "reset, and the PC goes to sleep",                TestResetThenSleep },
    { "reset, and the card comes back hung",            TestResetHangs },
    { "reset that never comes, then a restart",         TestResetNeverComes },
    { "reset by a message from a program",              TestResetByMessage },
    { "handle closed while a request is at work",       TestClosedMeanwhile },
    { "rest while nobody needs the card",               TestRest },
    { "p150a: rest with a firmware from before 18.12",  TestRestOldFirmware150 },
    { "p100a: rest with a firmware from before 18.12",  TestRestOldFirmware100 },
    { "p150a: rest with firmware 18.12",                TestRestFirmware1812 },
    { "rest with a firmware that hides its version",    TestRestNoVersion },
    { "card that wakes up slowly",                      TestSlowWake },
    { "p150a with 120 cores: rest, from before 18.12",  TestRest120Cores },
    { "p150a with 130 cores: rest, from before 18.12",  TestRest130Cores },
    { "cores that are not as expected",                 TestCoresLeftAlone },
    { "core that stays without a clock",                TestCoreStaysOff },
    { "programs that say what they need",               TestPowerRequests },
    { "card that does not wake up",                     TestDoesNotWake },
    { "window that does not lead to the buffer",        TestBadWindow },
    { "power cable, link and host memory reports",      TestReports },
    { "a monitor that watches the card",                TestMonitor },
};

int main(int argc, char **argv)
{
    UINT32 i, round;

    setvbuf(stdout, NULL, _IONBF, 0); /* a crash must not take the results along */
    SimVerbose = argc > 1 && strcmp(argv[1], "-v") == 0;
    for (round = 0; round < 2; round++) {
        Iommu.On = round == 1;
        printf("%s IOMMU\n", Iommu.On ? "With the" : "Without the");
        for (i = 0; i < ARRAYSIZE(Tests); i++) {
            int before = Failures;

            Tests[i].Run();
            printf("%-4s %s\n", Failures == before ? "ok" : "FAIL",
                   Tests[i].Name);
        }
    }
    printf("2 x %u tests, %d failure(s)\n", i, Failures);
    return Failures != 0;
}
