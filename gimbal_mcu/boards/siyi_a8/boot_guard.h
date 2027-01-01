// Returns a crashing application to the factory loader, which alone can replace it by USB.
//
// The loader starts the application while word 0 of its page at 0x0807F800 is 0x55AA55AA.
// A start that cannot be recorded, even after an erase, goes to the loader: an image that
// cannot be counted could otherwise crash for ever. A mark word that refuses is passed over.
// The guard touches that page only to enter the loader. Its own marks are in the last page
// of the application window, one word per event, each programmed once. Losing that page to
// a power cut loses the count, never the application. An identity word opens each image's
// section, and only marks in the last section, if it is this exact image's, count.
//
// The loader listens on USB only, never on a serial link, so recovery through this guard
// needs a USB connection to the gimbal.
#pragma once

#include <stdint.h>

// On in every build that links the USB driver, which can call request_loader(). See board.h.
#ifndef SIYI_A8_USB_LOADER_ENTRY
#define SIYI_A8_USB_LOADER_ENTRY 1
#endif

namespace Siyi_A8 {

// Every pair of marks differs in both directions, so a half-programmed mark never reads
// as another mark. Unknown words come from a power cut and are ignored.
constexpr uint32_t MARK_STARTED = 0xA5C3965A;
constexpr uint32_t MARK_CRASHED = 0x5A3CA569;  // a start after a recorded fault or a watchdog reset
constexpr uint32_t MARK_HEALTHY = 0x3C5A69C3;

// Identity words: this tag, then 24 bits of the linker's build ID.
constexpr uint32_t IDENTITY_TAG = 0x69000000, IDENTITY_TAG_MASK = 0xFF000000;

// Crashes with evidence reach the loader after three in a row. Starts that merely ended,
// by power loss or by a crash that left no evidence, have a larger limit. Until a host has
// reached this image over USB, that limit is the only way back to the loader. It is then
// small, and every start counts, however long it lasts.
constexpr uint32_t CRASH_LIMIT = 3;
constexpr uint32_t UNFINISHED_LIMIT = 32, UNPROVEN_LIMIT = 8;
constexpr uint32_t BAD_WORDS = 32;      // that refuse a mark in a row before the page is erased
constexpr uint32_t RECLAIM_BELOW = 32;  // free words left when a healthy unit erases

// Marks of this image since the page was last erased, this boot included.
struct Boot_Counts {
    uint32_t recorded, unfinished, crashes;
};
Boot_Counts boot_guard_counts();

enum class Guard_Status : uint32_t { RECORDED, NO_READY_WORD, WRITE_FAILED, LOADER_ENTRY_FAILED };

// First code after reset. Uses only the stack. Does not return if it enters the loader.
extern "C" void boot_guard();

// Call once after verified normal running, and only if a host has received a reply over USB,
// now or in an earlier start of this image. The mark is the lasting proof of that.
// Programs one word. When few words are left and erase_allowed is set it also erases the
// mark page, which stalls the CPU for a page erase. The ready word is not involved.
bool boot_guard_mark_healthy(bool erase_allowed);

// This image was marked healthy since it was installed, so a host has reached it over USB.
bool boot_guard_usb_proven();

// Ends this image's count, erases the loader's page and resets into the loader, which then
// waits for USB. Protocols must go through request_loader(), not through this function.
// Returns only if flash refused both the erase and an overwrite, with interrupts as before.
void enter_loader();

}  // namespace Siyi_A8
