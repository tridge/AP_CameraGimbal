#pragma once

#include <cstdint>
#include <memory>
#include <vector>

class C13Pipeline {
public:
    C13Pipeline();
    ~C13Pipeline();
    static bool start_media();
    static void stop_media();
    bool open(unsigned stream, unsigned w, unsigned h, unsigned fps, unsigned kbps, bool hevc);
    bool video(std::vector<uint8_t> &frame, uint64_t &pts, bool &key, bool rotate);
    bool photo(std::vector<uint8_t> &jpeg);
private:
    struct State;
    std::unique_ptr<State> s;
};
