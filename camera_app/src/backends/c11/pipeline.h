#pragma once
#include "vendor_video.h"
#include "apcam/c11_zoom.h"
#include <vector>

class C11Pipeline
{
  public:
    bool open();
    bool set_zoom(C11Zoom crop);
    bool set_inverted(bool inverted);
    bool video(std::vector<uint8_t> &data, uint64_t &pts, bool &key);
    bool photo(std::vector<uint8_t> &data);
    ~C11Pipeline();

  private:
    struct Path {
        c11_path id{};
        bool opened{}, started{};
    };
    struct Encoder : Path {
        c11_ring ring{};
        uint8_t *mapping{};
    };
    bool configure_encoder(Encoder &, bool jpeg);
    bool pull(Encoder &, uint32_t codec, std::vector<uint8_t> &data, uint64_t &pts, bool &key);
    Path cap_ctrl, proc_ctrl, scale_ctrl, cap, full, intermediate, preview;
    Encoder avc, jpeg;
    unsigned initialized{}, bound{};
};
