#pragma once
#include "ntrCardRom.h"

static inline void ntrc_finishGameNoScrambleCmd1WithReadPayload(ntr_rom_emu_t* romEmu, u32* payloadDestination,
    u32 payloadLength, ntrc_read_data_complete_handler_t payloadCompleteCallback)
{
    romEmu->readDataDestination = payloadDestination;
    romEmu->readDataLimit = payloadLength;
    romEmu->readDataCompleteHandler = payloadCompleteCallback;
}
