#pragma once
#include "common.h"

// The log over USB: when the USB cable is in (VBUS), the firmware itself is a USB serial port (CDC ACM) and sends
// every line of the log to the PC. The DS keeps the card; nothing is written to the sd card while a program on the PC
// has the port open. A DS program that uses the USB port itself (USB_SUB_COMMAND_INIT) gets it: the firmware lets go
// and takes it again when the DS is done with it (deinit, reset of the DS).

#ifdef __cplusplus
extern "C" {
#endif

extern volatile bool gUsbLogActive;    // the firmware has the USB port now
extern volatile bool gUsbLogListening; // a program on the PC has the port open (DTR): the log goes there only

/// @brief Puts text (lines ending in '\n') into the buffer that goes to the PC. Never waits: when the buffer is full
///        the oldest text goes. Kept from the start of the chip, so the PC also gets what happened before it came.
void usbLog_write(const char* text, u32 length);

/// @brief The work of the main loop: starts or stops the port with VBUS, answers the PC, sends the buffer.
void usbLog_task(void);

/// @brief The DS takes the USB port (from the pio irq, before its dcd_init).
void usbLog_dsTakes(void);

/// @brief The DS is done with the USB port (its deinit, or a reset of the DS).
void usbLog_dsReleased(void);

#ifdef __cplusplus
}
#endif
