#pragma once
#include "camera_app/calibration.h"
#include "encoder_owner.h"
#include "camera_app/mp4.h"
#include "camera_app/thermal_stream.h"
#include <atomic>
#include <mutex>
#include <string>
namespace ca_zt30 {
// Shared H264/metadata MP4 writers. The RGB and thermal encoder consumers
// serialize writes with start/stop; no SDK lease survives into filesystem I/O.
class Recording {
public:
    ~Recording() { close(); }
    void configure(const char *root,unsigned width,unsigned height,ca_thermal_stream *raw);
    int set(bool active);
    int close() { return set(false); }
    bool active() const { return enabled.load(); }
    bool files_open() const { return files_open_flag.load(); } // until the files are closed, after active() is false
    const char *path() const { return active()?paths[0].c_str():nullptr; }
    const char *path_at(unsigned index) const; // 0 and 1 the videos, 2 the raw thermal file
    void frame(unsigned,const EncodedFrame&,uint64_t,bool,const ca_optics&);
private:
    int stop_locked();
    int paths_for_capture();
    std::mutex lock;
    std::atomic<bool> enabled{false};
    std::atomic<bool> files_open_flag{false};
    std::string root,paths[2];
    unsigned width=0,height=0;
    ca_mp4 *writers[2]{};
    bool waiting[2]{true,true};
    ca_thermal_stream *raw=nullptr;
    mutable char raw_path[4096]{};
};
}
