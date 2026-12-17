/* gifdec.c — разбор GIF87a/89a в кадры пикселей (см. gifdec.h).
 *
 * Что поддерживается: глобальная и локальные палитры, прозрачность (GCE), кадры меньше холста,
 * interlace, disposal 0/1 (оставить), 2 (стереть в прозрачность), 3 (вернуть предыдущий кадр),
 * задержки. LZW — классическая таблица префиксов (4096 кодов, до 12 бит), читается через
 * подблоки (коды не рвутся на границах подблоков).
 *
 * Потоковый режим: сжатые байты остаются у вызывающей стороны; gif_info считает кадры/задержки
 * без LZW, gif_open готовит холст, gif_next декодирует очередной кадр по требованию, gif_rewind
 * откатывает на начало для цикла. Ошибка структуры/потока — остановка (без пересинхронизации
 * по мусору). Любая ошибка не приводит к чтению за пределами буфера. */
#include <stdlib.h>
#include <string.h>
#include "mc.h"
#include "gifdec.h"

#define G_MAX_SIDE 1024
#define G_MAX_PIXELS (1024 * 1024)

/* Чтение битов из потока подблоков: [длина][байты]... Коды LZW могут начинаться в одном
 * подблоке и кончаться в следующем. */
typedef struct {
    const u8 *d;
    size_t n, p;                                   /* весь файл и позиция чтения подблоков */
    const u8 *cur;                                 /* текущий подблок */
    int have;                                      /* сколько бит в acc */
    u32 acc;
    int cur_left;                                  /* сколько байт осталось в текущем подблоке */
    bool end_seen;                                 /* прочитан нулевой терминатор подблоков */
} GBits;

static bool gb_need(GBits *b, int bits) {
    while (b->have < bits) {
        if (b->cur_left <= 0) {
            if (b->p >= b->n) return false;
            int len = b->d[b->p++];
            if (len == 0) { b->end_seen = true; return false; }   /* конец потока подблоков */
            if (b->p + (size_t)len > b->n) return false;
            b->cur = b->d + b->p;
            b->p += (size_t)len;
            b->cur_left = len;
        }
        b->acc |= (u32)*b->cur++ << b->have;
        b->have += 8;
        b->cur_left--;
    }
    return true;
}
/* n бит (1..12); -1 — конец данных. */
static int gb_get(GBits *b, int n) {
    if (n <= 0 || n > 12 || !gb_need(b, n)) return -1;
    int v = (int)(b->acc & ((1u << n) - 1));
    b->acc >>= n;
    b->have -= n;
    return v;
}

/* LZW: индексы пикселей в out (ровно outn штук; лишние коды игнорируются, нехватка — конец). */
static bool lzw_decode(GBits *b, int mincode, u8 *out, size_t outn) {
    if (mincode < 2 || mincode > 8) return false;
    enum { STKN = 4096 + 16 };                    /* стек строк: чуть больше таблицы кодов */
    int clear = 1 << mincode, eoi = clear + 1;
    u16 *prefix = malloc(4096 * sizeof *prefix);
    u8 *suffix = malloc(4096);
    u8 *stack = malloc(STKN);
    if (!prefix || !suffix || !stack) { free(prefix); free(suffix); free(stack); return false; }
    bool ok = false;
    int codesize = mincode + 1, limit = 1 << codesize, slot = eoi + 1;
    int old = -1, first = 0;
    size_t oi = 0;
    for (;;) {
        int code = gb_get(b, codesize);
        if (code < 0) break;
        if (code == clear) { codesize = mincode + 1; limit = 1 << codesize; slot = eoi + 1; old = -1; continue; }
        if (code == eoi) { ok = true; break; }
        if (old < 0) {                             /* первый код после clear — всегда одиночный */
            if (code >= clear || code > 255) break;
            if (oi < outn) out[oi++] = (u8)code;
            old = code;
            first = code;
            continue;
        }
        u8 *sp = stack + STKN;
        int in = code;
        if (code == slot) {                        /* KwKwK: код, который только что дописали */
            if (sp == stack) break;
            *--sp = (u8)first;
            in = old;
        } else if (code > slot) break;             /* битый поток */
        int guard = 0;
        while (in >= clear && in < slot && guard++ < 4096) {
            if (sp == stack) break;
            *--sp = suffix[in];
            in = prefix[in];
        }
        if (in < 0 || in >= clear || guard >= 4096 || sp == stack) break;
        *--sp = (u8)in;
        first = in;
        if (slot < 4096) {                         /* новая запись: old + первый символ code */
            prefix[slot] = (u16)old;
            suffix[slot] = (u8)first;
            slot++;
            if (slot == limit && codesize < 12) { codesize++; limit <<= 1; }
        }
        while (sp < stack + STKN && oi < outn) out[oi++] = *sp++;
        old = code;
        if (oi >= outn) { ok = true; break; }
    }
    free(prefix);
    free(suffix);
    free(stack);
    return ok;
}

static void pal_from(u32 *pal, const u8 *p, int n) {
    for (int i = 0; i < n; i++)
        pal[i] = 0xFF000000u | ((u32)p[3 * i] << 16) | ((u32)p[3 * i + 1] << 8) | p[3 * i + 2];
}

/* Заголовок GIF и глобальная палитра. */
static bool gif_head(const u8 *d, size_t n, int *W, int *H, size_t *pp, u32 *pal, int *plen) {
    if (!d || n < 13) return false;
    if (memcmp(d, "GIF87a", 6) && memcmp(d, "GIF89a", 6)) return false;
    int w = d[6] | (d[7] << 8), h = d[8] | (d[9] << 8);
    if (w < 1 || h < 1 || w > G_MAX_SIDE || h > G_MAX_SIDE || (i64)w * h > G_MAX_PIXELS) return false;
    int packed = d[10];
    size_t p = 13;
    int pl = 0;
    if (packed & 0x80) {                           /* глобальная палитра */
        int ln = 1 << ((packed & 7) + 1);
        if (p + (size_t)3 * ln > n) return false;
        if (pal) pal_from(pal, d + p, ln);
        pl = ln;
        p += (size_t)3 * ln;
    }
    *W = w; *H = h; *pp = p;
    if (plen) *plen = pl;
    return true;
}

static void clip_rect(int W, int H, int l, int t, int w, int h, int *x0, int *y0, int *cw, int *ch) {
    int x1 = l + w, y1 = t + h;
    if (x1 > W) x1 = W;
    if (y1 > H) y1 = H;
    if (l < 0) l = 0;
    if (t < 0) t = 0;
    if (x1 < l) x1 = l;
    if (y1 < t) y1 = t;
    *x0 = l; *y0 = t; *cw = x1 - l; *ch = y1 - t;
}

/* Состояние GCE (графического расширения) перед кадром. */
typedef struct { bool have; int disp, delay, tr_idx; } Gce;
/* Разбор блока GCE по позиции p (первый байт размера блока). */
static void parse_gce(const u8 *d, size_t n, size_t p, Gce *g) {
    if (p >= n) return;
    int len = d[p];
    if (len < 4 || p + 1 + (size_t)len > n) return;
    int fl = d[p + 1];
    int disp = (fl >> 2) & 7;
    int delay = (d[p + 2] | (d[p + 3] << 8)) * 10;
    int tr = (fl & 1) ? d[p + 4] : -1;
    if (delay < 20) delay = 100;                   /* 0/мизер — как браузеры: 100 мс */
    if (delay > 10000) delay = 10000;
    g->disp = disp; g->delay = delay; g->tr_idx = tr; g->have = true;
}

typedef struct {
    int w, h, n;
    int max_idx;                                   /* максимум w*h кадра (буфер индексов LZW) */
    int max_prev;                                  /* максимум площади кадра под снимок disposal 3 */
    bool need_prev;
} GifScan;

/* Проход по заголовкам блоков без LZW: число кадров, задержки, размеры буферов. */
static bool gif_scan(const u8 *d, size_t n, int max_frames, GifScan *sc, uint16_t *del, int delcap) {
    if (max_frames < 1) return false;
    int W, H, plen;
    size_t p;
    if (!gif_head(d, n, &W, &H, &p, NULL, &plen)) return false;
    memset(sc, 0, sizeof *sc);
    sc->w = W; sc->h = H;
    Gce ge;
    memset(&ge, 0, sizeof ge);
    while (p < n && sc->n < max_frames) {
        u8 b = d[p];
        if (b == 0x3B) break;                      /* trailer */
        if (b == 0x21) {                           /* расширение */
            if (p + 2 > n) break;
            u8 label = d[p + 1];
            p += 2;
            if (label == 0xF9) parse_gce(d, n, p, &ge);
            bool ok = true;
            while (p < n && d[p]) {
                size_t bl = d[p];
                if (p + 1 + bl > n) { ok = false; break; }
                p += 1 + bl;
            }
            if (!ok || p >= n) break;
            p++;                                   /* нулевой терминатор подблоков */
            continue;
        }
        if (b == 0x2C) {                           /* кадр */
            size_t q = p + 1;
            if (q + 9 > n) break;
            int l = d[q] | (d[q + 1] << 8), t = d[q + 2] | (d[q + 3] << 8);
            int w = d[q + 4] | (d[q + 5] << 8), h = d[q + 6] | (d[q + 7] << 8);
            int packed = d[q + 8];
            q += 9;
            if (packed & 0x80) {                   /* локальная палитра */
                int ln = 1 << ((packed & 7) + 1);
                if (q + (size_t)3 * ln > n) break;
                q += (size_t)3 * ln;
            }
            if (w < 1 || h < 1 || l + w > G_MAX_SIDE + 512 || t + h > G_MAX_SIDE + 512) break;
            if (q >= n) break;
            int mincode = d[q++];
            if (mincode < 2 || mincode > 8) break;
            bool term = false;                     /* подблоки данных LZW до нуля */
            while (q < n) {
                int bl = d[q];
                if (bl == 0) { q++; term = true; break; }
                if (q + 1 + (size_t)bl > n) { q = n; break; }
                q += 1 + (size_t)bl;
            }
            if (!term) break;
            int disp = ge.have ? ge.disp : 0;
            int dly = ge.have ? ge.delay : 100;
            ge.have = false;                       /* GCE действует только на этот кадр */
            if ((size_t)w * (size_t)h > (size_t)sc->max_idx) sc->max_idx = w * h;
            int x0, y0, cw, ch;
            clip_rect(W, H, l, t, w, h, &x0, &y0, &cw, &ch);
            if (disp == 3 && cw > 0 && ch > 0) {
                if (cw * ch > sc->max_prev) sc->max_prev = cw * ch;
                sc->need_prev = true;
            }
            if (del && sc->n < delcap) del[sc->n] = (uint16_t)dly;
            sc->n++;
            p = q;
            continue;
        }
        p++;                                       /* мусор — пропуск (как раньше) */
    }
    return sc->n > 0;
}

struct GifDec {
    const u8 *d;
    size_t n, start, p;
    int W, H;
    u32 *canvas, *prev;
    u8 *idx;
    int idx_cap, prev_cap;
    u32 pal[256];
    int plen;
    int total, decoded, max_fr;
    int cur_delay;
    bool dead;
    Gce ge;
    int prev_disp, prev_l, prev_t, prev_w, prev_h;
};

bool gif_info(const uint8_t *d, size_t n, int max_frames, GifInfo *gi) {
    if (!gi) return false;
    GifScan sc;
    if (!gif_scan(d, n, max_frames, &sc, NULL, 0)) return false;
    gi->w = sc.w;
    gi->h = sc.h;
    gi->n = sc.n;
    gi->mem = sizeof(GifDec) + (size_t)sc.w * (size_t)sc.h * 4 + (size_t)sc.max_idx +
              (sc.need_prev ? (size_t)sc.max_prev * 4 : 0);
    return true;
}

static void gif_free_parts(GifDec *g) {
    if (!g) return;
    if (g->canvas) { memset(g->canvas, 0, (size_t)g->W * g->H * 4); free(g->canvas); }
    if (g->prev) { memset(g->prev, 0, (size_t)g->prev_cap * 4); free(g->prev); }
    if (g->idx) { memset(g->idx, 0, (size_t)g->idx_cap); free(g->idx); }
    memset(g, 0, sizeof *g);
    free(g);
}
void gif_close(GifDec *g) { gif_free_parts(g); }

GifDec *gif_open(const u8 *d, size_t n, int max_frames, uint16_t *del, int delcap) {
    if (max_frames < 1) return NULL;
    GifScan sc;
    if (!gif_scan(d, n, max_frames, &sc, del, delcap)) return NULL;
    if (sc.n < 1 || (del && delcap < sc.n)) return NULL;
    GifDec *g = calloc(1, sizeof *g);
    if (!g) return NULL;
    size_t p;
    int W, H, plen;
    if (!gif_head(d, n, &W, &H, &p, g->pal, &plen)) { free(g); return NULL; }
    g->d = d; g->n = n; g->start = g->p = p;
    g->W = W; g->H = H; g->plen = plen;
    g->total = sc.n; g->max_fr = max_frames;
    g->idx_cap = sc.max_idx;
    g->idx = (u8 *)malloc((size_t)sc.max_idx);
    g->canvas = (u32 *)calloc((size_t)W * H, 4);
    if (sc.need_prev) {
        g->prev_cap = sc.max_prev;
        g->prev = (u32 *)malloc((size_t)sc.max_prev * 4);
    }
    if (!g->idx || !g->canvas || (sc.need_prev && !g->prev)) { gif_free_parts(g); return NULL; }
    g->ge.disp = 0; g->ge.delay = 100; g->ge.tr_idx = -1; g->ge.have = false;
    return g;
}

int gif_frames(const GifDec *g) { return g ? g->total : 0; }

bool gif_rewind(GifDec *g) {
    if (!g) return false;
    g->p = g->start;
    g->decoded = 0;
    g->dead = false;
    g->prev_disp = 0; g->prev_l = g->prev_t = g->prev_w = g->prev_h = 0;
    g->ge.disp = 0; g->ge.delay = 100; g->ge.tr_idx = -1; g->ge.have = false;
    memset(g->canvas, 0, (size_t)g->W * g->H * 4);
    return true;
}

/* Применить disposal предыдущего кадра (его прямоугольник уже обрезан холстом). */
static void gif_apply_disposal(GifDec *g) {
    if (g->prev_disp == 2 && g->prev_w > 0 && g->prev_h > 0) {
        for (int y = 0; y < g->prev_h; y++) {
            size_t off = (size_t)(g->prev_t + y) * g->W + g->prev_l;
            memset(g->canvas + off, 0, (size_t)g->prev_w * 4);
        }
    } else if (g->prev_disp == 3 && g->prev && g->prev_w > 0 && g->prev_h > 0) {
        for (int y = 0; y < g->prev_h; y++) {
            size_t off = (size_t)(g->prev_t + y) * g->W + g->prev_l;
            memcpy(g->canvas + off, g->prev + (size_t)y * g->prev_w, (size_t)g->prev_w * 4);
        }
    }
    g->prev_disp = 0;
}

/* Кадр: описатель + LZW -> индексы -> композит в холст. */
static bool gif_frame(GifDec *g) {
    size_t p = g->p;
    if (p + 9 > g->n) return false;
    int l = g->d[p] | (g->d[p + 1] << 8), t = g->d[p + 2] | (g->d[p + 3] << 8);
    int w = g->d[p + 4] | (g->d[p + 5] << 8), h = g->d[p + 6] | (g->d[p + 7] << 8);
    int packed = g->d[p + 8];
    p += 9;
    if (!g->ge.have) { g->ge.disp = 0; g->ge.tr_idx = -1; g->ge.delay = 100; }
    int disp = g->ge.disp, tr_idx = g->ge.tr_idx, dly = g->ge.delay;
    g->ge.have = false;
    g->cur_delay = dly;
    u32 locpal[256];
    u32 *pal = g->pal;
    int plen = g->plen;
    if (packed & 0x80) {                           /* локальная палитра */
        int ln = 1 << ((packed & 7) + 1);
        if (p + (size_t)3 * ln > g->n) return false;
        pal_from(locpal, g->d + p, ln);
        p += (size_t)3 * ln;
        pal = locpal;
        plen = ln;
    }
    if (w < 1 || h < 1 || l + w > G_MAX_SIDE + 512 || t + h > G_MAX_SIDE + 512) return false;
    if (p >= g->n) return false;
    int mincode = g->d[p++];
    size_t need = (size_t)w * h;
    if (need > (size_t)g->idx_cap) return false;
    memset(g->idx, 0, need);
    GBits gb;
    memset(&gb, 0, sizeof gb);
    gb.d = g->d; gb.n = g->n; gb.p = p;
    if (!lzw_decode(&gb, mincode, g->idx, need)) return false;
    if (gb.end_seen) {
        g->p = gb.p;                               /* терминатор подблоков уже прочитан */
    } else {
        size_t q = gb.p;                           /* дочитать остаток подблоков LZW */
        while (q < g->n && g->d[q]) {
            size_t bl = g->d[q];
            if (q + 1 + bl > g->n) return false;
            q += 1 + bl;
        }
        if (q >= g->n) return false;
        g->p = q + 1;                              /* нулевой терминатор */
    }
    int x0, y0, cw, ch;
    clip_rect(g->W, g->H, l, t, w, h, &x0, &y0, &cw, &ch);
    gif_apply_disposal(g);
    if (disp == 3 && cw > 0 && ch > 0) {           /* снимок холста до рисования кадра */
        if (!g->prev || (size_t)cw * ch > (size_t)g->prev_cap) return false;
        for (int y = 0; y < ch; y++) {
            size_t off = (size_t)(y0 + y) * g->W + x0;
            memcpy(g->prev + (size_t)y * cw, g->canvas + off, (size_t)cw * 4);
        }
    }
    /* interlace: порядок строк */
    static const int rows[4][2] = { { 0, 8 }, { 4, 8 }, { 2, 4 }, { 1, 2 } };
    bool inter = (packed & 0x40) != 0;
    for (int y = 0; y < h; y++) {
        int sy = y;
        if (inter) {
            int acc = 0;
            for (int bi = 0; bi < 4; bi++) {
                int cnt = (h - rows[bi][0] + rows[bi][1] - 1) / rows[bi][1];
                if (cnt < 0) cnt = 0;
                if (y < acc + cnt) { sy = rows[bi][0] + (y - acc) * rows[bi][1]; break; }
                acc += cnt;
            }
            if (sy >= h) continue;
        }
        int cy = t + sy;
        if (cy < 0 || cy >= g->H) continue;
        const u8 *irow = g->idx + (size_t)y * w;
        u32 *crow = g->canvas + (size_t)cy * g->W;
        for (int x = 0; x < w; x++) {
            int cx = l + x;
            if (cx < 0 || cx >= g->W) continue;
            int ix = irow[x];
            if (ix == tr_idx || ix >= plen) continue;   /* прозрачный/вне палитры — не трогаем холст */
            crow[cx] = pal[ix];
        }
    }
    if (cw > 0 && ch > 0) {
        g->prev_l = x0; g->prev_t = y0; g->prev_w = cw; g->prev_h = ch; g->prev_disp = disp;
    } else {
        g->prev_w = g->prev_h = 0; g->prev_disp = 0;
    }
    g->decoded++;
    return true;
}

bool gif_next(GifDec *g, const uint32_t **pix, int *delay_ms) {
    if (!g || g->dead) return false;
    if (g->decoded >= g->total) return false;
    while (g->p < g->n) {
        u8 b = g->d[g->p];
        if (b == 0x3B) { g->dead = true; return false; }       /* trailer */
        if (b == 0x21) {                                       /* расширение */
            if (g->p + 2 > g->n) { g->dead = true; return false; }
            u8 label = g->d[g->p + 1];
            g->p += 2;
            if (label == 0xF9) parse_gce(g->d, g->n, g->p, &g->ge);
            while (g->p < g->n && g->d[g->p]) {
                size_t bl = g->d[g->p];
                if (g->p + 1 + bl > g->n) { g->dead = true; return false; }
                g->p += 1 + bl;
            }
            if (g->p >= g->n) { g->dead = true; return false; }
            g->p++;                                            /* нулевой терминатор подблоков */
            continue;
        }
        if (b == 0x2C) {                                       /* кадр */
            g->p++;
            if (!gif_frame(g)) { g->dead = true; return false; }
            if (pix) *pix = g->canvas;
            if (delay_ms) *delay_ms = g->cur_delay;
            return true;
        }
        g->p++;                                                /* мусор — пропуск */
    }
    g->dead = true;
    return false;
}

bool gif_decode(const uint8_t *d, size_t n, int max_frames, GifFrameFn fn, void *ud) {
    if (!fn || max_frames < 1) return false;
    GifDec *g = gif_open(d, n, max_frames, NULL, 0);
    if (!g) return false;
    const u32 *pix;
    int delay;
    bool any = false;
    while (gif_next(g, &pix, &delay)) {
        fn(ud, pix, g->W, g->H, delay);
        any = true;
    }
    gif_close(g);
    return any;
}
