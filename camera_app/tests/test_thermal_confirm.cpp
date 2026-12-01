#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "test_media_backend.h"
#include "camera_app/binlog.h"
#include <assert.h>
#include <atomic>
#include <stdio.h>
#include <unistd.h>

static std::atomic<unsigned> module_gain{0}, module_palette{3};
static std::atomic<unsigned> gain_sets{0}, palette_sets{0}, palette_reads{0};
static bool fail_live_gain, hold_palette_read;
static std::atomic<bool> gain_pending{false}, gain_settling{false};

class ModuleBackend final : public TestMediaBackend {
public:
    int get_thermal_gain(uint8_t *gain) override
    {
        if (fail_live_gain) {
            while (!gain_pending) usleep(1000);
        } else if (!gain_sets) {
            return -1;
        }
        *gain = gain_settling ? unsigned(CA_THERMAL_GAIN_HIGH) : module_gain.load();
        return 0;
    }
    int set_thermal_gain(uint8_t gain) override
    {
        if (fail_live_gain && gain == 0) {
            // Keep the failed command in flight across the first confirmation read.
            gain_pending = true;
            while (palette_reads < 2) usleep(1000);
            return -1;
        }
        module_gain = gain;
        gain_sets++;
        return 0;
    }
    int get_thermal_palette(uint8_t *palette) override
    {
        *palette = module_palette;
        if (++palette_reads == 2 && hold_palette_read) {
            while (!palette_sets) usleep(1000);
        }
        return fail_live_gain || palette_sets ? 0 : -1;
    }
    int set_thermal_palette(uint8_t palette) override
    {
        if (hold_palette_read || palette_sets > 0) module_palette = palette;
        palette_sets++;
        return 0;
    }
};
std::unique_ptr<APC_Media_Backend> APC_Media_Backend::create(const ca_media_config &)
{ return std::unique_ptr<APC_Media_Backend>(new ModuleBackend); }
bool ca_binlog_active(void) { return false; }
void ca_log(const char *format, ...) { (void)format; }
uint64_t ca_binlog_time_us(void) { return 0; }
void ca_binlog_emit(uint8_t, const void *, size_t) {}
int ca_backend_set_gimbal_rates(ca_backend *, float, float) { return 0; }

static bool wait_for(struct ca_media *media, unsigned want_gain, unsigned want_palette, unsigned seconds)
{
    for (unsigned i = 0; i < seconds * 20; i++) {
        uint8_t gain, palette;
        if (module_gain == want_gain && module_palette == want_palette &&
            ca_media_cached_thermal_controls(media, &gain, &palette) &&
            gain == want_gain && palette == want_palette) return true;
        usleep(50000);
    }
    return false;
}

int main(void)
{
    struct ca_media *media;
    struct ca_media_config config = {};
    config.settings.thermal_gain = CA_THERMAL_GAIN_HIGH;
    config.settings.thermal_palette = CA_PALETTE_WHITE_HOT;
    assert(ca_media_open(&media, &config) == 0);
    // Neither control answers until written. The first palette write is ignored.
    assert(wait_for(media, 1, CA_PALETTE_IRONBOW, 5));
    // Keep gain settling while the monitor retries the ignored palette write.
    gain_settling = true;
    unsigned live_sets = 0;
    while (palette_sets < 2 && live_sets < 60) {
        assert(ca_media_set_thermal_gain(media, 0) == 0);
        live_sets++;
        usleep(250000);
    }
    assert(palette_sets == 2 && gain_sets == 1 + live_sets);
    gain_settling = false;
    assert(wait_for(media, 0, CA_PALETTE_WHITE_HOT, 15));
    assert(gain_sets == 1 + live_sets && palette_sets == 2);
    ca_media_close(media);

    fail_live_gain = true;
    palette_reads = gain_sets = palette_sets = 0;
    assert(ca_media_open(&media, &config) == 0);
    assert(ca_media_set_thermal_gain(media, 0) < 0);
    assert(wait_for(media, 1, CA_PALETTE_WHITE_HOT, 5));
    assert(gain_sets == 1 && palette_sets == 0);
    ca_media_close(media);
    // Change the palette after the confirming poll has sampled the old one.
    fail_live_gain = false;
    hold_palette_read = true;
    palette_reads = palette_sets = 0;
    assert(ca_media_open(&media, &config) == 0);
    while (palette_reads < 2) usleep(1000);
    assert(ca_media_set_thermal_palette(media, CA_PALETTE_IRONBOW) == 0);
    while (palette_reads < 4) usleep(1000);
    assert(wait_for(media, 1, CA_PALETTE_IRONBOW, 1));
    assert(palette_sets == 1);
    ca_media_close(media);
    puts("PASS saved thermal gain and palette are confirmed at startup and live changes kept");
    return 0;
}
