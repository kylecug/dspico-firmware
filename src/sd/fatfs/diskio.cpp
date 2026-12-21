/*-----------------------------------------------------------------------*/
/* Low level disk I/O module SKELETON for FatFs     (C)ChaN, 2019        */
/*-----------------------------------------------------------------------*/
/* If a working storage control module is available, it should be        */
/* attached to the FatFs via a glue function rather than modifying it.   */
/* This is an example of glue functions to attach various exsisting      */
/* storage control modules to the FatFs module with a defined API.       */
/*-----------------------------------------------------------------------*/

#include "../../common.h"
#include <stdio.h>
#include <string.h>
#include "pico/stdlib.h"
#include "ff.h"			/* Obtains integer types */
#include "diskio.h"		/* Declarations of disk functions */
#include "hardware/structs/watchdog.h"

// Where a wait for the card is (kept over a watchdog reset, the log tells it after the start): bits 8..15 of scratch 2.
extern volatile u32 gIgmProgress;
extern "C" void igmFr(u32 code, u32 arg); // the flight recorder (ntrCardRomGameIgmView.cpp)
extern "C" void ntrc_sdForgetReads(void); // the read buffers of the DS (ntrCardRomGameSd.cpp)
extern "C" volatile bool gSdFirmwareWaits; // no new operation of the DS begins while this waits for the card

// The sd card driver (rp2040_sdio.cpp) needs a buffer on a 4 byte boundary: its dma writes words and the check of the
// crc reads words, which on this processor stops with a hard fault when the address is not aligned. FatFs does not
// care: it reads whole sectors straight into buff + the bytes it already copied from the sector before, which is not
// aligned when the place in the file is not a multiple of four (a jump in a text). Such a transfer goes sector by
// sector through this buffer.
static u8 sBounce[512] __attribute__((aligned(4)));
volatile u32 gSdUnalignedCount;
#define IO_SPIN(n) (watchdog_hw->scratch[2] = (watchdog_hw->scratch[2] & ~0xFF00u) | ((u32)(n) << 8))

/* Definitions of physical drive number for each drive */
#define DEV_SD		0

/*-----------------------------------------------------------------------*/
/* Get Drive Status                                                      */
/*-----------------------------------------------------------------------*/

extern "C" DSTATUS disk_status (
    BYTE pdrv		/* Physical drive nmuber to identify the drive */
)
{
    return 0;
}



/*-----------------------------------------------------------------------*/
/* Inidialize a Drive                                                    */
/*-----------------------------------------------------------------------*/

extern "C" DSTATUS disk_initialize (
    BYTE pdrv				/* Physical drive nmuber to identify the drive */
)
{
    switch (pdrv)
    {
        case DEV_SD:
        {
            if (!gSdCard.TryInitialize())
            {
                return STA_NOINIT;
            }
            return 0;
        }
    }
    return STA_NOINIT;
}



/*-----------------------------------------------------------------------*/
/* Read Sector(s)                                                        */
/*-----------------------------------------------------------------------*/

extern "C" DRESULT __time_critical_func(disk_read) (
    BYTE pdrv,		/* Physical drive nmuber to identify the drive */
    BYTE *buff,		/* Data buffer to store read data */
    LBA_t sector,	/* Start sector in LBA */
    UINT count		/* Number of sectors to read */
)
{
    DRESULT res;
    int result;

    switch (pdrv)
    {
        case DEV_SD:
        {
            // when the card is busy with something begun elsewhere (the game reads it through the pio irq) that has to be
            // worked off first: without Update() here the wait never ends, the begun read is not served by anyone
            IO_SPIN(0x51);
            if (((u32)buff & 3) == 0)
            {
                igmFr(0x02, sector);
                gSdFirmwareWaits = true;
                while (!gSdCard.TryReadSectorsSync(buff, sector, count))
                {
                    gSdCard.Update();
                    gIgmProgress++;
                }
                gSdFirmwareWaits = false;
            }
            else
            {
                gSdUnalignedCount++;
                igmFr(0x03, sector);
                for (UINT i = 0; i < count; i++)
                {
                    gSdFirmwareWaits = true;
                    while (!gSdCard.TryReadSectorsSync(sBounce, sector + i, 1))
                    {
                        gSdCard.Update();
                        gIgmProgress++;
                    }
                    gSdFirmwareWaits = false;
                    memcpy(buff + i * 512, sBounce, 512);
                }
            }
            gIgmProgress++;
            IO_SPIN(0);
            return RES_OK;
        }
    }

    return RES_PARERR;
}



/*-----------------------------------------------------------------------*/
/* Write Sector(s)                                                       */
/*-----------------------------------------------------------------------*/

#if FF_FS_READONLY == 0

extern "C" DRESULT disk_write (
    BYTE pdrv,			/* Physical drive nmuber to identify the drive */
    const BYTE *buff,	/* Data to be written */
    LBA_t sector,		/* Start sector in LBA */
    UINT count			/* Number of sectors to write */
)
{
    DRESULT res;
    int result;

    switch (pdrv)
    {
        case DEV_SD:
        {
            IO_SPIN(0x52);
            if (((u32)buff & 3) == 0)
            {
                igmFr(0x04, sector);
                gSdFirmwareWaits = true;
                while (!gSdCard.TryWriteSectorsSync(buff, sector, count))
                {
                    gSdCard.Update();
                    gIgmProgress++;
                }
                gSdFirmwareWaits = false;
            }
            else
            {
                gSdUnalignedCount++;
                igmFr(0x05, sector);
                for (UINT i = 0; i < count; i++)
                {
                    memcpy(sBounce, buff + i * 512, 512);
                    gSdFirmwareWaits = true;
                    while (!gSdCard.TryWriteSectorsSync(sBounce, sector + i, 1))
                    {
                        gSdCard.Update();
                        gIgmProgress++;
                    }
                    gSdFirmwareWaits = false;
                }
            }
            gIgmProgress++;
            IO_SPIN(0);
            // what the DS read before may have changed: its read buffers must not serve it again
            ntrc_sdForgetReads();
            return RES_OK;
        }
    }

    return RES_PARERR;
}

#endif


/*-----------------------------------------------------------------------*/
/* Miscellaneous Functions                                               */
/*-----------------------------------------------------------------------*/

extern "C" DRESULT disk_ioctl (
    BYTE pdrv,		/* Physical drive nmuber (0..) */
    BYTE cmd,		/* Control code */
    void *buff		/* Buffer to send/receive control data */
)
{
    return RES_PARERR;
}

