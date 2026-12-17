/* lottie.c — рендер Lottie (Bodymovin JSON) в кадры пикселей: анимационные стикеры
 * Discord format_type 3 (cdn.discordapp.com/stickers/<id>.json).
 *
 * Подмножество, которое реально встречаются в стикерах (проверено по трём образцам):
 *   слои: precomp(0), null(3), shape(4); элементы: gr, sh, fl, st, tm, mm(пропускается), tr;
 *   трансформации с keyframes (включая пространственные to/ti), анимированные пути,
 *   trim paths (m=1), вложенность precomp, иерархия по parent.
 * Семантика времени и порядок отрисовки повторяют lottie-web (CVShapeElement):
 *   видимость слоя ip <= t < op; keyframe t в кадрах компа (st отменяется);
 *   стиль рисуется после всех своих путей, порядок стилей — обратный порядку JSON.
 *
 * На выходе кадр w*h в формате 0x00RRGGBB, 0 = прозрачно (как ждёт pix_cells из img.c):
 * альфа-канала нет, полупрозрачное схлопывается в «есть/нет» порогом0.5. */
#include "lottie.h"
#include "../third_party/cJSON.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>

void win_log(const char *fmt, ...);              /* plat_win.c: журнал окна */
cJSON *json_parse(const char *text, size_t len); /* util.c: аренный JSON */
void json_done(void);

#define DEG 0.017453292519943295                /* градусы -> радианы */
#define LC_PI 3.14159265358979323846
#define MAX_LAYERS 1024
#define MAX_ASSETS 512
#define MAX_ELEMS 30000
#define MAX_KF 8192
#define MAX_PTS 4096                            /* вершин на один путь */
#define FLAT_MAX 2000000                        /* точек во временном полигоне */

static int g_oom;                               /* нехватка памяти: обрыв кадра */

/* ============================ матрица ============================ */
/* Канон canvas: x' = a*x + c*y + e, y' = b*x + d*y + f. mat_mul(p,q) = p×q —
 * q применяется к точке первым. Lottie собирает M = Op × M (см. transform()). */
typedef struct { double a, b, c, d, e, f; } Mat;

static Mat mat_id(void) { Mat m = { 1, 0, 0, 1, 0, 0 }; return m; }

static Mat mat_mul(Mat p, Mat q) {
    Mat r;
    r.a = p.a * q.a + p.c * q.b;
    r.b = p.b * q.a + p.d * q.b;
    r.c = p.a * q.c + p.c * q.d;
    r.d = p.b * q.c + p.d * q.d;
    r.e = p.a * q.e + p.c * q.f + p.e;
    r.f = p.b * q.e + p.d * q.f + p.f;
    return r;
}

static Mat mat_tr(double tx, double ty) { Mat m = { 1, 0, 0, 1, tx, ty }; return m; }
static Mat mat_scale(double sx, double sy) { Mat m = { sx, 0, 0, sy, 0, 0 }; return m; }

/* rotate(angle в ГРАДУСАХ) как в lottie-web: _t(cos, -sin, 0, 0, sin, cos, …)
 * в их раскладке даёт canvas-матрицу a=cos, b=-sin, c=sin, d=cos = R_std(−angle).
 * Проверено по эталону: world = T(p) × R_std(r) × Sk × S × T(-a) (вызов rotate(-r)). */
static Mat mat_rot(double th_deg) {
    double th = th_deg * 0.017453292519943295;
    double cs = cos(th), sn = sin(th);
    Mat m = { cs, -sn, sn, cs, 0, 0 };
    return m;
}

/* skewFromAxis(ax, angle) как в lottie-web: R_std(−angle) × shear(x += tan(ax)·y) × R_std(angle);
 * angle=ax повёрнут в mat_rot/вызывается как skewFromAxis(-sk, sa). */
static Mat mat_skew(double ax_deg, double angle_deg) {
    double ax = ax_deg * 0.017453292519943295;
    Mat f1 = mat_rot(-angle_deg);
    Mat f2 = mat_id();
    f2.c = tan(ax);
    Mat f3 = mat_rot(angle_deg);
    return mat_mul(f3, mat_mul(f2, f1));
}

static int mat_inv(const Mat *m, Mat *o) {
    double det = m->a * m->d - m->c * m->b;
    if (fabs(det) < 1e-12) return 0;
    o->a = m->d / det;
    o->b = -m->b / det;
    o->c = -m->c / det;
    o->d = m->a / det;
    o->e = -(m->d * m->e - m->c * m->f) / det;
    o->f = (m->b * m->e - m->a * m->f) / det;
    return 1;
}

static void mat_xy(const Mat *m, double x, double y, double *ox, double *oy) {
    *ox = m->a * x + m->c * y + m->e;
    *oy = m->b * x + m->d * y + m->f;
}

/* ============================ easing ============================ */
/* Кубическая кривая Безье единичного интервала (как CSS cubic-bezier). */
static double bez_ax(double p1, double p2, double t) {
    double u = 1 - t;
    return 3 * u * u * t * p1 + 3 * u * t * t * p2 + t * t * t;
}

static double bez_solve(double p1, double p2, double x) {
    double lo = 0, hi = 1, t = x;
    if (x <= 0) return 0;
    if (x >= 1) return 1;
    for (int i = 0; i < 26; i++) {
        double xv = bez_ax(p1, p2, t);
        if (fabs(xv - x) < 1e-7) break;
        if (xv < x) lo = t; else hi = t;
        t = (lo + hi) * 0.5;
    }
    return t;
}

static double ease_cb(double ox, double oy, double ix, double iy, double u) {
    double tt;
    if (u <= 0) return 0;
    if (u >= 1) return 1;
    if (ox == oy && ix == iy) return u;          /* линейное */
    tt = bez_solve(ox, ix, u);
    return bez_ax(oy, iy, tt);
}

/* ============================ пути ============================ */
typedef struct {
    int n;                                       /* вершин */
    int c;                                       /* замкнут */
    double *v, *i, *o;                           /* по n точек: x,y подряд; i/o — абсолютные */
} LPath;

static void path_clear(LPath *p) {
    free(p->v); free(p->i); free(p->o);
    p->v = p->i = p->o = NULL;
    p->n = 0; p->c = 0;
}

static LPath *path_alloc(int n, int c) {
    LPath *p = (LPath *)calloc(1, sizeof *p);
    if (!p) return NULL;
    p->n = n; p->c = c;
    p->v = (double *)calloc((size_t)n * 2, sizeof(double));
    p->i = (double *)calloc((size_t)n * 2, sizeof(double));
    p->o = (double *)calloc((size_t)n * 2, sizeof(double));
    if (!p->v || !p->i || !p->o) { path_clear(p); free(p); return NULL; }
    return p;
}

/* ===================== плоские пути (после фла́ттенинга) ===================== */
typedef struct {
    double *xy;                                  /* n точек: x,y подряд (локальные координаты формы) */
    int n;
    int closed;
} FPath;

typedef struct { FPath *p; int n, cap; } FSet;

static void fpath_clear(FPath *p) {
    free(p->xy);
    p->xy = NULL; p->n = 0; p->closed = 0;
}

static void fset_free(FSet *s) {
    for (int k = 0; k < s->n; k++) fpath_clear(&s->p[k]);
    free(s->p);
    s->p = NULL; s->n = 0; s->cap = 0;
}

static FPath *fset_add(FSet *s) {
    if (s->n >= s->cap) {
        int nc = s->cap ? s->cap * 2 : 4;
        FPath *np = (FPath *)realloc(s->p, (size_t)nc * sizeof *np);
        if (!np) return NULL;
        s->p = np; s->cap = nc;
    }
    FPath *p = &s->p[s->n++];
    memset(p, 0, sizeof *p);
    return p;
}

/* фла́ттенинг bezier-подпути в полигон: 24 сэмпла на сегмент (с запасом по качеству) */
#define FLAT_SEG 24

static int fpath_push_pt(FPath *p, int *cap, double x, double y) {
    if (p->n >= *cap) {
        int nc = *cap ? *cap * 2 : 16;
        double *nx = (double *)realloc(p->xy, (size_t)nc * 2 * sizeof(double));
        if (!nx) return 0;
        p->xy = nx; *cap = nc;
    }
    p->xy[p->n * 2] = x;
    p->xy[p->n * 2 + 1] = y;
    p->n++;
    return 1;
}

/* один LPath → FSet (сегменты cubic по v/o/i, замыкание c) */
static int flatten_path(const LPath *lp, FSet *out) {
    if (!lp || lp->n <= 0) return 1;
    FPath *fp = fset_add(out);
    if (!fp) return 0;
    int cap = 0;
    for (int k = 0; k < lp->n; k++) {
        double x0 = lp->v[k * 2], y0 = lp->v[k * 2 + 1];
        if (k == 0) {
            if (!fpath_push_pt(fp, &cap, x0, y0)) return 0;
        }
        int nk = (k + 1) % lp->n;
        if (nk == 0 && !lp->c) break;              /* незамкнутый: последний сегмент — точка */
        double x1 = lp->v[nk * 2], y1 = lp->v[nk * 2 + 1];
        double c1x = lp->o[k * 2], c1y = lp->o[k * 2 + 1];
        double c2x = lp->i[nk * 2], c2y = lp->i[nk * 2 + 1];
        /* прямой сегмент — одна точка (i/o на прямой не проверяем: экономия) */
        if (c1x == x0 && c1y == y0 && c2x == x1 && c2y == y1) {
            if (!fpath_push_pt(fp, &cap, x1, y1)) return 0;
            continue;
        }
        /* число сэмплов по длине сегмента: короткие кривые не дробим на 24 точки
         * (у официальных стикеров тысячи почти прямых кусочков — это главная цена обводки) */
        double pl = hypot(c1x - x0, c1y - y0) + hypot(c2x - c1x, c2y - c1y) + hypot(x1 - c2x, y1 - c2y);
        int ns = (int)(pl / 2.0) + 1;
        if (ns < 3) ns = 3;
        if (ns > FLAT_SEG) ns = FLAT_SEG;
        for (int s = 1; s <= ns; s++) {
            double t = (double)s / ns, u = 1 - t;
            double w0 = u * u * u, w1 = 3 * u * u * t, w2 = 3 * u * t * t, w3 = t * t * t;
            double x = w0 * x0 + w1 * c1x + w2 * c2x + w3 * x1;
            double y = w0 * y0 + w1 * c1y + w2 * c2y + w3 * y1;
            if (!fpath_push_pt(fp, &cap, x, y)) return 0;
        }
    }
    fp->closed = lp->c;
    if (fp->n < 2) { fpath_clear(fp); out->n--; }   /* вырожденный */
    return 1;
}

/* ============================ свойства ============================ */
typedef struct {
    double t;
    int h;                                        /* hold */
    int dim;
    int has_s, has_e;
    double s[4], e[4];
    double ox, oy, ix, iy;                        /* easing: скаляр */
    double *oxx, *oyy, *ixx, *iyy;                /* или по компоненте (длина dim) */
    int spatial;                                  /* есть to/ti */
    double tox, toy, tix, tiy;
    LPath sp, ep;                                 /* ключевые пути (shape keyframes) */
    int has_sp, has_ep;
} LKF;

typedef struct {
    int a;                                        /* 0 — статика, 1 — keyframes */
    int dim;                                      /* 1..4; 0 — путь */
    double s[4];                                  /* статическое значение */
    LPath p0;                                     /* статический путь */
    int has_p0;
    int nk;
    LKF *kf;
} LProp;

static void prop_def(LProp *p, int dim, double v0, double v1, double v2, double v3) {
    memset(p, 0, sizeof *p);
    p->dim = dim;
    p->s[0] = v0; p->s[1] = v1; p->s[2] = v2; p->s[3] = v3;
}

static void kf_clear(LKF *k) {
    free(k->oxx); free(k->oyy); free(k->ixx); free(k->iyy);
    k->oxx = k->oyy = k->ixx = k->iyy = NULL;
    path_clear(&k->sp); path_clear(&k->ep);
}

static void prop_clear(LProp *p) {
    for (int j = 0; j < p->nk; j++) kf_clear(&p->kf[j]);
    free(p->kf);
    p->kf = NULL; p->nk = 0;
    path_clear(&p->p0);
    p->has_p0 = 0;
}

/* пространственная кривая: P0=s, P1=s+to, P2=end+ti, P3=end; perc — по длине дуги */
static void spatial_eval(const LKF *k0, const double *end, double perc, double *out, int dim) {
    enum { NS = 48 };
    double px[NS + 1], py[NS + 1], cum[NS + 1];
    double p0x = k0->s[0], p0y = k0->s[1];
    double p3x = end[0], p3y = end[1];
    double p1x = p0x + k0->tox, p1y = p0y + k0->toy;
    double p2x = p3x + k0->tix, p2y = p3y + k0->tiy;
    double total = 0, target;
    int i;
    for (i = 0; i <= NS; i++) {
        double u = (double)i / NS, v = 1 - u;
        double w0 = v * v * v, w1 = 3 * v * v * u, w2 = 3 * v * u * u, w3 = u * u * u;
        px[i] = w0 * p0x + w1 * p1x + w2 * p2x + w3 * p3x;
        py[i] = w0 * p0y + w1 * p1y + w2 * p2y + w3 * p3y;
        cum[i] = total;
        if (i > 0) total += hypot(px[i] - px[i - 1], py[i] - py[i - 1]);
    }
    if (total < 1e-9) {
        out[0] = p0x + (p3x - p0x) * perc;
        out[1] = p0y + (p3y - p0y) * perc;
    } else {
        target = perc * total;
        for (i = 1; i <= NS; i++) {
            if (target <= cum[i] || i == NS) {
                double seg = cum[i] - cum[i - 1];
                double lu = seg > 1e-12 ? (target - cum[i - 1]) / seg : 1;
                if (lu < 0) lu = 0;
                if (lu > 1) lu = 1;
                out[0] = px[i - 1] + (px[i] - px[i - 1]) * lu;
                out[1] = py[i - 1] + (py[i] - py[i - 1]) * lu;
                break;
            }
        }
    }
    for (i = 2; i < dim; i++) out[i] = k0->s[i] + (end[i] - k0->s[i]) * perc;
}

/* Коллинеарность как в lottie-web (bez.pointOnLine2D): det треугольника ≈ 0. */
static int pt_on_line2d(double x1, double y1, double x2, double y2, double x3, double y3) {
    double det = x1 * y2 + y1 * x3 + x2 * y3 - x3 * y2 - y3 * x1 - x2 * y1;
    return det > -0.001 && det < 0.001;
}

/* lottie-web (KeyframedMultidimensionalProperty) обнуляет to/ti, если пространственная
 * кривая вырождена в отрезок: тогда значение идёт по прямой, а easing — обычный. Без этого
 * дуга с нулевыми касательными давала неверную скорость (уши Clyde на кадрах 78–90). */
static int kf_spatial_flat(const LKF *k0, const LKF *k1) {
    if (!k0->spatial || !k1->has_s) return 0;
    if (k0->dim < 2) return 1;
    if (k0->dim > 2 && (k0->s[2] != 0 || k1->s[2] != 0)) return 0;   /* настоящий 3D-путь */
    double sx = k0->s[0], sy = k0->s[1], ex = k1->s[0], ey = k1->s[1];
    if (sx == ex && sy == ey)
        return k0->tox == 0 && k0->toy == 0 && k0->tix == 0 && k0->tiy == 0;
    return pt_on_line2d(sx, sy, ex, ey, sx + k0->tox, sy + k0->toy) &&
           pt_on_line2d(sx, sy, ex, ey, ex + k0->tix, ey + k0->tiy);
}

/* значение свойства в момент t (кадры компа) */
static void prop_val(const LProp *pr, double t, double *out) {
    int d, dim = pr->dim;
    if (dim < 1) dim = 1;
    if (dim > 4) dim = 4;
    if (!pr->a || pr->nk <= 0) {
        for (d = 0; d < dim; d++) out[d] = pr->s[d];
        return;
    }
    const LKF *kf = pr->kf;
    int nk = pr->nk;
    if (t <= kf[0].t) {
        for (d = 0; d < dim; d++) out[d] = kf[0].s[d];
        return;
    }
    if (t >= kf[nk - 1].t) {
        for (d = 0; d < dim; d++) out[d] = kf[nk - 1].s[d];
        return;
    }
    int i = 0;
    while (i < nk - 2 && kf[i + 1].t <= t) i++;
    const LKF *k0 = &kf[i], *k1 = &kf[i + 1];
    double span = k1->t - k0->t;
    double u = span > 0 ? (t - k0->t) / span : 0;
    if (k0->h) {
        for (d = 0; d < dim; d++) out[d] = k0->s[d];
        return;
    }
    if (k0->spatial && dim >= 2) {
        double end[4];
        /* у spatial easing компонент 0 (buildBezierData использует ease(u)) */
        double ox = k0->oxx ? k0->oxx[0] : k0->ox;
        double oy = k0->oyy ? k0->oyy[0] : k0->oy;
        double ix = k0->ixx ? k0->ixx[0] : k0->ix;
        double iy = k0->iyy ? k0->iyy[0] : k0->iy;
        double perc = ease_cb(ox, oy, ix, iy, u);
        for (d = 0; d < dim; d++) end[d] = (k1->has_s || !k0->has_e) ? k1->s[d] : k0->e[d];
        spatial_eval(k0, end, perc, out, dim);
        return;
    }
    for (d = 0; d < dim; d++) {
        double ox = k0->oxx ? k0->oxx[d] : k0->ox;
        double oy = k0->oyy ? k0->oyy[d] : k0->oy;
        double ix = k0->ixx ? k0->ixx[d] : k0->ix;
        double iy = k0->iyy ? k0->iyy[d] : k0->iy;
        double perc = ease_cb(ox, oy, ix, iy, u);
        double sv = k0->s[d];
        double ev = (k1->has_s || !k0->has_e) ? k1->s[d] : k0->e[d];
        out[d] = sv + (ev - sv) * perc;
    }
}

/* ============================ элементы ============================ */
enum { E_GR = 1, E_SH, E_FL, E_ST, E_TM, E_MM, E_TR, E_EL, E_RC, E_SR, E_GF };

typedef struct LElem {
    int ty;
    struct LElem *items;                         /* gr: дети */
    int nitems;
    /* tr */
    LProp g_p, g_a, g_s, g_r, g_o, g_sk, g_sa;
    /* sh */
    LProp ks;
    int sh_hd;
    /* el / rc: параметрические фигуры */
    LProp s_p, s_sz, s_r;
    int s_dir;
    /* sr: звезда/многоугольник */
    LProp sr_pt, sr_ir, sr_is, sr_or, sr_os;
    int sr_sy;
    FSet frame;                                  /* пути на текущий кадр (после trim) */
    struct LElem **tms; int ntms, tms_cap;       /* открытые trim на момент встречи */    /* fl */
    LProp fl_c, fl_o;
    int fl_rule, fl_hd;
    /* st */
    LProp st_c, st_o, st_w;
    int st_lc, st_lj;
    double st_ml;
    int st_hd;
    /* tm */
    LProp tm_s, tm_e, tm_o;
    int tm_m;
    /* mm */
    int mm_mode;
    /* gf: градиентная заливка */
    LProp gr_s, gr_e, gr_o;
    int gr_type;                                 /* 1 линейный, 2 радиальный */
    struct GKf *gr_kf;
    int gr_nkf;
} LElem;

/* Точка градиента и ключевой кадр его точек (p 0..1, цвет RGBA 0..1). */
typedef struct { double p, c[4]; } GStop;
typedef struct GKf { double t; int n; GStop *s; } GKf;

typedef struct { LElem *shape; LElem **push; int npush; } LBind;

typedef struct {
    LElem *el;                                   /* fl/st */
    LElem **pre; int npre;                       /* цепочка tr на момент создания стиля */
    LElem **trans; int ntrans, trans_cap;        /* tr, добавленные после создания (push) */
    LBind *binds; int nbinds, capbinds;
} LStyle;

/* ============================ слои / компы ============================ */
typedef struct LComp {
    double ip, op, fr, w, h;
    struct LLayer *layers;
    int nlayers;
    char id[64];
} LComp;

/* Маска слоя (masksProperties): путь в координатах слоя, режим, инверсия и прозрачность. */
enum { MK_NONE, MK_ADD, MK_SUB, MK_INT, MK_DIFF };
typedef struct { LProp pt, o; int mode, inv; } LMask;

typedef struct LLayer {
    int ty;                                      /* 0 precomp, 3 null, 4 shape */
    int ind, parent;                             /* parent — ind слоя или -1 */
    double ip, op, st;
    int hd;
    int tt, td;                                  /* track matte: режим у слоя и признак «это матка» */
    LMask *masks; int nmasks;                    /* masksProperties */
    LElem xf;                                    /* трансформ слоя (поля tr) */
    char ref[96];                                /* precomp: refId */
    double lw, lh;                               /* precomp: w/h (прямоугольник клипа) */
    LComp *asset;
    LStyle *styles; int nstyles;
    LElem *items; int nitems;                    /* дерево форм (владение; стили ссылаются) */
    struct LLayer **hier; int nhier, hier_cap;   /* цепочка parent'ов: [0] = родитель */
    Mat wm;                                      /* матрица мира на текущий кадр */
} LLayer;

typedef struct { LComp root; LComp *assets; int nassets; } LScene;

/* ============================ разбор JSON ============================ */
static const cJSON *jo(const cJSON *o, const char *k) {
    return o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
}

static double jd(const cJSON *o, const char *k, double def) {
    const cJSON *v = jo(o, k);
    return cJSON_IsNumber(v) ? v->valuedouble : def;
}

static int ji(const cJSON *o, const char *k, int def) {
    const cJSON *v = jo(o, k);
    if (cJSON_IsNumber(v)) return (int)v->valuedouble;
    if (cJSON_IsBool(v)) return cJSON_IsTrue(v) ? 1 : 0;
    return def;
}

/* path: {c, v, i, o} */
static int gstops_parse(GKf **out, int *outn, const cJSON *g) {
    const cJSON *k = jo(g, "k");
    int npts = jo(g, "p") && cJSON_IsNumber(jo(g, "p")) ? jo(g, "p")->valueint : 0;
    if (!k) return 1;
    if (cJSON_IsObject(k)) k = jo(k, "k");
    if (!cJSON_IsArray(k)) return 1;
    int n = cJSON_GetArraySize(k);
    if (n <= 0) return 1;
    bool kf = cJSON_IsObject(cJSON_GetArrayItem(k, 0)) && jo(cJSON_GetArrayItem(k, 0), "s");
    int nk = kf ? n : 1;
    GKf *kfs = (GKf *)calloc((size_t)nk, sizeof *kfs);
    if (!kfs) return 0;
    for (int i = 0; i < nk; i++) {
        const cJSON *it = kf ? cJSON_GetArrayItem(k, i) : NULL;
        const cJSON *arr = kf ? jo(it, "s") : k;
        if (kf && cJSON_IsArray(arr) && cJSON_GetArraySize(arr) > 0 && cJSON_IsArray(cJSON_GetArrayItem(arr, 0)))
            arr = cJSON_GetArrayItem(arr, 0);
        if (!cJSON_IsArray(arr)) continue;
        int m = cJSON_GetArraySize(arr);
        kfs[i].t = kf && cJSON_IsNumber(jo(it, "t")) ? jo(it, "t")->valuedouble : 0;
        if (m > 0 && cJSON_IsObject(cJSON_GetArrayItem(arr, 0))) {   /* [{p,c:[r,g,b,a]}, ...] */
            kfs[i].n = m;
            kfs[i].s = (GStop *)calloc((size_t)m, sizeof(GStop));
            if (!kfs[i].s) continue;
            for (int q = 0; q < m; q++) {
                const cJSON *st = cJSON_GetArrayItem(arr, q);
                const cJSON *pp = jo(st, "p"), *cc = jo(st, "color");
                if (!cc) cc = jo(st, "c");
                kfs[i].s[q].p = cJSON_IsNumber(pp) ? pp->valuedouble : 0;
                for (int z = 0; z < 4; z++) {
                    const cJSON *cv = cJSON_IsArray(cc) ? cJSON_GetArrayItem(cc, z) : NULL;
                    kfs[i].s[q].c[z] = cJSON_IsNumber(cv) ? cv->valuedouble : (z == 3 ? 1 : 0);
                }
            }
        } else {                                                    /* плоский поток чисел: [p,r,g,b(,a)] * точек */
            int np = npts > 0 ? npts : 2;
            int stride = np > 0 && m >= np * 5 ? 5 : 4;
            if (m < np * 4) { np = m / 4; stride = 4; }
            if (np < 1) continue;
            kfs[i].n = np;
            kfs[i].s = (GStop *)calloc((size_t)np, sizeof(GStop));
            if (!kfs[i].s) continue;
            for (int q = 0; q < np; q++) {
                const cJSON *v0 = cJSON_GetArrayItem(arr, q * stride);
                kfs[i].s[q].p = cJSON_IsNumber(v0) ? v0->valuedouble : 0;
                for (int z = 0; z < 4; z++) {
                    const cJSON *cv = cJSON_GetArrayItem(arr, q * stride + 1 + z);
                    kfs[i].s[q].c[z] = cJSON_IsNumber(cv) ? cv->valuedouble : (z == 3 ? 1 : 0);
                }
            }
        }
    }
    *out = kfs;
    *outn = nk;
    return 1;
}
static int path_parse(LPath *out, const cJSON *o) {
    const cJSON *vv, *ii, *oo;
    int n, k;
    if (!cJSON_IsObject(o)) return 0;
    vv = jo(o, "v");
    if (!cJSON_IsArray(vv)) return 0;
    n = cJSON_GetArraySize(vv);
    if (n < 0) return 0;
    if (n > MAX_PTS) n = MAX_PTS;
    if (n == 0) return 1;                        /* пустой путь */
    {
        LPath *p = path_alloc(n, 0);
        if (!p) return 0;
        const cJSON *cc = jo(o, "c");
        p->c = cJSON_IsTrue(cc) || (cJSON_IsNumber(cc) && cc->valueint != 0) ? 1 : 0;
        ii = jo(o, "i"); oo = jo(o, "o");
        for (k = 0; k < n; k++) {
            const cJSON *pv = cJSON_GetArrayItem(vv, k);
            if (cJSON_IsArray(pv) && cJSON_GetArraySize(pv) >= 2) {
                p->v[k * 2] = cJSON_GetArrayItem(pv, 0)->valuedouble;
                p->v[k * 2 + 1] = cJSON_GetArrayItem(pv, 1)->valuedouble;
            }
            if (cJSON_IsArray(ii) && k < cJSON_GetArraySize(ii)) {
                const cJSON *pi = cJSON_GetArrayItem(ii, k);
                if (cJSON_IsArray(pi) && cJSON_GetArraySize(pi) >= 2) {
                    /* i/o в JSON относительные → абсолютные (DataManager.convertPathsToAbsoluteValues) */
                    p->i[k * 2] = cJSON_GetArrayItem(pi, 0)->valuedouble + p->v[k * 2];
                    p->i[k * 2 + 1] = cJSON_GetArrayItem(pi, 1)->valuedouble + p->v[k * 2 + 1];
                }
            }
            if (cJSON_IsArray(oo) && k < cJSON_GetArraySize(oo)) {
                const cJSON *po = cJSON_GetArrayItem(oo, k);
                if (cJSON_IsArray(po) && cJSON_GetArraySize(po) >= 2) {
                    p->o[k * 2] = cJSON_GetArrayItem(po, 0)->valuedouble + p->v[k * 2];
                    p->o[k * 2 + 1] = cJSON_GetArrayItem(po, 1)->valuedouble + p->v[k * 2 + 1];
                }
            }
        }
        path_clear(out);
        *out = *p;                               /* перенос владения */
        memset(p, 0, sizeof *p);
        free(p);
        return 1;
    }
}

/* easing x/y: число или список по компонентам */
static int ease_parse(double **arr, double *scalar, const cJSON *o, int dim) {
    *arr = NULL;
    if (!o) return 1;
    if (cJSON_IsNumber(o)) { *scalar = o->valuedouble; return 1; }
    if (cJSON_IsArray(o) && cJSON_GetArraySize(o) > 0) {
        int n = cJSON_GetArraySize(o);
        double *a = (double *)calloc((size_t)dim, sizeof(double));
        if (!a) return 0;
        for (int d = 0; d < dim; d++) {
            const cJSON *it = cJSON_GetArrayItem(o, d < n ? d : 0);
            a[d] = cJSON_IsNumber(it) ? it->valuedouble : 0;
        }
        *arr = a;
        return 1;
    }
    return 1;
}

/* свойство {a, k}: статика или keyframes; mult применяется к значениям */
static void prop_parse(LProp *pr, const cJSON *o, double mult) {
    const cJSON *kk, *aa;
    int anim, n, idx;
    if (!o || !cJSON_IsObject(o)) return;
    aa = jo(o, "a");
    anim = aa ? (int)aa->valuedouble : 0;
    kk = jo(o, "k");
    if (!kk) return;
    if (!anim) {
        if (cJSON_IsNumber(kk)) {
            prop_def(pr, 1, kk->valuedouble * mult, 0, 0, 0);
        } else if (cJSON_IsArray(kk)) {
            n = cJSON_GetArraySize(kk);
            if (n < 1) return;
            if (n > 4) n = 4;
            prop_def(pr, n, 0, 0, 0, 0);
            for (int d = 0; d < n; d++) {
                const cJSON *it = cJSON_GetArrayItem(kk, d);
                pr->s[d] = cJSON_IsNumber(it) ? it->valuedouble * mult : 0;
            }
        }
        return;
    }
    if (!cJSON_IsArray(kk)) return;
    n = cJSON_GetArraySize(kk);
    if (n < 1) return;
    if (n > MAX_KF) n = MAX_KF;
    LKF *kf = (LKF *)calloc((size_t)n, sizeof *kf);
    if (!kf) return;
    int got = 0;
    for (idx = 0; idx < n; idx++) {
        const cJSON *fo = cJSON_GetArrayItem(kk, idx);
        const cJSON *sv, *ev, *hv, *iv, *ov, *tov, *tiv;
        int dim;
        if (!cJSON_IsObject(fo)) continue;
        sv = jo(fo, "s");
        if (!cJSON_IsArray(sv) && !cJSON_IsNumber(sv)) continue;
        if (cJSON_IsNumber(sv)) {
            dim = 1;
            kf[got].s[0] = sv->valuedouble * mult;
            kf[got].has_s = 1;
        } else {
            dim = cJSON_GetArraySize(sv);
            if (dim < 1) continue;
            if (dim > 4) dim = 4;
            for (int d = 0; d < dim; d++) {
                const cJSON *it = cJSON_GetArrayItem(sv, d);
                kf[got].s[d] = cJSON_IsNumber(it) ? it->valuedouble * mult : 0;
            }
            kf[got].has_s = 1;
        }
        kf[got].dim = dim;
        ev = jo(fo, "e");
        if (cJSON_IsNumber(ev)) {
            kf[got].e[0] = ev->valuedouble * mult; kf[got].has_e = 1;
        } else if (cJSON_IsArray(ev)) {
            int ed = cJSON_GetArraySize(ev);
            if (ed > 4) ed = 4;
            for (int d = 0; d < ed; d++) {
                const cJSON *it = cJSON_GetArrayItem(ev, d);
                kf[got].e[d] = cJSON_IsNumber(it) ? it->valuedouble * mult : 0;
            }
            kf[got].has_e = 1;
        }
        kf[got].t = jd(fo, "t", 0);
        hv = jo(fo, "h");
        kf[got].h = hv ? (int)hv->valuedouble : 0;
        iv = jo(fo, "i"); ov = jo(fo, "o");
        {
            const cJSON *ixo = iv ? jo(iv, "x") : NULL;
            const cJSON *iyo = iv ? jo(iv, "y") : NULL;
            const cJSON *oxo = ov ? jo(ov, "x") : NULL;
            const cJSON *oyo = ov ? jo(ov, "y") : NULL;
            if (!ease_parse(&kf[got].ixx, &kf[got].ix, ixo, dim)) goto fail;
            if (!ease_parse(&kf[got].iyy, &kf[got].iy, iyo, dim)) goto fail;
            if (!ease_parse(&kf[got].oxx, &kf[got].ox, oxo, dim)) goto fail;
            if (!ease_parse(&kf[got].oyy, &kf[got].oy, oyo, dim)) goto fail;
        }
        tov = jo(fo, "to"); tiv = jo(fo, "ti");
        if (cJSON_IsArray(tov) && cJSON_GetArraySize(tov) >= 2 &&
            cJSON_IsArray(tiv) && cJSON_GetArraySize(tiv) >= 2) {
            kf[got].spatial = 1;
            kf[got].tox = cJSON_GetArrayItem(tov, 0)->valuedouble * mult;
            kf[got].toy = cJSON_GetArrayItem(tov, 1)->valuedouble * mult;
            kf[got].tix = cJSON_GetArrayItem(tiv, 0)->valuedouble * mult;
            kf[got].tiy = cJSON_GetArrayItem(tiv, 1)->valuedouble * mult;
        }
        got++;
        continue;
    fail:
        for (int j2 = 0; j2 <= idx; j2++) kf_clear(&kf[j2]);
        free(kf);
        return;
    }
    if (got == 0) { free(kf); return; }
    for (int i2 = 0; i2 + 1 < got; i2++)
        if (kf_spatial_flat(&kf[i2], &kf[i2 + 1])) kf[i2].spatial = 0;
    pr->a = 1;
    pr->dim = kf[0].dim;
    pr->kf = kf;
    pr->nk = got;
}

/* свойство-путь {a, k} у sh.ks */
static void path_prop_parse(LProp *pr, const cJSON *o) {
    const cJSON *kk, *aa;
    int anim, n, idx, got = 0;
    LKF *kf;
    if (!o || !cJSON_IsObject(o)) return;
    aa = jo(o, "a");
    anim = aa ? (int)aa->valuedouble : 0;
    kk = jo(o, "k");
    if (!kk) return;
    if (!anim) {
        if (path_parse(&pr->p0, kk)) pr->has_p0 = 1;
        return;
    }
    if (!cJSON_IsArray(kk)) return;
    n = cJSON_GetArraySize(kk);
    if (n < 1) return;
    if (n > MAX_KF) n = MAX_KF;
    kf = (LKF *)calloc((size_t)n, sizeof *kf);
    if (!kf) return;
    for (idx = 0; idx < n; idx++) {
        const cJSON *fo = cJSON_GetArrayItem(kk, idx);
        const cJSON *sv, *ev, *hv;
        if (!cJSON_IsObject(fo)) continue;
        sv = jo(fo, "s");
        if (!cJSON_IsArray(sv) || cJSON_GetArraySize(sv) < 1) continue;
        if (!path_parse(&kf[got].sp, cJSON_GetArrayItem(sv, 0))) continue;
        kf[got].has_sp = 1;
        ev = jo(fo, "e");
        if (cJSON_IsArray(ev) && cJSON_GetArraySize(ev) > 0) {
            if (path_parse(&kf[got].ep, cJSON_GetArrayItem(ev, 0))) kf[got].has_ep = 1;
        }
        kf[got].t = jd(fo, "t", 0);
        hv = jo(fo, "h");
        kf[got].h = hv ? (int)hv->valuedouble : 0;
        {
            const cJSON *iv = jo(fo, "i"), *ov = jo(fo, "o");
            const cJSON *ixo = iv ? jo(iv, "x") : NULL, *iyo = iv ? jo(iv, "y") : NULL;
            const cJSON *oxo = ov ? jo(ov, "x") : NULL, *oyo = ov ? jo(ov, "y") : NULL;
            ease_parse(&kf[got].ixx, &kf[got].ix, ixo, 1);
            ease_parse(&kf[got].iyy, &kf[got].iy, iyo, 1);
            ease_parse(&kf[got].oxx, &kf[got].ox, oxo, 1);
            ease_parse(&kf[got].oyy, &kf[got].oy, oyo, 1);
        }
        got++;
    }
    if (got == 0) { free(kf); return; }
    pr->a = 1;
    pr->dim = 0;
    pr->kf = kf;
    pr->nk = got;
}

static LElem *elems_parse(const cJSON *arr, int *out_n);

static void elem_defaults(LElem *e) {
    memset(e, 0, sizeof *e);
    prop_def(&e->g_p, 2, 0, 0, 0, 0);
    prop_def(&e->g_a, 2, 0, 0, 0, 0);
    prop_def(&e->g_s, 2, 1, 1, 0, 0);
    prop_def(&e->g_r, 1, 0, 0, 0, 0);
    prop_def(&e->g_o, 1, 1, 0, 0, 0);
    prop_def(&e->g_sk, 1, 0, 0, 0, 0);
    prop_def(&e->g_sa, 1, 0, 0, 0, 0);
    prop_def(&e->fl_c, 3, 0, 0, 0, 0);
    prop_def(&e->fl_o, 1, 1, 0, 0, 0);
    prop_def(&e->st_c, 3, 0, 0, 0, 0);
    prop_def(&e->st_o, 1, 1, 0, 0, 0);
    prop_def(&e->st_w, 1, 1, 0, 0, 0);
    e->st_lc = 2; e->st_lj = 2; e->st_ml = 10;
    e->fl_rule = 0;
    prop_def(&e->tm_s, 1, 0, 0, 0, 0);
    prop_def(&e->tm_e, 1, 1, 0, 0, 0);
    prop_def(&e->tm_o, 1, 0, 0, 0, 0);
    e->tm_m = 1;
    prop_def(&e->s_p, 2, 0, 0, 0, 0);
    prop_def(&e->s_sz, 2, 0, 0, 0, 0);
    prop_def(&e->s_r, 1, 0, 0, 0, 0);
    e->s_dir = 1;
    prop_def(&e->sr_pt, 1, 5, 0, 0, 0);
    prop_def(&e->sr_ir, 1, 50, 0, 0, 0);
    prop_def(&e->sr_is, 1, 0, 0, 0, 0);
    prop_def(&e->sr_or, 1, 100, 0, 0, 0);
    prop_def(&e->sr_os, 1, 0, 0, 0, 0);
    e->sr_sy = 1;
    prop_def(&e->gr_s, 2, 0, 0, 0, 0);
    prop_def(&e->gr_e, 2, 0, 0, 0, 0);
    prop_def(&e->gr_o, 1, 1, 0, 0, 0);
    e->gr_type = 1;
}

static int elem_parse_one(LElem *e, const cJSON *o) {
    const cJSON *ty, *it;
    if (!cJSON_IsObject(o)) return 0;
    ty = jo(o, "ty");
    if (!cJSON_IsString(ty)) return 0;
    elem_defaults(e);
    if (!strcmp(ty->valuestring, "gr")) {
        e->ty = E_GR;
        it = jo(o, "it");
        if (cJSON_IsArray(it)) {
            e->items = elems_parse(it, &e->nitems);
            if (cJSON_GetArraySize(it) > 0 && !e->items) return 0;
        }
    } else if (!strcmp(ty->valuestring, "sh")) {
        e->ty = E_SH;
        path_prop_parse(&e->ks, jo(o, "ks"));
        e->sh_hd = ji(o, "hd", 0);
    } else if (!strcmp(ty->valuestring, "el") || !strcmp(ty->valuestring, "rc")) {
        bool el = !strcmp(ty->valuestring, "el");
        e->ty = el ? E_EL : E_RC;
        prop_parse(&e->s_p, jo(o, "p"), 1);
        prop_parse(&e->s_sz, jo(o, "s"), 1);
        if (!el) prop_parse(&e->s_r, jo(o, "r"), 1);
        e->s_dir = ji(o, "d", 1);
        e->sh_hd = ji(o, "hd", 0);
    } else if (!strcmp(ty->valuestring, "sr")) {
        e->ty = E_SR;
        prop_parse(&e->s_p, jo(o, "p"), 1);
        prop_parse(&e->s_r, jo(o, "r"), 1);
        prop_parse(&e->sr_pt, jo(o, "pt"), 1);
        prop_parse(&e->sr_ir, jo(o, "ir"), 1);
        prop_parse(&e->sr_is, jo(o, "is"), 0.01);
        prop_parse(&e->sr_or, jo(o, "or"), 1);
        prop_parse(&e->sr_os, jo(o, "os"), 0.01);
        e->sr_sy = ji(o, "sy", 1);
        e->s_dir = ji(o, "d", 1);
        e->sh_hd = ji(o, "hd", 0);
    } else if (!strcmp(ty->valuestring, "gf")) {
        e->ty = E_GF;                            /* градиентная заливка */
        prop_parse(&e->gr_s, jo(o, "s"), 1);
        prop_parse(&e->gr_e, jo(o, "e"), 1);
        prop_parse(&e->gr_o, jo(o, "o"), 0.01);
        e->gr_type = ji(o, "t", 1);               /* 1 линейный, 2 радиальный */
        e->fl_rule = ji(o, "r", 1) == 2 ? 1 : 0;
        e->fl_hd = ji(o, "hd", 0);
        gstops_parse(&e->gr_kf, &e->gr_nkf, jo(o, "g"));
    } else if (!strcmp(ty->valuestring, "fl")) {
        e->ty = E_FL;
        prop_parse(&e->fl_c, jo(o, "c"), 255);   /* цвет 0..1 -> 0..255 */
        prop_parse(&e->fl_o, jo(o, "o"), 0.01);  /* 100 -> 1 */
        e->fl_rule = ji(o, "r", 1) == 2 ? 1 : 0; /* 2 -> even-odd */
        e->fl_hd = ji(o, "hd", 0);
    } else if (!strcmp(ty->valuestring, "st")) {
        e->ty = E_ST;
        prop_parse(&e->st_c, jo(o, "c"), 255);
        prop_parse(&e->st_o, jo(o, "o"), 0.01);
        prop_parse(&e->st_w, jo(o, "w"), 1);
        /* Lottie: 1 butt, 2 round, 3 square; растеризатор ждёт 0 butt, 1 square, 2 round */
    int lc = ji(o, "lc", 2);
    e->st_lc = lc == 1 ? 0 : lc == 3 ? 1 : 2;
        e->st_lj = ji(o, "lj", 2);               /* 1 miter, 2 round, 3 bevel */
        e->st_ml = jd(o, "ml", 10);
        e->st_hd = ji(o, "hd", 0);
    } else if (!strcmp(ty->valuestring, "tm")) {
        e->ty = E_TM;
        prop_parse(&e->tm_s, jo(o, "s"), 0.01);
        prop_parse(&e->tm_e, jo(o, "e"), 0.01);
        prop_parse(&e->tm_o, jo(o, "o"), 1);
        e->tm_m = ji(o, "m", 1);
    } else if (!strcmp(ty->valuestring, "mm")) {
        e->ty = E_MM;                            /* merge paths: объединение/вычитание/пересечение */
        e->mm_mode = ji(o, "mm", 1);
    } else if (!strcmp(ty->valuestring, "tr")) {
        e->ty = E_TR;
        prop_parse(&e->g_p, jo(o, "p"), 1);
        prop_parse(&e->g_a, jo(o, "a"), 1);
        prop_parse(&e->g_s, jo(o, "s"), 0.01);
        prop_parse(&e->g_r, jo(o, "r"), 1);      /* градусы */
        prop_parse(&e->g_o, jo(o, "o"), 0.01);
        prop_parse(&e->g_sk, jo(o, "sk"), 1);
        prop_parse(&e->g_sa, jo(o, "sa"), 1);
    } else {
        return 0;                               /* неподдерживаемый тип — пропускаем целиком */
    }
    return 1;
}

static void elems_free(LElem *arr, int n) {
    for (int k = 0; k < n; k++) {
        LElem *e = &arr[k];
        if (e->items) elems_free(e->items, e->nitems);
        free(e->tms);
        fset_free(&e->frame);
        prop_clear(&e->g_p); prop_clear(&e->g_a); prop_clear(&e->g_s);
        prop_clear(&e->g_r); prop_clear(&e->g_o); prop_clear(&e->g_sk);
        prop_clear(&e->g_sa);
        prop_clear(&e->ks);
        prop_clear(&e->fl_c); prop_clear(&e->fl_o);
        prop_clear(&e->st_c); prop_clear(&e->st_o); prop_clear(&e->st_w);
        prop_clear(&e->tm_s); prop_clear(&e->tm_e); prop_clear(&e->tm_o);
        prop_clear(&e->s_p); prop_clear(&e->s_sz); prop_clear(&e->s_r);
        prop_clear(&e->sr_pt); prop_clear(&e->sr_ir); prop_clear(&e->sr_is);
        prop_clear(&e->sr_or); prop_clear(&e->sr_os);
        prop_clear(&e->gr_s); prop_clear(&e->gr_e); prop_clear(&e->gr_o);
        for (int q = 0; q < e->gr_nkf; q++) free(e->gr_kf[q].s);
        free(e->gr_kf);
    }
    free(arr);
}

static LElem *elems_parse(const cJSON *arr, int *out_n) {
    int n = cJSON_GetArraySize(arr), cnt = 0;
    *out_n = 0;
    if (n <= 0) return NULL;
    if (n > MAX_ELEMS) n = MAX_ELEMS;
    LElem *out = (LElem *)calloc((size_t)n, sizeof *out);
    if (!out) return NULL;
    for (int k = 0; k < n; k++) {
        if (elem_parse_one(&out[cnt], cJSON_GetArrayItem(arr, k))) cnt++;
    }
    if (cnt == 0) { free(out); return NULL; }
    *out_n = cnt;
    return out;
}

/* ---------- сборка привязок «стиль ↔ пути» (обход как searchShapes) ---------- */
typedef struct {
    LStyle *styles; int nstyles, capstyles;
    int *open; int nopen, capopen;                /* индексы открытых стилей (!closed) */
    LElem **chain; int nchain, ccap;              /* ownTransforms (указатели на tr) */
    LElem **mods; int nmods, mcap;                /* стек открытых tm */
} Walk;

/* добавить элемент-указатель в массив указателей */
static int ptr_push(LElem ***arr, int *n, int *cap, LElem *v) {
    if (*n >= *cap) {
        int nc = *cap ? *cap * 2 : 8;
        LElem **na = (LElem **)realloc(*arr, (size_t)nc * sizeof *na);
        if (!na) return 0;
        *arr = na; *cap = nc;
    }
    (*arr)[(*n)++] = v;
    return 1;
}

static int int_push(int **arr, int *n, int *cap, int v) {
    if (*n >= *cap) {
        int nc = *cap ? *cap * 2 : 8;
        int *na = (int *)realloc(*arr, (size_t)nc * sizeof *na);
        if (!na) return 0;
        *arr = na; *cap = nc;
    }
    (*arr)[(*n)++] = v;
    return 1;
}

static int lptr_push(struct LLayer ***arr, int *n, int *cap, struct LLayer *v) {
    if (*n >= *cap) {
        int nc = *cap ? *cap * 2 : 8;
        struct LLayer **na = (struct LLayer **)realloc(*arr, (size_t)nc * sizeof *na);
        if (!na) return 0;
        *arr = na; *cap = nc;
    }
    (*arr)[(*n)++] = v;
    return 1;
}

static int style_push(LStyle **arr, int *n, int *cap, LStyle v) {
    if (*n >= *cap) {
        int nc = *cap ? *cap * 2 : 8;
        LStyle *na = (LStyle *)realloc(*arr, (size_t)nc * sizeof *na);
        if (!na) return 0;
        *arr = na; *cap = nc;
    }
    (*arr)[(*n)++] = v;
    return 1;
}

static int bind_push(LStyle *st, LBind b) {
    if (st->nbinds >= st->capbinds) {
        int nc = st->capbinds ? st->capbinds * 2 : 4;
        LBind *na = (LBind *)realloc(st->binds, (size_t)nc * sizeof *na);
        if (!na) return 0;
        st->binds = na; st->capbinds = nc;
    }
    st->binds[st->nbinds++] = b;
    return 1;
}

static LElem **chain_clone(LElem **src, int n) {
    if (n <= 0) return NULL;
    LElem **a = (LElem **)malloc((size_t)n * sizeof *a);
    if (a) memcpy(a, src, (size_t)n * sizeof *a);
    return a;
}

/* один вызов = один массив (items уровня); повторяет searchShapes:
 * обход с конца JSON; tr — в chain и во все открытые стили; sh — бинд ко всем
 * открытым стилям (копия trans на этот момент) и ко всем открытым tm;
 * конец уровня: pop chain/trans по числу tr, закрыть свои стили и tm. */
static void walk_items(Walk *W, LElem *items, int n) {
    int o0 = W->nopen, m0 = W->nmods, c0 = W->nchain;
    int ntr = 0;
    for (int k = n - 1; k >= 0 && !g_oom; k--) {
        LElem *e = &items[k];
        switch (e->ty) {
        case E_FL:
        case E_GF:
        case E_ST: {
            LStyle st;
            memset(&st, 0, sizeof st);
            st.el = e;
            st.pre = chain_clone(W->chain, W->nchain);
            if (W->nchain && !st.pre) { g_oom = 1; break; }
            st.npre = W->nchain;
            if (!style_push(&W->styles, &W->nstyles, &W->capstyles, st)) {
                free(st.pre); g_oom = 1; break;
            }
            int hd = (e->ty == E_FL || e->ty == E_GF) ? e->fl_hd : e->st_hd;
            if (!hd && !int_push(&W->open, &W->nopen, &W->capopen, W->nstyles - 1)) g_oom = 1;
            break;
        }
        case E_TR: {
            if (!ptr_push(&W->chain, &W->nchain, &W->ccap, e)) { g_oom = 1; break; }
            ntr++;
            for (int j = 0; j < W->nopen && !g_oom; j++) {
                LStyle *st = &W->styles[W->open[j]];
                if (!ptr_push(&st->trans, &st->ntrans, &st->trans_cap, e)) g_oom = 1;
            }
            break;
        }
        case E_GR:
            walk_items(W, e->items, e->nitems);
            break;
        case E_TM:
            if (!ptr_push(&W->mods, &W->nmods, &W->mcap, e)) g_oom = 1;
            break;
        case E_MM:
            break;                              /* merge paths: ни lottie-web, ни rlottie не применяют */
        case E_SH:
        case E_EL:
        case E_RC:
        case E_SR: {
            for (int j = 0; j < W->nopen && !g_oom; j++) {
                LStyle *st = &W->styles[W->open[j]];
                LBind b;
                memset(&b, 0, sizeof b);
                b.shape = e;
                b.push = chain_clone(st->trans, st->ntrans);
                if (st->ntrans && !b.push) { g_oom = 1; break; }
                b.npush = st->ntrans;
                if (!bind_push(st, b)) { free(b.push); g_oom = 1; }
            }
            if (g_oom) break;
            for (int j = 0; j < W->nmods && !g_oom; j++) {
                if (!ptr_push(&e->tms, &e->ntms, &e->tms_cap, W->mods[j])) g_oom = 1;
            }
            break;
        }
        default:
            break;
        }
    }
    /* конец уровня (removeTransformFromStyleList → closeStyles → ownModifiers) */
    for (int j = 0; j < ntr && W->nchain > c0; j++) W->nchain--;
    for (int j = 0; j < ntr; j++)
        for (int q = 0; q < W->nopen; q++) {
            LStyle *st = &W->styles[W->open[q]];
            if (st->ntrans > 0) st->ntrans--;
        }
    W->nopen = o0;                               /* закрыть стили уровня */
    W->nmods = m0;                               /* закрыть tm уровня */
}

/* ===================== оценка кадра: пути и trim ===================== */
/* интерполяция пути: точки v/i/o линейно по perc (hold → только a) */
static int interp_path(const LPath *a, const LPath *b, double perc, FSet *out) {
    if (!a || a->n <= 0) return 1;
    if (!b || b->n != a->n || perc <= 0) return flatten_path(a, out);
    if (perc >= 1) return flatten_path(b, out);
    LPath *m = path_alloc(a->n, a->c);
    if (!m) return 0;
    for (int k = 0; k < a->n * 2; k++) {
        m->v[k] = a->v[k] + (b->v[k] - a->v[k]) * perc;
        m->i[k] = a->i[k] + (b->i[k] - a->i[k]) * perc;
        m->o[k] = a->o[k] + (b->o[k] - a->o[k]) * perc;
    }
    int ok = flatten_path(m, out);
    path_clear(m); free(m);
    return ok;
}

/* значение path-свойства в момент t (кадр компа) → FSet */
static int path_prop_val(const LProp *pr, double t, FSet *out) {
    if (pr->dim != 0 || !pr->a || pr->nk <= 0) {
        if (pr->has_p0) return flatten_path(&pr->p0, out);
        return 1;
    }
    const LKF *kf = pr->kf;
    int nk = pr->nk;
    if (t <= kf[0].t) return flatten_path(&kf[0].sp, out);
    if (t >= kf[nk - 1].t) return flatten_path(&kf[nk - 1].sp, out);
    int i = 0;
    while (i < nk - 2 && kf[i + 1].t <= t) i++;
    const LKF *k0 = &kf[i], *k1 = &kf[i + 1];
    if (k0->h) return flatten_path(&k0->sp, out);
    double span = k1->t - k0->t;
    double u = span > 0 ? (t - k0->t) / span : 0;
    double ox = k0->oxx ? k0->oxx[0] : k0->ox;
    double oy = k0->oyy ? k0->oyy[0] : k0->oy;
    double ix = k0->ixx ? k0->ixx[0] : k0->ix;
    double iy = k0->iyy ? k0->iyy[0] : k0->iy;
    double perc = ease_cb(ox, oy, ix, iy, u);
    const LPath *b = (k1->has_sp || !k0->has_ep) ? &k1->sp : &k0->ep;
    return interp_path(&k0->sp, b, perc, out);
}

/* длина плоского подпути + кумулятивные отметки (для вырезки) */
static double fpath_len(const FPath *p, double *cum /* p->n */) {
    double acc = 0;
    int nseg = p->closed ? p->n : p->n - 1;
    if (cum) cum[0] = 0;
    for (int i = 0; i < nseg; i++) {
        int j = (i + 1) % p->n;
        double dx = p->xy[j * 2] - p->xy[i * 2], dy = p->xy[j * 2 + 1] - p->xy[i * 2 + 1];
        acc += hypot(dx, dy);
        if (cum && i + 1 < p->n) cum[i + 1] = acc;
    }
    return acc;
}

/* вырезать кусок [from,to] (длины вдоль подпути) из src в dst */
static int cut_piece(const FPath *src, double from, double to, FSet *dst) {
    if (src->n < 2 || to - from < 1e-9) return 1;
    FPath *fp = NULL;
    int cap = 0;
    double last = -1e30;
    int nseg = src->closed ? src->n : src->n - 1;
    double acc = 0;
    for (int i = 0; i < nseg; i++) {
        int j = (i + 1) % src->n;
        double x0 = src->xy[i * 2], y0 = src->xy[i * 2 + 1];
        double x1 = src->xy[j * 2], y1 = src->xy[j * 2 + 1];
        double sl = hypot(x1 - x0, y1 - y0);
        double s0 = acc, s1 = acc + sl;
        acc = s1;
        if (s1 < from - 1e-12) continue;
        if (s0 > to + 1e-12) break;
        if (!fp) { fp = fset_add(dst); if (!fp) return 0; }
        double cands[4];
        int nc = 0;
        if (from >= s0 - 1e-12 && from <= s1 + 1e-12) cands[nc++] = from;
        if (s0 > from + 1e-12 && s0 < to - 1e-12) cands[nc++] = s0;
        if (to >= s0 - 1e-12 && to <= s1 + 1e-12) cands[nc++] = to;
        if (s1 > from + 1e-12 && s1 < to - 1e-12) cands[nc++] = s1;
        for (int q = 0; q < nc; q++) {
            double pos = cands[q];
            if (pos <= last + 1e-9) continue;
            double u = sl > 1e-12 ? (pos - s0) / sl : 0;
            if (u < 0) u = 0;
            if (u > 1) u = 1;
            if (!fpath_push_pt(fp, &cap, x0 + (x1 - x0) * u, y0 + (y1 - y0) * u)) return 0;
            last = pos;
        }
    }
    if (fp && fp->n == 0) { fpath_clear(fp); dst->n--; }
    return 1;
}

/* trim одного подпути диапазоном [s,e] его собственной длины (с переносом через 1) */
static int trim_one(const FPath *p, double s, double e, FSet *out) {
    double T = fpath_len(p, NULL);
    if (T <= 1e-12) return 1;
    double ranges[2][2];
    int nr = 0;
    if (e <= 1) { ranges[0][0] = s * T; ranges[0][1] = e * T; nr = 1; }
    else if (s >= 1) { ranges[0][0] = (s - 1) * T; ranges[0][1] = (e - 1) * T; nr = 1; }
    else { ranges[0][0] = s * T; ranges[0][1] = T; ranges[1][0] = 0; ranges[1][1] = (e - 1) * T; nr = 2; }
    int ok = 1;
    for (int r = 0; r < nr && ok; r++) ok = cut_piece(p, ranges[r][0], ranges[r][1], out);
    return ok;
}

/* trim m=1: каждый шейп обрезается дробью [s,e] от СВОЕЙ суммарной длины */
static int trim_fset(FSet *fs, double s, double e, int mode) {
    if (fs->n == 0) return 1;
    if (e == s) { fset_free(fs); memset(fs, 0, sizeof *fs); return 1; }
    if ((e == 1 && s == 0) || (e == 0 && s == 1)) return 1;
    if (mode == 1) {                             /* Simultaneously: каждый подпуть отдельно */
        FSet out;
        memset(&out, 0, sizeof out);
        int ok = 1;
        for (int i = 0; i < fs->n && ok; i++) ok = trim_one(&fs->p[i], s, e, &out);
        if (!ok) { fset_free(&out); return 0; }
        fset_free(fs);
        *fs = out;
        return 1;
    }
    double *lens = (double *)calloc((size_t)fs->n, sizeof(double));
    if (!lens) return 0;
    double T = 0;
    for (int i = 0; i < fs->n; i++) { lens[i] = fpath_len(&fs->p[i], NULL); T += lens[i]; }
    if (T <= 1e-12) { free(lens); fset_free(fs); memset(fs, 0, sizeof *fs); return 1; }
    double ranges[2][2];
    int nr = 0;
    if (e <= 1) { ranges[0][0] = s * T; ranges[0][1] = e * T; nr = 1; }
    else if (s >= 1) { ranges[0][0] = (s - 1) * T; ranges[0][1] = (e - 1) * T; nr = 1; }
    else { ranges[0][0] = s * T; ranges[0][1] = T; ranges[1][0] = 0; ranges[1][1] = (e - 1) * T; nr = 2; }
    FSet out;
    memset(&out, 0, sizeof out);
    int ok = 1;
    int last_closed = fs->p[fs->n - 1].closed;
    int n1 = 0;
    for (int r = 0; r < nr && ok; r++) {
        double a = ranges[r][0], b = ranges[r][1];
        double off = 0;
        for (int i = 0; i < fs->n && ok; i++) {
            double len = lens[i];
            double lo = a - off, hi = b - off;
            if (lo < 0) lo = 0;
            if (hi > len) hi = len;
            if (hi > lo) ok = cut_piece(&fs->p[i], lo, hi, &out);
            off += len;
        }
        if (r == 0) n1 = out.n;
    }
    free(lens);
    if (!ok) { fset_free(&out); return 0; }
    /* wrap: как в TrimModifier — range2 дописывается в последний подпуть range1,
     * если последний подпуть исходника замкнут (склейка в общей точке) */
    if (nr == 2 && last_closed && n1 > 0 && out.n > n1) {
        FPath *dst = &out.p[n1 - 1];
        for (int i = n1; i < out.n; i++) {
            FPath *sp = &out.p[i];
            int need = dst->n + sp->n;
            double *nx = (double *)realloc(dst->xy, (size_t)need * 2 * sizeof(double));
            if (!nx) { ok = 0; break; }
            memcpy(nx + dst->n * 2, sp->xy, (size_t)sp->n * 2 * sizeof(double));
            dst->xy = nx;
            dst->n = need;
            free(sp->xy);
            sp->xy = NULL;
        }
        if (ok) out.n = n1;
    }
    if (!ok) { fset_free(&out); return 0; }
    fset_free(fs);
    *fs = out;
    return 1;
}

/* обратить направление пути (d=3 у фигур): вершины назад, in/out меняются местами */
static void lpath_reverse(LPath *lp) {
    for (int k = 0; k < lp->n / 2; k++) {
        int j = lp->n - 1 - k;
        for (int q = 0; q < 2; q++) {
            double tv = lp->v[k * 2 + q], ti = lp->i[k * 2 + q], to = lp->o[k * 2 + q];
            lp->v[k * 2 + q] = lp->v[j * 2 + q];
            lp->i[k * 2 + q] = lp->o[j * 2 + q];
            lp->o[k * 2 + q] = lp->i[j * 2 + q];
            lp->v[j * 2 + q] = tv;
            lp->i[j * 2 + q] = to;
            lp->o[j * 2 + q] = ti;
        }
    }
}

#define LP_KAPPA 0.5522847498307936

/* параметрическая фигура (эллипс/прямоугольник) на кадр → LPath (как rlottie addOval/addRoundRect) */
static LPath *prim_path(const LElem *sh, double frame) {
    double p[4] = { 0, 0, 0, 0 }, sz[4] = { 0, 0, 0, 0 }, rd[1] = { 0 };
    prop_val(&sh->s_p, frame, p);
    prop_val(&sh->s_sz, frame, sz);
    double cx = p[0], cy = p[1], hw = fabs(sz[0]) / 2, hh = fabs(sz[1]) / 2;
    LPath *lp;
    if (sh->ty == E_EL) {
        lp = path_alloc(4, 1);
        if (!lp) return NULL;
        double kx = hw * LP_KAPPA, ky = hh * LP_KAPPA;
        double vx[4] = { cx + hw, cx, cx - hw, cx };
        double vy[4] = { cy, cy + hh, cy, cy - hh };
        for (int k = 0; k < 4; k++) { lp->v[k * 2] = vx[k]; lp->v[k * 2 + 1] = vy[k]; }
        lp->i[0] = cx + hw; lp->i[1] = cy - ky; lp->o[0] = cx + hw; lp->o[1] = cy + ky;
        lp->i[2] = cx + kx; lp->i[3] = cy + hh; lp->o[2] = cx - kx; lp->o[3] = cy + hh;
        lp->i[4] = cx - hw; lp->i[5] = cy + ky; lp->o[4] = cx - hw; lp->o[5] = cy - ky;
        lp->i[6] = cx - kx; lp->i[7] = cy - hh; lp->o[6] = cx + kx; lp->o[7] = cy - hh;
    } else {
        prop_val(&sh->s_r, frame, rd);
        double r = fabs(rd[0]);
        if (r > hw) r = hw;
        if (r > hh) r = hh;
        double x0 = cx - hw, x1 = cx + hw, y0 = cy - hh, y1 = cy + hh;
        if (r < 0.01) {
            lp = path_alloc(4, 1);
            if (!lp) return NULL;
            double vx[4] = { x0, x1, x1, x0 }, vy[4] = { y0, y0, y1, y1 };
            for (int k = 0; k < 4; k++) {
                lp->v[k * 2] = lp->i[k * 2] = lp->o[k * 2] = vx[k];
                lp->v[k * 2 + 1] = lp->i[k * 2 + 1] = lp->o[k * 2 + 1] = vy[k];
            }
        } else {
            lp = path_alloc(8, 1);
            if (!lp) return NULL;
            double kr = r * LP_KAPPA;
            double vx[8] = { x0 + r, x1 - r, x1, x1, x1 - r, x0 + r, x0, x0 };
            double vy[8] = { y0, y0, y0 + r, y1 - r, y1, y1, y1 - r, y0 + r };
            for (int k = 0; k < 8; k++) {
                lp->v[k * 2] = lp->i[k * 2] = lp->o[k * 2] = vx[k];
                lp->v[k * 2 + 1] = lp->i[k * 2 + 1] = lp->o[k * 2 + 1] = vy[k];
            }
            lp->i[0] = x0 + r - kr; lp->i[1] = y0;
            lp->o[1] = x1 - r + kr;
            lp->i[2] = x1; lp->i[3] = y0 + r - kr;
            lp->o[3 * 2] = x1; lp->o[3 * 2 + 1] = y1 - r + kr;
            lp->i[4 * 2] = x1 - r + kr; lp->i[4 * 2 + 1] = y1;
            lp->o[5 * 2] = x0 + r - kr; lp->o[5 * 2 + 1] = y1;
            lp->i[6 * 2] = x0; lp->i[6 * 2 + 1] = y1 - r + kr;
            lp->o[7 * 2] = x0; lp->o[7 * 2 + 1] = y0 + r - kr;
        }
    }
    if (sh->s_dir == 3) lpath_reverse(lp);
    return lp;
}

/* Замена star_path в lottie.c на точную копию алгоритма rlottie (VPath::addPolystar/addPolygon).
 * Вход: sh с полями s_p (центр), s_r (поворот), sr_pt, sr_ir, sr_is, sr_or, sr_os, sr_sy, s_dir. */
static LPath *star_path(const LElem *sh, double frame) {
    double p[4] = { 0, 0, 0, 0 }, rot[1] = { 0 }, pt[1] = { 5 }, ir[1] = { 50 }, is[1] = { 0 }, orr[1] = { 100 }, os[1] = { 0 };
    prop_val(&sh->s_p, frame, p);
    prop_val(&sh->s_r, frame, rot);
    prop_val(&sh->sr_pt, frame, pt);
    prop_val(&sh->sr_ir, frame, ir);
    prop_val(&sh->sr_is, frame, is);
    prop_val(&sh->sr_or, frame, orr);
    prop_val(&sh->sr_os, frame, os);
    float points = (float)pt[0];
    if (points < 1) points = 1;
    if (points > 1024) points = 1024;
    float irr = (float)ir[0], orr2 = (float)orr[0];
    float irn = (float)is[0], orn = (float)os[0];   /* как rlottie: roundness 100 -> 1 */
    float cx = 0, cy = 0;                       /* строим вокруг нуля, центр добавим после поворота */
    float angleDir = sh->s_dir == 3 ? -1.0f : 1.0f;
    const float PI = 3.14159265358979f;
    int nv;
    if (sh->sr_sy == 1) nv = (int)(ceilf(points) * 2) + 1;
    else nv = (int)(floorf(points)) + 1;
    LPath *lp = path_alloc(nv, 1);
    if (!lp) return NULL;
    float currentAngle = -90.0f * PI / 180.0f;   /* rlottie: поворот отдельной матрицей ниже */
    float x, y;
    if (sh->sr_sy == 1) {
        const float MAGIC = 0.47829f / 0.28f;
        float partialPointRadius = 0;
        float anglePerPoint = 2.0f * PI / points;
        float halfAnglePerPoint = anglePerPoint / 2.0f;
        float partialPointAmount = points - floorf(points);
        bool longSegment = false;
        size_t numPoints = (size_t)ceilf(points) * 2;
        bool hasRoundness = irn != 0 || orn != 0;
        if (partialPointAmount != 0) {
            currentAngle += halfAnglePerPoint * (1.0f - partialPointAmount) * angleDir;
            partialPointRadius = irr + partialPointAmount * (orr2 - irr);
            x = partialPointRadius * cosf(currentAngle);
            y = partialPointRadius * sinf(currentAngle);
            currentAngle += anglePerPoint * partialPointAmount / 2.0f * angleDir;
        } else {
            x = orr2 * cosf(currentAngle);
            y = orr2 * sinf(currentAngle);
            currentAngle += halfAnglePerPoint * angleDir;
        }
        lp->v[0] = x + cx;
        lp->v[1] = y + cy;
        lp->i[0] = lp->o[0] = lp->v[0];
        lp->i[1] = lp->o[1] = lp->v[1];
        for (size_t k = 0; k < numPoints; k++) {
            float radius = longSegment ? orr2 : irr;
            float dTheta = halfAnglePerPoint;
            if (partialPointRadius != 0 && k == numPoints - 2) dTheta = anglePerPoint * partialPointAmount / 2.0f;
            if (partialPointRadius != 0 && k == numPoints - 1) radius = partialPointRadius;
            float prevX = x, prevY = y;
            x = radius * cosf(currentAngle);
            y = radius * sinf(currentAngle);
            size_t vi = k + 1;
            lp->v[vi * 2] = x + cx;
            lp->v[vi * 2 + 1] = y + cy;
            if (hasRoundness) {
                float t1 = atan2f(prevY, prevX) - PI / 2.0f * angleDir;
                float t2 = atan2f(y, x) - PI / 2.0f * angleDir;
                float cp1R = longSegment ? irn : orn, cp2R = longSegment ? orn : irn;
                float cp1Rad = longSegment ? irr : orr2, cp2Rad = longSegment ? orr2 : irr;
                float cp1x = cp1Rad * cp1R * MAGIC * cosf(t1) / points;
                float cp1y = cp1Rad * cp1R * MAGIC * sinf(t1) / points;
                float cp2x = cp2Rad * cp2R * MAGIC * cosf(t2) / points;
                float cp2y = cp2Rad * cp2R * MAGIC * sinf(t2) / points;
                if (partialPointAmount != 0 && (k == 0 || k == numPoints - 1)) {
                    cp1x *= partialPointAmount; cp1y *= partialPointAmount;
                    cp2x *= partialPointAmount; cp2y *= partialPointAmount;
                }
                lp->o[(vi - 1) * 2] = prevX - cp1x + cx;
                lp->o[(vi - 1) * 2 + 1] = prevY - cp1y + cy;
                lp->i[vi * 2] = x + cp2x + cx;
                lp->i[vi * 2 + 1] = y + cp2y + cy;
            } else {
                lp->i[(vi - 1) * 2] = lp->o[(vi - 1) * 2] = lp->v[(vi - 1) * 2];
                lp->i[(vi - 1) * 2 + 1] = lp->o[(vi - 1) * 2 + 1] = lp->v[(vi - 1) * 2 + 1];
                lp->i[vi * 2] = lp->o[vi * 2] = lp->v[vi * 2];
                lp->i[vi * 2 + 1] = lp->o[vi * 2 + 1] = lp->v[vi * 2 + 1];
            }
            currentAngle += dTheta * angleDir;
            longSegment = !longSegment;
        }
        /* последняя вершина замыкает путь: её касательные не нужны (закрытый контур) */
        lp->i[nv * 2 - 2] = lp->o[nv * 2 - 2] = lp->v[nv * 2 - 2];
        lp->i[nv * 2 - 1] = lp->o[nv * 2 - 1] = lp->v[nv * 2 - 1];
    } else {
        const float MAGIC = 0.25f;
        float anglePerPoint = 2.0f * PI / floorf(points);
        size_t numPoints = (size_t)floorf(points);
        bool hasRoundness = orn != 0;
        currentAngle = (currentAngle - 90.0f) * PI / 180.0f;   /* так у rlottie (угол считается дважды) */
        x = orr2 * cosf(currentAngle);
        y = orr2 * sinf(currentAngle);
        currentAngle += anglePerPoint * angleDir;
        lp->v[0] = x + cx;
        lp->v[1] = y + cy;
        lp->i[0] = lp->o[0] = lp->v[0];
        lp->i[1] = lp->o[1] = lp->v[1];
        for (size_t k = 0; k < numPoints; k++) {
            float prevX = x, prevY = y;
            x = orr2 * cosf(currentAngle);
            y = orr2 * sinf(currentAngle);
            size_t vi = k + 1;
            lp->v[vi * 2] = x + cx;
            lp->v[vi * 2 + 1] = y + cy;
            if (hasRoundness) {
                float t1 = atan2f(prevY, prevX) - PI / 2.0f * angleDir;
                float t2 = atan2f(y, x) - PI / 2.0f * angleDir;
                float cp1x = orr2 * orn * MAGIC * cosf(t1);
                float cp1y = orr2 * orn * MAGIC * sinf(t1);
                float cp2x = orr2 * orn * MAGIC * cosf(t2);
                float cp2y = orr2 * orn * MAGIC * sinf(t2);
                lp->o[(vi - 1) * 2] = prevX - cp1x + cx;
                lp->o[(vi - 1) * 2 + 1] = prevY - cp1y + cy;
                lp->i[vi * 2] = x + cp2x + cx;
                lp->i[vi * 2 + 1] = y + cp2y + cy;
            } else {
                lp->i[(vi - 1) * 2] = lp->o[(vi - 1) * 2] = lp->v[(vi - 1) * 2];
                lp->i[(vi - 1) * 2 + 1] = lp->o[(vi - 1) * 2 + 1] = lp->v[(vi - 1) * 2 + 1];
                lp->i[vi * 2] = lp->o[vi * 2] = lp->v[vi * 2];
                lp->i[vi * 2 + 1] = lp->o[vi * 2 + 1] = lp->v[vi * 2 + 1];
            }
            currentAngle += anglePerPoint * angleDir;
        }
        lp->i[nv * 2 - 2] = lp->o[nv * 2 - 2] = lp->v[nv * 2 - 2];
        lp->i[nv * 2 - 1] = lp->o[nv * 2 - 1] = lp->v[nv * 2 - 1];
    }
    {   /* как rlottie: rotate(rotation) дважды, затем перенос в позицию */
        double th = 2.0 * rot[0] * 3.14159265358979323846 / 180.0;
        double cs = cos(th), sn = sin(th);
        for (int k = 0; k < lp->n; k++) {
            double vx = lp->v[k * 2], vy = lp->v[k * 2 + 1];
            lp->v[k * 2] = vx * cs - vy * sn + p[0];
            lp->v[k * 2 + 1] = vx * sn + vy * cs + p[1];
            double ix = lp->i[k * 2], iy = lp->i[k * 2 + 1];
            lp->i[k * 2] = ix * cs - iy * sn + p[0];
            lp->i[k * 2 + 1] = ix * sn + iy * cs + p[1];
            double ox = lp->o[k * 2], oy = lp->o[k * 2 + 1];
            lp->o[k * 2] = ox * cs - oy * sn + p[0];
            lp->o[k * 2 + 1] = ox * sn + oy * cs + p[1];
        }
    }
    return lp;
}

/* оценить пути shape-элемента на кадр (ks → полигон → trim) */
static int eval_shape(LElem *sh, double frame) {
    fset_free(&sh->frame);
    memset(&sh->frame, 0, sizeof sh->frame);
    if (sh->ty == E_SH) {
        if (!path_prop_val(&sh->ks, frame, &sh->frame)) return 0;
    } else if (sh->ty == E_SR) {
        LPath *lp = star_path(sh, frame);
        if (!lp) return 0;
        int ok = flatten_path(lp, &sh->frame);
        path_clear(lp);
        free(lp);
        if (!ok) return 0;
    } else {
        LPath *lp = prim_path(sh, frame);
        if (!lp) return 0;
        int ok = flatten_path(lp, &sh->frame);
        path_clear(lp);
        free(lp);
        if (!ok) return 0;
    }
    for (int i = 0; i < sh->ntms && !g_oom; i++) {
        LElem *tm = sh->tms[i];
        double s, e, o;
        prop_val(&tm->tm_s, frame, &s);
        prop_val(&tm->tm_e, frame, &e);
        prop_val(&tm->tm_o, frame, &o);
        double oo = fmod(o, 360.0) / 360.0;
        if (oo < 0) oo += 1;
        if (s > 1) s = 1 + oo; else if (s < 0) s = 0 + oo; else s = s + oo;
        if (e > 1) e = 1 + oo; else if (e < 0) e = 0 + oo; else e = e + oo;
        if (s > e) { double t = s; s = e; e = t; }
        s = round(s * 10000.0) * 0.0001;
        e = round(e * 10000.0) * 0.0001;
        if (!trim_fset(&sh->frame, s, e, tm->tm_m)) return 0;
    }
    return 1;
}

static int eval_elems(LElem *arr, int n, double frame) {
    for (int i = 0; i < n && !g_oom; i++) {
        if (arr[i].ty == E_GR) {
            if (!eval_elems(arr[i].items, arr[i].nitems, frame)) return 0;
        } else if (arr[i].ty == E_SH || arr[i].ty == E_EL || arr[i].ty == E_RC || arr[i].ty == E_SR) {
            if (!eval_shape(&arr[i], frame)) return 0;
        }
    }
    return 1;
}

/* ===================== разбор сцены ===================== */
static void styles_free(LStyle *st, int n) {
    for (int i = 0; i < n; i++) {
        free(st[i].pre);
        free(st[i].trans);
        for (int j = 0; j < st[i].nbinds; j++) free(st[i].binds[j].push);
        free(st[i].binds);
    }
    free(st);
}

static void layer_free(LLayer *L) {
    styles_free(L->styles, L->nstyles);
    if (L->items) elems_free(L->items, L->nitems);
    free(L->hier);
    for (int i = 0; i < L->nmasks; i++) { prop_clear(&L->masks[i].pt); prop_clear(&L->masks[i].o); }
    free(L->masks);
    prop_clear(&L->xf.g_p); prop_clear(&L->xf.g_a); prop_clear(&L->xf.g_s);
    prop_clear(&L->xf.g_r); prop_clear(&L->xf.g_o); prop_clear(&L->xf.g_sk);
    prop_clear(&L->xf.g_sa);
}

static void comp_free(LComp *C) {
    if (C->layers) {
        for (int i = 0; i < C->nlayers; i++) layer_free(&C->layers[i]);
        free(C->layers);
        C->layers = NULL;
    }
    C->nlayers = 0;
}

static int layer_parse(LLayer *L, const cJSON *o) {
    memset(L, 0, sizeof *L);
    L->parent = -1;
    if (!cJSON_IsObject(o)) return 1;
    L->ty = ji(o, "ty", 4);
    L->ind = ji(o, "ind", 0);
    {
        const cJSON *pa = jo(o, "parent");
        if (cJSON_IsNumber(pa)) L->parent = (int)pa->valuedouble;
    }
    L->ip = jd(o, "ip", 0);
    L->op = jd(o, "op", 0);
    L->st = jd(o, "st", 0);
    L->hd = ji(o, "hd", 0);
    L->tt = ji(o, "tt", 0);
    L->td = ji(o, "td", 0);
    {
        const cJSON *ms = jo(o, "masksProperties");
        if (cJSON_IsArray(ms)) {
            int n = cJSON_GetArraySize(ms);
            if (n > 0) {
                L->masks = (LMask *)calloc((size_t)n, sizeof *L->masks);
                if (!L->masks) return 0;
                for (int k = 0; k < n; k++) {
                    const cJSON *mp = cJSON_GetArrayItem(ms, k);
                    LMask *mk = &L->masks[L->nmasks];
                    prop_def(&mk->pt, 0, 0, 0, 0, 0);
                    prop_def(&mk->o, 1, 1, 0, 0, 0);
                    path_prop_parse(&mk->pt, jo(mp, "pt"));
                    prop_parse(&mk->o, jo(mp, "o"), 0.01);
                    const cJSON *md = jo(mp, "mode");
                    const char *s = cJSON_IsString(md) ? md->valuestring : "";
                    mk->mode = s[0] == 'a' ? MK_ADD : s[0] == 's' ? MK_SUB : s[0] == 'i' ? MK_INT : s[0] == 'f' ? MK_DIFF : MK_NONE;
                    mk->inv = ji(mp, "inv", 0);
                    L->nmasks++;
                }
            }
        }
    }
    elem_defaults(&L->xf);
    L->xf.ty = E_TR;
    {
        const cJSON *ks = jo(o, "ks");
        if (cJSON_IsObject(ks)) {
            prop_parse(&L->xf.g_p, jo(ks, "p"), 1);
            prop_parse(&L->xf.g_a, jo(ks, "a"), 1);
            prop_parse(&L->xf.g_s, jo(ks, "s"), 0.01);
            prop_parse(&L->xf.g_r, jo(ks, "r"), 1);
            prop_parse(&L->xf.g_o, jo(ks, "o"), 0.01);
            prop_parse(&L->xf.g_sk, jo(ks, "sk"), 1);
            prop_parse(&L->xf.g_sa, jo(ks, "sa"), 1);
        }
    }
    if (L->ty == 0) {
        const cJSON *rf = jo(o, "refId");
        if (cJSON_IsString(rf)) {
            size_t ln = strlen(rf->valuestring);
            if (ln >= sizeof L->ref) ln = sizeof L->ref - 1;
            memcpy(L->ref, rf->valuestring, ln);
            L->ref[ln] = 0;
        }
        L->lw = jd(o, "w", 0);
        L->lh = jd(o, "h", 0);
    } else if (L->ty == 4) {
        const cJSON *sh = jo(o, "shapes");
        if (cJSON_IsArray(sh)) {
            L->items = elems_parse(sh, &L->nitems);
            if (cJSON_GetArraySize(sh) > 0 && !L->items) return 0;
        }
        Walk W;
        memset(&W, 0, sizeof W);
        walk_items(&W, L->items, L->nitems);
        L->styles = W.styles;
        L->nstyles = W.nstyles;
        free(W.open); free(W.chain); free(W.mods);
        if (g_oom) return 0;
    }
    return 1;
}

static int comp_parse(LComp *C, const cJSON *o) {
    C->w = jd(o, "w", 0);
    C->h = jd(o, "h", 0);
    C->fr = jd(o, "fr", 60);
    C->ip = jd(o, "ip", 0);
    C->op = jd(o, "op", 0);
    if (C->fr <= 0) C->fr = 60;
    const cJSON *ls = jo(o, "layers");
    if (!cJSON_IsArray(ls)) return 1;
    int n = cJSON_GetArraySize(ls);
    if (n > MAX_LAYERS) n = MAX_LAYERS;
    if (n <= 0) return 1;
    C->layers = (LLayer *)calloc((size_t)n, sizeof(LLayer));
    if (!C->layers) return 0;
    for (int i = 0; i < n; i++) {
        C->nlayers = i + 1;                       /* чтобы comp_free покрыл слой при ошибке */
        if (!layer_parse(&C->layers[i], cJSON_GetArrayItem(ls, i))) {
            comp_free(C);
            return 0;
        }
    }
    return 1;
}

/* резолв refId → ассет и parent → цепочка иерархии */
static void scene_resolve(LScene *S) {
    LComp *comps[1 + MAX_ASSETS];
    int ncomp = 0;
    comps[ncomp++] = &S->root;
    for (int i = 0; i < S->nassets; i++) comps[ncomp++] = &S->assets[i];
    for (int c = 0; c < ncomp; c++) {
        LComp *C = comps[c];
        for (int i = 0; i < C->nlayers; i++) {
            LLayer *L = &C->layers[i];
            if (L->ty == 0 && L->ref[0]) {
                for (int a = 0; a < S->nassets; a++)
                    if (!strcmp(S->assets[a].id, L->ref)) { L->asset = &S->assets[a]; break; }
            }
            /* цепочка parent'ов (ind → слой), с защитой от циклов */
            int ind = L->parent;
            for (int d = 0; d < 64 && ind > 0; d++) {
                LLayer *par = NULL;
                for (int j = 0; j < C->nlayers; j++)
                    if (C->layers[j].ind == ind) { par = &C->layers[j]; break; }
                if (!par || par == L) break;
                int cyc = 0;
                for (int j = 0; j < L->nhier; j++) if (L->hier[j] == par) { cyc = 1; break; }
                if (cyc) break;
                if (!lptr_push(&L->hier, &L->nhier, &L->hier_cap, par)) { g_oom = 1; return; }
                ind = par->parent;
            }
        }
    }
}

static int scene_parse(LScene *S, const cJSON *root) {
    memset(S, 0, sizeof *S);
    if (!comp_parse(&S->root, root)) return 0;
    const cJSON *assets = jo(root, "assets");
    if (cJSON_IsArray(assets)) {
        int n = cJSON_GetArraySize(assets);
        if (n > MAX_ASSETS) n = MAX_ASSETS;
        if (n > 0) {
            S->assets = (LComp *)calloc((size_t)n, sizeof(LComp));
            if (!S->assets) return 0;
            for (int i = 0; i < n; i++) {
                const cJSON *a = cJSON_GetArrayItem(assets, i);
                const cJSON *ls = jo(a, "layers");
                if (!cJSON_IsArray(ls)) continue;   /* картинки-ассеты не нужны */
                const cJSON *id = jo(a, "id");
                if (cJSON_IsString(id)) {
                    size_t ln = strlen(id->valuestring);
                    if (ln >= sizeof S->assets[0].id) ln = sizeof S->assets[0].id - 1;
                    memcpy(S->assets[S->nassets].id, id->valuestring, ln);
                    S->assets[S->nassets].id[ln] = 0;
                }
                if (!comp_parse(&S->assets[S->nassets], a)) return 0;
                S->nassets++;
            }
        }
    }
    scene_resolve(S);
    return !g_oom;
}

static void scene_free(LScene *S) {
    comp_free(&S->root);
    for (int i = 0; i < S->nassets; i++) comp_free(&S->assets[i]);
    free(S->assets);
    memset(S, 0, sizeof *S);
}

/* ===================== растеризация ===================== */
/*рабочий кадр RGBA (альфа 0..255), на выходе — 0x00RRGGBB / 0 */
typedef struct {
    uint8_t *rgba;
    int w, h;
    double frame;                                 /* кадр ТЕКУЩЕГО компа */
    /* клип текущего компа (прямоугольник локальных координат → мировые) */
    int clip_on;
    Mat inv_clip;
    double lw, lh;
    double cx0, cy0, cx1, cy1;                    /* AABB клипа в мировых */
    double *cov;                                  /* строка покрытия w */
    double *eb; int neb, ceb;                     /* рёбра fill: x0,y0,x1,y1 */
    int depth;                                   /* вложенность временных кадров (track matte) */
    double alpha;                                /* прозрачность слоёв/компов (ks.o), 0..1 */
    double nalpha;                               /* "native alpha" как в lottie-web canvas:
                                                  * последнее ненулевое значение ctxOpacity, а не произведение */
    const uint8_t *mask;                         /* маска слоя (w*h, 0..255) или NULL */
} Rend;

static void blend_px(uint8_t *px, int r, int g, int b, double a) {
    if (a <= 0) return;
    if (a > 1) a = 1;
    int sa = (int)(a * 255.0 + 0.5);
    if (sa <= 0) return;
    int da = px[3];
    int t = (da * (255 - sa)) / 255;
    int oa = sa + t;
    if (oa <= 0) { px[0] = px[1] = px[2] = px[3] = 0; return; }
    px[0] = (uint8_t)((r * sa + px[0] * t) / oa);
    px[1] = (uint8_t)((g * sa + px[1] * t) / oa);
    px[2] = (uint8_t)((b * sa + px[2] * t) / oa);
    px[3] = (uint8_t)(oa > 255 ? 255 : oa);
}

static int clip_test(const Rend *R, double x, double y) {
    if (!R->clip_on) return 1;
    double lx = R->inv_clip.a * x + R->inv_clip.c * y + R->inv_clip.e;
    double ly = R->inv_clip.b * x + R->inv_clip.d * y + R->inv_clip.f;
    return lx >= 0 && ly >= 0 && lx < R->lw && ly < R->lh;
}

/* собрать матрицу трансформа: T(p) × rot(-r) × skewFromAxis(-sk, sa) × S(s) × T(-a) */
static Mat tr_mat(const LElem *tr, double frame) {
    double p[4], a[4], s[4], r[1], sk[1], sa[1];
    prop_val(&tr->g_p, frame, p);
    prop_val(&tr->g_a, frame, a);
    prop_val(&tr->g_s, frame, s);
    prop_val(&tr->g_r, frame, r);
    prop_val(&tr->g_sk, frame, sk);
    prop_val(&tr->g_sa, frame, sa);
    Mat m = mat_tr(-a[0], -a[1]);
    m = mat_mul(mat_scale(s[0], s[1]), m);
    m = mat_mul(mat_skew(-sk[0], sa[0]), m);
    m = mat_mul(mat_rot(-r[0]), m);
    m = mat_mul(mat_tr(p[0], p[1]), m);
    return m;
}

/* sequence: chain[0] × chain[1] × … × chain[n-1] (processSequence) */
static Mat seq_mat(LElem **chain, int n, double frame) {
    Mat m = mat_id();
    for (int i = 0; i < n; i++) m = mat_mul(m, tr_mat(chain[i], frame));
    return m;
}

/* матрица мира слоя: h_{n-1} × … × h_0 × own (multiply(hierarchy[i]) — слева) */
static Mat layer_world(const LLayer *L, double frame) {
    Mat m = tr_mat(&L->xf, frame);
    for (int i = 0; i < L->nhier; i++) m = mat_mul(tr_mat(&L->hier[i]->xf, frame), m);
    return m;
}

/* ---------- fill: рёбра + scanline (4 субстроки, winding) ---------- */
static int eb_add(Rend *R, double x0, double y0, double x1, double y1) {
    if (R->neb >= R->ceb) {
        int nc = R->ceb ? R->ceb * 2 : 256;
        double *ne = (double *)realloc(R->eb, (size_t)nc * 4 * sizeof(double));
        if (!ne) return 0;
        R->eb = ne; R->ceb = nc;
    }
    double *e = &R->eb[R->neb * 4];
    e[0] = x0; e[1] = y0; e[2] = x1; e[3] = y1;
    R->neb++;
    return 1;
}

/* ребро с y-диапазоном для активного списка сканлайна */
typedef struct { double x0, y0, x1, y1, ymin, ymax; int d; } MEdge;
static MEdge *s_medge;
static int *s_mae;
static size_t s_medcap;

/* Общие рабочие буферы рендера освобождаются, когда не осталось ни одного живого
 * LottieRun (стикер ушёл с экрана и выгружен): простаивающий процесс не держит мегабайты. */
static int s_runs;
static void shared_free(void);
static int medge_cmp(const void *a, const void *b) {
    double ya = ((const MEdge *)a)->ymin, yb = ((const MEdge *)b)->ymin;
    return ya < yb ? -1 : ya > yb ? 1 : 0;
}

/* FSet → рёбра в мировых координатах */
static int collect_edges(Rend *R, const FSet *fs, const Mat *m) {
    for (int k = 0; k < fs->n; k++) {
        const FPath *p = &fs->p[k];
        int nseg = p->closed ? p->n : p->n - 1;
        for (int i = 0; i < nseg; i++) {
            int j = (i + 1) % p->n;
            double x0, y0, x1, y1;
            mat_xy(m, p->xy[i * 2], p->xy[i * 2 + 1], &x0, &y0);
            mat_xy(m, p->xy[j * 2], p->xy[j * 2 + 1], &x1, &y1);
            if (!eb_add(R, x0, y0, x1, y1)) return 0;
        }
    }
    return 1;
}

static void add_cov(double *cov, int w, double xa, double xb) {
    if (xb <= 0 || xa >= w) return;
    int pa = (int)floor(xa);
    int pb = (int)floor(xb);
    if (pa < 0) pa = 0;
    if (pb > w - 1) pb = w - 1;
    for (int p = pa; p <= pb; p++) {
        double lo = xa > p ? xa : (double)p;
        double hi = xb < p + 1 ? xb : (double)(p + 1);
        if (hi > lo) cov[p] += hi - lo;
    }
}

typedef struct { double x; int d; } XHit;

static int xhit_cmp(const void *a, const void *b) {
    double xa = ((const XHit *)a)->x, xb = ((const XHit *)b)->x;
    return xa < xb ? -1 : xa > xb ? 1 : 0;
}

/* залить накопленные рёбра (R->neb) одним цветом */
static void fill_edges(Rend *R, int rr, int gg, int bb, double alpha, int rule,
                       double minx, double miny, double maxx, double maxy) {
    if (R->neb == 0 || alpha <= 0.0005) { R->neb = 0; return; }
    int y0 = (int)floor(miny), y1 = (int)ceil(maxy);
    if (y0 < 0) y0 = 0;
    if (y1 > R->h - 1) y1 = R->h - 1;
    if (R->clip_on) {
        int c0 = (int)floor(R->cy0), c1 = (int)ceil(R->cy1);
        if (y0 < c0) y0 = c0;
        if (y1 > c1) y1 = c1;
    }
    int x0 = (int)floor(minx), x1 = (int)ceil(maxx);
    if (x0 < 0) x0 = 0;
    if (x1 > R->w - 1) x1 = R->w - 1;
    if (y0 > y1 || x0 > x1) { R->neb = 0; return; }
    int ne = R->neb;
    /* рёбра с y-диапазоном: активный список, а не перебор всех рёбер на каждую подстроку */
    if ((size_t)ne > s_medcap) {
        MEdge *nm = (MEdge *)realloc(s_medge, (size_t)ne * sizeof *nm);
        if (!nm) { R->neb = 0; return; }
        s_medge = nm;
        int *na = (int *)realloc(s_mae, (size_t)ne * sizeof *na);
        if (!na) { R->neb = 0; return; }
        s_mae = na;
        s_medcap = (size_t)ne;
    }
    for (int e = 0; e < ne; e++) {
        const double *d = &R->eb[e * 4];
        MEdge *q = &s_medge[e];
        q->x0 = d[0]; q->y0 = d[1]; q->x1 = d[2]; q->y1 = d[3];
        if (d[1] < d[3]) { q->ymin = d[1]; q->ymax = d[3]; q->d = 1; }
        else { q->ymin = d[3]; q->ymax = d[1]; q->d = -1; }
    }
    qsort(s_medge, (size_t)ne, sizeof *s_medge, medge_cmp);
    XHit *hits = (XHit *)malloc((size_t)ne * sizeof(XHit));
    if (!hits) { R->neb = 0; return; }
    int next = 0, na = 0;
    for (int y = y0; y <= y1; y++) {
        memset(R->cov, 0, (size_t)R->w * sizeof(double));
        for (int s = 0; s < 4; s++) {
            double sy = y + (s + 0.5) * 0.25;
            while (next < ne && s_medge[next].ymin <= sy) {
                if (s_medge[next].ymax > sy) s_mae[na++] = next;
                next++;
            }
            for (int q = 0; q < na; ) {
                if (s_medge[s_mae[q]].ymax <= sy) s_mae[q] = s_mae[--na];
                else q++;
            }
            int nh = 0;
            for (int q = 0; q < na; q++) {
                const MEdge *ed = &s_medge[s_mae[q]];
                double u = (sy - ed->y0) / (ed->y1 - ed->y0);
                hits[nh].x = ed->x0 + (ed->x1 - ed->x0) * u;
                hits[nh].d = ed->d;
                nh++;
            }
            if (nh < 2) continue;
            qsort(hits, (size_t)nh, sizeof(XHit), xhit_cmp);
            double wsum = 0, start = 0;
            for (int i = 0; i < nh; i++) {
                double prev = wsum;
                wsum += hits[i].d;
                if (rule == 0) {
                    if (prev == 0 && wsum != 0) start = hits[i].x;
                    else if (prev != 0 && wsum == 0) add_cov(R->cov, R->w, start, hits[i].x);
                } else if (i % 2 == 0) {
                    start = hits[i].x;
                } else {
                    add_cov(R->cov, R->w, start, hits[i].x);
                }
            }
        }
        for (int p = x0; p <= x1; p++) {
            double c = R->cov[p] * 0.25;
            if (c <= 0.0008) continue;
            if (!clip_test(R, p + 0.5, y + 0.5)) continue;
            if (R->mask) c *= R->mask[(size_t)y * R->w + p] / 255.0;
            blend_px(&R->rgba[((size_t)y * R->w + p) * 4], rr, gg, bb, c * alpha);
        }
    }
    free(hits);
    R->neb = 0;
}

/* ---------- merge paths: покрытие операндов и булева комбинация ----------
 * Lottie применяет mm к путям группы ДО заливки стиля. Считаем покрытие каждого операнда
 * тем же сканлайном, что и заливку, и комбинируем по режиму: 1 merge, 2 add (объединение),
 * 3 subtract, 4 intersect, 5 exclude. Покрытие в буфере float (w*h), без заливки. */
static float *s_macc, *s_mtmp;                    /* буферы покрытия (w*h), общие на модуль */
static size_t s_mcap;
static int merge_bufs(size_t n) {
    if (n <= s_mcap) return 1;
    float *a = (float *)realloc(s_macc, n * sizeof(float));
    if (!a) return 0;
    s_macc = a;
    float *t = (float *)realloc(s_mtmp, n * sizeof(float));
    if (!t) return 0;
    s_mtmp = t;
    s_mcap = n;
    return 1;
}
/* Покрытие рёбер R->neb в out (w*h, out заранее нулевой): как сканлайн fill_edges, но без
 * заливки. Возвращает 1 и пределы покрытия (клетки), если что-то нарисовано. */
static int cov_edges(Rend *R, float *out, int rule, double minx, double miny, double maxx, double maxy,
                     int *bx0, int *by0, int *bx1, int *by1) {
    if (R->neb == 0) return 0;
    int y0 = (int)floor(miny), y1 = (int)ceil(maxy);
    if (y0 < 0) y0 = 0;
    if (y1 > R->h - 1) y1 = R->h - 1;
    int x0 = (int)floor(minx), x1 = (int)ceil(maxx);
    if (x0 < 0) x0 = 0;
    if (x1 > R->w - 1) x1 = R->w - 1;
    if (y0 > y1 || x0 > x1) { R->neb = 0; return 0; }
    XHit *hits = (XHit *)malloc((size_t)R->neb * sizeof(XHit));
    if (!hits) { R->neb = 0; return 0; }
    int ux0 = R->w, uy0 = R->h, ux1 = -1, uy1 = -1;
    for (int y = y0; y <= y1; y++) {
        memset(R->cov, 0, (size_t)R->w * sizeof(double));
        for (int s = 0; s < 4; s++) {
            double sy = y + (s + 0.5) * 0.25;
            int nh = 0;
            for (int e = 0; e < R->neb; e++) {
                const double *d = &R->eb[e * 4];
                double ya = d[1], yb = d[3];
                if (ya <= sy && sy < yb) {
                    double u = (sy - ya) / (yb - ya);
                    hits[nh].x = d[0] + (d[2] - d[0]) * u;
                    hits[nh].d = 1;
                    nh++;
                } else if (yb <= sy && sy < ya) {
                    double u = (sy - ya) / (yb - ya);
                    hits[nh].x = d[0] + (d[2] - d[0]) * u;
                    hits[nh].d = -1;
                    nh++;
                }
            }
            if (nh < 2) continue;
            qsort(hits, (size_t)nh, sizeof(XHit), xhit_cmp);
            double wsum = 0, start = 0;
            for (int i = 0; i < nh; i++) {
                double prev = wsum;
                wsum += hits[i].d;
                if (rule == 0) {
                    if (prev == 0 && wsum != 0) start = hits[i].x;
                    else if (prev != 0 && wsum == 0) add_cov(R->cov, R->w, start, hits[i].x);
                } else if (i % 2 == 0) {
                    start = hits[i].x;
                } else {
                    add_cov(R->cov, R->w, start, hits[i].x);
                }
            }
        }
        for (int p = x0; p <= x1; p++) {
            double c = R->cov[p] * 0.25;
            if (c <= 0.0008) continue;
            if (c > 1) c = 1;
            out[(size_t)y * R->w + p] = (float)c;
            if (p < ux0) ux0 = p;
            if (p > ux1) ux1 = p;
            if (y < uy0) uy0 = y;
            if (y > uy1) uy1 = y;
        }
    }
    free(hits);
    R->neb = 0;
    *bx0 = ux0; *bx1 = ux1; *by0 = uy0; *by1 = uy1;
    return ux1 >= ux0 && uy1 >= uy0;
}

/* ---------- градиентная заливка ---------- */
/* Цвет градиента в точке t (0..1) по точкам-остановам. */
static void grad_sample(const GStop *gs, int ng, double t, double c[4]) {
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    int k = 0;
    while (k + 1 < ng && gs[k + 1].p < t) k++;
    if (k + 1 < ng && gs[k + 1].p > gs[k].p) {
        double u = (t - gs[k].p) / (gs[k + 1].p - gs[k].p);
        for (int q = 0; q < 4; q++) c[q] = gs[k].c[q] + (gs[k + 1].c[q] - gs[k].c[q]) * u;
    } else {
        for (int q = 0; q < 4; q++) c[q] = gs[k].c[q];
    }
}
/* Точки градиента на кадр: интерполяция между ключевыми кадрами (если число точек совпадает). */
static int grad_at(const LElem *e, double frame, GStop *out, int max) {
    if (e->gr_nkf <= 0) return 0;
    const GKf *k0 = &e->gr_kf[0], *k1 = k0;
    for (int i = 0; i < e->gr_nkf; i++)
        if (e->gr_kf[i].t <= frame) { k0 = &e->gr_kf[i]; k1 = i + 1 < e->gr_nkf ? &e->gr_kf[i + 1] : k0; }
    int n = k0->n < max ? k0->n : max;
    double span = k1->t - k0->t, u = span > 0 ? (frame - k0->t) / span : 0;
    if (u < 0) u = 0;
    if (u > 1) u = 1;
    for (int i = 0; i < n; i++) {
        out[i] = k0->s[i];
        if (k1 != k0 && k1->n == k0->n) {
            out[i].p = k0->s[i].p + (k1->s[i].p - k0->s[i].p) * u;
            for (int q = 0; q < 4; q++) out[i].c[q] = k0->s[i].c[q] + (k1->s[i].c[q] - k0->s[i].c[q]) * u;
        }
    }
    return n;
}
/* Заливка рёбер цветом градиента: покрытие считает cov_edges, цвет берётся по геометрии s->e
 * (1 — линейный, 2 — радиальный от s к e). */
static void fill_edges_grad(Rend *R, const GStop *gs, int ng, int type, double sx, double sy, double ex, double ey,
                            double alpha, int rule, double minx, double miny, double maxx, double maxy) {
    if (R->neb == 0 || alpha <= 0.0005) { R->neb = 0; return; }
    if (!merge_bufs((size_t)R->w * (size_t)R->h)) { R->neb = 0; return; }
    int bx0, by0, bx1, by1;
    if (!cov_edges(R, s_macc, rule, minx, miny, maxx, maxy, &bx0, &by0, &bx1, &by1)) return;
    double gdx = ex - sx, gdy = ey - sy, gL2 = gdx * gdx + gdy * gdy, gR = sqrt(gL2);
    for (int y = by0; y <= by1; y++)
        for (int x = bx0; x <= bx1; x++) {
            size_t q = (size_t)y * R->w + x;
            double c = s_macc[q];
            if (c <= 0.0008) continue;
            if (!clip_test(R, x + 0.5, y + 0.5)) continue;
            if (R->mask) c *= R->mask[q] / 255.0;
            double t;
            if (type == 2) t = gL2 > 1e-12 ? ((x + 0.5 - sx) * gdx + (y + 0.5 - sy) * gdy) / gL2 : 0;
            else t = gR > 1e-12 ? sqrt((x + 0.5 - sx) * (x + 0.5 - sx) + (y + 0.5 - sy) * (y + 0.5 - sy)) / gR : 0;
            double col[4];
            grad_sample(gs, ng, t, col);
            blend_px(&R->rgba[q * 4], (int)(col[0] * 255 + 0.5), (int)(col[1] * 255 + 0.5),
                     (int)(col[2] * 255 + 0.5), c * alpha * col[3]);
        }
    for (int y = by0; y <= by1; y++)
        memset(s_macc + (size_t)y * R->w + bx0, 0, (size_t)(bx1 - bx0 + 1) * sizeof(float));
}

/* ---------- stroke: расстояние до примитива + caps/joins ---------- */
typedef struct { double x0, y0, x1, y1; } Seg;

static double seg_dist(double px, double py, const Seg *s) {
    double dx = s->x1 - s->x0, dy = s->y1 - s->y0;
    double L2 = dx * dx + dy * dy;
    double t = 0;
    if (L2 > 1e-18) t = ((px - s->x0) * dx + (py - s->y0) * dy) / L2;
    if (t < 0) t = 0; else if (t > 1) t = 1;
    double qx = s->x0 + dx * t - px, qy = s->y0 + dy * t - py;
    return sqrt(qx * qx + qy * qy);
}

static double rect_dist(double px, double py, const Seg *s, double ext) {
    /* расстояние до прямоугольника вдоль сегмента с расширением ext по концам */
    double dx = s->x1 - s->x0, dy = s->y1 - s->y0;
    double L = sqrt(dx * dx + dy * dy);
    if (L < 1e-12) return seg_dist(px, py, s);
    double ux = dx / L, uy = dy / L;
    double t = (px - s->x0) * ux + (py - s->y0) * uy;
    double q = -(px - s->x0) * uy + (py - s->y0) * ux;   /* перпендикуляр */
    double dt = 0;
    if (t < -ext) dt = -ext - t; else if (t > L + ext) dt = t - (L + ext);
    double dq = fabs(q);
    return sqrt(dt * dt + dq * dq);
}

static double tri_dist(double px, double py, double ax, double ay,
                       double bx, double by, double cx, double cy) {
    /* внутри треугольника → 0, иначе минимум до рёбер */
    double d1 = (px - bx) * (ay - by) - (ax - bx) * (py - by);
    double d2 = (px - cx) * (by - cy) - (bx - cx) * (py - cy);
    double d3 = (px - ax) * (cy - ay) - (cx - ax) * (py - ay);
    int neg = (d1 < 0) || (d2 < 0) || (d3 < 0);
    int pos = (d1 > 0) || (d2 > 0) || (d3 > 0);
    if (!(neg && pos)) return 0;
    Seg e1 = { ax, ay, bx, by }, e2 = { bx, by, cx, cy }, e3 = { cx, cy, ax, ay };
    double m = seg_dist(px, py, &e1);
    double t = seg_dist(px, py, &e2); if (t < m) m = t;
    t = seg_dist(px, py, &e3); if (t < m) m = t;
    return m;
}

typedef struct { double *c; int *rmin, *rmax; } SCov;   /* маска покрытия обводки w*h + границы строк */
static double *s_scov;                /* общий буфер покрытия обводки (растёт по нужде) */
static int *s_srowmin, *s_srowmax;
static size_t s_scovcap, s_srowcap;
static double *scov_buf(size_t n, int rows) {
    if (n > s_scovcap) {
        free(s_scov);
        s_scov = (double *)malloc(n * sizeof(double));
        s_scovcap = s_scov ? n : 0;
    }
    if ((size_t)rows > s_srowcap) {
        free(s_srowmin);
        free(s_srowmax);
        s_srowmin = (int *)malloc((size_t)rows * sizeof(int));
        s_srowmax = (int *)malloc((size_t)rows * sizeof(int));
        s_srowcap = s_srowmin && s_srowmax ? (size_t)rows : 0;
    }
    return s_scov && s_srowcap ? s_scov : NULL;
}

static void scov_put(SCov *S, const Rend *R, int x, int y, double a) {
    if (x < 0 || y < 0 || x >= R->w || y >= R->h || a <= 0) return;
    double *p = &S->c[(size_t)y * R->w + x];
    if (a > *p) *p = a;
    if (x < S->rmin[y]) S->rmin[y] = x;
    if (x > S->rmax[y]) S->rmax[y] = x;
}

/* покрытие обводки для точки (по границе 0.5) */
static double edge_cov(double d, double hw) {
    double a = hw + 0.5 - d;
    if (a <= 0) return 0;
    return a > 1 ? 1 : a;
}

static void stroke_seg(SCov *S, const Rend *R, const Seg *s, double hw, int cap,
                       double minx, double miny, double maxx, double maxy) {
    int x0 = (int)floor(minx - hw - 1), x1 = (int)ceil(maxx + hw + 1);
    int y0 = (int)floor(miny - hw - 1), y1 = (int)ceil(maxy + hw + 1);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > R->w - 1) x1 = R->w - 1;
    if (y1 > R->h - 1) y1 = R->h - 1;
    double ext = (cap == 1) ? hw : 0;                 /* 0=butt, 1=square, 2=round */
    for (int y = y0; y <= y1; y++) {
        double py = y + 0.5;
        if (R->clip_on && (py < R->cy0 || py > R->cy1)) continue;
        for (int x = x0; x <= x1; x++) {
            double px = x + 0.5;
            if (R->clip_on && (px < R->cx0 || px > R->cx1)) continue;
            double d;
            if (cap == 2) d = seg_dist(px, py, s);
            else d = rect_dist(px, py, s, ext);
            double a = edge_cov(d, hw);
            if (a > 0) scov_put(S, R, x, y, a);
        }
    }
}

/* join в вершине v между s1 (вход) и s2 (выход). Геометрия считается один раз, скан — только
 * по площади стыка (раньше она пересчитывалась на каждый пиксель и по всей площади пути). */
static void stroke_join(SCov *S, const Rend *R, const Seg *s1, const Seg *s2,
                        double vx, double vy, double hw, int join, double ml) {
    double dx1 = s1->x1 - s1->x0, dy1 = s1->y1 - s1->y0;
    double dx2 = s2->x1 - s2->x0, dy2 = s2->y1 - s2->y0;
    double L1 = sqrt(dx1 * dx1 + dy1 * dy1), L2 = sqrt(dx2 * dx2 + dy2 * dy2);
    if (L1 < 1e-12 || L2 < 1e-12) return;
    double cross = (dx1 * dy2 - dy1 * dx2) / (L1 * L2);
    double dot = (dx1 * dx2 + dy1 * dy2) / (L1 * L2);
    if (dot > 0.999999) return;                       /* коллинеарно */
    double n1x = -dy1 / L1, n1y = dx1 / L1;           /* нормали (левая сторона направления) */
    double n2x = -dy2 / L2, n2y = dx2 / L2;
    double sg = cross > 0 ? -1.0 : 1.0;               /* внешняя сторона поворота */
    double ax = vx + hw * n1x * sg, ay = vy + hw * n1y * sg;
    double bx = vx, by = vy;
    double cx = vx + hw * n2x * sg, cy = vy + hw * n2y * sg;
    double ix = 0, iy = 0;
    int miter = 0;
    if (join == 1) {
        double den = n1x * sg * (-n2y * sg) - n1y * sg * (-n2x * sg);
        if (fabs(den) > 1e-9) {
            double rx = cx - ax, ry = cy - ay;
            double t = (rx * (-n2y * sg) - ry * (-n2x * sg)) / den;
            ix = ax + (dx1 / L1) * t;
            iy = ay + (dy1 / L1) * t;
            double md = sqrt((ix - vx) * (ix - vx) + (iy - vy) * (iy - vy));
            miter = md <= ml * hw;
        }
    }
    /* рамка скана: круг радиуса hw для round, иначе рамка треугольника */
    double rminx, rmaxx, rminy, rmaxy;
    if (join == 2) {
        rminx = vx - hw - 1; rmaxx = vx + hw + 1;
        rminy = vy - hw - 1; rmaxy = vy + hw + 1;
    } else {
        double px[3] = { ax, miter ? ix : bx, cx }, py[3] = { ay, miter ? iy : by, cy };
        rminx = rmaxx = px[0]; rminy = rmaxy = py[0];
        for (int q = 1; q < 3; q++) {
            if (px[q] < rminx) rminx = px[q];
            if (px[q] > rmaxx) rmaxx = px[q];
            if (py[q] < rminy) rminy = py[q];
            if (py[q] > rmaxy) rmaxy = py[q];
        }
        rminx -= 1; rmaxx += 1; rminy -= 1; rmaxy += 1;
    }
    int x0 = (int)floor(rminx), x1 = (int)ceil(rmaxx);
    int y0 = (int)floor(rminy), y1 = (int)ceil(rmaxy);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > R->w - 1) x1 = R->w - 1;
    if (y1 > R->h - 1) y1 = R->h - 1;
    for (int y = y0; y <= y1; y++) {
        double py = y + 0.5;
        if (R->clip_on && (py < R->cy0 || py > R->cy1)) continue;
        for (int x = x0; x <= x1; x++) {
            double px = x + 0.5;
            if (R->clip_on && (px < R->cx0 || px > R->cx1)) continue;
            double best;
            if (join == 2) {
                double d = sqrt((px - vx) * (px - vx) + (py - vy) * (py - vy));
                best = edge_cov(d, hw);
            } else if (miter) {
                best = edge_cov(tri_dist(px, py, ax, ay, ix, iy, cx, cy), 0);
            } else {
                best = edge_cov(tri_dist(px, py, ax, ay, bx, by, cx, cy), 0);
            }
            if (best > 0) scov_put(S, R, x, y, best);
        }
    }
}

static void stroke_edges(SCov *S, Rend *R, const double *eb, int n,
                         double hw, int cap, int join, double ml, double alpha,
                         int rr, int gg, int bb) {
#ifdef LOTTIE_DBG_DUMP
    double t0 = (double)clock() * 1000 / CLOCKS_PER_SEC;
#endif
    double minx = 1e300, miny = 1e300, maxx = -1e300, maxy = -1e300;
    for (int i = 0; i < n; i++) {
        const double *d = &eb[i * 4];
        if (d[0] < minx) minx = d[0];
        if (d[2] < minx) minx = d[2];
        if (d[1] < miny) miny = d[1];
        if (d[3] < miny) miny = d[3];
        if (d[0] > maxx) maxx = d[0];
        if (d[2] > maxx) maxx = d[2];
        if (d[1] > maxy) maxy = d[1];
        if (d[3] > maxy) maxy = d[3];
    }
    int y0 = (int)floor(miny - hw - 2), y1 = (int)ceil(maxy + hw + 2);
    int x0 = (int)floor(minx - hw - 2), x1 = (int)ceil(maxx + hw + 2);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > R->w - 1) x1 = R->w - 1;
    if (y1 > R->h - 1) y1 = R->h - 1;
    for (int y = y0; y <= y1; y++) {             /* чистим только свою область: буфер общий */
        memset(&S->c[(size_t)y * R->w + x0], 0, (size_t)(x1 - x0 + 1) * sizeof(double));
        S->rmin[y] = R->w;
        S->rmax[y] = -1;
    }
    for (int i = 0; i < n; i++) {
        const double *d = &eb[i * 4];
        Seg s = { d[0], d[1], d[2], d[3] };
        /* важливо: рамка скана должна быть настоящим min/max, а не порядком концов —
         * иначе сегменты, идущие справа налево или снизу вверх, не рисуются вовсе */
        double lx = d[0] < d[2] ? d[0] : d[2];
        double ly = d[1] < d[3] ? d[1] : d[3];
        double hx = d[0] > d[2] ? d[0] : d[2];
        double hy = d[1] > d[3] ? d[1] : d[3];
        stroke_seg(S, R, &s, hw, cap, lx, ly, hx, hy);
    }
    /* круглые концы сегментов уже дают круг радиуса hw в общей вершине = круглый стык:
     * не считаем его второй раз (у плотных ломаных это тысячи лишних сканов) */
    bool join_covered = (cap == 2 && join != 1);   /* круглый конец уже покрывает круглый/скошенный стык */
    if ((join != 0 || hw > 0) && !join_covered) {
        for (int i = 0; i + 1 < n; i++) {
            const double *d = &eb[i * 4], *e = &eb[(i + 1) * 4];
            /* вершина общая только если конец одного = началу другого */
            if (fabs(d[2] - e[0]) < 1e-9 && fabs(d[3] - e[1]) < 1e-9) {
                Seg s1 = { d[0], d[1], d[2], d[3] }, s2 = { e[0], e[1], e[2], e[3] };
                stroke_join(S, R, &s1, &s2, d[2], d[3], hw, join, ml);
            } else if (fabs(e[2] - d[0]) < 1e-9 && fabs(e[3] - d[1]) < 1e-9) {
                Seg s1 = { e[0], e[1], e[2], e[3] }, s2 = { d[0], d[1], d[2], d[3] };
                stroke_join(S, R, &s1, &s2, e[2], e[3], hw, join, ml);
            }
        }
    }
    /* композит маски в кадр: только реально закрашенные участки строк (тонкая обводка в
     * большом прямоугольнике пути иначе перебирает всю площадь на каждый стиль) */
    for (int y = y0; y <= y1; y++) {
        if (S->rmax[y] < S->rmin[y]) continue;
        for (int x = S->rmin[y]; x <= S->rmax[y]; x++) {
            double c = S->c[(size_t)y * R->w + x];
            if (c <= 0.0008) continue;
            if (!clip_test(R, x + 0.5, y + 0.5)) continue;
            if (R->mask) c *= R->mask[(size_t)y * R->w + x] / 255.0;
            blend_px(&R->rgba[((size_t)y * R->w + x) * 4], rr, gg, bb, c * alpha);
        }
    }
}

/* ---------- отрисовка одного стиля (fill + stroke) ---------- */
static double mat_scale_avg(const Mat *m) {
    double det = m->a * m->d - m->b * m->c;
    double s = fabs(det);
    return s > 1e-18 ? sqrt(s) : 1.0;
}

/* Произведение прозрачности цепочки tr (группы внутри слоя): в Lottie o группы
 * умножается на прозрачность содержимого. */
static double chain_alpha(LElem **ch, int n, double frame) {
    double a = 1;
    for (int i = 0; i < n; i++) {
        double o = 1;
        prop_val(&ch[i]->g_o, frame, &o);
        a *= o;
    }
    return a;
}

/* Один bind: рёбра формы в R->eb + её рамка в мировых координатах. */
static int bind_edges_m(Rend *R, const FSet *fs, const Mat *m,
                        double *minx, double *miny, double *maxx, double *maxy) {
    if (!collect_edges(R, fs, m)) return 0;
    *minx = 1e300; *miny = 1e300; *maxx = -1e300; *maxy = -1e300;
    for (int k = 0; k < fs->n; k++) {
        const FPath *p = &fs->p[k];
        for (int j = 0; j < p->n; j++) {
            double x, y;
            mat_xy(m, p->xy[j * 2], p->xy[j * 2 + 1], &x, &y);
            if (x < *minx) *minx = x;
            if (y < *miny) *miny = y;
            if (x > *maxx) *maxx = x;
            if (y > *maxy) *maxy = y;
        }
    }
    return 1;
}
static int bind_edges(Rend *R, LStyle *st, const LBind *b, const Mat *ctx, double frame,
                      double *minx, double *miny, double *maxx, double *maxy) {
    Mat m = mat_mul(*ctx, mat_mul(seq_mat(st->pre, st->npre, frame),
                                 seq_mat(b->push, b->npush, frame)));
    return bind_edges_m(R, &b->shape->frame, &m, minx, miny, maxx, maxy);
}

/* Заливка стиля: рёбра всех привязанных форм копятся и заливаются одним правилом (nonzero/even-odd). */
static void draw_style(Rend *R, LStyle *st, const Mat *ctx, double frame) {
    LElem *e = st->el;
    if (!e) return;
    if (e->ty == E_FL && !e->fl_hd) {
        double col[4];
        prop_val(&e->fl_c, frame, col);
        double al = 1;
        prop_val(&e->fl_o, frame, &al);
        int rr = (int)(col[0] + 0.5);
        int gg = (int)(col[1] + 0.5);
        int bb = (int)(col[2] + 0.5);
        R->neb = 0;
        double minx = 1e300, miny = 1e300, maxx = -1e300, maxy = -1e300;
        double cur = -1;                             /* эффективная прозрачность текущей пачки форм */
        for (int i = 0; i < st->nbinds; i++) {
            LBind *b = &st->binds[i];
            double ga = chain_alpha(st->pre, st->npre, frame) * chain_alpha(b->push, b->npush, frame);
            /* lottie-web (canvas): ctxOpacity(coOp) ставит native alpha = coOp, а не произведение
             * с прозрачностью слоя; при coOp == 1 значение слоя не трогается */
            double co = al * ga;
            double eff = co != 1.0 ? co : R->nalpha;
            if (R->neb && eff != cur) {               /* группа сменила прозрачность — залить накопленное */
                fill_edges(R, rr, gg, bb, cur, e->fl_rule, minx, miny, maxx, maxy);
                R->neb = 0;
                minx = 1e300; miny = 1e300; maxx = -1e300; maxy = -1e300;
            }
            cur = eff;
            double ax, ay, bx, by;
            if (!bind_edges(R, st, b, ctx, frame, &ax, &ay, &bx, &by)) return;
            if (ax < minx) minx = ax;
            if (ay < miny) miny = ay;
            if (bx > maxx) maxx = bx;
            if (by > maxy) maxy = by;
        }
        /* cur < 0 — ни одной формы не привязалось; иначе это эффективная прозрачность */
        if (R->neb) {
            double eff = cur < 0 ? R->nalpha : cur;
            if (eff > 0.0005) fill_edges(R, rr, gg, bb, eff, e->fl_rule, minx, miny, maxx, maxy);
        }
        R->neb = 0;
    } else if (e->ty == E_GF && !e->fl_hd) {
        /* градиентная заливка: цвет считается на каждый пиксель по геометрии s->e */
        double al = 1;
        prop_val(&e->gr_o, frame, &al);
        double ga = chain_alpha(st->pre, st->npre, frame);
        double co = al * ga;
        double eff = co != 1.0 ? co : R->nalpha;
        GStop gs[32];
        int ng = grad_at(e, frame, gs, 32);
        if (ng < 1) return;
        R->neb = 0;
        double minx = 1e300, miny = 1e300, maxx = -1e300, maxy = -1e300;
        Mat m0 = mat_id();
        bool have0 = false;
        for (int i = 0; i < st->nbinds; i++) {
            LBind *b = &st->binds[i];
            Mat m = mat_mul(*ctx, mat_mul(seq_mat(st->pre, st->npre, frame),
                                         seq_mat(b->push, b->npush, frame)));
            if (!have0) { m0 = m; have0 = true; }
            double ax, ay, bx, by;
            if (!bind_edges_m(R, &b->shape->frame, &m, &ax, &ay, &bx, &by)) return;
            if (ax < minx) minx = ax;
            if (ay < miny) miny = ay;
            if (bx > maxx) maxx = bx;
            if (by > maxy) maxy = by;
        }
        double sp[4] = { 0, 0, 0, 0 }, ep[4] = { 0, 0, 0, 0 };
        prop_val(&e->gr_s, frame, sp);
        prop_val(&e->gr_e, frame, ep);
        double sx, sy, ex, ey;
        mat_xy(&m0, sp[0], sp[1], &sx, &sy);
        mat_xy(&m0, ep[0], ep[1], &ex, &ey);
        if (R->neb) fill_edges_grad(R, gs, ng, e->gr_type, sx, sy, ex, ey, eff, e->fl_rule, minx, miny, maxx, maxy);
        R->neb = 0;
    } else if (e->ty == E_ST && !e->st_hd) {
        double col[4];
        prop_val(&e->st_c, frame, col);
        double al = 1;
        prop_val(&e->st_o, frame, &al);
        int rr = (int)(col[0] + 0.5);
        int gg = (int)(col[1] + 0.5);
        int bb = (int)(col[2] + 0.5);
        for (int i = 0; i < st->nbinds; i++) {
            LBind *b = &st->binds[i];
            double ga = chain_alpha(st->pre, st->npre, frame) * chain_alpha(b->push, b->npush, frame);
            double co = al * ga;
            double eff = co != 1.0 ? co : R->nalpha;
            if (eff <= 0.0005) continue;
            Mat m = mat_mul(*ctx, mat_mul(seq_mat(st->pre, st->npre, frame),
                                           seq_mat(b->push, b->npush, frame)));
            double sc = mat_scale_avg(&m);
            double wprop = 1;
            prop_val(&e->st_w, frame, &wprop);
            double lwid = wprop * sc;
            if (lwid <= 0) continue;
            double hw = lwid * 0.5;
            R->neb = 0;
            if (!collect_edges(R, &b->shape->frame, &m)) return;
            if (R->neb == 0) continue;
            SCov S;
            S.c = scov_buf((size_t)R->w * (size_t)R->h, R->h);   /* общий буфер: без выделения на каждую форму */
            S.rmin = s_srowmin;
            S.rmax = s_srowmax;
            if (!S.c || !S.rmin) { R->neb = 0; return; }
            stroke_edges(&S, R, R->eb, R->neb, hw, e->st_lc, e->st_lj, e->st_ml,
                         eff, rr, gg, bb);
            R->neb = 0;
        }
    }
}

/* отрисовка слоя-формы: стили в порядке создания (каждый — со всеми bind'ами) */
static void draw_layer_shapes(Rend *R, LLayer *L, const Mat *ctx, double frame) {
    for (int i = 0; i < L->nstyles && !g_oom; i++)
        draw_style(R, &L->styles[i], ctx, frame);
}

/* ===================== оценка + отрисовка компа ===================== */
static void draw_comp(Rend *R, LComp *C, double frame, Mat ctx);

/* сохранить/восстановить клип */
typedef struct { int on; Mat inv; double lw, lh, x0, y0, x1, y1; } ClipSave;

static void clip_push(Rend *R, ClipSave *s, const Mat *m, double lw, double lh) {
    s->on = R->clip_on; s->inv = R->inv_clip;
    s->lw = R->lw; s->lh = R->lh;
    s->x0 = R->cx0; s->y0 = R->cy0; s->x1 = R->cx1; s->y1 = R->cy1;
    Mat inv;
    if (lw <= 0 || lh <= 0 || !mat_inv(m, &inv)) { R->clip_on = 0; return; }
    R->clip_on = 1; R->inv_clip = inv; R->lw = lw; R->lh = lh;
    double xs[4] = { 0, lw, 0, lw }, ys[4] = { 0, 0, lh, lh };
    double mnx = 1e300, mny = 1e300, mxx = -1e300, mxy = -1e300;
    for (int i = 0; i < 4; i++) {
        double x, y;
        mat_xy(m, xs[i], ys[i], &x, &y);
        if (x < mnx) mnx = x;
        if (x > mxx) mxx = x;
        if (y < mny) mny = y;
        if (y > mxy) mxy = y;
    }
    R->cx0 = mnx; R->cy0 = mny; R->cx1 = mxx; R->cy1 = mxy;
}

static void clip_pop(Rend *R, const ClipSave *s) {
    R->clip_on = s->on; R->inv_clip = s->inv;
    R->lw = s->lw; R->lh = s->lh;
    R->cx0 = s->x0; R->cy0 = s->y0; R->cx1 = s->x1; R->cy1 = s->y1;
}

static int layer_vis(const LLayer *L, double frame) {
    if (L->hd) return 0;
    return frame >= L->ip && frame < L->op;
}


/* ---- маски слоя: покрытие в u8-буфер (как rlottie: add/subtract/intersect/difference,
 * инверсия и прозрачность каждой маски; первая subtract/intersect считается от всего кадра) ---- */
#define MATTE_DEPTH 8                            /* глубина вложенности временных кадров/буферов */
static uint8_t *s_maskbuf[MATTE_DEPTH];
static size_t s_maskcap[MATTE_DEPTH];
/* буфер покрытия маски нужного размера (растёт при смене размера кадра) */
static uint8_t *mask_buf(int dep, size_t n) {
    if (s_maskcap[dep] < n) {
        free(s_maskbuf[dep]);
        s_maskbuf[dep] = (uint8_t *)malloc(n);
        s_maskcap[dep] = s_maskbuf[dep] ? n : 0;
    }
    if (!s_maskbuf[dep]) return NULL;
    memset(s_maskbuf[dep], 0, n);
    return s_maskbuf[dep];
}
static int layer_mask(Rend *R, LLayer *L, const Mat *m, double frame, uint8_t *out) {
    size_t n = (size_t)R->w * (size_t)R->h;
    if (!merge_bufs(n)) return 0;
    memset(s_macc, 0, n * sizeof(float));
    int first = 1;
    for (int k = 0; k < L->nmasks; k++) {
        LMask *mk = &L->masks[k];
        if (mk->mode == MK_NONE) continue;
        FSet fs;
        memset(&fs, 0, sizeof fs);
        if (!path_prop_val(&mk->pt, frame, &fs)) { fset_free(&fs); continue; }
        R->neb = 0;
        int ok = collect_edges(R, &fs, m);
        fset_free(&fs);
        if (!ok) return 0;
        double opac = 1;
        prop_val(&mk->o, frame, &opac);
        int bx0, by0, bx1, by1;
        cov_edges(R, s_mtmp, 0, -1e9, -1e9, 1e9, 1e9, &bx0, &by0, &bx1, &by1);
        for (int y = 0; y < R->h; y++)
            for (int x = 0; x < R->w; x++) {
                size_t q = (size_t)y * R->w + x;
                double cur = s_mtmp[q] * opac;
                s_mtmp[q] = 0;
                if (mk->inv) cur = 1 - cur;
                double a = s_macc[q];
                if (mk->mode == MK_SUB) a = (first ? 1 : a) * (1 - cur);
                else if (mk->mode == MK_INT) a = first ? cur : a * cur;
                else if (mk->mode == MK_DIFF) a = a + cur - 2 * a * cur;
                else a = a + cur - a * cur;
                s_macc[q] = (float)(a < 0 ? 0 : a > 1 ? 1 : a);
            }
        first = 0;
    }
    for (size_t q = 0; q < n; q++) out[q] = (uint8_t)(s_macc[q] * 255 + 0.5);
    memset(s_macc, 0, n * sizeof(float));
    return 1;
}

/* один слой в кадр R: m — уже мировая матрица слоя */
static void draw_layer(Rend *R, LLayer *L, const Mat *m, double frame) {
    double op = 1;                               /* прозрачность слоя (ks.o): у родителя не наследуется */
    prop_val(&L->xf.g_o, frame, &op);
    if (op <= 0.0005) return;
    double save = R->alpha;
    double saven = R->nalpha;
    R->alpha = save * op;
    if (op != 1.0) R->nalpha = op;               /* lottie-web: native alpha = последний ctxOpacity */
    const uint8_t *savemask = R->mask;
    if (L->nmasks) {
        int dep = R->depth < MATTE_DEPTH ? R->depth : MATTE_DEPTH - 1;
        uint8_t *mb = mask_buf(dep, (size_t)R->w * (size_t)R->h);
        if (mb && layer_mask(R, L, m, frame, mb)) R->mask = mb;
    }
    if (L->ty == 4) {
        if (L->items && !eval_elems(L->items, L->nitems, frame)) { R->alpha = save; R->nalpha = saven; R->mask = savemask; return; }
        draw_layer_shapes(R, L, m, frame);
    } else if (L->ty == 0 && L->asset) {
        double lw = L->lw > 0 ? L->lw : L->asset->w;
        double lh = L->lh > 0 ? L->lh : L->asset->h;
        ClipSave cs;
        clip_push(R, &cs, m, lw, lh);
        draw_comp(R, L->asset, frame - L->st, *m);
        clip_pop(R, &cs);
    }
    R->alpha = save;
    R->nalpha = saven;
    R->mask = savemask;
    /* ty=3 (null) и прочие — только родитель */
}

/* ---- track matte: слой с tt (M) сам не рисуется, а маскирует ближайший обычный слой
 * над ним (L) — как в rlottie (td рендерер не учитывает). Временные кадры (свои буферы
 * RGBA) на каждую глубину вложенности. */
static uint8_t *s_matte[MATTE_DEPTH][2];
static size_t s_mattecap[MATTE_DEPTH][2];
/* временный кадр matte нужного размера (растёт при смене размера кадра) */
static uint8_t *matte_buf(int dep, int b, size_t n) {
    if (s_mattecap[dep][b] < n * 4) {
        free(s_matte[dep][b]);
        s_matte[dep][b] = (uint8_t *)calloc(n, 4);
        s_mattecap[dep][b] = s_matte[dep][b] ? n * 4 : 0;
    } else if (s_matte[dep][b]) {
        memset(s_matte[dep][b], 0, n * 4);
    }
    return s_matte[dep][b];
}

static void draw_matted(Rend *R, LLayer *L, LLayer *M, double frame, Mat ctx, const Mat *m) {
    size_t n = (size_t)R->w * (size_t)R->h;
    int dep = R->depth < MATTE_DEPTH ? R->depth : MATTE_DEPTH - 1;
    uint8_t *ba = matte_buf(dep, 0, n), *bb = matte_buf(dep, 1, n);
    if (!ba || !bb) return;
    Rend ta = *R, tb = *R;
    ta.rgba = ba; ta.neb = 0; ta.depth = R->depth + 1; ta.alpha = 1;
    draw_layer(&ta, L, m, frame);                     /* содержимое */
    /* eb мог переехать в ta: tb и сам R продолжают с новым указателем (иначе висячий) */
    tb.eb = ta.eb; tb.ceb = ta.ceb; tb.neb = 0;
    tb.rgba = bb; tb.depth = R->depth + 1; tb.alpha = 1;
    Mat mm = mat_mul(ctx, layer_world(M, frame));
    draw_layer(&tb, M, &mm, frame);                   /* матка */
    R->eb = tb.eb; R->ceb = tb.ceb; R->neb = 0;
    int mode = M->tt;
    for (int y = 0; y < R->h; y++)
        for (int x = 0; x < R->w; x++) {
            size_t k = ((size_t)y * R->w + x) * 4;
            uint8_t *ca = &ta.rgba[k], *mb = &tb.rgba[k];   /* ca — маска-слой (без tt), mb — рисуемый (tt) */
            double msk;
            if (mode == 3 || mode == 4) msk = (0.299 * ca[0] + 0.587 * ca[1] + 0.114 * ca[2]) / 255.0 * (ca[3] / 255.0);
            else msk = ca[3] / 255.0;
            if (mode == 2 || mode == 4) msk = 1.0 - msk;
            double a = mb[3] / 255.0 * msk * R->alpha;
            if (R->mask) a *= R->mask[(size_t)y * R->w + x] / 255.0;
            if (a <= 0.0035) continue;
            blend_px(&R->rgba[k], mb[0], mb[1], mb[2], a);
        }
}

static void draw_comp(Rend *R, LComp *C, double frame, Mat ctx) {
    if (!C || g_oom) return;
    LLayer *matte = NULL;
    for (int i = C->nlayers - 1; i >= 0 && !g_oom; i--) {
        LLayer *L = &C->layers[i];
        if (L->tt) { matte = L; continue; }           /* матка: только через слой над ней */
        if (!layer_vis(L, frame)) { matte = NULL; continue; }
        Mat world = layer_world(L, frame);
        Mat m = mat_mul(ctx, world);
        if (matte && layer_vis(matte, frame)) draw_matted(R, L, matte, frame, ctx, &m);
        else draw_layer(R, L, &m, frame);
        matte = NULL;
    }
}

/* ===================== публичный API ===================== */
struct LottieRun {
    LScene S;
    Rend R;
    Mat root_m;
    int w, h, n, step, delay, i, emitted;
    bool failed;
};
LottieRun *lottie_run_begin(const char *json, size_t len, int w, int h, int max_frames) {
    if (!json || len == 0 || w <= 0 || h <= 0) return NULL;
    if (max_frames < 1) max_frames = 1;
    cJSON *root = cJSON_ParseWithLength(json, len);
    if (!root) return NULL;
    LottieRun *r = calloc(1, sizeof *r);
    if (!r) { cJSON_Delete(root); return NULL; }
    int ok = scene_parse(&r->S, root);
    cJSON_Delete(root);
    if (!ok || g_oom) { scene_free(&r->S); g_oom = 0; free(r); return NULL; }

    LComp *C = &r->S.root;
    double fr = C->fr > 0 ? C->fr : 60;
    double dur = C->op - C->ip;
    if (dur <= 0) { scene_free(&r->S); free(r); return NULL; }

    /* шаг кадра: delay ≥ 20мс и не больше max_frames */
    int step = (int)(fr * 0.02 + 0.999);
    if (step < 1) step = 1;
    while (dur / step > max_frames) step++;
    int n = (int)(dur / step + 0.999);
    if (n < 1) n = 1;
    if (n > max_frames) n = max_frames;
    int delay = (int)(step * 1000.0 / fr + 0.5);
    if (delay < 20) delay = 20;

    r->w = w; r->h = h; r->n = n; r->step = step; r->delay = delay;
    r->R.w = w; r->R.h = h;
    r->R.alpha = 1;
    r->R.nalpha = 1;
    r->R.rgba = (uint8_t *)calloc((size_t)w * h, 4);
    r->R.cov = (double *)calloc((size_t)w, sizeof(double));
    if (!r->R.rgba || !r->R.cov) { lottie_run_end(r); return NULL; }
    /* одинаковый масштаб по осям: стикер не растягивается, если область не квадратная
     * (раньше sx и sy считались отдельно — лицо и руки вытягивались); по центру области */
    double cw = C->w > 0 ? C->w : w, ch = C->h > 0 ? C->h : h;
    double k = w / cw < h / ch ? w / cw : h / ch;
    r->root_m = mat_scale(k, k);
    r->root_m.e = (w - cw * k) / 2;
    r->root_m.f = (h - ch * k) / 2;
    s_runs++;
    return r;
}
int lottie_run_step(LottieRun *r, int frames, LottieFrameFn fn, void *ud) {
    if (!r || !fn) return -1;
    if (r->failed) return -1;
    for (int f = 0; f < frames && r->i < r->n; f++, r->i++) {
        double t = r->S.root.ip + r->i * r->step;
        memset(r->R.rgba, 0, (size_t)r->w * r->h * 4);
        r->R.neb = 0; r->R.clip_on = 0;
        r->R.nalpha = 1;
        draw_comp(&r->R, &r->S.root, t, r->root_m);
        if (g_oom) { r->failed = true; return -1; }
        /* выход: 0xAARRGGBB (как gifdec) — альфа сохраняется, 0 = прозрачно */
        uint32_t *out = (uint32_t *)malloc((size_t)r->w * r->h * sizeof(uint32_t));
        if (!out) { r->failed = true; return -1; }
        for (int p = 0; p < r->w * r->h; p++) {
            uint8_t *px = &r->R.rgba[p * 4];
            out[p] = ((uint32_t)px[3] << 24) | ((uint32_t)px[0] << 16) |
                     ((uint32_t)px[1] << 8) | (uint32_t)px[2];
        }
        fn(ud, out, r->w, r->h, r->delay);
        free(out);
        r->emitted++;
    }
    return r->i < r->n ? 1 : 0;
}
void lottie_run_end(LottieRun *r) {
    if (!r) return;
    free(r->R.rgba); free(r->R.cov); free(r->R.eb);
    scene_free(&r->S);
    g_oom = 0;
    free(r);
    if (s_runs > 0 && --s_runs == 0) shared_free();
}
void lottie_run_seek(LottieRun *r, int frame) {
    if (!r || r->n < 1) return;
    r->i = ((frame % r->n) + r->n) % r->n;
}
int lottie_run_count(const LottieRun *r) { return r ? r->n : 0; }
int lottie_run_delay(const LottieRun *r) { return r ? r->delay : 0; }

/* Освободить все общие буферы рендера (зовётся, когда живых прогонов не осталось). */
static void shared_free(void) {
    free(s_macc); s_macc = NULL;
    free(s_mtmp); s_mtmp = NULL;
    s_mcap = 0;
    free(s_medge); s_medge = NULL;
    free(s_mae); s_mae = NULL;
    s_medcap = 0;
    free(s_scov); s_scov = NULL;
    s_scovcap = 0;
    free(s_srowmin); s_srowmin = NULL;
    free(s_srowmax); s_srowmax = NULL;
    s_srowcap = 0;
    for (int d = 0; d < MATTE_DEPTH; d++) {
        for (int b = 0; b < 2; b++) { free(s_matte[d][b]); s_matte[d][b] = NULL; s_mattecap[d][b] = 0; }
        free(s_maskbuf[d]); s_maskbuf[d] = NULL; s_maskcap[d] = 0;
    }
}
bool lottie_frames(const char *json, size_t len, int w, int h, int max_frames,
                   LottieFrameFn fn, void *ud) {
    LottieRun *r = lottie_run_begin(json, len, w, h, max_frames);
    if (!r) return false;
    while (lottie_run_step(r, r->n, fn, ud) > 0) {}
    bool any = r->emitted > 0 && !r->failed;
    lottie_run_end(r);
    return any;
}
