// Joins the serial protocols to control, settings and status. Main loop only, except where
// stated. Control itself is in control.cpp.
#include <new>
#include <string.h>

#include "boot_guard.h"
#include "control.h"
#include "board_profile.h"
#include "protocols/core_settings.h"
#include "registers.h"
#include "retained.h"
#include "settings_flash.h"

extern "C" const uint8_t _build_id[20];

namespace Siyi_A8 {

namespace {

using namespace Gimbal::Protocol;

static_assert(sizeof(Stored_Settings) == 4 * SETTINGS_WORDS, "the flash record holds exactly the settings");

class Flash_Storage : public Settings_Storage {
public:
    bool save(const Stored_Settings &settings) override
    {
        uint32_t words[SETTINGS_WORDS];
        memcpy(words, &settings, sizeof(words));
        return settings_flash_save(words);
    }
};

// Core_Settings checks and stores values against a controller of its own, which never runs.
// The real one belongs to control and gets the changed profile from here.
class Board_Settings : public Settings_Port {
public:
    Board_Settings() : core_(unused_, board_profile, board_gains, storage_) {}

    Gimbal::Profile begin()
    {
        uint32_t words[SETTINGS_WORDS];
        Stored_Settings stored;
        const bool found = settings_flash_load(words);
        memcpy(&stored, words, sizeof(stored));
        core_.begin(found ? &stored : nullptr);
        return core_.profile();
    }
    uint8_t count() const override { return core_.count(); }
    bool read(uint8_t index, apcam_gmcu_param &out) const override { return core_.read(index, out); }
    bool failed() const override { return core_.failed(); }
    apcam_gmcu_result write(uint8_t index, float value) override
    {
        if (!control_reserve()) {
            return APCAM_GMCU_BUSY;
        }
        apcam_gmcu_param before{};
        core_.read(index, before);
        const apcam_gmcu_result result = core_.write(index, value);
        const bool changed = result == APCAM_GMCU_STORED && before.value != value;
        const Gimbal::Profile profile = core_.profile();
        control_apply(changed ? &profile : nullptr);
        return result;
    }

private:
    Gimbal::Controller unused_;
    Flash_Storage storage_;
    Core_Settings core_;
};

// Built in place at start, as in control.cpp.
alignas(Board_Settings) uint8_t settings_memory[sizeof(Board_Settings)];
alignas(Link) uint8_t link_memory[sizeof(Link)];
Board_Settings &settings = *reinterpret_cast<Board_Settings *>(settings_memory);
Link &link = *reinterpret_cast<Link *>(link_memory);

char build_text[APCAM_GMCU_VERSION + 1];
Gimbal::Command waiting;
bool has_waiting;
uint64_t attitude_us, updated_us, missed_us;
uint32_t last_missed;

// Version, kind and the start of the build ID, as the camera's web page shows it
void make_build_text()
{
    const char *const KIND = SIYI_A8_MOTOR_UNLOCK ? "-bench-" : "-diag-";
    constexpr char HEX[] = "0123456789abcdef";
    size_t n = 0;
    for (int shift = 16; shift >= 0; shift -= 8) {
        uint32_t part = FIRMWARE_VERSION >> shift & 0xFF;
        static_assert((FIRMWARE_VERSION & 0xFF) < 10 && (FIRMWARE_VERSION >> 8 & 0xFF) < 10 &&
                          (FIRMWARE_VERSION >> 16 & 0xFF) < 10, "one digit each");
        build_text[n++] = static_cast<char>('0' + part);
        build_text[n++] = '.';
    }
    n--;
    for (size_t i = 0; KIND[i] != 0; i++) {
        build_text[n++] = KIND[i];
    }
    for (size_t i = 0; i < 6; i++) {
        build_text[n++] = HEX[_build_id[i] >> 4];
        build_text[n++] = HEX[_build_id[i] & 15];
    }
}

// Different after every reset. The low 9 bits are the boot guard's place in its page, which
// moves with each start. The rest mixes RAM that is random after power loss and carries the
// last seed after any other reset.
uint32_t boot_id()
{
    uint32_t used = PAGE_WORDS;
    while (used > 0 && reg32(MARK_PAGE + 4 * (used - 1)) == 0xFFFFFFFF) {
        used--;
    }
    uint32_t hash = 0x811C9DC5 ^ used;
    for (uint32_t offset = 0; offset < 0x100; offset += 4) {
        hash = (hash ^ reg32(reinterpret_cast<uint32_t>(&retained) + offset)) * 0x01000193;
        hash ^= hash >> 15;
    }
    retained.boot_seed = hash;
    return hash << 9 | (used & 0x1FF);
}

uint8_t link_health(Status_Health health)
{
    return static_cast<uint8_t>(health);
}

Status status_now(uint64_t now_us)
{
    const uint32_t missed = control_overruns() + sensors_timeouts() + sensors_rejected();
    if (missed != last_missed) {
        last_missed = missed;
        missed_us = now_us;
    }
    const bool late = missed_us != 0 && age_us(now_us, missed_us) < 1000000;
    Status status = control_status();
    const Board_Health board = board_health_latest();
    status.link_health[APCAM_GMCU_LINK_EXTERNAL] = link_health(board.external_link);
    status.link_health[APCAM_GMCU_LINK_CAMERA] = link_health(board.camera_link);
    status.link_health[APCAM_GMCU_LINK_ADC] = link_health(board.adc);
    status.link_health[APCAM_GMCU_LINK_USB] = link_health(board.usb);
    status.motors_latched = motors_latched();
    if (status.motors_latched && status.refusal == 0) {
        status.refusal = static_cast<uint8_t>(Gimbal::Command_Result::NOT_ACTIVE);
    }
    if (!clock_state.crystal_ok || unit_faults() != 0) {
        status.health = APCAM_GMCU_HEALTH_FAILED;
    } else if (status.health == APCAM_GMCU_HEALTH_OK && (late || board.overall == Status_Health::DEGRADED)) {
        status.health = APCAM_GMCU_HEALTH_DEGRADED;
    }
    return status;
}

void receive(uint64_t now_us)
{
    uint8_t data[64];
    for (size_t n = uart_read(PORT_CAMERA, data, sizeof(data)), i = 0; i < n; i++) {
        link.receive_camera(data[i], now_us);
    }
    for (size_t n = uart_read(PORT_EXTERNAL, data, sizeof(data)), i = 0; i < n; i++) {
        link.receive_external(data[i], now_us);
    }
}

void transmit(uint64_t now_us)
{
    uint8_t data[128];
    if (uart_wants_data(PORT_CAMERA)) {
        uart_write(PORT_CAMERA, data, link.pull_camera(data, sizeof(data), now_us));
    }
    if (uart_wants_data(PORT_EXTERNAL)) {
        uart_write(PORT_EXTERNAL, data, link.pull_external(data, sizeof(data), now_us));
    }
}

}  // namespace

void integration_init(const Calibration &calibration)
{
    new (settings_memory) Board_Settings;
    const Gimbal::Profile profile = settings.begin();
    control_init(calibration, profile);

    make_build_text();
    Config config{};
    config.stabilised = true;
    config.accept_motion = SIYI_A8_MOTOR_UNLOCK != 0;  // nothing can follow it otherwise
    config.camera_must_answer = true;  // a camera too old to show or stop motion never sees any
    config.boot_id = boot_id();
    config.firmware_version = FIRMWARE_VERSION;
    config.build_id = build_text;
    config.uid = static_cast<uint64_t>(reg32(0x1FFFF7F4)) << 32 | reg32(0x1FFFF7F0);  // as usb_requests.cpp
    for (uint8_t i = 0; i < AXES; i++) {
        config.angle_min_rad[i] = board_profile.axis[i].min_rad;
        config.angle_max_rad[i] = board_profile.axis[i].max_rad;
    }
    new (link_memory) Link(config, &settings);
}

void integration_poll(uint64_t now_us)
{
    receive(now_us);
    if (link.take_disarm()) {
        motors_record(MOTORS_LATCHED);
        motor_stop();  // at once. Control follows before its next step
        control_disarm();
        has_waiting = false;
    }
    // The reply to a disarm must describe a state after it. Nothing newer overtakes it.
    if (control_disarmed()) {
        if (now_us - updated_us >= 1000) {
            updated_us = now_us;
            link.update(now_us, status_now(now_us));
        }
        Motion_Command motion;
        if (!has_waiting && link.take_command(now_us, motion)) {
            waiting = controller_command(motion);
            has_waiting = true;
        }
        if (has_waiting && control_command(waiting)) {
            has_waiting = false;
        }
    }
    if (link.attitude().receipt_us != attitude_us) {
        attitude_us = link.attitude().receipt_us;
        control_vehicle(aircraft_attitude(link.attitude()));
    }
    transmit(now_us);
#if SIYI_A8_USB_LOADER_ENTRY
    usb_loader_entry(now_us);
#endif
}

uint32_t link_frames(Port port)
{
    return (port == PORT_CAMERA ? link.camera_rx() : link.external_rx()).frames;
}

Loader_Refusal request_loader(Request_Link link)
{
    if (link != Request_Link::USB) {
        return Loader_Refusal::LINK;
    }
    if (motor_active()) {
        return Loader_Refusal::MOTORS_ACTIVE;
    }
    heater_output_kill();
    enter_loader();
    return Loader_Refusal::FLASH;
}

namespace {
uint64_t usb_reported_us;
bool host_served;
}

void usb_entry_report(uint64_t now_us)
{
    usb_reported_us = now_us;
}

bool usb_entry_alive()
{
    return usb_reported_us != 0 && time_us() - usb_reported_us < 100000;
}

void usb_host_report()
{
    host_served = true;
}

bool usb_host_served()
{
    return host_served;
}

#if SIYI_A8_TEST_UPDATE_ENTRY

extern "C" {
volatile uint32_t test_update_request;  // 1 + Request_Link
volatile uint32_t test_update_answer;   // 1 + Loader_Refusal
volatile uint32_t test_usb_fault;       // not zero: the device is not initialized or not serviced
volatile uint32_t test_usb_no_host;     // not zero: no host ever gets a reply

void usb_loader_entry(uint64_t now_us)
{
    if (test_usb_fault != 0) {
        return;
    }
    usb_entry_report(now_us);
    if (test_usb_no_host == 0) {
        usb_host_report();
    }
    const uint32_t request = test_update_request;
    if (request != 0) {
        test_update_request = 0;
        test_update_answer =
            1 + static_cast<uint32_t>(request_loader(static_cast<Request_Link>(request - 1)));
    }
}
}

#endif

}  // namespace Siyi_A8
