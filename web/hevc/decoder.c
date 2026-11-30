/* One worker owns one decoder. Terminating the worker releases all its memory. */
#include <emscripten.h>
#include <string.h>
#include <libavutil/mem.h>
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>

static AVCodecContext *decoder;
static AVPacket *packet;
static AVFrame *picture;
static struct SwsContext *convert;
static uint8_t *rgba;
static unsigned rgba_capacity;

EMSCRIPTEN_KEEPALIVE int configure(const uint8_t *config, int length)
{
    if (decoder || length < 23 || length > 65536) return -1;
    const AVCodec *hevc = avcodec_find_decoder(AV_CODEC_ID_HEVC);
    decoder = avcodec_alloc_context3(hevc);
    packet = av_packet_alloc();
    picture = av_frame_alloc();
    if (!decoder || !packet || !picture) return -1;
    decoder->thread_count = 1;
    decoder->max_pixels = 4096 * 2304;
    decoder->extradata = av_malloc(length + AV_INPUT_BUFFER_PADDING_SIZE);
    if (!decoder->extradata) return -1;
    memcpy(decoder->extradata, config, length);
    memset(decoder->extradata + length, 0, AV_INPUT_BUFFER_PADDING_SIZE);
    decoder->extradata_size = length;
    return avcodec_open2(decoder, hevc, NULL);
}

EMSCRIPTEN_KEEPALIVE uint8_t *sample_buffer(int length)
{
    av_packet_unref(packet);
    if (length <= 0 || length > 16 * 1024 * 1024 || av_new_packet(packet, length) < 0) return NULL;
    return packet->data;
}

EMSCRIPTEN_KEEPALIVE int decode(void)
{
    int result = avcodec_send_packet(decoder, packet);
    if (result < 0) return result;
    result = avcodec_receive_frame(decoder, picture);
    if (result == AVERROR(EAGAIN)) return 0;
    return result < 0 ? result : 1;
}

EMSCRIPTEN_KEEPALIVE int width(void) { return picture->width; }
EMSCRIPTEN_KEEPALIVE int height(void) { return picture->height; }

EMSCRIPTEN_KEEPALIVE uint8_t *pixels(void)
{
    const int w = picture->width, h = picture->height;
    if (w <= 0 || h <= 0 || (int64_t)w * h > decoder->max_pixels) return NULL;
    convert = sws_getCachedContext(convert, w, h, picture->format, w, h, AV_PIX_FMT_RGBA,
                                   SWS_POINT, NULL, NULL, NULL);
    av_fast_malloc(&rgba, &rgba_capacity, (size_t)w * h * 4);
    if (!convert || !rgba) return NULL;
    const int matrix = picture->colorspace == AVCOL_SPC_UNSPECIFIED
        ? (h >= 720 ? SWS_CS_ITU709 : SWS_CS_ITU601) : picture->colorspace;
    const int *coeff = sws_getCoefficients(matrix);
    sws_setColorspaceDetails(convert, coeff, picture->color_range == AVCOL_RANGE_JPEG,
                             coeff, 1, 0, 1<<16, 1<<16);
    uint8_t *planes[4] = { rgba };
    int strides[4] = { w * 4 };
    return sws_scale(convert, (const uint8_t *const *)picture->data, picture->linesize,
                     0, h, planes, strides) == h ? rgba : NULL;
}
