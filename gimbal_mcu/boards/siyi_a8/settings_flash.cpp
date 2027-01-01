#include "settings_flash.h"

#include "board.h"
#include "registers.h"

namespace Siyi_A8 {

namespace {

// Each record is its number, the data and a CRC-32 over both.
constexpr uint32_t SLOT_WORDS = SETTINGS_WORDS + 2;
constexpr uint32_t SLOTS = PAGE_WORDS / SLOT_WORDS;
constexpr uint32_t SPARE_SLOTS = 16;  // free at start, so that many saves fit one power-up
constexpr uint32_t BLANK = 0xFFFFFFFF;
constexpr uint32_t PAGES = 2;
static_assert(SETTINGS_PAGE + PAGES * 4 * PAGE_WORDS == MARK_PAGE, "settings end where the guard's page starts");

uint32_t page, next_slot = SLOTS, newest_number;  // unusable until loaded

volatile uint32_t &word(uint32_t in_page, uint32_t slot, uint32_t index)
{
    return reg32(SETTINGS_PAGE + 4 * (in_page * PAGE_WORDS + slot * SLOT_WORDS + index));
}

uint32_t checksum(uint32_t number, const uint32_t (&data)[SETTINGS_WORDS])
{
    uint32_t crc = BLANK;
    for (uint32_t i = 0; i <= SETTINGS_WORDS; i++) {
        crc ^= i == 0 ? number : data[i - 1];
        for (uint32_t bit = 0; bit < 32; bit++) {
            crc = (crc >> 1) ^ ((crc & 1) != 0 ? 0xEDB88320U : 0U);
        }
    }
    return ~crc;
}

bool settings_idle()
{
    for (uint32_t i = 0; i < 0x100000; i++) {  // longer than a page erase, as in the guard
        if ((reg32(FLASH_STS) & FLASH_BUSY) == 0) {
            return true;
        }
    }
    return false;
}

// The guard has unlocked flash in this start. If it did not, nothing changes and the check
// after each write fails.
bool settings_program(volatile uint32_t &target, uint32_t value)
{
    if (!settings_idle()) {
        return false;
    }
    reg32(FLASH_STS) = FLASH_FLAGS;
    reg32(FLASH_CTRL) = FLASH_PROGRAM;
    target = value;
    __asm volatile("dsb");
    const bool finished = settings_idle();
    reg32(FLASH_CTRL) = 0;
    return finished && target == value;
}

void erase(uint32_t which)
{
    if (which >= PAGES || !settings_idle()) {
        return;
    }
    reg32(FLASH_STS) = FLASH_FLAGS;
    reg32(FLASH_CTRL) = FLASH_PAGE_ERASE;
    reg32(FLASH_ADD) = SETTINGS_PAGE + which * 4 * PAGE_WORDS;
    reg32(FLASH_CTRL) = FLASH_PAGE_ERASE | FLASH_START;
    __asm volatile("dsb");
    settings_idle();
    reg32(FLASH_CTRL) = 0;
}

bool blank(uint32_t in_page, uint32_t slot)
{
    for (uint32_t i = 0; i < SLOT_WORDS; i++) {
        if (word(in_page, slot, i) != BLANK) {
            return false;
        }
    }
    return true;
}

// Slots after the last used one.
uint32_t first_free(uint32_t in_page)
{
    uint32_t slot = SLOTS;
    while (slot > 0 && blank(in_page, slot - 1)) {
        slot--;
    }
    return slot;
}

bool settings_append(const uint32_t (&record)[SETTINGS_WORDS])
{
    while (next_slot < SLOTS) {
        const uint32_t slot = next_slot++;
        bool good = true;
        for (uint32_t i = 0; i < SETTINGS_WORDS && good; i++) {
            good = settings_program(word(page, slot, i + 1), record[i]);
        }
        good = good && settings_program(word(page, slot, SLOT_WORDS - 1), checksum(newest_number + 1, record)) &&
               settings_program(word(page, slot, 0), newest_number + 1);
        if (good) {
            newest_number++;
            return true;
        }
        if (blank(page, slot)) {  // flash takes nothing at all
            next_slot = slot;
            return false;
        }
    }
    return false;
}

}  // namespace

bool settings_flash_load(uint32_t (&record)[SETTINGS_WORDS])
{
    bool found = false;
    newest_number = 0;
    page = 0;
    for (uint32_t p = 0; p < PAGES; p++) {
        for (uint32_t slot = 0; slot < SLOTS; slot++) {
            const uint32_t number = word(p, slot, 0);
            if (number == BLANK || (found && number <= newest_number)) {
                continue;
            }
            uint32_t data[SETTINGS_WORDS];
            for (uint32_t i = 0; i < SETTINGS_WORDS; i++) {
                data[i] = word(p, slot, i + 1);
            }
            if (word(p, slot, SLOT_WORDS - 1) != checksum(number, data)) {
                continue;
            }
            found = true;
            newest_number = number;
            page = p;
            for (uint32_t i = 0; i < SETTINGS_WORDS; i++) {
                record[i] = data[i];
            }
        }
    }
    next_slot = first_free(page);
    if (SLOTS - next_slot < SPARE_SLOTS) {  // nearly full, or not in use for settings yet
        page ^= found ? 1U : 0U;
        if (first_free(page) != 0) {
            erase(page);
        }
        next_slot = first_free(page);
        if (found) {
            settings_append(record);  // if this fails, the old page still holds it
        }
    }
    return found;
}

bool settings_flash_save(const uint32_t (&record)[SETTINGS_WORDS])
{
    return !motor_active() && settings_append(record);
}

}  // namespace Siyi_A8
