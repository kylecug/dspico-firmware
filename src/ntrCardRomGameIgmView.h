#pragma once
#include "common.h"
#include "ntrCardRom.h"

// The text reader of the in-game menu (notes/ingame-menu-protocol.md, section 4): the DS opens a .txt on
// the sd card, moves through it and reads the screen the firmware drew. The layout is src/igm/igmText.c.

enum
{
    IGM_VIEW_NONE = 0,
    IGM_VIEW_BUSY = 1,
    IGM_VIEW_READY = 2,
    IGM_VIEW_ERROR = 3
};

enum
{
    IGM_VE_OK = 0,
    IGM_VE_PARAM = 4,
    IGM_VE_NOSD = 5,
    IGM_VE_NOFILE = 6,
    IGM_VE_ENCODING = 7,
    IGM_VE_STATE = 8
};

// the moves of VIEW (bits 19..16 of the first word)
enum
{
    IGM_MOVE_REDRAW = 0,
    IGM_MOVE_LINE_DOWN = 1,
    IGM_MOVE_LINE_UP = 2,
    IGM_MOVE_SCREEN_DOWN = 3,
    IGM_MOVE_SCREEN_UP = 4,
    IGM_MOVE_START = 5,
    IGM_MOVE_END = 6,
    IGM_MOVE_PERCENT = 7,       // the second word: 0..100
    IGM_MOVE_TENTH_BACK = 9,    // L of SuperFW
    IGM_MOVE_TENTH_ON = 10      // R of SuperFW
};

#ifdef __cplusplus
extern "C" {
#endif

void ntrc_igmOpenCmd0(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio);
void ntrc_igmOpenCmd1(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio);
void ntrc_igmViewCmd0(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio);
void ntrc_igmViewCmd1(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio);
void ntrc_igmStatusCmd0(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio);
void ntrc_igmStatusCmd1(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio);
void ntrc_igmPageCmd0(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio);
void ntrc_igmPageCmd1(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio);
void ntrc_igmLogCmd0(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio);
void ntrc_igmLogCmd1(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio);
void ntrc_igmCloseCmd0(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio);
void ntrc_igmCloseCmd1(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio);

/// @brief A hard fault resets the chip by the watchdog and reports where it was (call early); the report after the start.
void ntrc_igmInstallFaultHandler(void);
void ntrc_igmBootReport(void);

/// @brief Runs the main loop on a stack of its own (never returns), and tells the card the deferred reads.
void ntrc_igmRunLoopOnBigStack(void (*loop)(void));
void ntrc_sdStartDeferred(void);

/// @brief Main loop work: opening, moving and drawing.
void ntrc_igmViewUpdate(void);

/// @brief Card reset: the file is closed by the main loop.
void ntrc_igmViewReset(void);

#ifdef __cplusplus
}
#endif
