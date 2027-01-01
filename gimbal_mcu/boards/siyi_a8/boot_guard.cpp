#include "boot_guard.h"

#include "registers.h"
#include "retained.h"

namespace Siyi_A8 {

#define GUARD_CODE __attribute__((section(".guard"), noinline))

namespace {

constexpr uint32_t COOKIE = 0x6B1D0C3E;

volatile uint32_t &state_word(uint32_t index)
{
    return reg32(STATE_PAGE + 4 * index);
}

// Bounded so that a flash fault cannot hang the guard. Longer than any page erase.
GUARD_CODE void flash_wait()
{
    for (uint32_t i = 0; i < 0x200000 && (reg32(FLASH_STS) & FLASH_BUSY) != 0; i++) {
    }
}

GUARD_CODE void flash_begin(uint32_t operation)
{
    flash_wait();
    reg32(FLASH_STS) = FLASH_FLAGS;
    reg32(FLASH_CTRL) = operation;
}

GUARD_CODE bool program(uint32_t index, uint32_t value)
{
    flash_begin(FLASH_PROGRAM);
    state_word(index) = value;
    __asm volatile("dsb");
    flash_wait();
    reg32(FLASH_CTRL) = 0;
    return state_word(index) == value;
}

GUARD_CODE void erase_state_page()
{
    flash_begin(FLASH_PAGE_ERASE);
    reg32(FLASH_ADD) = STATE_PAGE;
    reg32(FLASH_CTRL) = FLASH_PAGE_ERASE | FLASH_START;
    __asm volatile("dsb");
    flash_wait();
    reg32(FLASH_CTRL) = 0;
}

// A word that fails to verify is left behind and the next one is tried.
GUARD_CODE bool append(uint32_t index, uint32_t mark)
{
    for (uint32_t tries = 0; tries < 4 && index < STATE_WORDS; tries++, index++) {
        if (program(index, mark)) {
            return true;
        }
    }
    return false;
}

struct Scan {
    uint32_t next;        // first word after the last used one
    uint32_t crashes;
    uint32_t unfinished;
};

GUARD_CODE Scan scan_marks()
{
    Scan scan{1, 0, 0};
    for (uint32_t i = 1; i < STATE_WORDS; i++) {
        const uint32_t mark = state_word(i);
        if (mark == 0xFFFFFFFF) {
            continue;
        }
        scan.next = i + 1;
        if (mark == MARK_HEALTHY) {
            scan.crashes = 0;
            scan.unfinished = 0;
            continue;
        }
        if (mark == MARK_WARM && scan.unfinished != 0) {
            scan.crashes++;
        }
        scan.unfinished++;
    }
    return scan;
}

}  // namespace

GUARD_CODE void enter_loader()
{
    __asm volatile("cpsid i");
    erase_state_page();
    if (state_word(0) == READY_WORD) {
        program(0, 0);
    }
    if (state_word(0) != READY_WORD) {
        retained.cookie = 0;
        __asm volatile("dsb");
        reg32(SCB_AIRCR) = AIRCR_RESET;
        __asm volatile("dsb");
        for (;;) {  // reset is already requested, outputs are off, watchdog is not fed
        }
    }
}

extern "C" GUARD_CODE void boot_guard()
{
    reg32(SCB_VTOR) = APP_BASE;
    const bool warm = retained.cookie == COOKIE && retained.cookie_check == ~COOKIE;
    retained.cookie = COOKIE;
    retained.cookie_check = ~COOKIE;
    retained.warm_boot = warm;

    if (state_word(0) != READY_WORD) {
        retained.guard_status = static_cast<uint32_t>(Guard_Status::NO_READY_WORD);
        return;
    }
    // Once per reset, as stock does. Repeating the keys is not covered by the evidence.
    reg32(FLASH_KEY) = 0x45670123;
    reg32(FLASH_KEY) = 0xCDEF89AB;
    Scan scan = scan_marks();
    Guard_Status status = Guard_Status::RECORDED;
    const bool crashed = warm && scan.unfinished != 0;
    if (scan.crashes + (crashed ? 1U : 0U) >= CRASH_LIMIT || scan.unfinished >= UNFINISHED_LIMIT) {
        enter_loader();
        status = Guard_Status::LOADER_ENTRY_FAILED;
    }
    const uint32_t mark = warm ? MARK_WARM : MARK_COLD;
    bool recorded = append(scan.next, mark);
    if (!recorded && scan.next >= STATE_WORDS) {
        // Normally unreachable: a healthy unit reclaims the page long before this. The
        // mark goes first, so an interruption ends in the loader and never unguarded.
        erase_state_page();
        recorded = append(1, mark);
        program(0, READY_WORD);
    }
    if (!recorded && status == Guard_Status::RECORDED) {
        status = Guard_Status::WRITE_FAILED;
    }
    retained.guard_status = static_cast<uint32_t>(status);
}

bool boot_guard_mark_healthy(bool erase_allowed)
{
    uint32_t primask;
    __asm volatile("mrs %0, primask\n cpsid i" : "=r"(primask));
    bool ok = true;
    if (state_word(0) == READY_WORD) {
        const Scan scan = scan_marks();
        if (scan.unfinished != 0) {
            ok = append(scan.next, MARK_HEALTHY);
        }
        if (erase_allowed && STATE_WORDS - scan.next < RECLAIM_BELOW) {
            erase_state_page();
            ok = program(0, READY_WORD) || program(0, READY_WORD);
        }
    }
    __asm volatile("msr primask, %0" : : "r"(primask));
    return ok;
}

}  // namespace Siyi_A8
