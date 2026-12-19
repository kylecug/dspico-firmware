#pragma once
#include "common.h"
#include "ntrCardRom.h"

// In-game menu support: a backup area in sram that the DS stores part of the
// game's memory in while its menu runs. See notes/ingame-menu-protocol.md of
// the dspico-workspace repository.

#define IGM_PROTOCOL_VERSION    1
#define IGM_CAP_BACKUP          (1u << 4)
#define IGM_CAP_VIEW            (1u << 5)
#define IGM_CAP_LOG             (1u << 6)

/// @brief What the card id poll (E4) adds to its answer once the sd card is ready.
///        Bit 0 stays the ready flag the existing clients test (any nonzero answer
///        means ready), bits 31..16 are "IG", 15..8 the protocol version, 7..4 the
///        capabilities. A firmware without this never sets the upper bits, so the
///        DS only sends the commands below after it saw them: an unknown command
///        stops the card until it is reset.
#define IGM_PROBE_BITS          ((0x4947u << 16) | (IGM_PROTOCOL_VERSION << 8) | IGM_CAP_BACKUP | IGM_CAP_VIEW | IGM_CAP_LOG)

#define IGM_REGION_COUNT        1
#define IGM_BLOCK_SIZE          512
#define IGM_REGION0_BLOCKS      112                 // 56 KiB: the rehearsal stores 48 KiB, the page of the reader takes the rest of the sram
#define IGM_REGION0_SIZE        (IGM_REGION0_BLOCKS * IGM_BLOCK_SIZE)

enum
{
    IGM_STATE_IDLE = 0,     // nothing stored, or cleared
    IGM_STATE_STORING = 1,  // blocks are coming in
    IGM_STATE_BUSY = 2,     // committing: checking the blocks
    IGM_STATE_READY = 3,    // committed: length and crc32 are valid, the area is locked
    IGM_STATE_ERROR = 4
};

enum
{
    IGM_E_OK = 0,
    IGM_E_CRC = 1,          // a stored block does not match the crc32 sent with it
    IGM_E_LOCKED = 2,       // the area is committed
    IGM_E_RANGE = 3,        // region or block out of range
    IGM_E_PARAM = 4,        // bad length or operation
    IGM_E_STATE = 8,
    IGM_E_BUSY = 9
};

#ifdef __cplusplus
extern "C" {
#endif

void ntrc_igmStoreCmd0(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio);
void ntrc_igmStoreCmd1(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio);
void ntrc_igmFetchCmd0(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio);
void ntrc_igmFetchCmd1(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio);
void ntrc_igmRegionCmd0(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio);
void ntrc_igmRegionCmd1(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio);
void ntrc_igmInfoCmd0(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio);
void ntrc_igmInfoCmd1(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio);

/// @brief Main loop work: checks a committed backup area.
void ntrc_igmUpdate(void);

/// @brief Card reset: forgets the backup area.
void ntrc_igmReset(void);

#ifdef __cplusplus
}
#endif
