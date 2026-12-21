#include "common.h"
#include <stdio.h>
#include "r4.h"
#include "ntrCardRom.h"
#include "ntrCardRomGameNoScramble.h"
#include "ntrCardRomGameIgm.h"
#include "hardware/structs/watchdog.h"
#include "hardware/sync.h"

// The sd commands of the DS (dldi/source/iointerface.c): E3 asks for a sector, E4 polls, E5 takes 512 bytes, F6E10D98
// brings 512 bytes to write. The card is shared with the main loop of this firmware (FatFs: the log and the texts of
// the in-game menu), so an operation of the DS may have to wait until the card is free.
//
// What keeps the data right (test/sd/run.sh checks it against a simulated card):
// - reads and writes have their own buffers: a read never lands in a block that is still to be written, and a block
//   that comes from the DS never lands in a buffer that a read is filling;
// - a read buffer carries the number of its sector only once the read into it has finished; E4 answers "ready" for a
//   read only when a buffer holds the sector the DS asked for (before, a status left over from a write could say ready
//   for a read that had not even begun, and the DS took whatever the buffer held: the FAT of the card got a sector of a
//   directory);
// - a write makes every read buffer stale, a read into a buffer that is under way then is not used;
// - nothing waits and nothing stops the chip: what cannot begin now is begun by ntrc_sdService, called by every
//   command of the DS and by the main loop. The writes are begun in their order, a read after them.

volatile u32 gSdDeferCount = 0;
volatile u32 gSdRomReqs = 0; // the reads of the game (one per request): the log of the marks shows whether the game runs
volatile u32 gSdProtocolErrors = 0; // E5 with no buffer that holds the sector asked for (should never happen)
// set by disk_read/disk_write while the main loop waits for the card: no new operation of the DS begins then, so the
// main loop gets the card as soon as the one under way is done (a game that reads all the time could keep it from it)
volatile bool gSdFirmwareWaits = false;

#define SD_NO_SECTOR 0xFFFFFFFFu

static u8 sReadBuf[2][512] __attribute__((aligned(4)));
static u32 sReadTag[2] = { SD_NO_SECTOR, SD_NO_SECTOR }; // the sector each read buffer holds, finished
static u32 sReadSector;     // the sector the DS takes next with E5
static bool sReadWanted;    // a read of sReadWantedSector into sReadWantedBuf is to begin
static u32 sReadWantedSector;
static u32 sReadWantedBuf;
static u32 sBusBuf;         // the read buffer E5 sent last (its dma may still run: never read into it next)

// After "ready" the DS sends at most two blocks before it polls again (the first two of a longer write), and one block
// may still be written then: three buffers in turn are never one that is in use.
#define SD_WRITE_BUFS 3
static u8 sWriteBuf[SD_WRITE_BUFS][512] __attribute__((aligned(4)));
static u32 sWriteNext;      // the buffer the next block of the DS goes to
struct sd_write_job_t
{
    u32 buf;
    u32 sector;
    bool keepOpen;
};
static sd_write_job_t sWriteQueue[SD_WRITE_BUFS]; // a ring: sWriteFirst is the oldest
static u32 sWriteFirst;
static u32 sWriteQueued;

enum : u32 { SD_OP_NONE, SD_OP_READ, SD_OP_WRITE };
static u32 sOp = SD_OP_NONE; // what of the DS the card does now
static u32 sOpBuf;
static u32 sOpSector;
static bool sOpDiscard;     // a write came while this read was under way: its data is not used

static bool sPhaseIsWrite;  // the last command of the DS was a write (E4 then reports on the writes)

// Works off what is due: notes what the card finished, begins the next write, or else the read the DS waits for.
// Called from the pio irq (the commands of the DS) and from the main loop.
extern "C" void __time_critical_func(ntrc_sdService)(void)
{
    const u32 irqState = save_and_disable_interrupts();
    // the main loop only begins its own operations on an idle card: idle now means that ours has finished
    if (sOp != SD_OP_NONE && gSdCard.IsReady())
    {
        if (sOp == SD_OP_READ && !sOpDiscard)
            sReadTag[sOpBuf] = sOpSector;
        sOp = SD_OP_NONE;
    }
    if (sOp == SD_OP_NONE && !gSdFirmwareWaits)
    {
        if (sWriteQueued != 0)
        {
            const sd_write_job_t& job = sWriteQueue[sWriteFirst];
            if (gSdCard.TryBeginWriteSectors(sWriteBuf[job.buf], job.sector, 1, job.keepOpen))
            {
                sOp = SD_OP_WRITE;
                sOpBuf = job.buf;
                sOpSector = job.sector;
                // a ring, not a shift: the shift was a call of memmove, which lies in flash (slow in the card irq)
                sWriteFirst = sWriteFirst + 1 == SD_WRITE_BUFS ? 0 : sWriteFirst + 1;
                sWriteQueued--;
            }
            else
            {
                gSdDeferCount++;
            }
        }
        else if (sReadWanted)
        {
            const u32 buf = sReadWantedBuf;
            const u32 sector = sReadWantedSector;
            sReadTag[buf] = SD_NO_SECTOR; // it is being overwritten
            if (gSdCard.TryBeginReadSectors(sReadBuf[buf], sector, 1))
            {
                sOp = SD_OP_READ;
                sOpBuf = buf;
                sOpSector = sector;
                sOpDiscard = false;
                sReadWanted = false;
            }
            else
            {
                gSdDeferCount++;
            }
        }
    }
    restore_interrupts(irqState);
}

// the old names, used by the main loop and the in-game menu
extern "C" void ntrc_sdStartDeferred(void)
{
    ntrc_sdService();
}

extern "C" u32 ntrc_sdDeferredPending(void)
{
    return (sReadWanted || sWriteQueued != 0) ? 1 : 0;
}

static bool __time_critical_func(readBufferHolding)(u32 sector, u32* buf)
{
    for (u32 i = 0; i < 2; i++)
    {
        if (sReadTag[i] == sector)
        {
            *buf = i;
            return true;
        }
    }
    return false;
}

// the DS will take this sector next: make sure a read buffer gets it, never the one in `avoid`
static void __time_critical_func(wantSector)(u32 sector, u32 avoid)
{
    u32 buf;
    sReadWanted = false;
    if (readBufferHolding(sector, &buf))
        return;
    if (sOp == SD_OP_READ && !sOpDiscard && sOpSector == sector)
        return; // under way already
    sReadWantedSector = sector;
    sReadWantedBuf = 1 - avoid;
    if (sOp == SD_OP_READ && sOpBuf == sReadWantedBuf)
        sOpDiscard = true; // that buffer is wanted for something else now (the read begins after this one ends)
    sReadWanted = true;
}

// The answers must be on the bus at once: the dldi of the DS waits 4 clocks (0.6 us) for the status word and for the
// data. An answer that comes later is read by the DS as the bus at rest, 0xFF: a status of 0xFFFFFFFF says "ready"
// (bit 0) and the data that follows is 0xFF too. So every handler puts its answer out first, from what is known at
// that moment, and does the bookkeeping (ntrc_sdService) after it. (32eb9a0 and the deferred reads of 7a016ad did it
// before: the launcher found sectors of 0xFF read back after a write, 4 to 46 in each launch.)

extern "C" void __scratch_y("cpu0") ntrc_gameReqSdReadCmd1(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
    ntrc_noPayload(pio);
    ntrc_finishGameNoScrambleCmd1(romEmu);
    gSdRomReqs++;
    sPhaseIsWrite = false;
    sReadSector = word;
    // not the buffer a read of another sector is filling, else not the one that went to the bus last (its dma is over
    // by now, as the DS sent a new command: this is only for safety)
    const u32 avoid = (sOp == SD_OP_READ) ? sOpBuf : sBusBuf;
    wantSector(word, avoid);
    ntrc_sdService();
}

extern "C" void __scratch_y("cpu0") ntrc_gameGetSdStatCmd0(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
    ntrc_beginWrite(pio, 4);
    bool sdReady;
    if (sPhaseIsWrite)
    {
        // every block of the DS has begun (one may still be written: the next ones go to other buffers, and a read
        // begins only after it)
        sdReady = sWriteQueued == 0;
    }
    else
    {
        // a buffer holds the sector (marked by ntrc_sdService when its read ended: the poll after that one says so)
        sdReady = sReadTag[0] == sReadSector || sReadTag[1] == sReadSector;
    }
    ntrc_writeWord(pio, sdReady ? (1 | IGM_PROBE_BITS) : 0);
    ntrc_finishGameNoScrambleCmd0(romEmu);
    ntrc_sdService();
}

extern "C" void __scratch_y("cpu0") ntrc_gameGetSdDataCmd0(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
    ntrc_beginWrite(pio, 512);
    const u32 sector = sReadSector;
    const u32 buf = sReadTag[0] == sector ? 0 : sReadTag[1] == sector ? 1 : sBusBuf;
    // without scrambling to save time
    ntrc_dmaToBus(sReadBuf[buf], 512);
    ntrc_finishGameNoScrambleCmd0(romEmu);
    if (sReadTag[buf] != sector)
        gSdProtocolErrors++; // the DS did not wait for ready: it got what was there
    sBusBuf = buf;
    sReadSector = sector + 1;
    wantSector(sector + 1, buf); // the next sector, into the other buffer
    ntrc_sdService();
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
    // what was read may be written now: no read buffer is good any more, a read under way is not used
    sPhaseIsWrite = true;
    sReadTag[0] = SD_NO_SECTOR;
    sReadTag[1] = SD_NO_SECTOR;
    sReadWanted = false;
    if (sOp == SD_OP_READ)
        sOpDiscard = true;

    ntrc_finishGameNoScrambleCmd0(romEmu);
}

static void __scratch_y("cpu0") sdWritePayloadComplete(ntr_rom_emu_t* romEmu)
{
    const bool isLast = (romEmu->cmd0 & WRITE_SD_DATA_IS_LAST_FLAG) != 0;
    if (sWriteQueued < SD_WRITE_BUFS)
    {
        u32 slot = sWriteFirst + sWriteQueued;
        if (slot >= SD_WRITE_BUFS)
            slot -= SD_WRITE_BUFS;
        sWriteQueue[slot].buf = sWriteNext;
        sWriteQueue[slot].sector = romEmu->cmd1;
        sWriteQueue[slot].keepOpen = !isLast;
        sWriteQueued++;
    }
    else
    {
        gSdProtocolErrors++; // more blocks than the DS ever sends without a poll
    }
    sWriteNext = sWriteNext + 1 == SD_WRITE_BUFS ? 0 : sWriteNext + 1;
    ntrc_sdService();
}

extern "C" void __scratch_y("cpu0") ntrc_gameWriteSdDataCmd1(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
    if ((romEmu->cmd0 & ~WRITE_SD_DATA_FLAGS_MASK) != NTR_CMD_ID_GAME_WRITE_SD_DATA)
    {
        ntrc_gameCmd1Unknown(romEmu, word, pio);
        return;
    }

    ntrc_finishGameNoScrambleCmd1WithReadPayload(romEmu, (u32*)sWriteBuf[sWriteNext], 512, sdWritePayloadComplete);
}

// The main loop is about to write the card itself (FatFs): what the read buffers hold may change. Called by disk_write.
extern "C" void ntrc_sdForgetReads(void)
{
    ntrc_sdService(); // a read that has finished is noted first
    const u32 irqState = save_and_disable_interrupts();
    // the sector the DS takes next stays if it is read already: the DS may have been told "ready" for it, and that read
    // ended before this write (as if the DS had taken it then). Every other buffer is stale.
    for (u32 i = 0; i < 2; i++)
        if (sPhaseIsWrite || sReadTag[i] != sReadSector)
            sReadTag[i] = SD_NO_SECTOR;
    if (sOp == SD_OP_READ)
        sOpDiscard = true;
    if (!sPhaseIsWrite)
        wantSector(sReadSector, sBusBuf); // nothing happens if it is kept; else it is read again, after the write
    restore_interrupts(irqState);
}

#ifdef ENABLE_R4_MODE

// R4 mode (its own dldi): one buffer, one sector at a time, as before
static u8 sSdSectorBuf[512] __attribute__((aligned(4)));
static u32 sCurSdSector = 0xFFFFFFFF;

// the places that still fault when the card is busy: the marker tells in the log after the reset which one
#define SD_BUSY_FAULT(n) (watchdog_hw->scratch[3] = 0xB0000000u | (n))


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
            sReadTag[0] = SD_NO_SECTOR;
            sReadTag[1] = SD_NO_SECTOR;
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
    sReadTag[0] = SD_NO_SECTOR;
    sReadTag[1] = SD_NO_SECTOR;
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
