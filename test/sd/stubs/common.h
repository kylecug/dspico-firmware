// PC stand-in for the firmware's common.h: only what ntrCardRomGameSd.cpp uses, with a simulated SD card.
#pragma once
#include <stdint.h>
#include <stddef.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t s32;
typedef volatile uint32_t vu32;

#define __scratch_y(x)
#define __time_critical_func(f) f

// The simulated card: an operation is begun at once (like the real one) and carried out over the next steps of the
// main loop (Update). The data moves at a random step of the operation, as the dma of the real card does.
class SdCard
{
public:
    bool IsReady() const { return _busy == 0; }
    bool TryBeginReadSectors(u8* dst, u32 sector, u32 count);
    bool TryBeginWriteSectors(const u8* src, u32 sector, u32 count, bool keepSequentialWriteOpen);
    void Update(); // one step
    // for the test
    int _busy = 0;      // steps left
    int _moveAt = 0;    // the step at which the data moves
    bool _isWrite = false;
    u8* _buf = nullptr;
    u32 _sector = 0;
    int _owner = 0;     // 0: the game (DS), 1: the main loop of the firmware
};
extern SdCard gSdCard;
