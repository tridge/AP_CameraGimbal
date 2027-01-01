// USB serial port of the gimbal MCU: the owner's status link and the only way back to the
// factory loader. Identity, endpoints, packet memory, clock, pins and pull-up match the
// loader and the stock application, so a host sees the same port whichever of them runs.
//
// After the start everything happens in the USB interrupt. It needs neither the main loop
// nor the control loop. Its priority is the lowest, so control, sensors and the tick
// interrupt it at any point, and it never masks interrupts except to enter the loader.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace Siyi_A8 {

// usb_loader_entry() in board.h starts the driver on its first call. Later calls prove the
// interrupt path by pending it, check the registers and start the driver again if either
// fails. Without the crystal it does nothing, because the internal oscillator cannot clock
// USB, and the unit never counts as healthy. Nor does it until a host took one reply.

// True while the interrupt is seen to run, the registers are intact and the request code
// recognizes a built-in update request. Needs no host and no cable.
bool usb_serviced();

struct Usb_Counters {
    uint32_t interrupts;
    uint32_t bus_resets;
    uint32_t restarts;       // by usb_loader_entry()
    uint32_t dropped_replies;  // the host did not read
};
const Usb_Counters &usb_counters();

// USB interrupt only. All or nothing. Never waits: a reply that does not fit is dropped.
bool usb_send(const uint8_t *data, size_t length);

// Request handling in usb_requests.cpp, called from the USB interrupt.
void requests_init();
void requests_reset();     // the host went away: forget a partial request
void requests_receive(const uint8_t *data, size_t length);
bool requests_self_test();

}  // namespace Siyi_A8
