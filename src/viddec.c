/* viddec.c — «Astra DS Video»: видео-декодер просмотра чужой трансляции (только -DASTRA_VIDEO).
 * H.264 (все профили 4:2:0 8/10 бит, с B-кадрами), H.265, VP8, VP9 — FFmpeg libavcodec минимальной сборки
 * (deps/build-deps.sh build_ffmpeg); AV1 — dav1d. Однопоточно (libavcodec thread_count = 1, dav1d n_threads = 1,
 * max_frame_delay = 1): меньше памяти и задержки, поток — у зрителя свой (voice_stream.c). Кадры декодера
 * (самая большая память) выделяются здесь же (get_buffer2 / Dav1dPicAllocator): учёт байт и затирание при
 * освобождении (в них чужой экран). Журнал av_log выключен. Объявления — golive.h. */
#ifdef ASTRA_VIDEO
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#ifdef _WIN32
#include <malloc.h>
#endif
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libavutil/log.h>
#include <libavutil/hwcontext.h>
#ifdef _WIN32
#include <d3d11.h>
#include <libavutil/hwcontext_d3d11va.h>
#endif
#include <dav1d/dav1d.h>
#include "mc.h"
#include "plat.h"
#include "golive.h"

void win_log(const char *fmt, ...);              /* plat_win.c: журнал окна (winlog.flag рядом с exe) */

/* 3840x2160: потолок для 4K и ультрашироких экранов (3440x1440 у автора = 4,95 Мпикс, старый потолок
 * 2560x1600 = 4,10 Мпикс отвергал каждый кадр: dav1d ERANGE / libavcodec max_pixels). Память кадра 4K —
 * ~12 МБ 8 бит / ~25 МБ 10 бит; число опорных ограничено самим кодеком, учёт и затирание — vd_pool. */
#define VD_MAX_PIX (3840 * 2160)
#define VD_ALIGN 64

/* ---------- память кадров: пул, учёт и затирание ----------
 * Освобождённый кадр не отдаётся системе, а ложится в пул (до VD_POOL блоков) и берётся следующим кадром того же
 * размера: без пула каждый кадр — новое выделение 1,4 МБ (~350 ошибок страниц, 1,1 -> 0,7 мс/кадр по замеру
 * tools/perf/watch/decbench). Затирается и освобождается пул при vdec_free и при смене размера кадра.
 * Декодер в каждый момент один (поток зрителя), пул общий. vd_pic_bytes — в работе + в пуле. */
#define VD_POOL 1                               /* живой замер: в установившемся режиме нужен один свободный блок; 4 держали до 4 лишних кадров по 1,4 МБ */
static atomic_size_t vd_pic_bytes;
static atomic_int vd_frames;                    /* кадров декодера сейчас (в работе + в пуле) — для журнала/индикатора */
static struct { u8 *p; size_t n; } vd_pool[VD_POOL];
static int vd_npool;
/* пул общий для декодера зрителя трансляции и декодера камер (разные потоки): короткая блокировка */
static atomic_flag vd_lk = ATOMIC_FLAG_INIT;
static void vd_lock(void) { while (atomic_flag_test_and_set_explicit(&vd_lk, memory_order_acquire)) {} }
static void vd_unlock(void) { atomic_flag_clear_explicit(&vd_lk, memory_order_release); }
static void vd_os_free(u8 *p, size_t n) {       /* p — данные (за заголовком) */
    wipe(p, n);
    atomic_fetch_sub(&vd_pic_bytes, n);
    atomic_fetch_sub(&vd_frames, 1);
#ifdef _WIN32
    _aligned_free(p - VD_ALIGN);
#else
    free(p - VD_ALIGN);
#endif
}
static void vd_pool_drain(void) { vd_lock(); while (vd_npool) { vd_npool--; vd_os_free(vd_pool[vd_npool].p, vd_pool[vd_npool].n); } vd_unlock(); }
static void *vd_alloc(size_t n) {               /* выравнивание 64, перед блоком — его размер */
    if (n > (256u << 20)) return NULL;
    vd_lock();
    for (int i = 0; i < vd_npool; i++) if (vd_pool[i].n == n) { u8 *p = vd_pool[i].p; vd_pool[i] = vd_pool[--vd_npool]; vd_unlock(); return p; }
    for (int i = vd_npool - 1; i >= 0; i--) { vd_os_free(vd_pool[i].p, vd_pool[i].n); vd_pool[i] = vd_pool[--vd_npool]; }   /* другой размер — старое мимо */
    vd_unlock();
    u8 *b;
#ifdef _WIN32
    b = _aligned_malloc(n + VD_ALIGN, VD_ALIGN);
#else
    void *q = NULL;
    b = posix_memalign(&q, VD_ALIGN, n + VD_ALIGN) ? NULL : q;
#endif
    if (!b) return NULL;
    memcpy(b, &n, sizeof n);
    atomic_fetch_add(&vd_pic_bytes, n);
    atomic_fetch_add(&vd_frames, 1);
    return b + VD_ALIGN;
}
static void vd_release(void *p) {
    if (!p) return;
    size_t n;
    memcpy(&n, (u8 *)p - VD_ALIGN, sizeof n);
    vd_lock();
    if (vd_npool < VD_POOL) { vd_pool[vd_npool].p = p; vd_pool[vd_npool].n = n; vd_npool++; vd_unlock(); return; }
    vd_unlock();
    vd_os_free(p, n);
}
size_t vdec_bytes(void) { return atomic_load(&vd_pic_bytes); }
int vdec_frames(void) { return atomic_load(&vd_frames); }

/* libavcodec: свой get_buffer2 — как avcodec_default_get_buffer2, но одним блоком из vd_alloc */
static void av_buf_free(void *opaque, uint8_t *data) { (void)opaque; vd_release(data); }
static int av_get_buf(AVCodecContext *c, AVFrame *f, int flags) {
    /* GPU-путь: кадр (текстуру) выделяет пул D3D11VA из hw_frames_ctx. Своя раскладка I420 здесь
     * неприменима — f->format == AV_PIX_FMT_D3D11, av_image_fill_linesizes() для него падает
     * («get_buffer() failed»), и аппаратный декодер не мог отдать ни одного кадра. */
    if (c->hw_frames_ctx) return avcodec_default_get_buffer2(c, f, flags);
    if (!(c->codec->capabilities & AV_CODEC_CAP_DR1)) return avcodec_default_get_buffer2(c, f, flags);
    int w = f->width, h = f->height, la[AV_NUM_DATA_POINTERS];
    avcodec_align_dimensions2(c, &w, &h, la);
    int ls[4] = { 0 };
    if (av_image_fill_linesizes(ls, f->format, w) < 0) return AVERROR(EINVAL);
    ptrdiff_t pls[4];
    for (int i = 0; i < 4; i++) { ls[i] = (ls[i] + VD_ALIGN - 1) & ~(VD_ALIGN - 1); pls[i] = ls[i]; }
    size_t sz[4] = { 0 };
    if (av_image_fill_plane_sizes(sz, f->format, h, pls) < 0) return AVERROR(EINVAL);
    size_t off[4], tot = 0;
    for (int i = 0; i < 4; i++) { off[i] = tot; if (sz[i]) tot += (sz[i] + 16 + VD_ALIGN * 2 - 1) & ~(size_t)(VD_ALIGN - 1); }
    u8 *b = vd_alloc(tot);
    if (!b) return AVERROR(ENOMEM);
    f->buf[0] = av_buffer_create(b, (size_t)tot, av_buf_free, NULL, 0);
    if (!f->buf[0]) { vd_release(b); return AVERROR(ENOMEM); }
    for (int i = 0; i < 4; i++) { f->data[i] = sz[i] ? b + off[i] : NULL; f->linesize[i] = sz[i] ? ls[i] : 0; }
    f->extended_data = f->data;
    return 0;
}
/* dav1d: свой распределитель кадров — раскладка как у dav1d_default_picture_alloc */
static int d1_alloc(Dav1dPicture *p, void *cookie) {
    (void)cookie;
    int hbd = p->p.bpc > 8, aw = (p->p.w + 127) & ~127, ah = (p->p.h + 127) & ~127;
    int chroma = p->p.layout != DAV1D_PIXEL_LAYOUT_I400, ssv = p->p.layout == DAV1D_PIXEL_LAYOUT_I420, ssh = p->p.layout != DAV1D_PIXEL_LAYOUT_I444;
    ptrdiff_t ys = (ptrdiff_t)aw << hbd, uvs = chroma ? ys >> ssh : 0;
    if (!(ys & 1023)) ys += DAV1D_PICTURE_ALIGNMENT;
    if (chroma && !(uvs & 1023)) uvs += DAV1D_PICTURE_ALIGNMENT;
    size_t ysz = (size_t)ys * ah, uvsz = (size_t)uvs * (ah >> ssv);
    u8 *b = vd_alloc(ysz + 2 * uvsz + DAV1D_PICTURE_ALIGNMENT);
    if (!b) return DAV1D_ERR(ENOMEM);
    p->stride[0] = ys; p->stride[1] = uvs;
    p->data[0] = b; p->data[1] = chroma ? b + ysz : NULL; p->data[2] = chroma ? b + ysz + uvsz : NULL;
    p->allocator_data = b;
    return 0;
}
static void d1_free(Dav1dPicture *p, void *cookie) { (void)cookie; vd_release(p->allocator_data); }

struct VidDec {
    int codec;
    bool lowdelay;                               /* H264: AV_CODEC_FLAG_LOW_DELAY, пока не встретился B-кадр */
    AVCodecContext *av;
    AVPacket *pk;
    AVFrame *fr;
    Dav1dContext *d1;
    Dav1dPicture pic;
    bool have_pic;
    bool hw;                                     /* кадры декодирует GPU (D3D11VA), забираем готовые */
    bool gpu;                                    /* отдавать кадры текстурой (vidgpu), без переноса в память */
    bool hwfail;                                 /* аппаратный путь не сработал: больше не пробуем */
    bool hw_logged;                              /* размер пула GPU уже в журнале */
    bool bigpool;                                /* свой маленький пул не подошёл — стандартный */
    bool pool_custom;                            /* свой пул уже создан/записан в журнал */
    int hw_err;                                  /* подряд отказов send_packet на GPU-пути (порог — софт) */
    AVBufferRef *hwdev;
    AVFrame *sw;                                 /* кадр после переноса с GPU */
    u8 *i420; size_t i420n;                       /* NV12/P010 -> раздельные плоскости (для показа) */
    /* замер этапов GPU-кадра (мс): send, receive, перенос, NV12->I420 */
    i64 pf_send, pf_recv, pf_xfer, pf_conv;
    int pf_n, pf_maxsend, pf_maxrecv, pf_maxxfer, pf_maxconv;
};
static void av_quiet(void *a, int l, const char *f, va_list v) { (void)a; (void)l; (void)f; (void)v; }
/* Только ошибки libavcodec — в журнал окна: без них причина отказа GPU-декодера не видна
 * (av_log_set_level(AV_LOG_ERROR) не даёт разбирать причину по одному коду ошибки). */
static void av_log_err(void *a, int l, const char *f, va_list v) {
    (void)a;
    if (l > AV_LOG_ERROR) return;                /* уровни тише ошибки в журнал не пишем */
    static atomic_int ln;
    if (atomic_fetch_add(&ln, 1) > 24) return;
    char b[280];
    vsnprintf(b, sizeof b, f, v);
    win_log("wv av: %s", b);
}
static enum AVCodecID av_id_of(int codec) {      /* VC_* -> кодек libavcodec */
    return codec == VC_H264 ? AV_CODEC_ID_H264 : codec == VC_H265 ? AV_CODEC_ID_HEVC
         : codec == VC_VP8 ? AV_CODEC_ID_VP8 : codec == VC_VP9 ? AV_CODEC_ID_VP9 : AV_CODEC_ID_NONE;
}

/* ---- аппаратное декодирование (D3D11VA) ----
 * Энтропийное декодирование H.264/H.265/VP8/VP9 уходит на видео-блок GPU, а мы забираем
 * готовый кадр. Работает только если сборка FFmpeg содержит d3d11va и на ПК есть подходящий
 * драйвер; иначе (или если настройка выключена) остаётся программный путь. NV12/P010 после
 * переноса раскладываем в I420/I420-10, который рисует окно. */
static enum AVPixelFormat hw_get_format(AVCodecContext *c, const enum AVPixelFormat *pix) {
    bool d3 = false;
    for (const enum AVPixelFormat *p = pix; *p != AV_PIX_FMT_NONE; p++)
        if (*p == AV_PIX_FMT_D3D11) { d3 = true; break; }
    VidDec *d = c->opaque;
    /* Свой пул кадров: FFmpeg по умолчанию просит 20 поверхностей (16 «на всякий случай»),
     * для 3440x1440 это ~150 МБ. WebRTC-потоку хватает 1–2 опорных: 8 поверхностей с запасом.
     * Размеры уже известны из SPS (ff_get_format вызывается после разбора заголовка).
     * Если опорных окажется больше — send_packet начнёт отказывать, и контекст пересоберётся
     * со стандартным пулом (см. retry в vdec_frame). 10-битные потоки (P010) не трогаем. */
    if (d3 && d && !d->bigpool && !c->hw_frames_ctx && c->hw_device_ctx &&
        c->coded_width > 0 && c->coded_height > 0 && c->bits_per_raw_sample <= 8) {
        AVBufferRef *fr = av_hwframe_ctx_alloc(c->hw_device_ctx);
        if (fr) {
            AVHWFramesContext *fc = (AVHWFramesContext *)fr->data;
            fc->format = AV_PIX_FMT_D3D11;
            fc->sw_format = AV_PIX_FMT_NV12;
            fc->width = (c->coded_width + 15) & ~15;
            fc->height = (c->coded_height + 15) & ~15;
            fc->initial_pool_size = 8;
            AVD3D11VAFramesContext *fh = fc->hwctx;
            fh->BindFlags |= D3D11_BIND_DECODER;
            if (av_hwframe_ctx_init(fr) >= 0) {
                c->hw_frames_ctx = fr;
                if (!d->pool_custom) {
                    d->pool_custom = true;
                    win_log("wv hw pool: свой %dx%d x%d (~%d МБ)", fc->width, fc->height,
                            fc->initial_pool_size, (int)((i64)fc->width * fc->height * 3 / 2 * fc->initial_pool_size >> 20));
                }
            } else av_buffer_unref(&fr);
        }
    }
    if (d3) return AV_PIX_FMT_D3D11;
    for (const enum AVPixelFormat *p = pix; *p != AV_PIX_FMT_NONE; p++)
        if (*p == AV_PIX_FMT_YUV420P || *p == AV_PIX_FMT_YUV420P10LE) return *p;
    return pix[0];
}
/* попробовать включить аппаратный путь; false - не вышло (остаёмся на софте) */
static bool av_hw_try(VidDec *d, const AVCodec *c) {
    if (!prefs()->hwdec || d->hwfail) return false;
    for (int i = 0;; i++) {
        const AVCodecHWConfig *cfg = avcodec_get_hw_config(c, i);
        if (!cfg) break;
        if (!(cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) || cfg->device_type != AV_HWDEVICE_TYPE_D3D11VA) continue;
        if (av_hwdevice_ctx_create(&d->hwdev, AV_HWDEVICE_TYPE_D3D11VA, NULL, NULL, 0) < 0) {
            av_buffer_unref(&d->hwdev);
            d->hwfail = true;
            win_log("wv hw off: нет D3D11VA устройства");
            return false;
        }
        d->av->hw_device_ctx = av_buffer_ref(d->hwdev);
        if (!d->av->hw_device_ctx) { av_buffer_unref(&d->hwdev); d->hwfail = true; return false; }
        d->av->get_format = hw_get_format;
        d->hw = true;
        win_log("wv hw on: D3D11VA");
        return true;
    }
    d->hwfail = true;
    return false;
}
/* Контекст libavcodec. H264 без B-кадров (WebRTC) — с AV_CODEC_FLAG_LOW_DELAY: кадр выходит сразу, без +1 кадра
 * задержки (has_b_frames), даже если в SPS нет VUI bitstream_restriction. Пришёл B-кадр — контекст пересоздаётся
 * без флага (vdec_frame), до ключевого кадра. Зерно плёнки не накладываем (экспорт — и не используем). */
static bool av_open(VidDec *d, enum AVCodecID id) {
    const AVCodec *c = avcodec_find_decoder(id);
    if (!c || !(d->av = avcodec_alloc_context3(c))) return false;
    d->av->thread_count = 1;
    d->av->thread_type = 0;
    d->av->flags2 |= AV_CODEC_FLAG2_FAST;
    if (d->lowdelay) d->av->flags |= AV_CODEC_FLAG_LOW_DELAY;
    d->av->export_side_data |= AV_CODEC_EXPORT_DATA_FILM_GRAIN;
    d->av->max_pixels = VD_MAX_PIX;
    d->av->get_buffer2 = av_get_buf;
    d->av->opaque = d;                          /* hw_get_format: доступ к VidDec (свой пул кадров) */
    av_hw_try(d, c);                            /* GPU-декодер, если есть; иначе софт */
    if (avcodec_open2(d->av, c, NULL) < 0) {
        if (!d->hw) { avcodec_free_context(&d->av); return false; }
        av_buffer_unref(&d->hwdev);              /* драйвер не дал аппаратный путь - софт */
        d->av->hw_device_ctx = NULL;
        d->av->get_format = NULL;
        d->hw = false;
        d->hwfail = true;
        win_log("wv hw off: open не удался, софт");
        avcodec_free_context(&d->av);
        return av_open(d, id);
    }
    return true;
}

VidDec *vdec_new(int codec) {
    VidDec *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    d->codec = codec;
    if (codec == VC_AV1) {
        Dav1dSettings s;
        dav1d_default_settings(&s);
        s.n_threads = 1;
        s.max_frame_delay = 1;
        s.apply_grain = 0;                       /* зерно плёнки — лишняя нагрузка для экрана */
        s.frame_size_limit = VD_MAX_PIX;
        s.all_layers = 0;
        s.output_invisible_frames = 0;
        s.logger.callback = NULL;
        s.allocator.cookie = NULL;
        s.allocator.alloc_picture_callback = d1_alloc;
        s.allocator.release_picture_callback = d1_free;
        if (dav1d_open(&d->d1, &s) < 0) { win_log("wv vdec: dav1d_open fail"); free(d); return NULL; }
        return d;
    }
    av_log_set_level(AV_LOG_ERROR);              /* только ошибки: причины отказа GPU-декодера — в журнал */
    av_log_set_callback(av_log_err);
    enum AVCodecID id = av_id_of(codec);
    d->lowdelay = codec == VC_H264;
    d->pk = av_packet_alloc();
    d->fr = av_frame_alloc();
    if (!d->pk || !d->fr || !av_open(d, id)) { win_log("wv vdec: av_open fail codec=%d id=%d", codec, (int)id); vdec_free(d); return NULL; }
    return d;
}
void vdec_free(VidDec *d) {
    if (!d) return;
    if (d->have_pic) dav1d_picture_unref(&d->pic);
    if (d->d1) dav1d_close(&d->d1);
    av_frame_free(&d->fr);
    av_frame_free(&d->sw);
    if (d->i420) { wipe(d->i420, d->i420n); free(d->i420); }
    av_buffer_unref(&d->hwdev);
    av_packet_free(&d->pk);
    avcodec_free_context(&d->av);
    free(d);
    vd_pool_drain();                             /* все кадры вернулись в пул — затереть и отдать системе */
}

/* картинка показана — отпустить свою ссылку на кадр (опорные держит сам декодер, неопорный вернётся в пул сразу) */
void vdec_done(VidDec *d) {
    if (!d) return;
    if (d->have_pic) { dav1d_picture_unref(&d->pic); d->have_pic = false; }
    if (d->fr) av_frame_unref(d->fr);
    if (d->sw) av_frame_unref(d->sw);
}
/* Разрешить/запретить отдавать кадры на показ текстурой (без av_hwframe_transfer_data). */
void vdec_gpu(VidDec *d, bool on) { if (d) d->gpu = on; }
int vdec_frame(VidDec *d, const u8 *f, size_t n, bool skip_nonref, VidPic *o) {
    if (!d || !n || n > (32u << 20)) return VD_ERR;
    memset(o, 0, sizeof *o);
    if (d->d1) {
        if (d->have_pic) { dav1d_picture_unref(&d->pic); d->have_pic = false; }
        Dav1dData dd = { 0 };
        u8 *b = dav1d_data_create(&dd, n);
        if (!b) return VD_ERR;
        memcpy(b, f, n);
        bool got = false, bad = false;
        for (int guard = 0; guard < 64 && (dd.sz > 0 || !got); guard++) {
            int r = dd.sz > 0 ? dav1d_send_data(d->d1, &dd) : 0;
            if (r < 0 && r != DAV1D_ERR(EAGAIN)) {
                static long long dse;
                if (++dse <= 16 || dse % 256 == 0) win_log("wv dav1d send err=%d n=%zu cnt=%lld", r, n, dse);
                bad = true; break;
            }
            Dav1dPicture p = { 0 };
            int g = dav1d_get_picture(d->d1, &p);
            if (g == 0) {
                if (d->have_pic) dav1d_picture_unref(&d->pic);
                d->pic = p; d->have_pic = true; got = true;
            } else if (g != DAV1D_ERR(EAGAIN)) {
                static long long dge;
                if (++dge <= 16 || dge % 256 == 0) win_log("wv dav1d get err=%d n=%zu cnt=%lld", g, n, dge);
                bad = true; break;
            }
            else if (dd.sz == 0) break;
        }
        if (dd.sz > 0) dav1d_data_unref(&dd);
        if (!got) return bad ? VD_ERR : VD_NONE;
        if (d->pic.p.layout != DAV1D_PIXEL_LAYOUT_I420 || (d->pic.p.bpc != 8 && d->pic.p.bpc != 10)) return VD_UNSUPPORTED;
        for (int i = 0; i < 3; i++) { o->p[i] = d->pic.data[i]; o->s[i] = (int)d->pic.stride[i ? 1 : 0]; }
        o->w = d->pic.p.w; o->h = d->pic.p.h; o->bits = d->pic.p.bpc;
        return VD_PIC;
    }
    if (!d->av) return VD_ERR;
    /* не успеваем (в очереди ещё кадры): неопорные мимо, у остальных — без фильтра блочности (у WebRTC почти все
     * кадры опорные, NONREF один не помогает); в норме (очередь пуста) — полное качество */
    d->av->skip_frame = skip_nonref ? AVDISCARD_NONREF : AVDISCARD_DEFAULT;
    d->av->skip_loop_filter = skip_nonref ? AVDISCARD_ALL : AVDISCARD_DEFAULT;
    if (d->hw && !d->hw_logged && d->av->hw_frames_ctx) {   /* память GPU-пула — в журнал (контроль памяти) */
        d->hw_logged = true;
        AVHWFramesContext *fc = (AVHWFramesContext *)d->av->hw_frames_ctx->data;
        win_log("wv hw frames: %s %dx%d pool=%d sw=%s extra=%d", av_get_pix_fmt_name(fc->format),
                fc->width, fc->height, fc->initial_pool_size, av_get_pix_fmt_name(fc->sw_format), d->av->extra_hw_frames);
    }
    av_frame_unref(d->fr);
    d->pk->data = (u8 *)f;                       /* не своё: libavcodec скопирует (f с запасом AV_INPUT_BUFFER_PADDING_SIZE) */
    d->pk->size = (int)n;
    i64 ts0 = now_ms(), ts1, tr1, tx0 = 0, tx1 = 0, tc0 = 0, tc1 = 0;
    int r = avcodec_send_packet(d->av, d->pk);
    ts1 = now_ms();
    d->pk->data = NULL; d->pk->size = 0;
    if (r < 0 && r != AVERROR(EAGAIN)) {
        static long long se;                     /* диагностика: чем именно декодер отвергает кадр */
        if (++se <= 16 || se % 256 == 0) {
            char h[3 * 16 + 1]; int k = 0;
            for (int i = 0; i < 16 && i < (int)n && k < (int)sizeof h - 3; i++) k += snprintf(h + k, sizeof h - k, "%02x", f[i]);
            win_log("wv av send err=%d codec=%d n=%d w=%d h=%d fmt=%d head=%s cnt=%lld", (int)r, d->codec,
                    (int)n, d->av->width, d->av->height, (int)d->av->pix_fmt, h, se);
        }
        /* GPU-путь отвергает каждый кадр (драйвер/формат/мало поверхностей): после серии —
         * сначала пробуем стандартный пул FFmpeg, затем софт. Иначе зритель навсегда остаётся
         * с «need_idr» и шквалом PLI. */
        if (d->hw && ++d->hw_err >= 8) {
            if (!d->bigpool) {
                win_log("wv hw pool: send err=%d x8, стандартный пул", (int)r);
                d->bigpool = true;
                d->hw_err = 0;
                avcodec_free_context(&d->av);
                d->av = NULL;
                if (!av_open(d, av_id_of(d->codec))) return VD_ERR;
            } else {
                win_log("wv hw off: send err=%d x%d, софт", (int)r, d->hw_err);
                d->hw = false;
                d->hwfail = true;
                av_buffer_unref(&d->hwdev);
                avcodec_free_context(&d->av);
                d->av = NULL;
                if (!av_open(d, av_id_of(d->codec))) return VD_ERR;
            }
        }
        return r == AVERROR_PATCHWELCOME || r == AVERROR(ENOSYS) ? VD_UNSUPPORTED : VD_ERR;
    }
    bool got = false;
    for (;;) {                                   /* без задержки вывода — обычно ровно один кадр */
        AVFrame *t = av_frame_alloc();
        if (!t) break;
        int g = avcodec_receive_frame(d->av, t);
        if (g < 0) {
            if (g != AVERROR(EAGAIN)) {
                static long long re;
                if (++re <= 16 || re % 256 == 0) win_log("wv av recv err=%d codec=%d fmt=%d cnt=%lld", (int)g, d->codec, (int)d->av->pix_fmt, re);
            }
            av_frame_free(&t); break;
        }
        av_frame_unref(d->fr);
        av_frame_move_ref(d->fr, t);
        av_frame_free(&t);
        got = true;
    }
    if (!got) return VD_NONE;
    tr1 = now_ms();
    d->hw_err = 0;                               /* кадр получен: серия отказов GPU-пути прервана */
    if (d->lowdelay && d->fr->pict_type == AV_PICTURE_TYPE_B) {   /* поток с B-кадрами: без LOW_DELAY, заново с ключевого */
        av_frame_unref(d->fr);
        avcodec_free_context(&d->av);
        d->lowdelay = false;
        if (!av_open(d, AV_CODEC_ID_H264)) return VD_ERR;
        return VD_ERR;
    }
    AVFrame *use = d->fr;
    /* GPU-показ: текстура уходит на экран как есть, без переноса в системную память и NV12->I420.
     * Кадр действителен до vdec_done/следующего vdec_frame — вызывающий показывает его сразу. */
    if (d->hw && d->gpu && d->fr->format == AV_PIX_FMT_D3D11 && vidgpu_ok()) {
        AVBufferRef *fref = d->fr->hw_frames_ctx ? d->fr->hw_frames_ctx : (d->av ? d->av->hw_frames_ctx : NULL);
        AVHWFramesContext *fc = fref ? (AVHWFramesContext *)fref->data : NULL;
        AVHWDeviceContext *hd = d->hwdev ? (AVHWDeviceContext *)d->hwdev->data : NULL;
        AVD3D11VADeviceContext *d3 = hd ? (AVD3D11VADeviceContext *)hd->hwctx : NULL;
        if (!fc || !d3 || !d3->device || !d3->device_context) return VD_UNSUPPORTED;
        o->gpu = true;
        o->hwframe = d->fr;
        o->device = d3->device;
        o->context = d3->device_context;
        o->w = d->fr->width; o->h = d->fr->height;
        o->bits = fc->sw_format == AV_PIX_FMT_P010 ? 10 : 8;
        o->corrupt = (d->fr->flags & AV_FRAME_FLAG_CORRUPT) || d->fr->decode_error_flags;
        return VD_PIC;
    }
    if (d->hw && d->fr->format == AV_PIX_FMT_D3D11) {   /* кадр на GPU: забрать готовые пиксели */
        if (!d->sw && !(d->sw = av_frame_alloc())) return VD_ERR;
        av_frame_unref(d->sw);
        tx0 = now_ms();
        if (av_hwframe_transfer_data(d->sw, d->fr, 0) < 0) {
            d->hw = false;
            d->hwfail = true;
            av_buffer_unref(&d->hwdev);
            win_log("wv hw off: перенос кадра с GPU не удался");
            /* контекст собран под GPU: без пересоздания он продолжит отдавать кадры D3D11,
             * а показать их нечем (VD_UNSUPPORTED -> «формат не поддерживается» навсегда) */
            avcodec_free_context(&d->av);
            d->av = NULL;
            if (!av_open(d, av_id_of(d->codec))) return VD_ERR;
            return VD_NONE;
        }
        tx1 = now_ms();
        use = d->sw;
    }
    int fmt = use->format;
    if (fmt == AV_PIX_FMT_NV12 || fmt == AV_PIX_FMT_P010) {   /* после GPU: UV вперемешку -> I420 */
        tc0 = now_ms();
        int w = use->width, h = use->height;
        int bits = fmt == AV_PIX_FMT_NV12 ? 8 : 10;
        int bps = bits == 8 ? 1 : 2;
        int cw = (w + 1) / 2, chh = (h + 1) / 2;
        size_t yn = (size_t)w * (size_t)h * (size_t)bps, cn = (size_t)cw * (size_t)chh * (size_t)bps;
        size_t need = yn + 2 * cn;
        if (need > d->i420n) {
            if (d->i420) { wipe(d->i420, d->i420n); free(d->i420); }
            d->i420 = (u8 *)malloc(need);
            d->i420n = d->i420 ? need : 0;
            if (!d->i420) return VD_ERR;
        }
        u8 *dst = d->i420, *du = dst + yn, *dv = du + cn;
        const u8 *ysrc = use->data[0], *uv = use->data[1];
        int sh = bits == 10 ? 6 : 0;              /* P010: 10 бит в старших разрядах -> младшие 10 */
        for (int y = 0; y < h; y++) {
            if (bps == 1) memcpy(dst + (size_t)y * w, ysrc + (size_t)y * use->linesize[0], (size_t)w);
            else {
                const u16 *s16 = (const u16 *)(ysrc + (size_t)y * use->linesize[0]);
                u16 *d16 = (u16 *)(dst + (size_t)y * w * 2);
                for (int x = 0; x < w; x++) d16[x] = (u16)(s16[x] >> sh);
            }
        }
        for (int y = 0; y < chh; y++) {
            const u8 *row = uv + (size_t)y * use->linesize[1];
            if (bps == 1) {
                for (int x = 0; x < cw; x++) { du[(size_t)y * cw + x] = row[2 * x]; dv[(size_t)y * cw + x] = row[2 * x + 1]; }
            } else {
                const u16 *r16 = (const u16 *)row;
                u16 *d16u = (u16 *)du, *d16v = (u16 *)dv;
                for (int x = 0; x < cw; x++) { d16u[(size_t)y * cw + x] = (u16)(r16[2 * x] >> sh); d16v[(size_t)y * cw + x] = (u16)(r16[2 * x + 1] >> sh); }
            }
        }
        o->p[0] = dst; o->s[0] = w * bps;
        o->p[1] = du; o->s[1] = cw * bps;
        o->p[2] = dv; o->s[2] = cw * bps;
        o->w = w; o->h = h; o->bits = bits;
        o->corrupt = (use->flags & AV_FRAME_FLAG_CORRUPT) || use->decode_error_flags;
        tc1 = now_ms();
        if (d->hw && w >= 1280) {                /* где именно время: отправка, ожидание GPU, перенос, раскладка */
            i64 ds = ts1 - ts0, dr = tr1 - ts1, dx = tx1 - tx0, dc = tc1 - tc0;
            d->pf_send += ds; d->pf_recv += dr; d->pf_xfer += dx; d->pf_conv += dc;
            if (ds > d->pf_maxsend) d->pf_maxsend = (int)ds;
            if (dr > d->pf_maxrecv) d->pf_maxrecv = (int)dr;
            if (dx > d->pf_maxxfer) d->pf_maxxfer = (int)dx;
            if (dc > d->pf_maxconv) d->pf_maxconv = (int)dc;
            if (++d->pf_n >= 120) {
                win_log("wv dec split: send %.1f/%d recv %.1f/%d xfer %.1f/%d conv %.1f/%d %dx%d",
                        (double)d->pf_send / d->pf_n, d->pf_maxsend, (double)d->pf_recv / d->pf_n, d->pf_maxrecv,
                        (double)d->pf_xfer / d->pf_n, d->pf_maxxfer, (double)d->pf_conv / d->pf_n, d->pf_maxconv, w, h);
                d->pf_send = d->pf_recv = d->pf_xfer = d->pf_conv = 0;
                d->pf_n = d->pf_maxsend = d->pf_maxrecv = d->pf_maxxfer = d->pf_maxconv = 0;
            }
        }
        return VD_PIC;
    }
    int bits = fmt == AV_PIX_FMT_YUV420P || fmt == AV_PIX_FMT_YUVJ420P ? 8 : fmt == AV_PIX_FMT_YUV420P10LE ? 10 : 0;
    if (!bits) return VD_UNSUPPORTED;            /* 4:2:2 / 4:4:4 / 12 бит — экрану Discord не нужны */
    for (int i = 0; i < 3; i++) { o->p[i] = use->data[i]; o->s[i] = use->linesize[i]; }
    o->w = use->width; o->h = use->height; o->bits = bits;
    o->corrupt = (use->flags & AV_FRAME_FLAG_CORRUPT) || use->decode_error_flags;
    return VD_PIC;
}

/* ---------- selftest: кодер minih264 -> RTP -> сборщик -> libavcodec ---------- */
#define H264E_SVC_API 0
#define H264E_MAX_THREADS 0
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#pragma GCC diagnostic ignored "-Wshadow"
#endif
#include "../third_party/minih264/minih264e.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
typedef struct { u8 p[2048][1000]; size_t n[2048]; bool m[2048]; int k; } DecPk;
static void dec_emit(void *u, const u8 *p, size_t len, bool marker) {
    DecPk *t = u;
    if (t->k < 2048 && len <= sizeof t->p[0]) { memcpy(t->p[t->k], p, len); t->n[t->k] = len; t->m[t->k] = marker; t->k++; }
}
int vdec_selftest(void (*check)(bool ok, const char *what)) {
    /* ST_VID720=1 — замер памяти на кадре 1280x720 (обычно 96x64, быстро) */
    const char *big = getenv("ST_VID720");
    bool b720 = big && !strcmp(big, "1");
    int W = b720 ? 1280 : 96, H = b720 ? 720 : 64, mtu = b720 ? 1000 : 300;
    u8 *Y = malloc((size_t)W * H), *U = malloc((size_t)W * H / 4), *V = malloc((size_t)W * H / 4);
    H264E_create_param_t cp;
    memset(&cp, 0, sizeof cp);
    cp.width = W; cp.height = H; cp.gop = 30; cp.vbv_size_bytes = 200000; cp.const_input_flag = 1;
    int szp = 0, szs = 0;
    bool ok = Y && U && V && !H264E_sizeof(&cp, &szp, &szs);
    H264E_persist_t *enc = ok ? malloc((size_t)szp) : NULL;
    H264E_scratch_t *scr = ok ? malloc((size_t)szs) : NULL;
    ok = enc && scr && !H264E_init(enc, &cp);
    H264E_run_param_t rp;
    memset(&rp, 0, sizeof rp);
    rp.encode_speed = 8; rp.desired_frame_bytes = b720 ? 60000 : 4000; rp.qp_min = 10; rp.qp_max = 24;
    H264E_io_yuv_t io;
    io.yuv[0] = Y; io.yuv[1] = U; io.yuv[2] = V;
    io.stride[0] = W; io.stride[1] = W / 2; io.stride[2] = W / 2;
    DecPk *pk = calloc(1, sizeof *pk);
    H264Asm *as = h264_asm_new(0);
    u8 *fc[3] = { NULL, NULL, NULL };            /* собранные кадры (кодер освобождается до замера декодера) */
    size_t fcn[3] = { 0, 0, 0 };
    int frames = 0;
    u16 seq = 1000;
    for (int f = 0; ok && pk && as && f < 3; f++) {
        for (int yy = 0; yy < H; yy++) for (int xx = 0; xx < W; xx++) Y[yy * W + xx] = (u8)(40 + ((xx + f * 3) * 2 + yy * 2) % 160);
        for (int i = 0; i < W * H / 4; i++) { U[i] = (u8)(110 + i % 30); V[i] = (u8)(140 - i % 20); }
        unsigned char *cod = NULL;
        int cn = 0;
        if (H264E_encode(enc, scr, &rp, &io, &cod, &cn) || cn <= 0) { ok = false; break; }
        pk->k = 0;
        h264_packetize(cod, (size_t)cn, (size_t)mtu, dec_emit, pk);   /* с FU-A */
        int r = 0;
        for (int i = 0; i < pk->k; i++) r |= h264_asm_push(as, seq++, (u32)(f * 3000), pk->m[i], pk->p[i], pk->n[i]);
        if (!(r & H264A_FRAME)) { ok = false; break; }
        const u8 *fr = h264_asm_frame(as, &fcn[f], NULL, NULL);
        fc[f] = calloc(1, fcn[f] + 64);           /* + AV_INPUT_BUFFER_PADDING_SIZE нулей */
        if (!fc[f]) { ok = false; break; }
        memcpy(fc[f], fr, fcn[f]);
        frames++;
    }
    free(enc); free(scr); free(pk); free(Y); free(U); free(V);
    h264_asm_free(as);
    size_t priv0 = plat_private_bytes();
    VidDec *d = ok ? vdec_new(VC_H264) : NULL;
    size_t pic_peak = 0, priv_peak = 0;
    int pics = 0, worst = 0, gw = 0, gh = 0;
    for (int f = 0; ok && d && f < frames; f++) {
        VidPic pic;
        int dr = vdec_frame(d, fc[f], fcn[f], false, &pic);
        if (vdec_bytes() > pic_peak) pic_peak = vdec_bytes();
        size_t pv = plat_private_bytes();
        if (pv > priv0 && pv - priv0 > priv_peak) priv_peak = pv - priv0;
        if (dr != VD_PIC || pic.bits != 8) { ok = false; break; }
        pics++; gw = pic.w; gh = pic.h;
        long long sum = 0;
        for (int yy = 0; yy < H && yy < pic.h; yy++) for (int xx = 0; xx < W && xx < pic.w; xx++) {
            int e = pic.p[0][yy * pic.s[0] + xx] - (40 + ((xx + f * 3) * 2 + yy * 2) % 160);
            sum += e < 0 ? -e : e;
        }
        int mad = (int)(sum / ((long long)W * H));
        if (mad > worst) worst = mad;
    }
    vdec_free(d);
    for (int f = 0; f < 3; f++) free(fc[f]);
    size_t after = vdec_bytes();
    char m[400];
    snprintf(m, sizeof m, "Go Live зритель: minih264 -> RTP (FU-A) -> сборка -> libavcodec h264: %d/3 кадров %dx%d, ошибка яркости %d, кадры декодера пик %zu КБ (частная +%zu КБ) -> после %zu Б",
             pics, gw, gh, worst, pic_peak / 1024, priv_peak / 1024, after);
    check(ok && pics == 3 && frames == 3 && gw == W && gh == H && worst <= 6 && after == 0, m);
    /* все декодеры создаются однопоточными; мусор — без сбоя; память кадров после — 0 */
    bool all = true;
    static u8 junk[200];
    for (size_t i = 0; i < sizeof junk; i++) junk[i] = (u8)(i * 37 + 11);
    junk[0] = 0; junk[1] = 0; junk[2] = 0; junk[3] = 1;
    for (int c = VC_H264; c <= VC_AV1; c++) {
        VidDec *x = vdec_new(c);
        if (!x) { all = false; continue; }
        u8 *jb = calloc(1, sizeof junk + 64);
        if (jb) { memcpy(jb, junk, sizeof junk); VidPic pp; int r = vdec_frame(x, jb, sizeof junk, false, &pp); if (r == VD_PIC) all = false; free(jb); }
        vdec_free(x);
    }
    check(all && vdec_bytes() == 0, "Go Live зритель: декодеры H264/H265/VP8/VP9/AV1 создаются, мусорный кадр — без картинки и без сбоя, память кадров 0");
    return 0;
}
#endif
