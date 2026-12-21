// Simulation of the sd commands of the DS (dldi/source/iointerface.c) against the real handlers of the firmware
// (src/ntrCardRomGameSd.cpp, copied next to the stubs by run.sh) and a simulated card.
//
// Every sector holds its number and a version in all 128 words, so a read that returns another sector, an old
// version or a mix of two is seen at once. The DS side does exactly what the dldi driver does; between two of its
// commands the main loop of the firmware runs a random number of steps (deferred reads, the card's state machine),
// and with "igm" it also uses the card itself now and then, as the log of the in-game menu does.
//
// Usage: sim_sd <seed> <operations> [igm]     exit 0: no fault; 1: a fault (the trace of the last events is printed)
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <map>
#include <string>
#include <deque>
#include "common.h"
#include "ntrCardRom.h"
#include "hardware/structs/watchdog.h"
#include "hardware/sync.h"

extern "C" void ntrc_sdStartDeferred(void);
extern "C" void ntrc_gameReqSdReadCmd1(ntr_rom_emu_t*, u32, pio_hw_t*);
extern "C" void ntrc_gameGetSdStatCmd0(ntr_rom_emu_t*, u32, pio_hw_t*);
extern "C" void ntrc_gameGetSdDataCmd0(ntr_rom_emu_t*, u32, pio_hw_t*);
extern "C" void ntrc_gameWriteSdDataCmd0(ntr_rom_emu_t*, u32, pio_hw_t*);
extern "C" void ntrc_gameWriteSdDataCmd1(ntr_rom_emu_t*, u32, pio_hw_t*);

SdCard gSdCard;
// what the old handlers (7a016ad) do not have
extern "C" __attribute__((weak)) void ntrc_sdForgetReads(void) {}
extern "C" { __attribute__((weak)) volatile bool gSdFirmwareWaits; }
static sim_watchdog_hw_t sWatchdog;
sim_watchdog_hw_t* watchdog_hw = &sWatchdog;

static const u32 SECTORS = 24;      // few sectors: many hits of the buffers and of the next sector
static const u32 OWN_SECTOR = 1000; // what the firmware's own use (igm log) touches
static std::map<u32, u32> sDisk;    // sector -> version on the card
static std::map<u32, u32> sDsView;  // sector -> the version the DS wrote last (what a read must return)
static u32 sRand;
static bool sIgm;
static std::deque<std::string> sTrace;
static ntr_rom_emu_t sEmu;
static pio_hw_t sPio;
static u32 sReply;
static u8 sBusData[512];
static u8 sOwnBuf[512];

static u32 rnd(u32 n) { sRand = sRand * 1103515245u + 12345u; return (sRand >> 8) % n; }

static void trace(const char* fmt, ...)
{
    char text[200];
    va_list args;
    va_start(args, fmt);
    vsnprintf(text, sizeof(text), fmt, args);
    va_end(args);
    sTrace.push_back(text);
    if (sTrace.size() > 60)
        sTrace.pop_front();
}

[[noreturn]] static void fail(const char* what)
{
    printf("FAULT: %s\n--- the last events:\n", what);
    for (auto& line : sTrace)
        printf("  %s\n", line.c_str());
    exit(1);
}

void sim_breakpoint(void)
{
    char text[80];
    snprintf(text, sizeof(text), "__breakpoint (the firmware stops; marker %08X)", (unsigned)watchdog_hw->scratch[3]);
    fail(text);
}

static void fill(u8* dst, u32 sector, u32 version)
{
    u32* w = (u32*)dst;
    for (int i = 0; i < 128; i += 2)
    {
        w[i] = sector;
        w[i + 1] = version;
    }
}

// what a block holds: -1 if it is a mix
static bool decode(const u8* src, u32* sector, u32* version)
{
    const u32* w = (const u32*)src;
    for (int i = 2; i < 128; i += 2)
        if (w[i] != w[0] || w[i + 1] != w[1])
            return false;
    *sector = w[0];
    *version = w[1];
    return true;
}

// ---- the card
bool SdCard::TryBeginReadSectors(u8* dst, u32 sector, u32 count)
{
    if (!IsReady())
        return false;
    _isWrite = false; _buf = dst; _sector = sector; _busy = 1 + rnd(5); _moveAt = 1 + rnd(_busy);
    trace("card: begin read %u -> buf %s", sector, dst == sOwnBuf ? "own" : (dst == sBusData ? "?" : "sd"));
    return true;
}

bool SdCard::TryBeginWriteSectors(const u8* src, u32 sector, u32 count, bool)
{
    if (!IsReady())
        return false;
    _isWrite = true; _buf = (u8*)src; _sector = sector; _busy = 1 + rnd(5); _moveAt = 1 + rnd(_busy);
    trace("card: begin write %u", sector);
    return true;
}

static const u8* sBusSrc;   // the buffer the dma to the bus is still reading
static int sBusSteps;
extern "C" void ntrc_sdForgetReads(void);

void SdCard::Update()
{
    if (sBusSteps > 0 && --sBusSteps == 0)
        sBusSrc = nullptr;
    if (_busy == 0)
        return;
    if (_busy == _moveAt)
    {
        if (!_isWrite && _buf == sBusSrc)
            fail("a read went into the buffer whose dma to the bus still runs");
        if (_isWrite)
        {
            u32 s, v;
            if (!decode(_buf, &s, &v))
                fail("a block written to the card is a mix of two sectors");
            if (_sector != OWN_SECTOR && s != _sector)
            {
                char text[120];
                snprintf(text, sizeof(text), "the card got sector %u (version %u) written at sector %u", s, v, _sector);
                fail(text);
            }
            sDisk[_sector] = v;
            trace("card: wrote %u v%u", _sector, v);
        }
        else
        {
            fill(_buf, _sector, sDisk[_sector]);
            trace("card: read %u v%u into the buffer", _sector, sDisk[_sector]);
        }
    }
    _busy--;
    if (_busy == 0 && _isWrite && _buf == sOwnBuf)
        ntrc_sdForgetReads(); // as disk_write does after its write
}

// ---- the bus
void ntrc_noPayload(pio_hw_t*) {}
void ntrc_beginWrite(pio_hw_t*, u32) {}
void ntrc_beginRead(pio_hw_t*, u32) {}
void ntrc_writeWord(pio_hw_t*, u32 word) { sReply = word; }
void ntrc_dmaToBus(const void* src, u32 len)
{
    memcpy(sBusData, src, len);
    sBusSrc = (const u8*)src;
    sBusSteps = 1000; // until the next command of the DS
}
void ntrc_finishGameNoScrambleCmd0(ntr_rom_emu_t*) {}
void ntrc_finishGameNoScrambleCmd1(ntr_rom_emu_t*) {}
void ntrc_gameCmd0Dummy(ntr_rom_emu_t*, u32, pio_hw_t*) { fail("a command was not taken"); }
void ntrc_gameCmd1Unknown(ntr_rom_emu_t*, u32, pio_hw_t*) { fail("a command was not taken"); }

// ---- the main loop of the firmware: some steps between two commands of the DS
extern "C" volatile bool gSdFirmwareWaits;
static bool sOwnWaiting;  // the main loop waits for the card (disk_read/disk_write)
static bool sOwnIsWrite;
static int sOwnWaitSteps;

static void mainLoop(int steps)
{
    for (int i = 0; i < steps; i++)
    {
        ntrc_sdStartDeferred();
        if (sIgm && !sOwnWaiting && rnd(8) == 0)
        {
            // the firmware's own use: FatFs writes or reads a sector of its own (igm.log), waiting for the card
            sOwnWaiting = true;
            sOwnIsWrite = rnd(2) != 0;
            sOwnWaitSteps = 0;
            gSdFirmwareWaits = true;
        }
        if (sOwnWaiting)
        {
            fill(sOwnBuf, OWN_SECTOR, 1);
            bool begun = sOwnIsWrite ? gSdCard.TryBeginWriteSectors(sOwnBuf, OWN_SECTOR, 1, false)
                                     : gSdCard.TryBeginReadSectors(sOwnBuf, OWN_SECTOR, 1);
            if (begun)
            {
                sOwnWaiting = false;
                gSdFirmwareWaits = false;
            }
            else if (++sOwnWaitSteps > 200)
            {
                fail("the main loop of the firmware never gets the card (the DS keeps it busy)");
            }
        }
        gSdCard.Update();
    }
}

static void between() { mainLoop(rnd(4)); }

// ---- the DS: iointerface.c
static void cmd(u32 cmd0, u32 cmd1)
{
    // the DS has taken all 512 bytes of the last E5 before it sends a command: that dma is over
    sBusSrc = nullptr;
    sBusSteps = 0;
    sEmu.cmd0 = cmd0;
    sEmu.cmd1 = cmd1;
}

static bool poll()
{
    cmd(0xE4000000, 0);
    ntrc_gameGetSdStatCmd0(&sEmu, sEmu.cmd0, &sPio);
    between();
    return (sReply & 1) != 0;
}

static void waitReady()
{
    for (int i = 0; i < 100000; i++)
        if (poll())
            return;
    fail("the card never became ready (the DS hangs)");
}

static void requestSdRead(u32 sector)
{
    trace("DS: request read %u", sector);
    cmd(0xE3000000, sector);
    ntrc_gameReqSdReadCmd1(&sEmu, sector, &sPio);
    between();
}

static void getSdData(u32 expectSector)
{
    cmd(0xE5000000, 0);
    ntrc_gameGetSdDataCmd0(&sEmu, sEmu.cmd0, &sPio);
    u32 s, v;
    if (!decode(sBusData, &s, &v))
        fail("the DS got a mix of two sectors");
    trace("DS: got sector %u v%u (wanted %u v%u)", s, v, expectSector, sDsView[expectSector]);
    if (s != expectSector)
        fail("the DS got another sector");
    if (v != sDsView[expectSector])
        fail(v < sDsView[expectSector] ? "the DS got an OLD version of the sector" : "the DS got a version it never wrote");
    between();
}

static void writeSdData(u32 sector, u32 version, bool isFirst, bool isLast)
{
    trace("DS: write %u v%u%s%s", sector, version, isFirst ? " first" : "", isLast ? " last" : "");
    u32 flags = (isFirst ? WRITE_SD_DATA_IS_FIRST_FLAG : 0) | (isLast ? WRITE_SD_DATA_IS_LAST_FLAG : 0);
    cmd(NTR_CMD_ID_GAME_WRITE_SD_DATA | flags, sector);
    ntrc_gameWriteSdDataCmd0(&sEmu, sEmu.cmd0, &sPio);
    ntrc_gameWriteSdDataCmd1(&sEmu, sEmu.cmd1, &sPio);
    // the payload comes word by word in the irq of the pio: the main loop runs in between
    u8 block[512];
    fill(block, sector, version);
    u8* dst = (u8*)sEmu.readDataDestination;
    int cut = rnd(513);
    memcpy(dst, block, cut);
    mainLoop(rnd(3));
    memcpy(dst + cut, block + cut, 512 - cut);
    sEmu.readDataCompleteHandler(&sEmu);
    sDsView[sector] = version;
    between();
}

static void dsRead(u32 sector, u32 count)
{
    requestSdRead(sector);
    for (u32 i = 0; i < count; i++)
    {
        waitReady();
        getSdData(sector + i);
    }
    waitReady();
}

static u32 sVersion = 1;

static void dsWrite(u32 sector, u32 count)
{
    if (count == 1)
    {
        writeSdData(sector, ++sVersion, true, true);
    }
    else
    {
        writeSdData(sector++, ++sVersion, true, false);
        for (u32 i = 1; i < count - 1; i++)
        {
            writeSdData(sector++, ++sVersion, false, false);
            waitReady();
        }
        writeSdData(sector, ++sVersion, false, true);
        waitReady();
    }
    waitReady();
}

int main(int argc, char** argv)
{
    if (argc < 3)
    {
        printf("usage: sim_sd <seed> <operations> [igm]\n");
        return 2;
    }
    sRand = (u32)strtoul(argv[1], nullptr, 0);
    long ops = strtol(argv[2], nullptr, 0);
    sIgm = argc > 3 && strcmp(argv[3], "igm") == 0;
    for (u32 s = 0; s < SECTORS + 8; s++)
        sDisk[s] = sDsView[s] = 1;
    long reads = 0, writes = 0;
    for (long op = 0; op < ops; op++)
    {
        u32 sector = rnd(SECTORS);
        u32 count = 1 + rnd(4);
        if (rnd(3) == 0)
        {
            dsWrite(sector, count);
            writes++;
        }
        else
        {
            dsRead(sector, count);
            reads++;
        }
        mainLoop(rnd(3) == 0 ? rnd(20) : 0); // sometimes the DS does other things for a while
    }
    mainLoop(100);
    for (auto& [sector, version] : sDsView)
    {
        if (sDisk[sector] != version)
        {
            char text[100];
            snprintf(text, sizeof(text), "at the end sector %u holds v%u, the DS wrote v%u", sector, sDisk[sector], version);
            fail(text);
        }
    }
    printf("ok: %ld reads, %ld writes%s\n", reads, writes, sIgm ? " (with the firmware's own use of the card)" : "");
    return 0;
}
