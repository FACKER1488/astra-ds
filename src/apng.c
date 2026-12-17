/* apng.c — разбор APNG (анимированный PNG) в кадры пикселей (см. apng.h).
 *
 * Только безопасные пределы: размеры до 4096, 8 бит на канал, без interlace; распаковка
 * zlib с жёстким пределом выходного буфера (не больше кадра), не больше max_frames кадров.
 * Потоковый декодер хранит сегменты сжатых данных как ссылки (offset,len) на исходные байты
 * PNG и распаковывает кадр по требованию; холст — BGRA (0xAARRGGBB при чтении как u32).
 * Память затирается при освобождении. */
#include <stdlib.h>
#include <string.h>
#include <zlib.h>
#include "apng.h"

#define AP_G_MAX_SIDE 4096
#define AP_G_MAX_PX (8u << 20)                 /* площадь холста */
#define AP_G_MAX_FRAMES 1000                   /* больше кадров в файле не разбираем */

static uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static uint16_t be16(const uint8_t *p) { return (uint16_t)(((uint16_t)p[0] << 8) | p[1]); }

typedef struct { uint32_t off, len; } ASeg;    /* сегмент сжатых данных в исходных байтах PNG */
typedef struct {
    uint32_t w, h, x, y;                        /* прямоугольник кадра */
    uint32_t cw, ch;                            /* он же, обрезанный холстом */
    uint16_t delay;                             /* длительность, мс (уже не меньше 20) */
    uint8_t dispose, blend;
    uint32_t seg0, nseg;                        /* сегменты в общем пуле декодера */
} AFrame;

struct ApngDec {
    const uint8_t *d;
    size_t n;
    int W, H, bpp, ctype, nplte, ntrns;
    uint8_t plte[256 * 3], trns[256];
    AFrame *fr;
    int fr_cap, nfr;
    ASeg *segs;
    int seg_cap, seg_n;
    uint8_t *canvas, *saved, *raw;              /* холст BGRA, снимок dispose 2, буфер строк */
    size_t saved_cap;                           /* пикселей в снимке */
    size_t raw_cap;                             /* байт в буфере распаковки */
    int decoded;
    bool dead;
    int pend_disp, pend_x, pend_y, pend_w, pend_h;   /* отложенный dispose прошлого кадра */
};

typedef struct {
    int W, H, depth, ctype, interlace, bpp;
    int nplte, ntrns;
    uint8_t plte[256 * 3], trns[256];
    int created;                                /* сколько кадров по fcTL (валидных) */
    int n;                                      /* сколько кадров с данными */
    int total_segs;                             /* сегментов в пуле (включая запасные still) */
    int still_segs, still_first;
    size_t raw_max;
    uint32_t save_max;
    bool has_disp2;
    int segcnt[AP_G_MAX_FRAMES + 1];
} AInfo;

/* Добавить сегмент в пул (и при необходимости в кадр cur / в still-набор). */
static bool add_seg(ApngDec *g, AInfo *ai, int *pool_n, int cur, size_t off, size_t len, bool still) {
    if (off > 0xffffffffu || len > 0xffffffffu) return false;
    if (g) {
        if (*pool_n >= g->seg_cap) return false;
        g->segs[*pool_n].off = (uint32_t)off;
        g->segs[*pool_n].len = (uint32_t)len;
        if (cur >= 0) g->fr[cur].nseg++;
    }
    if (cur >= 0) ai->segcnt[cur]++;
    (*pool_n)++;
    (void)still;
    return true;
}

/* Один проход по чанкам. g == NULL — только подсчёт (AInfo для apng_info/open);
 * g != NULL — заполнение g->fr/g->segs (массивы уже выделены по подсчёту). */
static bool apng_parse(const uint8_t *d, size_t n, int max_frames, ApngDec *g, AInfo *ai) {
    static const uint8_t SIG[8] = { 0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a };
    if (!d || n < 8 + 25 || memcmp(d, SIG, 8)) return false;
    memset(ai, 0, sizeof *ai);
    ai->ctype = -1;
    ai->bpp = 1;
    int frame_limit = max_frames > 0 ? max_frames : AP_G_MAX_FRAMES;
    if (frame_limit > AP_G_MAX_FRAMES) frame_limit = AP_G_MAX_FRAMES;
    bool seen_fctl = false, any_fctl = false, idat_anim = false;
    int cur = -1, pool_n = 0, still_first = -1, still_n = 0, nfctl = 0;
    size_t p = 8;
    while (p + 12 <= n) {
        uint32_t len = be32(d + p);
        const uint8_t *ty = d + p + 4, *dt = d + p + 8;
        if ((size_t)len > n - p - 12) break;
        size_t off = p + 8;
        if (!memcmp(ty, "IHDR", 4) && len >= 13) {
            uint32_t w = be32(dt), h = be32(dt + 4);
            int depth = dt[8], ctype = dt[9], interlace = dt[12];
            if (!w || !h || w > AP_G_MAX_SIDE || h > AP_G_MAX_SIDE || (uint64_t)w * h > AP_G_MAX_PX)
                return false;
            if (depth != 8 || !(ctype == 6 || ctype == 4 || ctype == 2 || ctype == 3 || ctype == 0) || interlace)
                return false;
            ai->W = (int)w; ai->H = (int)h; ai->depth = depth; ai->ctype = ctype; ai->interlace = interlace;
            ai->bpp = ctype == 6 ? 4 : ctype == 4 ? 2 : ctype == 2 ? 3 : 1;
        } else if (!memcmp(ty, "PLTE", 4)) {
            unsigned lim = 1u << (ai->depth > 0 && ai->depth <= 8 ? ai->depth : 8);
            if (len >= 3 && len <= 768 && len % 3 == 0 && len / 3 <= lim) {
                ai->nplte = (int)(len / 3);
                memcpy(ai->plte, dt, len);
            } else if (ai->ctype == 3) return false;   /* битая палитра индексированного PNG */
        } else if (!memcmp(ty, "tRNS", 4) && ai->ctype == 3) {
            ai->ntrns = len > 256 ? 256 : (int)len;
            if (ai->ntrns > 0) memcpy(ai->trns, dt, (size_t)ai->ntrns);
        } else if (!memcmp(ty, "fcTL", 4) && len >= 26) {
            if (nfctl >= frame_limit) break;
            uint32_t w = be32(dt + 4), h = be32(dt + 8), x = be32(dt + 12), y = be32(dt + 16);
            uint32_t dn = be16(dt + 20), dd = be16(dt + 22);
            uint8_t disp = dt[24], blend = dt[25];
            if (!w || !h || w > (uint32_t)ai->W || h > (uint32_t)ai->H ||
                x >= (uint32_t)ai->W || y >= (uint32_t)ai->H) {
                cur = -1;                          /* битый прямоугольник — кадр не создаётся */
            } else {
                uint64_t dms = dd ? (uint64_t)dn * 1000 / dd : (uint64_t)dn * 10;
                int delay = dms < 20 ? 100 : dms > 10000 ? 10000 : (int)dms;
                uint32_t cx = w, cy = h;
                if (cx > (uint32_t)ai->W - x) cx = (uint32_t)ai->W - x;
                if (cy > (uint32_t)ai->H - y) cy = (uint32_t)ai->H - y;
                size_t rawneed = ((size_t)w * (size_t)ai->bpp + 1) * (size_t)h;
                if (rawneed > ai->raw_max) ai->raw_max = rawneed;
                if (disp == 2) {
                    ai->has_disp2 = true;
                    uint32_t area = cx * cy;
                    if (area > ai->save_max) ai->save_max = area;
                }
                int idx = nfctl;
                if (g) {
                    if (idx >= g->fr_cap) return false;
                    AFrame *f = &g->fr[idx];
                    memset(f, 0, sizeof *f);
                    f->w = w; f->h = h; f->x = x; f->y = y; f->cw = cx; f->ch = cy;
                    f->delay = (uint16_t)delay; f->dispose = disp; f->blend = blend;
                    f->seg0 = (uint32_t)pool_n; f->nseg = 0;
                }
                ai->segcnt[idx] = 0;
                cur = idx;
                nfctl++;
                seen_fctl = true;
                any_fctl = true;
            }
        } else if (!memcmp(ty, "IDAT", 4)) {
            if (!idat_anim && seen_fctl && cur >= 0) idat_anim = true;   /* первый кадр — из IDAT */
            if (idat_anim && cur >= 0) {
                if (len > 0 && !add_seg(g, ai, &pool_n, cur, off, len, false)) return false;
            } else if (!any_fctl) {
                if (len > 0) {
                    if (still_n == 0) still_first = pool_n;
                    if (!add_seg(g, ai, &pool_n, -1, off, len, true)) return false;
                    still_n++;
                }
            }
        } else if (!memcmp(ty, "fdAT", 4) && len >= 4) {
            if (cur >= 0 && len > 4) {
                if (!add_seg(g, ai, &pool_n, cur, off + 4, len - 4, false)) return false;
            }
        } else if (!memcmp(ty, "IEND", 4)) break;
        p += 12 + (size_t)len;
    }
    if (!ai->W || !ai->H) return false;
    if (ai->ctype == 3) {
        if (ai->ntrns > ai->nplte) ai->ntrns = ai->nplte;
        if (!ai->nplte) return false;
    }
    int extra_still = (!any_fctl && still_n > 0) ? 1 : 0;
    if (extra_still) {
        size_t rawneed = ((size_t)ai->W * (size_t)ai->bpp + 1) * (size_t)ai->H;
        if (rawneed > ai->raw_max) ai->raw_max = rawneed;
        if (g) {
            if (nfctl >= g->fr_cap) return false;
            AFrame *f = &g->fr[nfctl];
            memset(f, 0, sizeof *f);
            f->w = (uint32_t)ai->W; f->h = (uint32_t)ai->H;
            f->cw = (uint32_t)ai->W; f->ch = (uint32_t)ai->H;
            f->delay = 100; f->dispose = 0; f->blend = 0;
            f->seg0 = (uint32_t)still_first; f->nseg = (uint32_t)still_n;
        }
    }
    ai->created = nfctl;
    ai->still_segs = still_n;
    ai->still_first = still_first;
    ai->total_segs = pool_n;
    if (g) {
        int total = nfctl + extra_still, k = 0;
        for (int i = 0; i < total; i++)
            if (g->fr[i].nseg > 0) { if (k != i) g->fr[k] = g->fr[i]; k++; }
        ai->n = k;
    } else {
        int k = 0;
        for (int i = 0; i < nfctl; i++) if (ai->segcnt[i] > 0) k++;
        ai->n = k + extra_still;
    }
    return true;
}

bool apng_info(const uint8_t *d, size_t n, int max_frames, ApngInfo *gi) {
    if (!gi) return false;
    AInfo ai;
    if (!apng_parse(d, n, max_frames, NULL, &ai) || ai.n < 1) return false;
    gi->w = ai.W;
    gi->h = ai.H;
    gi->n = ai.n;
    gi->mem = sizeof(ApngDec) + (size_t)(ai.created + 1) * sizeof(AFrame) +
              (size_t)ai.total_segs * sizeof(ASeg) +
              (size_t)ai.W * (size_t)ai.H * 4 + ai.raw_max +
              (ai.has_disp2 ? (size_t)ai.save_max * 4 : 0);
    return true;
}

void apng_close(ApngDec *g) {
    if (!g) return;
    if (g->canvas) { memset(g->canvas, 0, (size_t)g->W * g->H * 4); free(g->canvas); }
    if (g->raw) { memset(g->raw, 0, g->raw_cap); free(g->raw); }
    if (g->saved) { memset(g->saved, 0, g->saved_cap * 4); free(g->saved); }
    if (g->segs) { memset(g->segs, 0, (size_t)g->seg_cap * sizeof(ASeg)); free(g->segs); }
    if (g->fr) free(g->fr);
    memset(g, 0, sizeof *g);
    free(g);
}

ApngDec *apng_open(const uint8_t *d, size_t n, int max_frames, uint16_t *del, int delcap) {
    AInfo info;
    if (!apng_parse(d, n, max_frames, NULL, &info) || info.n < 1) return NULL;
    if (del && delcap < info.n) return NULL;
    ApngDec *g = (ApngDec *)calloc(1, sizeof *g);
    if (!g) return NULL;
    g->d = d; g->n = n;
    g->W = info.W; g->H = info.H; g->bpp = info.bpp; g->ctype = info.ctype;
    g->nplte = info.nplte; g->ntrns = info.ntrns;
    memcpy(g->plte, info.plte, sizeof g->plte);
    memcpy(g->trns, info.trns, sizeof g->trns);
    g->fr_cap = info.created + 1;
    g->fr = (AFrame *)calloc((size_t)g->fr_cap, sizeof(AFrame));
    g->seg_cap = info.total_segs;
    g->segs = (ASeg *)calloc((size_t)(g->seg_cap > 0 ? g->seg_cap : 1), sizeof(ASeg));
    g->canvas = (uint8_t *)calloc((size_t)g->W * g->H, 4);
    g->raw_cap = info.raw_max;
    if (g->raw_cap) g->raw = (uint8_t *)malloc(g->raw_cap);
    if (info.has_disp2 && info.save_max) {
        g->saved_cap = info.save_max;
        g->saved = (uint8_t *)malloc(g->saved_cap * 4);
    }
    if (!g->fr || !g->segs || !g->canvas || (g->raw_cap && !g->raw) ||
        (info.has_disp2 && info.save_max && !g->saved)) {
        apng_close(g);
        return NULL;
    }
    g->seg_n = info.total_segs;
    AInfo bi;
    if (!apng_parse(d, n, max_frames, g, &bi) || bi.n != info.n || bi.total_segs != info.total_segs) {
        apng_close(g);
        return NULL;
    }
    g->nfr = bi.n;
    if (del) for (int i = 0; i < g->nfr; i++) del[i] = g->fr[i].delay;
    g->decoded = 0;
    g->dead = false;
    return g;
}

int apng_frames(const ApngDec *g) { return g ? g->nfr : 0; }

bool apng_rewind(ApngDec *g) {
    if (!g) return false;
    g->decoded = 0;
    g->dead = false;
    g->pend_disp = 0;
    memset(g->canvas, 0, (size_t)g->W * g->H * 4);
    return true;
}

/* распаковать zlib-поток из сегментов в buf (ровно want байт; больше — ошибка) */
static bool inflate_segs(const uint8_t *d, const ASeg *sg, uint32_t seg0, uint32_t nseg,
                         uint8_t *buf, size_t want) {
    if (want > 0xffffffffu || !nseg) return false;
    z_stream zs;
    memset(&zs, 0, sizeof zs);
    if (inflateInit(&zs) != Z_OK) return false;
    zs.next_out = buf;
    zs.avail_out = (uInt)want;
    bool done = false, err = false;
    for (uint32_t i = 0; i < nseg && !done && !err; i++) {
        zs.next_in = (Bytef *)(d + sg[seg0 + i].off);
        zs.avail_in = (uInt)sg[seg0 + i].len;
        while (zs.avail_in > 0 && !done && !err) {
            int r = inflate(&zs, Z_NO_FLUSH);
            if (r == Z_STREAM_END) { done = true; break; }
            if (r == Z_BUF_ERROR) {
                if (zs.avail_in == 0) break;
                if (zs.avail_out == 0) { done = true; break; }
                err = true; break;
            }
            if (r != Z_OK) { err = true; break; }
            if (zs.avail_out == 0) { done = true; break; }
        }
    }
    size_t have = want - zs.avail_out;
    inflateEnd(&zs);
    return !err && have == want;
}

/* снять фильтры PNG построчно (bpp — байт на пиксель) */
static void unfilter(uint8_t *raw, uint32_t w, uint32_t h, int bpp, size_t stride) {
    for (uint32_t y = 0; y < h; y++) {
        uint8_t *row = raw + (size_t)y * stride;
        uint8_t flt = row[0];
        uint8_t *cur = row + 1;
        const uint8_t *prev = y ? raw + (size_t)(y - 1) * stride + 1 : NULL;
        for (size_t i = 0; i < (size_t)w * (size_t)bpp; i++) {
            int a = i >= (size_t)bpp ? cur[i - bpp] : 0;
            int b = prev ? prev[i] : 0;
            int c = (prev && i >= (size_t)bpp) ? prev[i - bpp] : 0;
            int v = cur[i];
            switch (flt) {
            case 1: v += a; break;
            case 2: v += b; break;
            case 3: v += (a + b) / 2; break;
            case 4: {
                int pa = abs(b - c), pb = abs(a - c), pc = abs(a + b - 2 * c);
                v += (pa <= pb && pa <= pc) ? a : pb <= pc ? b : c;
                break;
            }
            default: break;
            }
            cur[i] = (uint8_t)v;
        }
    }
}

/* сырые пиксели кадра (RGBA8) -> холст BGRA (0xAARRGGBB как u32), с учётом blend; raw — строки
 * с байтом фильтра. ctype 3 (палитра, 8 бит) — индексы через PLTE и альфу tRNS (нет — 255). */
static void put_frame(uint8_t *canvas, uint32_t cw, uint32_t ch, const uint8_t *raw,
                      const AFrame *f, int bpp, int ctype, size_t stride,
                      const uint8_t *plte, const uint8_t *trns, int nplte, int ntrns) {
    for (uint32_t y = 0; y < f->h; y++) {
        uint32_t cy = f->y + y;
        if (cy >= ch) break;
        const uint8_t *row = raw + (size_t)y * stride + 1;   /* +1: байт фильтра строки */
        for (uint32_t x = 0; x < f->w; x++) {
            uint32_t cx = f->x + x;
            if (cx >= cw) break;
            const uint8_t *s = row + (size_t)x * (size_t)bpp;
            uint8_t r, g, b, a;
            if (ctype == 6) { r = s[0]; g = s[1]; b = s[2]; a = s[3]; }
            else if (ctype == 4) { r = g = b = s[0]; a = s[1]; }
            else if (ctype == 2) { r = s[0]; g = s[1]; b = s[2]; a = 255; }
            else if (ctype == 3) {               /* палитра: индекс -> PLTE, альфа из tRNS */
                unsigned ix = s[0];
                if ((int)ix < nplte) { r = plte[ix * 3]; g = plte[ix * 3 + 1]; b = plte[ix * 3 + 2]; }
                else r = g = b = 0;
                a = (int)ix < ntrns ? trns[ix] : 255;
            }
            else { r = g = b = s[0]; a = 255; }   /* серый 8 бит */
            uint8_t *d = canvas + ((size_t)cy * cw + cx) * 4;
            if (f->blend == 0) {                 /* SOURCE: заменить пиксель (BGRA) */
                d[0] = b; d[1] = g; d[2] = r; d[3] = a;
            } else if (a) {                       /* OVER */
                unsigned sa = a, da = d[3];
                unsigned t = da * (255 - sa) / 255;
                unsigned oa = sa + t;
                if (!oa) { d[0] = d[1] = d[2] = d[3] = 0; continue; }
                d[0] = (uint8_t)((b * sa + d[0] * t) / oa);
                d[1] = (uint8_t)((g * sa + d[1] * t) / oa);
                d[2] = (uint8_t)((r * sa + d[2] * t) / oa);
                d[3] = (uint8_t)(oa > 255 ? 255 : oa);
            }
        }
    }
}

static void apply_pending(ApngDec *g) {
    if (g->pend_disp == 1) {
        for (int y = 0; y < g->pend_h; y++)
            memset(g->canvas + ((size_t)(g->pend_y + y) * g->W + g->pend_x) * 4, 0, (size_t)g->pend_w * 4);
    } else if (g->pend_disp == 2 && g->saved) {
        for (int y = 0; y < g->pend_h; y++)
            memcpy(g->canvas + ((size_t)(g->pend_y + y) * g->W + g->pend_x) * 4,
                   g->saved + (size_t)y * g->pend_w * 4, (size_t)g->pend_w * 4);
    }
    g->pend_disp = 0;
}

bool apng_next(ApngDec *g, const uint32_t **pix, int *delay_ms) {
    if (!g || g->dead) return false;
    if (g->decoded >= g->nfr) return false;
    apply_pending(g);
    AFrame *f = &g->fr[g->decoded];
    size_t stride = (size_t)f->w * (size_t)g->bpp + 1;
    size_t need = stride * (size_t)f->h;
    bool ok = need <= g->raw_cap && g->raw &&
              inflate_segs(g->d, g->segs, f->seg0, f->nseg, g->raw, need);
    if (ok) {
        unfilter(g->raw, f->w, f->h, g->bpp, stride);
        if (f->dispose == 2) {                    /* снимок прямоугольника до рисования */
            if (!g->saved || (size_t)f->cw * f->ch > g->saved_cap) ok = false;
            else for (uint32_t y = 0; y < f->ch; y++)
                memcpy(g->saved + (size_t)y * f->cw * 4,
                       g->canvas + ((size_t)(f->y + y) * g->W + f->x) * 4, (size_t)f->cw * 4);
        }
    }
    if (ok) {
        put_frame(g->canvas, (uint32_t)g->W, (uint32_t)g->H, g->raw, f, g->bpp, g->ctype, stride,
                  g->plte, g->trns, g->nplte, g->ntrns);
        if (f->dispose == 1 || f->dispose == 2) {
            g->pend_disp = f->dispose;
            g->pend_x = (int)f->x; g->pend_y = (int)f->y;
            g->pend_w = (int)f->cw; g->pend_h = (int)f->ch;
        } else g->pend_disp = 0;
    } else {
        g->pend_disp = 0;                         /* битый кадр: холст без изменений, без dispose */
    }
    if (pix) *pix = (const uint32_t *)g->canvas;
    if (delay_ms) *delay_ms = f->delay;
    g->decoded++;
    return true;
}

bool apng_decode(const uint8_t *d, size_t n, int max_frames, GifFrameFn fn, void *ud) {
    if (!fn) return false;
    ApngDec *g = apng_open(d, n, max_frames, NULL, 0);
    if (!g) return false;
    const uint32_t *pix;
    int delay;
    bool any = false;
    while (g->decoded < g->nfr && apng_next(g, &pix, &delay)) {
        fn(ud, pix, g->W, g->H, delay);
        any = true;
    }
    apng_close(g);
    return any;
}
