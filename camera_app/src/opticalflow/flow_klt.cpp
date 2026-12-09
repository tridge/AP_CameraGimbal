// The flow engine: the opticalflow library's KLT tracker.
#include "camera_app/optical_flow.h"
#include "opticalflow/klt.h"
#include <new>

struct ca_flow_engine {
    opticalflow::KLTTracker tracker;
    uint64_t previous_us = 0;
};

ca_flow_engine *ca_flow_engine_create()
{
    ca_flow_engine *engine = new (std::nothrow) ca_flow_engine;
    if (engine && !engine->tracker.init(CA_FLOW_MAX_WIDTH, CA_FLOW_MAX_HEIGHT)) {
        delete engine;
        return nullptr;
    }
    return engine;
}

void ca_flow_engine_destroy(ca_flow_engine *engine)
{
    delete engine;
}

void ca_flow_engine_reset(ca_flow_engine *engine)
{
    if (!engine) return;
    engine->tracker.reset();
}

ca_flow_result ca_flow_engine_update(ca_flow_engine *engine, const ca_flow_frame &frame)
{
    ca_flow_result r;
    if (!engine) return r;
    const opticalflow::KLTResult k = engine->tracker.update(frame.pixels, frame.width, frame.height, frame.width);
    // The tracker has already dropped its previous frame on ERROR.
    if (k.status == opticalflow::KLTStatus::ERROR) return r;
    if (k.status != opticalflow::KLTStatus::NO_PREVIOUS)
        r.dt_s = float(int64_t(frame.timestamp_us - engine->previous_us) * 1e-6);
    engine->previous_us = frame.timestamp_us;
    r.corners = k.corners;
    r.tracked = k.tracked;
    r.flow_x_px = k.flow_x;
    r.flow_y_px = k.flow_y;
    switch (k.status) {
    case opticalflow::KLTStatus::OK: r.status = CA_FLOW_OK; break;
    case opticalflow::KLTStatus::NO_PREVIOUS: r.status = CA_FLOW_NO_PREVIOUS; break;
    case opticalflow::KLTStatus::NO_CORNERS: r.status = CA_FLOW_NO_CORNERS; break;
    case opticalflow::KLTStatus::NOT_TRACKED: r.status = CA_FLOW_NOT_TRACKED; break;
    case opticalflow::KLTStatus::ERROR: break;
    }
    return r;
}
