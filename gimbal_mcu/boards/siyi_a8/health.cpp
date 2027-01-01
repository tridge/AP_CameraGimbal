// Health of the services that stabilisation does not need, for status messages and the LED.
#include "board.h"
#include "settings_flash.h"
#include "boot_guard.h"
#include "retained.h"

namespace Siyi_A8 {

namespace {

Board_Health board_health;

Status_Health status(Link_Health health)
{
    switch (health) {
    case Link_Health::WORKING:
        return Status_Health::OK;
    case Link_Health::RECOVERING:
        return Status_Health::DEGRADED;
    default:
        return Status_Health::FAILED;
    }
}

bool impaired(Status_Health health)
{
    return health == Status_Health::DEGRADED || health == Status_Health::FAILED;
}

}  // namespace

void board_health_update()
{
    Board_Health &h = board_health;
    h.external_link = status(uart_health(PORT_EXTERNAL));
    h.camera_link = status(uart_health(PORT_CAMERA));
    h.adc = status(adc_health());
#if SIYI_A8_USB_LOADER_ENTRY
    h.usb = usb_entry_alive() ? Status_Health::OK : Status_Health::FAILED;
#else
    h.usb = Status_Health::UNKNOWN;
#endif
    const bool degraded = !clock_state.crystal_ok || !imu_identified() || impaired(h.external_link) ||
                          impaired(h.camera_link) || impaired(h.adc) || impaired(h.usb) || settings_flash_worn() ||
                          motor_reduced();
    h.overall = degraded ? Status_Health::DEGRADED : Status_Health::OK;
}

const Board_Health &board_health_latest()
{
    return board_health;
}

uint32_t unit_faults()
{
    const Sensor_Frame &frame = sensors_latest();
    const bool settled = time_us() > 2000000;
    const bool faults[] = {!clock_state.crystal_ok, !imu_identified(), settled && !frame.imu_valid,
                           settled && !frame.encoder_valid[0], settled && !frame.encoder_valid[1],
                           settled && !frame.encoder_valid[2], retained.fault_count != 0,
                           retained.guard_status != static_cast<uint32_t>(Guard_Status::RECORDED)};
    uint32_t bits = integration_status().fault_bits << 8;
    if (!SIYI_A8_MOTOR_UNLOCK) {
        bits &= ~(1U << 8);
    }
    for (uint32_t i = 0; i < sizeof(faults); i++) {
        bits |= (faults[i] ? 1U : 0U) << i;
    }
    return bits;
}

}  // namespace Siyi_A8
