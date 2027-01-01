// Returns a crashing application to the factory loader, which alone can replace it by USB.
//
// Loader state page, 0x0807F800:
//   word 0      0x55AA55AA means run the application. The loader reads no other word.
//   words 1-511 one word per event, programmed once each from the erased state.
// The loader and the stock update request rewrite the page but keep words 1-511, so old
// marks and foreign words can outlive an update. An identity word therefore opens each
// image's own section, and only marks in a section of this exact image count.
//
// The loader listens on USB only, never on a serial link, so recovery through this guard
// needs a USB connection to the gimbal.
#pragma once

#include <stdint.h>

namespace Siyi_A8 {

// Every pair of marks differs in both directions, so a half-programmed mark never
// reads as another mark. Anything unknown counts as a boot that did not finish.
constexpr uint32_t MARK_COLD = 0xA5C3965A;     // boot after the RAM cookie was lost
constexpr uint32_t MARK_WARM = 0x5A3CA569;     // boot after a reset that kept RAM
constexpr uint32_t MARK_HEALTHY = 0x3C5A69C3;

// Identity words: this tag, then 24 bits of the linker's build ID.
constexpr uint32_t IDENTITY_TAG = 0x69000000, IDENTITY_TAG_MASK = 0xFF000000;

// A warm boot after an unfinished one is a crash. Power loss also ends a boot without
// a crash, so those have their own, larger limit. Both reach the loader in the end.
constexpr uint32_t CRASH_LIMIT = 3;
constexpr uint32_t UNFINISHED_LIMIT = 8;
constexpr uint32_t RECLAIM_BELOW = 32;  // free words left when a healthy unit erases

// Marks of this image since the page was last erased, this boot included.
struct Boot_Counts {
    uint32_t recorded, unfinished, crashes;
};
Boot_Counts boot_guard_counts();

enum class Guard_Status : uint32_t { RECORDED, NO_READY_WORD, WRITE_FAILED, LOADER_ENTRY_FAILED };

// First code after reset. Uses only the stack. Does not return if it enters the loader.
extern "C" void boot_guard();

// Call once after verified normal running. Programs one word. When few words are left
// and erase_allowed is set it also erases the page, which stalls the CPU for a page
// erase and leaves the ready word absent until it is rewritten.
bool boot_guard_mark_healthy(bool erase_allowed);

// Erases the whole page, marks included, and resets into the loader, which then waits
// for USB. Protocols must go through request_loader(), not through this function.
// Returns only if flash refused both the erase and an overwrite.
void enter_loader();

}  // namespace Siyi_A8
