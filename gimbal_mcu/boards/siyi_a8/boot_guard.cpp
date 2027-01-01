#include "boot_guard.h"

#include "registers.h"
#include "retained.h"

extern "C" const uint8_t _build_id[20];

namespace Siyi_A8 {

#define GUARD_CODE __attribute__((section(".guard"), noinline))

namespace {

constexpr uint32_t COOKIE = 0x6B1D0C3E;

volatile uint32_t &word(uint32_t page, uint32_t index)
{
    return reg32(page + 4 * index);
}

// Bounded so that a flash fault cannot hang the guard: over 1 s at 8 MHz and 70 ms at
// 144 MHz, both longer than a page erase. No operation starts while flash is busy, so a
// stuck controller costs at most two of these waits and the loader's watchdog holds.
GUARD_CODE bool flash_idle()
{
    for (uint32_t i = 0; i < 0x100000; i++) {
        if ((reg32(FLASH_STS) & FLASH_BUSY) == 0) {
            return true;
        }
    }
    return false;
}

GUARD_CODE bool program(uint32_t page, uint32_t index, uint32_t value)
{
    if ((reg32(FLASH_STS) & FLASH_BUSY) != 0) {
        return false;
    }
    reg32(FLASH_STS) = FLASH_FLAGS;
    reg32(FLASH_CTRL) = FLASH_PROGRAM;
    word(page, index) = value;
    __asm volatile("dsb");
    flash_idle();
    reg32(FLASH_CTRL) = 0;
    return word(page, index) == value;
}

GUARD_CODE void erase_page(uint32_t page)
{
    if ((reg32(FLASH_STS) & FLASH_BUSY) != 0) {
        return;
    }
    reg32(FLASH_STS) = FLASH_FLAGS;
    reg32(FLASH_CTRL) = FLASH_PAGE_ERASE;
    reg32(FLASH_ADD) = page;
    reg32(FLASH_CTRL) = FLASH_PAGE_ERASE | FLASH_START;
    __asm volatile("dsb");
    flash_idle();
    reg32(FLASH_CTRL) = 0;
}

// Words that are in use, or that do not take the mark, are passed over. Moves index past the
// word written.
GUARD_CODE bool append(uint32_t &index, uint32_t mark)
{
    for (uint32_t failed = 0; failed < BAD_WORDS && index < PAGE_WORDS; index++) {
        if (word(MARK_PAGE, index) != 0xFFFFFFFF) {
            continue;
        }
        if (program(MARK_PAGE, index, mark)) {
            index++;
            return true;
        }
        failed++;
    }
    return false;
}

GUARD_CODE uint32_t identity_word()
{
    return IDENTITY_TAG | __builtin_bswap32(reg32(reinterpret_cast<uint32_t>(_build_id))) >> 8;
}

struct Scan {
    uint32_t next;        // first word after the last used one
    uint32_t crashes;
    uint32_t unfinished;
    bool own;             // the last section belongs to this image
    bool proven;          // and has a healthy mark
};

// Fills its argument field by field, so that no library function runs in the guard.
GUARD_CODE void scan_marks(Scan &result)
{
    uint32_t next = 0, crashes = 0, unfinished = 0;
    bool own = false, proven = false;
    const uint32_t identity = identity_word();
    for (uint32_t i = 0; i < PAGE_WORDS; i++) {
        const uint32_t mark = word(MARK_PAGE, i);
        if (mark == 0xFFFFFFFF) {  // not used yet, or it refused a mark
            continue;
        }
        next = i + 1;
        if ((mark & IDENTITY_TAG_MASK) == IDENTITY_TAG) {
            own = mark == identity;
            proven = false;
            crashes = 0;
            unfinished = 0;
            continue;
        }
        if (!own) {
            continue;
        }
        if (mark == MARK_HEALTHY) {
            proven = true;
            crashes = 0;
            unfinished = 0;
        } else if (mark == MARK_CRASHED || mark == MARK_STARTED) {
            if (mark == MARK_CRASHED && unfinished != 0) {
                crashes++;
            }
            unfinished++;
        }
    }
    result.next = next;
    result.crashes = crashes;
    result.unfinished = unfinished;
    result.own = own;
    result.proven = proven;
}

// Starts this image's section on an erased page with what is known so far, so that an erase
// never forgets a failed start.
GUARD_CODE bool rewrite(const Scan &scan, uint32_t mark)
{
    erase_page(MARK_PAGE);
    uint32_t next = 0;
    bool ok = append(next, identity_word()) && (!scan.proven || append(next, MARK_HEALTHY));
    for (uint32_t i = 0; ok && i < scan.unfinished; i++) {
        ok = append(next, i < scan.unfinished - scan.crashes ? MARK_STARTED : MARK_CRASHED);
    }
    return ok && append(next, mark);
}

GUARD_CODE Guard_Status record_start(bool crashed)
{
    if (word(STATE_PAGE, 0) != READY_WORD) {
        return Guard_Status::NO_READY_WORD;
    }
    // Once per reset, as stock does. Repeating the keys is not covered by the evidence.
    reg32(FLASH_KEY) = 0x45670123;
    reg32(FLASH_KEY) = 0xCDEF89AB;
    flash_idle();
    Scan scan;
    scan_marks(scan);
    Guard_Status status = Guard_Status::RECORDED;
    const uint32_t crashes = scan.crashes + (crashed && scan.unfinished != 0 ? 1U : 0U);
    if (crashes >= CRASH_LIMIT || scan.unfinished >= (scan.proven ? UNFINISHED_LIMIT : UNPROVEN_LIMIT)) {
        enter_loader();
        status = Guard_Status::LOADER_ENTRY_FAILED;
    }
    const uint32_t mark = crashed ? MARK_CRASHED : MARK_STARTED;
    uint32_t next = scan.next;
    if (((scan.own || append(next, identity_word())) && append(next, mark)) || rewrite(scan, mark)) {
        return status;
    }
    if (status == Guard_Status::RECORDED) {
        enter_loader();  // a start that cannot be counted must not repeat
        status = Guard_Status::WRITE_FAILED;
    }
    return status;
}

}  // namespace

bool boot_guard_usb_proven()
{
    Scan scan;
    scan_marks(scan);
    return scan.proven;
}

GUARD_CODE void enter_loader()
{
    uint32_t primask;
    __asm volatile("mrs %0, primask\n cpsid i" : "=r"(primask));
    Scan scan;
    scan_marks(scan);
    uint32_t next = scan.next;
    const bool ended = append(next, identity_word());  // this section
    erase_page(STATE_PAGE);
    if (word(STATE_PAGE, 0) == READY_WORD) {
        program(STATE_PAGE, 0, 0);
    }
    if (word(STATE_PAGE, 0) != READY_WORD) {
        if (!ended) {  // only now, so that a refusal costs the running unit one erase
            erase_page(MARK_PAGE);
        }
        retained.cookie = 0;
        __asm volatile("dsb");
        reg32(SCB_AIRCR) = AIRCR_RESET;
        __asm volatile("dsb");
        for (;;) {  // reset is already requested, outputs are off, watchdog is not fed
        }
    }
    __asm volatile("msr primask, %0" : : "r"(primask));
}

// Until the start is recorded this touches only the stack, three retained words, the reset
// flags, flash and its controller. The loader has already set the vector table address.
extern "C" GUARD_CODE void boot_guard()
{
    // Evidence of a crash must be positive. RAM that kept its cookie only says that power
    // was not away for long. The loader clears all cause bits after a watchdog reset and
    // at no other time, so none left means a watchdog reset.
    const uint32_t causes = reg32(RCC_RESET_FLAGS) & RESET_CAUSES;
    const bool watchdog = causes == 0 || (causes & RESET_BY_WATCHDOG) != 0;
    const bool kept = retained.cookie == COOKIE && retained.cookie_check == ~COOKIE;
    const bool crashed = kept && (retained.ending == ENDED_BY_FAULT || watchdog);
    retained.cookie = COOKIE;
    retained.cookie_check = ~COOKIE;
    retained.ending = 0;

    const Guard_Status status = record_start(crashed);
    reg32(SCB_VTOR) = APP_BASE;
    retained.guard_status = static_cast<uint32_t>(status);
    retained.warm_boot = kept;
}

// The tick keeps running: it can still stop the motors between flash stalls.
bool boot_guard_mark_healthy(bool erase_allowed)
{
    Scan scan;
    scan_marks(scan);
    uint32_t next = scan.next;
    const bool ok = (scan.unfinished == 0 && scan.proven) || append(next, MARK_HEALTHY);
    if (erase_allowed && (!ok || PAGE_WORDS - scan.next < RECLAIM_BELOW)) {
        erase_page(MARK_PAGE);
        next = 0;  // a cut before both are written only forgets the proof
        return append(next, identity_word()) && append(next, MARK_HEALTHY);
    }
    return ok;
}

Boot_Counts boot_guard_counts()
{
    Scan scan;
    scan_marks(scan);
    Boot_Counts counts{0, scan.unfinished, scan.crashes};
    bool own = false;
    for (uint32_t i = 0; i < scan.next && i < PAGE_WORDS; i++) {
        const uint32_t mark = word(MARK_PAGE, i);
        if ((mark & IDENTITY_TAG_MASK) == IDENTITY_TAG) {
            own = mark == identity_word();
        } else if (own && (mark == MARK_STARTED || mark == MARK_CRASHED)) {
            counts.recorded++;
        }
    }
    return counts;
}

}  // namespace Siyi_A8
