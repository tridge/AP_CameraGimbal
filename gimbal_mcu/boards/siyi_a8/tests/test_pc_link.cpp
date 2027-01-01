// The streaming parser against a reference that looks at whole buffers, plus reply framing.
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

#include "drivers/pc_link.h"

using Gimbal::Pc_Link_Frame;
using Gimbal::Pc_Link_Parser;

#define CHECK(x) \
    do { \
        if (!(x)) { \
            fprintf(stderr, "line %d: %s\n", __LINE__, #x); \
            return 1; \
        } \
    } while (0)

static bool header_ok(const std::vector<uint8_t> &d, size_t i)
{
    return i + 11 <= d.size() && d[i] == 0xAA && d[i + 1] <= 3 && d[i + 2] <= 2 && d[i + 4] == 0x55 &&
           d[i + 8] == 0x2E && d[i + 9] == 0xF0;
}

// Commands of every frame, found by scanning from the start.
static std::vector<int> reference(const std::vector<uint8_t> &d)
{
    std::vector<int> found;
    for (size_t i = 0; i < d.size();) {
        if (!header_ok(d, i)) {
            i++;
            continue;
        }
        const size_t end = i + 11 + d[i + 3];
        if (end >= d.size()) {
            break;
        }
        if (d[end] == 0x66) {
            found.push_back(d[i + 10] << 8 | d[i + 3]);
            i = end + 1;
        } else {
            i = end;  // the byte in place of the end mark may start the next frame
        }
    }
    return found;
}

int main()
{
    std::mt19937 random(1);
    size_t frames = 0, bytes = 0;
    for (int round = 0; round < 20000; round++) {
        std::vector<uint8_t> data;
        const int pieces = 1 + random() % 8;
        for (int p = 0; p < pieces; p++) {
            const int kind = random() % 4;
            if (kind == 0) {
                for (int i = random() % 20; i > 0; i--) {
                    data.push_back(static_cast<uint8_t>(random()));
                }
                continue;
            }
            const uint8_t length = static_cast<uint8_t>(random() % (random() % 4 ? 12 : 256));
            std::vector<uint8_t> frame = {0xAA, static_cast<uint8_t>(random() % 4), static_cast<uint8_t>(random() % 3),
                                          length, 0x55, 0xAA, static_cast<uint8_t>(random()), 0xD0, 0x2E, 0xF0,
                                          static_cast<uint8_t>(random())};
            for (int i = 0; i < length; i++) {
                frame.push_back(random() % 3 ? 0xAA : 0x66);
            }
            frame.push_back(0x66);
            if (kind == 2) {
                frame[random() % frame.size()] ^= static_cast<uint8_t>(1U << random() % 8);
            } else if (kind == 3) {
                frame.resize(random() % frame.size());
            }
            data.insert(data.end(), frame.begin(), frame.end());
        }
        Pc_Link_Parser parser;
        parser.reset();
        Pc_Link_Frame frame;
        std::vector<int> found;
        for (uint8_t byte : data) {
            if (parser.feed(byte, frame)) {
                found.push_back(frame.command << 8 | frame.length);
                CHECK(parser.idle());
            }
        }
        CHECK(found == reference(data));
        frames += found.size();
        bytes += data.size();
    }
    CHECK(frames > 10000);

    uint8_t out[300], payload[255] = {1, 2, 3};
    CHECK(Gimbal::pc_link_reply(out, 14, 1, 0x20, payload, 3) == 0);
    CHECK(Gimbal::pc_link_reply(out, 15, 0x1234, 0x20, payload, 3) == 15);
    CHECK(out[0] == 0xAA && out[3] == 3 && out[5] == 0x34 && out[6] == 0x12 && out[13] == 3 && out[14] == 0x66);
    CHECK(Gimbal::pc_link_reply(out, sizeof(out), 1, 0x20, payload, 255) == 267);
    printf("%zu frames in %zu bytes\n", frames, bytes);
    return 0;
}
