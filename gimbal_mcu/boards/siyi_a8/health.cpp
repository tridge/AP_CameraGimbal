// Health of the services that stabilisation does not need, for status messages and the LED.
#include "board.h"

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
                          impaired(h.camera_link) || impaired(h.adc) || impaired(h.usb);
    h.overall = degraded ? Status_Health::DEGRADED : Status_Health::OK;
}

const Board_Health &board_health_latest()
{
    return board_health;
}

}  // namespace Siyi_A8
