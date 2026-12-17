/* hwtest.c — проверка доступности D3D11VA в этой сборке FFmpeg (диагностика). */
#include <stdio.h>
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/error.h>

int main(void) {
    printf("runtime avcodec=%s version=%d header=%d sizeof(cfg)=%zu\n",
           av_version_info(), avcodec_version(), LIBAVCODEC_VERSION_INT, sizeof(AVCodecHWConfig));
    const AVCodec *c = avcodec_find_decoder(AV_CODEC_ID_H264);
    if (!c) { printf("no h264 decoder\n"); return 1; }
    printf("decoder=%s\n", c->name);
    for (int i = 0;; i++) {
        const AVCodecHWConfig *cfg = avcodec_get_hw_config(c, i);
        if (!cfg) { printf("hw config %d: none\n", i); break; }
        const unsigned char *raw = (const unsigned char *)cfg;
        printf("hw config %d: raw=%02x%02x%02x%02x %02x%02x%02x%02x methods=%d device=%d name=%s\n",
               i, raw[0], raw[1], raw[2], raw[3], raw[4], raw[5], raw[6], raw[7],
               cfg->methods, cfg->device_type, av_hwdevice_get_type_name(cfg->device_type));
    }
    printf("d3d11va name=%s\n", av_hwdevice_get_type_name(AV_HWDEVICE_TYPE_D3D11VA));
    AVBufferRef *dev = NULL;
    int r = av_hwdevice_ctx_create(&dev, AV_HWDEVICE_TYPE_D3D11VA, NULL, NULL, 0);
    char e[128] = "";
    if (r < 0) av_strerror(r, e, sizeof e);
    printf("d3d11va create=%d (%s) dev=%p\n", r, e, (void *)dev);
    if (dev) av_buffer_unref(&dev);
    return 0;
}
