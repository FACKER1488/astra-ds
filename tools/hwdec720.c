/* hwdec720.c — офлайн-проверка GPU-декодера H.264 (D3D11VA2) без клиента.
 * Кодирует кадр minih264 (размер из W/H, по умолчанию 1280x720), затем декодирует его
 * тем же путём, что viddec.c: av_hwdevice_ctx_create(D3D11VA) + get_format(D3D11) + default get_buffer2.
 * Все сообщения libavcodec (любой уровень) печатаются — видно, на чём падает hwaccel. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>
#include <time.h>
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixdesc.h>
#define MINIH264_IMPLEMENTATION
#include "minih264e.h"

static long long nowms(void) {
    struct timespec ts; timespec_get(&ts, TIME_UTC);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
static void logcb(void *a, int lvl, const char *fmt, va_list vl) {
    (void)a;
    const char *n = lvl <= AV_LOG_PANIC ? "panic" : lvl <= AV_LOG_FATAL ? "fatal" : lvl <= AV_LOG_ERROR ? "error"
                  : lvl <= AV_LOG_WARNING ? "warn" : lvl <= AV_LOG_INFO ? "info" : "debug";
    printf("av[%s] ", n);
    vprintf(fmt, vl);
}

static enum AVPixelFormat getfmt(AVCodecContext *c, const enum AVPixelFormat *pix) {
    (void)c;
    for (const enum AVPixelFormat *p = pix; *p != AV_PIX_FMT_NONE; p++)
        if (*p == AV_PIX_FMT_D3D11) return *p;
    for (const enum AVPixelFormat *p = pix; *p != AV_PIX_FMT_NONE; p++)
        if (*p == AV_PIX_FMT_YUV420P || *p == AV_PIX_FMT_YUV420P10LE) return *p;
    return pix[0];
}

int main(void) {
    const char *we = getenv("W"), *he = getenv("H");
    int W = we ? atoi(we) : 1280, H = he ? atoi(he) : 720;
    int mtu = 1000;
    (void)mtu;
    av_log_set_level(AV_LOG_TRACE);
    av_log_set_callback(logcb);

    uint8_t *Y = malloc((size_t)W * H), *U = malloc((size_t)W * H / 4), *V = malloc((size_t)W * H / 4);
    H264E_create_param_t cp; memset(&cp, 0, sizeof cp);
    cp.width = W; cp.height = H; cp.gop = 30; cp.vbv_size_bytes = 2000000; cp.const_input_flag = 1;
    int szp = 0, szs = 0;
    if (H264E_sizeof(&cp, &szp, &szs)) { printf("sizeof fail\n"); return 1; }
    H264E_persist_t *enc = malloc((size_t)szp);
    H264E_scratch_t *scr = malloc((size_t)szs);
    if (!enc || !scr || H264E_init(enc, &cp)) { printf("init fail\n"); return 1; }
    H264E_run_param_t rp; memset(&rp, 0, sizeof rp);
    rp.encode_speed = 8; rp.desired_frame_bytes = (int)((long long)W * H / 8); rp.qp_min = 10; rp.qp_max = 24;
    H264E_io_yuv_t io; io.yuv[0] = Y; io.yuv[1] = U; io.yuv[2] = V;
    io.stride[0] = W; io.stride[1] = W / 2; io.stride[2] = W / 2;

    AVCodecContext *c = NULL; AVFrame *fr = av_frame_alloc(), *sw = av_frame_alloc();
    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    AVBufferRef *dev = NULL;
    int hr = av_hwdevice_ctx_create(&dev, AV_HWDEVICE_TYPE_D3D11VA, NULL, NULL, 0);
    printf("hwdevice create=%d\n", hr);
    c = avcodec_alloc_context3(codec);
    c->thread_count = 1; c->thread_type = 0;
    c->flags2 |= AV_CODEC_FLAG2_FAST;
    c->max_pixels = 3840 * 2160;
    if (dev) { c->hw_device_ctx = av_buffer_ref(dev); c->get_format = getfmt; }
    hr = avcodec_open2(c, codec, NULL);
    printf("open=%d pix_fmt=%d(%s)\n", hr, (int)c->pix_fmt, av_get_pix_fmt_name(c->pix_fmt));

    int pics = 0;
    for (int f = 0; f < 3; f++) {
        for (int yy = 0; yy < H; yy++) for (int xx = 0; xx < W; xx++) Y[yy * W + xx] = (uint8_t)(40 + ((xx + f * 3) * 2 + yy * 2) % 160);
        for (int i = 0; i < W * H / 4; i++) { U[i] = (uint8_t)(110 + i % 30); V[i] = (uint8_t)(140 - i % 20); }
        unsigned char *cod = NULL; int cn = 0;
        if (H264E_encode(enc, scr, &rp, &io, &cod, &cn) || cn <= 0) { printf("encode fail\n"); break; }
        AVPacket *pk = av_packet_alloc();
        av_new_packet(pk, cn);
        memcpy(pk->data, cod, cn);
        long long t0 = nowms();
        int s = avcodec_send_packet(c, pk);
        long long t1 = nowms();
        printf("frame %d: %d bytes send=%d (send %.1f ms)\n", f, cn, s, (double)(t1 - t0));
        av_packet_free(&pk);
        for (;;) {
            int g = avcodec_receive_frame(c, fr);
            if (g < 0) { printf("  recv=%d\n", g); break; }
            printf("  pic w=%d h=%d fmt=%d(%s) corrupt=%d\n", fr->width, fr->height, fr->format,
                   av_get_pix_fmt_name(fr->format), !!(fr->flags & AV_FRAME_FLAG_CORRUPT));
            if (fr->format == AV_PIX_FMT_D3D11) {
                long long ta = nowms();
                int t = av_hwframe_transfer_data(sw, fr, 0);
                long long tb = nowms();
                printf("  transfer=%d sw_fmt=%s (transfer %.1f ms)\n", t, sw->format >= 0 ? av_get_pix_fmt_name(sw->format) : "-", (double)(tb - ta));
                if (t >= 0 && sw->format == AV_PIX_FMT_NV12) {
                    long long tc = nowms();
                    size_t sz = (size_t)sw->width * sw->height + (size_t)sw->width * sw->height / 2;
                    uint8_t *dst = malloc(sz);
                    uint8_t *du = dst + (size_t)sw->width * sw->height;
                    uint8_t *dv = du + (size_t)sw->width * sw->height / 4;
                    for (int yy = 0; yy < sw->height; yy++) memcpy(dst + (size_t)yy * sw->width, sw->data[0] + (size_t)yy * sw->linesize[0], sw->width);
                    int cw = sw->width / 2, ch = sw->height / 2;
                    for (int yy = 0; yy < ch; yy++) {
                        const uint8_t *r = sw->data[1] + (size_t)yy * sw->linesize[1];
                        for (int xx = 0; xx < cw; xx++) { du[(size_t)yy * cw + xx] = r[2 * xx]; dv[(size_t)yy * cw + xx] = r[2 * xx + 1]; }
                    }
                    long long td = nowms();
                    printf("  conv I420 %.1f ms\n", (double)(td - tc));
                    free(dst);
                }
                av_frame_unref(sw);
            }
            av_frame_unref(fr);
            pics++;
        }
    }
    printf("pics=%d\n", pics);
    av_frame_free(&fr); av_frame_free(&sw);
    avcodec_free_context(&c); av_buffer_unref(&dev);
    return 0;
}
