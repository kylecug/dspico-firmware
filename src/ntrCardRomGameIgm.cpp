#include "common.h"
#include <string.h>
#include "ntrCardRom.h"
#include "ntrCardRomGameNoScramble.h"
#include "ntrCardRomGameIgm.h"

// Commands (first byte of the command, the rest of the first word is argument A):
//   C0 STORE   DS -> DSpico, 512 bytes.  A = region(23..20) | block(19..0)   B = crc32 of the payload
//   C1 FETCH   DSpico -> DS, 512 bytes.  A = region | block
//   C2 REGION  request.                  A = region(23..20) | op(19..16)     B = length
//                                        op 0 = clear, op 1 = commit the first B bytes
//   C8 INFO    DSpico -> DS, 4 bytes.    A = word index (low 8 bits):
//                                        0: state<<24 | error<<16 | commits, 1: length, 2: crc32
// Heavy work (the checks of a commit) is left to the main loop: the handlers run in
// the pio irq and only move 512 bytes at most.

static u8 sRegion0[IGM_REGION0_SIZE] __attribute__((aligned(4)));
static u32 sBlockCrc[IGM_REGION0_BLOCKS];
static u32 sStage[IGM_BLOCK_SIZE / 4];

static volatile u8 sState = IGM_STATE_IDLE;
static volatile u8 sError = IGM_E_OK;
static volatile u16 sCommits;
static volatile u32 sLength;
static volatile u32 sCrc;
static volatile u32 sCommitLength;

static inline void setError(u8 error)
{
    if (sError == IGM_E_OK)
        sError = error;
}

static u32 crc32Update(u32 crc, const u8* data, u32 length)
{
    // reflected crc-32 (ieee 802.3), the same as zlib's, bit by bit: only the main loop
    // uses it, and a short table is not worth the flash
    while (length--)
    {
        crc ^= *data++;
        for (int i = 0; i < 8; i++)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1)));
    }
    return crc;
}

// ------------------------------------------------------------------- STORE
extern "C" void __time_critical_func(ntrc_igmStoreCmd0)(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
    ntrc_beginRead(pio, IGM_BLOCK_SIZE);
    ntrc_finishGameNoScrambleCmd0(romEmu);
}

static void __time_critical_func(storePayloadComplete)(ntr_rom_emu_t* romEmu)
{
    const u32 region = (romEmu->cmd0 >> 20) & 0xF;
    const u32 block = romEmu->cmd0 & 0xFFFFF;
    if (region >= IGM_REGION_COUNT || block >= IGM_REGION0_BLOCKS)
    {
        setError(IGM_E_RANGE);
        return;
    }
    if (sState == IGM_STATE_BUSY || sState == IGM_STATE_READY)
    {
        setError(IGM_E_LOCKED);
        return;
    }
    memcpy(&sRegion0[block * IGM_BLOCK_SIZE], sStage, IGM_BLOCK_SIZE);
    sBlockCrc[block] = romEmu->cmd1;
    sState = IGM_STATE_STORING;
}

extern "C" void __time_critical_func(ntrc_igmStoreCmd1)(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
    ntrc_finishGameNoScrambleCmd1WithReadPayload(romEmu, sStage, IGM_BLOCK_SIZE, storePayloadComplete);
}

// ------------------------------------------------------------------- FETCH
extern "C" void __time_critical_func(ntrc_igmFetchCmd0)(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
    const u32 region = (word >> 20) & 0xF;
    const u32 block = word & 0xFFFFF;
    ntrc_beginWrite(pio, IGM_BLOCK_SIZE);
    if (region < IGM_REGION_COUNT && block < IGM_REGION0_BLOCKS)
    {
        ntrc_dmaToBus(&sRegion0[block * IGM_BLOCK_SIZE], IGM_BLOCK_SIZE);
    }
    else
    {
        // out of range: the DS has to get its 512 bytes anyway, or the transfer hangs
        setError(IGM_E_RANGE);
        ntrc_dmaToBus(sStage, IGM_BLOCK_SIZE);
    }
    ntrc_finishGameNoScrambleCmd0(romEmu);
}

extern "C" void __time_critical_func(ntrc_igmFetchCmd1)(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
    ntrc_finishGameNoScrambleCmd1(romEmu);
}

// ------------------------------------------------------------------- REGION
extern "C" void __time_critical_func(ntrc_igmRegionCmd0)(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
    ntrc_finishGameNoScrambleCmd0(romEmu);
}

extern "C" void __time_critical_func(ntrc_igmRegionCmd1)(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
    ntrc_noPayload(pio);
    const u32 cmd0 = romEmu->cmd0;
    const u32 region = (cmd0 >> 20) & 0xF;
    const u32 op = (cmd0 >> 16) & 0xF;
    if (region >= IGM_REGION_COUNT)
    {
        setError(IGM_E_RANGE);
    }
    else if (op == 0) // clear
    {
        if (sState != IGM_STATE_BUSY)
        {
            sState = IGM_STATE_IDLE;
            sError = IGM_E_OK;
            sLength = 0;
            sCrc = 0;
        }
        else
        {
            setError(IGM_E_BUSY);
        }
    }
    else if (op == 1) // commit
    {
        const u32 length = word;
        if (sState != IGM_STATE_STORING)
            setError(IGM_E_STATE);
        else if (length == 0 || length > IGM_REGION0_SIZE || (length & (IGM_BLOCK_SIZE - 1)) != 0)
            setError(IGM_E_PARAM);
        else
        {
            sCommitLength = length;
            sState = IGM_STATE_BUSY; // the main loop takes it from here
        }
    }
    else
    {
        setError(IGM_E_PARAM);
    }
    ntrc_finishGameNoScrambleCmd1(romEmu);
}

// -------------------------------------------------------------------- INFO
extern "C" void __time_critical_func(ntrc_igmInfoCmd0)(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
    // one word, like the sd status poll: a transfer on the card bus is 4 bytes or
    // 512 and up, nothing in between
    u32 value;
    switch (word & 0xFF)
    {
        case 0: value = ((u32)sState << 24) | ((u32)sError << 16) | sCommits; break;
        case 1: value = sLength; break;
        case 2: value = sCrc; break;
        default: value = 0; break;
    }
    ntrc_beginWrite(pio, 4);
    ntrc_writeWord(pio, value);
    ntrc_finishGameNoScrambleCmd0(romEmu);
}

extern "C" void __time_critical_func(ntrc_igmInfoCmd1)(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio)
{
    ntrc_finishGameNoScrambleCmd1(romEmu);
}

// -------------------------------------------------------------- main loop
extern "C" void ntrc_igmUpdate(void)
{
    if (sState != IGM_STATE_BUSY)
        return;

    const u32 length = sCommitLength;
    // every block against the crc32 that came with it, then the whole area
    for (u32 block = 0; block < length / IGM_BLOCK_SIZE; block++)
    {
        const u32 crc = ~crc32Update(0xFFFFFFFFu, &sRegion0[block * IGM_BLOCK_SIZE], IGM_BLOCK_SIZE);
        if (crc != sBlockCrc[block])
        {
            sError = IGM_E_CRC;
            sState = IGM_STATE_ERROR;
            return;
        }
    }
    sCrc = ~crc32Update(0xFFFFFFFFu, sRegion0, length);
    sLength = length;
    sCommits++;
    sState = IGM_STATE_READY;
}

extern "C" void ntrc_igmReset(void)
{
    sState = IGM_STATE_IDLE;
    sError = IGM_E_OK;
    sLength = 0;
    sCrc = 0;
}
