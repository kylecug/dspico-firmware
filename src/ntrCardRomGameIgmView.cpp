#include "common.h"
#include <string.h>
#include "sd/fatfs/ff.h"
#include "ntrCardRom.h"
#include "ntrCardRomGameNoScramble.h"
#include "ntrCardRomGameIgmView.h"
#include "igm/igmText.h"
#include <stdarg.h>
#include <stdio.h>
#include "pico/time.h"
#include "hardware/structs/watchdog.h"
#include "hardware/watchdog.h"
#include "hardware/clocks.h"
#include "hardware/structs/clocks.h"
#include "hardware/structs/psm.h"
#include "hardware/structs/scb.h"

// Commands (the first byte of the command, the rest of the first word is argument A, the second word B):
//   C3 OPEN    DS -> DSpico, 512 bytes: 'IGMS', flags (u32), the path of the file (UTF-8, zero ended, from byte 8)
//   C4 VIEW    request.  A = move(19..16)  B = argument of the move
//   C5 STATUS  DSpico -> DS, 4 bytes.  A = word index: 0: state<<24 | error<<16 | seq, 1: offset of the first
//              line, 2: offset of the line after the last, 3: percent<<24 | length in KiB (up to 24 bits)
//   C6 PAGE    DSpico -> DS, 512 bytes.  A = block (0..47) of the screen: 4 bits a pixel in the order of the tiles
//   C7 CLOSE   request.
//   C9 LOG     DS -> DSpico, 512 bytes (the first 64 are used): 'IGML', n (<= 14), n words. Written to igm.log on the sd card
//              by the main loop, as a line of hex words.
// Everything that takes time is left to the main loop; the handlers run in the pio irq.

extern bool sIsSdCardMounted;
extern "C" void ntrc_sdStartDeferred(void);
extern "C" u32 ntrc_sdDeferredPending(void);
extern FATFS sFatFs;
extern volatile u32 gSdDeferCount;
extern volatile u32 gSdRomReqs;
extern volatile u32 gSdUnalignedCount;
extern "C" const u8 gIgmFont[];
// (an assembler constant, not a variable: its address is the size, as gDefaultRomSize of romData.h)
extern "C" const u8 gIgmFontSize[];

#define PAGE_BLOCKS     (IGM_PAGE_BYTES / 512)
#define WINDOW_SIZE     1024

// ---- how many of each command came, what the last status answer was: the heartbeat tells them
static volatile u32 sCntOpen, sCntView, sCntStatus, sCntPage, sCntClose, sCntLog, sLastStatus;

static u8 sPage[IGM_PAGE_BYTES] __attribute__((aligned(4)));
static u32 sOpenBuf[512 / 4] __attribute__((aligned(4)));
static u8 sWindow[WINDOW_SIZE] __attribute__((aligned(4)));
static u32 sWindowOffset, sWindowLength;

static FIL sFile;
static bool sFileOpen;
static igm_font_t sFont;
static bool sFontOk;
static igm_src_t sSrc;
static igm_view_t sView;
static u32 sStart, sTop;
static char sName[64];

// ---- the log: what the DS sends (C9) and what this side does, appended to 0:/igm.log by the main loop
extern "C" char __bss_end__;
static u32 sLogRing[16][16];
static volatile u8 sLogHead, sLogTail;
static u32 sLogStage[128] __attribute__((aligned(4)));
static FIL sLogFile;

// While the main loop works (the sd card, the layout, the log) the watchdog is armed: when it hangs the chip is reset
// after two seconds, and where it was stays in the scratch registers to be told in the log after the start:
//   scratch 1: the step of the work                 scratch 2 bits 0..7: the step of a log write,
//   scratch 2 bits 8..15: the wait for the card in disk_read / disk_write (diskio.cpp)
//   scratch 3: the last command the pio irq took (LASTCMD), or the busy-card fault marker of ntrCardRomGameSd.cpp
// (scratch 4 to 7 are left alone: the boot rom reads them after a watchdog reset.)
// gIgmProgress goes up whenever the main loop moves on (a step, a log write, a turn of a wait for the card): the tick
// of ntrc_igmHangTick looks at it.
volatile u32 gIgmProgress;
volatile u32 gMainLoops; // the turns of the main loop (it wakes for what the DS does): the idle line of the log looks at it
static volatile bool sBusy; // in the work of ntrc_igmViewUpdate

// The flight recorder: the last 32 things that happened (a step of the work, a read of the card with its sector, a
// command of the DS) in memory that is not cleared when the chip restarts. After a restart that was not a power on the
// log gets them, so the place of a hang or a fault is known even when nothing could be written before it.
//   codes: 01 step   02/03 read of the card (aligned / not)   04/05 write   10 command of the pio irq   20 self test
typedef struct
{
    u32 magic;
    u32 idx;
    u32 e[32];
} fr_t;
#define FR_MAGIC 0x31524649u // 'IFR1'
static fr_t __uninitialized_ram(sFr);
static bool sFrLive;
extern "C" void __time_critical_func(igmFr)(u32 code, u32 arg)
{
    if (!sFrLive)
        return;
    sFr.e[sFr.idx & 31] = (code << 24) | (arg & 0xFFFFFF);
    sFr.idx++;
}
#define STEP(n) (watchdog_hw->scratch[1] = (n), gIgmProgress++, igmFr(0x01, (n)))
#define LOGSTEP(n) (watchdog_hw->scratch[2] = (watchdog_hw->scratch[2] & ~0xFFu) | (u32)(n))
#define LASTCMD(n) (watchdog_hw->scratch[3] = 0xC0000000u | (u32)(n), igmFr(0x10, (n)))

// All the work on the sd card (FatFs, the log) and the main loop itself run on a stack of their own in main memory:
// the stack of the start ends at 0x20042000 with only 464 bytes before the functions of scratch y (the cause of the
// first hangs of the reader), and the call chain of a write to the card is deeper than that. The stack is painted at
// the start, and how far the paint is gone tells the deepest use.
#define BIG_STACK_SIZE 6144
static u8 sBigStack[BIG_STACK_SIZE] __attribute__((aligned(8)));

static bool onBigStack(void)
{
    u32 sp;
    __asm volatile("mov %0, sp" : "=r"(sp));
    return sp > (u32)sBigStack && sp <= (u32)sBigStack + BIG_STACK_SIZE;
}

static void runOnBigStack(void (*fn)(void))
{
    if (onBigStack())
    {
        fn();
        return;
    }
    // r4 keeps the old sp over the call (a callee saved register); the compiler is told it is used
    u32 top = ((u32)sBigStack + BIG_STACK_SIZE) & ~7u;
    __asm volatile(
        "mov r4, sp\n"
        "mov sp, %0\n"
        "blx %1\n"
        "mov sp, r4\n"
        : "+l"(top), "+l"(fn)
        :
        : "r2", "r3", "r4", "r12", "lr", "memory", "cc");
}

static void startHangTick(void);

// The main loop, called once from main(): paints the stack, moves sp to it and never returns.
extern "C" void ntrc_igmRunLoopOnBigStack(void (*loop)(void))
{
    memset(sBigStack, 0xA5, sizeof(sBigStack));
    startHangTick();
    const u32 top = ((u32)sBigStack + BIG_STACK_SIZE) & ~7u;
    __asm volatile("mov sp, %0\n bx %1\n" : : "r"(top), "r"(loop));
    __builtin_unreachable();
}

// the bytes of the big stack that were used at most
static u32 stackUsed(void)
{
    u32 i = 0;
    while (i < BIG_STACK_SIZE && sBigStack[i] == 0xA5)
        i++;
    return BIG_STACK_SIZE - i;
}

static void watchdogFeed(void)
{
    watchdog_hw->load = 2000 * 1000 * 2; // two seconds (the counter counts down by two a tick on the rp2040)
}

static void watchdogArm(void)
{
    // the power saving (powerSaving.c) switches the clock of the watchdog off while the chip is awake and while it
    // sleeps: the watchdog never counted, which is why no hang was ever reset. It is on for as long as it is armed.
    hw_set_bits(&clocks_hw->wake_en1, CLOCKS_WAKE_EN1_CLK_SYS_WATCHDOG_BITS);
    hw_set_bits(&clocks_hw->sleep_en1, CLOCKS_SLEEP_EN1_CLK_SYS_WATCHDOG_BITS);
    // (the timer too: with its clock off the time stamps of the log stood still during the work)
    hw_set_bits(&clocks_hw->wake_en1, CLOCKS_WAKE_EN1_CLK_SYS_TIMER_BITS);
    watchdog_start_tick(12); // 12 MHz crystal: the counter of the watchdog runs only when its tick runs
    psm_hw->wdsel = PSM_WDSEL_BITS & ~(PSM_WDSEL_ROSC_BITS | PSM_WDSEL_XOSC_BITS);
    watchdogFeed();
    watchdog_hw->ctrl |= WATCHDOG_CTRL_ENABLE_BITS;
}

static void watchdogDisarm(void)
{
    watchdog_hw->ctrl &= ~WATCHDOG_CTRL_ENABLE_BITS;
}

// The DS writes to the same card (its own FAT driver) while this side keeps a sector of the FAT or of a directory in its
// window: written back later, that sector would undo what the DS did. So the window is dropped before every use
// (it is clean then: every file here is closed after its write, which writes the window).
static void fsForgetCache(void)
{
    if (sFatFs.wflag == 0)
        sFatFs.winsect = (LBA_t)(~(LBA_t)0);
}

// The card is the DS's while a game runs: the game reads it through this firmware at any moment, and a write of the
// main loop at the same time gave the game (and the launcher) wrong sectors (test/sd shows it; a FAT got a directory
// sector twice, games froze after the reader). So the main loop writes the card only inside a session of the reader,
// while the DS waits for the answer to OPEN or to a move: the game is paused then and reads nothing. Every other line
// waits in RAM and goes out with the next session.
static bool sCardWindow;           // inside doOpen / doMove
static char sLogRam[4096];         // lines that wait for the next session
static u32 sLogRamUsed;
static u32 sLogRamLost;            // bytes that found no room

static void logWrite(const char* text, u32 length)
{
    fsForgetCache();
    LOGSTEP(1);
    if (f_open(&sLogFile, "0:/igm.log", FA_WRITE | FA_OPEN_APPEND) != FR_OK)
    {
        LOGSTEP(0);
        return;
    }
    LOGSTEP(2);
    gIgmProgress++;
    UINT written;
    f_write(&sLogFile, text, (UINT)length, &written);
    LOGSTEP(3);
    f_close(&sLogFile);
    LOGSTEP(0);
    watchdogFeed();
}

// what waited in RAM goes to the card (only in the window)
static void logFlush(void)
{
    if (!sCardWindow || !sIsSdCardMounted || sLogRamUsed == 0)
        return;
    if (sLogRamLost)
    {
        char note[64];
        int n = snprintf(note, sizeof(note), "(%u bytes of the log were lost: no room while the game ran)\n",
            (unsigned)sLogRamLost);
        logWrite(note, (u32)n);
        sLogRamLost = 0;
    }
    logWrite(sLogRam, sLogRamUsed);
    sLogRamUsed = 0;
}

static void logAppend(const char* line)
{
    const u32 length = (u32)strlen(line);
    if (sCardWindow && sIsSdCardMounted)
    {
        logFlush();
        logWrite(line, length);
        return;
    }
    if (sLogRamUsed + length <= sizeof(sLogRam))
    {
        memcpy(sLogRam + sLogRamUsed, line, length);
        sLogRamUsed += length;
    }
    else
    {
        sLogRamLost += length;
    }
}

static bool sQuiet; // the self test keeps the log short: only what it writes itself (stLog) goes in

static void logV(const char* fmt, va_list args)
{
    static char text[176]; // static: the stack of the main loop is small
    int n = snprintf(text, sizeof(text), "%8u fw: ", (unsigned)(time_us_32() / 1000));
    n += vsnprintf(text + n, sizeof(text) - n - 2, fmt, args);
    if (n > (int)sizeof(text) - 2)
        n = (int)sizeof(text) - 2;
    text[n++] = '\n';
    text[n] = 0;
    logAppend(text);
}

static void igmLog(const char* fmt, ...)
{
    if (sQuiet)
        return;
    va_list args;
    va_start(args, fmt);
    logV(fmt, args);
    va_end(args);
}

static void stLog(const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    logV(fmt, args);
    va_end(args);
}

// the records the DS sent: all that are waiting go to the card in one write (a write is 30 to 50 ms; the card is busy
// for the game that long)
static void logDrain(void)
{
    static char batch[1024];
    while (sLogTail != sLogHead)
    {
        STEP(0x50);
        u32 used = 0;
        while (sLogTail != sLogHead && used + 180 <= sizeof(batch))
        {
            const u32* slot = sLogRing[sLogTail];
            int n = snprintf(batch + used, 120, "%8u ds:", (unsigned)(time_us_32() / 1000));
            u32 count = slot[1] > 14 ? 14 : slot[1];
            for (u32 i = 0; i < count && n < 100; i++)
                n += snprintf(batch + used + n, 120 - n, " %08X", (unsigned)slot[2 + i]);
            if (n > 118)
                n = 118;
            batch[used + n++] = '\n';
            used += n;
            sLogTail = (sLogTail + 1) & 15;
        }
        batch[used] = 0;
        logAppend(batch);
        watchdogFeed();
    }
}

extern "C" void __time_critical_func(ntrc_igmLogCmd0)(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
    LASTCMD(0x12);
    ntrc_beginRead(pio, 512);
    ntrc_finishGameNoScrambleCmd0(romEmu);
}

static void __time_critical_func(logPayloadComplete)(ntr_rom_emu_t* romEmu)
{
    sCntLog++;
    if (sLogStage[0] == 0x4C4D4749u) // 'IGML'
    {
        const u8 next = (sLogHead + 1) & 15;
        if (next != sLogTail)
        {
            memcpy(sLogRing[sLogHead], sLogStage, 64);
            sLogHead = next;
        }
    }
}

extern "C" void __time_critical_func(ntrc_igmLogCmd1)(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
    LASTCMD(0x13);
    ntrc_finishGameNoScrambleCmd1WithReadPayload(romEmu, sLogStage, 512, logPayloadComplete);
}

static u32 stackPointer(void)
{
    u32 sp;
    __asm volatile("mov %0, sp" : "=r"(sp));
    return sp;
}

static volatile u8 sState = IGM_VIEW_NONE;
static volatile u8 sError = IGM_VE_OK;
static volatile u16 sSeq;
static volatile bool sOpenPending;
static volatile bool sMovePending;
static volatile bool sClosePending;
static volatile u32 sMove, sMoveArg;
static volatile u32 sViewPercent, sViewKiB;

// ------------------------------------------------------------------- OPEN
extern "C" void __time_critical_func(ntrc_igmOpenCmd0)(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
    LASTCMD(0x14);
    ntrc_beginRead(pio, 512);
    ntrc_finishGameNoScrambleCmd0(romEmu);
}

static void __time_critical_func(openPayloadComplete)(ntr_rom_emu_t* romEmu)
{
    sCntOpen++;
    if (sState == IGM_VIEW_BUSY)
        return;
    sError = IGM_VE_OK;
    sState = IGM_VIEW_BUSY;
    sSeq++;
    sOpenPending = true;
}

extern "C" void __time_critical_func(ntrc_igmOpenCmd1)(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
    LASTCMD(0x15);
    ntrc_finishGameNoScrambleCmd1WithReadPayload(romEmu, sOpenBuf, 512, openPayloadComplete);
}

// ------------------------------------------------------------------- VIEW
extern "C" void __time_critical_func(ntrc_igmViewCmd0)(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
    LASTCMD(0x16);
    ntrc_finishGameNoScrambleCmd0(romEmu);
}

extern "C" void __time_critical_func(ntrc_igmViewCmd1)(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
    LASTCMD(0x17);
    ntrc_noPayload(pio);
    sCntView++;
    if (sState == IGM_VIEW_READY)
    {
        sMove = (romEmu->cmd0 >> 16) & 0xF;
        sMoveArg = word;
        sState = IGM_VIEW_BUSY;
        sSeq++;
        sMovePending = true;
    }
    ntrc_finishGameNoScrambleCmd1(romEmu);
}

// ------------------------------------------------------------------ STATUS
extern "C" void __time_critical_func(ntrc_igmStatusCmd0)(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
    LASTCMD(0x18);
    if ((word & 0xFF) >= 0xF0)
    {
        // a mark of the arm7 of the loader: it needs no block of memory, only a command. The log gets a line, nothing else
        // changes (at most 64 of them: a game that stands in a loop would fill the log)
        static u32 marks;
        if (marks < 64)
        {
            marks++;
            const u8 next = (sLogHead + 1) & 15;
            if (next != sLogTail)
            {
                u32* slot = sLogRing[sLogHead];
                slot[0] = 0x4C4D4749u; // 'IGML'
                slot[1] = 2;
                slot[2] = 0x4B52414Du; // 'MARK'
                slot[3] = (word >> 8) & 0xFFFF;
                sLogHead = next;
                // behind each mark the count of the reads of the game: when it goes up between two marks the game
                // is running, when it stands the game is stopped
                const u8 next2 = (sLogHead + 1) & 15;
                if (next2 != sLogTail)
                {
                    u32* slot2 = sLogRing[sLogHead];
                    slot2[0] = 0x4C4D4749u; // 'IGML'
                    slot2[1] = 2;
                    slot2[2] = 0x51455252u; // 'RREQ'
                    slot2[3] = gSdRomReqs;
                    sLogHead = next2;
                }
            }
        }
        ntrc_beginWrite(pio, 4);
        ntrc_writeWord(pio, 0);
        ntrc_finishGameNoScrambleCmd0(romEmu);
        return;
    }
    u32 value;
    switch (word & 0xFF)
    {
        case 0: value = ((u32)sState << 24) | ((u32)sError << 16) | sSeq; break;
        case 1: value = sView.line_start[0]; break;
        case 2: value = sView.next; break;
        case 3: value = (sViewPercent << 24) | (sViewKiB & 0xFFFFFF); break;
        default: value = 0; break;
    }
    sCntStatus++;
    if ((word & 0xFF) == 0)
        sLastStatus = value;
    ntrc_beginWrite(pio, 4);
    ntrc_writeWord(pio, value);
    ntrc_finishGameNoScrambleCmd0(romEmu);
}

extern "C" void __time_critical_func(ntrc_igmStatusCmd1)(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
    LASTCMD(0x19);
    ntrc_finishGameNoScrambleCmd1(romEmu);
}

// -------------------------------------------------------------------- PAGE
extern "C" void __time_critical_func(ntrc_igmPageCmd0)(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
    LASTCMD(0x1A);
    const u32 block = word & 0xFFFFF;
    sCntPage++;
    ntrc_beginWrite(pio, 512);
    if (sState == IGM_VIEW_READY && block < PAGE_BLOCKS)
    {
        ntrc_dmaToBus(&sPage[block * 512], 512);
    }
    else
    {
        // the DS gets its 512 bytes anyway, or the transfer hangs
        memset(sOpenBuf, 0, sizeof(sOpenBuf));
        ntrc_dmaToBus(sOpenBuf, 512);
    }
    ntrc_finishGameNoScrambleCmd0(romEmu);
}

extern "C" void __time_critical_func(ntrc_igmPageCmd1)(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
    LASTCMD(0x1B);
    ntrc_finishGameNoScrambleCmd1(romEmu);
}

// ------------------------------------------------------------------- CLOSE
extern "C" void __time_critical_func(ntrc_igmCloseCmd0)(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
    LASTCMD(0x1C);
    ntrc_finishGameNoScrambleCmd0(romEmu);
}

extern "C" void __time_critical_func(ntrc_igmCloseCmd1)(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
    LASTCMD(0x1D);
    ntrc_noPayload(pio);
    sCntClose++;
    sClosePending = true;
    ntrc_finishGameNoScrambleCmd1(romEmu);
}

// -------------------------------------------------------------- main loop
// the byte at off of the file, through a window of it (as guide_getb of SuperFW does)
static int getByte(void* ctx, u32 off)
{
    if (off - sWindowOffset >= sWindowLength)
    {
        const u32 back = off < sWindowOffset ? WINDOW_SIZE - 128 : 128;
        const u32 base = off > back ? off - back : 0;
        UINT read = 0;
        if (f_lseek(&sFile, base) != FR_OK || f_read(&sFile, sWindow, WINDOW_SIZE, &read) != FR_OK)
            read = 0;
        sWindowOffset = base;
        sWindowLength = read;
        if (off - sWindowOffset >= sWindowLength)
            return 0;
    }
    return sWindow[off - sWindowOffset];
}

static bool isUtf8(const u8* b, u32 len)
{
    u32 i = 0;
    while (i < len)
    {
        const u8 c = b[i];
        const u32 l = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 && c >= 0xC2 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 && c <= 0xF4 ? 4 : 0;
        if (!l)
            return false;
        for (u32 k = 1; k < l; k++)
        {
            if (i + k >= len)
                return true; // cut by the end of the window
            if ((b[i + k] & 0xC0) != 0x80)
                return false;
        }
        i += l;
    }
    return true;
}

static void closeFile(void)
{
    if (sFileOpen)
    {
        f_close(&sFile);
        sFileOpen = false;
    }
    sWindowLength = 0;
}

static void draw(void)
{
    igm_draw_view(&sFont, &sSrc, sStart, sTop, sName, sPage, &sView);
    igmLog("stack: used %u of %u, first words %08X %08X", (unsigned)stackUsed(), (unsigned)BIG_STACK_SIZE,
        (unsigned)*(volatile u32*)&sBigStack[0], (unsigned)*(volatile u32*)&sBigStack[32]);
    const u32 span = sSrc.len > sStart ? sSrc.len - sStart : 1;
    sViewPercent = igm_percent(sTop - sStart, span);
    sViewKiB = sSrc.len >> 10;
}

static void fail(u8 error)
{
    igmLog("fail %u", (unsigned)error);
    closeFile();
    sError = error;
    sState = IGM_VIEW_ERROR;
}

// ---- the reading place of each text, kept in 0:/igm.pos: records of {hash of the path, size of the file, offset of
// the top line}. The size tells that the text changed (then the place is not used).
#define POS_MAX 100
typedef struct
{
    u32 key, len, top;
} pos_rec_t;
static pos_rec_t sPosTable[POS_MAX];
static u32 sPosCount;
static FIL sPosFile;
static u32 sPosKey, sPosOpenTop;

static u32 pathHash(const char* p)
{
    u32 h = 2166136261u;
    while (*p)
        h = (h ^ (u8)*p++) * 16777619u;
    return h ? h : 1;
}

static void posLoad(void)
{
    fsForgetCache();
    sPosCount = 0;
    if (!sIsSdCardMounted || f_open(&sPosFile, "0:/igm.pos", FA_READ) != FR_OK)
        return;
    UINT n = 0;
    if (f_read(&sPosFile, sPosTable, sizeof(sPosTable), &n) == FR_OK)
        sPosCount = n / sizeof(pos_rec_t);
    f_close(&sPosFile);
}

static bool posFind(u32 key, u32 len, u32* top)
{
    for (u32 i = 0; i < sPosCount; i++)
    {
        if (sPosTable[i].key == key && sPosTable[i].len == len)
        {
            *top = sPosTable[i].top;
            return true;
        }
    }
    return false;
}

static void posSave(u32 key, u32 len, u32 top)
{
    posLoad();
    u32 n = 0;
    for (u32 i = 0; i < sPosCount; i++) // the old record of this text goes
        if (sPosTable[i].key != key)
            sPosTable[n++] = sPosTable[i];
    if (n >= POS_MAX) // the oldest goes
    {
        memmove(&sPosTable[0], &sPosTable[1], (POS_MAX - 1) * sizeof(pos_rec_t));
        n = POS_MAX - 1;
    }
    sPosTable[n].key = key;
    sPosTable[n].len = len;
    sPosTable[n].top = top;
    n++;
    if (f_open(&sPosFile, "0:/igm.pos", FA_WRITE | FA_CREATE_ALWAYS) != FR_OK)
        return;
    UINT written;
    f_write(&sPosFile, sPosTable, n * sizeof(pos_rec_t), &written);
    f_close(&sPosFile);
}

// every line is an open of the file for appending (the end is found through the chain of clusters): a long log is slow,
// so it starts again when it passed 64 KiB. Done in the first session, not at the start (the game is paused then).
static void logTrim(void)
{
    static bool done;
    if (done || !sIsSdCardMounted)
        return;
    done = true;
    fsForgetCache();
    if (f_open(&sLogFile, "0:/igm.log", FA_READ) == FR_OK)
    {
        const bool tooLong = f_size(&sLogFile) > 64 * 1024;
        f_close(&sLogFile);
        if (tooLong && f_open(&sLogFile, "0:/igm.log", FA_WRITE | FA_CREATE_ALWAYS) == FR_OK)
            f_close(&sLogFile);
    }
}

static void doOpen(void)
{
    STEP(0x10);
    logTrim();
    fsForgetCache();
    closeFile();
    igmLog("open requested, sp %08X, bss end %08X", (unsigned)stackPointer(), (unsigned)(u32)&__bss_end__);
    STEP(0x11);
    const char* magic = (const char*)sOpenBuf;
    if (memcmp(magic, "IGMS", 4) != 0)
        return fail(IGM_VE_PARAM);
    char* path = (char*)sOpenBuf + 8;
    path[512 - 9] = 0;
    if (!sFontOk && !(sFontOk = igm_font_open(&sFont, gIgmFont, (u32)gIgmFontSize)))
        return fail(IGM_VE_PARAM);
    STEP(0x12);
    igmLog("font ok: %u glyphs", (unsigned)sFont.count);
    STEP(0x13);
    if (!sIsSdCardMounted)
        return fail(IGM_VE_NOSD);
    // a drive prefix ("fat:/x" of libfat, "sd:/x") is not what FatFs knows: the path from the first slash on
    const char* shortPath = path;
    for (const char* q = path; *q != 0 && *q != '/'; q++)
    {
        if (*q == ':')
        {
            shortPath = q + 1;
            break;
        }
    }
    STEP(0x14);
    FRESULT openResult = f_open(&sFile, shortPath, FA_READ);
    STEP(0x15);
    igmLog("f_open '%s' -> %d", shortPath, (int)openResult);
    if (openResult != FR_OK)
        return fail(IGM_VE_NOFILE);
    sFileOpen = true;

    UINT read = 0;
    if (f_read(&sFile, sWindow, WINDOW_SIZE, &read) != FR_OK)
        return fail(IGM_VE_NOFILE);
    // UTF-16 and anything that is not UTF-8 are not shown (the reader of SuperFW refuses them as well)
    if ((read >= 2 && ((sWindow[0] == 0xFF && sWindow[1] == 0xFE) || (sWindow[0] == 0xFE && sWindow[1] == 0xFF))) ||
        !isUtf8(sWindow, read))
        return fail(IGM_VE_ENCODING);
    sWindowOffset = 0;
    sWindowLength = read;
    sSrc.getb = getByte;
    sSrc.ctx = nullptr;
    sSrc.len = f_size(&sFile);
    STEP(0x16);
    igmLog("read %u bytes, size %u, utf8 ok", (unsigned)read, (unsigned)sSrc.len);
    STEP(0x17);
    sStart = (read >= 3 && sWindow[0] == 0xEF && sWindow[1] == 0xBB && sWindow[2] == 0xBF) ? 3 : 0;
    sTop = sStart;
    sPosKey = pathHash(shortPath);
    posLoad();
    u32 savedTop = 0;
    if (posFind(sPosKey, sSrc.len, &savedTop) && savedTop > sStart && savedTop < sSrc.len)
    {
        sTop = savedTop;
        igmLog("place restored: %u", (unsigned)savedTop);
    }
    sPosOpenTop = sTop;
    const char* base = path;
    for (const char* p = path; *p; p++)
        if (*p == '/')
            base = p + 1;
    strncpy(sName, base, sizeof(sName) - 1);
    sName[sizeof(sName) - 1] = 0;
    STEP(0x18);
    igmLog("drawing the first page, sp %08X", (unsigned)stackPointer());
    STEP(0x19);
    draw();
    STEP(0x1A);
    igmLog("drawn: next %u", (unsigned)sView.next);
    STEP(0x1B);
    sError = IGM_VE_OK;
    sState = IGM_VIEW_READY;
}

static u32 prevLine(u32 off)
{
    const u32 p = igm_prev_line(&sFont, &sSrc, off, IGM_TEXT_W);
    return p < sStart ? sStart : p;
}

static void doMove(void)
{
    STEP(0x30);
    const u32 move = sMove, arg = sMoveArg;
    igmLog("move %u arg %u, top %u", (unsigned)move, (unsigned)arg, (unsigned)sTop);
    const u32 len = sSrc.len;
    const u32 step = (len - sStart) / 10 ? (len - sStart) / 10 : 1;
    switch (move)
    {
        case IGM_MOVE_LINE_DOWN:
            if (sView.next < len && IGM_ROWS > 1)
                sTop = sView.line_start[1];
            break;
        case IGM_MOVE_LINE_UP:
            if (sTop > sStart)
                sTop = prevLine(sTop);
            break;
        case IGM_MOVE_SCREEN_DOWN:
            if (sView.next < len)
                sTop = sView.next;
            break;
        case IGM_MOVE_SCREEN_UP:
            for (u32 i = 0; i < IGM_ROWS && sTop > sStart; i++)
                sTop = prevLine(sTop);
            break;
        case IGM_MOVE_START:
            sTop = sStart;
            break;
        case IGM_MOVE_END:
        {
            u32 t = len;
            for (u32 i = 0; i < IGM_ROWS && t > sStart; i++)
                t = prevLine(t);
            sTop = t;
            break;
        }
        case IGM_MOVE_PERCENT:
        case IGM_MOVE_TENTH_BACK:
        case IGM_MOVE_TENTH_ON:
        {
            u32 t;
            if (move == IGM_MOVE_PERCENT)
                t = sStart + (u32)(((u64)(len - sStart) * (arg > 100 ? 100 : arg)) / 100);
            else if (move == IGM_MOVE_TENTH_BACK)
                t = sTop > sStart + step ? sTop - step : sStart;
            else
                t = sTop + step < len ? sTop + step : (len ? len - 1 : 0);
            t = igm_para_start(&sSrc, t, 4096);
            sTop = t > sStart ? t : sStart;
            break;
        }
        default:
            break; // a redraw
    }
    STEP(0x31);
    draw();
    STEP(0x32);
    igmLog("moved: top %u next %u", (unsigned)sTop, (unsigned)sView.next);
    // the reading place is kept now, while the DS waits: at the close the game runs again
    if (sTop != sPosOpenTop)
    {
        posSave(sPosKey, sSrc.len, sTop);
        sPosOpenTop = sTop;
    }
    sState = IGM_VIEW_READY;
}

// ---- the end of a session: the place is kept, the file closed
static void doClose(void)
{
    const bool wasOpen = sFileOpen || sState != IGM_VIEW_NONE;
    if (wasOpen)
        igmLog("close requested");
    STEP(0x41);
    // (the place was saved after the last move: nothing is written to the card here, the game runs again)
    STEP(0x43);
    closeFile();
    STEP(0x42);
    sState = IGM_VIEW_NONE;
    if (wasOpen)
        igmLog("closed, no session; stack used %u", (unsigned)stackUsed());
}

// ---- the self test: when 0:/igm.selftest starts with RUN (the second line is the path of a text) the firmware opens
// the text five seconds after the start and goes through every kind of move and a few hundred jumps by itself, the way
// the DS would ask, then through the memory of the place and the errors of a missing file. Nothing of the DS is needed.
// The file is made STARTED before the run and DONE after it, so a crash cannot make it run again at every start.
// The log gets the summary; what went on in the last steps before a crash is in the flight recorder.
static bool sSelfTestChecked;
static u32 sStRng, sStFails, sStSteps, sStMaxUs;

static u32 stRnd(void)
{
    sStRng = sStRng * 1664525u + 1013904223u;
    return sStRng >> 8;
}

static void stFail(const char* what, u32 a, u32 b)
{
    sStFails++;
    stLog("SELFTEST FAIL %s %u %u (step %u)", what, (unsigned)a, (unsigned)b, (unsigned)sStSteps);
}

static void stMove(u32 move, u32 arg)
{
    sStSteps++;
    igmFr(0x20, (sStSteps << 8) | move);
    if (sStSteps % 25 == 1)
        stLog("st %u: move %u arg %u top %u", (unsigned)sStSteps, (unsigned)move, (unsigned)arg, (unsigned)sTop);
    sMove = move;
    sMoveArg = arg;
    const u32 t0 = time_us_32();
    doMove();
    const u32 dt = time_us_32() - t0;
    if (dt > sStMaxUs)
        sStMaxUs = dt;
    if (sState != IGM_VIEW_READY)
        stFail("state", sState, move);
    if (sTop < sStart || sTop > sSrc.len)
        stFail("top", sTop, move);
    if (sView.next < sTop)
        stFail("next", sView.next, sTop);
    // the DS may need the card meanwhile (the launcher reads it while this runs)
    ntrc_sdStartDeferred();
    gSdCard.Update();
    watchdogFeed();
}

static bool stOpen(const char* path)
{
    memset(sOpenBuf, 0, sizeof(sOpenBuf));
    memcpy(sOpenBuf, "IGMS", 4);
    strncpy((char*)sOpenBuf + 8, path, 512 - 9);
    sError = IGM_VE_OK;
    sState = IGM_VIEW_BUSY;
    doOpen();
    return sState == IGM_VIEW_READY;
}

static void stMarker(const char* head, const char* path)
{
    static char text[300];
    snprintf(text, sizeof(text), "%s\n%s\n", head, path);
    if (f_open(&sPosFile, "0:/igm.selftest", FA_WRITE | FA_CREATE_ALWAYS) != FR_OK)
        return;
    UINT written;
    f_write(&sPosFile, text, (UINT)strlen(text), &written);
    f_close(&sPosFile);
}

static void selfTestRun(const char* path)
{
    stLog("SELFTEST begin: %s (unaligned reads so far %u)", path, (unsigned)gSdUnalignedCount);
    sStFails = sStSteps = sStMaxUs = 0;
    sStRng = 0x1234567;
    const u32 t0 = time_us_32();
    if (!stOpen(path))
    {
        stLog("SELFTEST FAIL open: error %u", (unsigned)sError);
        return;
    }
    sQuiet = true;
    // every kind of move, in an order that goes to both ends of the text and back
    static const u8 seq[][2] = {{1, 0}, {1, 0}, {2, 0}, {3, 0}, {4, 0}, {5, 0}, {6, 0}, {3, 0}, {4, 0}, {10, 0},
        {9, 0}, {10, 0}, {10, 0}, {9, 0}, {7, 0}, {7, 7}, {7, 53}, {7, 99}, {7, 100}, {6, 0}, {4, 0}, {2, 0}, {5, 0},
        {0, 0}};
    for (u32 i = 0; i < sizeof(seq) / sizeof(seq[0]); i++)
        stMove(seq[i][0], seq[i][1]);
    // jumps to places of every alignment
    static const u8 kinds[] = {7, 9, 10, 3, 4, 2, 1, 6, 5, 9, 10};
    for (u32 i = 0; i < 200; i++)
    {
        const u32 k = kinds[stRnd() % sizeof(kinds)];
        stMove(k, k == 7 ? stRnd() % 101 : 0);
    }
    // the memory of the place: leave at 40 %, come back to the same line
    stMove(7, 40);
    const u32 topA = sTop;
    doClose();
    if (!stOpen(path))
        stFail("reopen", sError, 0);
    else if (topA > sStart && sTop != topA)
        stFail("place", sTop, topA);
    // and the reader starts at the top again for the real use
    sTop = sStart;
    sPosOpenTop = 0xFFFFFFFFu;
    doClose();
    // a text that is not there
    if (stOpen("/igm-no-such-file.txt") || sError != IGM_VE_NOFILE)
        stFail("missing file", sError, 0);
    sState = IGM_VIEW_NONE;
    sQuiet = false;
    stLog("SELFTEST %s: %u steps, %u ms, longest step %u ms, unaligned reads %u, stack used %u, fails %u",
        sStFails ? "FAIL" : "PASS", (unsigned)sStSteps, (unsigned)((time_us_32() - t0) / 1000),
        (unsigned)(sStMaxUs / 1000), (unsigned)gSdUnalignedCount, (unsigned)stackUsed(), (unsigned)sStFails);
}

// Called before the first open of the reader after the start: the game is paused then, the DS does not read the card.
// The request of the DS (in sOpenBuf) is kept over the test and worked on afterwards.
static void selfTestPoll(void)
{
    if (sSelfTestChecked || !sIsSdCardMounted)
        return;
    sSelfTestChecked = true;
    static char text[300];
    UINT n = 0;
    fsForgetCache();
    if (f_open(&sPosFile, "0:/igm.selftest", FA_READ) != FR_OK)
        return;
    f_read(&sPosFile, text, sizeof(text) - 1, &n);
    f_close(&sPosFile);
    text[n] = 0;
    if (strncmp(text, "RUN", 3) != 0)
        return;
    char* path = strchr(text, '\n');
    if (!path)
        return;
    path++;
    for (char* q = path; *q; q++)
        if (*q == '\r' || *q == '\n')
            *q = 0;
    static u32 savedOpen[512 / 4];
    memcpy(savedOpen, sOpenBuf, sizeof(savedOpen));
    stMarker("STARTED", path);
    selfTestRun(path);
    stMarker("DONE", path);
    memcpy(sOpenBuf, savedOpen, sizeof(savedOpen));
    sError = IGM_VE_OK;
    sState = IGM_VIEW_BUSY; // the open of the DS is still waiting
}

// A line every half second while there is a session or something came: the firmware is alive, and what it got.
static u32 sHeartbeatMs, sHeartbeatSignature;

static void heartbeat(void)
{
    const u32 signature = sCntOpen + sCntView + sCntStatus + sCntPage + sCntClose + sCntLog + sState * 1000003u;
    const u32 now = time_us_32() / 1000;
    if ((sState != IGM_VIEW_NONE || signature != sHeartbeatSignature) && now - sHeartbeatMs >= 2000)
    {
        igmLog("hb st %u er %u sq %u | open %u view %u stat %u page %u close %u log %u | last stat %08X | defer %u unaligned %u stack %u",
            (unsigned)sState, (unsigned)sError, (unsigned)sSeq, (unsigned)sCntOpen, (unsigned)sCntView,
            (unsigned)sCntStatus, (unsigned)sCntPage, (unsigned)sCntClose, (unsigned)sCntLog, (unsigned)sLastStatus, (unsigned)gSdDeferCount, (unsigned)gSdUnalignedCount, (unsigned)stackUsed());
        sHeartbeatMs = now;
        sHeartbeatSignature = signature;
    }
}

// ---- a fault of the cpu: where it was is kept in the scratch registers of the watchdog, the chip is reset by the
// watchdog and reports it in the log when it starts again
#define IGM_FAULT_MAGIC 0x48465254u // 'HFRT'

extern "C" __attribute__((used)) void igmFaultC(u32* frame)
{
    watchdog_hw->scratch[0] = IGM_FAULT_MAGIC;
    watchdog_hw->scratch[1] = frame[6]; // pc
    watchdog_hw->scratch[2] = frame[5]; // lr
    // (scratch 3 keeps the last command of the pio irq or the busy-card marker: more useful than r0)
    psm_hw->wdsel = PSM_WDSEL_BITS & ~(PSM_WDSEL_ROSC_BITS | PSM_WDSEL_XOSC_BITS);
    watchdog_hw->ctrl = WATCHDOG_CTRL_TRIGGER_BITS;
    for (;;)
    {
    }
}

__attribute__((naked)) static void igmFault(void)
{
    __asm volatile("mrs r0, msp\n ldr r1, =igmFaultC\n bx r1\n .ltorg\n");
}

extern "C" void ntrc_igmInstallFaultHandler(void)
{
    volatile u32* vectors = (volatile u32*)scb_hw->vtor;
    vectors[3] = (u32)igmFault; // hard fault
}

// ---- a hang is found by the processor itself: every 50 ms the system tick looks whether the work of the main loop
// moved on. It runs when the main loop is stuck (not when the interrupts are masked: the watchdog is for that), takes
// the pc and lr of what was interrupted from the stack and resets the chip, the log tells them after the start.
#define IGM_HANG_MAGIC 0x474E4148u // 'HANG'
#define SYST_CSR (*(volatile u32*)0xE000E010)
#define SYST_RVR (*(volatile u32*)0xE000E014)
#define SYST_CVR (*(volatile u32*)0xE000E018)

extern "C" __attribute__((used)) void igmTickC(u32* frame)
{
    static u32 lastProgress, still;
    (void)SYST_CSR; // reading clears the flag of the count
    if (!(sBusy || sState == IGM_VIEW_BUSY))
    {
        still = 0;
        return;
    }
    if (gIgmProgress != lastProgress)
    {
        lastProgress = gIgmProgress;
        still = 0;
        return;
    }
    if (++still < 40) // two seconds without a step
        return;
    watchdog_hw->scratch[0] = IGM_HANG_MAGIC;
    watchdog_hw->scratch[1] = frame[6]; // pc of what was interrupted
    watchdog_hw->scratch[2] = frame[5]; // its lr
    psm_hw->wdsel = PSM_WDSEL_BITS & ~(PSM_WDSEL_ROSC_BITS | PSM_WDSEL_XOSC_BITS);
    watchdog_hw->ctrl = WATCHDOG_CTRL_TRIGGER_BITS;
    for (;;)
    {
    }
}

__attribute__((naked)) static void igmTick(void)
{
    __asm volatile("mrs r0, msp\n ldr r1, =igmTickC\n bx r1\n .ltorg\n");
}

static void startHangTick(void)
{
    // the clocks of the watchdog and of the timer are off in the power saving: the reset and the time stamps need them
    hw_set_bits(&clocks_hw->wake_en1, CLOCKS_WAKE_EN1_CLK_SYS_WATCHDOG_BITS | CLOCKS_WAKE_EN1_CLK_SYS_TIMER_BITS);
    hw_set_bits(&clocks_hw->sleep_en1, CLOCKS_SLEEP_EN1_CLK_SYS_WATCHDOG_BITS);
    watchdog_start_tick(12);
    volatile u32* vectors = (volatile u32*)scb_hw->vtor;
    vectors[15] = (u32)igmTick; // system tick
    if (vectors[15] != (u32)igmTick)
        return; // the table is not in ram: no tick, rather than a tick nobody answers
    SYST_RVR = 10 * 1000 * 1000 - 1; // 50 ms at 200 MHz
    SYST_CVR = 0;
    SYST_CSR = 7; // enable, interrupt, the clock of the processor
}

// After the start: when the last stop was a fault, the log says where
static void bootReportWork(void)
{
    bool afterReset = true;
    if (watchdog_hw->scratch[0] == IGM_HANG_MAGIC)
    {
        igmLog("RESET AFTER A HANG: pc %08X lr %08X (see the map), last cmd %08X, reason %u",
            (unsigned)watchdog_hw->scratch[1], (unsigned)watchdog_hw->scratch[2], (unsigned)watchdog_hw->scratch[3],
            (unsigned)watchdog_hw->reason);
        watchdog_hw->scratch[0] = 0;
    }
    else if (watchdog_hw->scratch[0] == IGM_FAULT_MAGIC)
    {
        igmLog("RESET AFTER A FAULT: pc %08X lr %08X, last cmd %08X, reason %u", (unsigned)watchdog_hw->scratch[1],
            (unsigned)watchdog_hw->scratch[2], (unsigned)watchdog_hw->scratch[3], (unsigned)watchdog_hw->reason);
        watchdog_hw->scratch[0] = 0;
    }
    else if (watchdog_hw->reason & (WATCHDOG_REASON_TIMER_BITS | WATCHDOG_REASON_FORCE_BITS))
    {
        igmLog("RESET BY THE WATCHDOG: step %02X, log step %u, card wait %02X, last cmd %08X, reason %u",
            (unsigned)watchdog_hw->scratch[1], (unsigned)(watchdog_hw->scratch[2] & 0xFF),
            (unsigned)((watchdog_hw->scratch[2] >> 8) & 0xFF), (unsigned)watchdog_hw->scratch[3],
            (unsigned)watchdog_hw->reason);
    }
    else
    {
        // a plain start writes nothing: the DS (its launcher) uses the same card just now, and so far every write here
        // that was not in a session was a risk for nothing
        afterReset = false;
    }
    // what the chip did before it stopped, oldest first, eight to a line
    if (afterReset && sFr.magic == FR_MAGIC)
    {
        const u32 count = sFr.idx < 32 ? sFr.idx : 32;
        const u32 first = sFr.idx - count;
        for (u32 i = 0; i < count; i += 8)
        {
            char line[100];
            int n = snprintf(line, sizeof(line), "flight %u:", (unsigned)(first + i));
            for (u32 k = i; k < i + 8 && k < count; k++)
                n += snprintf(line + n, sizeof(line) - n, " %08X", (unsigned)sFr.e[(first + k) & 31]);
            igmLog("%s", line);
        }
    }
    // the recorder starts again
    memset(&sFr, 0, sizeof(sFr));
    sFr.magic = FR_MAGIC;
    sFrLive = true;
}

static void viewUpdateWork(void)
{
    // the whole of it is under the watchdog: a hang anywhere in the card, the log or the layout ends in a reset and a
    // report with the place
    sBusy = true;
    watchdogArm();
    STEP(0x40);
    logDrain();
    heartbeat();
    if (sClosePending)
    {
        sClosePending = false;
        doClose();
    }
    else if (sOpenPending)
    {
        sOpenPending = false;
        sCardWindow = true; // the DS waits for the answer: the card is ours
        logFlush();
        selfTestPoll();
        doOpen();
        sCardWindow = false;
    }
    else if (sMovePending)
    {
        sMovePending = false;
        sCardWindow = true;
        logFlush();
        if (sFileOpen)
            doMove();
        else
            sState = IGM_VIEW_NONE;
        sCardWindow = false;
    }
    STEP(0);
    watchdogDisarm();
    sBusy = false;
}

extern "C" void ntrc_igmViewReset(void)
{
    sClosePending = true;
    sOpenPending = false;
    sMovePending = false;
    sState = IGM_VIEW_NONE;
}

extern "C" void ntrc_igmBootReport(void)
{
    runOnBigStack(bootReportWork);
}

extern "C" void ntrc_igmViewUpdate(void)
{
    runOnBigStack(viewUpdateWork);
}
