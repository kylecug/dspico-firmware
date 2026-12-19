#include "common.h"
#include <string.h>
#include "sd/fatfs/ff.h"
#include "ntrCardRom.h"
#include "ntrCardRomGameNoScramble.h"
#include "ntrCardRomGameIgmView.h"
#include "igm/igmText.h"

// Commands (the first byte of the command, the rest of the first word is argument A, the second word B):
//   C3 OPEN    DS -> DSpico, 512 bytes: 'IGMS', flags (u32), the path of the file (UTF-8, zero ended, from byte 8)
//   C4 VIEW    request.  A = move(19..16)  B = argument of the move
//   C5 STATUS  DSpico -> DS, 4 bytes.  A = word index: 0: state<<24 | error<<16 | seq, 1: offset of the first
//              line, 2: offset of the line after the last, 3: percent<<24 | length in KiB (up to 24 bits)
//   C6 PAGE    DSpico -> DS, 512 bytes.  A = block (0..47) of the screen: 4 bits a pixel in the order of the tiles
//   C7 CLOSE   request.
// Everything that takes time is left to the main loop; the handlers run in the pio irq.

extern bool sIsSdCardMounted;
extern "C" const u8 gIgmFont[];
extern "C" const u32 gIgmFontSize;

#define PAGE_BLOCKS     (IGM_PAGE_BYTES / 512)
#define WINDOW_SIZE     1024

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
    const u32 span = sSrc.len > sStart ? sSrc.len - sStart : 1;
    sViewPercent = igm_percent(sTop - sStart, span);
    sViewKiB = sSrc.len >> 10;
}

static void fail(u8 error)
{
    closeFile();
    sError = error;
    sState = IGM_VIEW_ERROR;
}

static void doOpen(void)
{
    closeFile();
    const char* magic = (const char*)sOpenBuf;
    if (memcmp(magic, "IGMS", 4) != 0)
        return fail(IGM_VE_PARAM);
    char* path = (char*)sOpenBuf + 8;
    path[512 - 9] = 0;
    if (!sFontOk && !(sFontOk = igm_font_open(&sFont, gIgmFont, gIgmFontSize)))
        return fail(IGM_VE_PARAM);
    if (!sIsSdCardMounted)
        return fail(IGM_VE_NOSD);
    if (f_open(&sFile, path, FA_READ) != FR_OK)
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
    sStart = (read >= 3 && sWindow[0] == 0xEF && sWindow[1] == 0xBB && sWindow[2] == 0xBF) ? 3 : 0;
    sTop = sStart;
    const char* base = path;
    for (const char* p = path; *p; p++)
        if (*p == '/')
            base = p + 1;
    strncpy(sName, base, sizeof(sName) - 1);
    sName[sizeof(sName) - 1] = 0;
    draw();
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
    const u32 move = sMove, arg = sMoveArg;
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
    draw();
    sState = IGM_VIEW_READY;
}

extern "C" void ntrc_igmViewUpdate(void)
{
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
