// Query the WN2640's frame extrema with the C13's installed infrared SDK.
// This short-lived process owns its handles and file descriptors for one read.
#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

struct frame_extrema {
    float maximum_c, minimum_c;
    uint16_t maximum_x, maximum_y, minimum_x, minimum_y;
};

struct digital_output {
    uint32_t enabled, format, rate, reserved;
};

static int start_video(void *lib, void *commands)
{
    int (*get_output)(void *, struct digital_output *) = dlsym(lib, "adv_digital_video_output_get");
    int (*set_output)(void *, struct digital_output) = dlsym(lib, "adv_digital_video_output_set");
    int (*get_yuv)(void *, uint32_t *) = dlsym(lib, "adv_yuv_format_get");
    int (*set_yuv)(void *, uint32_t) = dlsym(lib, "adv_yuv_format_set");
    struct digital_output output = {0};
    if (!get_output || !set_output || !get_yuv || !set_yuv)
        return 1;
    int rc = get_output(commands, &output);
    if (rc) { fprintf(stderr, "thermal output query failed: %d\n", rc); return 1; }
    if (output.enabled != 1 || output.format != 1 || output.rate != 30) {
        output.enabled = 1;
        output.format = 1;
        output.rate = 30;
        rc = set_output(commands, output);
        if (rc) { fprintf(stderr, "thermal output enable failed: %d\n", rc); return 1; }
        sleep(1);
    }
    for (unsigned attempt = 0; attempt < 10; ++attempt) {
        uint32_t yuv = 0;
        rc = get_yuv(commands, &yuv);
        if (!rc) {
            if (yuv == 2) return 0;
            if (set_yuv(commands, 2)) return 1;
        }
        usleep(200000);
    }
    fprintf(stderr, "thermal YUV readback failed: %d\n", rc);
    return 1;
}

int main(int argc, char **argv)
{
    if (argc > 2 || (argc == 2 && strcmp(argv[1], "--start-video"))) return 2;
    void *cam = dlopen("libircam.so", RTLD_NOW | RTLD_GLOBAL);
    void *bus = dlopen("libiri2c.so", RTLD_NOW | RTLD_GLOBAL);
    void *cmd = dlopen("libircmd.so", RTLD_NOW);
    if (!cam || !bus || !cmd) return 1;
    int (*make_control)(void **) = dlsym(cam, "ir_control_handle_create");
    void *(*make_bus)(void *) = dlsym(bus, "iri2c_handle_create");
    int (*open_bus)(void *, const char *) = dlsym(bus, "iri2c_device_open");
    void *(*make_command)(void *) = dlsym(cmd, "ircmd_create_handle");
    int (*read_extrema)(void *, struct frame_extrema *) = dlsym(cmd, "basic_frame_temp_info_get");
    if (!make_control || !make_bus || !open_bus || !make_command || !read_extrema) return 1;
    void *control = NULL;
    if (make_control(&control) || !control) return 1;
    void *transport = make_bus(control);
    if (!transport || open_bus(transport, "/dev/i2c-1") != 0) return 1;
    void *commands = make_command(control);
    if (!commands) return 1;
    if (argc == 2) return start_video(cmd, commands);
    struct frame_extrema v = {.maximum_c = NAN, .minimum_c = NAN};
    if (read_extrema(commands, &v) != 0 ||
        !isfinite(v.minimum_c) || !isfinite(v.maximum_c) || v.minimum_c <= -273.15f ||
        v.maximum_c < v.minimum_c ||
        v.maximum_x >= 640 || v.minimum_x >= 640 || v.maximum_y >= 512 || v.minimum_y >= 512)
        return 1;
    printf("{\"minimum_c\":%.2f,\"minimum_x\":%u,\"minimum_y\":%u,"
           "\"maximum_c\":%.2f,\"maximum_x\":%u,\"maximum_y\":%u}\n",
           (double)v.minimum_c, v.minimum_x, v.minimum_y,
           (double)v.maximum_c, v.maximum_x, v.maximum_y);
    return 0;
}
