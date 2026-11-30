// ARM EABI declarations for the media libraries on the C11 0.3.6 root filesystem.
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef uint32_t c11_path;
typedef struct { uint32_t width, height; } c11_dimensions;

struct c11_pool {
    uint32_t bank, type, block_bytes, blocks, reserved[2];
};
struct c11_memory_config { struct c11_pool pool[128]; };

enum {
    C11_CAP_DRIVER = 3, C11_CAP_CROP = 6, C11_CAP_OUT = 8,
    C11_CAP_CTRL = 11, C11_CAP_IN = 12,
    C11_PROC_DEV_CONFIG = 3, C11_PROC_CTRL = 4, C11_PROC_IN_CROP_PSR = 8, C11_PROC_OUT = 9,
    C11_PROC_FUNC_CONFIG = 24,
    C11_ENC_PATH_CONFIG = 2, C11_ENC_BUFINFO = 3, C11_ENC_IN = 4,
    C11_ENC_OUT_ENC_PARAM = 5, C11_ENC_OUT_VUI = 6,
    C11_ENC_OUT_RATE_CONTROL = 8, C11_ENC_FUNC_CONFIG = 26,
    C11_ENC_JPEG = 0, C11_ENC_H264 = 1, C11_ENC_H265 = 2,
    C11_RAW10 = 0x410a0000, C11_YUV420 = 0x520c0420,
};

struct c11_cap_driver {
    char sensor[32];
    uint32_t interface_type, unknown36[8], sensor_pin, unknown72[2], unknown80;
    int32_t lanes[8];
    uint32_t unknown116[15], hdr_option;
};
struct c11_cap_input {
    uint32_t sensor_mode, frame_rate;
    c11_dimensions dim;
    uint32_t pixel_format, frames;
};
struct c11_cap_output {
    c11_dimensions dim;
    uint32_t pixel_format, direction, flags, reserved;
};
struct c11_cap_crop { uint32_t words[13]; };

struct c11_proc_device {
    uint32_t pipe, unknown4, functions, unknown12[2];
    c11_dimensions max_dim;
    uint32_t input_format, unknown32, frame_rate, unknown40[12];
};
struct c11_proc_crop { uint32_t enabled, reserved[2], x, y, width, height; };
struct c11_proc_control { uint32_t functions, output; };
struct c11_proc_function { uint32_t words[4]; };
struct c11_proc_output {
    uint32_t background;
    c11_dimensions dim;
    uint32_t pixel_format, direction, frame_rate, depth, unknown28[6];
};

struct c11_enc_path_config {
    uint32_t codec_flags;
    c11_dimensions max_dim;
    uint32_t max_bitrate, buffer_ms, unknown20[4], isp_id, unknown40[12];
};
struct c11_enc_input {
    c11_dimensions dim;
    uint32_t pixel_format, direction, frame_rate;
};
struct c11_enc_output {
    uint32_t codec, gop, unknown8[5], profile, level, unknown36[4];
};
struct c11_enc_jpeg {
    uint32_t codec, reserved[10], restart_interval, quality;
};
struct c11_enc_rate {
    uint32_t mode, bitrate, fps_num, fps_den;
    uint8_t qp_i, max_qp_i, min_qp_i, qp_p, max_qp_p, min_qp_p, reserved[2];
    int32_t unknown24, unknown28;
    uint32_t unknown32[8];
};
struct c11_enc_vui { uint32_t words[6]; };
struct c11_enc_function { uint32_t words[2]; };

struct c11_ring { uint32_t physical, bytes; };
struct c11_pack { uint32_t type, physical, bytes; };
// Preserve the entire descriptor, including private words, through release.
struct c11_bitstream {
    uint32_t signature, unknown4, codec, count;
    uint64_t timestamp;
    uint32_t frame_type, unknown28;
    struct c11_pack pack[4];
    uint32_t private_data[16];
};

int32_t hd_common_init(uint32_t flags);
int32_t hd_common_uninit(void);
int32_t hd_common_mem_init(struct c11_memory_config *config);
int32_t hd_common_mem_uninit(void);
void *hd_common_mem_mmap(uint32_t mode, uint32_t physical, uint32_t bytes);
int32_t hd_common_mem_munmap(void *mapped, uint32_t bytes);

#define C11_DECLARE_MODULE(module) \
    int32_t module##_init(void); \
    int32_t module##_uninit(void); \
    int32_t module##_open(uint32_t input, uint32_t output, c11_path *path); \
    int32_t module##_close(c11_path path); \
    int32_t module##_get(c11_path path, uint32_t param, void *data); \
    int32_t module##_set(c11_path path, uint32_t param, void *data); \
    int32_t module##_start(c11_path path); \
    int32_t module##_stop(c11_path path)

C11_DECLARE_MODULE(hd_videocap);
C11_DECLARE_MODULE(hd_videoproc);
C11_DECLARE_MODULE(hd_videoenc);
#undef C11_DECLARE_MODULE

int32_t hd_videocap_bind(uint32_t output, uint32_t downstream_input);
int32_t hd_videocap_unbind(uint32_t output);
int32_t hd_videoproc_bind(uint32_t output, uint32_t downstream_input);
int32_t hd_videoproc_unbind(uint32_t output);
int32_t hd_videoenc_pull_out_buf(c11_path path, struct c11_bitstream *stream, int32_t timeout_ms);
int32_t hd_videoenc_release_out_buf(c11_path path, struct c11_bitstream *stream);

#ifdef __cplusplus
}
#define C11_ABI_ASSERT static_assert
#else
#define C11_ABI_ASSERT _Static_assert
#endif
#define C11_SIZE(type, n) C11_ABI_ASSERT(sizeof(struct type) == (n), #type)
C11_SIZE(c11_memory_config, 3072);
C11_SIZE(c11_cap_driver, 180);
C11_SIZE(c11_cap_input, 24);
C11_SIZE(c11_cap_output, 24);
C11_SIZE(c11_cap_crop, 52);
C11_SIZE(c11_proc_crop, 28);
C11_SIZE(c11_proc_device, 88);
C11_SIZE(c11_proc_output, 52);
C11_SIZE(c11_enc_path_config, 88);
C11_SIZE(c11_enc_input, 20);
C11_SIZE(c11_enc_output, 52);
C11_SIZE(c11_enc_jpeg, 52);
C11_SIZE(c11_enc_rate, 64);
C11_SIZE(c11_enc_vui, 24);
C11_SIZE(c11_enc_function, 8);
C11_SIZE(c11_ring, 8);
C11_SIZE(c11_pack, 12);
C11_SIZE(c11_bitstream, 144);
C11_ABI_ASSERT(offsetof(struct c11_bitstream, pack) == 32, "pack offset");
C11_ABI_ASSERT(offsetof(struct c11_cap_driver, lanes) == 84, "lane offset");
#undef C11_SIZE
#undef C11_ABI_ASSERT
