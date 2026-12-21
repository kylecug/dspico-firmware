#include "common.h"
#include <stdio.h>
#include "r4.h"
#include "ntrCardRom.h"
#include "ntrCardRomGameNoScramble.h"
#include "ntrCardRomGameIgm.h"
#include "hardware/structs/watchdog.h"
#include "hardware/sync.h"

// A read of the game that comes while the main loop uses the card (the log of the in-game menu, FatFs) is not started
// and not a fault: it is kept here and started as soon as the card is free (by the next status poll of the game or by
// the main loop). The game polls the status anyway, it only waits a little longer.
static volatile bool sDeferredValid = false;
static u8* sDeferredDst;
static u32 sDeferredSector;
volatile u32 gSdDeferCount = 0;
volatile u32 gSdRomReqs = 0; // the reads of the game (one per request): the log of the marks shows whether the game runs

extern "C" void __time_critical_func(ntrc_sdStartDeferred)(void)
{
    const u32 irqState = save_and_disable_interrupts();
    if (sDeferredValid && gSdCard.TryBeginReadSectors(sDeferredDst, sDeferredSector, 1))
        sDeferredValid = false;
    restore_interrupts(irqState);
}

extern "C" u32 ntrc_sdDeferredPending(void)
{
    return sDeferredValid ? 1 : 0;
}

static void __time_critical_func(beginReadOrDefer)(u8* dst, u32 sector)
{
    const u32 irqState = save_and_disable_interrupts();
    if (gSdCard.TryBeginReadSectors(dst, sector, 1))
    {
        sDeferredValid = false;
    }
    else
    {
        sDeferredDst = dst;
        sDeferredSector = sector;
        sDeferredValid = true;
        gSdDeferCount++;
    }
    restore_interrupts(irqState);
}

// the places that still fault when the card is busy: the marker tells in the log after the reset which one
#define SD_BUSY_FAULT(n) (watchdog_hw->scratch[3] = 0xB0000000u | (n))

static u8 sSdSectorBuf[1024];
static u32 sCurSdSector = 0xFFFFFFFF;
static u32 sSdSectorBuffersSectors[2] = { 0xFFFFFFFF, 0xFFFFFFFF };
static u32 sBufferIndex = 0;
static u32 sReadSector;
static bool sReadBusy = false;
static bool sWriteBusy = false;
static bool sNextWriteBlockQueued = false;
static bool sNextWriteIsLast = false;
static u32 sNextWriteSector = 0xFFFFFFFF;
// a second block that came while the first still waited for the card (only when the main loop had the card at the
// start of a write of several blocks): it is begun after the first
static bool sNext2Queued = false;
static bool sNext2IsLast = false;
static u32 sNext2Sector = 0xFFFFFFFF;

extern "C" void __scratch_y("cpu0") ntrc_gameReqSdReadCmd1(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
    ntrc_noPayload(pio);
    gSdRomReqs++;
    sCurSdSector = 0xFFFFFFFF;
    sReadSector = word;
    if (sSdSectorBuffersSectors[sBufferIndex] != word)
    {
        sSdSectorBuffersSectors[0] = 0xFFFFFFFF;
        sSdSectorBuffersSectors[1] = 0xFFFFFFFF;
        sBufferIndex = 0;
        beginReadOrDefer(&sSdSectorBuf[0], sReadSector);
        sReadBusy = true;
    }
    ntrc_finishGameNoScrambleCmd1(romEmu);
}

extern "C" void __scratch_y("cpu0") ntrc_gameGetSdStatCmd0(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
    ntrc_beginWrite(pio, 4);

    bool sdReady;
    if (sWriteBusy)
    {
        // with two blocks waiting the DS must not send a third yet: both buffers are in use
        sdReady = gSdCard.IsReady() && !sNext2Queued;
        if (sdReady && !sNextWriteBlockQueued)
        {
            sWriteBusy = false;
        }
    }
    else
    {
        if (sSdSectorBuffersSectors[sBufferIndex] == sReadSector)
        {
            sdReady = true;
        }
        else if (ntrc_sdStartDeferred(), sReadBusy && !sDeferredValid && gSdCard.IsReady())
        {
            sSdSectorBuffersSectors[sBufferIndex] = sReadSector;
            sdReady = true;
            sReadBusy = false;
        }
        else
        {
            sdReady = false;
        }
    }

    ntrc_writeWord(pio, sdReady ? (1 | IGM_PROBE_BITS) : 0);
    ntrc_finishGameNoScrambleCmd0(romEmu);

    if (sWriteBusy && sNextWriteBlockQueued && gSdCard.IsReady())
    {
        // the card may have been taken by the main loop (FatFs) in the meantime: then the block stays queued and the
        // next poll begins it (before, this stopped the chip)
        // with a second block waiting, the first one is in the other buffer
        const u32 buffer = sNext2Queued ? 1 - sBufferIndex : sBufferIndex;
        if (gSdCard.TryBeginWriteSectors(&sSdSectorBuf[buffer * 512], sNextWriteSector, 1, !sNextWriteIsLast))
        {
            sNextWriteBlockQueued = sNext2Queued;
            sNextWriteIsLast = sNext2IsLast;
            sNextWriteSector = sNext2Sector;
            sNext2Queued = false;
            sNext2IsLast = false;
            sNext2Sector = 0xFFFFFFFF;
        }
    }
}

extern "C" void __scratch_y("cpu0") ntrc_gameGetSdDataCmd0(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
    ntrc_beginWrite(pio, 512);

    // without scrambling to save time
    ntrc_dmaToBus(&sSdSectorBuf[sBufferIndex * 512], 512);
    sReadSector++;

    sBufferIndex = 1 - sBufferIndex;

    if (!sReadBusy)
    {
        beginReadOrDefer(&sSdSectorBuf[sBufferIndex * 512], sReadSector);
        sReadBusy = true;
    }

    ntrc_finishGameNoScrambleCmd0(romEmu);
}

extern "C" void __scratch_y("cpu0") ntrc_gameGetSdDataCmd1(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
    // we still need to advance the state
    ntrc_finishGameNoScrambleCmd1(romEmu);
}

extern "C" void __scratch_y("cpu0") ntrc_gameWriteSdDataCmd0(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
    if ((word & ~WRITE_SD_DATA_FLAGS_MASK) != NTR_CMD_ID_GAME_WRITE_SD_DATA)
    {
        ntrc_gameCmd0Dummy(romEmu, word, pio);
        return;
    }

    ntrc_beginRead(pio, 512);
    sCurSdSector = 0xFFFFFFFF;
    sSdSectorBuffersSectors[0] = 0xFFFFFFFF;
    sSdSectorBuffersSectors[1] = 0xFFFFFFFF;

    ntrc_finishGameNoScrambleCmd0(romEmu);
}

static void __scratch_y("cpu0") sdWritePayloadComplete(ntr_rom_emu_t* romEmu)
{
    bool isFirst = (romEmu->cmd0 & WRITE_SD_DATA_IS_FIRST_FLAG) != 0;
    bool isLast = (romEmu->cmd0 & WRITE_SD_DATA_IS_LAST_FLAG) != 0;
    if (isFirst)
    {
        sWriteBusy = true;
        if (!gSdCard.TryBeginWriteSectors(sSdSectorBuf, romEmu->cmd1, 1, !isLast))
        {
            // the main loop uses the card (the log of the in-game menu): the block waits in the queue and the status
            // poll of the DS begins it when the card is free (before, this stopped the chip: the DS hung)
            sNextWriteBlockQueued = true;
            sNextWriteIsLast = isLast;
            sNextWriteSector = romEmu->cmd1;
        }
    }
    else if (sNextWriteBlockQueued)
    {
        sNext2Queued = true;
        sNext2IsLast = isLast;
        sNext2Sector = romEmu->cmd1;
    }
    else
    {
        sNextWriteBlockQueued = true;
        sNextWriteIsLast = isLast;
        sNextWriteSector = romEmu->cmd1;
    }
}

extern "C" void __scratch_y("cpu0") ntrc_gameWriteSdDataCmd1(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
    if ((romEmu->cmd0 & ~WRITE_SD_DATA_FLAGS_MASK) != NTR_CMD_ID_GAME_WRITE_SD_DATA)
    {
        ntrc_gameCmd1Unknown(romEmu, word, pio);
        return;
    }

    bool isFirst = (romEmu->cmd0 & WRITE_SD_DATA_IS_FIRST_FLAG) != 0;
    if (isFirst)
    {
        sNextWriteBlockQueued = false;
        sNextWriteIsLast = false;
        sNextWriteSector = 0xFFFFFFFF;
        sNext2Queued = false;
        sBufferIndex = 0;
    }
    else
    {
        sBufferIndex = 1 - sBufferIndex;
    }

    ntrc_finishGameNoScrambleCmd1WithReadPayload(romEmu,
        (u32*)&sSdSectorBuf[sBufferIndex * 512], 512, sdWritePayloadComplete);
}

#ifdef ENABLE_R4_MODE

extern "C" void __scratch_y("cpu0") ntrc_gameR4StartSdReadCmd0(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
    ntrc_beginWrite(pio, 4);
    u32 sector = (romEmu->cmd0 << 8) >> 9;
    u32 result = 0x1F4;
    if (gSdCard.IsReady())
    {
        if (sector == sCurSdSector)
        {
            result = 0;
        }
        else
        {
            if (!gSdCard.TryBeginReadSectors(sSdSectorBuf, sector, 1))
            {
                SD_BUSY_FAULT(3);
                __breakpoint();
            }
            sCurSdSector = sector;
            sSdSectorBuffersSectors[0] = 0xFFFFFFFF;
            sSdSectorBuffersSectors[1] = 0xFFFFFFFF;
        }
    }
    ntrc_writeWord(pio, result);
    ntrc_finishGameNoScrambleCmd0(romEmu);
}

extern "C" void __scratch_y("cpu0") ntrc_gameR4GetSdDataCmd1(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
    ntrc_beginWrite(pio, 512);
    ntrc_dmaToBus(sSdSectorBuf, 512);
    romEmu->wordIdx = 0;
}

extern "C" void __scratch_y("cpu0") ntrc_gameR4StartSdWriteCmd0(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
    ntrc_beginRead(pio, 512);
    sCurSdSector = 0xFFFFFFFF;
    sSdSectorBuffersSectors[0] = 0xFFFFFFFF;
    sSdSectorBuffersSectors[1] = 0xFFFFFFFF;
    sNextWriteBlockQueued = false;
    sNextWriteIsLast = false;
    sNextWriteSector = 0xFFFFFFFF;
    ntrc_finishGameNoScrambleCmd0(romEmu);
}

static void __scratch_y("cpu0") r4SdWritePayloadComplete(ntr_rom_emu_t* romEmu)
{
    if (__builtin_expect(!gSdCard.TryBeginWriteSectors(sSdSectorBuf, (romEmu->cmd0 << 8) >> 9, 1, false), false))
    {
        SD_BUSY_FAULT(4);
        __breakpoint();
    }
}

extern "C" void __scratch_y("cpu0") ntrc_gameR4StartSdWriteCmd1(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
    ntrc_finishGameNoScrambleCmd1WithReadPayload(romEmu, (u32*)sSdSectorBuf, 512, r4SdWritePayloadComplete);
}

extern "C" void __scratch_y("cpu0") ntrc_gameR4GetSdWriteStatCmd0(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
    ntrc_beginWrite(pio, 4);
    u32 sdStat = 1;
    if (gSdCard.IsReady())
        sdStat = 0;
    ntrc_writeWord(pio, sdStat);
    ntrc_finishGameNoScrambleCmd0(romEmu);
}

#endif