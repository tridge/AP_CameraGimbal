// USB serial port of the gimbal MCU: the owner's status link and the only way back to the
// factory loader. Identity, endpoints, packet memory, clock, pins and pull-up match the
// loader and the stock application, so a host sees the same port whichever of them runs.
//
// Everything after usb_init() happens in the USB interrupt. It needs neither the main loop
// nor the control loop. Its priority is the lowest, so control, sensors and the tick
// interrupt it at any point, and it never masks interrupts except to enter the loader.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace Siyi_A8 {

// After the sensors, before the tick starts. Does nothing without the crystal, because the
// internal oscillator cannot clock USB.
void usb_init();

// Main loop, any rate. Proves the interrupt path by pending it, checks the registers and
// starts the driver again if either fails.
void usb_poll(uint64_t now_us);

// True while usb_poll() sees the interrupt run, the registers intact and the request code
// answer a built-in request. Needs no host and no cable.
bool usb_serviced();

struct Usb_Counters {
    uint32_t interrupts;
    uint32_t bus_resets;
    uint32_t restarts;       // by usb_poll()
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
