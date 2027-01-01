// Keeps one small record in the two pages below the boot guard's page.
//
// Records are appended, so saving only programs blank words and stalls the core for one
// word at a time. Pages are erased at start only, before the sensors and motors run. The
// newest record stays in its page until a copy in the other page has been verified, so a
// power cut at any point leaves either the old or the new record.
#pragma once

#include <stdint.h>

namespace Siyi_A8 {

constexpr uint32_t SETTINGS_WORDS = 7;

// Once, before the tick starts. May erase one page. False if nothing valid is stored.
bool settings_flash_load(uint32_t (&record)[SETTINGS_WORDS]);

// Main loop. True once the record is in flash and verified. Refused while motors are active
// or when this start has used up the space. Never erases.
bool settings_flash_save(const uint32_t (&record)[SETTINGS_WORDS]);

// One page no longer erases. Saving goes on in the other until that is full.
bool settings_flash_worn();

}  // namespace Siyi_A8
