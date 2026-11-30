// C11 extensions from libvendor_isp.so and libvendor_media.so.
#pragma once
#include "hdal.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { C11_ISP_CONFIG_FILE = 2, C11_ISP_MIRROR_FLIP = 44, C11_AE_REGION = 45 };
struct c11_isp_file { uint32_t sensor_id; char path[256]; };

int32_t vendor_isp_init(void);
int32_t vendor_isp_uninit(void);
int32_t vendor_isp_set_common(uint32_t param, void *data);
int32_t vendor_isp_set_ae(uint32_t param, void *data);
int32_t vendor_isp_set_awb(uint32_t param, void *data);
int32_t vendor_isp_set_iq(uint32_t param, void *data);
int32_t vendor_vpe_init(void);
int32_t vendor_vpe_uninit(void);

#ifdef __cplusplus
}
#endif
