/* vplay.c — видео-вложения чата (mp4/webm/...) как плеер в окне: щелчок — один раз скачать в
 * %TEMP% и смотреть (см. vplay.h). Скачивание ТОЛЬКО из vplay_open() по явному щелчку; превью
 * в ленте — подпись без сети. Плеер — Media Foundation Source Reader (что умеет система:
 * mp4/m4v/mov/webm): видео -> RGB32 -> BGRA-кадры под размер области окна (масштабирование тут,
 * в потоке плеера), звук -> PCM -> свой аудиовыход (48 кГц стерео, тот же api, что у голосовых
 * сообщений). Скачанное — временные файлы: через ~30 с после закрытия плеера удаляются, при
 * выходе стирается всё. В --demo плеер рисует движущийся узор (сети и звука нет) — для проверки
 * интерфейса. Темп: звук ведёт, кадры показываются по его часам. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <curl/curl.h>
#include "mc.h"
#include "vplay.h"

/* ======================= имя файла кэша (общая часть: работает и в сборке без Video) ======================= */
static u64 vp_fnv(const char *s) {
    u64 h = 14695981039346656037ULL;
    for (; *s; s++) { h ^= (u8)*s; h *= 1099511628211ULL; }
    return h;
}
/* Имя файла: только буквы/цифры/знаки препинания (разделители путей и прочее — в '_'). */
static void vp_sn_name(const char *name, char *out, size_t on, const char *fallback) {
    size_t k = 0;
    for (const char *p = name ? name : ""; *p && k + 1 < on; p++) {
        unsigned char c = (unsigned char)*p;
        bool ok = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c >= 0x80 ||
                  c == '.' || c == '_' || c == '-' || c == ' ' || c == '(' || c == ')';
        out[k++] = ok ? (char)c : '_';
    }
    if (!k) for (const char *p = fallback ? fallback : "file"; *p && k + 1 < on; p++) out[k++] = *p;
    out[k] = 0;
}
/* Имя файла в кэше: <dir>\<fnv64 url>_<санированное имя>. Стабильно для одного url. */
static void vp_cache_name(const char *dir, const char *url, const char *name, char *out, size_t on) {
    char sn[128];
    vp_sn_name(name, sn, sizeof sn, "vid");
    snprintf(out, on, "%s\\%llu_%s", dir[0] ? dir : "vp", (unsigned long long)vp_fnv(url), sn);
}

/* ---------- «Сохранить в файл»: оригинал вложения — в папку Загрузки ----------
 * Работает в обеих сборках (просмотрщику картинок тоже нужен). Существующее не перезаписываем:
 * «имя (2).расширение». Путь подобранного файла — в out_path (для сообщения «сохранено: ...»). */
static void vp_save_path(const char *dir, const char *sn, char *out, size_t on) {
    const char *dot = strrchr(sn, '.');
    size_t bl = dot && dot != sn ? (size_t)(dot - sn) : strlen(sn);
    const char *ex = dot && dot != sn ? dot : "";
    for (int t = 0; ; t++) {
        if (!t) snprintf(out, on, "%s/%s", dir, sn);
        else snprintf(out, on, "%s/%.*s (%d)%s", dir, (int)bl, sn, t, ex);
        if (!plat_file_exists(out)) return;      /* свободное имя (проверка — платформенная, utf8) */
        if (t >= 99) return;                     /* 100 копий — хватит, берём последнее (перезапишет) */
    }
}
bool vplay_save_url(const char *url, const char *name, char *out_path, size_t pn, char *err, size_t errn) {
    if (!err || !errn) return false;
    err[0] = 0;
    if (!url || !*url) { snprintf(err, errn, "%s", ui_tr("у вложения нет ссылки")); return false; }
    char dir[300];
    if (!plat_downloads_dir(dir, sizeof dir)) { snprintf(err, errn, "%s", ui_tr("папка «Загрузки» не найдена")); return false; }
    char sn[128];
    vp_sn_name(name, sn, sizeof sn, "file");
    char full[600];
    vp_save_path(dir, sn, full, sizeof full);
    if (!net_download_file(url, full, err, errn)) return false;
    if (out_path && pn) snprintf(out_path, pn, "%s", full);
    return true;
}

#if defined(ASTRA_VIDEO) && defined(_WIN32)
#define COBJMACROS
#include <math.h>
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
/* запасной декодер плеера (vp_sw_*): тот же libavcodec, что в декодере трансляций (viddec.c) —
 * когда системный конвертер в RGB32 недоступен (нет декодера HEVC/VP8 и т.п.), играем сами.
 * В обычной сборке (без ASTRA_VIDEO) файл — заглушка, avcodec не подключается. */
#include <libavcodec/avcodec.h>
#include <libavutil/log.h>
/* initguid.h не включать: определения GUIDов даёт cam.o (в VIDEO-сборке он всегда рядом и
 * включает initguid.h перед mfapi.h/mfidl.h — все DEFINE_GUID определены там); ссылка на
 * тот же заголовок здесь даёт только extern-объявления — компоновщик сводит их с cam.o. */

void net_curl_common(CURL *e);                   /* net.c: TLS 1.2+, проверка сертификата, UA, CA */

void win_log(const char *fmt, ...);              /* plat_win.c: журнал окна (winlog.flag рядом с exe) */

#define VPLAY_KEEP_MS 30000                      /* «примерно 30 с»: сколько живёт просмотренный файл */
#define VP_ARING (48000 * 4)                     /* кольцо звука: пары int16 (48 кГц), 4 с */
#define VP_CHUNK 240                             /* аудио писать кусками по 5 мс */
#define VP_DL_MAX ((curl_off_t)2047 << 20)       /* больше 2 ГБ не качаем */

typedef struct { wchar_t path[300]; i64 at; } VpDel;

static struct {
    PlatMutex *mu;
    PlatThread *thr;
    atomic_bool stop;
    VPlayState st;                               /* под mu */
    u32 *disp; int dw, dh; size_t dcap;          /* кадр под размер области (под mu; worker пишет) */
    u64 seq;                                     /* +1 на каждый новый кадр (под mu) */
    int want_w, want_h; u32 bar;                 /* размер области от ui (под mu) */
    char cache[300];                             /* путь текущего файла, utf8 (под mu) */
    wchar_t wcache[300];
    char url[1100];                              /* под mu */
    bool paused, seek_req; i64 seek_ms;          /* заявки ui (под mu) */
    int vol, vol_mem;                            /* громкость 0..100 и прежняя (для mute), под mu */
    VpDel del[16]; int ndel;                     /* отложенные удаления (под mu) */
} VP;

static bool vp_file_exists(const wchar_t *w) {
    DWORD a = GetFileAttributesW(w);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
static int vp_u2w(const char *u, wchar_t *w, int wn) {
    int k = MultiByteToWideChar(CP_UTF8, 0, u ? u : "", -1, w, wn);
    if (k <= 0 || k > wn) return -1;
    w[k - 1] = 0;
    return k - 1;
}
static void vp_w2u(const wchar_t *w, char *o, size_t n) {
    int k = WideCharToMultiByte(CP_UTF8, 0, w, -1, o, (int)n, NULL, NULL);
    if (k <= 0) o[0] = 0;
    o[n - 1] = 0;
}

/* ---------- каталог кэша: %TEMP%\astra-ds-video ---------- */
static wchar_t VP_DIR[280];
static char VP_DIRU[300];
static void vp_dir_init(void) {
    if (VP_DIR[0]) return;
    wchar_t tmp[260];
    DWORD n = GetTempPathW((DWORD)(sizeof tmp / sizeof *tmp), tmp);
    if (!n || n >= sizeof tmp) return;
    _snwprintf(VP_DIR, 279, L"%sastra-ds-video", tmp);
    VP_DIR[279] = 0;
    CreateDirectoryW(VP_DIR, NULL);
    vp_w2u(VP_DIR, VP_DIRU, sizeof VP_DIRU);
}
static void vp_path_w(const wchar_t *name, wchar_t *out, size_t on) {
    _snwprintf(out, on - 1, L"%s\\%s", VP_DIR, name);
    out[on - 1] = 0;
}
/* Первый запуск: личная папка пуста — стереть то, что осталось от прошлого раза. */
static void vp_dir_sweep(void) {
    if (!VP_DIR[0]) return;
    wchar_t pat[300], full[300];
    _snwprintf(pat, 299, L"%s\\*", VP_DIR);
    pat[299] = 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        vp_path_w(fd.cFileName, full, 300);
        DeleteFileW(full);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

/* ---------- отложенные удаления (под mu) ---------- */
static void vp_del_push(const wchar_t *w, i64 at) {
    for (int i = 0; i < VP.ndel; i++)
        if (!_wcsicmp(VP.del[i].path, w)) { VP.del[i].at = at; return; }
    if (VP.ndel < (int)(sizeof VP.del / sizeof *VP.del)) {
        _snwprintf(VP.del[VP.ndel].path, 299, L"%s", w);
        VP.del[VP.ndel].path[299] = 0;
        VP.del[VP.ndel].at = at;
        VP.ndel++;
        return;
    }
    DeleteFileW(VP.del[0].path);                 /* таблица полна: самый старый — сразу */
    for (int i = 1; i < VP.ndel; i++) VP.del[i - 1] = VP.del[i];
    _snwprintf(VP.del[VP.ndel - 1].path, 299, L"%s", w);
    VP.del[VP.ndel - 1].path[299] = 0;
    VP.del[VP.ndel - 1].at = at;
}
static void vp_del_cancel(const wchar_t *w) {
    for (int i = 0; i < VP.ndel; i++)
        if (!_wcsicmp(VP.del[i].path, w)) {
            for (int j = i + 1; j < VP.ndel; j++) VP.del[j - 1] = VP.del[j];
            VP.ndel--;
            return;
        }
}
void vplay_service(void) {
    if (!VP.mu) return;
    i64 now = now_ms();
    mutex_lock(VP.mu);
    int k = 0;
    for (int i = 0; i < VP.ndel; i++) {
        if (VP.del[i].at > now) { VP.del[k++] = VP.del[i]; continue; }
        DeleteFileW(VP.del[i].path);             /* не вышло (занят) — сотрётся при выходе */
        wipe(VP.del[i].path, sizeof VP.del[i].path);
    }
    VP.ndel = k;
    mutex_unlock(VP.mu);
}
int64_t vplay_next_wake(void) {
    if (!VP.mu) return INT64_MAX;
    mutex_lock(VP.mu);
    i64 t = INT64_MAX;
    for (int i = 0; i < VP.ndel; i++) if (VP.del[i].at < t) t = VP.del[i].at;
    mutex_unlock(VP.mu);
    return t;
}

/* ---------- Media Foundation: mfplat + mfreadwrite, только при первом видео ---------- */
static struct {
    bool tried, ok;
    HRESULT (WINAPI *startup)(ULONG, DWORD);
    HRESULT (WINAPI *shutdown)(void);
    HRESULT (WINAPI *mt)(IMFMediaType **);
    HRESULT (WINAPI *attr)(IMFAttributes **);
    HRESULT (WINAPI *reader_url)(LPCWSTR, IMFAttributes *, IMFSourceReader **);
    HMODULE a, c;
} MF2;
static bool mf2_load(void) {
    if (MF2.tried) return MF2.ok;
    MF2.tried = true;
    MF2.a = LoadLibraryExW(L"mfplat.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    MF2.c = LoadLibraryExW(L"mfreadwrite.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!MF2.a || !MF2.c) return false;
    MF2.startup = (HRESULT (WINAPI *)(ULONG, DWORD))(void *)GetProcAddress(MF2.a, "MFStartup");
    MF2.shutdown = (HRESULT (WINAPI *)(void))(void *)GetProcAddress(MF2.a, "MFShutdown");
    MF2.mt = (HRESULT (WINAPI *)(IMFMediaType **))(void *)GetProcAddress(MF2.a, "MFCreateMediaType");
    MF2.attr = (HRESULT (WINAPI *)(IMFAttributes **))(void *)GetProcAddress(MF2.a, "MFCreateAttributes");
    MF2.reader_url = (HRESULT (WINAPI *)(LPCWSTR, IMFAttributes *, IMFSourceReader **))(void *)
                     GetProcAddress(MF2.c, "MFCreateSourceReaderFromURL");
    MF2.ok = MF2.startup && MF2.shutdown && MF2.mt && MF2.attr && MF2.reader_url;
    return MF2.ok;
}

/* ---------- состояние воспроизведения (worker) ---------- */
/* Запасной видео-путь: кадры остаются закодированными (SetCurrentMediaType(RGB32) отказал —
 * системе нет чему конвертировать), декодируем своими avcodec и сами кладём BGRA в r->nat. */
typedef struct {
    int id;                                      /* AV_CODEC_ID_* из нативного подтипа */
    u8 *ex; size_t exn;                          /* конфиг потока (avcC/hvcC/vpcC) из атрибутов MF */
    AVCodecContext *ctx; AVPacket *pk; AVFrame *fr;
    u8 *pad; size_t padn;                        /* копия AU с нулевым хвостом (avcodec буфер не копирует) */
    int fails;                                   /* пачка отвергнутых AU: 3 подряд — поток не декодируется */
    bool dead;                                   /* декодер не поднялся/сдался: видео больше не читаем */
} VpSw;
typedef struct {
    IMFSourceReader *rd;
    bool com;
    int vw, vh, stride;                          /* видео: размер и знак строки */
    bool audio; int rate, ch;                    /* аудио: родные частота/каналы */
    bool mf;                                     /* MFStartup прошёл — нужен MFShutdown в конце */
    i64 dur_ms;
    Audio *au;
    /* кольцо звука: int16-пары 48 кГц стерео */
    int16_t *aring; size_t arh, arn;
    /* ресемплер (родное -> 48 кГц стерео) */
    int rs_rate, rs_ch; double rs_frac; int16_t rs_prev[2]; bool rs_have;
    /* кадр: нативный буфер; pw/ph — под какой размер он уже нарисован */
    u32 *nat; int nw, nh; size_t ncap; int pw, ph;
    bool sw_mode;                                /* запасной путь: декодируем закодированные кадры сами */
    VpSw sw;                                     /* его декодер (см. vp_sw_*) */
    /* темп */
    i64 base_ms, floor_ms, wall0, startpos, frozen, dl_pub;
    bool audio_eof, video_eof, started, tail, done;
    float gain;                                  /* текущая громкость чанка (плавно к VP.vol) */
    IMFSample *pending; i64 pend_pts;
    i64 played;                                  /* пар отдано устройству */
    bool paused;
    /* скачивание */
    FILE *wf; wchar_t wpart[300];
} VpRun;

static size_t ar_free(VpRun *r) { return VP_ARING - r->arn; }
static void ar_put(VpRun *r, const int16_t *pair, size_t n) {
    for (size_t i = 0; i < n && r->arn < VP_ARING; i++) {
        r->aring[(r->arh + r->arn) % VP_ARING] = pair[i];
        r->arn++;
    }
}
static size_t ar_take(VpRun *r, int16_t *out, size_t n) {
    size_t k = 0;
    while (k < n && r->arn) {
        out[k++] = r->aring[r->arh];
        r->arh = (r->arh + 1) % VP_ARING;
        r->arn--;
    }
    return k;
}

/* Родные сэмплы (rate, ch каналов, int16) -> 48 кГц стерео в кольцо. Линейная интерполяция. */
static void rs_reset(VpRun *r) {
    r->rs_rate = r->rate > 0 ? r->rate : 48000;
    r->rs_ch = r->ch > 0 ? r->ch : 2;
    r->rs_frac = 0;
    r->rs_have = false;
}
static void rs_feed(VpRun *r, const int16_t *in, size_t len) {   /* len — сэмплов (не кадров) */
    int ch = r->rs_ch;
    if (ch < 1) { rs_reset(r); ch = r->rs_ch; }  /* защита: настройка пропущена — не делим на ноль */
    size_t frames = len / (size_t)ch;
    if (!frames) return;
    double step = (double)r->rs_rate / 48000.0;
    for (size_t i = 0; i < frames; i++) {
        int16_t l = in[i * (size_t)ch], rr = ch >= 2 ? in[i * (size_t)ch + 1] : l;
        if (!r->rs_have) { r->rs_prev[0] = l; r->rs_prev[1] = rr; r->rs_have = true; r->rs_frac = 0; continue; }
        double f = r->rs_frac;
        while (f < 1.0 && ar_free(r) >= 2) {
            int16_t q[2];
            q[0] = (int16_t)(r->rs_prev[0] + ((int)l - (int)r->rs_prev[0]) * f);
            q[1] = (int16_t)(r->rs_prev[1] + ((int)rr - (int)r->rs_prev[1]) * f);
            ar_put(r, q, 2);
            f += step;
        }
        r->rs_frac = f >= 1.0 ? f - 1.0 : f;
        r->rs_prev[0] = l; r->rs_prev[1] = rr;
    }
}

/* ---------- масштабирование нативного кадра в область (worker) ---------- */
static int *vp_xmap, *vp_ymap; static int vp_mapw, vp_maph, vp_mpnw, vp_mpnh;
static void vp_maps_free(void) {
    if (vp_xmap) { wipe(vp_xmap, (size_t)vp_mapw * sizeof(int)); free(vp_xmap); vp_xmap = NULL; }
    if (vp_ymap) { wipe(vp_ymap, (size_t)vp_maph * sizeof(int)); free(vp_ymap); vp_ymap = NULL; }
    vp_mapw = vp_maph = 0;
}
/* Бокс-выборка при уменьшении, билинейно при увеличении; поля — мягкий размытый фон из
 * самого кадра (ambient): у узких/высоких видео по бокам больше не пустая заливка. */
#define VP_AMB_W 24
#define VP_AMB_H 16
#define VP_AMB_DARK 100                           /* яркость фоновой подложки: ~39% от кадра */
static void vp_amb_build(const VpRun *r, u32 *raw, u32 *out) {
    int sw = r->nw, sh = r->nh;
    for (int ay = 0; ay < VP_AMB_H; ay++) {
        int sy0 = ay * sh / VP_AMB_H, sy1 = (ay + 1) * sh / VP_AMB_H;
        if (sy1 <= sy0) sy1 = sy0 + 1;
        if (sy0 >= sh) sy0 = sh - 1;
        if (sy1 > sh) sy1 = sh;
        for (int ax = 0; ax < VP_AMB_W; ax++) {
            int sx0 = ax * sw / VP_AMB_W, sx1 = (ax + 1) * sw / VP_AMB_W;
            if (sx1 <= sx0) sx1 = sx0 + 1;
            if (sx0 >= sw) sx0 = sw - 1;
            if (sx1 > sw) sx1 = sw;
            u32 sr = 0, sg = 0, sb = 0;
            for (int j = 0; j < 3; j++) {
                int yy = sy0 + (sy1 - sy0) * (2 * j + 1) / 6;
                if (yy >= sh) yy = sh - 1;
                const u32 *row = r->nat + (size_t)yy * (size_t)sw;
                for (int i = 0; i < 3; i++) {
                    int xx = sx0 + (sx1 - sx0) * (2 * i + 1) / 6;
                    if (xx >= sw) xx = sw - 1;
                    u32 c = row[xx];
                    sr += (c >> 16) & 255u; sg += (c >> 8) & 255u; sb += c & 255u;
                }
            }
            raw[ay * VP_AMB_W + ax] = 0xff000000u | ((sr / 9) << 16) | ((sg / 9) << 8) | (sb / 9);
        }
    }
    for (int y = 0; y < VP_AMB_H; y++) {
        for (int x = 0; x < VP_AMB_W; x++) {
            u32 sr = 0, sg = 0, sb = 0, n = 0;
            for (int dy = -1; dy <= 1; dy++) {
                int yy = y + dy;
                if (yy < 0 || yy >= VP_AMB_H) continue;
                for (int dx = -1; dx <= 1; dx++) {
                    int xx = x + dx;
                    if (xx < 0 || xx >= VP_AMB_W) continue;
                    u32 c = raw[yy * VP_AMB_W + xx];
                    sr += (c >> 16) & 255u; sg += (c >> 8) & 255u; sb += c & 255u; n++;
                }
            }
            out[y * VP_AMB_W + x] = 0xff000000u | ((sr / n) << 16) | ((sg / n) << 8) | (sb / n);
        }
    }
}
/* Полоса фона (x от xa до xb) в строке y: билинейное растяжение размытой миниатюры. */
static void vp_amb_fill(u32 *row, int dw, int xa, int xb, int y, int dh, const u32 *thumb) {
    if (xa < 0) xa = 0;
    if (xb > dw) xb = dw;
    if (xa >= xb) return;
    int y0 = 0, y1 = 0, fy = 0;
    if (dh > 1) {
        u32 v = (u32)(((u64)y * (VP_AMB_H - 1) * 256u) / (u32)(dh - 1));
        y0 = (int)(v >> 8);
        fy = (int)(v & 255u);
    }
    if (y0 >= VP_AMB_H - 1) { y0 = VP_AMB_H - 1; y1 = y0; fy = 0; }
    else y1 = y0 + 1;
    u32 tmp[VP_AMB_W];
    const u32 *ra = thumb + y0 * VP_AMB_W, *rb = thumb + y1 * VP_AMB_W;
    u32 iy = (u32)(256 - fy), ufy = (u32)fy;
    for (int c = 0; c < VP_AMB_W; c++) {
        u32 a = ra[c], b = rb[c];
        u32 rr = ((((a >> 16) & 255u) * iy + (((b >> 16) & 255u) * ufy)) >> 8) * VP_AMB_DARK >> 8;
        u32 gg = ((((a >> 8) & 255u) * iy + (((b >> 8) & 255u) * ufy)) >> 8) * VP_AMB_DARK >> 8;
        u32 bb = (((a & 255u) * iy + ((b & 255u) * ufy)) >> 8) * VP_AMB_DARK >> 8;
        tmp[c] = 0xff000000u | rr << 16 | gg << 8 | bb;
    }
    u32 step = dw > 1 ? (u32)(((u64)(VP_AMB_W - 1) << 16) / (u32)(dw - 1)) : 0;
    u32 pos = (u32)((u64)step * (u32)xa);
    for (int x = xa; x < xb; x++) {
        int c0 = (int)(pos >> 16);
        if (c0 > VP_AMB_W - 1) c0 = VP_AMB_W - 1;
        int c1 = c0 + 1 < VP_AMB_W ? c0 + 1 : c0;
        u32 f = (pos >> 8) & 255u, nf = 256u - f;
        u32 a = tmp[c0], b = tmp[c1];
        u32 rb2 = (((a & 0x00ff00ffu) * nf + (b & 0x00ff00ffu) * f) >> 8) & 0x00ff00ffu;
        u32 g = ((((a >> 8) & 255u) * nf + (((b >> 8) & 255u) * f)) >> 8) & 255u;
        row[x] = 0xff000000u | rb2 | (g << 8);
        pos += step;
    }
}
static void vp_scale_into(VpRun *r, u32 *dst, int dw, int dh, u32 bar) {
    int sw = r->nw, sh = r->nh;
    if (sw < 1 || sh < 1 || dw < 1 || dh < 1) return;
    double k = (double)dw / sw;
    if ((double)dh / sh < k) k = (double)dh / sh;
    int vw = (int)(sw * k + 0.5), vh = (int)(sh * k + 0.5);
    if (vw < 1) vw = 1;
    if (vh < 1) vh = 1;
    if (vw > dw) vw = dw;
    if (vh > dh) vh = dh;
    int vx = (dw - vw) / 2, vy = (dh - vh) / 2;
    if (!vp_xmap || !vp_ymap || vp_mapw != vw || vp_maph != vh || vp_mpnw != sw || vp_mpnh != sh) {
        vp_maps_free();
        vp_xmap = malloc(sizeof(int) * (size_t)vw);
        vp_ymap = malloc(sizeof(int) * (size_t)vh);
        if (vp_xmap && vp_ymap) {
            vp_mapw = vw; vp_maph = vh; vp_mpnw = sw; vp_mpnh = sh;
            for (int x = 0; x < vw; x++) vp_xmap[x] = vw < sw ? (int)((i64)x * sw / vw) : x * sw / vw;
            for (int y = 0; y < vh; y++) vp_ymap[y] = vh < sh ? (int)((i64)y * sh / vh) : y * sh / vh;
        } else vp_maps_free();
    }
    bool ok = vp_xmap && vp_ymap;
    if (!ok) {                                   /* нет карт — ровный фон, как раньше */
        for (int y = 0; y < dh; y++) {
            u32 *row = dst + (size_t)y * dw;
            for (int x = 0; x < dw; x++) row[x] = 0xff000000u | bar;
        }
        return;
    }
    bool bars = vw < dw || vh < dh;
    u32 raw[VP_AMB_W * VP_AMB_H], amb[VP_AMB_W * VP_AMB_H];
    if (bars) vp_amb_build(r, raw, amb);
    bool up = vw > sw || vh > sh;                /* увеличение: раньше брался ближайший — отсюда «видно пиксели» */
    for (int y = 0; y < dh; y++) {
        u32 *row = dst + (size_t)y * dw;
        if (bars) {
            if (y < vy || y >= vy + vh) vp_amb_fill(row, dw, 0, dw, y, dh, amb);
            else {
                if (vx > 0) vp_amb_fill(row, dw, 0, vx, y, dh, amb);
                if (vx + vw < dw) vp_amb_fill(row, dw, vx + vw, dw, y, dh, amb);
            }
        }
        if (y < vy || y >= vy + vh) continue;
        if (up) {
            double sy = (double)(y - vy) * sh / vh;
            int y0 = (int)sy;
            if (y0 > sh - 1) y0 = sh - 1;
            int y1 = y0 + 1 < sh ? y0 + 1 : y0;
            int fy = (int)((sy - y0) * 256);
            const u32 *r0 = r->nat + (size_t)y0 * sw, *r1 = r->nat + (size_t)y1 * sw;
            for (int x = 0; x < vw; x++) {
                double sx = (double)x * sw / vw;
                int x0 = (int)sx;
                if (x0 > sw - 1) x0 = sw - 1;
                int x1 = x0 + 1 < sw ? x0 + 1 : x0;
                int fx = (int)((sx - x0) * 256);
                u32 a = r0[x0], b = r0[x1], c = r1[x0], d = r1[x1];
                int t0 = 256 - fx, t1 = fx, q0 = 256 - fy, q1 = fy;
                int rr = ((((a >> 16 & 255) * t0 + (b >> 16 & 255) * t1) >> 8) * q0 + (((c >> 16 & 255) * t0 + (d >> 16 & 255) * t1) >> 8) * q1) >> 8;
                int gg = ((((a >> 8 & 255) * t0 + (b >> 8 & 255) * t1) >> 8) * q0 + (((c >> 8 & 255) * t0 + (d >> 8 & 255) * t1) >> 8) * q1) >> 8;
                int bb = ((((a & 255) * t0 + (b & 255) * t1) >> 8) * q0 + (((c & 255) * t0 + (d & 255) * t1) >> 8) * q1) >> 8;
                row[vx + x] = 0xff000000u | (u32)rr << 16 | (u32)gg << 8 | (u32)bb;
            }
            continue;
        }
        const u32 *src = r->nat + (size_t)vp_ymap[y - vy] * sw;
        for (int x = 0; x < vw; x++) row[vx + x] = 0xff000000u | (src[vp_xmap[x]] & 0xffffffu);
    }
}

/* Готовый кадр -> disp (под mu) + будить интерфейс. Повторный вызов с теми же размерами — ничего. */
static void vp_show(VpRun *r) {
    if (!r->nat || r->nw < 1) return;
    bool first = false;
    mutex_lock(VP.mu);
    int w = VP.want_w, h = VP.want_h;
    if (w < 1 || h < 1 || (r->pw == w && r->ph == h)) { mutex_unlock(VP.mu); return; }
    if (VP.dcap < (size_t)w * h) {
        if (VP.disp) { wipe(VP.disp, VP.dcap * 4); free(VP.disp); VP.disp = NULL; }
        VP.disp = malloc((size_t)w * h * 4);
        VP.dcap = VP.disp ? (size_t)w * h : 0;
        VP.dw = VP.dh = 0;
    }
    if (VP.disp) {
        VP.dw = w; VP.dh = h;
        vp_scale_into(r, VP.disp, VP.dw, VP.dh, VP.bar);
        first = VP.st.frames == 0;
        VP.seq++;
        VP.st.frames = VP.seq;
        r->pw = w; r->ph = h;
    }
    mutex_unlock(VP.mu);
    if (first) win_log("vp: первый кадр %dx%d, окно %dx%d", r->nw, r->nh, w, h);
    if (g_wake) wake_signal(g_wake);
}

/* ---------- скачивание: curl в файл .part ---------- */
static size_t vp_dl_write(char *p, size_t sz, size_t nm, void *u) {
    VpRun *r = u;
    if (atomic_load(&VP.stop) || !r->wf) return 0;
    return fwrite(p, 1, sz * nm, r->wf) == sz * nm ? sz * nm : 0;
}
static int vp_dl_info(void *u, curl_off_t dt, curl_off_t dn, curl_off_t ut, curl_off_t un) {
    (void)dt; (void)dn; (void)ut;
    VpRun *r = u;
    if (atomic_load(&VP.stop)) return 1;
    if (un > 0) {
        int pct = (int)((double)dn * 100 / (double)un + 0.5);
        if (pct > 100) pct = 100;
        i64 now = now_ms();
        if (now - r->dl_pub >= 250 || pct >= 100) {
            r->dl_pub = now;
            mutex_lock(VP.mu);
            VP.st.dl_pct = pct;
            mutex_unlock(VP.mu);
            if (g_wake) wake_signal(g_wake);
        }
    }
    return 0;
}
static bool vp_download(VpRun *r, char *err, size_t errn) {
    /* последняя линия обороны — как у картинок (img.c): только два хоста и только https */
    if (strncmp(VP.url, "https://cdn.discordapp.com/", 27) && strncmp(VP.url, "https://media.discordapp.net/", 29)) {
        snprintf(err, errn, "%s", ui_tr("видео качается только с Discord"));
        return false;
    }
    const char *px = vless_state() == VL_OFF ? "" : vless_proxy_url();
    if (!px) { snprintf(err, errn, "%s", ui_tr("маршрут недоступен: туннель не отвечает")); return false; }
    CURL *e = curl_easy_init();
    if (!e) { snprintf(err, errn, "%s", ui_tr("не удалось начать загрузку")); return false; }
    net_curl_common(e);
    curl_easy_setopt(e, CURLOPT_PROTOCOLS_STR, "https");
    curl_easy_setopt(e, CURLOPT_PROXY, px);
    curl_easy_setopt(e, CURLOPT_NOPROXY, "");
    if (px[0]) curl_easy_setopt(e, CURLOPT_SOCKS5_AUTH, (long)CURLAUTH_BASIC);
    curl_easy_setopt(e, CURLOPT_URL, VP.url);
    curl_easy_setopt(e, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(e, CURLOPT_MAXFILESIZE_LARGE, VP_DL_MAX);
    curl_easy_setopt(e, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(e, CURLOPT_LOW_SPEED_LIMIT, 1L);      /* застыло на месте (меньше 1 байта/с) */
    curl_easy_setopt(e, CURLOPT_LOW_SPEED_TIME, 30L);      /* дольше 30 с — оборвать */
    curl_easy_setopt(e, CURLOPT_WRITEFUNCTION, vp_dl_write);
    curl_easy_setopt(e, CURLOPT_WRITEDATA, r);
    curl_easy_setopt(e, CURLOPT_XFERINFOFUNCTION, vp_dl_info);
    curl_easy_setopt(e, CURLOPT_XFERINFODATA, r);
    curl_easy_setopt(e, CURLOPT_NOPROGRESS, 0L);
    CURLcode rc = curl_easy_perform(e);
    long status = 0;
    if (rc == CURLE_OK) curl_easy_getinfo(e, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_cleanup(e);
    if (r->wf) { fclose(r->wf); r->wf = NULL; }
    if (atomic_load(&VP.stop)) { DeleteFileW(r->wpart); return false; }   /* закрыл плеер: недокачанное — вон */
    if (rc == CURLE_FILESIZE_EXCEEDED) { DeleteFileW(r->wpart); snprintf(err, errn, "%s", ui_tr("видео слишком большое")); return false; }
    if (rc != CURLE_OK) { DeleteFileW(r->wpart); snprintf(err, errn, "%s", ui_tr("видео не загрузилось: нет связи")); return false; }
    if (status != 200) {
        char b[120];
        snprintf(b, sizeof b, ui_tr("видео не загрузилось: HTTP %ld"), status);
        DeleteFileW(r->wpart);
        snprintf(err, errn, "%s", b);
        return false;
    }
    if (!MoveFileExW(r->wpart, VP.wcache, MOVEFILE_REPLACE_EXISTING) || !vp_file_exists(VP.wcache)) {
        snprintf(err, errn, "%s", ui_tr("не удалось сохранить видео"));
        return false;
    }
    mutex_lock(VP.mu);
    VP.st.dl_pct = 100;
    mutex_unlock(VP.mu);
    return true;
}

/* ---------- Media Foundation: открыть файл ---------- */
/* В заголовках MinGW нет: MF_SOURCE_READER_MEDIASOURCE_DURATION (mfreadwrite.h SDK) и
 * inline-хелперы MFGetAttributeSize/MFGetAttributeUINT32 (mfapi.h SDK) — свои. */
static const GUID VP_GUID_SRC_DUR = {0xdb98aee1, 0xd22c, 0x463e, {0xa7, 0x53, 0x79, 0x88, 0xa2, 0xb9, 0xe5, 0xb5}};
static UINT32 vp_attr_u32(IMFAttributes *a, const GUID *k, UINT32 dflt) {
    UINT32 v = 0;
    return SUCCEEDED(IMFAttributes_GetUINT32(a, k, &v)) ? v : dflt;
}
static bool vp_attr_size(IMFAttributes *a, const GUID *k, UINT32 *w, UINT32 *h) {
    UINT64 v = 0;
    if (FAILED(IMFAttributes_GetUINT64(a, k, &v))) return false;
    *w = (UINT32)(v >> 32);
    *h = (UINT32)v;
    return true;
}
static void vp_read_stride(VpRun *r) {
    r->stride = r->vw * 4;
    IMFMediaType *t = NULL;
    if (SUCCEEDED(IMFSourceReader_GetCurrentMediaType(r->rd, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &t))) {
        UINT32 s = 0;
        if (SUCCEEDED(IMFMediaType_GetUINT32(t, &MF_MT_DEFAULT_STRIDE, &s)) && s) r->stride = (int)(INT32)s;
        IMFMediaType_Release(t);
    }
}
/* Аудио-дорожку -> PCM 16 бит (родные частота/каналы; к 48 кГц стерео приведём сами). */
static bool vp_audio_pcm(VpRun *r) {
    IMFMediaType *am = NULL;
    if (FAILED(IMFSourceReader_GetNativeMediaType(r->rd, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, &am))) return false;
    UINT32 rate = vp_attr_u32((IMFAttributes *)am, &MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
    UINT32 ch = vp_attr_u32((IMFAttributes *)am, &MF_MT_AUDIO_NUM_CHANNELS, 2);
    IMFMediaType_Release(am);
    IMFMediaType *at = NULL;
    if (FAILED(MF2.mt(&at))) return false;
    IMFMediaType_SetGUID(at, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
    IMFMediaType_SetGUID(at, &MF_MT_SUBTYPE, &MFAudioFormat_PCM);
    IMFMediaType_SetUINT32(at, &MF_MT_AUDIO_SAMPLES_PER_SECOND, rate);
    IMFMediaType_SetUINT32(at, &MF_MT_AUDIO_NUM_CHANNELS, ch);
    IMFMediaType_SetUINT32(at, &MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    IMFMediaType_SetUINT32(at, &MF_MT_AUDIO_BLOCK_ALIGNMENT, ch * 2);
    IMFMediaType_SetUINT32(at, &MF_MT_AUDIO_AVG_BYTES_PER_SECOND, rate * ch * 2);
    IMFMediaType_SetUINT32(at, &MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
    bool ok = SUCCEEDED(IMFSourceReader_SetStreamSelection(r->rd, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE)) &&
              SUCCEEDED(IMFSourceReader_SetCurrentMediaType(r->rd, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, NULL, at));
    IMFMediaType_Release(at);
    if (!ok) return false;
    r->audio = true;
    r->rate = (int)rate;
    r->ch = (int)ch;
    rs_reset(r);                     /* старт без перемотки: иначе rs_ch остаётся 0 и первый пакет — деление на ноль */
    return true;
}

/* ---------- запасной видео-путь: свой декодер avcodec (когда RGB32 недостижим) ----------
 * Цепочка в vp_mf_open: A) RGB32 + родный размер (обычный путь); B) RGB32 без размера (сам
 * подбирает); C) нативный закодированный тип -> сюда. Первый AU решает, в каком формате пакеты:
 * Annex-B (старт-коды, параметры в самих кадрах — конфиг MF не берём) или длины NAL (конфиг
 * из атрибутов MF: MF_MT_MPEG_SEQUENCE_HEADER либо hvcC/avcC/vpcC в sample description).
 * Кадр -> BGRA своими руками (BT.601 узкий, как gv_px в gui_grid.c). Тест цепочки: mftest_fb.c. */

/* конфиг потока внутри MP4 sample description: бокс = размер(4) + тип(4) */
static const u8 *vp_find_cfg(const u8 *p, UINT32 n, UINT32 *recn) {
    for (UINT32 i = 4; i + 8 <= n; i++) {
        if (!(p[i] == 'h' && p[i + 1] == 'v' && p[i + 2] == 'c' && p[i + 3] == 'C') &&
            !(p[i] == 'a' && p[i + 1] == 'v' && p[i + 2] == 'c' && p[i + 3] == 'C') &&
            !(p[i] == 'v' && p[i + 1] == 'p' && p[i + 2] == 'c' && p[i + 3] == 'C')) continue;
        UINT32 sz = ((UINT32)p[i - 4] << 24) | ((UINT32)p[i - 3] << 16) | ((UINT32)p[i - 2] << 8) | p[i - 1];
        if (sz >= 12 && sz - 8 <= n - (i + 4)) { *recn = sz - 8; return p + i + 4; }
    }
    return NULL;
}
/* кодек по нативному подтипу + конфиг потока; false — кодека нет в сборке (AV1, MPEG-4, ...) */
static bool vp_sw_setup(VpRun *r, IMFMediaType *nm) {
    VpSw *s = &r->sw;
    GUID sub = { 0 };
    if (FAILED(IMFMediaType_GetGUID(nm, &MF_MT_SUBTYPE, &sub))) return false;
    if (!memcmp(&sub, &MFVideoFormat_H264, sizeof sub)) s->id = AV_CODEC_ID_H264;
    else if (!memcmp(&sub, &MFVideoFormat_HEVC, sizeof sub)) s->id = AV_CODEC_ID_HEVC;
    else if (!memcmp(&sub, &MFVideoFormat_VP80, sizeof sub)) s->id = AV_CODEC_ID_VP8;
    else if (!memcmp(&sub, &MFVideoFormat_VP90, sizeof sub)) s->id = AV_CODEC_ID_VP9;
    else return false;
    UINT32 sz = 0;
    if (SUCCEEDED(IMFAttributes_GetBlobSize(nm, &MF_MT_MPEG_SEQUENCE_HEADER, &sz)) && sz && sz < (1u << 20)) {
        s->ex = malloc(sz);
        if (s->ex) {
            UINT32 got = 0;
            if (SUCCEEDED(IMFAttributes_GetBlob(nm, &MF_MT_MPEG_SEQUENCE_HEADER, s->ex, sz, &got))) s->exn = got;
            else { free(s->ex); s->ex = NULL; s->exn = 0; }
        }
    }
    if (!s->ex) {                                /* запасной источник: MP4 sample description (бокс hvcC/avcC/vpcC) */
        UINT32 sd = 0;
        if (SUCCEEDED(IMFAttributes_GetBlobSize(nm, &MF_MT_MPEG4_SAMPLE_DESCRIPTION, &sd)) && sd && sd < (1u << 20)) {
            u8 *b = malloc(sd);
            UINT32 got = 0;
            if (b && SUCCEEDED(IMFAttributes_GetBlob(nm, &MF_MT_MPEG4_SAMPLE_DESCRIPTION, b, sd, &got))) {
                UINT32 rn = 0;
                const u8 *rec = vp_find_cfg(b, got, &rn);
                if (rec && rn && (s->ex = malloc(rn))) { memcpy(s->ex, rec, rn); s->exn = rn; }
            }
            free(b);
        }
    }
    return true;
}
static void vp_sw_free(VpSw *s) {
    av_frame_free(&s->fr);
    av_packet_free(&s->pk);
    avcodec_free_context(&s->ctx);
    if (s->pad) { wipe(s->pad, s->padn); free(s->pad); s->pad = NULL; s->padn = 0; }
    if (s->ex) { wipe(s->ex, s->exn); free(s->ex); s->ex = NULL; s->exn = 0; }
}
/* длины NAL сходятся точно -> пакеты с длиными (конфиг из файла); иначе — не те байты */
static bool vp_lenpref_ok(const u8 *p, UINT32 n) {
    UINT32 off = 0;
    while (off + 4 <= n) {
        UINT32 L = ((UINT32)p[off] << 24) | ((UINT32)p[off + 1] << 16) | ((UINT32)p[off + 2] << 8) | p[off + 3];
        if (L < 2 || L > n - off - 4) return false;
        off += 4 + L;
    }
    return off == n;
}
static u32 vp_px601(int yv, int u, int v) {
    int c = 298 * (yv - 16), d = u - 128, e = v - 128;
    int R = (c + 409 * e + 128) >> 8, G = (c - 100 * d - 208 * e + 128) >> 8, B = (c + 516 * d + 128) >> 8;
    if (R < 0) R = 0;
    if (R > 255) R = 255;
    if (G < 0) G = 0;
    if (G > 255) G = 255;
    if (B < 0) B = 0;
    if (B > 255) B = 255;
    return 0xff000000u | (u32)R << 16 | (u32)G << 8 | (u32)B;
}
/* кадр декодера -> нативный буфер (BGRA). Набор: 420/422/444, 8/10 бит и NV12 — всё, что
 * отдают декодеры h264/hevc/vp8/vp9; иного формата кадр пропускается (не ошибка). */
static bool vp_sw_convert(VpRun *r, const AVFrame *f) {
    int w = f->width, h = f->height, fmt = f->format;
    if (w < 1 || h < 1 || w > 4096 || h > 4096) return false;
    int cx = 2, cy = 2, sh10 = 0;                /* субдискретизация хромы; 2 — 10 бит (>>2) */
    bool nv = fmt == AV_PIX_FMT_NV12;
    if (!nv) {
        if (fmt == AV_PIX_FMT_YUV420P || fmt == AV_PIX_FMT_YUVJ420P) { }
        else if (fmt == AV_PIX_FMT_YUV420P10LE) sh10 = 2;
        else if (fmt == AV_PIX_FMT_YUV422P) cy = 1;
        else if (fmt == AV_PIX_FMT_YUV444P) { cx = 1; cy = 1; }
        else if (fmt == AV_PIX_FMT_YUV422P10LE) { cy = 1; sh10 = 2; }
        else if (fmt == AV_PIX_FMT_YUV444P10LE) { cx = 1; cy = 1; sh10 = 2; }
        else return false;
    }
    size_t need = (size_t)w * h;
    if (r->ncap < need) {
        if (r->nat) { wipe(r->nat, r->ncap * 4); free(r->nat); r->nat = NULL; }
        r->nat = malloc(need * 4);
        r->ncap = r->nat ? need : 0;
        r->nw = r->nh = 0;
    }
    if (!r->nat) return false;
    int ys = f->linesize[0], us = f->linesize[1], vs = f->linesize[2];
    for (int y = 0; y < h; y++) {
        const u8 *yrow = f->data[0] + (size_t)y * ys;
        const u8 *uv12 = nv ? f->data[1] + (size_t)(y / cy) * us : NULL;
        const u8 *urow = nv ? NULL : f->data[1] + (size_t)(y / cy) * us;
        const u8 *vrow = nv ? NULL : f->data[2] + (size_t)(y / cy) * vs;
        u32 *dst = r->nat + (size_t)y * w;
        for (int x = 0; x < w; x++) {
            int yv = sh10 ? ((const u16 *)yrow)[x] >> sh10 : yrow[x];
            int u, v, k = x / cx;
            if (nv) { u = uv12[k * 2]; v = uv12[k * 2 + 1]; }
            else if (sh10) { u = ((const u16 *)urow)[k] >> sh10; v = ((const u16 *)vrow)[k] >> sh10; }
            else { u = urow[k]; v = vrow[k]; }
            dst[x] = vp_px601(yv, u, v);
        }
    }
    r->nw = w; r->nh = h;
    r->pw = 0;                                   /* новый кадр — перерисовать, даже размер тот же */
    return true;
}
/* один закодированный AU -> декодер -> BGRA. false — кадр пока не вышел (буферизация) или ошибка. */
static bool vp_sw_feed(VpRun *r, const u8 *p, DWORD len) {
    VpSw *s = &r->sw;
    if (!len || s->dead) return false;
    if (!s->ctx) {
        /* формат пакетов по первому AU: Annex-B (старт-коды и длины не сходятся) или длины NAL */
        bool sc0 = len >= 4 && p[0] == 0 && p[1] == 0 && (p[2] == 1 || (p[2] == 0 && p[3] == 1));
        bool annexb = sc0 && !vp_lenpref_ok(p, len);
        const AVCodec *c = avcodec_find_decoder(s->id);
        if (!c || !(s->ctx = avcodec_alloc_context3(c))) {
            win_log("vp dec: декодер кодек=%d не найден", s->id);
            s->dead = true; r->video_eof = true; return false;
        }
        s->ctx->thread_count = 1;
        s->ctx->max_pixels = 4096 * 4096;
        if (!annexb && s->ex && s->exn) {        /* Annex-B: параметры в кадрах, чужой конфиг ломает декодер */
            s->ctx->extradata = av_malloc(s->exn + AV_INPUT_BUFFER_PADDING_SIZE);
            if (s->ctx->extradata) {
                memcpy(s->ctx->extradata, s->ex, s->exn);
                memset(s->ctx->extradata + s->exn, 0, AV_INPUT_BUFFER_PADDING_SIZE);
                s->ctx->extradata_size = (int)s->exn;
            }
        }
        if (avcodec_open2(s->ctx, c, NULL) < 0 ||
            !(s->pk = av_packet_alloc()) || !(s->fr = av_frame_alloc())) {
            win_log("vp dec: avcodec_open2 кодек=%d annexb=%d ex=%u не прошло", s->id, annexb ? 1 : 0, (unsigned)s->exn);
            vp_sw_free(s);
            s->dead = true; r->video_eof = true; return false;
        }
        win_log("vp dec: кодек=%d annexb=%d ex=%u первый AU %lu Б", s->id, annexb ? 1 : 0, (unsigned)s->exn, (unsigned long)len);
    }
    if ((size_t)len + AV_INPUT_BUFFER_PADDING_SIZE > s->padn) {   /* своя копия: у avcodec своя жизнь */
        free(s->pad);
        s->pad = malloc((size_t)len + AV_INPUT_BUFFER_PADDING_SIZE);
        s->padn = s->pad ? (size_t)len + AV_INPUT_BUFFER_PADDING_SIZE : 0;
    }
    if (!s->pad) { s->dead = true; r->video_eof = true; return false; }
    memcpy(s->pad, p, len);
    memset(s->pad + len, 0, AV_INPUT_BUFFER_PADDING_SIZE);
    s->pk->data = s->pad;
    s->pk->size = (int)len;
    int er = avcodec_send_packet(s->ctx, s->pk);
    s->pk->data = NULL;
    s->pk->size = 0;
    if (er < 0) {                                /* испорченный AU пропускаем; пачка из трёх — поток не наш */
        if (s->fails < 3) win_log("vp dec: send=%d cnt=%d len=%lu", er, s->fails + 1, (unsigned long)len);
        if (++s->fails >= 3) {
            s->dead = true; r->video_eof = true;
            win_log("vp dec: поток не декодируется — видео остановлено");
        }
        return false;
    }
    s->fails = 0;
    bool shown = false;
    while (avcodec_receive_frame(s->ctx, s->fr) == 0) {
        if (vp_sw_convert(r, s->fr)) shown = true;
        else {
            static i64 lg;                        /* формат не в наборе: раз в секунду, не на каждый кадр */
            i64 t2 = now_ms();
            if (t2 - lg > 1000) { lg = t2; win_log("vp dec: формат кадра %d %dx%d не в наборе", s->fr->format, s->fr->width, s->fr->height); }
        }
        av_frame_unref(s->fr);
    }
    return shown;
}
/* конец потока: снять кадры, которые декодер держит с B-задержкой (иначе хвост видео не показан) */
static bool vp_sw_drain(VpRun *r) {
    VpSw *s = &r->sw;
    if (!s->ctx || s->dead) return false;
    avcodec_send_packet(s->ctx, NULL);
    bool shown = false;
    while (avcodec_receive_frame(s->ctx, s->fr) == 0) {
        if (vp_sw_convert(r, s->fr)) shown = true;
        av_frame_unref(s->fr);
    }
    return shown;
}
/* ---------- длительность по контейнеру файла ----------
 * Media Foundation у скачанного файла не отдаёт MF_PD_DURATION (MF_E_ATTRIBUTENOTFOUND),
 * поэтому читаем её из самого файла: MP4/M4A/MOV (mvhd), MP3 (заголовок кадра), WAV (data и
 * byte rate), FLAC (STREAMINFO), OGG (гранула последней страницы). 0 - не разобрали. */
static u32 fbe32(const u8 *p) { return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]; }
static u64 fbe64(const u8 *p) { return (u64)fbe32(p) << 32 | fbe32(p + 4); }
static u32 fle32(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }
static i64 dur_mp4(const u8 *b, size_t n) {
    for (size_t i = 0; i + 32 < n; i++) {
        if (memcmp(b + i, "mvhd", 4)) continue;
        const u8 *p = b + i + 4;
        if (p[0] == 1) {
            u32 ts = fbe32(p + 20);
            u64 du = fbe64(p + 24);
            return ts ? (i64)(du * 1000 / ts) : 0;
        }
        u32 ts = fbe32(p + 12), du = fbe32(p + 16);
        return ts ? (i64)du * 1000 / ts : 0;
    }
    return 0;
}
static i64 dur_mp3(const u8 *b, size_t n, long long fsz) {
    size_t p = 0;
    if (n >= 10 && !memcmp(b, "ID3", 3))
        p = 10 + (((size_t)b[6] & 0x7f) << 21 | ((size_t)b[7] & 0x7f) << 14 | ((size_t)b[8] & 0x7f) << 7 | ((size_t)b[9] & 0x7f));
    while (p + 4 < n && !(b[p] == 0xFF && (b[p + 1] & 0xE0) == 0xE0)) p++;
    if (p + 4 >= n) return 0;
    int ver = (b[p + 1] >> 3) & 3, layer = (b[p + 1] >> 1) & 3, bri = (b[p + 2] >> 4) & 0xF, sri = (b[p + 2] >> 2) & 3;
    static const int srtab[3][3] = { { 44100, 48000, 32000 }, { 22050, 24000, 16000 }, { 11025, 12000, 8000 } };
    int vi = ver == 3 ? 0 : ver == 2 ? 1 : 2;
    int rate = sri < 3 ? srtab[vi][sri] : 0;
    static const int br_v1l3[] = { 0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0 };
    if (!rate || layer != 1 || bri <= 0 || bri >= 15) return 0;
    int mono = (b[p + 3] >> 6) == 3;
    size_t side = ver == 3 ? (mono ? 17u : 32u) : (mono ? 9u : 17u);
    size_t xo = p + 4 + side;
    if (xo + 12 < n && (!memcmp(b + xo, "Xing", 4) || !memcmp(b + xo, "Info", 4))) {
        /* VBR-заголовок: число кадров даёт точную длительность */
        u32 flags = fbe32(b + xo + 4);
        if ((flags & 1) && xo + 12 < n) {
            u32 frames = fbe32(b + xo + 8);
            int spf = ver == 3 ? 1152 : 576;
            if (frames) return (i64)frames * spf * 1000 / rate;
        }
    }
    if (ver != 3) return 0;
    int kbps = br_v1l3[bri];
    long long data = fsz - (long long)p;
    return data > 0 ? (i64)(data * 8 / kbps) : 0;   /* байты*8/кбит = мс (CBR-оценка) */
}
static i64 dur_wav(const u8 *b, size_t n) {
    if (n < 44 || memcmp(b, "RIFF", 4) || memcmp(b + 8, "WAVE", 4)) return 0;
    u32 brate = 0, dsz = 0;
    for (size_t i = 12; i + 8 < n; ) {
        u32 sz = fle32(b + i + 4);
        if (!memcmp(b + i, "fmt ", 4) && i + 24 <= n) brate = fle32(b + i + 20);
        else if (!memcmp(b + i, "data", 4)) { dsz = sz; break; }
        i += 8 + (size_t)sz + (sz & 1);
    }
    return brate && dsz ? (i64)dsz * 1000 / brate : 0;
}
static i64 dur_flac(const u8 *b, size_t n) {
    if (n < 42 || memcmp(b, "fLaC", 4)) return 0;
    const u8 *p = b + 8;                          /* за заголовком блока STREAMINFO — 34 байта данных */
    u32 rate = ((u32)p[10] << 12 | (u32)p[11] << 4 | (u32)p[12] >> 4);
    u64 samples = ((u64)(p[13] & 0xF) << 32) | fbe32(p + 14);
    return rate && samples ? (i64)(samples * 1000 / rate) : 0;
}
static i64 dur_ogg(const u8 *head, size_t hn, const u8 *tail, size_t tn) {
    if (hn < 16 || memcmp(head, "OggS", 4)) return 0;
    u32 rate = 0;
    if (head[28] == 'O' && head[29] == 'p' && head[30] == 'u' && head[31] == 's') rate = 48000;   /* Opus всегда 48 кГц */
    else if (hn > 40 && !memcmp(head + 28, "\x01vorbis", 7)) rate = fle32(head + 40);
    if (!rate) return 0;
    for (size_t i = tn; i >= 4; i--) {             // последняя страница Ogg
        if (memcmp(tail + i - 4, "OggS", 4)) continue;
        if (i - 4 + 14 > tn) continue;
        u64 gran = (u64)tail[i + 2] | (u64)tail[i + 3] << 8 | (u64)tail[i + 4] << 16 | (u64)tail[i + 5] << 24 |
                   (u64)tail[i + 6] << 32 | (u64)tail[i + 7] << 40 | (u64)tail[i + 8] << 48 | (u64)tail[i + 9] << 56;
        return gran ? (i64)(gran * 1000 / rate) : 0;
    }
    return 0;
}
static i64 vp_dur_file(const wchar_t *path) {
    FILE *f = _wfopen(path, L"rb");
    if (!f) return 0;
    _fseeki64(f, 0, SEEK_END);
    long long fsz = _ftelli64(f);
    _fseeki64(f, 0, SEEK_SET);
    size_t hmax = fsz > 0 && fsz < (long long)(64 * 1024) ? (size_t)fsz : (64 * 1024);
    u8 *head = (u8 *)malloc(hmax ? hmax : 1);   /* на время проверки, не BSS: после free/trim — системе */
    if (!head) { fclose(f); return 0; }
    size_t n = fread(head, 1, hmax, f);
    i64 dur = 0;
    if (n >= 12 && !memcmp(head + 4, "ftyp", 4)) {
        dur = dur_mp4(head, n);
        if (!dur && fsz > (long long)n) {         /* moov бывает в конце файла */
            long long tail = fsz > (1 << 20) ? fsz - (1 << 20) : 0;
            _fseeki64(f, tail, SEEK_SET);
            u8 *tb = (u8 *)malloc((size_t)(fsz - tail));
            if (tb) {
                size_t tn = fread(tb, 1, (size_t)(fsz - tail), f);
                dur = dur_mp4(tb, tn);
                free(tb);
            }
        }
    } else if (n >= 10 && (!memcmp(head, "ID3", 3) || (head[0] == 0xFF && (head[1] & 0xE0) == 0xE0))) {
        dur = dur_mp3(head, n, fsz);
    } else if (n >= 12 && !memcmp(head, "RIFF", 4)) dur = dur_wav(head, n);
    else if (n >= 4 && !memcmp(head, "fLaC", 4)) dur = dur_flac(head, n);
    else if (n >= 4 && !memcmp(head, "OggS", 4)) {
        size_t tmax = fsz > 0 && fsz < (long long)(64 * 1024) ? (size_t)fsz : (64 * 1024);
        u8 *tail = (u8 *)malloc(tmax ? tmax : 1);
        if (tail) {
            long long tp = fsz > (long long)tmax ? fsz - (long long)tmax : 0;
            _fseeki64(f, tp, SEEK_SET);
            size_t tn = fread(tail, 1, tmax, f);
            dur = dur_ogg(head, n, tail, tn);
            free(tail);
        }
    }
    free(head);
    fclose(f);
    return dur;
}

static bool vp_mf_open(VpRun *r, char *err, size_t errn) {
    if (!mf2_load()) { snprintf(err, errn, "%s", ui_tr("Media Foundation недоступна")); return false; }
    HRESULT ci = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    r->com = SUCCEEDED(ci);
    /* сокеты уже подняты сетью — MF их инициализировать не должна (NOSOCKET);
     * проверено mftest.c на реальном MP4: LITE и NOSOCKET ведут себя одинаково, дело не в этом */
    if (FAILED(MF2.startup(MF_VERSION, MFSTARTUP_NOSOCKET))) { snprintf(err, errn, "%s", ui_tr("Media Foundation недоступна")); return false; }
    r->mf = true;                                /* старт был — обязателен MFShutdown в конце потока */
    /* ЗДЕСЬ была причина «формат видео не поддерживается системой» на любом файле (mftest.c):
     * ридер без атрибутов НЕ вставляет видеопроцессор, и RGB32 недостижим — декодер отдаёт NV12.
     * ENABLE_ADVANCED_VIDEO_PROCESSING разрешает конвертер (и масштабирование) в ридере. */
    IMFAttributes *ra = NULL;
    if (FAILED(MF2.attr(&ra)) ||
        FAILED(IMFAttributes_SetUINT32(ra, &MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE))) {
        snprintf(err, errn, "%s", ui_tr("Media Foundation недоступна"));
        return false;
    }
    HRESULT ru = MF2.reader_url(VP.wcache, ra, &r->rd);
    IMFAttributes_Release(ra);
    if (FAILED(ru)) { snprintf(err, errn, "%s", ui_tr("файл видео не открылся")); return false; }
    /* длительность источника: MF отдаёт то VT_I8, то VT_UI8 — принимаем оба (иначе всегда 0) */
    PROPVARIANT v;
    PropVariantInit(&v);
    HRESULT dhr = IMFSourceReader_GetPresentationAttribute(r->rd, (DWORD)MF_SOURCE_READER_MEDIASOURCE, &VP_GUID_SRC_DUR, &v);
    win_log("vp dur: hr=%08lx vt=%d q=%lld", (unsigned long)dhr, (int)v.vt, (long long)v.uhVal.QuadPart);
    if (SUCCEEDED(dhr) && (v.vt == VT_I8 || v.vt == VT_UI8))
        r->dur_ms = (i64)(v.uhVal.QuadPart / 10000);
    PropVariantClear(&v);
    if (r->dur_ms <= 0) {
        r->dur_ms = vp_dur_file(VP.wcache);
        win_log("vp dur file: %lldms", (long long)r->dur_ms);
    }
    IMFSourceReader_SetStreamSelection(r->rd, (DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    /* видео -> RGB32: конвертер Source Reader вставит сам (родные форматы: NV12 и т.п.) */
    IMFMediaType *nm = NULL;
    if (FAILED(IMFSourceReader_GetNativeMediaType(r->rd, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &nm))) {
        /* песня (mp3/wav/m4a/flac/...): видеодорожки нет — играем только звук, экрана не будет */
        r->vw = r->vh = 0;
        r->stride = 0;
        r->video_eof = true;                 /* читать видео в потоке не пытаемся */
        r->audio = false;
        if (!vp_audio_pcm(r)) { snprintf(err, errn, "%s", ui_tr("звук файла не поддерживается системой")); return false; }
        return true;
    }
    UINT32 w = 0, h = 0;
    vp_attr_size((IMFAttributes *)nm, &MF_MT_FRAME_SIZE, &w, &h);
    if (!w || !h || w > 4096 || h > 4096) { IMFMediaType_Release(nm); snprintf(err, errn, "%s", ui_tr("видео повреждено или кодек не поддерживается")); return false; }
    /* A: RGB32 + родный размер: конвертер Source Reader вставит сам (NV12 и т.п.) */
    char chain = 'A';
    IMFMediaType *t = NULL;
    if (FAILED(MF2.mt(&t))) { IMFMediaType_Release(nm); snprintf(err, errn, "%s", ui_tr("Media Foundation недоступна")); return false; }
    IMFMediaType_SetGUID(t, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
    IMFMediaType_SetGUID(t, &MF_MT_SUBTYPE, &MFVideoFormat_RGB32);
    IMFMediaType_SetUINT64(t, &MF_MT_FRAME_SIZE, ((UINT64)w << 32) | h);
    IMFMediaType_SetUINT32(t, &MF_MT_DEFAULT_STRIDE, w * 4);
    IMFMediaType_SetUINT32(t, &MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
    HRESULT hr = IMFSourceReader_SetCurrentMediaType(r->rd, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, t);
    IMFMediaType_Release(t);
    if (FAILED(hr)) {
        win_log("vp open: A RGB32+%ux%u hr=0x%08lX -> B", w, h, (unsigned long)hr);
        /* B: RGB32 без размера — системный конвертер подбирает сам (кроп/поворот/свой формат) */
        t = NULL;
        if (SUCCEEDED(MF2.mt(&t))) {
            IMFMediaType_SetGUID(t, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
            IMFMediaType_SetGUID(t, &MF_MT_SUBTYPE, &MFVideoFormat_RGB32);
            hr = IMFSourceReader_SetCurrentMediaType(r->rd, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, t);
            IMFMediaType_Release(t);
        }
        if (FAILED(hr)) win_log("vp open: B RGB32 hr=0x%08lX -> C", (unsigned long)hr);
        else chain = 'B';
        if (SUCCEEDED(hr)) {                     /* фактический размер после согласования */
            UINT32 w2 = 0, h2 = 0;
            IMFMediaType *ct = NULL;
            if (SUCCEEDED(IMFSourceReader_GetCurrentMediaType(r->rd, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &ct))) {
                vp_attr_size((IMFAttributes *)ct, &MF_MT_FRAME_SIZE, &w2, &h2);
                IMFMediaType_Release(ct);
            }
            if (w2 && h2 && w2 <= 4096 && h2 <= 4096) { w = w2; h = h2; }
            else hr = E_FAIL;                     /* размер не согласован — дальше запасной путь */
        }
    }
    bool sw = false;
    if (FAILED(hr)) {
        /* C: нативный закодированный формат -> свой декодер avcodec. Так бывает, когда системе
         * нет чему конвертировать в RGB32 (нет декодера HEVC — 0xC00D5212, mftest_fb.c), а сами
         * кадры читаются: ошибка «формат видео не поддерживается системой» на таких файлах была
         * ложной. */
        IMFMediaType *nt = NULL;
        if (SUCCEEDED(MF2.mt(&nt)) &&
            SUCCEEDED(IMFAttributes_CopyAllItems((IMFAttributes *)nm, (IMFAttributes *)nt)))
            hr = IMFSourceReader_SetCurrentMediaType(r->rd, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, nt);
        if (nt) IMFMediaType_Release(nt);
        sw = SUCCEEDED(hr) && vp_sw_setup(r, nm);
        if (!sw) {
            win_log("vp open: C отказ hr=0x%08lX кодек=%d", (unsigned long)hr, r->sw.id);
            IMFMediaType_Release(nm);
            snprintf(err, errn, "%s", ui_tr("формат видео не поддерживается системой"));
            return false;
        }
        av_log_set_level(AV_LOG_QUIET);           /* ругань декодера в журнал не пишем (как в viddec.c) */
    }
    IMFMediaType_Release(nm);
    IMFSourceReader_SetStreamSelection(r->rd, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
    r->vw = (int)w; r->vh = (int)h;
    r->sw_mode = sw;
    if (!sw) vp_read_stride(r);
    /* аудио -> PCM 16 бит (родные частота/каналы; к 48 кГц стерео приведём сами); нет звука — играть без него */
    r->audio = vp_audio_pcm(r);
    win_log("vp open: chain=%c %dx%d dur=%lldms audio=%d sw=%d ex=%u",
            sw ? 'C' : chain, r->vw, r->vh, (long long)r->dur_ms, r->audio ? 1 : 0, sw ? 1 : 0,
            (unsigned)r->sw.exn);
    return true;
}

/* Кадр-сэмпл -> нативный буфер (BGRA, альфа 0xff; строки с учётом знака stride). */
static bool vp_sample_pixels(VpRun *r, IMFSample *smp) {
    IMFMediaBuffer *buf = NULL;
    if (FAILED(IMFSample_ConvertToContiguousBuffer(smp, &buf))) return false;
    BYTE *p = NULL;
    DWORD len = 0;
    bool ok = false;
    if (SUCCEEDED(IMFMediaBuffer_Lock(buf, &p, NULL, &len))) {
        if (r->sw_mode) {
            ok = vp_sw_feed(r, p, len);          /* закодированный AU -> свой декодер -> BGRA */
        } else {
            int sw = r->vw, sh = r->vh;
            size_t need = (size_t)sw * sh;
            if (r->ncap < need) {
                if (r->nat) { wipe(r->nat, r->ncap * 4); free(r->nat); r->nat = NULL; }
                r->nat = malloc(need * 4);
                r->ncap = r->nat ? need : 0;
                r->nw = r->nh = 0;
            }
            if (r->nat && len >= (DWORD)(sw * 4)) {
                int st = r->stride == 0 ? sw * 4 : r->stride;
                int step = st >= 0 ? st : -st;
                /* весь кадр целиком: короткий сэмпл (битый хвост файла) — читали бы мимо буфера
                 * и рисовали мусор — «артефакты» в конце видео */
                if ((i64)step * sh <= (i64)len) {
                    for (int y = 0; y < sh; y++) {
                        const u8 *src = p + (st >= 0 ? (size_t)y * st : (size_t)(-st) * (size_t)(sh - 1 - y));
                        u32 *dst = r->nat + (size_t)y * sw;
                        const u32 *s4 = (const u32 *)src;
                        for (int x = 0; x < sw; x++) dst[x] = s4[x] | 0xff000000u;   /* RGB32: B,G,R,X — порядок байт тот же */
                    }
                    r->nw = sw; r->nh = sh;
                    r->pw = 0;                       /* новый кадр — перерисовать, даже размер тот же */
                    ok = true;
                } else {
                    static i64 lg;                   /* битый хвост: раз в секунду, не на каждый сэмпл */
                    i64 t2 = now_ms();
                    if (t2 - lg > 1000) { lg = t2; win_log("vp: короткий сэмпл len=%lu need=%d", (unsigned long)len, step * sh); }
                }
            }
        }
        IMFMediaBuffer_Unlock(buf);
    }
    IMFMediaBuffer_Release(buf);
    return ok;
}

/* ---------- темп ---------- */
static i64 vp_playhead(VpRun *r) {
    if (r->tail || !r->audio || !r->au) {        /* после конца звука, без звука или без устройства — часы от старта */
        if (r->paused) return r->frozen;
        return r->startpos + (now_ms() - r->wall0);
    }
    if (!r->started) return r->startpos;
    return r->base_ms + (r->played - (i64)audio_render_queued(r->au)) / 48;
}

/* Пакет аудио -> кольцо. */
static void vp_audio_packet(VpRun *r, bool *eof) {
    DWORD fl = 0;
    LONGLONG pts = 0;
    IMFSample *s = NULL;
    HRESULT hr = IMFSourceReader_ReadSample(r->rd, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, NULL, &fl, &pts, &s);
    if (FAILED(hr)) { win_log("vp audio: ReadSample hr=0x%08lX", (unsigned long)hr); *eof = true; return; }
    if (fl & MF_SOURCE_READERF_ENDOFSTREAM) { win_log("vp audio: EOF pts=%lldms", (long long)pts / 10000); *eof = true; }
    if (!s) return;
    i64 pms = (i64)pts / 10000;
    if (r->base_ms < 0 && pms >= r->floor_ms - 150) r->base_ms = pms;   /* после поиска: раньше цели — мимо */
    if (r->base_ms >= 0) {
        IMFMediaBuffer *buf = NULL;
        if (SUCCEEDED(IMFSample_ConvertToContiguousBuffer(s, &buf))) {
            BYTE *p = NULL;
            DWORD len = 0;
            if (SUCCEEDED(IMFMediaBuffer_Lock(buf, &p, NULL, &len))) {
                rs_feed(r, (const int16_t *)p, len / 2);
                IMFMediaBuffer_Unlock(buf);
            }
            IMFMediaBuffer_Release(buf);
        }
    }
    IMFSample_Release(s);
}

static bool vp_do_seek(VpRun *r, i64 target_ms) {
    if (target_ms < 0) target_ms = 0;
    if (r->dur_ms > 0 && target_ms > r->dur_ms) target_ms = r->dur_ms;
    PROPVARIANT v;
    PropVariantInit(&v);
    v.vt = VT_I8;
    v.hVal.QuadPart = target_ms * 10000;
    HRESULT hr = IMFSourceReader_SetCurrentPosition(r->rd, &GUID_NULL, &v);
    PropVariantClear(&v);
    if (FAILED(hr)) { win_log("vp seek: -> %lldms hr=0x%08lX", (long long)target_ms, (unsigned long)hr); return false; }
    win_log("vp seek: -> %lldms", (long long)target_ms);
    if (r->pending) { IMFSample_Release(r->pending); r->pending = NULL; }
    if (r->sw.ctx) avcodec_flush_buffers(r->sw.ctx);   /* запасной путь: новый отрезок — без старого состояния */
    r->sw.fails = 0;
    r->arh = r->arn = 0;
    rs_reset(r);
    r->base_ms = -1;
    r->floor_ms = target_ms;
    r->played = 0;
    r->started = false;
    r->audio_eof = r->video_eof = false;
    r->startpos = target_ms;
    r->wall0 = now_ms();
    return true;
}

/* Громкость на кусок PCM: плавный переход (клик не слышен), 0 — тишина, 100 — как есть. */
static void vp_gain_apply(int16_t *st, int frames, float *gain, float target) {
    if (frames <= 0) return;
    float cur = *gain;
    if (cur == target) {
        if (target == 1.0f) return;
        if (target <= 0.0f) { memset(st, 0, (size_t)frames * 2 * sizeof *st); return; }
        for (int i = 0; i < frames * 2; i++) {
            float x = st[i] * target;
            int v = (int)(x >= 0 ? x + 0.5f : x - 0.5f);
            st[i] = (int16_t)(v < -32768 ? -32768 : v > 32767 ? 32767 : v);
        }
        return;
    }
    float step = (target - cur) / (float)frames;
    for (int i = 0; i < frames; i++) {
        cur += step;
        for (int c = 0; c < 2; c++) {
            float x = st[i * 2 + c] * cur;
            int v = (int)(x >= 0 ? x + 0.5f : x - 0.5f);
            st[i * 2 + c] = (int16_t)(v < -32768 ? -32768 : v > 32767 ? 32767 : v);
        }
    }
    *gain = target;
}

/* ---------- поток плеера ---------- */
static int vp_thread(void *arg) {
    (void)arg;
    thread_audio_priority();
    VpRun r;
    memset(&r, 0, sizeof r);
    r.aring = malloc(VP_ARING * 2 * sizeof(int16_t));
    mutex_lock(VP.mu);
    r.gain = VP.vol / 100.0f;
    mutex_unlock(VP.mu);
    char err[160] = "";
    bool demo = O.demo;
    if (demo) {
        r.dur_ms = 30000;
        r.wall0 = now_ms();                      /* часы узора — от старта потока, иначе pos улетает */
    } else if (!r.aring) {
        snprintf(err, sizeof err, "%s", ui_tr("не хватило памяти под плеер"));
    } else {
        bool cached;
        mutex_lock(VP.mu);
        cached = VP.wcache[0] && vp_file_exists(VP.wcache);
        mutex_unlock(VP.mu);
        if (!cached) {
            wchar_t wpart[300];
            mutex_lock(VP.mu);
            VP.st.phase = VP_DL;
            VP.st.dl_pct = -1;
            _snwprintf(wpart, 299, L"%s.part", VP.wcache);
            wpart[299] = 0;
            mutex_unlock(VP.mu);
            memcpy(r.wpart, wpart, sizeof r.wpart);
            r.wf = _wfopen(wpart, L"wb");
            if (!r.wf) snprintf(err, sizeof err, "%s", ui_tr("не удалось создать файл во временной папке"));
            else if (vp_download(&r, err, sizeof err)) {
                mutex_lock(VP.mu);
                VP.st.phase = VP_OPEN;
                mutex_unlock(VP.mu);
                if (g_wake) wake_signal(g_wake);
                if (!vp_mf_open(&r, err, sizeof err)) { /* err заполнен */ }
            }
        } else {
            mutex_lock(VP.mu);
            VP.st.phase = VP_OPEN;
            mutex_unlock(VP.mu);
            if (!vp_mf_open(&r, err, sizeof err)) { /* err заполнен */ }
        }
    }
    Audio *au = NULL;
    if (r.audio && !demo && !g_audio_fake) {
        char aerr[128] = "";
        au = audio_open_out(NULL, aerr, sizeof aerr);
        if (!au) r.audio = false;                /* играть без звука */
    }
    r.au = au;                                   /* vp_playhead считает отставание устройства; без этого — SIGSEGV (а=0x0) */
    bool ok = demo || (err[0] == 0 && r.rd);
    if (ok) {
        mutex_lock(VP.mu);
        VP.st.phase = VP_PLAY;
        VP.st.dur_ms = r.dur_ms;
        VP.st.audio = r.audio && (au || demo);
        VP.st.novideo = !demo && r.rd && r.vw == 0;   /* песня без видеодорожки */
        VP.st.pos_ms = 0;
        mutex_unlock(VP.mu);
        if (g_wake) wake_signal(g_wake);
        i64 last_pub = 0;
        while (!atomic_load(&VP.stop)) {
            /* заявки ui: поиск и пауза */
            mutex_lock(VP.mu);
            bool sreq = VP.seek_req;
            i64 sms = VP.seek_ms;
            bool p = VP.paused;
            VP.seek_req = false;
            mutex_unlock(VP.mu);
            if (sreq) {
                if (demo) { r.startpos = sms > r.dur_ms ? r.dur_ms : sms; r.wall0 = now_ms(); }
                else vp_do_seek(&r, sms);
                if (r.paused) r.frozen = sms;        /* перемотка в паузе: показываем новое место */
                if (r.done) {
                    r.done = false;
                    mutex_lock(VP.mu);
                    VP.st.phase = VP_PLAY;
                    mutex_unlock(VP.mu);
                }
            }
            if (p != r.paused) {
                if (p) r.frozen = vp_playhead(&r);
                else if (demo || !r.audio || r.tail) { r.wall0 = now_ms(); r.startpos = r.frozen; }
                r.paused = p;
                mutex_lock(VP.mu);
                if (VP.st.phase == VP_PLAY || VP.st.phase == VP_PAUSE) VP.st.phase = p ? VP_PAUSE : VP_PLAY;
                mutex_unlock(VP.mu);
            }
            if (r.paused) {
                i64 now2 = now_ms();
                if (!r.done && now2 - last_pub >= 250) {
                    last_pub = now2;
                    i64 pp = vp_playhead(&r);
                    if (r.dur_ms > 0 && pp > r.dur_ms) pp = r.dur_ms;   /* за концом не считаем: устройство доигрывает хвост */
                    if (pp < 0) pp = 0;
                    mutex_lock(VP.mu);
                    VP.st.pos_ms = pp;
                    mutex_unlock(VP.mu);
                    if (g_wake) wake_signal(g_wake);
                }
                plat_wait(NULL, 0, 20);
                continue;
            }
            if (demo) {
                /* --demo: узор по часам, сети и звука нет */
                i64 pos = r.startpos + (now_ms() - r.wall0);
                if (pos >= r.dur_ms) {
                    if (!r.done) {
                        r.done = true;
                        mutex_lock(VP.mu);
                        VP.st.phase = VP_DONE;
                        VP.st.pos_ms = r.dur_ms;
                        mutex_unlock(VP.mu);
                        if (g_wake) wake_signal(g_wake);
                    }
                    plat_wait(NULL, 0, 20);
                    continue;
                }
                mutex_lock(VP.mu);
                int w = VP.want_w, h = VP.want_h;
                mutex_unlock(VP.mu);
                if (w >= 8 && h >= 4) {
                    if (r.ncap < (size_t)w * h) {
                        if (r.nat) { wipe(r.nat, r.ncap * 4); free(r.nat); r.nat = NULL; }
                        r.nat = malloc((size_t)w * h * 4);
                        r.ncap = r.nat ? (size_t)w * h : 0;
                        r.nw = r.nh = 0;
                    }
                    if (r.nat) {
                        double t = pos / 1000.0;
                        int cx = (int)(w * (0.5 + 0.35 * sin(t * 1.1))), cy = (int)(h * (0.5 + 0.32 * cos(t * 0.8)));
                        double rad = h * 0.21 * (0.9 + 0.1 * sin(t * 2.0));
                        for (int y = 0; y < h; y++)
                            for (int x = 0; x < w; x++) {
                                double du = x - cx, dv = (y - cy) * 2.0;
                                double d = sqrt(du * du + dv * dv);
                                double band = 0.5 + 0.5 * sin(x * 0.05 + t * 2.0);
                                double L = (d < rad ? 0.75 - 0.4 * (d / rad) * (d / rad) : 0.12 + 0.1 * band) * 255;
                                int r8 = (int)(L * (0.35 + 0.5 * band)), g8 = (int)(L * 0.85), b8 = (int)(L * (0.9 - 0.5 * band));
                                if (r8 > 255) r8 = 255;
                                if (g8 > 255) g8 = 255;
                                if (b8 > 255) b8 = 255;
                                if (r8 < 0) r8 = 0;
                                if (g8 < 0) g8 = 0;
                                if (b8 < 0) b8 = 0;
                                r.nat[(size_t)y * w + x] = 0xff000000u | (u32)r8 << 16 | (u32)g8 << 8 | (u32)b8;
                            }
                        r.nw = w; r.nh = h;
                        r.pw = 0;
                        vp_show(&r);
                    }
                }
                i64 now2 = now_ms();
                mutex_lock(VP.mu);
                VP.st.pos_ms = pos;
                mutex_unlock(VP.mu);
                if (now2 - last_pub >= 100) { last_pub = now2; if (g_wake) wake_signal(g_wake); }
                plat_wait(NULL, 0, 15);
                continue;
            }
            /* аудио: читать пакеты, пока кольцо не почти полно (пакет ~23 мс: по одному за проход
             * кольцо не набирает предбуфер — playhead заморожен, due упирается в 40 мс, устройство
             * недосыпает: каша и «звук кончился — видео догоняет рывком») */
            if (r.audio && !r.audio_eof) {
                while (!r.audio_eof && ar_free(&r) > VP_ARING / 2) {
                    size_t before = r.arn;
                    vp_audio_packet(&r, &r.audio_eof);
                    if (r.arn == before) break;          /* пакет без данных — не крутимся впустую */
                }
            }
            /* отдать аудио устройству */
            /* отдать аудио устройству (audio_render_write принимает КАДРЫ — пары int16,
             * кольцо и ar_take — сэмплы: без пересчёта половина каждого куска была мусором) */
            if (r.audio && au) {
                mutex_lock(VP.mu);
                float target = VP.vol / 100.0f;
                mutex_unlock(VP.mu);
                int space = audio_render_space(au);
                while (space >= VP_CHUNK && (r.arn >= VP_CHUNK * 2 || (r.audio_eof && r.arn > 0))) {   /* на eof дозваливаем хвост < чанка — иначе tail (arn==0) не наступает никогда */
                    int16_t st2[VP_CHUNK * 2];
                    size_t k = ar_take(&r, st2, VP_CHUNK * 2);
                    int frames = (int)(k / 2);
                    vp_gain_apply(st2, frames, &r.gain, target);
                    audio_render_write(au, st2, frames);
                    r.played += (i64)frames;
                    space -= frames;
                }
                if (!r.started && (r.arn >= 2400 || (r.audio_eof && r.arn > 0))) r.started = true;
            }
            i64 ph = vp_playhead(&r);
            /* конец звука: дальше — часы */
            if (r.audio && r.audio_eof && !r.tail && r.arn == 0 && (!au || audio_render_queued(au) == 0)) {
                r.tail = true;
                r.frozen = r.startpos = ph;
                r.wall0 = now_ms();
                ph = r.startpos;
            }
            /* видео: держать один кадр впрок, показывать по часам (у песни видеодорожки нет) */
            if (r.vw > 0 && !r.video_eof && !r.pending) {
                DWORD fl = 0;
                LONGLONG pts = 0;
                IMFSample *s = NULL;
                HRESULT hr = IMFSourceReader_ReadSample(r.rd, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, NULL, &fl, &pts, &s);
                if (FAILED(hr)) {
                    r.video_eof = true;
                    win_log("vp video: ReadSample hr=0x%08lX", (unsigned long)hr);
                } else {
                    if (fl & MF_SOURCE_READERF_ENDOFSTREAM) {
                        r.video_eof = true;
                        win_log("vp video: EOF pts=%lldms", (long long)pts / 10000);
                        if (r.sw_mode && vp_sw_drain(&r)) vp_show(&r);   /* хвост кадров с B-задержкой */
                    }
                    if (s) { r.pending = s; r.pend_pts = (i64)pts / 10000; }
                }
            }
            if (r.pending && r.pend_pts <= ph + 45) {
                bool stale = r.pend_pts < r.floor_ms - 600;
                if (!stale && vp_sample_pixels(&r, r.pending)) vp_show(&r);
                IMFSample_Release(r.pending);
                r.pending = NULL;
            }
            /* конец: обе дорожки прочитаны и доиграны — контент исчерпан. Раньше здесь стояло
             * условие ph >= dur-250: при раздутой длительности контейнера (у некоторых файлов
             * dur больше реальных дорожек) секундомер продолжал бежать на чёрном/замороженном
             * кадре до мнимого конца — это и есть жалоба «видео кончилось, секундомер идёт». */
            bool drained = !r.audio || (r.audio_eof && r.arn == 0 && (!au || audio_render_queued(au) == 0));
            if (!r.done && r.video_eof && !r.pending && drained) {
                r.done = true;
                mutex_lock(VP.mu);
                VP.st.phase = VP_DONE;
                VP.st.pos_ms = r.dur_ms > 0 ? r.dur_ms : ph;
                mutex_unlock(VP.mu);
                win_log("vp done: ph=%lld dur=%lld", (long long)ph, (long long)r.dur_ms);
                if (g_wake) wake_signal(g_wake);
            }
            /* публикация положения (после done — заморожена: секундомер не бежит дальше конца) */
            i64 now = now_ms();
            if (!r.done && now - last_pub >= 250) {
                last_pub = now;
                i64 pos = ph;
                if (pos < 0) pos = 0;
                if (r.dur_ms > 0 && pos > r.dur_ms) pos = r.dur_ms;
                mutex_lock(VP.mu);
                VP.st.pos_ms = pos;
                mutex_unlock(VP.mu);
                if (g_wake) wake_signal(g_wake);
            }
            if (au && audio_lost(au)) { snprintf(err, sizeof err, "%s", ui_tr("устройство вывода отключено")); break; }
            /* темп цикла: за playhead+60 не бежать */
            i64 due = r.pending ? r.pend_pts - ph - 30 : 0;
            if (due < 4) due = 4;
            if (due > 40) due = 40;
            plat_wait(NULL, 0, (int)due);
        }
    }
    if (err[0] && !r.done) {
        mutex_lock(VP.mu);
        VP.st.phase = VP_ERR;
        snprintf(VP.st.err, sizeof VP.st.err, "%s", err);
        mutex_unlock(VP.mu);
        if (g_wake) wake_signal(g_wake);
    }
    if (r.pending) IMFSample_Release(r.pending);
    vp_sw_free(&r.sw);                            /* запасной декодер (освобождается и при ошибке открытия) */
    if (r.rd) IMFSourceReader_Release(r.rd);
    if (au) audio_close(au);
    if (r.wf) fclose(r.wf);
    if (r.mf) MF2.shutdown();                    /* в демо MF не стартовал — и указателей нет */
    if (r.com) CoUninitialize();
    if (r.nat) { wipe(r.nat, r.ncap * 4); free(r.nat); }
    if (r.aring) { wipe(r.aring, VP_ARING * 2 * sizeof(int16_t)); free(r.aring); }
    if (g_wake) wake_signal(g_wake);
    return 0;
}

/* ---------- api ---------- */
static void vp_init(void) {
    if (!VP.mu) {
        VP.mu = mutex_new();
        atomic_store(&VP.stop, false);
        VP.vol = 100; VP.vol_mem = 100;
    }
    vp_dir_init();
}
static void vp_join(void) {
    if (!VP.mu) return;
    mutex_lock(VP.mu);
    PlatThread *t = VP.thr;
    VP.thr = NULL;
    mutex_unlock(VP.mu);
    if (!t) return;
    atomic_store(&VP.stop, true);
    thread_join(t);                              /* воркер завершится сам; VP.thr он не трогает */
    atomic_store(&VP.stop, false);
}
bool vplay_ok(void) { return true; }
void vplay_open(const char *url, const char *name) {
    if (!url || !url[0]) return;
    vp_init();
    vp_join();
    mutex_lock(VP.mu);
    if (VP.cache[0]) vp_del_push(VP.wcache, now_ms() + VPLAY_KEEP_MS);   /* прежний файл — на удаление */
    memset(&VP.st, 0, sizeof VP.st);
    if (VP.disp) { wipe(VP.disp, VP.dcap * 4); free(VP.disp); VP.disp = NULL; }   /* чужой последний кадр — не показывать */
    VP.dw = VP.dh = 0;
    VP.dcap = 0;
    VP.st.on = true;
    VP.st.phase = VP_DL;
    VP.st.dl_pct = -1;
    VP.st.vol = VP.vol;
    snprintf(VP.st.name, sizeof VP.st.name, "%s", name ? name : "");
    snprintf(VP.url, sizeof VP.url, "%s", url);
    VP.paused = false;
    VP.seek_req = false;
    VP.seek_ms = 0;
    VP.bar = 0x0d0e10u;
    VP.want_w = VP.want_h = 0;
    char path[300];
    vp_cache_name(VP_DIRU, url, name, path, sizeof path);
    snprintf(VP.cache, sizeof VP.cache, "%s", path);
    vp_u2w(path, VP.wcache, 300);
    if (VP.wcache[0] && vp_file_exists(VP.wcache)) {
        vp_del_cancel(VP.wcache);                /* ещё жив: смотреть без скачивания */
        VP.st.phase = VP_OPEN;
    }
    mutex_unlock(VP.mu);
    VP.thr = thread_start(vp_thread, NULL);
    if (!VP.thr) {                               /* поток не стартовал: честная ошибка вместо вечной «загрузки» */
        mutex_lock(VP.mu);
        VP.st.phase = VP_ERR;
        snprintf(VP.st.err, sizeof VP.st.err, "%s", ui_tr("не удалось начать загрузку"));
        mutex_unlock(VP.mu);
    }
    if (g_wake) wake_signal(g_wake);
}
void vplay_close(void) {
    if (!VP.mu) return;
    vp_join();
    mutex_lock(VP.mu);
    VP.st.on = false;
    VP.st.frames = 0;
    if (VP.cache[0]) {
        vp_del_push(VP.wcache, now_ms() + VPLAY_KEEP_MS);
        wipe(VP.cache, sizeof VP.cache);
        VP.cache[0] = 0;
        VP.wcache[0] = 0;
    }
    if (VP.disp) { wipe(VP.disp, VP.dcap * 4); free(VP.disp); VP.disp = NULL; }   /* последний кадр плеера закрыт — не держим */
    VP.dw = VP.dh = 0; VP.dcap = 0; VP.seq = 0;
    mutex_unlock(VP.mu);
    mem_trim_force();                            /* декодер/звук/кадр воркера освобождены — вернуть куче системе */
    if (g_wake) wake_signal(g_wake);
}
/* «Сохранить в файл» из плеера (клип или песня): файл уже в кэше — копия, иначе скачать. */
bool vplay_save_current(char *out_path, size_t pn, char *err, size_t errn) {
    if (!err || !errn) return false;
    err[0] = 0;
    if (!VP.mu || !VP.url[0]) { snprintf(err, errn, "%s", ui_tr("плеер закрыт")); return false; }
    mutex_lock(VP.mu);
    char url[1100], name[128];
    snprintf(url, sizeof url, "%s", VP.url);
    snprintf(name, sizeof name, "%s", VP.st.name);
    wchar_t wsrc[300];
    bool cached = VP.wcache[0] && vp_file_exists(VP.wcache);
    if (cached) memcpy(wsrc, VP.wcache, sizeof wsrc);
    mutex_unlock(VP.mu);
    if (cached) {
        char dir[300];
        if (!plat_downloads_dir(dir, sizeof dir)) { snprintf(err, errn, "%s", ui_tr("папка «Загрузки» не найдена")); return false; }
        char sn[128];
        vp_sn_name(name, sn, sizeof sn, "file");
        char full[600];
        vp_save_path(dir, sn, full, sizeof full);
        wchar_t wdst[520];
        if (vp_u2w(full, wdst, 520) < 0) { snprintf(err, errn, "%s", ui_tr("слишком длинный путь")); return false; }
        if (!CopyFileW(wsrc, wdst, TRUE)) {      /* TRUE: не перезаписывать — vp_save_path уже подобрал свободное имя */
            snprintf(err, errn, "%s", ui_tr("не удалось скопировать файл"));
            return false;
        }
        if (out_path && pn) snprintf(out_path, pn, "%s", full);
        return true;
    }
    return vplay_save_url(url, name, out_path, pn, err, errn);
}
void vplay_toggle(void) {
    if (!VP.mu) return;
    mutex_lock(VP.mu);
    if (VP.st.phase == VP_DONE) { VP.seek_req = true; VP.seek_ms = 0; VP.paused = false; }
    else VP.paused = !VP.paused;
    mutex_unlock(VP.mu);
}
static void vp_seek_to(i64 pos) {
    mutex_lock(VP.mu);
    if (pos < 0) pos = 0;
    if (VP.st.dur_ms > 0 && pos > VP.st.dur_ms) pos = VP.st.dur_ms;
    VP.seek_ms = pos;
    VP.seek_req = true;                          /* пауза не трогается: перемотка в паузе остаётся в паузе */
    mutex_unlock(VP.mu);
}
void vplay_seek(i64 delta_ms) {
    if (!VP.mu) return;
    mutex_lock(VP.mu);
    i64 pos = (VP.seek_req ? VP.seek_ms : VP.st.pos_ms) + delta_ms;   /* быстрые нажатия суммируются */
    mutex_unlock(VP.mu);
    vp_seek_to(pos);
}
void vplay_seek_abs(i64 pos_ms) {
    if (!VP.mu) return;
    vp_seek_to(pos_ms);
}
void vplay_vol_step(int delta) {
    if (!VP.mu) return;
    mutex_lock(VP.mu);
    int v = VP.vol + delta;
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    VP.vol = v;
    if (v > 0) VP.vol_mem = v;
    VP.st.vol = v;
    mutex_unlock(VP.mu);
    win_log("vp vol: %d%%", v);
    if (g_wake) wake_signal(g_wake);
}
void vplay_mute_toggle(void) {
    if (!VP.mu) return;
    mutex_lock(VP.mu);
    if (VP.vol > 0) { VP.vol_mem = VP.vol; VP.vol = 0; }
    else VP.vol = VP.vol_mem > 0 ? VP.vol_mem : 100;
    VP.st.vol = VP.vol;
    int v = VP.vol;
    mutex_unlock(VP.mu);
    win_log("vp vol: %d%%", v);
    if (g_wake) wake_signal(g_wake);
}
const VPlayState *vplay_state(void) {
    static VPlayState s;
    if (!VP.mu) { memset(&s, 0, sizeof s); return &s; }
    mutex_lock(VP.mu);
    s = VP.st;
    mutex_unlock(VP.mu);
    return &s;
}
void vplay_area(int pw, int ph, uint32_t bar) {
    if (!VP.mu) return;
    mutex_lock(VP.mu);
    VP.want_w = pw;
    VP.want_h = ph;
    VP.bar = bar;
    mutex_unlock(VP.mu);
}
bool vplay_frame(uint32_t *dst, int pw, int ph, uint32_t bar) {
    (void)bar;
    if (!VP.mu) return false;
    mutex_lock(VP.mu);
    bool ok = VP.disp && VP.dw == pw && VP.dh == ph && VP.dcap >= (size_t)pw * ph;
    if (ok) memcpy(dst, VP.disp, (size_t)pw * ph * 4);
    mutex_unlock(VP.mu);
    return ok;
}
void vplay_shutdown(void) {
    if (!VP.mu) return;
    vp_join();
    vp_maps_free();
    mutex_lock(VP.mu);
    int n = VP.ndel;
    static VpDel d[16];                          /* не в стеке: массив с wchar-строками */
    memcpy(d, VP.del, sizeof d);
    VP.ndel = 0;
    memset(&VP.st, 0, sizeof VP.st);
    if (VP.disp) { wipe(VP.disp, VP.dcap * 4); free(VP.disp); VP.disp = NULL; }
    VP.dw = VP.dh = 0; VP.dcap = 0; VP.seq = 0;
    wipe(VP.cache, sizeof VP.cache); VP.cache[0] = 0;
    VP.wcache[0] = 0;
    wipe(VP.url, sizeof VP.url);
    mutex_unlock(VP.mu);
    for (int i = 0; i < n; i++) {
        DeleteFileW(d[i].path);
        wipe(d[i].path, sizeof d[i].path);
    }
    vp_dir_sweep();                              /* .part и прочее из нашей папки */
}

int vplay_selftest(void (*check)(bool ok, const char *what)) {
    int bad = 0;
    char a[300], b[300], c[300];
    vp_cache_name("tmp", "https://cdn.discordapp.com/attachments/1/2/клип.mp4", "клип.mp4", a, sizeof a);
    vp_cache_name("tmp", "https://cdn.discordapp.com/attachments/1/2/клип.mp4", "клип.mp4", b, sizeof b);
    bool ok1 = !strcmp(a, b) && !strncmp(a, "tmp\\", 4);
    check(ok1, "видео: имя кэша стабильно для одного url");
    if (!ok1) bad++;
    vp_cache_name("tmp", "https://x/1", "..\\..\\win.ini", c, sizeof c);
    bool ok2 = !strpbrk(c + 4, "\\/:*?\"<>|");
    check(ok2, "видео: имя кэша — без разделителей путей");
    if (!ok2) bad++;
#if 1
    /* отложенное удаление: файл с прошедшим сроком удаляется свипом (на Windows, где удаление живёт) */
    vp_init();
    wchar_t wtest[300];
    vp_path_w(L"vp_selftest.bin", wtest, 300);
    FILE *f = _wfopen(wtest, L"wb");
    if (f) { fputc(1, f); fclose(f); }
    bool created = vp_file_exists(wtest);
    mutex_lock(VP.mu);
    vp_del_push(wtest, now_ms() - 1);
    mutex_unlock(VP.mu);
    vplay_service();
    bool ok3 = created && !vp_file_exists(wtest);
    check(ok3, "видео: просмотренный файл удаляется после срока");
    if (!ok3) bad++;
    DeleteFileW(wtest);
#endif
    return bad;
}

#else  /* не Windows или сборка без Video: плеера нет — щелчок по видео даёт ссылку (ui.c) */

bool vplay_ok(void) { return false; }
void vplay_open(const char *url, const char *name) { (void)url; (void)name; }
void vplay_close(void) { }
void vplay_toggle(void) { }
void vplay_seek(int64_t delta_ms) { (void)delta_ms; }
void vplay_seek_abs(int64_t pos_ms) { (void)pos_ms; }
void vplay_vol_step(int delta) { (void)delta; }
void vplay_mute_toggle(void) { }
bool vplay_save_current(char *out_path, size_t pn, char *err, size_t errn) {
    (void)out_path; (void)pn;
    if (err && errn) snprintf(err, errn, "%s", ui_tr("сохранить из плеера можно в Astra DS Video"));
    return false;
}
const VPlayState *vplay_state(void) {
    static VPlayState z;
    memset(&z, 0, sizeof z);
    return &z;
}
void vplay_area(int pw, int ph, uint32_t bar) { (void)pw; (void)ph; (void)bar; }
bool vplay_frame(uint32_t *dst, int pw, int ph, uint32_t bar) { (void)dst; (void)pw; (void)ph; (void)bar; return false; }
void vplay_service(void) { }
int64_t vplay_next_wake(void) { return INT64_MAX; }
void vplay_shutdown(void) { }
int vplay_selftest(void (*check)(bool ok, const char *what)) {
    char a[300], b[300], c[300];
    vp_cache_name("tmp", "https://cdn.discordapp.com/attachments/1/2/клип.mp4", "клип.mp4", a, sizeof a);
    vp_cache_name("tmp", "https://cdn.discordapp.com/attachments/1/2/клип.mp4", "клип.mp4", b, sizeof b);
    bool ok = !strcmp(a, b) && !strncmp(a, "tmp\\", 4);
    check(ok, "видео: имя кэша стабильно для одного url");
    vp_cache_name("tmp", "https://x/1", "..\\..\\win.ini", c, sizeof c);
    check(!strpbrk(c + 4, "\\/:*?\"<>|"), "видео: имя кэша — без разделителей путей");
    return 0;
}

#endif
