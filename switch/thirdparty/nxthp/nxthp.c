// Native THP video decode for the Switch port.
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Replaces the guest's THPVideoDecode (Dolphin SDK THP library) with FFmpeg's
// software THP decoder (AV_CODEC_ID_THP, in libavcodec's mjpegdec). The input
// is one original THP video frame (its unescaped JPEG marker stream, starting
// at FF D8). The output goes straight into the guest's GX_TF_I8 tiled Y, U
// and V plane buffers (8x4 texels per 32-byte tile, tiles in row-major order).
#include "nxthp.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <libavcodec/avcodec.h>
#include <libavutil/buffer.h>
#include <libavutil/frame.h>
#include <libavutil/log.h>
#include <libavutil/pixfmt.h>

static AVCodecContext* g_ctx;
static AVFrame* g_frame;
static AVPacket* g_pkt;
// Packet data buffer, reused across frames (no allocate/free of a JPEG-sized
// buffer every frame). It has the zero padding FFmpeg requires after the data.
static AVBufferRef* g_pkt_ref;
static int g_pkt_cap;

static int thp_open(void) {
    if (g_ctx) return 0;
    // Reference the THP codec object directly. avcodec_find_decoder would pull
    // in the full codec list and with it every other decoder library.
    extern const AVCodec ff_thp_decoder;
    const AVCodec* codec = &ff_thp_decoder;
    g_ctx = avcodec_alloc_context3(codec);
    if (!g_ctx) return -1;
    g_ctx->thread_count = 1;
    if (avcodec_open2(g_ctx, codec, NULL) < 0) {
        avcodec_free_context(&g_ctx);
        return -1;
    }
    g_frame = av_frame_alloc();
    g_pkt = av_packet_alloc();
    if (!g_frame || !g_pkt) return -1;
    return 0;
}

// Copies one decoded plane (src, src_stride) into GX_TF_I8 tiled layout
// (8x4 texels per 32-byte tile: 4 rows of 8 bytes, tiles in row-major order).
static void tile_i8(uint8_t* dst, const uint8_t* src, int stride, int w, int h) {
    const int tile_w = w >> 3;
    for (int y = 0; y < h; y += 4) {
        const int rows = h - y < 4 ? h - y : 4;
        uint8_t* tile_row = dst + (size_t)(y >> 2) * (size_t)tile_w * 32;
        for (int ty = 0; ty < rows; ty++) {
            const uint8_t* srow = src + (size_t)(y + ty) * (size_t)stride;
            for (int tx = 0; tx < tile_w; tx++) {
                memcpy(tile_row + (size_t)tx * 32 + (size_t)ty * 8, srow + (size_t)tx * 8, 8);
            }
        }
    }
}

int nxthp_decode(const void* file, int file_len, void* tileY, void* tileU, void* tileV, int* out_w, int* out_h) {
    if (thp_open() != 0) return -100;
    const uint8_t* src = (const uint8_t*)file;
    if (!src || src[0] != 0xFF || src[1] != 0xD8) return -101;

    // Size of this JPEG stream (from the player's frame size table).
    int len = file_len;
    if (len < 16 || len > (4 << 20)) {
        // Fallbacks: the THP frame header word (if the header sits right before
        // the JPEG) or the first EOI marker.
        const uint8_t* hdr = src - 16;
        len = ((int)hdr[8] << 24) | ((int)hdr[9] << 16) | ((int)hdr[10] << 8) | (int)hdr[11];
        if (len < 16 || len > (4 << 20)) {
            len = 0;
            for (int i = 2; i < (1 << 20) - 1; i++) {
                if (src[i] == 0xFF && src[i + 1] == 0xD9) {
                    len = i + 2;
                    break;
                }
            }
            if (len == 0) return -102;
        }
    }

    if (!g_pkt_ref || len + AV_INPUT_BUFFER_PADDING_SIZE > g_pkt_cap) {
        if (g_pkt_ref) av_buffer_unref(&g_pkt_ref);
        g_pkt_cap = len + AV_INPUT_BUFFER_PADDING_SIZE;
        g_pkt_ref = av_buffer_alloc((size_t)g_pkt_cap);
        if (!g_pkt_ref) {
            g_pkt_cap = 0;
            return -104;
        }
    }
    memcpy(g_pkt_ref->data, src, (size_t)len);
    memset(g_pkt_ref->data + len, 0, AV_INPUT_BUFFER_PADDING_SIZE);
    av_packet_unref(g_pkt);
    g_pkt->buf = av_buffer_ref(g_pkt_ref);
    if (!g_pkt->buf) return -104;
    g_pkt->data = g_pkt_ref->data;
    g_pkt->size = len;

    int ret = avcodec_send_packet(g_ctx, g_pkt);
    if (ret < 0) {
        avcodec_flush_buffers(g_ctx);
        return -105;
    }
    ret = avcodec_receive_frame(g_ctx, g_frame);
    if (ret < 0) {
        avcodec_flush_buffers(g_ctx);
        return -106;
    }

    const int w = g_frame->width;
    const int h = g_frame->height;
    if ((w & 7) || (h & 3) || (g_frame->format != AV_PIX_FMT_YUVJ420P && g_frame->format != AV_PIX_FMT_YUV420P)) {
        av_frame_unref(g_frame);
        return -107;
    }
    tile_i8((uint8_t*)tileY, g_frame->data[0], g_frame->linesize[0], w, h);
    tile_i8((uint8_t*)tileU, g_frame->data[1], g_frame->linesize[1], w / 2, h / 2);
    tile_i8((uint8_t*)tileV, g_frame->data[2], g_frame->linesize[2], w / 2, h / 2);
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    av_frame_unref(g_frame);
    return 0;
}

void nxthp_close(void) {
    if (g_ctx) avcodec_free_context(&g_ctx);
    if (g_frame) av_frame_free(&g_frame);
    if (g_pkt) av_packet_free(&g_pkt);
    if (g_pkt_ref) av_buffer_unref(&g_pkt_ref);
    g_pkt_cap = 0;
}
