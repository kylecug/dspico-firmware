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
extern "C" const u8 gIgmFont[];
// (an assembler constant, not a variable: its address is the size, as gDefaultRomSize of romData.h)
extern "C" const u8 gIgmFontSize[];

#define PAGE_BLOCKS     (IGM_PAGE_BYTES / 512)
#define WINDOW_SIZE     1024

// ---- how many of each command came, what the last status answer was: the heartbeat tells them
static volatile u32 sCntOpen, sCntView, sCntStatus, sCntPage, sCntClose, sCntLog, sLastStatus;

static u8 sPage[IGM_PAGE_BYTES] __attribute__((aligned(4)));
static u32 sOpenBuf[512 / 4] __attribute__((aligned(4)));
static u8 sWindow[WINDOW_SIZE];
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

// While the main loop works on a request (the sd card, the layout) the watchdog is armed: when it hangs the chip is
// reset after two seconds, and where it was stays in scratch 1 (the step of the work) and 2 (the step of a log write)
// to be told in the log after the start.
#define STEP(n) (watchdog_hw->scratch[1] = (n))
#define LOGSTEP(n) (watchdog_hw->scratch[2] = (n))

// The stack of the main loop is short: it ends at __StackTop (0x20042000) and below it lie the functions of scratch y
// (up to __scratch_y_end__), which a deeper stack overwrites (the cause of the hangs of the reader). The deepest sp
// seen is kept and told in the log.
extern "C" char __scratch_y_end__;
static u32 sMinSp = 0xFFFFFFFFu;

// All the work on the sd card (FatFs, the log) runs on a stack of its own in main memory: the call chain of a write to
// the card is deeper than the 464 bytes of the main stack, and what lies below that stack is code that is in use.
static u8 sBigStack[4096] __attribute__((aligned(8)));

static void runOnBigStack(void (*fn)(void))
{
    register u32 top __asm("r0") = ((u32)sBigStack + sizeof(sBigStack)) & ~7u;
    register void (*func)(void) __asm("r1") = fn;
    __asm volatile(
        "mov r4, sp\n"
        "mov sp, r0\n"
        "blx r1\n"
        "mov sp, r4\n"
        : "+r"(top), "+r"(func)
        :
        : "r2", "r3", "r4", "r12", "lr", "memory", "cc");
}

static inline void stackSample(void)
{
    u32 sp;
    __asm volatile("mov %0, sp" : "=r"(sp));
    if (sp < sMinSp)
        sMinSp = sp;
}

static void watchdogArm(void)
{
    watchdog_start_tick(12); // 12 MHz crystal: the counter of the watchdog runs only when its tick runs
    psm_hw->wdsel = PSM_WDSEL_BITS & ~(PSM_WDSEL_ROSC_BITS | PSM_WDSEL_XOSC_BITS);
    watchdog_hw->load = 2000 * 1000 * 2; // two seconds (the counter counts down by two a tick on the rp2040)
    watchdog_hw->ctrl |= WATCHDOG_CTRL_ENABLE_BITS;
}

static void watchdogDisarm(void)
{
    watchdog_hw->ctrl &= ~WATCHDOG_CTRL_ENABLE_BITS;
}

static void logAppend(const char* line)
{
    if (!sIsSdCardMounted)
        return;
    LOGSTEP(1);
    if (f_open(&sLogFile, "0:/igm.log", FA_WRITE | FA_OPEN_APPEND) != FR_OK)
    {
        LOGSTEP(0);
        return;
    }
    LOGSTEP(2);
    UINT written;
    f_write(&sLogFile, line, (UINT)strlen(line), &written);
    LOGSTEP(3);
    f_close(&sLogFile);
    LOGSTEP(0);
}

static void igmLog(const char* fmt, ...)
{
    static char text[176]; // static: the stack of the main loop is small (see stackReport)
    int n = snprintf(text, sizeof(text), "%8u fw: ", (unsigned)(time_us_32() / 1000));
    va_list args;
    va_start(args, fmt);
    n += vsnprintf(text + n, sizeof(text) - n - 2, fmt, args);
    va_end(args);
    text[n++] = '\n';
    text[n] = 0;
    logAppend(text);
}

// the records the DS sent
static void logDrain(void)
{
    while (sLogTail != sLogHead)
    {
        const u32* slot = sLogRing[sLogTail];
        static char text[176];
        int n = snprintf(text, sizeof(text), "%8u ds:", (unsigned)(time_us_32() / 1000));
        u32 count = slot[1] > 14 ? 14 : slot[1];
        for (u32 i = 0; i < count; i++)
            n += snprintf(text + n, sizeof(text) - n - 2, " %08X", (unsigned)slot[2 + i]);
        text[n++] = '\n';
        text[n] = 0;
        logAppend(text);
        sLogTail = (sLogTail + 1) & 15;
    }
}

extern "C" void __time_critical_func(ntrc_igmLogCmd0)(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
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
    ntrc_finishGameNoScrambleCmd1WithReadPayload(romEmu, sOpenBuf, 512, openPayloadComplete);
}

// ------------------------------------------------------------------- VIEW
extern "C" void __time_critical_func(ntrc_igmViewCmd0)(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
    ntrc_finishGameNoScrambleCmd0(romEmu);
}

extern "C" void __time_critical_func(ntrc_igmViewCmd1)(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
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
    ntrc_finishGameNoScrambleCmd1(romEmu);
}

// -------------------------------------------------------------------- PAGE
extern "C" void __time_critical_func(ntrc_igmPageCmd0)(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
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
    ntrc_finishGameNoScrambleCmd1(romEmu);
}

// ------------------------------------------------------------------- CLOSE
extern "C" void __time_critical_func(ntrc_igmCloseCmd0)(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
    ntrc_finishGameNoScrambleCmd0(romEmu);
}

extern "C" void __time_critical_func(ntrc_igmCloseCmd1)(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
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
        stackSample();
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
    stackSample();
    sMinSp = 0xFFFFFFFFu;
    igm_draw_view(&sFont, &sSrc, sStart, sTop, sName, sPage, &sView);
    stackSample();
    // the room left between the deepest sp seen and the end of the big stack
    igmLog("stack: lowest sp %08X, big stack from %08X, room %d", (unsigned)sMinSp, (unsigned)(u32)sBigStack,
        (int)sMinSp - (int)(u32)sBigStack);
    const u32 span = sSrc.len > sStart ? sSrc.len - sStart : 1;
    sViewPercent = igm_percent(sTop - sStart, span);
    sViewKiB = sSrc.len >> 10;
}

static void fail(u8 error)
{
    watchdogDisarm();
    igmLog("fail %u", (unsigned)error);
    closeFile();
    sError = error;
    sState = IGM_VIEW_ERROR;
}

static void doOpen(void)
{
    watchdogArm();
    STEP(0x10);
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
    watchdogDisarm();
}

static u32 prevLine(u32 off)
{
    const u32 p = igm_prev_line(&sFont, &sSrc, off, IGM_TEXT_W);
    return p < sStart ? sStart : p;
}

static void doMove(void)
{
    watchdogArm();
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
    sState = IGM_VIEW_READY;
    watchdogDisarm();
}

// A line every half second while there is a session or something came: the firmware is alive, and what it got.
static u32 sHeartbeatMs, sHeartbeatSignature;

static void heartbeat(void)
{
    const u32 signature = sCntOpen + sCntView + sCntStatus + sCntPage + sCntClose + sCntLog + sState * 1000003u;
    const u32 now = time_us_32() / 1000;
    if ((sState != IGM_VIEW_NONE || signature != sHeartbeatSignature) && now - sHeartbeatMs >= 2000)
    {
        igmLog("hb st %u er %u sq %u | open %u view %u stat %u page %u close %u log %u | last stat %08X",
            (unsigned)sState, (unsigned)sError, (unsigned)sSeq, (unsigned)sCntOpen, (unsigned)sCntView,
            (unsigned)sCntStatus, (unsigned)sCntPage, (unsigned)sCntClose, (unsigned)sCntLog, (unsigned)sLastStatus);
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
    watchdog_hw->scratch[3] = frame[0]; // r0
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

// After the start: when the last stop was a fault, the log says where
static void bootReportWork(void)
{
    // every line is an open of the file for appending (the end is found through the chain of clusters): a long log
    // is slow, so it starts again when it passed 64 KiB
    if (sIsSdCardMounted && f_open(&sLogFile, "0:/igm.log", FA_READ) == FR_OK)
    {
        const bool tooLong = f_size(&sLogFile) > 64 * 1024;
        f_close(&sLogFile);
        if (tooLong && f_open(&sLogFile, "0:/igm.log", FA_WRITE | FA_CREATE_ALWAYS) == FR_OK)
            f_close(&sLogFile);
    }
    if ((watchdog_hw->reason & WATCHDOG_REASON_TIMER_BITS) && watchdog_hw->scratch[0] != IGM_FAULT_MAGIC)
    {
        igmLog("RESET BY THE WATCHDOG: step %02X, log step %u", (unsigned)watchdog_hw->scratch[1],
            (unsigned)watchdog_hw->scratch[2]);
    }
    else if (watchdog_hw->scratch[0] == IGM_FAULT_MAGIC)
    {
        igmLog("RESET AFTER A FAULT: pc %08X lr %08X r0 %08X", (unsigned)watchdog_hw->scratch[1],
            (unsigned)watchdog_hw->scratch[2], (unsigned)watchdog_hw->scratch[3]);
        watchdog_hw->scratch[0] = 0;
    }
    else
    {
        igmLog("start");
    }
}

static void viewUpdateWork(void)
{
    logDrain();
    heartbeat();
    if (sClosePending)
    {
        sClosePending = false;
        closeFile();
        sState = IGM_VIEW_NONE;
        return;
    }
    if (sOpenPending)
    {
        sOpenPending = false;
        doOpen();
        return;
    }
    if (sMovePending)
    {
        sMovePending = false;
        if (sFileOpen)
            doMove();
        else
            sState = IGM_VIEW_NONE;
    }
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
