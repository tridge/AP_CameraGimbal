// Sanitized interface checks. Nothing in this TU is linked into the board ELF.
#include "../../boards/siyi_a8_diag/controller_adapter.h"

#include <assert.h>
#include <math.h>

using namespace Diagnostic;

static void step(Controller &controller, uint64_t now_us, Sample sample, bool fault)
{
    Output output{7, {1, -1, 1}, 0};
    controller.step(now_us, sample, nullptr, output);
    assert((output.faults != 0) == fault);
    assert(!output.enabled_axes);
    for (float demand : output.torque_nm) {
        assert(demand == 0);
    }
}

int main()
{
    const Output blocked = Inhibited_Drive::apply({7, {1, -1, 1}, 0});
    assert(!Inhibited_Drive::enable() && !blocked.enabled_axes);
    for (float demand : blocked.torque_nm) {
        assert(demand == 0);
    }
    Controller a{}, b{};
    step(a, UINT64_MAX - 999, {UINT64_MAX - 999, 7, {}, {}}, false);
    step(b, 1000, {1000, 7, {}, {}}, false);
    step(a, 0, {0, 7, {}, {}}, true);
    step(b, 2500, {2500, 7, {}, {}}, false);
    step(b, 4001, {4001, 7, {}, {}}, true);
    step(b, 5001, {5001, 7, {}, {}}, true);
    const Sample invalid[] = {{1001, 7, {}, {}}, {1000, 0, {}, {}},
                              {1000, 7, {NAN}, {}}, {1000, 7, {}, {INFINITY}}};
    for (const Sample &sample : invalid) {
        Controller controller{};
        step(controller, 1000, sample, true);
    }
    axis_pid axis{1, 1, 0, 0.25f, 0};
    float demand = 0;
    assert(axis_pid_step(&axis, 1, 0, 0.001f, &demand) && demand == 0.25f);
    assert(axis_pid_step(&axis, -1, 0, 0.001f, &demand) && demand == -0.25f);
}
