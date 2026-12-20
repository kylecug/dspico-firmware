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
#include "pico/stdlib.h"
#include "ff.h"			/* Obtains integer types */
#include "diskio.h"		/* Declarations of disk functions */
#include "hardware/structs/watchdog.h"

// Where a wait for the card is (kept over a watchdog reset, the log tells it after the start): bits 8..15 of scratch 2.
extern volatile u32 gIgmProgress;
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
            while (!gSdCard.TryReadSectorsSync(buff, sector, count))
            {
                gSdCard.Update();
                gIgmProgress++;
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
            while (!gSdCard.TryWriteSectorsSync(buff, sector, count))
            {
                gSdCard.Update();
                gIgmProgress++;
            }
            gIgmProgress++;
            IO_SPIN(0);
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

