#pragma once
#include "common.h"

#define NTR_CMD_ID_GAME_REQ_SD_READ         0xE3
#define NTR_CMD_ID_GAME_GET_SD_STAT         0xE4
#define NTR_CMD_ID_GAME_GET_SD_DATA         0xE5
#define NTR_CMD_ID_GAME_WRITE_SD_DATA       0xF6E10D98
#define WRITE_SD_DATA_IS_FIRST_FLAG         2
#define WRITE_SD_DATA_IS_LAST_FLAG          1
#define WRITE_SD_DATA_FLAGS_MASK            (WRITE_SD_DATA_IS_FIRST_FLAG | WRITE_SD_DATA_IS_LAST_FLAG)

typedef struct { int dummy; } pio_hw_t;
struct ntr_rom_emu_t;
typedef void (*ntrc_read_data_complete_handler_t)(struct ntr_rom_emu_t* romEmu);
typedef struct ntr_rom_emu_t
{
    int wordIdx;
    u32 cmd0;
    u32 cmd1;
    u32* readDataDestination;
    u32 readDataLimit;
    ntrc_read_data_complete_handler_t readDataCompleteHandler;
} ntr_rom_emu_t;

// the bus, as the test sees it
void ntrc_noPayload(pio_hw_t* pio);
void ntrc_beginWrite(pio_hw_t* pio, u32 len);
void ntrc_beginRead(pio_hw_t* pio, u32 len);
void ntrc_writeWord(pio_hw_t* pio, u32 word);
void ntrc_dmaToBus(const void* src, u32 len);
void ntrc_finishGameNoScrambleCmd0(ntr_rom_emu_t* romEmu);
void ntrc_finishGameNoScrambleCmd1(ntr_rom_emu_t* romEmu);
void ntrc_gameCmd0Dummy(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio);
void ntrc_gameCmd1Unknown(ntr_rom_emu_t* romEmu, u32 word, pio_hw_t* pio);
