/* vdtest.c — офлайн-проверка одного кадра тем же libavcodec, что в клиенте.
 * usage: vdtest <h264|hevc|vp8|vp9|av1> <file>
 * Печатает код открытия/отправки/приёма и параметры кадра. Диагностика, не входит в сборку. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libavutil/log.h>

static char *rd(const char *p, size_t *n) {
    FILE *f = fopen(p, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return NULL; }
    char *b = malloc((size_t)sz + AV_INPUT_BUFFER_PADDING_SIZE);
    if (!b) { fclose(f); return NULL; }
    if (fread(b, 1, (size_t)sz, f) != (size_t)sz) { free(b); fclose(f); return NULL; }
    memset(b + sz, 0, AV_INPUT_BUFFER_PADDING_SIZE);
    *n = (size_t)sz;
    fclose(f);
    return b;
}
int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: vdtest <h264|hevc|vp8|vp9|av1> <file>\n"); return 2; }
    enum AVCodecID id = !strcmp(argv[1], "h264") ? AV_CODEC_ID_H264
                       : !strcmp(argv[1], "hevc") ? AV_CODEC_ID_HEVC
                       : !strcmp(argv[1], "vp8") ? AV_CODEC_ID_VP8
                       : !strcmp(argv[1], "vp9") ? AV_CODEC_ID_VP9
                       : !strcmp(argv[1], "av1") ? AV_CODEC_ID_AV1 : AV_CODEC_ID_NONE;
    size_t n = 0;
    unsigned char *buf = rd(argv[2], &n);
    if (!buf) { fprintf(stderr, "read fail\n"); return 2; }
    printf("file=%s n=%zu head=", argv[2], n);
    for (size_t i = 0; i < 32 && i < n; i++) printf("%02x", buf[i]);
    printf("\n");
    const AVCodec *c = avcodec_find_decoder(id);
    if (!c) { fprintf(stderr, "no decoder for id=%d\n", (int)id); return 2; }
    AVCodecContext *ctx = avcodec_alloc_context3(c);
    if (!ctx) return 2;
    ctx->thread_count = 1;
    ctx->thread_type = 0;
    ctx->flags2 |= AV_CODEC_FLAG2_FAST;
    if (id == AV_CODEC_ID_H264) ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    ctx->max_pixels = 2560 * 1600;
    int r = avcodec_open2(ctx, c, NULL);
    printf("decoder=%s open=%d\n", c->name, r);
    if (r < 0) return 1;
    AVPacket *pk = av_packet_alloc();
    if (!pk || av_new_packet(pk, (int)n) < 0) return 2;
    memcpy(pk->data, buf, n);
    r = avcodec_send_packet(ctx, pk);
    printf("send=%d", r);
    if (r < 0) { char e[64]; av_strerror(r, e, sizeof e); printf(" (%s)", e); }
    printf("\n");
    AVFrame *fr = av_frame_alloc();
    int got = 0;
    while ((r = avcodec_receive_frame(ctx, fr)) >= 0) {
        printf("frame %dx%d fmt=%d pict=%d key=%d corrupt=%d errflags=%d\n",
               fr->width, fr->height, fr->format, fr->pict_type,
               !!(fr->flags & AV_FRAME_FLAG_KEY), !!(fr->flags & AV_FRAME_FLAG_CORRUPT), fr->decode_error_flags);
        got++;
        av_frame_unref(fr);
    }
    printf("recv=%d", r);
    if (r < 0) { char e[64]; av_strerror(r, e, sizeof e); printf(" (%s)", e); }
    printf(" frames=%d ctx=%dx%d fmt=%d\n", got, ctx->width, ctx->height, ctx->pix_fmt);
    av_frame_free(&fr);
    av_packet_free(&pk);
    avcodec_free_context(&ctx);
    free(buf);
    return got ? 0 : 1;
}
