// The log over USB: a USB serial port (CDC ACM) of the firmware itself, on the dcd of this firmware (the same driver
// that the DS uses when a DS program drives the USB port). The events of the controller come through the same queue
// (usbEventQueue.c), but without the card irq to the DS, and the main loop works them off here: a small device stack
// that answers what Windows, Linux and macOS ask of a serial port, and sends the log on a bulk endpoint.
#include "common.h"
#include <string.h>
#include "hardware/structs/usb.h"
#include "hardware/gpio.h"
#include "tinyusb/dcd.h"
#include "usbEventQueue.h"
#include "powerSaving.h"
#include "usbLog.h"

volatile bool gUsbLogActive;
volatile bool gUsbLogListening;
extern "C" volatile bool gUsbEventsNoCardIrq; // usbEventQueue.c

static volatile bool sDsOwnsUsb;
static bool sConfigured;
static bool sTxBusy;
static u32 sVbusLowSince;
static u32 sLastVbusCheck;

// ---- the buffer to the PC
#define RING_SIZE 4096
static char sRing[RING_SIZE];
static volatile u32 sRingHead; // written next
static volatile u32 sRingTail; // sent next

extern "C" void usbLog_write(const char* text, u32 length)
{
    // from the main loop only (the log of the firmware): no lock needed against the sender, which is the main loop too
    for (u32 i = 0; i < length; i++)
    {
        const u32 next = (sRingHead + 1) % RING_SIZE;
        if (next == sRingTail)
            sRingTail = (sRingTail + 1) % RING_SIZE; // full: the oldest goes
        sRing[sRingHead] = text[i];
        sRingHead = next;
    }
}

// ---- descriptors
#define EP_NOTIFY   0x81
#define EP_DATA_OUT 0x02
#define EP_DATA_IN  0x82

static const u8 sDeviceDescriptor[18] =
{
    18, 1, 0x00, 0x02,  // USB 2.0
    0xEF, 0x02, 0x01,   // miscellaneous, interface association (the class is in the IAD)
    64,                 // packet size of ep0
    0x8A, 0x2E,         // Raspberry Pi
    0x0A, 0x00,         // "Pico" serial port (as the pico sdk's stdio_usb)
    0x00, 0x01,         // device 1.00
    1, 2, 3,            // strings: manufacturer, product, serial
    1                   // configurations
};

static const u8 sConfigDescriptor[75] =
{
    9, 2, 75, 0, 2, 1, 0, 0x80, 50,             // configuration: 2 interfaces, bus powered, 100 mA
    8, 0x0B, 0, 2, 0x02, 0x02, 0x00, 0,          // interface association: interfaces 0 and 1, CDC ACM
    9, 4, 0, 0, 1, 0x02, 0x02, 0x00, 0,          // interface 0: communication, ACM, 1 endpoint
    5, 0x24, 0x00, 0x20, 0x01,                   // header, CDC 1.20
    5, 0x24, 0x01, 0x00, 1,                      // call management: data interface 1
    4, 0x24, 0x02, 0x02,                         // ACM: line coding and serial state
    5, 0x24, 0x06, 0, 1,                         // union: master 0, slave 1
    7, 5, EP_NOTIFY, 0x03, 16, 0, 16,            // notification endpoint, interrupt in
    9, 4, 1, 0, 2, 0x0A, 0x00, 0x00, 0,          // interface 1: data, 2 endpoints
    7, 5, EP_DATA_OUT, 0x02, 64, 0, 0,           // bulk out
    7, 5, EP_DATA_IN, 0x02, 64, 0, 0             // bulk in
};

static const u8 sString0[4] = { 4, 3, 0x09, 0x04 }; // English (US)

static u32 makeString(u8* dst, const char* text)
{
    u32 n = 0;
    while (text[n] && n < 30)
    {
        dst[2 + n * 2] = (u8)text[n];
        dst[3 + n * 2] = 0;
        n++;
    }
    dst[0] = (u8)(2 + n * 2);
    dst[1] = 3;
    return dst[0];
}

// ---- ep0
enum : u8 { CTRL_IDLE, CTRL_DATA_IN, CTRL_STATUS_OUT, CTRL_DATA_OUT, CTRL_STATUS_IN };
static u8 sCtrlStage;
static u8 sCtrlBuffer[80] __attribute__((aligned(4)));
static u8 sOutBuffer[64] __attribute__((aligned(4)));
static u8 sTxBuffer[256] __attribute__((aligned(4)));
static u8 sLineCoding[7] = { 0x00, 0xC2, 0x01, 0x00, 0, 0, 8 }; // 115200 8N1 (not used: it is a log)
static u8 sAddress;
static bool sAddressPending;
static u8 sOutRequest;

static void sendIn(const u8* data, u32 length)
{
    if (length > sizeof(sCtrlBuffer))
        length = sizeof(sCtrlBuffer);
    memcpy(sCtrlBuffer, data, length);
    sCtrlStage = CTRL_DATA_IN;
    dcd_edpt_xfer(0, 0x80, sCtrlBuffer, (u16)length);
}

static void statusIn(void)
{
    sCtrlStage = CTRL_STATUS_IN;
    dcd_edpt_xfer(0, 0x80, nullptr, 0);
}

static void receiveOut(u8 request, u32 length)
{
    if (length > sizeof(sCtrlBuffer))
        length = sizeof(sCtrlBuffer);
    sOutRequest = request;
    sCtrlStage = CTRL_DATA_OUT;
    dcd_edpt_xfer(0, 0x00, sCtrlBuffer, (u16)length);
}

static void stall(void)
{
    sCtrlStage = CTRL_IDLE;
    dcd_edpt_stall(0, 0x80);
    dcd_edpt_stall(0, 0x00);
}

static void openEndpoint(u8 address, u8 type, u16 size)
{
    tusb_desc_endpoint_t endpoint;
    memset(&endpoint, 0, sizeof(endpoint));
    endpoint.bLength = 7;
    endpoint.bDescriptorType = 5;
    endpoint.bEndpointAddress = address;
    endpoint.bmAttributes.xfer = type;
    endpoint.wMaxPacketSize = size;
    dcd_edpt_open(0, &endpoint);
}

static void configure(u8 value)
{
    dcd_edpt_close_all(0); // also gives the buffers of the endpoints back
    sConfigured = false;
    sTxBusy = false;
    if (value == 1)
    {
        openEndpoint(EP_NOTIFY, 3, 16);
        openEndpoint(EP_DATA_OUT, 2, 64);
        openEndpoint(EP_DATA_IN, 2, 64);
        dcd_edpt_xfer(0, EP_DATA_OUT, sOutBuffer, sizeof(sOutBuffer));
        sConfigured = true;
    }
}

static void handleSetup(u32 e0, u32 e1)
{
    const u32 direction = (e0 >> 29) & 1;
    const u16 wLength = (u16)((e0 >> 16) & 0x1FFF);
    const u16 wIndex = (u16)(e0 & 0xFFFF);
    const u16 wValue = (u16)(e1 & 0xFFFF);
    const u8 bRequest = (u8)((e1 >> 16) & 0xFF);
    const u8 bmRequestType = (u8)(((e1 >> 24) & 0x7F) | (direction << 7));
    const u8 type = (bmRequestType >> 5) & 3;
    const u8 recipient = bmRequestType & 0x1F;
    u8 reply[2] = { 0, 0 };

    sCtrlStage = CTRL_IDLE;
    if (type == 0) // standard
    {
        switch (bRequest)
        {
            case 6: // GET_DESCRIPTOR
            {
                const u8 kind = wValue >> 8;
                const u8 index = wValue & 0xFF;
                const u8* data = nullptr;
                u32 length = 0;
                static u8 sString[64];
                if (kind == 1)
                {
                    data = sDeviceDescriptor;
                    length = sizeof(sDeviceDescriptor);
                }
                else if (kind == 2)
                {
                    data = sConfigDescriptor;
                    length = sizeof(sConfigDescriptor);
                }
                else if (kind == 3)
                {
                    static const char* const kStrings[] = { "", "DSpico", "DSpico log", "IGM1" };
                    if (index == 0)
                    {
                        data = sString0;
                        length = sizeof(sString0);
                    }
                    else if (index < 4)
                    {
                        length = makeString(sString, kStrings[index]);
                        data = sString;
                    }
                }
                if (!data)
                    return stall(); // device qualifier and the rest: a full speed device has none
                sendIn(data, length < wLength ? length : wLength);
                return;
            }
            case 5: // SET_ADDRESS: the address counts after the status stage
                sAddress = wValue & 0x7F;
                sAddressPending = true;
                return statusIn();
            case 9: // SET_CONFIGURATION
                configure(wValue & 0xFF);
                return statusIn();
            case 8: // GET_CONFIGURATION
                reply[0] = sConfigured ? 1 : 0;
                return sendIn(reply, 1);
            case 0: // GET_STATUS
                return sendIn(reply, wLength < 2 ? wLength : 2);
            case 1: // CLEAR_FEATURE
                if (recipient == 2 && wValue == 0)
                    dcd_edpt_clear_stall(0, wIndex & 0xFF);
                return statusIn();
            case 3: // SET_FEATURE
                return statusIn();
            case 10: // GET_INTERFACE
                return sendIn(reply, 1);
            case 11: // SET_INTERFACE
                return statusIn();
        }
        return stall();
    }
    if (type == 1) // class (CDC)
    {
        switch (bRequest)
        {
            case 0x20: // SET_LINE_CODING
                return receiveOut(bRequest, wLength < 7 ? wLength : 7);
            case 0x21: // GET_LINE_CODING
                return sendIn(sLineCoding, wLength < 7 ? wLength : 7);
            case 0x22: // SET_CONTROL_LINE_STATE: DTR is "a program has the port open"
                gUsbLogListening = (wValue & 1) != 0;
                return statusIn();
            case 0x23: // SEND_BREAK
                return statusIn();
        }
    }
    stall();
}

static void handleXfer(u8 endpoint, u32 length)
{
    switch (endpoint)
    {
        case 0x80:
            if (sCtrlStage == CTRL_DATA_IN)
            {
                sCtrlStage = CTRL_STATUS_OUT;
                dcd_edpt_xfer(0, 0x00, nullptr, 0);
            }
            else if (sCtrlStage == CTRL_STATUS_IN)
            {
                if (sAddressPending)
                {
                    usb_hw->dev_addr_ctrl = sAddress;
                    sAddressPending = false;
                }
                sCtrlStage = CTRL_IDLE;
            }
            break;
        case 0x00:
            if (sCtrlStage == CTRL_DATA_OUT)
            {
                if (sOutRequest == 0x20 && length >= 7)
                    memcpy(sLineCoding, sCtrlBuffer, 7);
                statusIn();
            }
            else
            {
                sCtrlStage = CTRL_IDLE;
            }
            break;
        case EP_DATA_IN:
            sTxBusy = false;
            break;
        case EP_DATA_OUT:
            // what the PC sends is not used yet (later: commands); take the next packet
            if (sConfigured)
                dcd_edpt_xfer(0, EP_DATA_OUT, sOutBuffer, sizeof(sOutBuffer));
            break;
    }
}

static void busReset(void)
{
    sConfigured = false;
    sTxBusy = false;
    sCtrlStage = CTRL_IDLE;
    sAddressPending = false;
    gUsbLogListening = false;
}

// ---- start and stop
static bool vbus(void)
{
    return gpio_get(PIN_USB_VBUS);
}

static void start(void)
{
    pwr_disableUsbPowerSaving();
    gUsbEventsNoCardIrq = true;
    usb_clearEventQueue();
    busReset();
    gUsbLogActive = true;
    dcd_init(0, nullptr);
    dcd_int_enable(0);
}

static void stop(bool powerDown)
{
    gUsbLogActive = false;
    gUsbLogListening = false;
    dcd_int_disable(0);
    dcd_disconnect(0);
    dcd_deinit(0);
    usb_clearEventQueue();
    gUsbEventsNoCardIrq = false;
    busReset();
    if (powerDown)
        pwr_enableUsbPowerSaving();
}

extern "C" void usbLog_dsTakes(void)
{
    sDsOwnsUsb = true;
    if (gUsbLogActive)
        stop(false); // the DS starts the clocks again itself
}

extern "C" void usbLog_dsReleased(void)
{
    sDsOwnsUsb = false; // the main loop takes the port again when VBUS is there
}

// Off for now: e3658bb, which started the port when GPIO 24 read high, did not start on the DS at all (white screen
// without the cable, "failed to mount sd card" and an unknown USB device with it). Until it is known why, the port
// is never started; the lines still go to the buffer, and the log of the reader tells what GPIO 24 reads.
#define USBLOG_START_ENABLED 0

extern "C" void usbLog_task(void)
{
    if (!USBLOG_START_ENABLED || sDsOwnsUsb)
        return;
    const u32 now = time_us_32();
    if (now - sLastVbusCheck > 250000)
    {
        sLastVbusCheck = now;
        if (!gUsbLogActive)
        {
            if (vbus())
                start();
        }
        else if (vbus())
        {
            sVbusLowSince = 0;
        }
        else if (sVbusLowSince == 0)
        {
            sVbusLowSince = now | 1;
        }
        else if (now - sVbusLowSince > 1000000)
        {
            stop(true); // the cable is out: save the power
            sVbusLowSince = 0;
        }
    }
    if (!gUsbLogActive)
        return;

    for (int i = 0; i < 32 && gUsbLogActive && !sDsOwnsUsb; i++)
    {
        const u32 e = usb_dequeueEvent() & 0x7FFFFFFFu;
        if (e == USB_EVENT_NONE)
            break;
        if (e & 0x40000000u)
            handleSetup(e, usb_dequeueEvent() & 0x7FFFFFFFu);
        else if ((e & 0x70000000u) == 0x30000000u)
            handleXfer((u8)(e & 0xFF), (e >> 8) & 0xFFFFF);
        else if ((e & 0x70000000u) == 0x20000000u)
            ; // start of frame
        else if (e == USB_EVENT_BUS_RESET || e == USB_EVENT_UNPLUGGED)
            busReset();
    }

    if (gUsbLogActive && !sDsOwnsUsb && sConfigured && gUsbLogListening && !sTxBusy && sRingTail != sRingHead)
    {
        u32 n = 0;
        u32 tail = sRingTail;
        while (tail != sRingHead && n < sizeof(sTxBuffer) - 1)
        {
            sTxBuffer[n++] = (u8)sRing[tail];
            tail = (tail + 1) % RING_SIZE;
        }
        if ((n & 63) == 0 && n > 1)
        {
            n--; // a transfer that ends on a full packet would need a zero length packet: leave a byte for the next
            tail = (tail + RING_SIZE - 1) % RING_SIZE;
        }
        sRingTail = tail;
        sTxBusy = true;
        dcd_edpt_xfer(0, EP_DATA_IN, sTxBuffer, (u16)n);
    }
}
