/* Аватарки и картинки Discord как цветной ASCII (см. img.h).
 *
 * Безопасность. Всё из сети — враждебно: адреса собираются только из проверенных частей (id — цифры,
 * хэш — hex, имя файла — [A-Za-z0-9._-] и %XX), хосты — только cdn.discordapp.com и
 * media.discordapp.net, только https, без перенаправлений, без заголовка Authorization, ответ
 * <= 256 КБ. JPEG разбирает libjpeg-turbo (проверяется OSS-Fuzz) с ограничениями: <= 512x512,
 * 8 бит, 1 или 3 компоненты, <= 64 сканов, <= 32 предупреждений, <= 1 МБ памяти; ошибки — через
 * setjmp/longjmp, без вывода. Память libjpeg берётся через наш системный слой (jpeg_get_small и
 * др. ниже — вместо jmemnobs.c из библиотеки): каждый блок затирается при освобождении.
 *
 * Нулевое логирование: ни файлов, ни вывода; ошибки только превращаются в «нет картинки».
 *
 * Память: скачанные байты (обычно 0,5–3 КБ) и строка пикселей (<= 1,5 КБ) живут только во время
 * разбора и затираются; разбор идёт построчно, накапливая лишь две строки «четвертей клеток».
 * В кэше — только готовые клетки (7 байт на клетку). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <setjmp.h>
#include <curl/curl.h>
#include <jpeglib.h>
#include <jerror.h>
#include "mc.h"
#include "img.h"
#include "gifdec.h"
#include "apng.h"
#include "lottie.h"

/* Масштабирование растра класса BGRA: stb_image_resize2 (public domain, один заголовок).
 * Фильтр выбирается по направлению: уменьшение — BOX (площадное усреднение, area-averaging —
 * никаких «пропавших рядов» и алиасинга), увеличение — CATMULLROM (bicubic-сплайн: без мыла,
 * края гладкие).
 * Цветовая гамма — sRGB, как в браузере. Реализация — third_party/stb_resize.c. */
#include "../third_party/stb_image_resize2.h"

void net_curl_common(CURL *e);                  /* net.c: TLS 1.2+, проверка сертификата, UA, CA */
void win_log(const char *fmt, ...);              /* plat_win.c: журнал окна (winlog.flag рядом с exe) */
bool gb_hidden(void);                            /* gui_win.c: окно скрыто/свёрнуто — анимации стоят */
bool gb_active(void);                            /* gui_win.c: окно в фокусе — живой Lottie тикает */
#if defined(__GNUC__)
extern void gb_cell_px(int *cw, int *ch) __attribute__((weak));   /* gui_*.c: пиксели клетки (8x18 в окне) */
#else
void gb_cell_px(int *cw, int *ch);
#endif

#define DL_MAX (512u << 10)                     /* предел ответа CDN для клеток (JPEG 128-512 px обычно 5-60 КБ) */
#define GIF_DL_MAX (2u << 20)                   /* GIF-вложение целиком. Тяжелее — не качаем вовсе:
                                                 * в ленте плашка «слишком тяжёлая анимация - не запускается».
                                                 * 8 МБ пробовали — такие гифки всё равно лагают при прокрутке,
                                                 * владелец попросил вернуть прежний предел 2 МБ */
#define ANIM_MAX_BYTES (4u << 20)               /* кадры анимации (GIF, APNG, стикер Lottie) в кэше клеток:
                                                 * анимированные картинки рисуются растром, клетки — запасной
                                                 * вариант и базовая версия; держим их скромно */
#define ANIM_IMAGE_BYTES (192u << 10)           /* а одной картинки: отдельно от общего — больше кадров не значит
                                                 * дольше раскадровка Lottie (она дорогая на каждый кадр) */
#define ANIM_MAX_FRAMES 256                     /* и не больше столько кадров на одну картинку */
#define GIF_MAX 3                               /* обычных гифок в памяти не больше (жёсткий контроль) */
#define DEC_MAX_DIM 512                         /* предел картинки до масштабирования (клетки) */
#define DEC_MEM_MAX (1u << 20)                  /* жёсткий предел памяти libjpeg на разбор: прогрессивный 512x256 4:4:4 ~ 0,8 МБ */
#define DEC_MAX_SCANS 64                        /* прогрессивный JPEG: не больше сканов */
#define DEC_MAX_WARN 32                         /* битые данные: не больше предупреждений */

/* ======================= класс BGRA: настоящие пиксели для окна =======================
 * Просмотр картинки на весь экран (IV) и аватар крупно (AVB) в окне рисуются растром поверх клеток
 * (gui_grid.c: giv_* — та же машина, что у трансляции, но кадр статический). У медиапрокси
 * заказывается уменьшенная копия (format=jpeg&width&height — URL собирает att_url): сторона не
 * больше BG_REQ_SIDE (4096 — «максимальное доступное качество» на мониторах до 4K включительно:
 * область окна 3840x2160 влезает в BG_AREA_PX без уменьшения), всего пикселей не больше BG_REQ_PX
 * (~4,2 Мп) — ответ обычно 0,3-3 МБ, влезает в BG_DL_MAX. Разбор — тот же libjpeg с
 * DCT-масштабированием: если прислали больше запрошенного (параметры проигнорированы / оригинал),
 * декодируем до BG_DEC_PX — площади окна (BG_AREA_PX в ui.c), чтобы растр не увеличивать; в кэше —
 * декодированные пиксели (жёлоб Ent->pix, отдельный предел), живут, пока
 * картинка на экране; вписывание в область окна — на каждый запрос, но при неизменных данных
 * буфер не пересобирается (IMG_BG_KEEP). Терминал и превью ленты этим классом не ходят. */
#define BG_ROW 4096                             /* строка разбора BGRA-класса (и Dec.row): не меньше BG_REQ_SIDE, иначе широкая картинка переполнит её */
#define BG_REQ_SIDE 4096                        /* наибольшая сторона запроса у прокси */
#define BG_REQ_PX (4096u << 10)                 /* ~4,2 Мп на запрос */
#define BG_DEC_PX (8u << 20)                    /* предел декода: до площади окна (BG_AREA_PX) — растр без увеличения */
#define BG_AV_MAX 1024                          /* аватар: CDN size= (степень двойки, не больше) */
#define BG_KEEP_BYTES (16u << 20)              /* предел декодированных пикселей видимых картинок: суперсэмплинг x2
                                                 * (заказ вдвое шире области) требует вдвое большего кэша: 16 МБ */
#define BG_REQ_MAXPX (BG_KEEP_BYTES / 8)        /* пиксели одного запроса: половина бюджета кэша (байты/4, половина) */
#define BG_KEEP_MS (45 * 1000)                  /* растр не показывали столько — выгрузить (владелец: чистить чаще); повторный показ — скачать и перекодировать заново */
#define BG_KEEP_N 4                             /* картинок в кэше растров не больше (LRU, старейший невидимый - вон) */
#define AV_BG_N 128                             /* аватаров-растров не больше: список друзей/участников виден целиком,
                                                 * иначе записи вытесняют друг друга каждый кадр и часть остаётся заглушками */
#define AV_BG_BYTES (2u << 20)                  /* и суммарно не больше: один большой просмотр AVB (до 1024) помещается, лента вытесняется */
#define BG_JMEM (32u << 20)                     /* предел памяти libjpeg на разбор BGRA-класса: прогресси́вный оригинал держит коэффициенты всего изображения */
#define BG_DL_MAX (16u << 20)                   /* предел ответа CDN у BGRA-класса (клеткам хватает DL_MAX) */

/* Режим «настоящие пиксели» (ui.c включает на кадр для картинок слоёв мелкой сетки окна): клетка —
 * сплошной цвет (символ-пробел, fg = bg = средний цвет), буквы не подбираются. Выключен — цветной
 * ASCII (терминал и большие окна просмотра, где мелкая сетка не влезает в протокол окна). */
static bool s_pixels;
void img_pixels(bool on) { s_pixels = on; }
bool img_pixels_on(void) { return s_pixels; }

/* ======================= память libjpeg: затирание при освобождении =======================
 * Эти функции заменяют jmemnobs.c из libjpeg.a (тот же интерфейс jmemsys.h): компоновщик берёт
 * наши, и объект jmemnobs.o из архива не подтягивается. Размер блока храним сами (не доверяем
 * размеру при освобождении). Предел — DEC_MEM_MAX на все блоки сразу. */
typedef struct { size_t n, pad; } JHdr;         /* 16 байт: выравнивание данных сохраняется; pad 1 — блок потока со своим пределом */
static size_t s_jmem, s_jpeak;
/* Поток со своим пределом (камера «Astra DS Video»: разбор MJPG 720p в своём потоке): свой счёт, общий предел
 * картинок не трогается и не делится между потоками. */
static _Thread_local size_t t_jlim, t_jmem;
void img_jpeg_thread_limit(size_t max);
void img_jpeg_thread_limit(size_t max) { t_jlim = max; }

static void *jm_get(size_t n) {
    if (t_jlim) {
        if (n > t_jlim || t_jmem + n > t_jlim) return NULL;
        JHdr *h = malloc(sizeof(JHdr) + n);
        if (!h) return NULL;
        h->n = n; h->pad = 1;
        t_jmem += n;
        return h + 1;
    }
    if (n > DEC_MEM_MAX || s_jmem + n > DEC_MEM_MAX) return NULL;   /* libjpeg: «нет памяти» -> отказ */
    JHdr *h = malloc(sizeof(JHdr) + n);
    if (!h) return NULL;
    h->n = n; h->pad = 0;
    s_jmem += n;
    if (s_jmem > s_jpeak) s_jpeak = s_jmem;
    return h + 1;
}
static void jm_free(void *p) {
    if (!p) return;
    JHdr *h = (JHdr *)p - 1;
    if (h->pad == 1) t_jmem -= h->n;
    else s_jmem -= h->n;
    wipe(p, h->n);
    free(h);
}
void *jpeg_get_small(j_common_ptr c, size_t n);
void jpeg_free_small(j_common_ptr c, void *p, size_t n);
void *jpeg_get_large(j_common_ptr c, size_t n);
void jpeg_free_large(j_common_ptr c, void *p, size_t n);
size_t jpeg_mem_available(j_common_ptr c, size_t min_need, size_t max_need, size_t already);
struct backing_store_struct;
void jpeg_open_backing_store(j_common_ptr c, struct backing_store_struct *info, long total);
long jpeg_mem_init(j_common_ptr c);
void jpeg_mem_term(j_common_ptr c);

void *jpeg_get_small(j_common_ptr c, size_t n) { (void)c; return jm_get(n); }
void jpeg_free_small(j_common_ptr c, void *p, size_t n) { (void)c; (void)n; jm_free(p); }
void *jpeg_get_large(j_common_ptr c, size_t n) { (void)c; return jm_get(n); }
void jpeg_free_large(j_common_ptr c, void *p, size_t n) { (void)c; (void)n; jm_free(p); }
size_t jpeg_mem_available(j_common_ptr c, size_t min_need, size_t max_need, size_t already) {
    (void)c; (void)min_need; (void)already;
    size_t lim = t_jlim ? t_jlim : DEC_MEM_MAX, used = t_jlim ? t_jmem : s_jmem;
    size_t left = used < lim ? lim - used : 0;
    return max_need < left ? max_need : left;
}
void jpeg_open_backing_store(j_common_ptr c, struct backing_store_struct *info, long total) {
    (void)info; (void)total;
    c->err->msg_code = JERR_NO_BACKING_STORE;   /* временных файлов не бывает: отказ */
    c->err->error_exit(c);
}
long jpeg_mem_init(j_common_ptr c) { (void)c; return DEC_MEM_MAX; }
void jpeg_mem_term(j_common_ptr c) { (void)c; }

/* ======================= разбор JPEG в клетки ======================= */
typedef struct { u32 r, g, b, n; } Acc;         /* сумма цвета одной из 8 частей клетки */
typedef struct {
    struct jpeg_error_mgr pub;
    jmp_buf jb;
    int warns;
} JErr;
typedef struct {
    struct jpeg_decompress_struct ci;
    JErr je;
    struct jpeg_progress_mgr pg;
    bool created;
    Acc *acc;                                   /* четыре строки частей (2 x 4 на клетку) — одна строка клеток */
    JSAMPLE row[BG_ROW * 3];                    /* строка разбора (BGRA-классу нужна шире — BG_ROW) */
    int xs[2 * IMG_MAX_W + 1];
} Dec;

static void j_exit(j_common_ptr c) { longjmp(((JErr *)c->err)->jb, 1); }
static void j_output(j_common_ptr c) { (void)c; }          /* никакого вывода */
static void j_emit(j_common_ptr c, int level) {
    JErr *e = (JErr *)c->err;
    if (level < 0 && ++e->warns > DEC_MAX_WARN) longjmp(e->jb, 1);
}
static void j_progress(j_common_ptr c) {
    if (c->is_decompressor && ((j_decompress_ptr)c)->input_scan_number > DEC_MAX_SCANS)
        longjmp(((JErr *)c->err)->jb, 1);
}

/* ---------- клетка из 8 частей (2 x 4 пикселя) ----------
 * На экране (особенно на мелкой сетке) глаз видит не форму буквы, а смесь цветов: часть i клетки
 * выглядит как bg + c_i * (fg - bg), где c_i — доля закраски этой части символом. Поэтому символ
 * подбирается по таблице закраски шрифта (2 x 4 части), а цвета символа и фона — методом наименьших
 * квадратов, чтобы смесь повторяла 8 цветов картинки: и средний цвет, и форма (край, точка, линия)
 * сохраняются. Таблица снята с Consolas (шрифт окна на Windows); у misc-fixed (Linux) пропорции
 * близки. */
/* Consolas, доля закраски 2 x 4 частей символа (слева направо, сверху вниз), 0..255;
 * снято со шрифта на 96 пт (обвязка gen_cov.py, Pillow). */
static const u8 GLYPH_COV[95][8] = {
    {   0,   0,   0,   0,   0,   0,   0,   0 }, /* ' ' */
    {  32,  35,  37,  42,  31,  34,   1,   1 }, /* '!' */
    {  68,  66,  13,  12,   0,   0,   0,   0 }, /* '"' */
    {  36,  35, 104, 107, 110, 102,   0,   0 }, /* '#' */
    {  60,  86, 104,  75, 100, 109,  30,   0 }, /* '$' */
    { 112,  57,  84,  61,  76, 149,   0,   3 }, /* '%' */
    {  74,  61, 128,  82, 112, 159,   3,   0 }, /* '&' */
    {  33,  37,   6,   7,   0,   0,   0,   0 }, /* ''' */
    {  17,  54,  81,   1,  81,   4,  12,  52 }, /* '(' */
    {  54,  20,   1,  80,   2,  78,  49,  13 }, /* ')' */
    {  51,  56,  61,  66,   0,   0,   0,   0 }, /* '*' */
    {   0,   0,  75,  80,  46,  51,   0,   0 }, /* '+' */
    {   0,   0,   0,   0,  32,  38,  47,  21 }, /* ',' */
    {   0,   0,  32,  33,  11,  11,   0,   0 }, /* '-' */
    {   0,   0,   0,   0,  37,  36,   1,   1 }, /* '.' */
    {   0,  55,  19,  55,  75,   1,  31,   0 }, /* '/' */
    {  58,  61, 113, 127, 113,  92,   2,   2 }, /* '0' */
    {  56,  36,  26,  67,  68, 107,   0,   0 }, /* '1' */
    {  54,  58,   1,  86, 116,  78,   0,   0 }, /* '2' */
    {  48,  57,  30,  95,  47,  91,   6,   0 }, /* '3' */
    {  12,  66,  80,  80,  84, 124,   0,   0 }, /* '4' */
    {  67,  47,  82,  58,  45,  90,   6,   0 }, /* '5' */
    {  41,  49, 112,  66,  96,  95,   2,   2 }, /* '6' */
    {  63,  80,   2,  80,  70,  19,   0,   0 }, /* '7' */
    {  59,  63, 103, 100, 107, 104,   2,   2 }, /* '8' */
    {  61,  57, 103, 110,  55,  76,   0,   0 }, /* '9' */
    {   0,   0,  31,  34,  30,  33,   1,   1 }, /* ':' */
    {   0,   0,  31,  34,  29,  41,  44,  24 }, /* ';' */
    {   0,   7,  60,  47,  47,  53,   0,   0 }, /* '<' */
    {   0,   0,  57,  57,  57,  57,   0,   0 }, /* '=' */
    {   7,   0,  46,  61,  52,  48,   0,   0 }, /* '>' */
    {  36,  59,  34,  73,  56,  10,   2,   0 }, /* '?' */
    {  56,  71, 118, 131, 139, 127,  73,  29 }, /* '@' */
    {  38,  41,  81,  83, 119, 120,   0,   0 }, /* 'A' */
    {  74,  61, 111, 105, 111,  98,   0,   0 }, /* 'B' */
    {  54,  63,  88,   0, 102,  58,   0,   4 }, /* 'C' */
    {  80,  56,  82,  84, 119,  92,   0,   0 }, /* 'D' */
    {  68,  50, 105,  47, 106,  52,   0,   0 }, /* 'E' */
    {  69,  52, 106,  46,  84,   0,   0,   0 }, /* 'F' */
    {  56,  64,  88,  67, 101, 108,   1,   4 }, /* 'G' */
    {  44,  43, 119, 117,  82,  79,   0,   0 }, /* 'H' */
    {  61,  62,  38,  44,  79,  84,   0,   0 }, /* 'I' */
    {  49,  62,   0,  80,  51,  83,   3,   0 }, /* 'J' */
    {  44,  49, 138,  33,  91,  88,   0,   0 }, /* 'K' */
    {  45,   0,  83,   0, 103,  58,   0,   0 }, /* 'L' */
    {  65,  65, 136, 131,  81,  81,   0,   0 }, /* 'M' */
    {  73,  40, 132,  99,  77, 140,   0,   0 }, /* 'N' */
    {  61,  66,  86,  83, 104,  97,   2,   2 }, /* 'O' */
    {  74,  61, 104,  98,  90,   4,   0,   0 }, /* 'P' */
    {  62,  67,  86,  84, 105,  97,  14,  84 }, /* 'Q' */
    {  72,  57, 110,  91,  82,  87,   0,   0 }, /* 'R' */
    {  62,  48,  88,  48,  59, 102,   4,   1 }, /* 'S' */
    {  74,  75,  38,  44,  38,  44,   0,   0 }, /* 'T' */
    {  44,  43,  82,  79, 101,  95,   2,   2 }, /* 'U' */
    {  50,  45,  89,  80,  80,  73,   0,   0 }, /* 'V' */
    {  41,  38, 107, 104, 131, 130,   0,   0 }, /* 'W' */
    {  52,  48,  79,  78,  96,  95,   0,   0 }, /* 'X' */
    {  53,  48,  86,  80,  38,  44,   0,   0 }, /* 'Y' */
    {  61,  82,  25,  66, 128,  66,   0,   0 }, /* 'Z' */
    {  69,  34,  76,   0,  76,   0,  63,  33 }, /* '[' */
    {  57,   0,  52,  23,   0,  73,   0,  29 }, /* '\\' */
    {  33,  69,   0,  74,   0,  74,  32,  63 }, /* ']' */
    {  31,  33,  50,  53,   0,   0,   0,   0 }, /* '^' */
    {   0,   0,   0,   0,   0,   0,  69,  68 }, /* '_' */
    {  39,   5,   0,   0,   0,   0,   0,   0 }, /* '`' */
    {   0,   0,  58, 109, 117, 118,   3,   0 }, /* 'a' */
    {  60,   0, 114, 100, 103,  90,   3,   1 }, /* 'b' */
    {   0,   0,  87,  51,  94,  47,   1,   4 }, /* 'c' */
    {   0,  58,  90, 107, 101, 109,   3,   0 }, /* 'd' */
    {   0,   0, 104, 109, 112,  71,   1,   4 }, /* 'e' */
    {  35,  72, 112,  66,  70,  11,   0,   0 }, /* 'f' */
    {   0,   0,  94, 116, 131,  89,  89,  84 }, /* 'g' */
    {  60,   0, 113,  96,  80,  77,   0,   0 }, /* 'h' */
    {  24,  27,  62,  52,  67,  92,   0,   0 }, /* 'i' */
    {   0,  51,  50,  88,   0,  78,  57,  57 }, /* 'j' */
    {  60,   0, 103,  71,  96,  85,   0,   0 }, /* 'k' */
    {  57,  41,  24,  55,  67,  92,   0,   0 }, /* 'l' */
    {   0,   0, 134, 127, 107, 110,   0,   0 }, /* 'm' */
    {   0,   0, 107,  97,  80,  77,   0,   0 }, /* 'n' */
    {   0,   0,  95,  98, 100,  95,   2,   2 }, /* 'o' */
    {   0,   0, 109, 100, 106,  90,  63,   1 }, /* 'p' */
    {   0,   0,  90, 105, 101, 111,   3,  59 }, /* 'q' */
    {   0,   0, 103,  88,  81,   0,   0,   0 }, /* 'r' */
    {   0,   0, 102,  52,  58, 110,   4,   2 }, /* 's' */
    {  43,   0, 121,  52,  74,  51,   0,   5 }, /* 't' */
    {   0,   0,  77,  74,  99, 109,   3,   0 }, /* 'u' */
    {   0,   0,  85,  79,  76,  72,   0,   0 }, /* 'v' */
    {   0,   0,  93,  92, 127, 127,   0,   0 }, /* 'w' */
    {   0,   0,  86,  82,  89,  89,   0,   0 }, /* 'x' */
    {   0,   0,  85,  79,  75,  75,  86,  11 }, /* 'y' */
    {   0,   0,  54, 104, 111,  61,   0,   0 }, /* 'z' */
    {  28,  57,  84,  13,  59,  20,  24,  54 }, /* '{' */
    {  34,  40,  34,  40,  34,  40,  26,  30 }, /* '|' */
    {  54,  32,   9,  87,  13,  62,  51,  28 }, /* '}' */
    {   0,   0,  71,  35,  18,  54,   0,   0 }, /* '~' */
};
#define NG 95                                   /* символы 0x20..0x7E */
/* Ровная клетка: символ по яркости из рампы со слабым разносом цвета — текстура ASCII без потери
 * среднего цвета (закраска символа берётся из той же таблицы). */
static const char RAMP[10] = { ' ', '.', ':', '-', '=', '+', '*', '#', '%', '@' };
#define UNIFORM_T 20                            /* разброс яркости частей, ниже — клетка ровная */
#define RAMP_D 24                               /* разнос цвета символа и фона в ровной клетке */

static int lum(int r, int g, int b) { return (77 * r + 150 * g + 29 * b) >> 8; }
static u8 clamp8(double v) { return (u8)(v < 0 ? 0 : v > 255 ? 255 : (int)(v + 0.5)); }
static double glyph_mean(int g) {
    int s = 0;
    for (int i = 0; i < 8; i++) s += GLYPH_COV[g][i];
    return s / (8.0 * 255.0);
}

/* Подбор цветов под символ g. fix == NULL — оба цвета свободны; иначе один из них закреплён за
 * fix (which: 1 — фон = fix, 2 — символ = fix). Возвращает ошибку (сумму квадратов по 8 частям). */
static double fit_glyph(const double p[8][3], int g, const u8 *fix, int which, double fg[3], double bg[3]) {
    const u8 *cv = GLYPH_COV[g];
    double c[8], cm = 0;
    for (int i = 0; i < 8; i++) { c[i] = cv[i] / 255.0; cm += c[i]; }
    cm /= 8;
    double scc = 0;
    for (int i = 0; i < 8; i++) scc += (c[i] - cm) * (c[i] - cm);
    for (int k = 0; k < 3; k++) {
        if (which == 1) {                       /* фон закреплён: p = fix + c (fg - fix) */
            double num = 0, den = 0;
            for (int i = 0; i < 8; i++) { num += c[i] * (p[i][k] - fix[k]); den += c[i] * c[i]; }
            bg[k] = fix[k];
            fg[k] = den > 1e-9 ? fix[k] + num / den : fix[k];
        } else if (which == 2) {                /* символ закреплён: p = bg (1 - c) + c fix */
            double num = 0, den = 0;
            for (int i = 0; i < 8; i++) { num += (1 - c[i]) * (p[i][k] - c[i] * fix[k]); den += (1 - c[i]) * (1 - c[i]); }
            fg[k] = fix[k];
            bg[k] = den > 1e-9 ? num / den : fix[k];
        } else {                                /* оба свободны: прямая регрессия p по c */
            double pm = 0, scp = 0;
            for (int i = 0; i < 8; i++) pm += p[i][k];
            pm /= 8;
            for (int i = 0; i < 8; i++) scp += (c[i] - cm) * (p[i][k] - pm);
            double slope = scc > 1e-9 ? scp / scc : 0;
            bg[k] = pm - slope * cm;
            fg[k] = bg[k] + slope;
        }
        fg[k] = clamp8(fg[k]);
        bg[k] = clamp8(bg[k]);
    }
    double err = 0;
    for (int i = 0; i < 8; i++)
        for (int k = 0; k < 3; k++) {
            double d = bg[k] + c[i] * (fg[k] - bg[k]) - p[i][k];
            err += d * d;
        }
    return err;
}

/* Символы края круга: только «дуги» — на обычном шрифте край читается как кружок, а не как буквы. */
static const char ARC_SET[] = ".,'`\"_-()/\\|[]<>^~:;";
/* Символы заливки картинки: знаки плюс строчные «высоты x» (o a m n u w — единственные символы,
 * закрашивающие нижние 2/3 клетки без верха). Сравнение на снимках (сцены и значки с CDN, 128x36):
 * на мелкой сетке узнаваемость та же, что со всеми 95 символами, на обычной — ASCII-арт вместо
 * «каши из букв», и подбор втрое быстрее (38 символов вместо 95). */
static const char FILL_SET[] = "!\"#$%&'()*+,-./:;<=>?@[\\]^_`{|}~oamnuw";
#ifndef IMG_FILL_SET
#define IMG_FILL_SET FILL_SET
#endif

/* p — 8 цветов частей (слева направо, сверху вниз). fix/which — как в fit_glyph (0 — свободно;
 * 3 — пробовать оба закрепления: для края круга). set — из каких символов выбирать (NULL — все). */
static void cell_fit(const double p[8][3], const u8 *fix, int which, const char *set, ImgCell *out) {
    double best = 1e30, fg[3], bg[3], bfg[3] = { 0, 0, 0 }, bbg[3] = { 0, 0, 0 };
    int bg_ = 0;
    for (int g = 1; g < NG; g++) {
        if (set && !strchr(set, 0x20 + g)) continue;
        for (int m = which == 3 ? 1 : which; m <= (which == 3 ? 2 : which); m++) {
            double e = fit_glyph(p, g, fix, m, fg, bg);
            if (e < best) { best = e; bg_ = g; memcpy(bfg, fg, sizeof fg); memcpy(bbg, bg, sizeof bg); }
        }
    }
    out->ch = (char)(0x20 + bg_);
    for (int k = 0; k < 3; k++) { out->fg[k] = (u8)bfg[k]; out->bg[k] = (u8)bbg[k]; }
}

/* Цвет части i клетки, каким его увидит глаз (обратное к подбору). ch == 0 — прозрачная. */
static void cell_part(const ImgCell *c, int i, const u8 *colbg, double out[3]) {
    if (!c->ch) { for (int k = 0; k < 3; k++) out[k] = colbg[k]; return; }
    int g = (unsigned char)c->ch - 0x20;
    double cv = (g >= 0 && g < NG) ? GLYPH_COV[g][i] / 255.0 : 0;
    for (int k = 0; k < 3; k++) out[k] = c->bg[k] + cv * (c->fg[k] - c->bg[k]);
}

static void cell_make(const Acc *q[8], ImgCell *c) {
    double p[8][3];
    int ymin = 256, ymax = -1;
    double m[3] = { 0, 0, 0 };
    for (int i = 0; i < 8; i++) {
        u32 n = q[i]->n ? q[i]->n : 1;
        p[i][0] = (double)q[i]->r / n; p[i][1] = (double)q[i]->g / n; p[i][2] = (double)q[i]->b / n;
        int y = lum((int)p[i][0], (int)p[i][1], (int)p[i][2]);
        if (y < ymin) ymin = y;
        if (y > ymax) ymax = y;
        for (int k = 0; k < 3; k++) m[k] += p[i][k] / 8;
    }
    if (s_pixels) {                              /* пиксельный режим: клетка — один цвет, буква не нужна */
        c->ch = ' ';
        for (int j = 0; j < 3; j++) c->fg[j] = c->bg[j] = clamp8(m[j]);
        return;
    }
    if (ymax - ymin < UNIFORM_T) {
        int k = lum((int)m[0], (int)m[1], (int)m[2]) * 10 / 256;
        double cov = glyph_mean(RAMP[k] - 0x20);
        c->ch = RAMP[k];
        for (int j = 0; j < 3; j++) {
            c->fg[j] = clamp8(m[j] + RAMP_D * (1 - cov));
            c->bg[j] = clamp8(m[j] - RAMP_D * cov);
        }
        return;
    }
    cell_fit(p, NULL, 0, IMG_FILL_SET, c);
}

/* Тело разбора; любая ошибка libjpeg — longjmp в img_decode. */
static bool dec_body(Dec *d, const u8 *jpg, size_t n, int w, int h, ImgCell *out) {
    struct jpeg_decompress_struct *ci = &d->ci;
    jpeg_create_decompress(ci);
    d->created = true;
    ci->progress = &d->pg;
    ci->mem->max_memory_to_use = DEC_MEM_MAX;
    jpeg_mem_src(ci, jpg, (unsigned long)n);
    if (jpeg_read_header(ci, TRUE) != JPEG_HEADER_OK) return false;
    unsigned W = ci->image_width, H = ci->image_height;
    if (!W || !H || W > DEC_MAX_DIM || H > DEC_MAX_DIM || ci->data_precision != 8) return false;
    if (!((ci->num_components == 1 && ci->jpeg_color_space == JCS_GRAYSCALE) ||
          (ci->num_components == 3 && (ci->jpeg_color_space == JCS_YCbCr || ci->jpeg_color_space == JCS_RGB))))
        return false;
    ci->out_color_space = JCS_RGB;
    ci->dct_method = JDCT_ISLOW;
    ci->do_fancy_upsampling = FALSE;
    ci->do_block_smoothing = FALSE;
    ci->quantize_colors = FALSE;
    ci->buffered_image = FALSE;
    /* DCT-масштабирование M/8: наименьшее, при котором картинка не меньше нужной (2x4 на клетку) */
    unsigned tw = 2u * (unsigned)w, th = 4u * (unsigned)h, M = 1;
    while (M < 8 && ((W * M + 7) / 8 < tw || (H * M + 7) / 8 < th)) M++;
    ci->scale_num = M;
    ci->scale_denom = 8;
    if (!jpeg_start_decompress(ci)) return false;
    unsigned OW = ci->output_width, OH = ci->output_height;
    if (!OW || !OH || OW > DEC_MAX_DIM || OH > DEC_MAX_DIM || ci->output_components != 3) return false;
    int qw = 2 * w, qh = 4 * h;
    for (int i = 0; i <= qw; i++) d->xs[i] = (int)((u64)i * OW / (unsigned)qw);
    int qy = 0;
    while (ci->output_scanline < OH) {
        JSAMPROW rp = d->row;
        if (jpeg_read_scanlines(ci, &rp, 1) != 1) return false;
        int y = (int)ci->output_scanline - 1;
        while (qy < qh) {
            int y0 = (int)((u64)qy * OH / (unsigned)qh), y1 = (int)((u64)(qy + 1) * OH / (unsigned)qh);
            if (y1 < y0 + 1) y1 = y0 + 1;
            if (y < y0) break;
            Acc *a = d->acc + (qy & 3) * qw;
            for (int qx = 0; qx < qw; qx++) {
                int x0 = d->xs[qx], x1 = d->xs[qx + 1];
                if (x1 < x0 + 1) x1 = x0 + 1;
                for (int x = x0; x < x1; x++) {
                    a[qx].r += d->row[3 * x]; a[qx].g += d->row[3 * x + 1]; a[qx].b += d->row[3 * x + 2];
                    a[qx].n++;
                }
            }
            if (y != y1 - 1) break;
            if ((qy & 3) == 3) {                /* все 4 строки частей строки клеток собраны */
                ImgCell *o = out + (qy / 4) * w;
                for (int cx = 0; cx < w; cx++) {
                    const Acc *q[8];
                    for (int r = 0; r < 4; r++) { q[2 * r] = &d->acc[r * qw + 2 * cx]; q[2 * r + 1] = &d->acc[r * qw + 2 * cx + 1]; }
                    cell_make(q, &o[cx]);
                }
                memset(d->acc, 0, sizeof(Acc) * 4 * (size_t)qw);
            }
            qy++;
        }
    }
    return qy == qh;
}

bool img_decode(const u8 *jpg, size_t n, int w, int h, ImgCell *out) {
    if (!jpg || n < 4 || n > DL_MAX || !out || w < 1 || h < 1 || w > IMG_MAX_W || h > IMG_MAX_H) return false;
    if (jpg[0] != 0xFF || jpg[1] != 0xD8 || jpg[2] != 0xFF) return false;
    Dec *d = calloc(1, sizeof *d);
    if (!d) return false;
    d->acc = calloc(8 * (size_t)w, sizeof(Acc));
    if (!d->acc) { free(d); return false; }
    s_jpeak = s_jmem;
    d->ci.err = jpeg_std_error(&d->je.pub);
    d->je.pub.error_exit = j_exit;
    d->je.pub.output_message = j_output;
    d->je.pub.emit_message = j_emit;
    d->pg.progress_monitor = j_progress;
    volatile bool ok = false;                   /* переживает longjmp */
    if (!setjmp(d->je.jb)) ok = dec_body(d, jpg, n, w, h, out);
    if (d->created) jpeg_destroy_decompress(&d->ci);
    wipe(d->acc, 8 * (size_t)w * sizeof(Acc));
    free(d->acc);
    wipe(d, sizeof *d);                         /* строка пикселей и состояние разбора */
    free(d);
    if (!ok) memset(out, 0, sizeof(ImgCell) * (size_t)w * (size_t)h);
    return ok;
}
size_t img_decode_peak(void) { return s_jpeak; }

/* ---------- EXIF Orientation (телефонные фото хранятся боком) ---------- */
static unsigned ex16(const u8 *t, size_t tn, size_t o, bool le) {
    if (o + 2 > tn) return 0;
    return le ? (unsigned)t[o] | (unsigned)t[o + 1] << 8 : (unsigned)t[o] << 8 | (unsigned)t[o + 1];
}
static unsigned ex32(const u8 *t, size_t tn, size_t o, bool le) {
    if (o + 4 > tn) return 0;
    return le ? (u32)t[o] | (u32)t[o + 1] << 8 | (u32)t[o + 2] << 16 | (u32)t[o + 3] << 24
              : (u32)t[o] << 24 | (u32)t[o + 1] << 16 | (u32)t[o + 2] << 8 | (u32)t[o + 3];
}
/* 1 — как хранится; 2/4 — зеркала; 3 — 180°; 5/7 — транспонирование; 6/8 — поворот на 90°. */
static int exif_orientation(const u8 *p, size_t n) {
    if (n < 4 || p[0] != 0xFF || p[1] != 0xD8) return 1;
    size_t i = 2;
    while (i + 4 <= n) {
        if (p[i] != 0xFF) return 1;
        u8 m = p[i + 1];
        if (m == 0xFF) { i++; continue; }                /* заполняющие FF */
        if (m == 0x01 || m == 0xD8 || (m >= 0xD0 && m <= 0xD7)) { i += 2; continue; }
        if (m == 0xD9 || m == 0xDA || m == 0x00) return 1;   /* SOS/EOI: APP1 уже позади */
        size_t len = (size_t)((unsigned)p[i + 2] << 8 | p[i + 3]);
        if (len < 2 || i + 2 + len > n) return 1;
        if (m == 0xE1 && len >= 12 && p[i + 4] == 'E' && p[i + 5] == 'x' && p[i + 6] == 'i' &&
            p[i + 7] == 'f' && !p[i + 8] && !p[i + 9]) {
            const u8 *t = p + i + 10;
            size_t tn = len - 8;
            bool le = t[0] == 'I' && t[1] == 'I';
            if ((!(le || (t[0] == 'M' && t[1] == 'M'))) || tn < 8) return 1;
            size_t ifd = ex32(t, tn, 4, le);
            if (ifd < 8 || ifd + 2 > tn) return 1;
            unsigned cnt = ex16(t, tn, ifd, le);
            if (cnt > 512) return 1;
            for (unsigned k = 0; k < cnt; k++) {
                size_t e = ifd + 2 + (size_t)k * 12;
                if (e + 12 > tn) return 1;
                if (ex16(t, tn, e, le) == 0x0112) {
                    unsigned v = ex16(t, tn, e + 8, le);
                    return v >= 1 && v <= 8 ? (int)v : 1;
                }
            }
            return 1;
        }
        i += 2 + len;
    }
    return 1;
}
/* Привести BGRA-буфер к upright-виду. Возвращает тот же pix, если памяти не хватило. */
static u32 *exif_apply(u32 *pix, int *w, int *h, int ori) {
    if (ori <= 1 || ori > 8 || !pix || !*w || !*h) return pix;
    int sw = *w, sh = *h;
    bool rot = ori >= 5;
    int dw = rot ? sh : sw, dh = rot ? sw : sh;
    u32 *dst = malloc((size_t)dw * (size_t)dh * 4);
    if (!dst) return pix;
    for (int y = 0; y < dh; y++) {
        u32 *o = dst + (size_t)y * dw;
        for (int x = 0; x < dw; x++) {
            int sx, sy;
            switch (ori) {
                case 2: sx = sw - 1 - x; sy = y; break;             /* зеркало горизонт. */
                case 3: sx = sw - 1 - x; sy = sh - 1 - y; break;    /* 180° */
                case 4: sx = x; sy = sh - 1 - y; break;             /* зеркало вертик. */
                case 5: sx = y; sy = x; break;                      /* транспонирование */
                case 6: sx = y; sy = sh - 1 - x; break;             /* 90° по часовой */
                case 7: sx = sw - 1 - y; sy = sh - 1 - x; break;    /* противо-транспонирование */
                default: sx = sw - 1 - y; sy = x; break;            /* 8: 90° против часовой */
            }
            o[x] = pix[(size_t)sy * sw + sx];
        }
    }
    wipe(pix, (size_t)sw * (size_t)sh * 4);
    free(pix);
    *w = dw;
    *h = dh;
    return dst;
}

/* ---------- разбор JPEG в BGRA (класс BGRA: пределы шире, ответ прокси — 60-250 КБ) ---------- */
static bool dec_bgra_body(Dec *d, const u8 *jpg, size_t n, u32 **out, int *ow, int *oh) {
    struct jpeg_decompress_struct *ci = &d->ci;
    jpeg_create_decompress(ci);
    d->created = true;
    ci->progress = &d->pg;
    ci->mem->max_memory_to_use = BG_JMEM;
    jpeg_mem_src(ci, jpg, (unsigned long)n);
    if (jpeg_read_header(ci, TRUE) != JPEG_HEADER_OK) return false;
    unsigned W = ci->image_width, H = ci->image_height;
    if (!W || !H || ci->data_precision != 8) return false;
    if (!((ci->num_components == 1 && ci->jpeg_color_space == JCS_GRAYSCALE) ||
          (ci->num_components == 3 && (ci->jpeg_color_space == JCS_YCbCr || ci->jpeg_color_space == JCS_RGB))))
        return false;
    ci->out_color_space = JCS_RGB;
    ci->dct_method = JDCT_ISLOW;
    ci->do_fancy_upsampling = TRUE;             /* плавное расширение хромы: меньше блоков на краях цвета */
    ci->do_block_smoothing = FALSE;
    ci->quantize_colors = FALSE;
    ci->buffered_image = FALSE;
    /* DCT-масштабирование M/8: наибольшее, при котором картинка влезает в пределы класса.
     * Предел декода — BG_DEC_PX (площадь окна), не BG_REQ_PX: прокси мог прислать оригинал больше
     * запрошенного — декодируем к размеру окна, чтобы растр не увеличивать. Округление вверх
     * в каждом размере — то же, что даст libjpeg: без «декод не влез» после выбора масштаба. */
    unsigned M = 8;
    while (M > 1 && ((W * M + 7) / 8 > BG_REQ_SIDE || (H * M + 7) / 8 > BG_REQ_SIDE ||
                     (u64)((W * M + 7) / 8) * ((H * M + 7) / 8) > BG_DEC_PX)) M--;
    ci->scale_num = M;
    ci->scale_denom = 8;
    if (!jpeg_start_decompress(ci)) return false;
    unsigned OW = ci->output_width, OH = ci->output_height;
    if (!OW || !OH || OW > BG_REQ_SIDE || OH > BG_REQ_SIDE || (u64)OW * OH > BG_DEC_PX || ci->output_components != 3) return false;
    u32 *pix = malloc((size_t)OW * OH * 4);
    if (!pix) return false;
    JSAMPROW rp = d->row;
    unsigned y = 0;
    while (ci->output_scanline < OH) {
        if (jpeg_read_scanlines(ci, &rp, 1) != 1) { wipe(pix, (size_t)OW * OH * 4); free(pix); return false; }
        u32 *o = pix + (size_t)y * OW;
        for (unsigned x = 0; x < OW; x++)
            o[x] = 0xff000000u | (u32)d->row[3 * x] << 16 | (u32)d->row[3 * x + 1] << 8 | d->row[3 * x + 2];
        y++;
    }
    int ori = exif_orientation(jpg, n);
    if (ori > 1) {
        int tw = (int)OW, th = (int)OH;
        u32 *rot = exif_apply(pix, &tw, &th, ori);
        if (rot != pix) { pix = rot; OW = (unsigned)tw; OH = (unsigned)th; }   /* память не выделилась — как есть */
    }
    *out = pix;
    *ow = (int)OW;
    *oh = (int)OH;
    return true;
}
static bool img_decode_bgra(const u8 *jpg, size_t n, u32 **out, int *ow, int *oh) {
    if (!jpg || n < 4 || n > BG_DL_MAX || !out || !ow || !oh) return false;
    *out = NULL;
    if (jpg[0] != 0xFF || jpg[1] != 0xD8 || jpg[2] != 0xFF) return false;
    Dec *d = calloc(1, sizeof *d);
    if (!d) return false;
    s_jpeak = s_jmem;
    d->ci.err = jpeg_std_error(&d->je.pub);
    d->je.pub.error_exit = j_exit;
    d->je.pub.output_message = j_output;
    d->je.pub.emit_message = j_emit;
    d->pg.progress_monitor = j_progress;
    img_jpeg_thread_limit(BG_JMEM);             /* предел памяти только этого разбора (камера не на этом потоке) */
    volatile bool ok = false;                   /* переживает longjmp */
    if (!setjmp(d->je.jb)) ok = dec_bgra_body(d, jpg, n, out, ow, oh);
    img_jpeg_thread_limit(0);
    if (d->created) jpeg_destroy_decompress(&d->ci);
    wipe(d, sizeof *d);                         /* строка пикселей и состояние разбора */
    free(d);
    if (!ok) *out = NULL;
    return ok;
}

/* ---------- разбор PNG в BGRA (оригинал фото просмотра; у APNG берём первый кадр) ---------- */
typedef struct { u32 *pix; int w, h; } PngFirst;
static void png_first(void *ud, const uint32_t *pix, int w, int h, int delay) {
    PngFirst *p = ud;
    (void)delay;
    if (p->pix || w < 1 || h < 1) return;
    size_t n = (size_t)w * (size_t)h;
    u32 *out = malloc(n * 4);
    if (!out) return;
    memcpy(out, pix, n * 4);
    p->pix = out;
    p->w = w;
    p->h = h;
}
static bool img_decode_png_bgra(const u8 *png, size_t n, u32 **out, int *ow, int *oh) {
    static const u8 SIG[8] = { 0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a };
    if (!png || n < 8 || n > BG_DL_MAX || !out || !ow || !oh) return false;
    *out = NULL;
    if (memcmp(png, SIG, 8)) return false;
    if (n < 33 || memcmp(png + 12, "IHDR", 4)) return false;
    u32 W = ((u32)png[16] << 24) | ((u32)png[17] << 16) | ((u32)png[18] << 8) | png[19];
    u32 H = ((u32)png[20] << 24) | ((u32)png[21] << 16) | ((u32)png[22] << 8) | png[23];
    if (!W || !H || W > BG_REQ_SIDE || H > BG_REQ_SIDE || (i64)W * H > BG_REQ_MAXPX) return false;   /* заведомо вне бюджета — не разбираем */
    PngFirst p = { NULL, 0, 0 };
    /* apng.c: обычный PNG без fcTL — тоже один кадр (вся картинка из IDAT) */
    if (!apng_decode(png, n, 1, png_first, &p) || !p.pix) {
        if (p.pix) { wipe(p.pix, (size_t)p.w * p.h * 4); free(p.pix); }
        return false;
    }
    if (p.w > BG_REQ_SIDE || p.h > BG_REQ_SIDE || (i64)p.w * p.h > BG_DEC_PX) {
        wipe(p.pix, (size_t)p.w * p.h * 4);
        free(p.pix);
        return false;
    }
    *out = p.pix;
    *ow = p.w;
    *oh = p.h;
    return true;
}
/* Любая картинка просмотра: PNG (оригинал) или JPEG (оригинал/копия прокси). */
static bool img_decode_any_bgra(const u8 *d, size_t n, u32 **out, int *ow, int *oh) {
    if (d && n >= 8 && d[0] == 0x89 && !memcmp(d + 1, "PNG", 3)) return img_decode_png_bgra(d, n, out, ow, oh);
    return img_decode_bgra(d, n, out, ow, oh);
}

/* ======================= адреса ======================= */
static bool is_hex(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }
static bool is_dig(char c) { return c >= '0' && c <= '9'; }

/* Хэш аватара: 32 hex или "a_" + 32 hex (анимированный: .jpg даёт первый кадр). */
static bool avatar_hash_ok(const char *s) {
    if (!strncmp(s, "a_", 2)) s += 2;
    int i = 0;
    for (; s[i]; i++) if (i >= 32 || !is_hex(s[i])) return false;
    return i == 32;
}

static u64 fnv(u64 hsh, const void *p, size_t n) {
    const u8 *b = p;
    for (size_t i = 0; i < n; i++) { hsh ^= b[i]; hsh *= 1099511628211ULL; }
    return hsh;
}
#define FNV0 14695981039346656037ULL

/* Хост картинок Discord: cdn.discordapp.com, media.discordapp.net и images-ext-N.discordapp.net
 * (прокси для картинок со сторонних хостов — GIF с Tenor/Giphy). *hostn — длина «хост/». */
static bool img_host(const char *u, size_t *hostn) {
    static const char M[] = "https://media.discordapp.net/", C[] = "https://cdn.discordapp.com/", X[] = "https://images-ext-";
    if (!strncmp(u, M, sizeof M - 1)) { *hostn = sizeof M - 1; return true; }
    if (!strncmp(u, C, sizeof C - 1)) { *hostn = sizeof C - 1; return true; }
    if (!strncmp(u, X, sizeof X - 1)) {              /* https://images-ext-<одна-две цифры>.discordapp.net/ */
        size_t i = sizeof X - 1;
        int d = 0;
        while (u[i] >= '0' && u[i] <= '9' && d < 2) { i++; d++; }
        if (d && !strncmp(u + i, ".discordapp.net/", 16)) { *hostn = i + 16; return true; }
    }
    return false;
}
/* Имя файла (путь до '?') кончается на .gif? Для внешней картинки путь — это оригинал, у него имя
 * файла последнее; у вложения — своё. Только так и узнаём GIF: содержимое ответа проверяется отдельно
 * (магия GIF8 в dl_finish). */
static bool path_gif(const char *p, size_t n) {
    size_t d = n;
    for (size_t i = 0; i < n; i++) if (p[i] == '.') d = i;
    if (d + 4 > n || p[d] != '.' || memchr(p + d + 4, '/', n - d - 4)) return false;
    return (p[d + 1] | 0x20) == 'g' && (p[d + 2] | 0x20) == 'i' && (p[d + 3] | 0x20) == 'f';
}
/* Пометка gifv-эмбеда от store.c («astra_gifv=1» в запросе адреса): klipy отдаёт прокси путь .webp,
 * а тип эмбеда в store не сохраняется — по одному адресу узнаём, что это GIF и прокси умеет format=gif. */
static bool mark_gifv(const char *q) {
    if (!q) return false;
    for (const char *p = q; (p = strstr(p, "astra_gifv=")); p += 11)
        if ((p == q || p[-1] == '?' || p[-1] == '&') && p[11] == '1' &&
            (p[12] == 0 || p[12] == '&' || p[12] == '#')) return true;
    return false;
}
/* true — адрес ведёт на GIF-картинку (значит, запрос к прокси с format=gif: настоящая анимация). */
bool img_url_gif(const char *u) {
    size_t hostn;
    if (!u || !img_host(u, &hostn)) return false;
    const char *path = u + hostn;
    const char *q = strchr(path, '?');
    return path_gif(path, q ? (size_t)(q - path) : strlen(path)) || mark_gifv(q);
}

/* Путь вложения оканчивается на .png/.jpg/.jpeg (регистр любой): оригинал такого фото разбираем сами. */
static bool att_photo_path(const char *p, size_t n) {
    size_t d = n;
    for (size_t i = 0; i < n; i++) if (p[i] == '.') d = i;
    if (d >= n) return false;
    size_t e = n - d;
    char a = p[d + 1] | 0x20;
    char b = e > 2 ? p[d + 2] | 0x20 : 0;
    char c = e > 3 ? p[d + 3] | 0x20 : 0;
    char f = e > 4 ? p[d + 4] | 0x20 : 0;
    if (e == 4 && a == 'p' && b == 'n' && c == 'g') return true;
    if (e == 4 && a == 'j' && b == 'p' && c == 'g') return true;
    if (e == 5 && a == 'j' && b == 'p' && c == 'e' && f == 'g') return true;
    return false;
}

/* Вложение-фото (png/jpg/jpeg) — единственный вид, который просмотрщик рисует растром 1:1.
 * GIF и webp остаются клеточным путём: медиапрокси отдаёт GIF статичным кадром (JPEG), а растр
 * BGRA не умеет анимировать; внешние webp-оригиналы тоже не разбираются. */
bool img_view_photo(const char *u) {
    size_t hostn;
    if (!u || !img_host(u, &hostn)) return false;
    const char *path = u + hostn;
    const char *q = strchr(path, '?');
    return att_photo_path(path, q ? (size_t)(q - path) : strlen(path));
}

/* Подпись вложения (ex/is/hm) — общая у адреса прокси и адреса оригинала. */
typedef struct {
    size_t pathn;                               /* путь до '?' */
    char sig[3][130];
} AttSig;
static const char *const ATT_SK[3] = { "ex", "is", "hm" };

/* Разбор пути вложения: attachments/<цифры>/<цифры>/<имя>?ex=&is=&hm=. Прочие параметры отбрасываются. */
static bool att_parse(const char *path, AttSig *a) {
    const char *p = path;
    if (strncmp(p, "attachments/", 12)) return false;
    p += 12;
    for (int part = 0; part < 2; part++) {
        int k = 0;
        while (is_dig(p[k])) k++;
        if (k < 1 || k > 20 || p[k] != '/') return false;
        p += k + 1;
    }
    int k = 0;
    for (;; k++) {
        char c = p[k];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || is_dig(c) || c == '.' || c == '_' || c == '-') continue;
        if (c == '%' && is_hex(p[k + 1] | 0x20) && is_hex(p[k + 2] | 0x20)) { k += 2; continue; }
        break;
    }
    if (k < 1 || k > 200 || (p[k] && p[k] != '?')) return false;
    a->pathn = (size_t)(p + k - path);
    memset(a->sig, 0, sizeof a->sig);
    const char *q = p[k] == '?' ? p + k + 1 : p + k;
    while (*q) {
        size_t n = strcspn(q, "&");
        const char *eq = memchr(q, '=', n);
        if (eq) {
            for (int i = 0; i < 3; i++) {
                if ((size_t)(eq - q) != 2 || memcmp(q, ATT_SK[i], 2)) continue;
                size_t vn = n - 3;
                if (vn < 1 || vn >= sizeof a->sig[i] || a->sig[i][0]) return false;   /* повтор — подозрительно */
                for (size_t j = 0; j < vn; j++) if (!is_hex(eq[1 + j])) return false;
                memcpy(a->sig[i], eq + 1, vn);
                a->sig[i][vn] = 0;
            }
        }
        q += n;
        if (*q == '&') q++;
    }
    return true;
}

/* Вложение: https://(media.discordapp.net|cdn.discordapp.com)/attachments/<цифры>/<цифры>/<имя>
 * [?ex=hex&is=hex&hm=hex&...]. Результат — адрес медиапрокси (он умеет уменьшать и перекодировать)
 * с подписью ex/is/hm и нашими format/width/height; прочие параметры отбрасываются.
 * И прокси чужой картинки: https://(media.discordapp.net|images-ext-N.discordapp.net)/external/
 * <подпись>/<оригинал> — оригинал лежит в пути, запрос идёт к Discord; там quality прокси отвергает
 * (400) — не даём. *key — от пути (подпись меняется со временем, картинка — нет).
 * gif — разрешить format=gif (настоящий GIF с кадрами): клеткам и растру анимации даём, растр класса
 * BGRA (просмотр, там JPEG-разбор) — нет, иначе на экране пусто. Для GIF прокси получает и width/height:
 * он ужимает кадры под размер клеток/слота (тяжёлая Klipy-гифка 498x337 вместо 9,2 МБ влезает в лимит). */
static bool att_url(const char *u, int pw, int ph, bool gif, char *out, size_t outn, u64 *key) {
    size_t hostn;
    if (!img_host(u, &hostn)) return false;
    const char *path = u + hostn;
    if (!strncmp(path, "external/", 9)) {            /* картинка со стороннего хоста, отданная прокси Discord */
        const char *oq = strchr(path, '?');          /* запрос оригинала, если он есть — подпись его покрывает */
        size_t opn = oq ? (size_t)(oq - path) : strlen(path);
        if (opn < 12 || opn > 500) return false;
        for (size_t i = 0; i < opn; i++) {
            unsigned char c = (unsigned char)path[i];
            if (c < 0x21 || c == 0x7F || c == '\\' || c == '#' || c == '"') return false;
            if (c == '.' && i + 1 < opn && path[i + 1] == '.') return false;   /* без подъёма по пути */
        }
        bool gf = gif && (path_gif(path, opn) || mark_gifv(oq));   /* gifv-эмбед: путь .webp, но это GIF */
        int orr;
        if (gf) orr = snprintf(out, outn, "%.*s%.*s%s%cformat=gif&width=%d&height=%d",
                               (int)hostn, u, (int)opn, path, oq ? oq : "", oq ? '&' : '?', pw, ph);
        else orr = snprintf(out, outn, "%.*s%.*s%s%cformat=jpeg&width=%d&height=%d",
                            (int)hostn, u, (int)opn, path, oq ? oq : "", oq ? '&' : '?', pw, ph);
        if (orr <= 0 || (size_t)orr >= outn) return false;
        *key = fnv(FNV0, path, strlen(path));
        return true;
    }
    AttSig a;
    if (!att_parse(path, &a)) return false;
    int r = snprintf(out, outn, "%s%.*s?", "https://media.discordapp.net/", (int)a.pathn, path);
    for (int i = 0; i < 3 && r > 0 && (size_t)r < outn; i++)
        if (a.sig[i][0]) r += snprintf(out + r, outn - (size_t)r, "%s=%s&", ATT_SK[i], a.sig[i]);
    if (r <= 0 || (size_t)r >= outn) return false;
    bool gf = gif && path_gif(path, a.pathn);
    if (gf) r += snprintf(out + r, outn - (size_t)r, "format=gif&width=%d&height=%d", pw, ph);   /* настоящий GIF под размер клеток/слота */
    else r += snprintf(out + r, outn - (size_t)r, "format=jpeg&width=%d&height=%d", pw, ph);   /* quality прокси отвергает (400) */
    if ((size_t)r >= outn) return false;
    *key = fnv(FNV0, path, a.pathn);
    return true;
}

/* Оригинал фото-вложения с cdn.discordapp.com: подпись ex/is/hm та же (она считается от пути),
 * перекодирования прокси нет — просмотр 1:1, пиксель в пиксель. Только png/jpg/jpeg: их разбор
 * (apng.c/img.c) даёт настоящий растр; gif/webp и прочее — через прокси. */
static bool att_orig_url(const char *u, char *out, size_t outn, u64 *key) {
    size_t hostn;
    if (!img_host(u, &hostn)) return false;
    const char *path = u + hostn;
    AttSig a;
    if (!att_parse(path, &a) || !att_photo_path(path, a.pathn)) return false;
    int r = snprintf(out, outn, "%s%.*s", "https://cdn.discordapp.com/", (int)a.pathn, path);
    char sep = '?';
    for (int i = 0; i < 3 && r > 0 && (size_t)r < outn; i++)
        if (a.sig[i][0]) {
            r += snprintf(out + r, outn - (size_t)r, "%c%s=%s", sep, ATT_SK[i], a.sig[i]);
            sep = '&';
        }
    if (r <= 0 || (size_t)r >= outn) return false;
    *key = fnv(FNV0, path, a.pathn);            /* тот же ключ, что у прокси-копии: запись кэша одна */
    return true;
}

/* Адрес для растрового просмотра: 1 — оригинал (резкость 1:1, без JPEG прокси), 0 — уменьшенная
 * копия прокси, -1 — адрес не наш. Оригинал — только когда он не больше бюджета растра и не
 * потребует увеличения (зум крупнее источника — прокси отдаст увеличенную копию). */
static int view_url(const char *url, int sw, int sh, int rw, int rh, char *out, size_t outn, u64 *key) {
    if (sw > 0 && sh > 0 && sw <= BG_REQ_SIDE && sh <= BG_REQ_SIDE &&
        (i64)sw * sh <= BG_REQ_MAXPX && rw <= sw && rh <= sh &&
        att_orig_url(url, out, outn, key)) return 1;
    return att_url(url, rw, rh, false, out, outn, key) ? 0 : -1;
}

/* JPEG-копия прокси из адреса оригинала — запасной путь, если оригинал не отдали или не разобрали. */
static char *bg_proxy_url(const char *o, int rw, int rh) {
    static const char C[] = "https://cdn.discordapp.com/", M[] = "https://media.discordapp.net/";
    const char *path;
    if (!strncmp(o, C, sizeof C - 1)) path = o + sizeof C - 1;
    else if (!strncmp(o, M, sizeof M - 1)) path = o + sizeof M - 1;
    else return NULL;
    size_t cap = (sizeof M - 1) + strlen(path) + 64;
    char *u = malloc(cap);
    if (!u) return NULL;
    int r = snprintf(u, cap, "%s%s%cformat=jpeg&width=%d&height=%d",
                     M, path, strchr(path, '?') ? '&' : '?', rw, rh);
    if (r <= 0 || (size_t)r >= cap) { free(u); return NULL; }
    return u;
}

/* ======================= только видимое: клетки текущего кадра и очередь =======================
 * Картинки не хранятся (требование владельца): готовые клетки живут, только пока картинка на
 * экране. img_frame() в начале кадра затирает и освобождает всё, что не запрашивали в прошлом
 * кадре (и прерывает его загрузку). Вернулась на экран — скачать и перекодировать заново.
 * Исключение (решение владельца 11.11.2026): готовые аватары и значки (K_AV), ушедшие с экрана, остаются
 * в памяти, пока их клетки вместе не больше AV_KEEP_BYTES, — при прокрутке ленты те же люди не
 * скачиваются заново. Вытесняется тот, кого дольше всех не показывали; место под видимое важнее.
 * Растры K_BG — ещё одно решение владельца (кэш картинок в чате): не показывали BG_KEEP_MS (2-3 мин) —
 * выгрузка, даже если суммарно меньше BG_KEEP_BYTES; вернулась на экран — скачать и перекодировать заново.
 * Картинок в кэше растров не больше BG_KEEP_N (LRU, старейший невидимый - вон); у аватаров свой
 * лимит (AV_BG_N штук, AV_BG_BYTES байт) - строгий контроль памяти, лента не съедает просмотр.
 * Только в памяти (на диск ничего), при освобождении — затирание; превью вложений (K_PV) — как раньше.
 * Чтобы не долбить CDN при прокрутке, загрузка начинается, только если картинка видна не меньше
 * LOAD_DELAY_MS подряд; одновременно — до DL_PAR мелких загрузок (клетки, аватары/значки/эмодзи,
 * мелкие растры) и до DL_HEAVY_PAR тяжёлых (GIF/Lottie/APNG и крупные растры; через VLESS — одна,
 * чтобы не забивать общий туннель). Неудачи помнятся только ключом (64 бита, без данных картинки),
 * чтобы не повторять их по кругу. */
#define NENT 192                                /* картинок на экране одновременно, не больше */
#define FRAME_MAX_BYTES (512u << 10)            /* жёсткий предел клеток видимого кадра */
#define LOAD_DELAY_MS 150                       /* картинка должна быть видна столько, прежде чем качать */
#define NFAIL 32                                /* ключи неудачных загрузок */
#define AV_KEEP_BYTES (32u << 10)               /* аватары вне экрана: до 32 КБ клеток (~35 аватаров 16x8) */
enum { ST_FREE, ST_WANT, ST_LOAD, ST_READY, ST_FAIL };
enum { K_AV = 1, K_PV = 2, K_BG = 3 };          /* K_BG — класс BGRA (просмотр/аватар крупно, окно) */
typedef struct {
    u64 key;
    u8 state, kind, px;                         /* px — режим клетки при запросе: слой окна (пиксели) или ASCII */
    u8 av;                                      /* K_BG: растр аватара (avatars/) — свой лимит, не считает к LRU картинок */
    u16 up;                                     /* K_BG: сторона последнего заказа — перекачка только если новая больше
                                                 * (32 -> 64 -> 512 за три шага; повтор того же размера не штормит) */
    u8 orig;                                    /* K_BG: загрузка — оригинал вложения (png/jpeg), не JPEG-копия прокси */
    u8 busy;                                    /* идёт пошаговая раскадровка Lottie: запись не трогать */
    u16 w, h;                                   /* размер в клетках (K_BG — декодированные пиксели) */
    u32 gen;                                    /* кадр последнего запроса */
    i64 seen_at;                                /* когда впервые запрошено (пауза перед загрузкой) */
    i64 shown_at;                               /* когда показано в последний раз (K_BG): отсчёт выгрузки BG_KEEP_MS */
    char *url;                                  /* пока не готово */
    ImgCell *cells;                             /* ST_READY */
    ImgCell *anim;                              /* ST_READY + анимация: animn блоков клеток w x h (GIF, стикер) */
    u16 *adel;                                  /* длительности кадров, мс (animn штук) */
    u16 animn, animi;                           /* сколько кадров и какой сейчас */
    u8 maxf;                                    /* предел кадров при загрузке (0 — общий) */
    i64 anim_t;                                 /* когда переключиться на следующий кадр */
    u32 *pix;                                   /* ST_READY (K_BG): BGRA w x h */
    struct LottieRun *lrun;                     /* K_BG: живой рендер Lottie-стикера (растр по кадрам) */
    u32 *lframes;                               /* его готовые кадры (BGRA lfw x lfh), пока не все — префикс */
    u16 lfn;                                    /* сколько кадров уже готово */
    u16 lfi;                                    /* какой кадр сейчас */
    i64 lft;                                    /* когда менять кадр */
    int lfw, lfh;                               /* размер сохранённого кадра (вполовину области) */
    u8 lrp;                                     /* эта загрузка — для живого рендера (не декодировать клетки) */
    u8 panim;                                   /* эта загрузка — растровые кадры анимации (APNG/GIF для слота) */
    u8 astk;                                    /* клеточные кадры: 1 — стикер (общий предел 3/6), 0 — GIF */
    u8 txt;                                     /* эта загрузка — текстовое вложение (превью первых КБ) */
    u8 ufl;                                     /* кэш класса url: биты UF_* (см. url_flags) */
    u32 *fit_dst; int fit_dw, fit_dh; u32 fit_bar;   /* последний вписанный кадр (K_BG): тот же запрос — без пересборки */
    u8 fit_noup;                                /* тот кадр вписан с no_up (мелкие — натуральный размер) */
    int fit_zoom, fit_px, fit_py;               /* тот кадр: масштаб (проценты вписанного) и панорама */
} Ent;
static Ent s_e[NENT];
#define ACT_WORDS ((NENT + 63) / 64)
static u64 s_act[ACT_WORDS];                    /* занятые записи s_e: бит i — state != ST_FREE */
static int s_nact;                              /* сколько занято (count_used без обхода) */
static int s_want_n;                            /* сколько ждёт загрузки (state == ST_WANT) */
/* Единственная точка смены state: держит битовую карту и счётчики в согласии. */
static void ent_set(Ent *e, u8 st) {
    u8 old = e->state;
    if (old != st) {
        if (old == ST_WANT) s_want_n--;
        if (st == ST_WANT) s_want_n++;
    }
    int i = (int)(e - s_e);
    u64 m = 1ull << (i & 63);
    if (st == ST_FREE) {
        if (s_act[i >> 6] & m) { s_act[i >> 6] &= ~m; s_nact--; }
    } else if (!(s_act[i >> 6] & m)) {
        s_act[i >> 6] |= m;
        s_nact++;
    }
    e->state = st;
}
static Ent *free_ent(void) {
    for (int w = 0; w < ACT_WORDS; w++) {
        u64 inv = ~s_act[w];
        if (w == ACT_WORDS - 1 && (NENT & 63)) inv &= (1ull << (NENT & 63)) - 1;
        if (inv) return &s_e[(w << 6) + __builtin_ctzll(inv)];
    }
    return NULL;
}
#define FOR_ACT(e) \
    for (int _aw = 0; _aw < ACT_WORDS; _aw++) \
        for (u64 _ab = s_act[_aw]; _ab; _ab &= _ab - 1) \
            for (Ent *e = &s_e[(_aw << 6) + __builtin_ctzll(_ab)], *_ae = e; _ae; _ae = NULL)
static bool s_on, s_frames;
static u32 s_gen;
static size_t s_bytes;
static size_t s_anbytes;                        /* кадры анимации (GIF/стикер), свой предел ANIM_MAX_BYTES */
static size_t s_bgbytes;                        /* декодированные пиксели K_BG (свой предел) */
static struct { u64 key; i64 until; } s_fail[NFAIL];
static int s_nfail;
static void dl_end(void);
static void dl_abort(Ent *e);
static void dl_fds_refresh(void);                /* сокеты многозапросника — главному циклу (как UP.fd в net.c) */
static bool dl_heavy(const char *u);            /* GIF/Lottie: файл нужен целиком (предел ответа выше) */
static void lrun_cancel(Ent *e);                /* отмена пошаговой раскадровки Lottie для записи */
static int stick_max(void);
static int gif_count(void);
static int sticker_count(void);
static bool anim_room(bool stk);                /* предел вида анимаций: 3 GIF / 4 (8) стикеров */
static void pa_expire(void);                    /* растровые кадры анимаций: давно не показанные — вон */
static Ent *anim_lru(const Ent *skip);          /* старейшая невидимая анимация — под вытеснение */
static bool img_decode_bgra(const u8 *jpg, size_t n, u32 **out, int *ow, int *oh);

static size_t ent_bytes(const Ent *e) { return e->kind == K_BG ? (size_t)e->w * (size_t)e->h * 4 : sizeof(ImgCell) * (size_t)e->w * (size_t)e->h; }
/* Кадры анимации (отдельный бюджет ANIM_MAX_BYTES): блок на все кадры сразу. */
static size_t anim_bytes(const Ent *e) { return e->anim ? (size_t)e->animn * e->w * e->h * sizeof(ImgCell) : 0; }
/* Готовые клетки: у анимации — текущий кадр из блока, у обычной картинки — cells. */
static const ImgCell *ent_cells(const Ent *e) {
    if (e->anim) return e->anim + (size_t)e->animi * e->w * e->h;
    return e->cells;
}
static void ent_free(Ent *e) {
    size_t fr = 0;
    lrun_cancel(e);
    if (e->lframes) {
        size_t nb = e->lrun ? (size_t)lottie_run_count(e->lrun) * (size_t)e->lfw * (size_t)e->lfh * 4 : 0;
        wipe(e->lframes, nb);
        free(e->lframes);
        fr += nb;
        e->lframes = NULL;
    }
    if (e->lrun) { lottie_run_end(e->lrun); e->lrun = NULL; }
    if (e->state == ST_LOAD) dl_abort(e);
    if (e->cells) { size_t nb = ent_bytes(e); s_bytes -= nb; wipe(e->cells, nb); free(e->cells); fr += nb; }
    if (e->anim) { size_t nb = anim_bytes(e); s_anbytes -= nb; wipe(e->anim, nb); free(e->anim); fr += nb; }
    if (e->adel) { wipe(e->adel, (size_t)e->animn * sizeof(u16)); free(e->adel); }
    if (e->pix) { size_t nb = ent_bytes(e); s_bgbytes -= nb; wipe(e->pix, nb); free(e->pix); fr += nb; }
    free(e->url);
    ent_set(e, ST_FREE);
    memset(e, 0, sizeof *e);
    mem_trim_note(fr);                           /* крупные растры/кадры — вернуть системе (mem_trim_tick) */
}
static int count_used(void) { return s_nact; }
static void fail_add(u64 key, i64 until) {
    for (int i = 0; i < NFAIL; i++) if (s_fail[i].key == key) { s_fail[i].until = until; return; }
    s_fail[s_nfail].key = key;
    s_fail[s_nfail].until = until;
    s_nfail = (s_nfail + 1) % NFAIL;
}
/* Тяжёлые анимации (GIF-вложение, APNG/Lottie-стикер): при «Поддержке тяжёлых стикеров» качаем и играем
 * в безопасных потолках, при выключенной настройке — прежние жёсткие пределы (GIF_DL_MAX / 100 кадров).
 * 10 МБ на файл (Klipy-гифка 498x337 в GIF от прокси весит 9,2 МБ); Lottie .json — 4 МБ
 * (разбор JSON дорогой по памяти); кадры — выборкой в те же бюджеты.
 * 1.1.9: гифки от прокси бывают тяжелее 10 МБ (жалоба «слишком тяжёлая» при включённой поддержке) —
 * предел поднят до 20 МБ, потоковый слот и общий бюджет — согласованно (PANIM_STREAM_ONE/PANIM_TOTAL). */
#define HEAVY_DL_MAX (20u << 20)
#define LOTTIE_DL_MAX (4u << 20)

/* Тяжёлые анимации (сотни кадров): не запускаем вовсе, интерфейс пишет об этом вместо картинки. */
static u64 s_heavy[16];
static int s_nheavy;
static bool heavy_has(u64 key) { for (int i = 0; i < s_nheavy; i++) if (s_heavy[i] == key) return true; return false; }
static void heavy_add(u64 key) { if (s_nheavy < 16 && !heavy_has(key)) s_heavy[s_nheavy++] = key; }
/* Живой Lottie-стикер (lrp) качается по ключу размера (live_key), а интерфейс спрашивает
 * «слишком тяжёлая?» по ключу адреса .json (img_anim_heavy) — отмечаем оба ключа. */
static void heavy_add_ent(Ent *e, u64 key) {
    heavy_add(key);
    if (e && e->lrp && e->url) {
        u64 hk = fnv(FNV0, e->url, strlen(e->url));
        if (!heavy_has(hk)) heavy_add(hk);
    }
}
/* Файл, который нужен целиком ради кадров: GIF-вложение, APNG- (.png) или Lottie-стикер (.json). */
static bool heavy_url(const char *u) {
    return u && (strstr(u, "format=gif") || (strstr(u, "/stickers/") && (strstr(u, ".png") || strstr(u, ".json"))));
}
/* Тяжёлая загрузка (GIF/Lottie: файл нужен целиком) — отдельный предел одновременности. */
static bool dl_heavy(const char *u) {
    return u && (strstr(u, "format=gif") || strstr(u, ".json") != NULL ||
                 (strstr(u, "/stickers/") && strstr(u, ".png")));
}
enum { UF_VALID = 1, UF_HURL = 2, UF_DHEAVY = 4, UF_JSON = 8 };
/* Класс адреса считается один раз при установке/смене url, а не в каждом write/scan. */
static u8 url_flags(const char *u) {
    u8 f = UF_VALID;
    if (heavy_url(u)) f |= UF_HURL;
    if (dl_heavy(u)) f |= UF_DHEAVY;
    if (u && strstr(u, ".json")) f |= UF_JSON;
    return f;
}
static u8 ent_flags(const Ent *e) {
    if (e->ufl & UF_VALID) return e->ufl;
    return url_flags(e->url);                    /* временные Ent в тестах и до want */
}
static void ent_url_cache(Ent *e) { e->ufl = url_flags(e->url); }
static size_t ent_anim_dl_max(const Ent *e) {
    if (!prefs()->stickheavy) return GIF_DL_MAX;
    return (ent_flags(e) & UF_JSON) ? LOTTIE_DL_MAX : HEAVY_DL_MAX;
}
/* Предел ответа CDN по классу запроса: BGRA-растр — BG_DL_MAX; тяжёлая анимация — ent_anim_dl_max; прочее — DL_MAX. */
static size_t ent_dl_cap(const Ent *e) {
    u8 f = ent_flags(e);
    if (e->kind == K_BG) return (f & UF_HURL) ? ent_anim_dl_max(e) : BG_DL_MAX;
    return (f & UF_DHEAVY) ? ((f & UF_HURL) ? ent_anim_dl_max(e) : GIF_DL_MAX) : DL_MAX;
}
/* Переключатель настройки: забыть отметки «тяжёлая» и паузу таких загрузок — интерфейс переспросит их. */
void img_heavy_reset(void) {
    for (int i = 0; i < NFAIL; i++)
        if (s_fail[i].key && heavy_has(s_fail[i].key)) s_fail[i].until = 0;
    s_nheavy = 0;
}
static bool failed_recently(u64 key) {
    for (int i = 0; i < NFAIL; i++) if (s_fail[i].key == key && s_fail[i].until && now_ms() < s_fail[i].until) return true;
    return false;
}
/* Неудачная загрузка, срок паузы которой вышел, а картинка всё ещё на экране: снова в очередь прямо
 * сейчас. Раньше запись висела ST_FAIL, пока не уйдёт с экрана (её стирал img_frame), — аватар мог
 * остаться «клетками» до конца просмотра. URL сохранён (dl_fail его больше не стирает): у аватаров
 * и значков он бессрочный; подписанные ссылки (превью, вложения) не оживляем — там нужен свежий url. */
static void fail_rearm(Ent *e) {
    if (e->state != ST_FAIL || failed_recently(e->key) || !e->url) return;
    if (e->kind != K_AV && !e->av) return;
    ent_set(e, ST_WANT);
    e->gen = s_gen;
    e->seen_at = e->shown_at = now_ms();
}

/* Аватар, ушедший с экрана (не запрошен в этом кадре), которого дольше всех не показывали; NULL — нет. */
static Ent *kept_lru(void) {
    Ent *o = NULL;
    FOR_ACT(e)
        if (e->state == ST_READY && e->kind == K_AV && e->gen != s_gen && (!o || (int32_t)(e->gen - o->gen) < 0)) o = e;
    return o;
}
static size_t kept_bytes(void) {
    size_t n = 0;
    FOR_ACT(e)
        if (e->state == ST_READY && e->kind == K_AV && e->gen != s_gen) n += ent_bytes(e);
    return n;
}
static Ent *find(u64 key, int kind, int w, int h) {
    FOR_ACT(e)
        if (e->key == key && e->kind == kind && e->w == w && e->h == h) {
            if (e->state == ST_FAIL) fail_rearm(e);   /* пауза вышла — качаем снова, не дожидаясь прокрутки */
            return e;
        }
    return NULL;
}
/* K_BG: пришедший размер может отличаться от запрошенного (прокси/CDN не обязан точно) — ищем по ключу. */
static Ent *find_bg(u64 key) {
    FOR_ACT(e)
        if (e->key == key && e->kind == K_BG) {
            if (e->state == ST_FAIL) fail_rearm(e);   /* пауза вышла — качаем снова, не дожидаясь прокрутки */
            return e;
        }
    return NULL;
}
static Ent *want(u64 key, int kind, int w, int h, const char *url, int maxf) {
    if (failed_recently(key)) {
        static i64 lt; if (now_ms() - lt >= 1000) { lt = now_ms(); win_log("img: want %llx kind=%d %dx%d -> fail pause", (unsigned long long)key, kind, w, h); }
        return NULL;
    }
    Ent *e = free_ent();
    if (!e && (e = kept_lru()) != NULL) ent_free(e);   /* место видимому — за счёт аватара вне экрана */
    if (!e && (e = anim_lru(NULL)) != NULL) ent_free(e);   /* и за счёт давней анимации вне экрана */
    if (!e) {
        static i64 lt; if (now_ms() - lt >= 1000) { lt = now_ms(); win_log("img: want %llx kind=%d %dx%d -> no slot (used=%d)", (unsigned long long)key, kind, w, h, count_used()); }
        return NULL;                        /* на экране больше NENT картинок: остальные — инициалы */
    }
    e->key = key; e->kind = (u8)kind; e->px = s_pixels; e->w = (u16)w; e->h = (u16)h;
    e->maxf = (u8)(maxf > 0 && maxf < 255 ? maxf : 0);   /* предел кадров (стикер под слоем: статичный) */
    e->av = (u8)(strncmp(url, "https://cdn.discordapp.com/avatars/", 35) == 0);   /* K_BG: растр аватара — свой лимит */
    e->orig = 0;
    e->gen = s_gen;
    e->seen_at = now_ms();
    e->shown_at = e->seen_at;
    e->url = xstrdup(url);
    ent_url_cache(e);
    ent_set(e, ST_WANT);
    return e;
}
/* Готовые клетки -> в кадр (cells переходят во владение модуля). Сверх FRAME_MAX_BYTES не держим:
 * картинка остаётся инициалами, пока на экране. Для ориентира: аватар 16x8 = 0,9 КБ, значок 24x12 =
 * 2 КБ, превью 128x32 = 28 КБ, просмотр 192x48 = 64,5 КБ; видимое в худшем случае ~ 280 КБ. */
static void put_ready(Ent *e, ImgCell *cells) {
    size_t need = sizeof(ImgCell) * e->w * e->h;
    for (Ent *k; s_bytes + need > FRAME_MAX_BYTES && (k = kept_lru()) != NULL && k != e;) ent_free(k);
    if (s_bytes + need > FRAME_MAX_BYTES) {
        win_log("img: put_ready fail key=%llx need=%llu used=%llu", (unsigned long long)e->key,
                (unsigned long long)need, (unsigned long long)s_bytes);
        wipe(cells, need);
        free(cells);
        ent_set(e, ST_FAIL);
        fail_add(e->key, now_ms() + 30000);     /* тесно: rearm не штормом, а через 30 с (url сохранён) */
        return;
    }
    free(e->url);
    e->url = NULL;
    ent_url_cache(e);
    e->cells = cells;
    s_bytes += need;
    ent_set(e, ST_READY);
}
/* Старейший невидимый кадр анимации (GIF/стикер ушёл с экрана) — под вытеснение. */
static Ent *anim_lru(const Ent *skip) {
    Ent *o = NULL;
    FOR_ACT(e)
        if (e != skip && e->state == ST_READY && e->anim && e->gen != s_gen && (!o || (int32_t)(e->gen - o->gen) < 0)) o = e;
    return o;
}
/* Кадры анимации -> в кадр (block и adel переходят во владение модуля). Свой бюджет ANIM_MAX_BYTES
 * (отдельно от FRAME_MAX_BYTES: анимация тяжелее статичной картинки, но живёт только пока на экране).
 * false — не влезает даже после вытеснения: вызывающий оставляет первый кадр статичным. */
static bool put_anim(Ent *e, ImgCell *block, int n, u16 *del) {
    if (n < 2 || n > ANIM_MAX_FRAMES || !block || !del) return false;
    if (!anim_room(e->astk != 0)) {               /* жёсткий предел вида: 3 GIF / 4 (8) стикеров */
        win_log("img: cell anim limit stk=%d cnt=%d max=%d gif=%d stickers=%d", (int)e->astk,
                e->astk ? sticker_count() : gif_count(), e->astk ? stick_max() : GIF_MAX,
                gif_count(), sticker_count());
        return false;
    }
    size_t need = (size_t)n * e->w * e->h * sizeof(ImgCell);
    for (Ent *k; s_anbytes + need > ANIM_MAX_BYTES && (k = anim_lru(e)) != NULL;) ent_free(k);
    if (s_anbytes + need > ANIM_MAX_BYTES) return false;
    free(e->url);
    e->url = NULL;
    ent_url_cache(e);
    e->anim = block;
    e->adel = del;
    e->animn = (u16)n;
    e->animi = 0;
    e->anim_t = now_ms() + del[0];
    s_anbytes += need;
    ent_set(e, ST_READY);
    return true;
}
/* K_BG: аватар/значок клеток не трогаем; вытесняем самый старый невидимый растр. */
static Ent *bg_lru(void) {
    Ent *o = NULL;
    FOR_ACT(e)
        if (e->state == ST_READY && e->kind == K_BG && e->gen != s_gen && (!o || (int32_t)(e->gen - o->gen) < 0)) o = e;
    return o;
}
/* Лимит растров картинок (не аватаров): не больше BG_KEEP_N — старейший невидимый выгружается. */
static int bg_img_n(void) {
    int n = 0;
    FOR_ACT(e)
        if (e->state == ST_READY && e->kind == K_BG && !e->av && (e->pix || e->lrun)) n++;
    return n;
}
static Ent *bg_img_lru(const Ent *skip) {
    Ent *o = NULL;
    FOR_ACT(e)
        if (e != skip && e->state == ST_READY && e->kind == K_BG && !e->av && (e->pix || e->lrun) &&
            e->gen != s_gen && (!o || (int32_t)(e->gen - o->gen) < 0)) o = e;
    return o;
}
/* Лимит растров аватаров: счёт AV_BG_N и байты AV_BG_BYTES — старейший невидимый выгружается. */
static int av_bg_n(size_t *bytes) {
    int n = 0;
    size_t b = 0;
    FOR_ACT(e)
        if (e->state == ST_READY && e->kind == K_BG && e->av && e->pix) { n++; b += ent_bytes(e); }
    if (bytes) *bytes = b;
    return n;
}
static Ent *av_bg_lru(const Ent *skip) {
    Ent *o = NULL;
    FOR_ACT(e)
        if (e != skip && e->state == ST_READY && e->kind == K_BG && e->av && e->pix &&
            e->gen != s_gen && (!o || (int32_t)(e->gen - o->gen) < 0)) o = e;
    return o;
}
static void put_ready_pix(Ent *e, u32 *pix) {
    size_t need = (size_t)e->w * (size_t)e->h * 4;
    for (Ent *k; s_bgbytes + need > BG_KEEP_BYTES && (k = bg_lru()) != NULL && k != e;) ent_free(k);
    if (s_bgbytes + need > BG_KEEP_BYTES) {
        wipe(pix, need);
        free(pix);
        ent_set(e, ST_FAIL);
        fail_add(e->key, now_ms() + 30000);     /* тесно: rearm не штормом, а через 30 с (url сохранён) */
        return;
    }
    free(e->url);
    e->url = NULL;
    ent_url_cache(e);
    e->pix = pix;
    s_bgbytes += need;
    e->shown_at = now_ms();                     /* растр готов: окно 2-3 мин даже без нового показа */
    ent_set(e, ST_READY);
    if (!e->av) {                               /* картинки: LRU — не больше BG_KEEP_N растров */
        while (bg_img_n() > BG_KEEP_N) {
            Ent *k = bg_img_lru(e);
            if (!k) break;                      /* все на экране: пусть живут, выгрузятся по сроку/LRU байтов */
            ent_free(k);
        }
    } else {                                    /* аватары: свой счёт и байты */
        for (;;) {
            size_t ab = 0;
            if (av_bg_n(&ab) <= AV_BG_N && ab <= AV_BG_BYTES) break;
            Ent *k = av_bg_lru(e);
            if (!k) break;
            ent_free(k);
        }
    }
}
/* Запрос в этом кадре: отдать готовое; иначе отметить, что всё ещё видно. */
static bool take(Ent *e, ImgCell *out) {
    e->gen = s_gen;
    if (e->state == ST_READY && ent_cells(e)) { memcpy(out, ent_cells(e), ent_bytes(e)); return true; }
    return false;
}

void img_enable(bool on) { if (!on) img_forget(); s_on = on; win_log("img: enable=%d", on); }
/* Начало кадра: всё, что не запросили в прошлом кадре, ушло с экрана — затереть и забыть; готовые
 * аватары и растры (K_BG) — оставить: слой мелкой сетки перерисовывается не каждый кадр, а растр
 * должен жить между его вызовами и не перекачиваться (в пределах BG_KEEP_BYTES, самые давние — вон).
 * Кадры анимации (GIF, Lottie-стикер) — тоже оставить: слой пересылается не каждый кадр (только когда
 * сменился кадр анимации), и если запись затереть, следующий показ качает и раскадровывает файл заново
 * (Lottie на главном потоке — фриз ~2 с). Живут в пределах ANIM_MAX_BYTES, самые давние вытесняет
 * anim_lru в put_anim. */
/* Выгрузка растров по сроку: не показывали BG_KEEP_MS (2-3 мин) — затереть и забыть, даже если
 * суммарно меньше BG_KEEP_BYTES; на экране (gen свежий) не трогаем. Из img_frame (каждый кадр) и
 * ui_tick: окно простаивает — кадры не идут, а выгрузка по сроку обязана случиться. */
void img_expire(void) {
    if (!s_frames) return;
    i64 now = now_ms();
    bool eco = prefs()->eco;
    FOR_ACT(e) {
        if (e->state != ST_READY || e->kind != K_BG || e->gen == s_gen) continue;
        if (!e->pix && !e->lrun) continue;
        if (eco || now - e->shown_at >= BG_KEEP_MS) ent_free(e);   /* сверх экономия: ушло с экрана — сразу вон */
    }
}
/* Ближайший срок выгрузки растра (для цикла ожидания): пока кадры не идут, проснуться ровно к нему. */
i64 img_expire_deadline(void) {
    if (!s_frames) return INT64_MAX;
    i64 t = INT64_MAX;
    bool eco = prefs()->eco;
    FOR_ACT(e) {
        if (e->state != ST_READY || e->kind != K_BG || e->gen == s_gen) continue;
        if (!e->pix && !e->lrun) continue;
        i64 due = eco ? now_ms() : e->shown_at + BG_KEEP_MS;
        if (due < t) t = due;
    }
    return t;
}

void img_frame(void) {
    if (s_frames) {
        i64 now = now_ms();
        bool eco = prefs()->eco;                 /* сверх экономия: ничего не держим вне экрана */
        FOR_ACT(e) {
            if (e->state == ST_WANT && e->seen_at > now) e->gen = s_gen;   /* отложена: ждёт раскадровки Lottie, не терять */
            bool keep = !eco && e->state == ST_READY && (e->kind == K_AV || e->kind == K_BG || e->anim);
            if (e->kind == K_BG && e->state == ST_LOAD && (!eco || e->gen == s_gen)) keep = true;
            /* растровые кадры (Lottie live, APNG/GIF) просят не каждый кадр: слой мелкой сетки
             * пересылается только при изменении. Даём записи дожить до конца загрузки, иначе
             * она создаётся и выбрасывается по кругу и картинка никогда не начнёт качаться. */
            if (!keep && (e->lrp || e->panim) && e->state == ST_WANT && (!eco || e->gen == s_gen) &&
                now - e->seen_at < 5000) { keep = true; e->gen = s_gen; }   /* и пусть качается */
            if (e->gen != s_gen && !e->busy && !keep)
                ent_free(e);
        }
        /* Бюджет невидимых аватаров — ДО s_gen++: запрошенные в прошлом кадре ещё «на экране»
         * (gen == s_gen) и не считаются ушедшими. Иначе крупный аватар (AVB: 240x120 = 225 КБ)
         * вытеснялся на старте каждого кадра раньше, чем слой успевал его нарисовать, и качался
         * по кругу — «загрузка...» навсегда. */
        for (Ent *k; kept_bytes() > AV_KEEP_BYTES && (k = kept_lru()) != NULL;) ent_free(k);
    }
    img_expire();                                /* растры старше 2-3 мин — вон */
    pa_expire();                                 /* и растровые кадры анимаций давно не видны — вон */
    s_frames = true;
    s_gen++;
    for (Ent *k; s_bgbytes > BG_KEEP_BYTES && (k = bg_lru()) != NULL;) ent_free(k);
}

/* Стандартный аватар Discord: цвет по (id >> 22) % 6, «глаза» белым — без сети. */
static void default_avatar(u64 uid, int w, int h, ImgCell *out) {
    static const u8 COL[6][3] = { { 0x58, 0x65, 0xf2 }, { 0x75, 0x7e, 0x8a }, { 0x3b, 0xa5, 0x5c },
                                  { 0xfa, 0xa6, 0x1a }, { 0xed, 0x42, 0x45 }, { 0xeb, 0x45, 0x9e } };
    const u8 *c = COL[(uid >> 22) % 6];
    for (int i = 0; i < w * h; i++) {
        out[i].ch = ' ';
        memcpy(out[i].bg, c, 3);
        memset(out[i].fg, 0xff, 3);
    }
    if (!s_pixels && w >= 4) {
        int row = (h - 1) / 2;
        out[row * w + w / 4].ch = 'o';
        out[row * w + w - 1 - w / 4].ch = 'o';
    }
}

/* Квадратная картинка CDN по id и хэшу: dir — "avatars" (пользователь) или "icons" (сервер).
 * Ключ кэша включает dir: аватар и значок с одинаковыми id/хэшем не путаются. */
static u64 square_key(const char *dir, u64 id, const char *hash) {
    return fnv(fnv(fnv(FNV0, dir, strlen(dir)), &id, sizeof id), hash, strlen(hash));
}
/* size= для аватара/значка: CDN отдаёт только степени двойки 16..4096. Требование владельца — не
 * меньше 128 px; больше — если под мелкую сетку нужно больше 2x4 пикселя на клетку (до 512).
 * Уменьшение до клеток — DCT-масштабированием при разборе, пик памяти от этого не растёт. */
#define SRC_MIN_PX 128
static int square_size(int w, int h) {
    int px = 2 * w > 4 * h ? 2 * w : 4 * h, size = SRC_MIN_PX;
    while (size < px && size < DEC_MAX_DIM) size *= 2;
    return size;
}
/* Пиксели, которые заказать у медиапрокси для превью cw x ch клеток: 2x4 на клетку, но меньшая
 * сторона не меньше 256 (требование владельца: >= 128, для превью/просмотра 256), большая — не
 * больше 512 (предел разбора), и не больше исходника sw x sh (0 — неизвестен). Пропорции — клеток. */
#define PV_MIN_SIDE 256
static void att_px(int cw, int ch, int sw, int sh, int *pw, int *ph) {
    double w = 2.0 * cw, h = 4.0 * ch, mn = w < h ? w : h, mx = w > h ? w : h, k = 1;
    if (mn < PV_MIN_SIDE) k = PV_MIN_SIDE / mn;
    if (mx * k > DEC_MAX_DIM) k = DEC_MAX_DIM / mx;
    if (sw > 0 && w * k > sw) k = sw / w;
    if (sh > 0 && h * k > sh) k = sh / h;
    if (k < 1 && (sw <= 0 || w <= sw) && (sh <= 0 || h <= sh)) k = 1;   /* меньше 2x4 на клетку не берём, если исходник позволяет */
    *pw = (int)(w * k + 0.5);
    *ph = (int)(h * k + 0.5);
    if (*pw < 1) *pw = 1;
    if (*ph < 1) *ph = 1;
}

static bool cdn_square(const char *dir, u64 id, const char *hash, int w, int h, ImgCell *out) {
    static i64 lt;
    bool log = now_ms() - lt >= 500;
    if (!id || !avatar_hash_ok(hash)) {
        if (log) { lt = now_ms(); win_log("img: cdn %s rej id=%d hash=%.12s", dir, (int)(id != 0), hash ? hash : "-"); }
        return false;
    }
    u64 key = square_key(dir, id, hash);
    Ent *e = find(key, K_AV, w, h);
    if (e) {
        bool ok = take(e, out);
        if (log) { lt = now_ms(); win_log("img: cdn %s %dx%d find st=%d ok=%d gen=%u/%u", dir, w, h, e->state, ok, e->gen, s_gen); }
        return ok;
    }
    if (O.demo) return false;
    int size = square_size(w, h);
    char url[160];
    snprintf(url, sizeof url, "https://cdn.discordapp.com/%s/%llu/%s.jpg?size=%d", dir, (unsigned long long)id, hash, size);
    Ent *ne = want(key, K_AV, w, h, url, 0);
    if (log) { lt = now_ms(); win_log("img: cdn %s %dx%d want=%s url=%.100s", dir, w, h, ne ? "ent" : "NULL", url); }
    return false;
}

bool img_avatar(u64 uid, const char *hash, int w, int h, ImgCell *out) {
    static i64 lt;
    bool log = now_ms() - lt >= 1000;
    if (!s_on || !out || w < 1 || h < 1 || w > IMG_MAX_W || h > IMG_MAX_H) {
        if (log) { lt = now_ms(); win_log("img: av uid=%llu bad arg on=%d out=%d %dx%d", (unsigned long long)uid, (int)s_on, (int)(out != NULL), w, h); }
        return false;
    }
    if (!hash || !*hash) { if (log) { lt = now_ms(); win_log("img: av uid=%llu no hash %dx%d -> default", (unsigned long long)uid, w, h); } default_avatar(uid, w, h, out); return true; }
    bool ok = cdn_square("avatars", uid, hash, w, h, out);
    if (!ok && log) { lt = now_ms(); win_log("img: av uid=%llu %dx%d hash=%.16s -> not ready", (unsigned long long)uid, w, h, hash); }
    return ok;
}

/* Значок сервера; без значка — false (интерфейс рисует сокращение названия, как Discord). */
bool img_icon(u64 gid, const char *hash, int w, int h, ImgCell *out) {
    if (!s_on || !out || !hash || !*hash || w < 1 || h < 1 || w > IMG_MAX_W || h > IMG_MAX_H) return false;
    return cdn_square("icons", gid, hash, w, h, out);
}

/* ---------- круглая маска ----------
 * Эллипс вписан в w x h клеток с учётом того, что клетка вдвое выше ширины (при w = 2h — круг).
 * Для каждой из 8 частей клетки считается доля площади внутри (выборка 4x4 точки на часть).
 * Целиком внутри — клетка картинки как есть; почти снаружи — ch = 0 (прозрачная: не рисовать,
 * оставить фон колонки); на границе цвета частей смешиваются с фоном колонки по доле площади и
 * символ подбирается заново тем же способом, что и для картинки, но один из двух цветов клетки —
 * ровно фон колонки. Так дуга получается тонкой и гладкой на любом размере (2x1 ... 48x24), без
 * ступенек и без «коробки» вокруг кружка. */
#define ROUND_SS 4                                    /* выборка на часть по каждой оси */
static int round_parts(int x, int y, int w, int h, double a[8]) {
    /* единицы: ширина клетки = 1, высота клетки = 2; часть — 0,5 x 0,5 */
    double cx = w / 2.0, cy = h, rx = w / 2.0, ry = h;
    int tot = 0;
    for (int part = 0; part < 8; part++) {
        int px0 = part & 1, py0 = part >> 1, in = 0;
        for (int j = 0; j < ROUND_SS; j++)
            for (int i = 0; i < ROUND_SS; i++) {
                double px = x + 0.5 * px0 + 0.5 * (i + 0.5) / ROUND_SS, py = 2.0 * y + 0.5 * py0 + 0.5 * (j + 0.5) / ROUND_SS;
                double ex = (px - cx) / rx, ey = (py - cy) / ry;
                if (ex * ex + ey * ey <= 1.0) in++;
            }
        a[part] = (double)in / (ROUND_SS * ROUND_SS);
        tot += in;
    }
    return tot;                                 /* из 8 * ROUND_SS * ROUND_SS */
}
#define ROUND_DROP 8                            /* меньше 8 из 128 точек (6%) — прозрачная */

void img_round(ImgCell *c, int w, int h, const uint8_t colbg[3]) {
    if (!c || w < 1 || h < 1 || w > IMG_MAX_W || h > IMG_MAX_H) return;
    static const uint8_t black[3] = { 0, 0, 0 };
    if (!colbg) colbg = black;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            ImgCell *k = &c[y * w + x];
            double a[8], p[8][3];
            int tot = round_parts(x, y, w, h, a);
            if (tot == 8 * ROUND_SS * ROUND_SS) continue;
            if (tot < ROUND_DROP) { k->ch = 0; memcpy(k->fg, colbg, 3); memcpy(k->bg, colbg, 3); continue; }
            if (s_pixels) {                      /* пиксельный режим: край — сплошной цвет, смесь клетки и фона колонки */
                double m[3] = { 0, 0, 0 };
                for (int i = 0; i < 8; i++) {
                    cell_part(k, i, colbg, p[i]);
                    for (int j = 0; j < 3; j++) m[j] += (a[i] * p[i][j] + (1 - a[i]) * colbg[j]) / 8;
                }
                k->ch = ' ';
                for (int j = 0; j < 3; j++) k->fg[j] = k->bg[j] = clamp8(m[j]);
                continue;
            }
            for (int i = 0; i < 8; i++) {
                cell_part(k, i, colbg, p[i]);
                for (int j = 0; j < 3; j++) p[i][j] = a[i] * p[i][j] + (1 - a[i]) * colbg[j];
            }
            cell_fit(p, colbg, 3, ARC_SET, k);
        }
}

bool img_avatar_round(u64 uid, const char *hash, int w, int h, const uint8_t colbg[3], ImgCell *out) {
    if (!img_avatar(uid, hash, w, h, out)) return false;
    img_round(out, w, h, colbg);
    return true;
}
bool img_icon_round(u64 gid, const char *hash, int w, int h, const uint8_t colbg[3], ImgCell *out) {
    if (!img_icon(gid, hash, w, h, out)) return false;
    img_round(out, w, h, colbg);
    return true;
}

/* Вписать картинку sw x sh в maxw x maxh клеток с сохранением пропорций (клетка — 2x4 пикселя),
 * без увеличения. false — параметры вне пределов. */
static bool fit_cells(int sw, int sh, int maxw, int maxh, int *cw, int *ch) {
    if (maxw < 1 || maxh < 1 || maxw > IMG_MAX_W || maxh > IMG_MAX_H) return false;
    if (sw < 0 || sh < 0 || sw > 65535 || sh > 65535) return false;
    int w = maxw, h = maxh;
    if (sw > 0 && sh > 0) {
        h = (int)((i64)sh * w * 2 / (4 * (i64)sw));
        if (h > maxh) { h = maxh; w = (int)((i64)sw * h * 4 / (2 * (i64)sh)); }
        if (w > (sw + 1) / 2) w = (sw + 1) / 2;
        if (h > (sh + 3) / 4) h = (sh + 3) / 4;
        if (w < 1) w = 1;
        if (h < 1) h = 1;
        if (w > maxw) w = maxw;
    }
    *cw = w;
    *ch = h;
    return true;
}
/* Готовые клетки из кэша или заявка на загрузку (url уже проверен). */
static const ImgCell *peek_cached(u64 key, const char *url, int cw, int ch, int maxf, int *outw, int *outh) {
    *outw = cw;
    *outh = ch;
    Ent *e = find(key, K_PV, cw, ch);
    if (e) { e->gen = s_gen; return e->state == ST_READY ? ent_cells(e) : NULL; }
    if (O.demo) return NULL;
    want(key, K_PV, cw, ch, url, maxf);
    return NULL;
}
/* ---- текстовые вложения: первые КБ файла с CDN (превью в ленте без полной загрузки) ---- */
#define NTXT 8
#define TXT_MAX (64u << 10)                     /* больше не нужен ни свёрнутому, ни развёрнутому превью */
typedef struct { u64 key; char *p; size_t n; long size; bool trunc; i64 shown_at; } TxtEnt;
static TxtEnt s_txt[NTXT];
static TxtEnt *txt_find(u64 key) {
    for (int i = 0; i < NTXT; i++) if (s_txt[i].p && s_txt[i].key == key) return &s_txt[i];
    return NULL;
}
static void txt_drop(TxtEnt *t) {
    if (t->p) { wipe(t->p, t->n); free(t->p); }
    memset(t, 0, sizeof *t);
}
static TxtEnt *txt_slot(void) {
    TxtEnt *victim = NULL;
    for (int i = 0; i < NTXT; i++) {
        TxtEnt *t = &s_txt[i];
        if (!t->p) return t;
        if (!victim || t->shown_at < victim->shown_at) victim = t;
    }
    txt_drop(victim);
    return victim;
}

/* Готовые клетки превью прямо из кэша (без копии в буфер вызывающего): указатель живёт до следующего
 * img_frame()/img_service()/img_forget() — то есть только в пределах текущего кадра отрисовки.
 * max_frames > 0 — предел кадров анимации (0 — общий): статичная версия под растром слоя. */
const ImgCell *img_attachment_peek(const char *url, int sw, int sh, int maxw, int maxh, int max_frames, int *outw, int *outh) {
    if (!s_on || !url || !outw || !outh) return NULL;
    int cw, ch;
    if (!fit_cells(sw, sh, maxw, maxh, &cw, &ch)) return NULL;
    char u[700];
    u64 key;
    int pw, ph;
    att_px(cw, ch, sw, sh, &pw, &ph);
    if (!att_url(url, pw, ph, true, u, sizeof u, &key)) return NULL;
    return peek_cached(key, u, cw, ch, max_frames, outw, outh);
}
/* Текст вложения для превью: первые КБ файла с CDN, без полной загрузки.
 * 1 — готово (text/len/size/trunc), 0 — качается, -1 — нельзя показать. */
int img_text_peek(const char *url, size_t max, const char **text, size_t *len, long *size, bool *trunc) {
    if (text) *text = NULL;
    if (len) *len = 0;
    if (size) *size = 0;
    if (trunc) *trunc = false;
    if (!s_on || !url || !url[0] || !cdn_host_ok(url)) return -1;
    u64 key = fnv(FNV0, url, strlen(url));
    TxtEnt *t = txt_find(key);
    if (t) {
        t->shown_at = now_ms();
        if (text) *text = t->p;
        if (len) *len = max && t->n > max ? max : t->n;
        if (size) *size = t->size;
        if (trunc) *trunc = t->trunc || (max && t->n > max);
        return 1;
    }
    Ent *e = find(key, K_PV, 1, 1);
    if (!e) {
        want(key, K_PV, 1, 1, url, 0);
        e = find(key, K_PV, 1, 1);
        if (e) e->txt = 1;
        return 0;
    }
    e->txt = 1;
    e->gen = s_gen;
    return 0;
}
/* Адрес стикера: fmt 3 (Lottie, format_type = 3) — растром CDN не отдаёт вообще (только .json),
 * им занимается lottie.c. fmt 2 (APNG) медиапрокси как .jpg отдаёт статичным первым кадром, а
 * настоящую анимацию — только оригиналом .png (разбирает apng.c). Остальные — статичный кадр
 * у медиапрокси .jpg?size=160 (PNG весит ~1 МБ и size игнорирует). */
static bool sticker_url(u64 id, unsigned fmt, char *out, size_t outn) {
    int r;
    if (fmt == 3) r = snprintf(out, outn, "https://cdn.discordapp.com/stickers/%llu.json", (unsigned long long)id);
    else if (fmt == 2) r = snprintf(out, outn, "https://media.discordapp.net/stickers/%llu.png?size=160", (unsigned long long)id);
    else r = snprintf(out, outn, "https://media.discordapp.net/stickers/%llu.jpg?size=160", (unsigned long long)id);
    return r > 0 && (size_t)r < outn;
}
/* Слишком тяжёлая анимация? URL вложения или «st:<id>:<fmt>» (тот же ключ, что у кэша). */
bool img_anim_heavy(const char *url) {
    if (!url || !url[0]) return false;
    char u[700];
    u64 key;
    if (!strncmp(url, "st:", 3)) {
        u64 sid = (u64)strtoull(url + 3, NULL, 10);
        unsigned fmt = 1;
        const char *cl = strchr(url + 3, ':');
        if (cl) fmt = (unsigned)strtoul(cl + 1, NULL, 10);
        if (!sticker_url(sid, fmt, u, sizeof u)) return false;
        key = fnv(FNV0, u, strlen(u));
    } else if (!att_url(url, 1, 1, true, u, sizeof u, &key)) return false;
    return heavy_has(key);
}
/* Стикер: квадрат 160x160, вписывается в клетки; Lottie (fmt 3) раскадровывается в те же клетки.
 * max_frames > 0 — предел кадров анимации (0 — общий предел): статичная версия под растром слоя. */
const ImgCell *img_sticker_peek(u64 id, unsigned fmt, int maxw, int maxh, int max_frames, int *outw, int *outh) {
    if (!s_on || !id || !outw || !outh) return NULL;
    int cw, ch;
    if (!fit_cells(160, 160, maxw, maxh, &cw, &ch)) return NULL;
    char u[160];
    if (!sticker_url(id, fmt, u, sizeof u)) return NULL;
    u64 key = fnv(FNV0, u, strlen(u));
    return peek_cached(key, u, cw, ch, max_frames, outw, outh);
}
/* Номер текущего кадра анимации по адресу (0 — не анимированный/нет картинки). Слой мелкой сетки
 * включает его в подпись: кадр сменился — слой пересылается заново, GIF/стикер оживает на экране. */
u32 img_anim_seq(const char *url) {
    if (!s_on || !url || !url[0]) return 0;
    u64 key = 0;
    if (!strncmp(url, "st:", 3)) {              /* «st:<id>:<fmt>» — тот же адрес, что в img_sticker_peek */
        u64 sid = (u64)strtoull(url + 3, NULL, 10);
        const char *cl = strchr(url + 3, ':');
        unsigned fmt = cl ? (unsigned)strtoul(cl + 1, NULL, 10) : 1;
        char u[160];
        if (!sid || !sticker_url(sid, fmt, u, sizeof u)) return 0;
        key = fnv(FNV0, u, strlen(u));
    } else {
        char u[700];
        if (!att_url(url, 2, 2, true, u, sizeof u, &key)) return 0;
    }
    FOR_ACT(e)
        if (e->state == ST_READY && e->kind == K_PV && e->key == key && e->anim && e->animn > 1)
            return e->animi + 1;
    return 0;
}
bool img_attachment(const char *url, int sw, int sh, int maxw, int maxh, ImgCell *out, int *outw, int *outh) {    if (!out) return false;
    const ImgCell *c = img_attachment_peek(url, sw, sh, maxw, maxh, 0, outw, outh);
    if (!c) return false;
    memcpy(out, c, (size_t)*outw * (size_t)*outh * sizeof(ImgCell));
    return true;
}

/* ======================= класс BGRA: запрос, вписывание, кэш ======================= */

/* Размер, который заказать у медиапрокси: пропорции области aw x ah, сторона не больше
 * BG_REQ_SIDE, всего не больше BG_REQ_MAXPX и не больше исходника (0 — неизвестен). Округление вниз
 * до 16: окно меняется на клетку — ключ кэша тот же, перекачки нет.
 * Заказ — вдвое шире области (суперсэмплинг): прокси перекодирует в JPEG, копия в 2 раза шире
 * экрана плюс наше уменьшение BOX дают резкость, близкую к оригиналу (заказ «по области» — мыло). */
static void bg_req(int aw, int ah, int sw, int sh, int *rw, int *rh) {
    i64 maxpx = BG_REQ_PX < BG_REQ_MAXPX ? BG_REQ_PX : BG_REQ_MAXPX;
    if (sw > 0 && sh > 0) {                      /* натуральные размеры известны: вписать ИСТОЧНИК в область
                                                  * с его пропорциями (а не пропорциями коробки — у прокси
                                                  * width+height — обложка, чужие пропорции означают кроп;
                                                  * свои — cover и contain совпадают, кропа не будет) */
        double k = 2.0 * (double)aw / sw;
        if (2.0 * (double)ah / sh < k) k = 2.0 * (double)ah / sh;
        if (k > 1) k = 1;                        /* шире исходника не увеличивать — прокси не даст */
        int a = (int)(sw * k), b = (int)(sh * k);
        if (a < 1) a = 1;
        if (b < 1) b = 1;
        if (a > BG_REQ_SIDE) { b = (int)((i64)b * BG_REQ_SIDE / a); a = BG_REQ_SIDE; }
        if (b > BG_REQ_SIDE) b = BG_REQ_SIDE;
        if ((i64)a * b > maxpx) {                /* вписать площадь: sqrt — точно, без перевеса */
            double t = sqrt((double)maxpx / ((double)a * (double)b));
            a = (int)(a * t);
            b = (int)(b * t);
            if (a < 1) a = 1;
            if (b < 1) b = 1;
        }
        *rw = a > 16 ? a & ~15 : a;
        *rh = b > 16 ? b & ~15 : b;
        return;
    }
    double w = 2.0 * aw, h = 2.0 * ah, k = 1;   /* суперсэмплинг: вдвое шире области */
    if (w * h > (double)maxpx) {                 /* вписать площадь: sqrt — точно, без перевеса */
        k = sqrt((double)maxpx / (w * h));
    }
    if (w * k > BG_REQ_SIDE) k = BG_REQ_SIDE / w;
    if (h * k > BG_REQ_SIDE) k = BG_REQ_SIDE / h;
    if (sw > 0 && w * k > sw) k = (double)sw / w;
    if (sh > 0 && h * k > sh) k = (double)sh / h;
    int a = (int)(w * k + 0.5), b = (int)(h * k + 0.5);
    if (a > BG_REQ_SIDE) a = BG_REQ_SIDE;
    if (b > BG_REQ_SIDE) b = BG_REQ_SIDE;
    *rw = a > 16 ? a & ~15 : a > 0 ? a : 16;
    *rh = b > 16 ? b & ~15 : b > 0 ? b : 16;
}

/* Размер вписывания с сохранением пропорций: contain (целиком в области, поля вокруг); no_up —
 * картинка меньше области ЦЕЛИКОМ остаётся в натуральную величину (мелкая растянутая выглядит
 * мыльной, а «10x20 на весь экран» — странно); крупнее области — уменьшение, как без no_up (снап
 * только при полном влезании: иначе поля/индексы ломаются). Результат >= 1 и <= области. */
static void bg_contain(int sw, int sh, int dw, int dh, bool no_up, int *fw, int *fh) {
    if ((i64)sw * dh > (i64)sh * dw) { *fw = dw; *fh = (int)((i64)sh * dw / sw); }
    else { *fh = dh; *fw = (int)((i64)sw * dh / sh); }
    if (*fw < 1) *fw = 1;
    if (*fh < 1) *fh = 1;
    if (no_up && sw <= dw && sh <= dh) { *fw = sw; *fh = sh; }
}
/* Вписать src в dst с пропорциями, поля — bar (0xRRGGBB). Масштаб — stb_image_resize2, фильтр по
 * направлению: сжатие — BOX (площадное усреднение: каждый пиксель результата — среднее по своей
 * области исходника, без алиасинга), растяжение — CATMULLROM (bicubic-сплайн: увеличение без мыла). */
static void bg_fit(const u32 *src, int sw, int sh, u32 bar, u32 *dst, int dw, int dh, bool no_up) {
    for (i64 i = 0; i < (i64)dw * dh; i++) dst[i] = 0xff000000u | bar;
    if (sw < 1 || sh < 1 || dw < 1 || dh < 1) return;
    if (sw == dw && sh == dh) {
        memcpy(dst, src, (size_t)dw * (size_t)dh * 4);
        return;
    }
    int fw, fh;
    bg_contain(sw, sh, dw, dh, no_up, &fw, &fh);
    int dx = (dw - fw) / 2, dy = (dh - fh) / 2;
    if (fw == sw && fh == sh) {                 /* 1:1 — без передискретизации (пиксель в пиксель, максимум резкости) */
        for (int y = 0; y < sh; y++) memcpy(dst + (size_t)(dy + y) * dw + dx, src + (size_t)y * sw, (size_t)sw * 4);
        return;
    }
    stbir_filter f = fw < sw ? STBIR_FILTER_BOX : STBIR_FILTER_CATMULLROM;
    STBIR_RESIZE r;
    stbir_resize_init(&r, src, sw, sh, sw * 4,
                      dst + (size_t)dy * dw + dx, fw, fh, dw * 4, STBIR_BGRA, STBIR_TYPE_UINT8_SRGB);
    if (stbir_set_filters(&r, f, f) && stbir_resize_extended(&r)) return;
    stbir_resize_uint8_srgb((const unsigned char *)src, sw, sh, sw * 4,   /* extended отказал — простой API (фильтры по умолчанию) */
                            (unsigned char *)(dst + (size_t)dy * dw + dx), fw, fh, dw * 4,
                            STBIR_BGRA);
}
/* Панорама: левый/верхний угол видимого окна в пикселях УВЕЛИЧЕННОГО холста. -1 — центр;
 * результат ограничен запасом [0, canvas - view] (меньшую сторону холст и так центрируется). */
static int bg_pan(int canvas, int view, int p) {
    int mx = canvas - view;
    if (mx < 0) mx = 0;
    if (p < 0) p = mx / 2;
    if (p > mx) p = mx;
    if (p < 0) p = 0;
    return p;
}
/* Вписывание с приближением: zoom_pct — проценты от вписанного размера (<= 100 — как bg_fit);
 * px/py — угол видимого окна на увеличенном холсте (bg_pan). Поля — bar. Рисуется только видимая
 * часть: подокно источника (через stride поверх строки) в подокно приёмника — зум не зависит от
 * полного размера холста и не требует гигантских буферов (8x от 4096 = 32768 пикселей мимо). */
static void bg_fit_zoom(const u32 *src, int sw, int sh, u32 bar, u32 *dst, int dw, int dh, bool no_up, int zoom_pct, int px, int py) {
    for (i64 i = 0; i < (i64)dw * dh; i++) dst[i] = 0xff000000u | bar;
    if (sw < 1 || sh < 1 || dw < 1 || dh < 1) return;
    if (zoom_pct <= 100) {                      /* вписание — ровно bg_fit (и результаты совпадают) */
        bg_fit(src, sw, sh, bar, dst, dw, dh, no_up);
        return;
    }
    int fw, fh;
    bg_contain(sw, sh, dw, dh, no_up, &fw, &fh);
    int zw = (int)((i64)fw * zoom_pct / 100), zh = (int)((i64)fh * zoom_pct / 100);
    if (zw < 1) zw = 1;
    if (zh < 1) zh = 1;
    px = bg_pan(zw, dw, px);
    py = bg_pan(zh, dh, py);
    int vw = zw - px < dw ? zw - px : dw, vh = zh - py < dh ? zh - py : dh;
    int dx = (dw - vw) / 2, dy = (dh - vh) / 2;  /* меньшая сторона холста — по центру */
    int ssx = (int)((i64)px * sw / zw), ssy = (int)((i64)py * sh / zh);
    int ssw = (int)(((i64)vw * sw + zw - 1) / zw), ssh = (int)(((i64)vh * sh + zh - 1) / zh);   /* ceil — покрыть окно целиком */
    if (ssx > sw - 1) ssx = sw - 1;
    if (ssy > sh - 1) ssy = sh - 1;
    if (ssw < 1) ssw = 1;
    if (ssh < 1) ssh = 1;
    if (ssw > sw - ssx) ssw = sw - ssx;
    if (ssh > sh - ssy) ssh = sh - ssy;
    stbir_filter f = ssw > vw ? STBIR_FILTER_BOX : STBIR_FILTER_CATMULLROM;
    STBIR_RESIZE r;
    stbir_resize_init(&r, src + (size_t)ssy * sw + ssx, ssw, ssh, sw * 4,
                      dst + (size_t)dy * dw + dx, vw, vh, dw * 4, STBIR_BGRA, STBIR_TYPE_UINT8_SRGB);
    if (stbir_set_filters(&r, f, f) && stbir_resize_extended(&r)) return;
    stbir_resize_uint8_srgb((const unsigned char *)(src + (size_t)ssy * sw + ssx), ssw, ssh, sw * 4,   /* extended отказал — простой API */
                            (unsigned char *)(dst + (size_t)dy * dw + dx), vw, vh, dw * 4, STBIR_BGRA);
}
/* Буферы dst живут у заявителей (пул превью, просмотры): после их wipe/free malloc может отдать
 * тот же адрес под другой запрос — кэш вписывания записи останется «валидным», а содержимое буфера
 * чужое. Заявитель зовёт это при каждом освобождении/перевыделении своего буфера. */
void img_bg_inval(void) {
    FOR_ACT(e) { e->fit_dst = NULL; e->fit_dw = 0; e->fit_dh = 0; }
}
/* 1 — dst перезаполнен, 2 — без изменений с прошлого раза. Буфер может быть один на многих
 * заявителей (просмотр картинок перелистывает URL в один и тот же буфер): вписывание затирает
 * чужие записи — иначе «без изменений» вернётся для картинки, чьё содержимое уже перезаписано. */
static int bg_ready(Ent *e, u32 bar, u32 *dst, int dw, int dh, bool no_up, int zoom_pct, int px, int py) {
    if (e->fit_dst == dst && e->fit_dw == dw && e->fit_dh == dh && e->fit_bar == bar &&
        e->fit_noup == (u8)no_up && e->fit_zoom == zoom_pct && e->fit_px == px && e->fit_py == py) return 2;
    bg_fit_zoom(e->pix, e->w, e->h, bar, dst, dw, dh, no_up, zoom_pct, px, py);
    FOR_ACT(k)
        if (k->fit_dst == dst && k != e) { k->fit_dst = NULL; k->fit_dw = 0; k->fit_dh = 0; }
    e->fit_dst = dst;
    e->fit_dw = dw;
    e->fit_dh = dh;
    e->fit_bar = bar;
    e->fit_noup = (u8)no_up;
    e->fit_zoom = zoom_pct;
    e->fit_px = px;
    e->fit_py = py;
    return 1;
}

/* Просмотр вложения растром (окно). aw x ah — область окна в пикселях; dst — на aw*ah пикселей.
 * Картинка меньше области — в натуральную величину по центру (не растягивается на весь экран);
 * крупнее — вписывается с уменьшением. */
static int img_bgra_impl(const char *url, int sw, int sh, int aw, int ah, u32 bar, u32 *dst, int zoom_pct, int px, int py) {
    if (!s_on || !url || !url[0] || !dst || aw < 1 || ah < 1 || sw < 0 || sh < 0) return IMG_BG_NONE;
    int rw, rh;
    if (zoom_pct > 100) {
        /* приближение: просим источник под увеличенный холст (а не под вписанную область),
         * иначе на 200-400% растягивается маленькая картинка и видны пиксели */
        bg_req((int)((i64)aw * zoom_pct / 100), (int)((i64)ah * zoom_pct / 100), sw, sh, &rw, &rh);
    } else bg_req(aw, ah, sw, sh, &rw, &rh);
    char u[700];
    u64 key;
    int ou = view_url(url, sw, sh, rw, rh, u, sizeof u, &key);
    if (ou < 0) return IMG_BG_NONE;
    Ent *e = find_bg(key);
    if (!e) {
        if (O.demo) return IMG_BG_NONE;
        Ent *n = want(key, K_BG, rw, rh, u, 0);
        if (n) n->orig = (u8)ou;
        win_log("img: bgv ask %dx%d зум=%d src=%dx%d -> req %dx%d%s", aw, ah, zoom_pct, sw, sh, rw, rh,
                ou ? " orig" : "");             /* диагностика */
        return IMG_BG_NONE;
    }
    e->gen = s_gen;
    e->shown_at = now_ms();                     /* показ: отсчёт выгрузки заново */
    if (e->state != ST_READY || !e->pix) return IMG_BG_NONE;
    if ((e->w < rw || e->h < rh) && (rw > (int)e->up || rh > (int)e->up)) {   /* в кэше мельче нужного (превью/прошлый зум): перекачать крупнее */
        if (e->pix) { s_bgbytes -= ent_bytes(e); wipe(e->pix, ent_bytes(e)); free(e->pix); e->pix = NULL; }
        e->fit_dst = NULL; e->fit_dw = 0; e->fit_dh = 0;
        FOR_ACT(k)                              /* вписанные кадры ссылались на стёртые пиксели */
            if (k->fit_dst == dst) { k->fit_dst = NULL; k->fit_dw = 0; k->fit_dh = 0; }
        e->up = (u16)(rw > rh ? rw : rh);      /* запомнили заказ: тот же размер повторно не качаем */
        e->w = (u16)rw; e->h = (u16)rh;
        free(e->url);
        e->url = xstrdup(u);
        ent_url_cache(e);
        e->orig = (u8)ou;
        ent_set(e, ST_WANT);
        e->seen_at = e->shown_at = now_ms();
        win_log("img: bgv up %dx%d -> req %dx%d%s", aw, ah, rw, rh, ou ? " orig" : "");   /* диагностика */
        return IMG_BG_NONE;                     /* «загрузка...», пока качается крупный */
    }
    if (zoom_pct <= 100) {                      /* вписание: панорамы нет — стабильный ключ кэша */
        px = py = 0;
    } else {                                    /* зум: панорама ограничивается до кэша — тот же угол, тот же кадр */
        int fw, fh;
        bg_contain(e->w, e->h, aw, ah, true, &fw, &fh);
        px = bg_pan((int)((i64)fw * zoom_pct / 100), aw, px);
        py = bg_pan((int)((i64)fh * zoom_pct / 100), ah, py);
    }
    return bg_ready(e, bar, dst, aw, ah, true, zoom_pct, px, py);
}
int img_bgra(const char *url, int sw, int sh, int aw, int ah, u32 bar, u32 *dst) {
    return img_bgra_impl(url, sw, sh, aw, ah, bar, dst, 0, 0, 0);
}
/* То же с приближением: zoom_pct — проценты от ВПИСАННОГО размера (0/100 — вписать, дальше 200,
 * 400, ...); px/py — левый/верхний угол видимого окна на увеличенном холсте (-1 — центр; выходит
 * за пределы — ограничится). Поля вокруг, если холст меньше области. */
int img_bgra_zoom(const char *url, int sw, int sh, int aw, int ah, u32 bar, u32 *dst, int zoom_pct, int px, int py) {
    return img_bgra_impl(url, sw, sh, aw, ah, bar, dst, zoom_pct, px, py);
}

/* Прямоугольник картинки в dst-коробке aw x ah — тот же расчёт, что у bg_fit/bg_fit_zoom
 * (пропорции сохранены, поля вокруг; с зумом — видимая часть). false — картинки ещё нет в кэше. */
static bool img_bg_rect_impl(const char *url, int sw, int sh, int aw, int ah, int zoom_pct, int px, int py, int *ix, int *iy, int *iw, int *ih) {
    if (!s_on || !url || !url[0] || aw < 1 || ah < 1 || sw < 0 || sh < 0) return false;
    int rw, rh;
    bg_req(aw, ah, sw, sh, &rw, &rh);
    char u[700];
    u64 key;
    if (view_url(url, sw, sh, rw, rh, u, sizeof u, &key) < 0) return false;
    Ent *e = find_bg(key);
    if (!e || e->state != ST_READY || !e->pix || e->w < 1 || e->h < 1) return false;
    int fw, fh;
    bg_contain(e->w, e->h, aw, ah, true, &fw, &fh);
    if (zoom_pct > 100) {
        int zw = (int)((i64)fw * zoom_pct / 100), zh = (int)((i64)fh * zoom_pct / 100);
        px = bg_pan(zw, aw, px);
        py = bg_pan(zh, ah, py);
        int vw = zw - px < aw ? zw - px : aw, vh = zh - py < ah ? zh - py : ah;
        *ix = (aw - vw) / 2;
        *iy = (ah - vh) / 2;
        *iw = vw;
        *ih = vh;
    } else {
        *ix = (aw - fw) / 2;
        *iy = (ah - fh) / 2;
        *iw = fw;
        *ih = fh;
    }
    return true;
}
bool img_bg_rect(const char *url, int sw, int sh, int aw, int ah, int *ix, int *iy, int *iw, int *ih) {
    return img_bg_rect_impl(url, sw, sh, aw, ah, 0, 0, 0, ix, iy, iw, ih);
}
/* Прямоугольник ВИДИМОЙ части при том же zoom/панораме, что у img_bgra_zoom, — для хит-зон. */
bool img_bg_rect_zoom(const char *url, int sw, int sh, int aw, int ah, int zoom_pct, int px, int py, int *ix, int *iy, int *iw, int *ih) {
    return img_bg_rect_impl(url, sw, sh, aw, ah, zoom_pct, px, py, ix, iy, iw, ih);
}

/* Квадратный растр (аватар, стикер) через K_BG: base — адрес без size=, размер у CDN — степень
 * двойки не меньше области и не больше BG_AV_MAX. Ключ кэша свой у каждого вида. */
static int bg_square(u64 key, const char *base, int aw, int ah, u32 bar, u32 *dst) {
    int side = aw > ah ? aw : ah;
    int s2 = 16;
    while (s2 < side && s2 < BG_AV_MAX) s2 *= 2;
    side = s2;
    char url[200];
    snprintf(url, sizeof url, "%s?size=%d", base, side);
    Ent *e = find_bg(key);
    if (!e) {
        want(key, K_BG, side, side, url, 0);
        win_log("img: bg want key=%llx side=%d", (unsigned long long)key, side);
        return IMG_BG_NONE;
    }
    e->gen = s_gen;
    e->shown_at = now_ms();                     /* показ: отсчёт выгрузки заново */
    if (e->state != ST_READY || !e->pix) return IMG_BG_NONE;
    if (e->w < side && side > (int)e->up) {      /* кэш мельче заказа (список 32/64, а открыт крупный): перекачать крупнее */
        if (e->pix) { s_bgbytes -= ent_bytes(e); wipe(e->pix, ent_bytes(e)); free(e->pix); e->pix = NULL; }
        FOR_ACT(k)                              /* вписанный кадр ссылался на стёртые пиксели */
            if (k->fit_dst == dst) { k->fit_dst = NULL; k->fit_dw = 0; k->fit_dh = 0; }
        e->up = (u16)side;                      /* запомнили заказ: CDN мог отдать меньше — повторно не штормим */
        e->w = e->h = (u16)side;
        free(e->url);
        e->url = xstrdup(url);
        ent_url_cache(e);
        ent_set(e, ST_WANT);
        e->seen_at = e->shown_at = now_ms();
        win_log("img: bg up key=%llx side=%d", (unsigned long long)key, side);
        return IMG_BG_NONE;                     /* клетки/заглушка, пока качается крупный */
    }
    return bg_ready(e, bar, dst, aw, ah, false, 0, 0, 0);
}

/* Аватар крупно растром: у CDN avatars заказывается size= (степень двойки). Без хэша —
 * стандартный аватар: ровный цвет Discord без сети. */
int img_avatar_bgra(u64 uid, const char *hash, int aw, int ah, u32 bar, u32 *dst) {
    if (!s_on || !dst || aw < 1 || ah < 1) return IMG_BG_NONE;
    if (!hash || !*hash) {
        static const u32 COL[6] = { 0x5865f2, 0x757e8a, 0x3ba55c, 0xfaa61a, 0xed4245, 0xeb459e };
        for (i64 i = 0; i < (i64)aw * ah; i++) dst[i] = 0xff000000u | COL[(uid >> 22) % 6];
        return IMG_BG_NEW;
    }
    if (O.demo) return IMG_BG_NONE;
    char base[160];
    snprintf(base, sizeof base, "https://cdn.discordapp.com/avatars/%llu/%s.jpg", (unsigned long long)uid, hash);
    return bg_square(square_key("avatars", uid, hash), base, aw, ah, bar, dst);
}

/* Значок сервера растром: PNG вместо JPG — у мелких иконок с резкими краями не бывает
 * «мыла» от JPEG, а size= всё равно степень двойки (не меньше 128). */
int img_icon_bgra(u64 gid, const char *hash, int aw, int ah, u32 bar, u32 *dst) {
    if (!s_on || !dst || !gid || aw < 1 || ah < 1) return IMG_BG_NONE;
    if (!avatar_hash_ok(hash)) return IMG_BG_NONE;
    if (O.demo) return IMG_BG_NONE;
    char base[192];
    int r = snprintf(base, sizeof base, "https://cdn.discordapp.com/icons/%llu/%s.png", (unsigned long long)gid, hash);
    if (r < 0 || (size_t)r >= sizeof base) return IMG_BG_NONE;
    return bg_square(square_key("icons", gid, hash), base, aw, ah, bar, dst);
}

/* Стикер растром (кроме Lottie fmt 3: CDN отдаёт его только .json): медиапрокси, size= по области.
 * Источник у Discord маленький (82x82 у некоторых) — растягиваем сглаженно, но это настоящие пиксели. */
int img_sticker_bgra(u64 id, unsigned fmt, int aw, int ah, u32 bar, u32 *dst) {
    if (!s_on || !dst || !id || aw < 1 || ah < 1 || fmt == 3) return IMG_BG_NONE;
    if (O.demo) return IMG_BG_NONE;
    char base[160];
    snprintf(base, sizeof base, "https://media.discordapp.net/stickers/%llu.jpg", (unsigned long long)id);
    return bg_square(square_key("stickers", id, ""), base, aw, ah, bar, dst);
}

/* ---------- живой растр Lottie-стикера (fmt 3) ----------
 * CDN отдаёт его только .json: кадры рендерим сами ровно в размер области (giv_pic требует буфер
 * ровно на область) и кэшируем их целиком. Проигрывание идёт из кэша до 30 кадров/с. Пока готово
 * не всё, играет готовый префикс. Сцена разбирается один раз и живёт в записи. */
#define LIVE_MAXF 64                            /* кадров в рендере: 64 при ~2 с анимации = 30 кадров/с */
#define LIVE_FPS_MS 33                          /* быстрее 30 кадров/с не играем (полный кадр окна на каждый тик дорогой) */
#define LIVE_PER_BYTES (4u << 20)               /* кадров одной анимации: не больше стольких байт (полное разрешение) */
#define LIVE_TOTAL_BYTES (12u << 20)            /* все живые анимации вместе: старые кадры вытесняются */
static u64 live_key(u64 id, int aw, int ah) {
    int sz[2] = { aw, ah };
    return fnv(fnv(fnv(FNV0, "lottie-live", 11), &id, sizeof id), sz, sizeof sz);
}
typedef struct { u32 *dst; u32 bar; } RawCtx;
static void raw_frame(void *ud, const u32 *pix, int sw, int sh, int delay_ms) {
    RawCtx *c = ud;
    (void)delay_ms;
    u32 bg = c->bar;
    for (int i = 0; i < sw * sh; i++) {
        u32 v = pix[i];
        unsigned a = v >> 24;
        if (a == 255) { c->dst[i] = v; continue; }
        unsigned r = (((v >> 16) & 255) * a + ((bg >> 16) & 255) * (255 - a)) / 255;
        unsigned g = (((v >> 8) & 255) * a + ((bg >> 8) & 255) * (255 - a)) / 255;
        unsigned b = ((v & 255) * a + (bg & 255) * (255 - a)) / 255;
        c->dst[i] = 0xff000000u | (r << 16) | (g << 8) | b;
    }
}
/* Сколько байт занимают все сохранённые кадры живых анимаций. */
static size_t live_total(void) {
    size_t n = 0;
    FOR_ACT(e)
        if (e->lframes && e->lrun) n += (size_t)lottie_run_count(e->lrun) * (size_t)e->lfw * (size_t)e->lfh * 4;
    return n;
}
/* Место под кадры: самые давние невидимые анимации теряют кадры (перерисуются при возврате). */
static void live_make_room(size_t need, const Ent *keep) {
    while (live_total() + need > LIVE_TOTAL_BYTES) {
        Ent *victim = NULL;
        FOR_ACT(e) {
            if (e == keep || !e->lframes || e->gen == s_gen) continue;
            if (!victim || e->shown_at < victim->shown_at) victim = e;
        }
        if (!victim) break;
        size_t nb = (size_t)lottie_run_count(victim->lrun) * (size_t)victim->lfw * (size_t)victim->lfh * 4;
        wipe(victim->lframes, nb);
        free(victim->lframes);
        victim->lframes = NULL;
        victim->lfn = 0;
    }
}
int img_sticker_live(u64 id, unsigned fmt, int aw, int ah, u32 bar, u32 *dst) {
    if (!s_on || !dst || !id || aw < 1 || ah < 1 || fmt != 3) return IMG_BG_NONE;
    if (O.demo || aw > BG_REQ_SIDE || ah > BG_REQ_SIDE || (i64)aw * ah > BG_DEC_PX) return IMG_BG_NONE;
    u64 key = live_key(id, aw, ah);
    Ent *e = find_bg(key);
    if (!e) {
        char url[160];
        snprintf(url, sizeof url, "https://cdn.discordapp.com/stickers/%llu.json", (unsigned long long)id);
        want(key, K_BG, aw, ah, url, 0);
        e = find_bg(key);
        if (e) e->lrp = 1;
        win_log("live: want %dx%d ok=%d", aw, ah, e ? 1 : 0);
        return IMG_BG_NONE;
    }
    e->gen = s_gen;
    e->shown_at = now_ms();
    if (!e->lrun) return IMG_BG_NONE;
    int n = lottie_run_count(e->lrun);
    if (!e->lframes) {
        live_make_room((size_t)n * (size_t)aw * (size_t)ah * 4, e);
        e->lframes = malloc((size_t)n * (size_t)aw * (size_t)ah * sizeof(u32));
        if (!e->lframes) return IMG_BG_NONE;
        e->lfw = aw;
        e->lfh = ah;
        e->lfn = 0;
        e->lfi = 0;
        e->lft = now_ms();
    }
    if (e->lfn < n) {                           /* докадровываем пачкой в бюджет времени: без видимой
                                                 * «дорисовки» анимации в начале (заполняем кэш кадров) */
        i64 t0 = now_ms();
        do {
            RawCtx rc = { e->lframes + (size_t)e->lfn * (size_t)aw * (size_t)ah, bar };
            lottie_run_seek(e->lrun, e->lfn);
            if (lottie_run_step(e->lrun, 1, raw_frame, &rc) < 0) return IMG_BG_NONE;
            e->lfn++;
        } while (e->lfn < n && now_ms() - t0 < 2);
    }
    if (e->lfn < 1) return IMG_BG_NONE;
    i64 now = now_ms();
    int delay = lottie_run_delay(e->lrun);
    delay = delay * 10 / 11;                     /* владелец: стикеры на 1.1x быстрее */
    if (delay < LIVE_FPS_MS) delay = LIVE_FPS_MS;   /* не чаще ~30 кадров/с: ниже задержка не бывает, иначе
                                                     * анимация замедлялась бы вместо пропуска кадров */
    if (e->lft <= now) {                         /* пора сменить кадр: догоняем по ВРЕМЕНИ, а не по тикам
                                                 * (окно может не успевать за 30 fps — кадры пропускаются,
                                                 * но скорость анимации остаётся честной) */
        int adv = (int)((now - e->lft) / delay) + 1;
        if (adv > e->lfn) adv = e->lfn;
        e->lfi = (u16)((e->lfi + adv) % e->lfn);
        e->lft += (i64)adv * delay;
    }
    memcpy(dst, e->lframes + (size_t)e->lfi * (size_t)aw * (size_t)ah, (size_t)aw * (size_t)ah * sizeof(u32));
    return IMG_BG_KEEP;                         /* буфер уже верен: область заявить, не пересылая */
}
/* Ближайшая смена кадра живого рендера (INT64_MAX — нет живых на экране). */
static i64 live_deadline(void) {
    i64 t = INT64_MAX;
    FOR_ACT(e) {
        if (e->state != ST_READY || !e->lrun || e->gen != s_gen) continue;
        if (e->lfn < lottie_run_count(e->lrun)) return now_ms();   /* кадры ещё рендерить — не ждать */
        if (e->lft < t) t = e->lft;
    }
    return t;
}
/* Общий предел частоты перерисовок из-за анимаций: несколько стикеров/гифок не должны
 * складывать свои кадры (владелец: у Discord после загрузки ~0,6%, у нас нагрузка не спадала). */
static i64 s_anim_paint;                        /* раньше этого момента отрисовку не будить */
static bool anim_paint_due(i64 now) {
    if (now < s_anim_paint) return 0;
    s_anim_paint = now + LIVE_FPS_MS;
    return 1;
}
/* Живой рендер на экране: кадр пора менять или докадровать — разбудить отрисовку. */
static void live_tick(void) {
    i64 now = now_ms();
    FOR_ACT(e) {
        if (e->state != ST_READY || !e->lrun || e->gen != s_gen) continue;
        if (e->lfn < lottie_run_count(e->lrun) || e->lft <= now) {
            if (anim_paint_due(now)) ui_dirty_anim();
            return;
        }
    }
}

/* ======================= загрузка ======================= */
#define DL_PAR 6                                /* слотов загрузки: мелкие (клетки, аватары/значки/эмодзи/превью) — до 6 параллельно */
#define DL_HEAVY_PAR 2                          /* тяжёлых (GIF/Lottie/APNG, крупный растр) одновременно напрямую; через VLESS — 1 */
#define DL_IDLE_KEEP_MS 45000                   /* простаивающий multi с кэшем соединений (keep-alive/DNS/TLS) живёт 45 с */
#define DL_FDS (DL_PAR + 2)                     /* сокетов в ожидании главного цикла (curl_multi_waitfds) */
typedef struct {
    CURL *e;
    Ent *ent;
    u8 *buf;
    size_t len, cap;
    size_t lim;                                 /* предел ответа для этой загрузки (кэш dl_cap) */
    size_t clen;                                /* Content-Length (0 — неизвестен) — точная ёмкость буфера */
    bool over;
    bool size_checked;
    bool heavy;                                 /* кэш is_heavy на время загрузки */
    i64 t0;                                     /* начало загрузки — для лога времени */
} DlSlot;
static struct {
    CURLM *m;
    DlSlot sl[DL_PAR];
    /* рабочая копия завершённой загрузки: слот переносится сюда, пока dl_finish разбирает байты */
    CURL *e;
    Ent *ent;
    u8 *buf;
    size_t len, cap;
    bool over;
    i64 idle_at;                                /* когда закрыть простаивающий multi (0 — не назначен) */
    char route[128];                            /* маршрут (proxy), с которым создан multi */
    int nfd;                                    /* сокеты для главного цикла */
    struct { curl_socket_t s; short ev; void *wev; } fd[DL_FDS];
} D;

static void dl_fd_drop(int i) {
#ifdef _WIN32
    /* Сокет мог быть уже закрыт curl (обрыв/вытеснение соединения): WSAEventSelect по
     * невалидному хэндлу при ProcessStrictHandleCheckPolicy даёт STATUS_INVALID_HANDLE.
     * Достаточно закрыть объект события — ядро само отпустит привязку при закрытии сокета. */
    WSACloseEvent((WSAEVENT)D.fd[i].wev);
#endif
    D.fd[i] = D.fd[--D.nfd];
}
static void dl_fds_drop_all(void) { while (D.nfd > 0) dl_fd_drop(D.nfd - 1); }
/* Закрыть multi с кэшем соединений и его ожидаемые сокеты. */
static void dl_multi_close(void) {
    dl_fds_drop_all();
    if (D.m) { curl_multi_cleanup(D.m); D.m = NULL; }
    D.idle_at = 0;
    D.route[0] = 0;
}

static size_t dl_write(char *p, size_t sz, size_t n, void *ud) {
    DlSlot *s = ud;
    size_t t = sz * n;
    if (s->ent && !s->size_checked) {            /* один раз: по длине ответа отсечь слишком тяжёлую анимацию целиком */
        s->size_checked = true;
        curl_off_t cl = -1;
        if (curl_easy_getinfo(s->e, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &cl) == CURLE_OK && cl > 0) {
            const char *u = s->ent->url;
            if ((ent_flags(s->ent) & UF_HURL) && cl > (curl_off_t)ent_anim_dl_max(s->ent)) {   /* тяжелее предела — целиком не качаем: плашка */
                heavy_add_ent(s->ent, s->ent->key);
                s->over = true;
                win_log("img: heavy %lldКБ -> не запускается url=%.80s", (long long)(cl >> 10), u);
                return 0;
            }
            if ((size_t)cl <= s->lim) s->clen = (size_t)cl;   /* точная ёмкость: без роста до степени двойки */
        }
    }
    size_t lim = s->lim;                        /* предел по классу запроса (посчитан в dl_start) */
    if (s->len + t > lim) {
        /* нет Content-Length: тяжёлую анимацию ловим по факту переполнения — так же помечаем
         * «не запускается», иначе лента осталась бы на вечной «загрузке» и качала бы заново */
        if (s->ent && (ent_flags(s->ent) & UF_HURL)) {
            heavy_add_ent(s->ent, s->ent->key);
            win_log("img: heavy >%lldКБ (нет длины ответа) -> не скачивается url=%.80s", (long long)(lim >> 10), s->ent->url);
        }
        s->over = true;
        return 0;
    }
    if (s->len + t > s->cap) {                   /* рост с затиранием старого блока */
        size_t c = s->cap ? s->cap : 4096;
        if (s->clen && s->len + t <= s->clen) c = s->clen;   /* известна длина ответа — ровно её */
        while (c < s->len + t) c *= 2;
        if (c > lim) c = lim;
        u8 *nb = malloc(c);
        if (!nb) return 0;
        if (s->len) memcpy(nb, s->buf, s->len);
        if (s->buf) { wipe(s->buf, s->cap); free(s->buf); }
        s->buf = nb;
        s->cap = c;
    }
    memcpy(s->buf + s->len, p, t);
    s->len += t;
    return t;
}

static void dl_drop_buf(void) {
    if (D.buf) { wipe(D.buf, D.cap); free(D.buf); }
    D.buf = NULL;
    D.len = D.cap = 0;
    D.over = false;
}
/* Конец разбора завершённой загрузки: закрыть её easy-хэндл и стереть рабочую копию байтов. Слот уже свободен. */
static void dl_end(void) {
    if (D.e) {
        if (D.m) curl_multi_remove_handle(D.m, D.e);
        curl_easy_cleanup(D.e);
        D.e = NULL;
        if (D.m) dl_fds_refresh();              /* закрытый хэндл — из ожидания сразу */
    }
    D.ent = NULL;
    dl_drop_buf();
}
/* Прервать загрузку записи (ушла с экрана/вытеснена): освободить только её слот, остальные не трогать. */
static void dl_abort(Ent *e) {
    if (!e) return;
    for (int i = 0; i < DL_PAR; i++) {
        DlSlot *s = &D.sl[i];
        if (s->ent != e) continue;
        if (s->e) {
            if (D.m) curl_multi_remove_handle(D.m, s->e);
            curl_easy_cleanup(s->e);
        }
        if (s->buf) { wipe(s->buf, s->cap); free(s->buf); }
        memset(s, 0, sizeof *s);
        if (D.m) dl_fds_refresh();
    }
}
static int dl_active(void) {
    int n = 0;
    for (int i = 0; i < DL_PAR; i++) if (D.sl[i].ent) n++;
    return n;
}
/* Сокеты, которых ждёт curl (curl_multi_waitfds): главный цикл ждёт их напрямую, как отправку файла
 * в net.c, — завершение загрузки видно сразу, без опроса раз в 40 мс. На Windows — WSAEventSelect. */
static void dl_fds_refresh(void) {
    struct curl_waitfd w[DL_FDS];
    unsigned n = 0;
    if (!D.m || dl_active() == 0 || curl_multi_waitfds(D.m, w, DL_FDS, &n) != CURLM_OK || n > DL_FDS) n = 0;
    for (int i = D.nfd - 1; i >= 0; i--) {
        bool keep = false;
        for (unsigned k = 0; k < n; k++) if (w[k].fd == D.fd[i].s) keep = true;
        if (!keep) dl_fd_drop(i);
    }
    for (unsigned k = 0; k < n; k++) {
        int i;
        for (i = 0; i < D.nfd && D.fd[i].s != w[k].fd; i++) {}
        if (i == D.nfd) {
            if (D.nfd == DL_FDS) continue;
            D.fd[i].s = w[k].fd;
            D.fd[i].wev = NULL;
#ifdef _WIN32
            WSAEVENT ev = WSACreateEvent();
            if (ev == WSA_INVALID_EVENT) continue;
            if (WSAEventSelect(w[k].fd, ev, FD_READ | FD_WRITE | FD_CLOSE | FD_CONNECT) == SOCKET_ERROR) {
                WSACloseEvent(ev);
                continue;
            }
            D.fd[i].wev = ev;
#endif
            D.nfd++;
        }
#ifdef _WIN32
        /* Каждый раз — по маске curl: номер сокета мог достаться новому сокету. FD_WRITE — по фронту:
         * повторная регистрация сразу отмечает событие, если сокет готов к записи; поэтому FD_WRITE —
         * только пока curl ждёт записи (иначе пустые пробуждения). */
        else WSAEventSelect(w[k].fd, (WSAEVENT)D.fd[i].wev,
                            FD_READ | FD_CLOSE | (w[k].events & CURL_WAIT_POLLOUT ? FD_WRITE | FD_CONNECT : 0));
#endif
        D.fd[i].ev = (short)((w[k].events & CURL_WAIT_POLLIN ? W_IN : 0) | (w[k].events & CURL_WAIT_POLLOUT ? W_OUT : 0));
    }
}
/* Multi с кэшем соединений: до 24 соединений (оба CDN-хоста), чтобы простаивающие не вытеснялись. */
static CURLM *dl_multi_new(const char *rt) {
    CURLM *m = curl_multi_init();
    if (!m) return NULL;
    curl_multi_setopt(m, CURLMOPT_MAXCONNECTS, (long)(DL_PAR * 4));
    D.idle_at = 0;
    snprintf(D.route, sizeof D.route, "%s", rt ? rt : "");
    return m;
}
/* Маршрут как у всего трафика (net.c): VLESS выключен — напрямую; включён — только через его SOCKS5;
 * включён, но не работает — NULL: ждём, напрямую не идём. */
static const char *route(void) { return vless_state() == VL_OFF ? "" : vless_proxy_url(); }
/* Смена маршрута (прямо/VLESS) у простаивающего multi: соединения старого маршрута не переиспользуем. */
static void dl_route_check(void) {
    if (!D.m || dl_active() != 0) return;
    const char *rt = route();
    if (!rt || strcmp(rt, D.route)) dl_multi_close();   /* туннель пропал — старые соединения тоже вон */
}

/* Видна в последнем кадре (или кадры не размечаются) и видна не меньше LOAD_DELAY_MS. */
static bool visible(const Ent *e) { return !s_frames || e->gen == s_gen; }
static bool eligible(const Ent *e, i64 now) {
    return e->state == ST_WANT && visible(e) && now - e->seen_at >= LOAD_DELAY_MS;
}

static void dl_fail(Ent *e, i64 retry_ms) {
    ent_set(e, ST_FAIL);                        /* пока на экране — не повторять (по сроку оживит fail_rearm в find) */
    fail_add(e->key, now_ms() + retry_ms);      /* и после возврата на экран — не раньше срока */
}

/* Пауза после неудачи: нет связи (status 0) — 30 с. Ответ есть, но не картинка: картинки и превью —
 * 10 мин (файлы по 1-3 МБ через туннель — не долбить CDN), аватары и значки — 30 с (мелкие, url
 * бессрочный): «кривой» аватар не должен висеть на экране десятки минут. */
static i64 fail_penalty(const Ent *e, long status) {
    if (status == 0) return 30000;
    if (e->kind != K_AV && !e->av && e->url && strstr(e->url, "/stickers/"))
        return 60000;                           /* стикер: подпись в пути не устаревает — короткая пауза */
    return e->av || e->kind == K_AV ? 30000 : 600000;
}

/* Листание ленты: новые загрузки откладываем до остановки (см. img_scroll_hold). Уже начатая
 * загрузка/раскадровка не прерывается — страдает только то, что ещё не начинали качать. */
static i64 s_scroll_until;
static bool s_scroll_pend;
void img_scroll_hold(int ms) {
    i64 t = now_ms() + (ms > 0 ? ms : 0);
    if (t > s_scroll_until) s_scroll_until = t;
    s_scroll_pend = true;
}
static bool scroll_waiting(i64 now) { return s_scroll_pend && now < s_scroll_until; }

/* Тяжёлая загрузка: анимация целиком (GIF/Lottie/APNG) или крупный растр (просмотр/фото во весь
 * экран). Мелкие растры (аватары, значки, эмодзи, превью в ленте) — не тяжёлые: идут параллельно. */
static bool is_heavy(const Ent *e) {
    if (ent_flags(e) & UF_DHEAVY) return true;
    return e->kind == K_BG && (i64)e->w * e->h > (256 * 256);
}

static void dl_start(void) {
    i64 now = now_ms();
    if (!s_want_n) return;                       /* очередь пуста: ни одной ST_WANT */
    if (scroll_waiting(now)) return;             /* листают: ни одной новой загрузки */
    for (;;) {
        int heavy = 0;
        DlSlot *sl = NULL;
        for (int i = 0; i < DL_PAR; i++) {
            if (!D.sl[i].ent) { if (!sl) sl = &D.sl[i]; continue; }
            if (D.sl[i].heavy) heavy++;
        }
        if (!sl) break;                          /* все слоты заняты */
        /* Тяжёлые через VLESS — по одной (общий туннель: голос/WS не должны ждать), напрямую — до DL_HEAVY_PAR */
        const char *rt = route();
        int heavy_max = rt && rt[0] ? 1 : DL_HEAVY_PAR;
        Ent *best = NULL;
        FOR_ACT(e) {
            if (!eligible(e, now)) continue;
            if (is_heavy(e) && heavy >= heavy_max) continue;   /* тяжёлые — не больше heavy_max одновременно */
            if (!best || e->seen_at < best->seen_at) best = e;   /* дольше всех видна */
        }
        if (!best) return;                       /* очередь пуста: multi ещё держим (см. img_service) */
        const char *proxy = route();
        if (!proxy) {
            static i64 lt; if (now_ms() - lt >= 5000) { lt = now_ms(); win_log("img: dl start kind=%d -> no route", best->kind); }
            return;
        }
        /* последняя линия обороны: только хосты Discord и только https */
        if (!cdn_host_ok(best->url)) {
            ent_free(best);
            continue;
        }
        if (!D.m) D.m = dl_multi_new(proxy);
        CURL *h = D.m ? curl_easy_init() : NULL;
        if (!h) { dl_fail(best, 30000); continue; }
        static struct curl_slist acc = { "Accept: image/jpeg", NULL };
        net_curl_common(h);
        curl_easy_setopt(h, CURLOPT_PROTOCOLS_STR, "https");
        curl_easy_setopt(h, CURLOPT_PROXY, proxy);
        curl_easy_setopt(h, CURLOPT_NOPROXY, "");
        if (proxy[0]) curl_easy_setopt(h, CURLOPT_SOCKS5_AUTH, (long)CURLAUTH_BASIC);
        curl_easy_setopt(h, CURLOPT_URL, best->url);
        curl_easy_setopt(h, CURLOPT_HTTPHEADER, &acc);
        curl_easy_setopt(h, CURLOPT_HTTPGET, 1L);
        bool bhv = is_heavy(best);
        curl_easy_setopt(h, CURLOPT_TIMEOUT, bhv ? 60L : 15L);   /* растр — файлы по 1-3 МБ через туннель: не гнать */
        size_t blim = ent_dl_cap(best);
        if (best->txt && blim > TXT_MAX) blim = TXT_MAX;         /* тексту на превью хватает первых КБ */
        curl_easy_setopt(h, CURLOPT_MAXFILESIZE_LARGE, (curl_off_t)blim);
        /* предел скорости приёма: туннель один на всех (голосовой WS - его RTT и есть показанный пинг,
         * UDP голоса/видео, REST). Через VLESS вспышка 1-3 МБ на полной скорости забивала VLESS-TCP -
         * heartbeat стоял в очереди за загрузкой, пинг 400-7000 мс, поэтому через туннель режем до
         * 384 КБ/с (мелкие — 128 КБ/с). Без VLESS (напрямую) туннеля нет: тяжёлые анимации и растровые
         * загрузки не душим — GIF на 4-5 МБ должен скачиваться за секунды, а не 13 с. */
        if (proxy[0]) {
            curl_off_t rate = bhv ? (curl_off_t)(384 << 10) : (curl_off_t)(128 << 10);
            curl_easy_setopt(h, CURLOPT_MAX_RECV_SPEED_LARGE, rate);
        }
        memset(sl, 0, sizeof *sl);
        sl->e = h;
        sl->ent = best;
        sl->lim = blim;
        sl->heavy = bhv;
        sl->t0 = now_ms();
        D.idle_at = 0;
        curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, dl_write);
        curl_easy_setopt(h, CURLOPT_WRITEDATA, sl);
        if (curl_multi_add_handle(D.m, h) != CURLM_OK) {
            curl_easy_cleanup(h);
            memset(sl, 0, sizeof *sl);
            dl_fail(best, 30000);
            continue;
        }
        ent_set(best, ST_LOAD);
        win_log("img: dl start kind=%d %dx%d px=%d url=%.110s", best->kind, best->w, best->h, (int)best->px, best->url ? best->url : "-");
    }
}

/* ======================= кадры анимации: GIF и Lottie =======================
 * Пиксели кадра (BGRA, 0 — прозрачно) -> клетки w x h: клетка = 2x4 части, цвет части — среднее по
 * своим пикселям (как в dec_body у JPEG). Прозрачность считается цветом ANIM_BG, а клетка целиком
 * прозрачная -> ch = 0: не рисовать, виден фон колонки (слой мелкой сетки рисует под ней свою). */
static u32 ANIM_BG = 0x202225u;                  /* прозрачность кадра: цвет ленты (C_FEED в ui.c; ui_set_theme) */
void img_set_anim_bg(u32 c) { ANIM_BG = c; }
static void pix_cells(const u32 *pix, int sw, int sh, int w, int h, bool cover, ImgCell *out) {
    const u32 br = (ANIM_BG >> 16) & 255, bgg = (ANIM_BG >> 8) & 255, bb = ANIM_BG & 255;
    int gw = w * 2, gh = h * 4;                  /* сетка частей клеток */
    int dw, dh, ox, oy;
    int sx0 = 0, sy0 = 0, swc = sw, shc = sh;    /* окно источника: cover — обрезка по центру */
    if (cover && sw > 0 && sh > 0) {
        /* GIF-вложение: заполнить бокс без серых полей. Обрезаем источник по центру до пропорций
         * бокса в пикселях экрана (w*cw x h*ch), затем растягиваем на сетку 2x4: растяжение
         * компенсирует неквадратность мелкой клетки — на экране пропорции остаются верными.
         * Стикеры/APNG идут прежним путём (вписывание с полями, прозрачность). */
        int cw = 8, ch = 16;
        if (gb_cell_px) gb_cell_px(&cw, &ch);
        if (cw < 1) cw = 8;
        if (ch < 1) ch = 16;
        i64 lhs = (i64)sw * h * ch, rhs = (i64)sh * w * cw;   /* sw/sh vs (w*cw)/(h*ch) */
        if (lhs > rhs) {                         /* источник шире бокса — срезать бока */
            swc = (int)((rhs * sh + (i64)h * ch / 2) / ((i64)h * ch));
            if (swc < 1) swc = 1;
            if (swc > sw) swc = sw;
            sx0 = (sw - swc) / 2;
        } else if (lhs < rhs) {                  /* источник выше бокса — срезать верх/низ */
            shc = (int)(((i64)sw * h * ch + (i64)w * cw / 2) / ((i64)w * cw));
            if (shc < 1) shc = 1;
            if (shc > sh) shc = sh;
            sy0 = (sh - shc) / 2;
        }
        dw = gw;
        dh = gh;
        ox = oy = 0;
    } else {
        /* пропорции источника сохраняются: широкий GIF (или стикер) вписывается в w x h клеток с
         * полями, а не растягивается на весь бокс (владелец: «широкий стикер сжимается в квадрат») */
        dw = gw;
        dh = (int)((i64)sh * gw / (sw > 0 ? sw : 1));
        if (dh > gh) { dh = gh; dw = (int)((i64)sw * gh / (sh > 0 ? sh : 1)); }
        if (dw < 1) dw = 1;
        if (dh < 1) dh = 1;
        if (dw > gw) dw = gw;
        if (dh > gh) dh = gh;
        ox = (gw - dw) / 2;
        oy = (gh - dh) / 2;
    }
    for (int cy = 0; cy < h; cy++) {
        for (int cx = 0; cx < w; cx++) {
            Acc a[8];
            memset(a, 0, sizeof a);
            int opaque = 0;
            for (int py = 0; py < 4; py++) {
                for (int px = 0; px < 2; px++) {
                    Acc *q = &a[py * 2 + px];
                    int gx = cx * 2 + px - ox, gy = cy * 4 + py - oy;   /* часть клетки в сетке источника */
                    if (gx < 0 || gx >= dw || gy < 0 || gy >= dh) {     /* поле вне картинки — фон ленты */
                        q->r = br; q->g = bgg; q->b = bb; q->n = 1;
                        continue;
                    }
                    int y0 = sy0 + (int)((i64)gy * shc / dh), y1 = sy0 + (int)((i64)(gy + 1) * shc / dh);
                    if (y1 <= y0) y1 = y0 + 1;
                    if (y1 > sy0 + shc) y1 = sy0 + shc;
                    int x0 = sx0 + (int)((i64)gx * swc / dw), x1 = sx0 + (int)((i64)(gx + 1) * swc / dw);
                    if (x1 <= x0) x1 = x0 + 1;
                    if (x1 > sx0 + swc) x1 = sx0 + swc;
                    for (int y = y0; y < y1; y++) {
                        const u32 *row = pix + (size_t)y * sw;
                        for (int x = x0; x < x1; x++) {
                            u32 v = row[x];
                            u32 av = v >> 24;                       /* альфа (0..255), 0 — прозрачно */
                            int vr = (v >> 16) & 255, vg = (v >> 8) & 255, vb = v & 255;
                            if (av) {                               /* сглаживание края: смешать с фоном */
                                vr = (vr * (int)av + (int)br * (255 - (int)av) + 127) / 255;
                                vg = (vg * (int)av + (int)bgg * (255 - (int)av) + 127) / 255;
                                vb = (vb * (int)av + (int)bb * (255 - (int)av) + 127) / 255;
                            } else {
                                vr = (int)br; vg = (int)bgg; vb = (int)bb;
                            }
                            q->r += (u32)vr;
                            q->g += (u32)vg;
                            q->b += (u32)vb;
                            q->n++;
                            if (av >= 128) opaque++;
                        }
                    }
                }
            }
            ImgCell *c = &out[cy * w + cx];
            if (!opaque) {
                c->ch = 0;
                for (int k = 0; k < 3; k++) { c->fg[k] = (u8)br; c->bg[k] = (u8)br; }
                c->fg[1] = (u8)bgg; c->bg[1] = (u8)bgg;
                c->fg[2] = (u8)bb; c->bg[2] = (u8)bb;
                continue;
            }
            const Acc *q[8];
            for (int i = 0; i < 8; i++) q[i] = &a[i];
            cell_make(q, c);
        }
    }
}
/* Сбор кадров в блок: buf — клетки k*k кадров подряд, del — длительности кадров (мс). */
typedef struct {
    ImgCell *buf;
    size_t cap;
    u16 *del;
    size_t dcap;
    int n, max, w, h;
    int sw, sh;                                 /* размер источника первого кадра (для диагностики) */
    int stride, seen, pend;                      /* выборка кадров: каждый stride-й, задержка пропущенных копится */
    bool cover;                                  /* GIF-вложение: заполнить бокс (без серых полей) */
} AnimCtx;
static void anim_frame(void *ud, const u32 *pix, int sw, int sh, int delay_ms) {
    AnimCtx *c = ud;
    int d = delay_ms < 20 ? 100 : delay_ms > 10000 ? 10000 : delay_ms;
    if (c->stride > 1) {                         /* кадров больше, чем влезает: берём равномерно */
        if (c->seen % c->stride) { c->pend += d; c->seen++; return; }
        d += c->pend;
        c->pend = 0;
    }
    c->seen++;
    if (c->n >= c->max || sw < 1 || sh < 1) return;
    if (c->n == 0) { c->sw = sw; c->sh = sh; }
    size_t fsz = (size_t)c->w * c->h * sizeof(ImgCell);
    size_t need = (size_t)(c->n + 1) * fsz;
    if (need > c->cap) {
        size_t nc = c->cap ? c->cap * 2 : fsz;
        while (nc < need) nc *= 2;
        ImgCell *nb = realloc(c->buf, nc);
        if (!nb) return;
        c->buf = nb;
        c->cap = nc;
    }
    if ((size_t)c->n + 1 > c->dcap) {
        size_t nd = c->dcap ? c->dcap * 2 : 16;
        while (nd < (size_t)c->n + 1) nd *= 2;
        u16 *nd2 = realloc(c->del, nd * sizeof(u16));
        if (!nd2) return;
        c->del = nd2;
        c->dcap = nd;
    }
    pix_cells(pix, sw, sh, c->w, c->h, c->cover, c->buf + (size_t)c->n * c->w * c->h);
    c->del[c->n] = (u16)(d > 10000 ? 10000 : d);
    c->n++;
}
/* Пошаговая раскадровка Lottie: один кадр за тик img_service вместо блокировки главного потока на всю
 * анимацию (рендер Lottie дорогой: 12 кадров стикера 64x32 ≈ 3,4 с). Запись Ent держится в ST_LOAD с
 * busy=1 (img_frame её не трогает), по готовности кадры уходят в put_anim. */
static struct {
    LottieRun *run;
    Ent *ent;
    AnimCtx ac;
    i64 t0;
    bool shown;                                 /* первый кадр уже отдан статичным (не ждать всей раскадровки) */
} LR;
static void lrun_cancel(Ent *e) {
    if (!LR.run || (e && LR.ent != e)) return;
    lottie_run_end(LR.run);
    LR.run = NULL;
    LR.ent = NULL;
    if (LR.ac.buf) { wipe(LR.ac.buf, LR.ac.cap); free(LR.ac.buf); }
    if (LR.ac.del) { wipe(LR.ac.del, LR.ac.dcap * sizeof(u16)); free(LR.ac.del); }
    memset(&LR.ac, 0, sizeof LR.ac);
}
static void lrun_tick(void) {
    if (!LR.run) return;
    int r = lottie_run_step(LR.run, 1, anim_frame, &LR.ac);
    if (!LR.shown && LR.ac.n > 0 && LR.ent) {    /* первый кадр: показать сразу и продолжить в фоне */
        size_t fsz = sizeof(ImgCell) * (size_t)LR.ac.w * LR.ac.h;
        ImgCell *cp = malloc(fsz);
        if (cp) {
            memcpy(cp, LR.ac.buf, fsz);
            put_ready(LR.ent, cp);
            LR.shown = true;
            ui_dirty();
        }
    }
    if (r > 0) return;
    Ent *e = LR.ent;
    bool ok = r == 0 && LR.ac.n > 0;
    if (e && ok) {
        if (e->cells) {                         /* статичный первый кадр уже показан: его место — кадры */
            s_bytes -= ent_bytes(e);
            wipe(e->cells, ent_bytes(e));
            free(e->cells);
            e->cells = NULL;
        }
        if (LR.ac.n > 1 && put_anim(e, LR.ac.buf, LR.ac.n, LR.ac.del)) {
            LR.ac.buf = NULL;
            LR.ac.del = NULL;                   /* кадры перешли модулю */
        } else {
            size_t fsz = sizeof(ImgCell) * (size_t)e->w * e->h;
            ImgCell *first = LR.ac.n == 1 ? LR.ac.buf : malloc(fsz);
            if (LR.ac.n > 1 && first) memcpy(first, LR.ac.buf, fsz);
            if (first) { LR.ac.buf = LR.ac.n == 1 ? NULL : LR.ac.buf; put_ready(e, first); }
        }
    }
    win_log("img: anim lottie n=%d%s cells=%dx%d src=%dx%d %lldms", LR.ac.n, ok ? "" : " (ошибка)",
            LR.ac.w, LR.ac.h, LR.ac.sw, LR.ac.sh, (long long)(now_ms() - LR.t0));
    if (LR.ac.buf) { wipe(LR.ac.buf, LR.ac.cap); free(LR.ac.buf); }
    if (LR.ac.del) { wipe(LR.ac.del, LR.ac.dcap * sizeof(u16)); free(LR.ac.del); }
    memset(&LR.ac, 0, sizeof LR.ac);
    lottie_run_end(LR.run);
    LR.run = NULL;
    LR.ent = NULL;
    if (e) e->busy = 0;
    ui_dirty();
}
#ifdef ASTRA_DIAG
/* Диагностика: сколько живых Lottie на экране, сколько кадров уже собрано, идёт ли фоновая раскадровка. */
void img_diag_live(char *buf, size_t n) {
    int ne = 0, done = 0, lfn = 0, frames = 0, fi = -1;
    size_t bytes = 0;
    for (int i = 0; i < NENT; i++) {
        const Ent *e = &s_e[i];
        if (!e->lrun || e->state != ST_READY || e->gen != s_gen) continue;
        int c = lottie_run_count(e->lrun);
        ne++; frames += c; lfn += e->lfn;
        if (e->lfn >= c) done++;
        if (fi < 0) fi = e->lfi;
        if (e->lframes) bytes += (size_t)c * e->lfw * e->lfh * 4;
    }
    snprintf(buf, n, "live=%d done=%d lfn=%d/%d bytes=%u LR=%d fi=%d", ne, done, lfn, frames, (unsigned)bytes, LR.run ? 1 : 0, fi);
}
/* Диагностика: заказать полную клеточную раскадровку Lottie (как «крупная сетка», max_frames=0):
 * после загрузки .json начнётся LR.run — тот самый фоновый рендер кадров. */
void img_diag_spin(u64 id) {
    static bool was;
    int ow = 0, oh = 0;
    if (LR.run && !was) { was = true; win_log("diag spin: LR started"); }
    img_sticker_peek(id, 3, 24, 12, 0, &ow, &oh);
}
#endif
/* Начать пошаговую раскадровку для скачанного .json (D.buf). false — не вышло (обычный путь). */
static bool dl_lottie_begin(Ent *e) {
    int cw = e->w, ch = e->h;
    if (LR.run || cw < 1 || ch < 1 || cw > IMG_MAX_W || ch > IMG_MAX_H) return false;
    size_t fsz = sizeof(ImgCell) * (size_t)cw * ch;
    int maxf = (int)(ANIM_IMAGE_BYTES / fsz);
    if (maxf < 2) maxf = 2;
    if (e->maxf && maxf > e->maxf) maxf = e->maxf;
    if (maxf > ANIM_MAX_FRAMES) maxf = ANIM_MAX_FRAMES;
    int rw = 4 * cw, rh = 8 * ch;               /* рендер с запасом под сглаживание (4x8 пикселей на клетку) */
    if (rw > 512) rw = 512;
    if (rh > 512) rh = 512;
    LottieRun *r = lottie_run_begin((const char *)D.buf, D.len, rw, rh, maxf);
    if (!r) return false;
    LR.run = r;
    LR.ent = e;
    memset(&LR.ac, 0, sizeof LR.ac);
    LR.ac.w = cw;
    LR.ac.h = ch;
    LR.ac.max = maxf;
    LR.t0 = now_ms();
    LR.shown = false;
    e->busy = 1;
    e->gen = s_gen;
    return true;
}
static void count_frame(void *ud, const u32 *pix, int w, int h, int delay_ms) {
    (void)pix; (void)w; (void)h; (void)delay_ms;
    (*(int *)ud)++;
}
/* GIF, Lottie или APNG -> кадры в Ent. Читает D.buf (ещё не затёрт): true — картинка установлена
 * (анимация либо первый кадр статичным). kind: 0 GIF, 1 Lottie, 2 APNG. */
static bool dl_anim(Ent *e, int kind) {
    int cw = e->w, ch = e->h;
    if (cw < 1 || ch < 1 || cw > IMG_MAX_W || ch > IMG_MAX_H) return false;
    size_t fsz = sizeof(ImgCell) * (size_t)cw * ch;
    /* кадры одной картинки: у GIF/APNG раскадровка дешёвая — можно весь общий бюджет, у Lottie свой
     * меньший предел (растеризация кадра дорогая) */
    int maxf = (int)((kind == 1 ? ANIM_IMAGE_BYTES : ANIM_MAX_BYTES) / fsz);
    if (maxf < 2) maxf = 2;
    if (e->maxf && maxf > e->maxf) maxf = e->maxf;   /* версия под слоем: статичный первый кадр */
    if (maxf > ANIM_MAX_FRAMES) maxf = ANIM_MAX_FRAMES;
    if (kind == 1 && prefs()->stickopt && maxf > 8) maxf = (maxf + 1) / 2;   /* оптимизация стикера: вдвое меньше кадров */
    AnimCtx ac;
    memset(&ac, 0, sizeof ac);
    ac.w = cw;
    ac.h = ch;
    ac.max = maxf;
    ac.cover = kind == 0 && !e->astk;           /* GIF-вложение заполняет бокс; стикеры — как раньше */
    int dmax = maxf;
    if (kind != 1 && e->maxf == 0) {
        /* все кадры могут не влезть: сначала считаем, потом берём равномерно (а не первые N).
         * «Поддержка тяжёлых стикеров и GIF»: сотни/до 1000 кадров — выборкой в те же безопасные
         * бюджеты; выключена — прежний жёсткий предел 100 кадров и плашка «слишком тяжёлая». */
        int stkhv = prefs()->stickheavy ? 1 : 0;
        int total = 0;
        int cntmax = stkhv ? 1000 : 500;
        if (kind == 2) apng_decode(D.buf, D.len, cntmax, count_frame, &total);
        else gif_decode(D.buf, D.len, cntmax, count_frame, &total);
        if (!stkhv && total > 100) {
            /* тяжёлая анимация (сотни кадров) не запускается вовсе: не качаем и не держим кадры,
             * интерфейс напишет, что слишком тяжело */
            heavy_add(e->key);
            win_log("img: anim %s heavy n=%d -> не запускается", kind == 2 ? "apng" : "gif", total);
            dl_fail(e, 3600000);
            return true;
        } else if (total > maxf) {
            ac.stride = (total + maxf - 1) / maxf;
            dmax = total > 1000 ? 1000 : total;  /* декодировать весь файл: иначе выборка возьмёт только начало */
        }
    }
    i64 t0 = now_ms();
    bool was = s_pixels;
    s_pixels = e->px;                           /* режим зафиксирован при запросе (слой окна — пиксели) */
    bool ok;
    if (kind == 1) {
        int rw = 4 * cw, rh = 8 * ch;           /* рендер с запасом под сглаживание (4x8 пикселей на клетку) */
        if (rw > 512) rw = 512;
        if (rh > 512) rh = 512;
        ok = lottie_frames((const char *)D.buf, D.len, rw, rh, maxf, anim_frame, &ac);
    } else if (kind == 2) ok = apng_decode(D.buf, D.len, dmax, anim_frame, &ac);
    else ok = gif_decode(D.buf, D.len, dmax, anim_frame, &ac);
    s_pixels = was;
    bool anim_stored = false;
    if (ok && ac.n > 0) {
        if (ac.n > 1 && put_anim(e, ac.buf, ac.n, ac.del)) {
            anim_stored = true;
            ac.buf = NULL;
            ac.del = NULL;                      /* кадры перешли модулю */
        } else {
            ImgCell *first = ac.n == 1 ? ac.buf : malloc(fsz);   /* один кадр — статичная картинка */
            if (ac.n > 1 && first) memcpy(first, ac.buf, fsz);
            if (first) { ac.buf = ac.n == 1 ? NULL : ac.buf; put_ready(e, first); }
            ok = first != NULL;
        }
    } else ok = false;
    if (ac.buf) { wipe(ac.buf, ac.cap); free(ac.buf); }
    if (ac.del) { wipe(ac.del, ac.dcap * sizeof(u16)); free(ac.del); }
    if (ok && ac.n > 0) win_log("img: anim %s n=%d%s cells=%dx%d src=%dx%d gif=%d stickers=%d %lldms",
                               kind == 1 ? "lottie" : kind == 2 ? "apng" : "gif",
                               ac.n, anim_stored ? "" : " (статичный первый)", cw, ch, ac.sw, ac.sh,
                               gif_count(), sticker_count(), (long long)(now_ms() - t0));
    return ok;
}

/* ---- растровые кадры анимаций (APNG/GIF) для слота окна --------------------------------
 * Мелкая сетка рисует анимацию текстовыми подклетками (2x4,5 px) — «толстые пиксели».
 * Для небольших областей держим настоящие пиксели кадров (BGRA, как у живого растра Lottie):
 * их blit'ит окно через giv_pic. Отдельный маленький кэш со своим бюджетом; кадры готовит
 * тот же разбор APNG/GIF, что и клетки, в момент загрузки (pa_decode из dl_finish). */
typedef struct {
    u64 key;
    int w, h, n, i;
    u16 *del;
    u32 *frames;                                 /* кэш: n кадров w x h (0xAARRGGBB); поток: один выходной кадр */
    i64 t, shown_at;
    u32 gen;
    u8 stk;                                      /* это стикер (st:), а не обычная гифка */
    /* Потоковый режим (настройка «Поддержка тяжёлых стикеров и GIF»): сжатые байты и декодер
     * живут здесь, кадр декодируется/вписывается по требованию в frames (1 выходной кадр). */
    u8 stream;                                   /* 1 — кадры из src по требованию */
    u8 apng;                                     /* 1 — APNG, 0 — GIF */
    u8 dead;                                     /* ошибка декодера: заморозка на последнем кадре */
    u8 have;                                     /* выходной кадр в frames уже построен */
    int drawn;                                   /* индекс кадра, лежащего в frames */
    int cur;                                     /* индекс кадра в холсте декодера (-1 — нет) */
    int srw, srh;                                /* размеры холста источника */
    u8 *src;                                     /* сжатые байты файла (владение PixAnim) */
    size_t srclen, srccap;
    GifDec *gif;
    ApngDec *apngd;
    const u32 *curpix;                           /* холст декодера последнего кадра (до следующего вызова) */
    size_t mem;                                  /* сколько байт этот слот занимает в s_pabytes (поток) */
} PixAnim;
#define NPANIM 12                               /* слоты растровых кадров: 3 гифки + до 8 стикеров */
#define PANIM_ONE (8u << 20)                    /* байт кадров одной анимации (гифка 352x396: все 14 кадров) */
#define PANIM_STREAM_ONE (28u << 20)            /* ориентир памяти одной потоковой анимации: файл (до 20 МБ) + декодер + кадр */
#define PANIM_STREAM_FRAMES 1000                /* кадров в потоковой анимации не больше */
#define PANIM_CANVAS_MAX (4u << 20)             /* холст потокового APNG/GIF — не больше 1 Мп пикселей */
#define PANIM_TOTAL (84u << 20)                 /* всех вместе: три потоковые гифки (до ~28 МБ каждая,
                                                 * 1.1.9: файл до 20 МБ) плюс стикеры */
static PixAnim s_pa[NPANIM];
static size_t s_pabytes;
static size_t pa_bytes(const PixAnim *p) { return (size_t)p->n * (size_t)p->w * (size_t)p->h * 4; }
static void pa_drop(PixAnim *p) {
    bool wasstream = p->stream != 0;
    size_t sub = 0, fr = 0;
    if (p->gif) { gif_close(p->gif); p->gif = NULL; }
    if (p->apngd) { apng_close(p->apngd); p->apngd = NULL; }
    if (p->src) { wipe(p->src, p->srccap); free(p->src); p->src = NULL; fr += p->srccap; }
    if (p->frames) {
        size_t nb = wasstream ? (size_t)p->w * (size_t)p->h * 4 : pa_bytes(p);
        wipe(p->frames, nb);
        free(p->frames);
        sub = wasstream ? p->mem : nb;
        fr += nb;
    }
    if (sub) s_pabytes = s_pabytes > sub ? s_pabytes - sub : 0;
    free(p->del);
    memset(p, 0, sizeof *p);
    mem_trim_note(fr);                           /* файл/кадры анимации — вернуть системе (mem_trim_tick) */
}
static PixAnim *pa_find(u64 key, int w, int h) {
    for (int k = 0; k < NPANIM; k++)
        if (s_pa[k].frames && s_pa[k].key == key && s_pa[k].w == w && s_pa[k].h == h) return &s_pa[k];
    return NULL;
}
/* Место под новую анимацию: не больше 3 гифок и не больше 4 стикеров (8 при «Оптимизации
 * стикера») во всей памяти сразу. Уходит давно не показанная, затем самая старая. */
static int stick_max(void) { return prefs()->stickopt ? 8 : 4; }
static int gif_count(void) {
    int n = 0;
    for (int k = 0; k < NPANIM; k++) if (s_pa[k].frames && !s_pa[k].stk) n++;
    FOR_ACT(e) if (e->anim && !e->astk) n++;   /* клеточный GIF — тоже гифка */
    return n;
}
static int sticker_count(void) {
    int n = 0;
    for (int k = 0; k < NPANIM; k++) if (s_pa[k].frames && s_pa[k].stk) n++;
    FOR_ACT(e) {
        if (e->lrun) n++;                    /* живой Lottie */
        else if (e->anim && e->astk) n++;    /* клеточный APNG/Lottie */
    }
    return n;
}
static bool anim_room(bool stk) {
    for (int guard = 0; guard < 64; guard++) {
        int cnt = stk ? sticker_count() : gif_count();
        int maxn = stk ? stick_max() : GIF_MAX;
        if (cnt < maxn) return true;
        PixAnim *pv = NULL;
        for (int k = 0; k < NPANIM; k++) {       /* сначала невидимые того же вида */
            PixAnim *p = &s_pa[k];
            if (!p->frames || p->gen == s_gen || (bool)p->stk != stk) continue;
            if (!pv || p->shown_at < pv->shown_at) pv = p;
        }
        for (int k = 0; k < NPANIM && !pv; k++) {   /* затем любые невидимые */
            PixAnim *p = &s_pa[k];
            if (!p->frames || p->gen == s_gen) continue;
            if (!pv || p->shown_at < pv->shown_at) pv = p;
        }
        if (pv) { pa_drop(pv); continue; }
        {   /* клеточные кадры того же вида: самый давний невидимый */
            Ent *ev = NULL;
            FOR_ACT(q) {
                if (!q->anim || q->gen == s_gen || (bool)q->astk != stk) continue;
                if (!ev || q->shown_at < ev->shown_at) ev = q;
            }
            if (!ev) FOR_ACT(q) {               /* затем любые невидимые клеточные */
                if (!q->anim || q->gen == s_gen) continue;
                if (!ev || q->shown_at < ev->shown_at) ev = q;
            }
            if (ev) { ent_free(ev); continue; }
        }
        if (stk) {                              /* живые Lottie-растры: самый давний невидимый */
            Ent *ev = NULL;
            FOR_ACT(q) {
                if (!q->lrun || q->gen == s_gen) continue;
                if (!ev || q->shown_at < ev->shown_at) ev = q;
            }
            if (ev) { ent_free(ev); continue; }
        }
        return false;                           /* всё видимое: жёсткий предел важнее */
    }
    return false;
}
/* место под новую анимацию: свободная запись или самая давняя невидимая; после вытеснения
 * бюджет обязан сойтись (иначе вытесняем ещё, пока s_pabytes + need <= PANIM_TOTAL). */
static PixAnim *pa_slot(size_t need) {
    for (int guard = 0; guard < NPANIM + 2; guard++) {
        int freei = -1;
        PixAnim *victim = NULL;
        for (int k = 0; k < NPANIM; k++) {
            PixAnim *p = &s_pa[k];
            if (!p->frames) { if (freei < 0) freei = k; continue; }
            if (p->gen == s_gen) continue;
            if (!victim || p->shown_at < victim->shown_at) victim = p;
        }
        if (freei >= 0 && s_pabytes + need <= PANIM_TOTAL) return &s_pa[freei];
        if (!victim) return NULL;
        pa_drop(victim);
    }
    return NULL;
}
typedef struct { PixAnim *p; int cap, n; int stride, seen, pend; } PaCtx;
/* Кадр источника (RGBA-холст sw x sh) -> выходной кадр p->frames (w x h): GIF-вложение
 * заполняет слот (обрезка по центру + растяжение), стикер вписывается с прозрачными полями. */
static void pa_fit(PixAnim *p, const u32 *pix, int sw, int sh, u32 *dst) {
    memset(dst, 0, (size_t)p->w * (size_t)p->h * 4);
    if (sw < 1 || sh < 1) return;
    if (!p->stk) {
        /* GIF-вложение: заполнить слот без полей — обрезать источник по центру под пропорции
         * слота (p->w x p->h пикселей экрана) и растянуть на весь слот. Полос сверху/снизу или
         * слева/справа больше нет; стикеры (p->stk) остаются вписанными с прозрачностью. */
        int sx0 = 0, sy0 = 0, swc = sw, shc = sh;
        i64 lhs = (i64)sw * p->h, rhs = (i64)sh * p->w;      /* sw/sh vs p->w/p->h */
        if (lhs > rhs) {
            swc = (int)(((i64)sh * p->w + p->h / 2) / p->h);
            if (swc < 1) swc = 1;
            if (swc > sw) swc = sw;
            sx0 = (sw - swc) / 2;
        } else if (lhs < rhs) {
            shc = (int)(((i64)sw * p->h + p->w / 2) / p->w);
            if (shc < 1) shc = 1;
            if (shc > sh) shc = sh;
            sy0 = (sh - shc) / 2;
        }
        stbir_resize_uint8_srgb((const unsigned char *)pix + ((size_t)sy0 * (size_t)sw + (size_t)sx0) * 4,
                                swc, shc, sw * 4, (unsigned char *)dst, p->w, p->h, p->w * 4, STBIR_BGRA);
    } else {
        int dw = p->w, dh = (int)((i64)sh * p->w / sw);
        if (dh > p->h) { dh = p->h; dw = (int)((i64)sw * p->h / sh); }
        if (dw < 1) dw = 1;
        if (dh < 1) dh = 1;
        if (dw > p->w) dw = p->w;
        if (dh > p->h) dh = p->h;
        int ox = (p->w - dw) / 2, oy = (p->h - dh) / 2;
        stbir_resize_uint8_srgb((const unsigned char *)pix, sw, sh, 0,
                               (unsigned char *)(dst + (size_t)oy * p->w + ox), dw, dh, p->w * 4, STBIR_BGRA);
    }
}
/* кадр источника -> кадр кэша; если кадров в файле больше, чем влезает, берём каждый stride-й,
 * задержку пропущенных копим. */
static void pa_frame(void *ud, const u32 *pix, int sw, int sh, int delay_ms) {
    PaCtx *c = ud;
    int d = delay_ms < 20 ? 100 : delay_ms > 10000 ? 10000 : delay_ms;
    if (c->stride > 1) {
        if (c->seen % c->stride) { c->pend += d; c->seen++; return; }
        d += c->pend;
        c->pend = 0;
    }
    c->seen++;
    if (c->n >= c->cap || sw < 1 || sh < 1) return;
    PixAnim *p = c->p;
    u32 *dst = p->frames + (size_t)c->n * (size_t)p->w * (size_t)p->h;
    pa_fit(p, pix, sw, sh, dst);
    p->del[c->n] = (u16)(d > 10000 ? 10000 : d);
    c->n++;
}
/* ---- потоковый путь (настройка «Поддержка тяжёлых стикеров и GIF») -------------------------
 * Файл до 10 МБ не раскадровывается целиком: в слоте лежат сжатые байты и декодер, кадр
 * декодируется и вписывается по требованию (см. pa_stream_frame). Память считается реальная:
 * файл + холст/снимок/индексы декодера + один выходной кадр; общий предел PANIM_TOTAL. */
static bool pa_stream_init(Ent *e, int apng) {
    /* Владение сжатыми байтами переходит от загрузчика к слоту (D обнуляется до dl_end). */
    u8 *src = D.buf;
    size_t srclen = D.len, srccap = D.cap;
    D.buf = NULL;
    D.len = D.cap = 0;
    int w = e->w, h = e->h, stk = e->panim == 2;
    GifInfo gi;
    ApngInfo ai;
    memset(&gi, 0, sizeof gi);
    memset(&ai, 0, sizeof ai);
    int n = 0, sw = 0, sh = 0;
    size_t decmem = 0;
    uint16_t *del = NULL;
    u32 *fr = NULL;
    GifDec *gd = NULL;
    ApngDec *ad = NULL;
    if (!src || w < 1 || h < 1) goto done;
    if (apng) {
        if (!apng_info(src, srclen, PANIM_STREAM_FRAMES, &ai) || ai.n < 1) {
            win_log("img: pix anim stream: apng info fail len=%llu", (unsigned long long)srclen);
            goto done;
        }
        if ((size_t)ai.w * (size_t)ai.h * 4 > PANIM_CANVAS_MAX) {
            win_log("img: pix anim stream: apng canvas %dx%d > limit -> не запускается", ai.w, ai.h);
            goto done;
        }
        n = ai.n; sw = ai.w; sh = ai.h; decmem = ai.mem;
    } else {
        if (!gif_info(src, srclen, PANIM_STREAM_FRAMES, &gi) || gi.n < 1) {
            win_log("img: pix anim stream: gif info fail len=%llu", (unsigned long long)srclen);
            goto done;
        }
        n = gi.n; sw = gi.w; sh = gi.h; decmem = gi.mem;
    }
    size_t outb = (size_t)w * (size_t)h * 4;
    /* буфер загрузчика мог быть больше файла (рост по степеням двойки) — поджать до размера файла */
    if (srccap > srclen) {
        u8 *nb = (u8 *)realloc(src, srclen);
        if (nb) { src = nb; srccap = srclen; }
    }
    size_t need = srccap + decmem + outb;
    if (need > PANIM_STREAM_ONE) {
        win_log("img: pix anim stream too big %dx%d n=%d need=%llu (src=%llu dec=%llu out=%llu) -> не запускается",
                w, h, n, (unsigned long long)need, (unsigned long long)srccap,
                (unsigned long long)decmem, (unsigned long long)outb);
        goto done;
    }
    if (!anim_room(stk != 0)) {                  /* жёсткий предел: 3 гифки / 4 (8) стикеров */
        win_log("img: anim limit stk=%d cnt=%d max=%d gif=%d stickers=%d", stk,
                stk ? sticker_count() : gif_count(), stk ? stick_max() : GIF_MAX, gif_count(), sticker_count());
        goto done;
    }
    del = (uint16_t *)malloc((size_t)n * sizeof(uint16_t));
    if (!del) goto done;
    if (apng) ad = apng_open(src, srclen, PANIM_STREAM_FRAMES, del, n);
    else gd = gif_open(src, srclen, PANIM_STREAM_FRAMES, del, n);
    if (!ad && !gd) { win_log("img: pix anim stream: open fail"); goto done; }
    fr = (u32 *)calloc((size_t)w * (size_t)h, 4);
    if (!fr) goto done;
    PixAnim *p = pa_slot(need);
    if (!p) {
        win_log("img: pix anim stream: нет места need=%llu (занято %llu) %dx%d -> не запускается",
                (unsigned long long)need, (unsigned long long)s_pabytes, w, h);
        goto done;
    }
    memset(p, 0, sizeof *p);
    p->key = e->key; p->w = w; p->h = h; p->stk = (u8)stk;
    p->frames = fr; p->del = del;
    p->stream = 1; p->apng = (u8)apng;
    p->src = src; p->srclen = srclen; p->srccap = srccap;
    p->gif = gd; p->apngd = ad;
    p->srw = sw; p->srh = sh;
    p->n = n; p->i = 0; p->cur = -1; p->drawn = -1; p->have = 0;
    p->mem = need;
    s_pabytes += need;
    fr = NULL; del = NULL; src = NULL; gd = NULL; ad = NULL;   /* теперь во владении слота */
    p->t = now_ms() + p->del[0];
    p->shown_at = now_ms();
    p->gen = s_gen;
    if (n < 2) {
        /* один кадр: сразу статикой, сжатые байты и декодер больше не нужны */
        const u32 *pix = NULL; int dms = 0;
        bool ok1 = p->apngd ? apng_next(p->apngd, &pix, &dms) : gif_next(p->gif, &pix, &dms);
        if (ok1 && pix) {
            pa_fit(p, pix, sw, sh, p->frames);
            p->have = 1; p->drawn = 0; p->cur = 0; p->curpix = NULL;
            size_t sub = p->srccap + decmem;
            if (p->gif) { gif_close(p->gif); p->gif = NULL; }
            if (p->apngd) { apng_close(p->apngd); p->apngd = NULL; }
            if (p->src) { wipe(p->src, p->srccap); free(p->src); p->src = NULL; p->srclen = p->srccap = 0; }
            s_pabytes = s_pabytes > sub ? s_pabytes - sub : 0;
            p->mem = outb;
            win_log("img: pix anim stream %s %dx%d n=1 (статичный) cell=%dx%d gif=%d stickers=%d",
                    apng ? "apng" : "gif", sw, sh, w, h, gif_count(), sticker_count());
            return true;
        }
        pa_drop(p);
        win_log("img: pix anim stream: первый кадр не декодирован");
        return false;
    }
    win_log("img: pix anim stream %s %dx%d n=%d src=%llu mem=%llu cell=%dx%d gif=%d stickers=%d url=%.70s",
            apng ? "apng" : "gif", sw, sh, n, (unsigned long long)srclen, (unsigned long long)need,
            w, h, gif_count(), sticker_count(), e->url ? e->url : "");
    return true;
done:
    if (gd) gif_close(gd);
    if (ad) apng_close(ad);
    if (fr) free(fr);
    free(del);
    if (src) { wipe(src, srccap); free(src); }
    return false;
}
/* Декодировать кадр p->i (перемотка при откате/цикле) и вписать его в p->frames. */
static bool pa_stream_frame(PixAnim *p) {
    if (!p->gif && !p->apngd) return false;
    int target = p->i;
    if (target < 0 || target >= p->n) return false;
    if (p->cur < 0 || target < p->cur) {
        if (p->apngd) { if (!apng_rewind(p->apngd)) return false; }
        else { if (!gif_rewind(p->gif)) return false; }
        p->cur = -1; p->curpix = NULL;
    }
    while (p->cur < target) {
        const u32 *pix = NULL; int dms = 0;
        bool ok = p->apngd ? apng_next(p->apngd, &pix, &dms) : gif_next(p->gif, &pix, &dms);
        if (!ok || !pix) { p->cur = -1; p->curpix = NULL; return false; }
        p->cur++;
        p->curpix = pix;
    }
    if (!p->curpix) { p->cur = -1; return false; }
    pa_fit(p, p->curpix, p->srw, p->srh, p->frames);
    p->drawn = target;
    p->have = 1;
    return true;
}
/* Готовые байты анимации (D.buf) -> кадры PixAnim. Вызывается из dl_finish. */
static bool pa_decode(Ent *e, bool apng) {
    if (prefs()->stickheavy) return pa_stream_init(e, apng ? 1 : 0);
    int w = e->w, h = e->h;
    if (w < 1 || h < 1) return false;
    int stk = e->panim == 2;                     /* стикер помечен при заявке: URL здесь уже CDN-адрес */
    int cap = (int)(PANIM_ONE / ((size_t)w * (size_t)h * 4));
    if (cap > ANIM_MAX_FRAMES) cap = ANIM_MAX_FRAMES;
    if (cap < 2) return false;
    if (!anim_room(stk != 0)) {                  /* жёсткий предел: 3 гифки / 4 (8) стикеров */
        win_log("img: anim limit stk=%d cnt=%d max=%d gif=%d stickers=%d", stk,
                stk ? sticker_count() : gif_count(), stk ? stick_max() : GIF_MAX, gif_count(), sticker_count());
        return false;
    }
    int stride = 1, total = 0;
    {   /* кадров может быть больше, чем влезает: сначала считаем, потом берём ровно нужное */
        int cntmax = 500;
        if (apng) apng_decode(D.buf, D.len, cntmax, count_frame, &total);
        else gif_decode(D.buf, D.len, cntmax, count_frame, &total);
        if (total > cap) stride = (total + cap - 1) / cap;   /* выборка: все кадры не влезают — берём каждый stride-й */
    }
    int want = total > 0 ? (total + stride - 1) / stride : cap;
    if (want < 1) want = 1;
    if (want > cap) want = cap;
    size_t fbytes = (size_t)w * (size_t)h * 4;
    PixAnim *p = pa_slot((size_t)want * fbytes);
    if (!p) return false;
    memset(p, 0, sizeof *p);
    p->key = e->key;
    p->w = w;
    p->h = h;
    p->n = want;
    p->stk = (u8)stk;
    p->frames = (u32 *)malloc((size_t)want * fbytes);
    p->del = (u16 *)malloc((size_t)want * sizeof(u16));
    if (!p->frames || !p->del) { free(p->frames); free(p->del); memset(p, 0, sizeof *p); return false; }
    s_pabytes += (size_t)want * fbytes;
    int total_log = total;
    PaCtx c = { p, want, 0, stride, 0, 0 };
    int dmax = stride > 1 ? total : cap;          /* при выборке декодировать ВЕСЬ файл, иначе останутся только первые кадры */
    if (dmax > 1000) dmax = 1000;
    bool ok = apng ? apng_decode(D.buf, D.len, dmax, pa_frame, &c)
                   : gif_decode(D.buf, D.len, dmax, pa_frame, &c);
    if (!ok || c.n < 1) { pa_drop(p); return false; }
    s_pabytes -= (size_t)(want - c.n) * fbytes;
    p->n = c.n;
    p->i = 0;
    p->t = now_ms() + p->del[0];
    p->shown_at = now_ms();
    p->gen = s_gen;
    win_log("img: pix anim %dx%d n=%d total=%d stride=%d gif=%d stickers=%d url=%.70s", w, h, c.n, total_log, stride,
            gif_count(), sticker_count(), e->url ? e->url : "");   /* диагностика: растровые кадры анимации готовы */
    return true;
}
/* Живые кадры анимации на экране: пора сменить кадр — разбудить отрисовку. */
static void pa_tick(void) {
    i64 now = now_ms();
    for (int k = 0; k < NPANIM; k++) {
        PixAnim *p = &s_pa[k];
        if (!p->frames || p->n < 2 || p->gen != s_gen || p->dead) continue;
        if (p->t <= now) { if (anim_paint_due(now)) ui_dirty_anim(); return; }
    }
}
static i64 pa_deadline(void) {
    i64 t = INT64_MAX;
    for (int k = 0; k < NPANIM; k++) {
        PixAnim *p = &s_pa[k];
        if (!p->frames || p->n < 2 || p->gen != s_gen || p->dead) continue;
        i64 d = p->t;
        /* Кадр ждёт общего предела перерисовок (anim_paint_due): до него будить цикл нечем,
         * иначе главный цикл крутится с нулевым таймаутом — это и жгло процесс вхолостую,
         * пока на экране есть живая гифка/стикер. */
        if (d < s_anim_paint) d = s_anim_paint;
        if (d < t) t = d;
    }
    return t;
}
/* Растровые кадры анимации для слота: url «st:<id>:<fmt>» или адрес GIF-вложения.
 * IMG_BG_KEEP — dst заполнен, IMG_BG_NONE — ещё качается/нет места (рисовать клетками). */
int img_anim_bgra(const char *url, int aw, int ah, u32 bar, u32 *dst) {
    if (!s_on || !url || !dst || aw < 1 || ah < 1 || aw > BG_REQ_SIDE || ah > BG_REQ_SIDE) return IMG_BG_NONE;
    if ((i64)aw * ah > IMG_ANIM_MAX_PX) return IMG_BG_NONE;   /* крупно (просмотр) — клетками: память того не стоит */
    { static int calls; if ((calls++ % 120) == 0) win_log("anim bgra: call %dx%d", aw, ah); }
    char u[700];
    u64 key;
    bool stk = !strncmp(url, "st:", 3);
    if (stk) {
        u64 sid = (u64)strtoull(url + 3, NULL, 10);
        unsigned fmt = 1;
        const char *cl = strchr(url + 3, ':');
        if (cl) fmt = (unsigned)strtoul(cl + 1, NULL, 10);
        if (!sticker_url(sid, fmt, u, sizeof u)) return IMG_BG_NONE;
        key = fnv(FNV0, u, strlen(u));
    } else if (!att_url(url, aw, ah, true, u, sizeof u, &key)) return IMG_BG_NONE;
    PixAnim *p = pa_find(key, aw, ah);
    { static int calls; if ((calls++ % 120) == 0) win_log("anim bgra: key ok p=%d", p ? 1 : 0); }
    if (!p) {
        Ent *e = find(key, K_BG, aw, ah);
        if (!e) {
            want(key, K_BG, aw, ah, u, 0);
            e = find(key, K_BG, aw, ah);
            if (e) e->panim = stk ? 2 : 1;   /* 2 — стикер: отдельный предел 3/6, не гифка */
            return IMG_BG_NONE;
        }
        e->panim = stk ? 2 : 1;
        e->gen = s_gen;
        if (e->state == ST_READY) { ent_set(e, ST_WANT); e->seen_at = now_ms(); }   /* кадры вытеснены — заново */
        return IMG_BG_NONE;
    }
    p->gen = s_gen;
    p->shown_at = now_ms();
    i64 now = now_ms();
    if (p->t <= now) {
        if (p->stream && p->t < now - 1000) p->t = now;   /* долго не показывали: не догонять сотней кадров */
        int guard = 0;
        do {
            int d = p->del[p->i];
            if (d < 20) d = 100;
            p->t += d;
            p->i = (p->i + 1) % p->n;
        } while (p->t <= now && ++guard < p->n * 4);
        if (p->t <= now) p->t = now + 100;
    }
    if (p->stream && !p->dead && (!p->have || p->drawn != p->i)) {
        if (!pa_stream_frame(p)) {
            p->dead = 1;
            win_log("img: pix anim stream %s decode fail n=%d i=%d -> заморозка", p->apng ? "apng" : "gif", p->n, p->i);
        }
    }
    const u32 *src = p->stream ? p->frames : p->frames + (size_t)p->i * (size_t)p->w * (size_t)p->h;
    u32 bg = bar & 0xffffffu;
    u32 bgo = 0xff000000u | bg;
    int br = (int)((bg >> 16) & 255), bgg = (int)((bg >> 8) & 255), bb = (int)(bg & 255);
    for (int q = 0; q < p->w * p->h; q++) {
        u32 v = src[q];
        unsigned a = v >> 24;
        if (a == 255) { dst[q] = v | 0xff000000u; continue; }   /* непрозрачный пиксель (GIF — почти все) */
        if (!a) { dst[q] = bgo; continue; }                     /* прозрачный — сразу фон */
        unsigned r = (v >> 16) & 255, g = (v >> 8) & 255, b = v & 255;
        r = (r * a + (unsigned)br * (255 - a)) / 255;
        g = (g * a + (unsigned)bgg * (255 - a)) / 255;
        b = (b * a + (unsigned)bb * (255 - a)) / 255;
        dst[q] = 0xff000000u | (r << 16) | (g << 8) | b;
    }
    return IMG_BG_KEEP;
}
/* Давно не показанные растровые кадры анимаций — вон (зовётся из img_frame). */
static void pa_expire(void) {
    i64 now = now_ms();
    bool eco = prefs()->eco;
    for (int k = 0; k < NPANIM; k++) {
        PixAnim *p = &s_pa[k];
        if (p->frames && p->gen != s_gen && (eco || now - p->shown_at >= BG_KEEP_MS)) pa_drop(p);
    }
}

/* Тик анимации: кадр сменился -> слой мелкой сетки пересылается заново (его подпись содержит номер
 * кадра — emit_fine шлёт img_anim_seq). Бьём не чаще 10 раз в секунду: дёшево и достаточно плавно.
 * Кадр двигается только у картинок, которые были на экране в этом кадре (gen == s_gen): уехавшая
 * с экрана гифка замирает и не будит цикл каждые 100 мс. */
static void anim_tick(void) {
    i64 now = now_ms();
    bool dirty = false;
    FOR_ACT(e) {
        if (e->state != ST_READY || !e->anim || e->animn < 2 || !visible(e)) continue;
        if (now < e->anim_t) continue;
        e->animi = (u16)((e->animi + 1) % e->animn);
        i64 step = e->adel[e->animi];
        if (step < 20) step = 100;               /* не штормить: 100 мс — максимум 10 кадров в секунду */
        e->anim_t += step;
        if (e->anim_t < now) e->anim_t = now + step;   /* спящий ПК: догнать без скачка вперёд */
        dirty = true;
    }
    pa_tick();
    if (dirty) ui_dirty();
}
/* Ближайший момент смены кадра (INT64_MAX — анимаций на экране нет). */
static i64 anim_deadline(void) {
    i64 t = INT64_MAX;
    FOR_ACT(e) {
        if (e->state == ST_READY && e->anim && e->animn > 1 && visible(e) && e->anim_t < t) t = e->anim_t;
    }
    return t;
}

static void dl_finish(CURLcode rc) {
    Ent *e = D.ent;
    long status = 0;
    if (D.e) curl_easy_getinfo(D.e, CURLINFO_RESPONSE_CODE, &status);   /* нужен и при частичной загрузке */
    if (e && !e->txt) {
        /* Тяжёлую анимацию помечаем и здесь: libcurl мог оборвать её по CURLOPT_MAXFILESIZE_LARGE
         * ещё до первого write, и тогда write-проверка не сработает — лента осталась бы без плашки. */
        const char *hu = e->url;
        if (hu && (ent_flags(e) & UF_HURL)) {
            curl_off_t hcl = -1;
            if (D.e) curl_easy_getinfo(D.e, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &hcl);
            if (hcl > (curl_off_t)ent_anim_dl_max(e) || rc == CURLE_FILESIZE_EXCEEDED) {
                if (!heavy_has(e->key)) {
                    heavy_add_ent(e, e->key);
                    win_log("img: heavy %lldКБ -> не скачивается url=%.80s", (long long)(hcl > 0 ? hcl >> 10 : 0), hu);
                } else heavy_add_ent(e, e->key);
            }
        }
    }
    if (e && e->txt) {                         /* текстовое вложение: сохранить первые байты для превью */
        if (status == 200 && D.len > 0 && (rc == CURLE_OK || D.over)) {
            TxtEnt *t = txt_slot();
            size_t n = D.len > TXT_MAX ? TXT_MAX : D.len;
            t->p = (char *)malloc(n + 1);
            if (t->p) {
                memcpy(t->p, D.buf, n);
                t->p[n] = 0;
                t->n = n;
                t->key = e->key;
                curl_off_t cl = -1;
                curl_easy_getinfo(D.e, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &cl);
                t->size = cl > 0 ? (long)cl : (long)n;
                t->trunc = cl > 0 ? (curl_off_t)n < cl : D.over;
                t->shown_at = now_ms();
            }
            ent_set(e, ST_READY);
        } else dl_fail(e, 60000);
        dl_end();
        ui_dirty();
        return;
    }
    bool ok = false;
    if (status == 200 && !D.over && D.len >= 4) {
        if (e->lrp) {                           /* живой растр Lottie: разобрать сцену, кадры по требованию */
            int aw = e->w, ah = e->h;
            int maxf = LIVE_MAXF;
            int cap = (int)(LIVE_PER_BYTES / ((i64)aw * ah * 4));   /* кадры целиком: не больше бюджета */
            if (maxf > cap) maxf = cap;
            if (maxf < 4) maxf = 4;
            {   /* живые Lottie — тот же предел, что и растровые стикеры: 4 (8 с оптимизацией) */
                int cnt = sticker_count();
                if (!anim_room(true)) {
                    win_log("img: lottie limit cnt=%d max=%d -> отказ", cnt, stick_max());
                    dl_end();
                    dl_fail(e, 600000);
                    return;
                }
                win_log("img: lottie room cnt=%d max=%d", cnt, stick_max());
            }
            LottieRun *r = lottie_run_begin((const char *)D.buf, D.len, aw, ah, maxf);
            dl_end();                           /* затирает скачанные байты (сцена уже своя) */
            if (r) {
                e->lrun = r;
                e->lfi = 0;
                e->lft = 0;
                ent_set(e, ST_READY);
                ui_dirty();
                win_log("img: lottie live %dx%d кадров=%d", aw, ah, lottie_run_count(r));
            } else dl_fail(e, 60000);
            return;
        }
        if (e->panim) {                        /* растровые кадры анимации для слота окна */
            bool apng = D.len >= 8 && D.buf[0] == 0x89 && !memcmp(D.buf + 1, "PNG", 3);
            bool anim = apng || (D.len >= 6 && !memcmp(D.buf, "GIF8", 4));
            bool done = anim && pa_decode(e, apng);
            dl_end();                           /* затирает скачанные байты */
            if (done) {
                ent_set(e, ST_READY);
                ui_dirty();
            } else dl_fail(e, 600000);          /* клеточная версия живёт отдельной записью; длинную гифку не долбить */
            return;
        }
        if (e->kind == K_BG) {                  /* растр просмотра: пиксели вместо клеток */
            u32 *pix = NULL;
            int pw = 0, ph = 0;
            int rqw = e->w, rqh = e->h;         /* что заказывали (диагностика) */
            bool orig = e->orig != 0;
            ok = img_decode_any_bgra(D.buf, D.len, &pix, &pw, &ph);
            if (ok && orig && (i64)pw * ph > BG_REQ_MAXPX) {   /* метаданные соврали: оригинал не влезает в бюджет */
                wipe(pix, (size_t)pw * ph * 4);
                free(pix);
                pix = NULL;
                ok = false;
            }
            if (ok) {                           /* диагностика: размер полученного растра (без записи файлов) */
                win_log("img: bgv got %dx%d req %dx%d bytes=%llu%s", pw, ph, rqw, rqh,
                        (unsigned long long)D.len, orig ? " orig" : "");
            }
            if (!ok && orig && e->url) {        /* оригинал не отдали/не разобрали — обычная JPEG-копия прокси */
                char *nu = bg_proxy_url(e->url, rqw, rqh);
                if (nu) {
                    free(e->url);
                    e->url = nu;
                    ent_url_cache(e);
                    e->orig = 0;
                    e->up = (u16)(e->w > e->h ? e->w : e->h);   /* заказ этого размера уже был: повтор не просит оригинал снова */
                    ent_set(e, ST_WANT);
                    e->seen_at = now_ms();
                    dl_end();                   /* затирает скачанные байты */
                    win_log("img: orig не разобран -> proxy %dx%d", rqw, rqh);
                    return;
                }
            }
            dl_end();                           /* затирает скачанные байты */
            if (ok) {
                e->w = (u16)pw;                 /* присланное может отличаться от запрошенного */
                e->h = (u16)ph;
                put_ready_pix(e, pix);
                ui_dirty();
                return;
            }
            free(pix);
        } else {
            char surl[200];
            snprintf(surl, sizeof surl, "%s", e->url ? e->url : "");
            bool stk = strstr(surl, "/stickers/") != NULL;
            e->astk = stk ? 1 : 0;               /* стикер или обычная гифка — для общего предела кадров */
            if (D.len >= 6 && !memcmp(D.buf, "GIF8", 4)) ok = dl_anim(e, 0);            /* GIF: кадры */
            else if (D.len >= 8 && D.buf[0] == 0x89 && !memcmp(D.buf + 1, "PNG", 3) && stk)
                ok = dl_anim(e, 2);             /* APNG-стикер: кадры из PNG-потока */
            else if (D.buf[0] == '{' && strstr(surl, ".json")) {   /* Lottie-стикер: по кадру за тик */
                if (dl_lottie_begin(e)) { dl_end(); return; }
                if (LR.run) {                   /* рендер уже идёт: подождать очереди, это не неудача */
                    ent_set(e, ST_WANT);
                    e->seen_at = now_ms() + 1000;   /* eligible — через паузу загрузки после этого */
                    dl_end();
                    return;
                }
                ok = false;
            } else {
                ImgCell *cells = malloc(sizeof(ImgCell) * e->w * e->h);
                bool was = s_pixels;
                s_pixels = e->px;                /* режим зафиксирован при запросе: слой окна — пиксели, клетка — ASCII */
                ok = cells && img_decode(D.buf, D.len, e->w, e->h, cells);
                s_pixels = was;
                if (ok) put_ready(e, cells);
                else free(cells);
                if (e->kind == K_AV) win_log("img: av got %dx%d px=%d len=%llu dec=%d state=%d w=%d h=%d", e->w, e->h, (int)e->px,
                                             (unsigned long long)D.len, (int)ok, e->state, e->w, e->h);
            }
            dl_end();                            /* затирает скачанные байты */
            if (ok) {
                if (stk) win_log("img: stk ok w=%d h=%d url=%.120s", e->w, e->h, surl);   /* диагностика: стикер дорисован */
                ui_dirty();
                return;
            }
        }
    } else dl_end();
    /* Прокси отверг запрос (не 200; нет связи — status 0, туда не попадаем). Если в адресе всё же
     * остался отвергнутый параметр quality=100 — один раз убрать его и повторить без памяти о неудаче;
     * вторая неудача — обычная пауза (ключ считается от пути — кэш не портится). */
    if (status > 0 && status != 200 && e->url) {
        char *q = strstr(e->url, "&quality=100");
        if (q) {
            memmove(q, q + 12, strlen(q + 12) + 1);
            ent_url_cache(e);
            ent_set(e, ST_WANT);                /* снова в очередь сразу, без памяти о неудаче */
            return;
        }
        /* Прокси отверг format=gif (415/400: например, спойлер-вложение или файл не конвертируется) —
         * один раз повторяем как JPEG первого кадра (format=jpeg по размеру клеток): картинка будет
         * статичной, но видимой; вторая неудача — обычная пауза. После замены format=gif в адресе
         * больше нет, зациклиться нельзя. */
        char *g = e->url ? strstr(e->url, "format=gif") : NULL;
        if (g && (status == 415 || status == 400)) {
            int pw = 0, ph = 0;
            att_px(e->w, e->h, 0, 0, &pw, &ph);  /* тот же размер, что заказывали бы превью */
            char add[64];
            int an = snprintf(add, sizeof add, "format=jpeg&width=%d&height=%d", pw, ph);
            size_t glen = strlen("format=gif"), oldtail = strlen(g + glen);
            size_t tail = !strncmp(g + glen, "&width=", 7) ? 0 : oldtail;   /* наш хвост размера заменяем целиком */
            char *nu = realloc(e->url, (size_t)(g - e->url) + (size_t)an + tail + 1);
            if (nu) {
                e->url = nu;
                g = strstr(e->url, "format=gif");   /* после realloc указатель мог сдвинуться */
                memcpy(g, add, (size_t)an);
                memmove(g + an, g + glen + (oldtail - tail), tail + 1);
                ent_url_cache(e);
                ent_set(e, ST_WANT);            /* повтор сразу, без памяти о неудаче */
                win_log("img: gif отверг st=%ld -> jpeg-повтор url=%.170s", status, e->url);
                return;
            }
        }
    }
    if (e->orig && status > 0 && e->url) {      /* оригинал не отдан (403/404/415) — запасной путь: JPEG-копия прокси */
        char *nu = bg_proxy_url(e->url, e->w, e->h);
        if (nu) {
            free(e->url);
            e->url = nu;
            ent_url_cache(e);
            e->orig = 0;
            e->up = (u16)(e->w > e->h ? e->w : e->h);   /* заказ этого размера уже был: повтор не просит оригинал снова */
            ent_set(e, ST_WANT);
            e->seen_at = now_ms();
            win_log("img: orig st=%ld -> proxy %dx%d", status, e->w, e->h);
            return;
        }
    }
    /* нет связи — повтор через 30 с; ответ есть, но не картинка — картинки/превью 10 мин, аватары и значки 30 с */
    if (status != 200 || !ok) win_log("img: fail st=%ld ok=%d kind=%d url=%.170s", status, ok, e->kind, e->url ? e->url : "-");
    dl_fail(e, fail_penalty(e, status));
}

/* Ближайший срок пробуждения по таймерам curl (не позже 1 с — страховка), не позже t. */
static i64 dl_wake_at(i64 t) {
    long ms = -1;
    if (D.m) curl_multi_timeout(D.m, &ms);
    if (ms < 0 || ms > 1000) ms = 1000;
    i64 a = now_ms() + ms;
    return a < t ? a : t;
}
/* Ближайший срок закрытия простаивающего multi, если он раньше t. */
static i64 dl_idle_at(i64 t) {
    return D.m && D.idle_at && D.idle_at < t ? D.idle_at : t;
}

void img_service(void) {
    if (!s_on) return;
#ifndef ASTRA_DIAG_PREFIX
    if (!gb_hidden()) {                          /* скрытое окно: не тикаем анимации (CPU/батарея) */
        anim_tick();                             /* кадры GIF/стикеров: смена кадра -> ui_dirty */
        if (gb_active()) {                       /* окно не в фокусе (перекрыто игрой): живой Lottie не тикаем */
            live_tick();                         /* живой растр Lottie: пора менять кадр -> ui_dirty */
            lrun_tick();                         /* Lottie: один кадр за тик, без долгой блокировки */
        }
    }
#else
    anim_tick();
    live_tick();
    lrun_tick();
#endif
    if (s_scroll_pend && now_ms() >= s_scroll_until) {   /* листание кончилось: показать то, что догрузится */
        s_scroll_pend = false;
        ui_dirty();
    }
    dl_route_check();                            /* смена маршрута: кэш соединений старого не держим */
    dl_start();                                  /* занять свободные слоты */
    if (!D.m) return;
    if (dl_active() == 0) {                      /* простаивающий multi с кэшем соединений (keep-alive/DNS/TLS)
                                                  * держим DL_IDLE_KEEP_MS — новые загрузки идут по готовым соединениям */
        dl_fds_drop_all();
        i64 now = now_ms();
        if (!D.idle_at) D.idle_at = now + DL_IDLE_KEEP_MS;
        else if (now >= D.idle_at) dl_multi_close();
        return;
    }
    D.idle_at = 0;
#ifdef _WIN32
    for (int i = 0; i < D.nfd; i++) WSAResetEvent((WSAEVENT)D.fd[i].wev);
#endif
    int running = 0;
    curl_multi_perform(D.m, &running);
    CURLMsg *m;
    int left;
    while ((m = curl_multi_info_read(D.m, &left))) {
        if (m->msg != CURLMSG_DONE) continue;
        DlSlot *s = NULL;
        for (int i = 0; i < DL_PAR; i++) if (D.sl[i].ent && D.sl[i].e == m->easy_handle) { s = &D.sl[i]; break; }
        if (!s) continue;
        long st = 0, nc = -1;
        curl_easy_getinfo(s->e, CURLINFO_RESPONSE_CODE, &st);
        curl_easy_getinfo(s->e, CURLINFO_NUM_CONNECTS, &nc);   /* 0 — соединение взято из кэша multi */
        win_log("img: dl done kind=%d %dx%d dt=%lldms bytes=%zu st=%ld nc=%ld rc=%d url=%.110s",
                s->ent->kind, s->ent->w, s->ent->h, (long long)(now_ms() - s->t0), s->len, st, nc,
                (int)m->data.result, s->ent->url ? s->ent->url : "-");
        /* разобрать завершённую загрузку из рабочей копии D; её слот свободен сразу (dl_end закроет хэндл) */
        D.e = s->e;
        D.ent = s->ent;
        D.buf = s->buf;
        D.len = s->len;
        D.cap = s->cap;
        D.over = s->over;
        memset(s, 0, sizeof *s);
        dl_finish(m->data.result);
    }
    dl_start();                                  /* освободившиеся слоты — следующую загрузку сразу */
    if (dl_active() == 0) {                      /* всё закончилось в этом обороте: таймер простоя — сейчас */
        dl_fds_drop_all();
        if (!D.idle_at) D.idle_at = now_ms() + DL_IDLE_KEEP_MS;
    } else {
        dl_fds_refresh();
    }
}

int img_waitables(Waitable *out, int max) {
    int n = 0;
    for (int i = 0; i < D.nfd && n < max; i++) {
#ifdef _WIN32
        out[n++] = (Waitable){ (intptr_t)D.fd[i].wev, W_IN };
#else
        out[n++] = (Waitable){ (intptr_t)D.fd[i].s, D.fd[i].ev };
#endif
    }
    return n;
}

i64 img_next_wake(void) {
    if (!s_on) return INT64_MAX;
#ifndef ASTRA_DIAG_PREFIX
    if (gb_hidden()) {                           /* скрыто/свёрнуто: анимации не нужны, только докачка */
        if (dl_active()) return dl_wake_at(INT64_MAX);
        return dl_idle_at(INT64_MAX);
    }
    bool act = gb_active();                      /* не в фокусе: Lottie не будим, GIF/стикеры живут */
#else
    bool act = true;
#endif
    if (LR.run && act) return now_ms() + 1;      /* идёт раскадровка Lottie: будим цикл на следующий кадр */
    i64 t = anim_deadline();                     /* анимация живёт и без сети: кадр обязан смениться */
    if (act) {
        i64 lt = live_deadline();                /* живой растр Lottie: следующая смена кадра */
        if (lt < t) t = lt;
    }
    i64 pt = pa_deadline();                      /* растровые кадры APNG/GIF: следующая смена */
    if (pt < t) t = pt;
    if (s_scroll_pend && s_scroll_until < t) t = s_scroll_until;   /* разбудить цикл к концу листания */
    if (dl_active()) return dl_wake_at(t);       /* сокеты ждём напрямую (img_waitables), таймеры curl — сроком */
    t = dl_idle_at(t);                           /* срок закрытия простаивающего multi */
    if (!route()) return t;                      /* ждём VLESS (он разбудит цикл) */
    /* Листание: загрузки придерживаются (dl_start), поэтому сроки «пора начинать» — не повод
     * крутить цикл с нулевым таймаутом. Разбудит конец удержания (s_scroll_until выше). */
    if (!scroll_waiting(now_ms()))
    FOR_ACT(e)                                   /* ближайший конец паузы видимой картинки */
        if (e->state == ST_WANT && visible(e) && e->seen_at + LOAD_DELAY_MS < t)
            t = e->seen_at + LOAD_DELAY_MS;
    return t;                                   /* INT64_MAX: будить нечем (срок простоя учтён выше) */
}

void img_forget(void) {
    dl_fds_drop_all();                           /* сокеты — из ожидания до закрытия хэндлов */
    for (int i = 0; i < DL_PAR; i++) {
        DlSlot *s = &D.sl[i];
        if (s->e) {
            if (D.m) curl_multi_remove_handle(D.m, s->e);
            curl_easy_cleanup(s->e);
        }
        if (s->buf) { wipe(s->buf, s->cap); free(s->buf); }
        memset(s, 0, sizeof *s);
    }
    dl_end();
    dl_multi_close();
    FOR_ACT(e) ent_free(e);
    for (int i = 0; i < NPANIM; i++) if (s_pa[i].frames) pa_drop(&s_pa[i]);
    memset(s_act, 0, sizeof s_act);
    s_nact = 0;
    s_want_n = 0;
    s_bytes = 0;
    s_anbytes = 0;
    s_bgbytes = 0;
    s_gen = 0;
    s_frames = false;
    memset(s_fail, 0, sizeof s_fail);
    s_nfail = 0;
}

/* Освободить тяжёлые буферы без выхода: растры класса BGRA (Ent->pix — главный источник памяти,
 * до BG_KEEP_BYTES). all — всё подряд (окно скрыто в трее / выход): невидимыми считаются все;
 * иначе — то, что не на экране (gen != s_gen) и не показывалось BG_KEEP_MS: окно кэша картинок
 * в чате (2-3 мин) соблюдается и здесь, видимое не мигнёт.
 * Лёгкие ASCII-клетки (аватары K_AV, K_PV) остаются в кэше — они копейки. Безопасно: ent_free
 * проверяет указатели, затирает память перед free, обнуляет запись и гасит незавершённую загрузку
 * (dl_end); state после освобождения — ST_FREE, следующий запрос качает картинку заново. */
void img_mem_free(bool all) {
    i64 now = now_ms();
    bool eco = prefs()->eco;
    if (all) for (int k = 0; k < NPANIM; k++) if (s_pa[k].frames) pa_drop(&s_pa[k]);   /* потоковые анимации: файл+декодер тоже тяжёлые */
    FOR_ACT(e) {
        if (!all) {
            if (e->kind != K_BG) continue;
            if (e->gen == s_gen || (!eco && now - e->shown_at < BG_KEEP_MS)) continue;   /* на экране или в окне 2-3 мин — оставить */
        }
        ent_free(e);                             /* all: и лёгкие клетки/кадры анимаций — всё вон */
    }
}

size_t img_cache_bytes(void) { return s_bytes; }

/* ======================= самопроверка (без сети) ======================= */
/* Тестовые JPEG 16x16 (4:4:4, четверти: красная, зелёная / синяя, белая), то же прогрессивное,
 * и серый градиент 32x8. Сделаны кодировщиком libjpeg-turbo 3.2.1. */
static const uint8_t T_RGB16[638] = {
    0xff,0xd8,0xff,0xdb,0x00,0x43,0x00,0x03,0x02,0x02,0x03,0x02,0x02,0x03,0x03,0x03,
    0x03,0x04,0x03,0x03,0x04,0x05,0x08,0x05,0x05,0x04,0x04,0x05,0x0a,0x07,0x07,0x06,
    0x08,0x0c,0x0a,0x0c,0x0c,0x0b,0x0a,0x0b,0x0b,0x0d,0x0e,0x12,0x10,0x0d,0x0e,0x11,
    0x0e,0x0b,0x0b,0x10,0x16,0x10,0x11,0x13,0x14,0x15,0x15,0x15,0x0c,0x0f,0x17,0x18,
    0x16,0x14,0x18,0x12,0x14,0x15,0x14,0xff,0xdb,0x00,0x43,0x01,0x03,0x04,0x04,0x05,
    0x04,0x05,0x09,0x05,0x05,0x09,0x14,0x0d,0x0b,0x0d,0x14,0x14,0x14,0x14,0x14,0x14,
    0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,
    0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,
    0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0xff,0xc0,0x00,0x11,
    0x08,0x00,0x10,0x00,0x10,0x03,0x01,0x11,0x00,0x02,0x11,0x01,0x03,0x11,0x01,0xff,
    0xc4,0x00,0x1f,0x00,0x00,0x01,0x05,0x01,0x01,0x01,0x01,0x01,0x01,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0a,0x0b,
    0xff,0xc4,0x00,0xb5,0x10,0x00,0x02,0x01,0x03,0x03,0x02,0x04,0x03,0x05,0x05,0x04,
    0x04,0x00,0x00,0x01,0x7d,0x01,0x02,0x03,0x00,0x04,0x11,0x05,0x12,0x21,0x31,0x41,
    0x06,0x13,0x51,0x61,0x07,0x22,0x71,0x14,0x32,0x81,0x91,0xa1,0x08,0x23,0x42,0xb1,
    0xc1,0x15,0x52,0xd1,0xf0,0x24,0x33,0x62,0x72,0x82,0x09,0x0a,0x16,0x17,0x18,0x19,
    0x1a,0x25,0x26,0x27,0x28,0x29,0x2a,0x34,0x35,0x36,0x37,0x38,0x39,0x3a,0x43,0x44,
    0x45,0x46,0x47,0x48,0x49,0x4a,0x53,0x54,0x55,0x56,0x57,0x58,0x59,0x5a,0x63,0x64,
    0x65,0x66,0x67,0x68,0x69,0x6a,0x73,0x74,0x75,0x76,0x77,0x78,0x79,0x7a,0x83,0x84,
    0x85,0x86,0x87,0x88,0x89,0x8a,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0xa2,
    0xa3,0xa4,0xa5,0xa6,0xa7,0xa8,0xa9,0xaa,0xb2,0xb3,0xb4,0xb5,0xb6,0xb7,0xb8,0xb9,
    0xba,0xc2,0xc3,0xc4,0xc5,0xc6,0xc7,0xc8,0xc9,0xca,0xd2,0xd3,0xd4,0xd5,0xd6,0xd7,
    0xd8,0xd9,0xda,0xe1,0xe2,0xe3,0xe4,0xe5,0xe6,0xe7,0xe8,0xe9,0xea,0xf1,0xf2,0xf3,
    0xf4,0xf5,0xf6,0xf7,0xf8,0xf9,0xfa,0xff,0xc4,0x00,0x1f,0x01,0x00,0x03,0x01,0x01,
    0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0x01,0x02,0x03,
    0x04,0x05,0x06,0x07,0x08,0x09,0x0a,0x0b,0xff,0xc4,0x00,0xb5,0x11,0x00,0x02,0x01,
    0x02,0x04,0x04,0x03,0x04,0x07,0x05,0x04,0x04,0x00,0x01,0x02,0x77,0x00,0x01,0x02,
    0x03,0x11,0x04,0x05,0x21,0x31,0x06,0x12,0x41,0x51,0x07,0x61,0x71,0x13,0x22,0x32,
    0x81,0x08,0x14,0x42,0x91,0xa1,0xb1,0xc1,0x09,0x23,0x33,0x52,0xf0,0x15,0x62,0x72,
    0xd1,0x0a,0x16,0x24,0x34,0xe1,0x25,0xf1,0x17,0x18,0x19,0x1a,0x26,0x27,0x28,0x29,
    0x2a,0x35,0x36,0x37,0x38,0x39,0x3a,0x43,0x44,0x45,0x46,0x47,0x48,0x49,0x4a,0x53,
    0x54,0x55,0x56,0x57,0x58,0x59,0x5a,0x63,0x64,0x65,0x66,0x67,0x68,0x69,0x6a,0x73,
    0x74,0x75,0x76,0x77,0x78,0x79,0x7a,0x82,0x83,0x84,0x85,0x86,0x87,0x88,0x89,0x8a,
    0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0xa2,0xa3,0xa4,0xa5,0xa6,0xa7,0xa8,
    0xa9,0xaa,0xb2,0xb3,0xb4,0xb5,0xb6,0xb7,0xb8,0xb9,0xba,0xc2,0xc3,0xc4,0xc5,0xc6,
    0xc7,0xc8,0xc9,0xca,0xd2,0xd3,0xd4,0xd5,0xd6,0xd7,0xd8,0xd9,0xda,0xe2,0xe3,0xe4,
    0xe5,0xe6,0xe7,0xe8,0xe9,0xea,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,0xf9,0xfa,0xff,
    0xda,0x00,0x0c,0x03,0x01,0x00,0x02,0x11,0x03,0x11,0x00,0x3f,0x00,0xf9,0xd2,0xbf,
    0x0c,0x3f,0xd5,0x33,0xec,0x6a,0xfc,0x48,0xff,0x00,0x98,0xf3,0xf2,0xf2,0xbf,0xe8,
    0xcc,0xfe,0xe5,0x3f,0xa5,0xba,0xff,0x00,0x2b,0x0f,0xb8,0x3f,0xff,0xd9,
};
static const uint8_t T_PROG16[520] = {
    0xff,0xd8,0xff,0xdb,0x00,0x43,0x00,0x03,0x02,0x02,0x03,0x02,0x02,0x03,0x03,0x03,
    0x03,0x04,0x03,0x03,0x04,0x05,0x08,0x05,0x05,0x04,0x04,0x05,0x0a,0x07,0x07,0x06,
    0x08,0x0c,0x0a,0x0c,0x0c,0x0b,0x0a,0x0b,0x0b,0x0d,0x0e,0x12,0x10,0x0d,0x0e,0x11,
    0x0e,0x0b,0x0b,0x10,0x16,0x10,0x11,0x13,0x14,0x15,0x15,0x15,0x0c,0x0f,0x17,0x18,
    0x16,0x14,0x18,0x12,0x14,0x15,0x14,0xff,0xdb,0x00,0x43,0x01,0x03,0x04,0x04,0x05,
    0x04,0x05,0x09,0x05,0x05,0x09,0x14,0x0d,0x0b,0x0d,0x14,0x14,0x14,0x14,0x14,0x14,
    0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,
    0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,
    0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0x14,0xff,0xc2,0x00,0x11,
    0x08,0x00,0x10,0x00,0x10,0x03,0x01,0x11,0x00,0x02,0x11,0x01,0x03,0x11,0x01,0xff,
    0xc4,0x00,0x16,0x00,0x01,0x01,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x07,0x08,0x09,0xff,0xc4,0x00,0x18,0x01,0x00,0x03,0x01,0x01,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x06,0x08,0x09,0x05,
    0x07,0xff,0xda,0x00,0x0c,0x03,0x01,0x00,0x02,0x10,0x03,0x10,0x00,0x00,0x01,0x39,
    0x05,0x6a,0x58,0xc2,0x66,0x3c,0xbd,0x46,0x7b,0x9e,0x96,0xaa,0xdb,0x9f,0xff,0xc4,
    0x00,0x14,0x10,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x20,0xff,0xda,0x00,0x08,0x01,0x01,0x00,0x01,0x05,0x02,0x1f,0xff,
    0xc4,0x00,0x14,0x11,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x20,0xff,0xda,0x00,0x08,0x01,0x03,0x01,0x01,0x3f,0x01,0x1f,
    0xff,0xc4,0x00,0x14,0x11,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x20,0xff,0xda,0x00,0x08,0x01,0x02,0x01,0x01,0x3f,0x01,
    0x1f,0xff,0xc4,0x00,0x14,0x10,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x20,0xff,0xda,0x00,0x08,0x01,0x01,0x00,0x06,0x3f,
    0x02,0x1f,0xff,0xc4,0x00,0x14,0x10,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x20,0xff,0xda,0x00,0x08,0x01,0x01,0x00,0x01,
    0x3f,0x21,0x1f,0xff,0xda,0x00,0x0c,0x03,0x01,0x00,0x02,0x00,0x03,0x00,0x00,0x00,
    0x10,0xf5,0x4f,0xff,0xc4,0x00,0x14,0x11,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x20,0xff,0xda,0x00,0x08,0x01,0x03,0x01,
    0x01,0x3f,0x10,0x1f,0xff,0xc4,0x00,0x14,0x11,0x01,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x20,0xff,0xda,0x00,0x08,0x01,0x02,
    0x01,0x01,0x3f,0x10,0x1f,0xff,0xc4,0x00,0x14,0x10,0x01,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x20,0xff,0xda,0x00,0x08,0x01,
    0x01,0x00,0x01,0x3f,0x10,0x1f,0xff,0xd9,
};
static const uint8_t T_GRAY32x8[344] = {
    0xff,0xd8,0xff,0xdb,0x00,0x43,0x00,0x03,0x02,0x02,0x03,0x02,0x02,0x03,0x03,0x03,
    0x03,0x04,0x03,0x03,0x04,0x05,0x08,0x05,0x05,0x04,0x04,0x05,0x0a,0x07,0x07,0x06,
    0x08,0x0c,0x0a,0x0c,0x0c,0x0b,0x0a,0x0b,0x0b,0x0d,0x0e,0x12,0x10,0x0d,0x0e,0x11,
    0x0e,0x0b,0x0b,0x10,0x16,0x10,0x11,0x13,0x14,0x15,0x15,0x15,0x0c,0x0f,0x17,0x18,
    0x16,0x14,0x18,0x12,0x14,0x15,0x14,0xff,0xc0,0x00,0x0b,0x08,0x00,0x08,0x00,0x20,
    0x01,0x01,0x11,0x00,0xff,0xc4,0x00,0x1f,0x00,0x00,0x01,0x05,0x01,0x01,0x01,0x01,
    0x01,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x01,0x02,0x03,0x04,0x05,0x06,
    0x07,0x08,0x09,0x0a,0x0b,0xff,0xc4,0x00,0xb5,0x10,0x00,0x02,0x01,0x03,0x03,0x02,
    0x04,0x03,0x05,0x05,0x04,0x04,0x00,0x00,0x01,0x7d,0x01,0x02,0x03,0x00,0x04,0x11,
    0x05,0x12,0x21,0x31,0x41,0x06,0x13,0x51,0x61,0x07,0x22,0x71,0x14,0x32,0x81,0x91,
    0xa1,0x08,0x23,0x42,0xb1,0xc1,0x15,0x52,0xd1,0xf0,0x24,0x33,0x62,0x72,0x82,0x09,
    0x0a,0x16,0x17,0x18,0x19,0x1a,0x25,0x26,0x27,0x28,0x29,0x2a,0x34,0x35,0x36,0x37,
    0x38,0x39,0x3a,0x43,0x44,0x45,0x46,0x47,0x48,0x49,0x4a,0x53,0x54,0x55,0x56,0x57,
    0x58,0x59,0x5a,0x63,0x64,0x65,0x66,0x67,0x68,0x69,0x6a,0x73,0x74,0x75,0x76,0x77,
    0x78,0x79,0x7a,0x83,0x84,0x85,0x86,0x87,0x88,0x89,0x8a,0x92,0x93,0x94,0x95,0x96,
    0x97,0x98,0x99,0x9a,0xa2,0xa3,0xa4,0xa5,0xa6,0xa7,0xa8,0xa9,0xaa,0xb2,0xb3,0xb4,
    0xb5,0xb6,0xb7,0xb8,0xb9,0xba,0xc2,0xc3,0xc4,0xc5,0xc6,0xc7,0xc8,0xc9,0xca,0xd2,
    0xd3,0xd4,0xd5,0xd6,0xd7,0xd8,0xd9,0xda,0xe1,0xe2,0xe3,0xe4,0xe5,0xe6,0xe7,0xe8,
    0xe9,0xea,0xf1,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,0xf9,0xfa,0xff,0xda,0x00,0x08,
    0x01,0x01,0x00,0x00,0x3f,0x00,0xfc,0xf5,0xf8,0x69,0xd6,0x2f,0xc2,0xbe,0xb0,0xf8,
    0x69,0xff,0x00,0x2c,0x7f,0x0a,0xfa,0xbf,0xe1,0xa7,0xfc,0xb1,0xfc,0x2b,0xeb,0x0f,
    0x86,0x9f,0xf2,0xcb,0xf0,0xaf,0xff,0xd9,
};

static bool cells_ascii(const ImgCell *c, int n) {
    for (int i = 0; i < n; i++) if (c[i].ch < 0x20 || c[i].ch > 0x7E) return false;
    return true;
}
/* Средний видимый цвет частей [from, to) клетки (смесь символа и фона по таблице закраски). */
static void seen(const ImgCell *c, int from, int to, double out[3]) {
    static const u8 black[3] = { 0, 0, 0 };
    double p[3];
    out[0] = out[1] = out[2] = 0;
    for (int i = from; i < to; i++) {
        cell_part(c, i, black, p);
        for (int k = 0; k < 3; k++) out[k] += p[k] / (to - from);
    }
}
static u32 rnd(u32 *s) { *s ^= *s << 13; *s ^= *s >> 17; *s ^= *s << 5; return *s; }
static int sof_at(const u8 *p, size_t n) {
    for (size_t i = 2; i + 9 < n; i++) if (p[i] == 0xFF && (p[i + 1] == 0xC0 || p[i + 1] == 0xC2)) return (int)i;
    return -1;
}

/* Временная клеточная анимация для проверки пределов: своя запись s_e, кадры 2 x (4x4). */
static Ent *lim_ent(Ent *e, u8 stk, u32 gen) {
    ent_free(e);
    ent_set(e, ST_READY);
    e->w = 4;
    e->h = 4;
    e->animn = 2;
    e->anim = calloc((size_t)e->animn * e->w * e->h, sizeof(ImgCell));
    e->adel = calloc(e->animn, sizeof(u16));
    if (!e->anim || !e->adel) { ent_free(e); return NULL; }
    e->gen = gen;
    e->astk = stk;
    e->anim_t = now_ms();
    s_anbytes += anim_bytes(e);
    return e;
}
/* Пределы анимаций в памяти: 3 GIF и 4 стикера (8 с «Оптимизацией стикера») — на все
 * пути сразу: растровые PixAnim, клеточные Ent.anim и живые Lottie. Раньше клеточные
 * не считались вовсе, поэтому лента держала сколько угодно гифок и стикеров. */
int img_limits_selftest(void (*check)(bool ok, const char *what)) {
    for (int i = 0; i < NENT; i++) ent_free(&s_e[i]);
    for (int k = 0; k < NPANIM; k++) {
        free(s_pa[k].frames);
        free(s_pa[k].del);
        memset(&s_pa[k], 0, sizeof s_pa[k]);
    }
    s_pabytes = s_anbytes = 0;
    s_gen = 4242;
    int saved = prefs()->stickopt;
    prefs()->stickopt = 0;
    Ent *g0 = lim_ent(&s_e[0], 0, s_gen);
    Ent *g1 = lim_ent(&s_e[1], 0, s_gen);
    Ent *g2 = lim_ent(&s_e[2], 0, s_gen);
    bool ok = g0 && g1 && g2 && gif_count() == 3 && sticker_count() == 0;
    check(ok, "анимации: клеточные GIF входят в общий счёт (3 -> 3)");
    /* дальше — рабочий случай: предел 3, одна гифка ушла с экрана */
    for (int i = 0; i < NENT; i++) ent_free(&s_e[i]);
    g0 = lim_ent(&s_e[0], 0, s_gen);
    g1 = lim_ent(&s_e[1], 0, s_gen);
    g2 = lim_ent(&s_e[2], 0, s_gen);
    check(g0 && g1 && g2 && gif_count() == 3 && !anim_room(false),
          "анимации: три видимые GIF — предел, четвёртая не запускается");
    if (g2) g2->gen = s_gen - 1;
    bool ev = g2 && anim_room(false) && gif_count() == 2 && !g2->anim;
    check(ev, "анимации: невидимая GIF вытеснена, место освободилось");
    g2 = lim_ent(&s_e[2], 0, s_gen);            /* вернуть третью гифку: снова 3 */
    Ent *s0 = lim_ent(&s_e[10], 1, s_gen);
    Ent *s1 = lim_ent(&s_e[11], 1, s_gen);
    Ent *s2 = lim_ent(&s_e[12], 1, s_gen);
    Ent *s3 = lim_ent(&s_e[13], 1, s_gen);
    ok = s0 && s1 && s2 && s3 && sticker_count() == 4 && gif_count() == 3;
    check(ok, "анимации: стикеры считаются отдельно от GIF");
    check(!anim_room(true), "анимации: 4 стикера - предел без «Оптимизации стикера»");
    prefs()->stickopt = 1;
    bool room8 = anim_room(true) && sticker_count() == 4;
    Ent *s4 = lim_ent(&s_e[14], 1, s_gen);
    Ent *s5 = lim_ent(&s_e[15], 1, s_gen);
    Ent *s6 = lim_ent(&s_e[16], 1, s_gen);
    Ent *s7 = lim_ent(&s_e[17], 1, s_gen);
    ok = s4 && s5 && s6 && s7 && sticker_count() == 8 && !anim_room(true);
    check(room8 && ok, "анимации: оптимизация стикера - до 8, девятый не запускается");
    {   /* точка входа клеточных кадров: сверх предела put_anim отказывает */
        Ent *t = &s_e[20];
        ent_free(t);
        ent_set(t, ST_READY);
        t->w = 4;
        t->h = 4;
        t->astk = 0;
        ImgCell *blk = calloc(2 * 4 * 4, sizeof(ImgCell));
        u16 *del = calloc(2, sizeof(u16));
        bool no = blk && del && !put_anim(t, blk, 2, del) && !t->anim;
        check(no, "анимации: put_anim не принимает четвёртую GIF при трёх в памяти");
        free(blk);
        free(del);
    }
    {   /* классификация тяжести: аватары/значки/мелкие растры и клетки — лёгкие (идут параллельно),
         * анимации целиком и крупный растр — тяжёлые (отдельный предел одновременности) */
        Ent t;
        memset(&t, 0, sizeof t);
        t.kind = K_BG; t.w = 128; t.h = 128; t.url = "https://cdn.discordapp.com/avatars/1/x.jpg?size=128";
        bool small_bg = !is_heavy(&t);
        t.w = 640; t.h = 480;
        bool big_bg = is_heavy(&t);
        t.kind = K_AV; t.w = 16; t.h = 8; t.url = "https://cdn.discordapp.com/attachments/1/2/a.gif?format=gif";
        bool gif = is_heavy(&t);
        t.url = "https://cdn.discordapp.com/attachments/1/2/a.png?format=jpeg";
        bool cell_small = !is_heavy(&t);
        check(small_bg && big_bg && gif && cell_small && DL_PAR >= 4 && DL_HEAVY_PAR >= 1,
              "загрузки: мелкие растры и клетки — лёгкие (параллельно), GIF и крупный растр — тяжёлые");
    }
    {   /* битовая карта занятых записей и счётчики согласованы; кэш класса url следует за сменой url */
        Ent probe;
        memset(&probe, 0, sizeof probe);
        const char *u_gif = "https://cdn.discordapp.com/attachments/1/2/a.gif?format=gif";
        const char *u_stk = "https://cdn.discordapp.com/stickers/1/a.png";
        const char *u_json = "https://cdn.discordapp.com/stickers/1/a.json";
        const char *u_jpg = "https://cdn.discordapp.com/attachments/1/2/a.jpg?format=jpeg";
        bool cls = (url_flags(u_gif) == (UF_VALID | UF_HURL | UF_DHEAVY)) &&
                   (url_flags(u_stk) == (UF_VALID | UF_HURL | UF_DHEAVY)) &&
                   (url_flags(u_json) == (UF_VALID | UF_HURL | UF_DHEAVY | UF_JSON)) &&
                   (url_flags(u_jpg) == UF_VALID) && url_flags(NULL) == UF_VALID;
        probe.url = (char *)u_gif; ent_url_cache(&probe);
        cls = cls && probe.ufl == (UF_VALID | UF_HURL | UF_DHEAVY);
        probe.url = (char *)u_jpg; ent_url_cache(&probe);
        cls = cls && probe.ufl == UF_VALID;
        int want0 = s_want_n;
        Ent *w = want(0x51a7ull, K_AV, 16, 8, u_jpg, 0);
        int want1 = s_want_n;
        Ent *f = w ? find(w->key, K_AV, 16, 8) : NULL;
        bool mapok = w && f == w && want1 == want0 + 1 && w->ufl == UF_VALID && find_bg(w->key) == NULL;
        if (w) ent_free(w);
        int nact = 0, nw = 0;
        for (int i = 0; i < NENT; i++) {
            bool bit = ((s_act[i >> 6] >> (i & 63)) & 1ull) != 0;
            if (s_e[i].state != ST_FREE) nact++;
            if (s_e[i].state == ST_WANT) nw++;
            if (bit != (s_e[i].state != ST_FREE)) mapok = false;
        }
        mapok = mapok && nact == s_nact && nw == s_want_n && s_want_n == want0;
        check(cls && mapok, "память/кэш: битовая карта и счётчики записей согласованы, класс url кэшируется");
    }
    for (int i = 0; i < NENT; i++) ent_free(&s_e[i]);
    memset(s_pa, 0, sizeof s_pa);
    s_pabytes = s_anbytes = 0;
    prefs()->stickopt = saved;
    {
        bool empty = s_nact == 0 && s_want_n == 0;
        for (int w = 0; w < ACT_WORDS; w++) if (s_act[w]) empty = false;
        check(empty, "память/кэш: после очистки битовая карта пуста, счётчики обнулены");
    }
    return 0;
}
int img_selftest(void (*check)(bool ok, const char *what)) {
    ImgCell c[IMG_MAX_W * 4];
    bool ok;
    /* 1. четверти в 2x1 клетки: слева красный над синим, справа зелёный над белым. Проверяется то,
     * что увидит глаз: смесь символа и фона в верхней и нижней половине клетки. */
    double t[3], b[3];
    ok = img_decode(T_RGB16, sizeof T_RGB16, 2, 1, c);
    seen(&c[0], 0, 4, t); seen(&c[0], 4, 8, b);
    bool q1 = ok && t[0] > b[0] + 20 && b[2] > t[2] + 20 && t[1] < 40 && b[1] < 40;   /* смесь: закраска символа <= ~50% */
    seen(&c[1], 0, 4, t); seen(&c[1], 4, 8, b);
    q1 = q1 && t[1] > 200 && b[1] > 200 && b[0] > t[0] + 20 && b[2] > t[2] + 20;
    check(q1, "картинки: JPEG 16x16 -> 2x1 клетки: верх и низ клетки видны своими цветами");
    check(img_decode_peak() > 0 && img_decode_peak() < (64u << 10) && s_jmem == 0,
          "картинки: пик памяти libjpeg < 64 КБ, всё освобождено");
    ok = img_decode(T_PROG16, sizeof T_PROG16, 2, 1, c);
    seen(&c[0], 0, 4, t); seen(&c[0], 4, 8, b);
    check(ok && t[0] > b[0] + 20 && b[2] > t[2] + 20, "картинки: прогрессивный JPEG");
    ok = img_decode(T_RGB16, sizeof T_RGB16, 8, 4, c);
    seen(&c[0], 0, 8, t);
    check(ok && cells_ascii(c, 32) && c[0].ch != ' ' && t[0] > 170 && t[1] < 80 && t[2] < 80,
          "картинки: ровная клетка -> символ по яркости, средний цвет сохранён");
    ok = img_decode(T_GRAY32x8, sizeof T_GRAY32x8, 4, 2, c);
    seen(&c[0], 0, 8, t); seen(&c[3], 0, 8, b);
    check(ok && t[0] + 60 < b[0], "картинки: серый JPEG, слева темнее, чем справа");
    /* мелкая сетка: 16x8 клеток (2x4 пикселя на клетку) — каждая четверть картинки своим цветом */
    ok = img_decode(T_RGB16, sizeof T_RGB16, 16, 8, c);
    double q[4][3];
    seen(&c[1 * 16 + 2], 0, 8, q[0]); seen(&c[1 * 16 + 13], 0, 8, q[1]);
    seen(&c[6 * 16 + 2], 0, 8, q[2]); seen(&c[6 * 16 + 13], 0, 8, q[3]);
    check(ok && q[0][0] > 170 && q[0][1] < 80 && q[1][1] > 170 && q[1][0] < 80 && q[2][2] > 170 && q[2][0] < 80 &&
          q[3][0] > 200 && q[3][1] > 200 && q[3][2] > 200, "картинки: мелкая сетка 16x8 — четверти своими цветами");
    /* пиксельный режим (окно с мелкой сеткой): клетка — сплошной цвет, без буквы */
    img_pixels(true);
    ok = img_decode(T_RGB16, sizeof T_RGB16, 4, 2, c);
    bool pxc = ok && c[0].ch == ' ' && c[0].fg[0] == c[0].bg[0] && c[0].fg[1] == c[0].bg[1] && c[0].fg[2] == c[0].bg[2];
    seen(&c[0], 0, 8, t); seen(&c[3], 0, 8, b);
    pxc = pxc && t[0] > 170 && t[1] < 80 && b[1] > 170;      /* средний цвет четвертей сохранён */
    img_pixels(false);
    check(pxc, "картинки: пиксельный режим — клетка сплошного цвета, без буквы");
    ok = img_decode(T_RGB16, sizeof T_RGB16, IMG_MAX_W, 4, c);
    check(ok && cells_ascii(c, IMG_MAX_W * 4), "картинки: увеличение (картинка меньше сетки)");
    /* 2. размеры: больше 512 — отказ; ноль — отказ */
    u8 big[sizeof T_RGB16];
    memcpy(big, T_RGB16, sizeof big);
    int sof = sof_at(big, sizeof big);
    bool sz = sof > 0;
    if (sz) {
        big[sof + 5] = 0x02; big[sof + 6] = 0x58; big[sof + 7] = 0x02; big[sof + 8] = 0x58;   /* 600x600 */
        sz = !img_decode(big, sizeof big, 2, 1, c);
        big[sof + 5] = 0; big[sof + 6] = 0;                                                   /* высота 0 */
        sz = sz && !img_decode(big, sizeof big, 2, 1, c);
    }
    check(sz && s_jmem == 0, "картинки: больше 512x512 и нулевой размер отвергнуты");
    /* 3. усечённые, испорченные, мусор: без падений, только ASCII, без утечек */
    bool safe = true;
    for (size_t n = 0; n < sizeof T_RGB16; n++) {
        memset(c, 0x7f, sizeof c);
        if (img_decode(T_RGB16, n, 4, 2, c) && !cells_ascii(c, 8)) safe = false;
        if (s_jmem) safe = false;
    }
    check(safe, "картинки: усечённый JPEG любой длины — без сбоев");
    u32 seed = 0x9e3779b9u;
    int decoded = 0;
    for (int it = 0; it < 3000 && safe; it++) {
        const u8 *src = (it & 1) ? T_PROG16 : T_RGB16;
        size_t n = (it & 1) ? sizeof T_PROG16 : sizeof T_RGB16;
        memcpy(big, src, n);
        int flips = 1 + (int)(rnd(&seed) % 4);
        for (int f = 0; f < flips; f++) big[3 + rnd(&seed) % (n - 3)] = (u8)rnd(&seed);
        int w = 1 + (int)(rnd(&seed) % 8), h = 1 + (int)(rnd(&seed) % 4);
        if (img_decode(big, n, w, h, c)) { decoded++; if (!cells_ascii(c, w * h)) safe = false; }
        if (s_jmem) safe = false;
    }
    for (int it = 0; it < 500 && safe; it++) {
        size_t n = 4 + rnd(&seed) % (sizeof big - 4);
        for (size_t i = 0; i < n; i++) big[i] = (u8)rnd(&seed);
        big[0] = 0xFF; big[1] = 0xD8; big[2] = 0xFF;
        if (img_decode(big, n, 3, 2, c) && !cells_ascii(c, 6)) safe = false;
        if (s_jmem) safe = false;
    }
    check(safe && decoded > 0, "картинки: 3000 испорченных JPEG и 500 мусорных — без сбоев и утечек");
    /* 4. адреса */
    check(avatar_hash_ok("0123456789abcdef0123456789abcdef") && avatar_hash_ok("a_0123456789abcdef0123456789abcdef") &&
          !avatar_hash_ok("0123456789abcdef0123456789abcde") && !avatar_hash_ok("0123456789ABCDEF0123456789abcdef") &&
          !avatar_hash_ok("../../../x") && !avatar_hash_ok("0123456789abcdef0123456789abcdef0"),
          "картинки: хэш аватара проверяется строго");
    char u[700];
    u64 k1 = 0, k2 = 0;
    bool au = att_url("https://cdn.discordapp.com/attachments/123/456/cat_1.png?ex=6a1&is=6b2&hm=ff00&evil=1&x", 40, 24, false, u, sizeof u, &k1) &&
              !strcmp(u, "https://media.discordapp.net/attachments/123/456/cat_1.png?ex=6a1&is=6b2&hm=ff00&format=jpeg&width=40&height=24") &&
              att_url("https://media.discordapp.net/attachments/123/456/cat_1.png?ex=777", 8, 8, false, u, sizeof u, &k2) && k1 == k2;
    /* прокси чужих картинок (GIF с Tenor): external/<подпись>/<оригинал>, quality не даём (400) */
    au = au && att_url("https://images-ext-1.discordapp.net/external/AbC123/https/media1.tenor.com/m/x/y.gif", 40, 24, false, u, sizeof u, &k2) &&
          !strcmp(u, "https://images-ext-1.discordapp.net/external/AbC123/https/media1.tenor.com/m/x/y.gif?format=jpeg&width=40&height=24") &&
          !att_url("https://images-ext-1.discordapp.net.evil.com/external/AbC/https/x.gif", 8, 8, false, u, sizeof u, &k2) &&
          !att_url("https://images-ext-1.discordapp.net/external/AbC/https/../x.gif", 8, 8, false, u, sizeof u, &k2) &&
          !att_url("https://images-ext-1.discordapp.net/external/AbC/https/x.gif#z", 8, 8, false, u, sizeof u, &k2) &&
          /* GIF: format=gif (настоящая анимация) под размер клеток/слота; растр (просмотр) — по-прежнему JPEG */
          att_url("https://cdn.discordapp.com/attachments/1/2/anim.gif?ex=6a1&is=6b2&hm=ff00", 40, 24, true, u, sizeof u, &k2) &&
          !strcmp(u, "https://media.discordapp.net/attachments/1/2/anim.gif?ex=6a1&is=6b2&hm=ff00&format=gif&width=40&height=24") &&
          img_url_gif("https://media.discordapp.net/external/AbC/https/x.gif") &&
          !img_url_gif("https://media.discordapp.net/attachments/1/2/x.jpg") &&
          !img_url_gif("https://evil.com/attachments/1/2/x.gif") &&
          /* gifv-пометка store.c: klipy отдаёт .webp — по пометке всё же format=gif; «похожая» строка — нет */
          img_url_gif("https://images-ext-1.discordapp.net/external/AbC/https/s.klipy.com/a.webp?astra_gifv=1") &&
          !img_url_gif("https://images-ext-1.discordapp.net/external/AbC/https/s.klipy.com/a.webp") &&
          !img_url_gif("https://images-ext-1.discordapp.net/external/AbC/https/s.klipy.com/a.webp?x=astra_gifv=1") &&
          att_url("https://images-ext-1.discordapp.net/external/AbC/https/s.klipy.com/a.webp?astra_gifv=1", 40, 24, true, u, sizeof u, &k2) &&
          !strcmp(u, "https://images-ext-1.discordapp.net/external/AbC/https/s.klipy.com/a.webp?astra_gifv=1&format=gif&width=40&height=24") &&
          att_url("https://images-ext-1.discordapp.net/external/AbC/https/s.klipy.com/a.webp?astra_gifv=1", 40, 24, false, u, sizeof u, &k2) &&
          !strcmp(u, "https://images-ext-1.discordapp.net/external/AbC/https/s.klipy.com/a.webp?astra_gifv=1&format=jpeg&width=40&height=24");
    static const char *const BAD[] = {
        "http://media.discordapp.net/attachments/1/2/a.png",
        "https://media.discordapp.net.evil.com/attachments/1/2/a.png",
        "https://media.discordapp.net@evil.com/attachments/1/2/a.png",
        "https://evil.com/https://media.discordapp.net/attachments/1/2/a.png",
        "https://media.discordapp.net/attachments/1/2/../../x.png",
        "https://media.discordapp.net/attachments/1/2/a.png#x",
        "https://media.discordapp.net/attachments/1/2/a b.png",
        "https://media.discordapp.net/attachments/x/2/a.png",
        "https://media.discordapp.net/avatars/1/2/a.png",
        "https://media.discordapp.net/attachments/1/2/a.png?hm=zz",
        "https://media.discordapp.net/attachments/1/2/a.png?hm=1&hm=2",
    };
    for (size_t i = 0; i < sizeof BAD / sizeof *BAD; i++) if (att_url(BAD[i], 8, 8, false, u, sizeof u, &k1)) au = false;
    check(au, "картинки: адрес вложения нормализуется, чужие хосты и пути отвергнуты");
    /* 5. только видимое: ушло с экрана — затёрто и забыто; пауза перед загрузкой; предел кадра */
    bool was = s_on, demo = O.demo;
    s_on = true;
    O.demo = false;
    img_forget();
    ImgCell av[8];
    bool dflt = img_avatar(4u << 22, NULL, 4, 2, av) && cells_ascii(av, 8) && av[0].bg[0] == 0xed;
    char hsh[40];
    img_frame();                                /* кадр 1: на экране 100 аватаров, все «скачались» */
    for (int i = 0; i < 100; i++) {
        snprintf(hsh, sizeof hsh, "%032x", i);
        img_avatar(1000 + (u64)i, hsh, 4, 2, av);
        Ent *e = find(square_key("avatars", 1000 + (u64)i, hsh), K_AV, 4, 2);
        if (e) { ImgCell *cc = malloc(sizeof(ImgCell) * 8); memset(cc, ' ', sizeof(ImgCell) * 8); put_ready(e, cc); }
    }
    bool vis = count_used() == 100 && s_bytes == 100 * 8 * sizeof(ImgCell);
    img_frame();                                /* кадр 2: видны только 10 (прокрутили) */
    for (int i = 90; i < 100; i++) {
        snprintf(hsh, sizeof hsh, "%032x", i);
        vis = vis && img_avatar(1000 + (u64)i, hsh, 4, 2, av) && av[0].ch == ' ';
    }
    img_frame();                                /* начало кадра 3: невидимые 90 аватаров остались (5 КБ < AV_KEEP_BYTES) */
    vis = vis && count_used() == 100 && s_bytes == 100 * 8 * sizeof(ImgCell) &&
          img_avatar(1000, "00000000000000000000000000000000", 4, 2, av) && av[0].ch == ' ';   /* вернулся — сразу, без загрузки */
    img_avatar(5000, "0123456789abcdef0123456789abcdef", 4, 2, av);   /* новый — ждёт загрузки */
    Ent *back = find(square_key("avatars", 5000, "0123456789abcdef0123456789abcdef"), K_AV, 4, 2);
    vis = vis && back && back->state == ST_WANT && !eligible(back, now_ms());  /* пауза 150 мс */
    if (back) back->seen_at -= LOAD_DELAY_MS;
    vis = vis && back && eligible(back, now_ms());
    img_frame();
    img_frame();                                /* два кадра без запросов: незагруженный забыт, готовые аватары остались */
    vis = vis && count_used() == 100 && !find(square_key("avatars", 5000, "0123456789abcdef0123456789abcdef"), K_AV, 4, 2);
    /* предел аватаров вне экрана: 100 аватаров 16x8 (~90 КБ) -> остаются последние показанные, <= AV_KEEP_BYTES */
    img_forget();
    s_on = true;
    img_frame();
    ImgCell avb[128];
    for (int i = 0; i < 100; i++) {             /* каждый — в своём кадре: i-й показан позже (i-1)-го */
        snprintf(hsh, sizeof hsh, "%032x", i);
        img_avatar(2000 + (u64)i, hsh, 16, 8, avb);
        Ent *e = find(square_key("avatars", 2000 + (u64)i, hsh), K_AV, 16, 8);
        if (e) { ImgCell *cc = malloc(sizeof(ImgCell) * 128); memset(cc, ' ', sizeof(ImgCell) * 128); put_ready(e, cc); }
        img_frame();
    }
    img_frame();
    snprintf(hsh, sizeof hsh, "%032x", 99);
    Ent *last = find(square_key("avatars", 2099, hsh), K_AV, 16, 8);
    snprintf(hsh, sizeof hsh, "%032x", 0);
    Ent *first = find(square_key("avatars", 2000, hsh), K_AV, 16, 8);
    bool keep = kept_bytes() <= AV_KEEP_BYTES && kept_bytes() > AV_KEEP_BYTES - 128 * sizeof(ImgCell) && last && last->state == ST_READY && !first;
    img_forget();
    vis = vis && keep && count_used() == 0 && s_bytes == 0;
    /* бюджет AV_KEEP_BYTES не должен вытеснять аватар, запрошенный в предыдущем кадре (gen == s_gen):
     * крупный аватар (240x120 = 230 КБ > AV_KEEP_BYTES) должен дожить до слоя, который его нарисовал */
    {
        img_forget();
        s_on = true;
        O.demo = false;
        img_frame();                                /* s_gen = 1 */
        char hsh2[40];
        snprintf(hsh2, sizeof hsh2, "%032x", 0xabcd);
        u64 bk = square_key("avatars", 777777, hsh2);
        Ent *e = want(bk, K_AV, 240, 120, "https://cdn.discordapp.com/avatars/777777/h.jpg?size=512", 0);
        bool big_ok = e != NULL;
        if (e) {
            ImgCell *cc = malloc(sizeof(ImgCell) * (size_t)240 * 120);
            if (cc) {
                memset(cc, ' ', sizeof(ImgCell) * (size_t)240 * 120);
                put_ready(e, cc);                  /* 230404 > AV_KEEP_BYTES: без grace убили бы тут */
                img_frame();                        /* следующий кадр: запрошенный в прошлом (gen == s_gen) — не вытесняется */
                Ent *b2 = find(bk, K_AV, 240, 120);
                big_ok = big_ok && b2 && b2->state == ST_READY;
                img_frame();                        /* третий кадр: теперь по старому gen — вытесняется */
                Ent *b3 = find(bk, K_AV, 240, 120);
                big_ok = big_ok && !b3;
            }
        }
        vis = vis && big_ok;
    }
    check(dflt && vis, "картинки: стандартный аватар без сети; аватары вне экрана — до 64 КБ, вытесняются давние; пауза 150 мс");
    /* сверх экономия: грузится и живёт в ОЗУ только то, что на экране; ушло с экрана — сразу вон */
    {
        bool eco0 = prefs()->eco;
        prefs()->eco = true;
        img_forget();
        s_on = true;
        O.demo = false;
        img_frame();
        u64 ida[2] = { 9101, 9102 };
        for (int i = 0; i < 2; i++) {
            snprintf(hsh, sizeof hsh, "%032x", i + 1);
            img_avatar(ida[i], hsh, 4, 2, av);
            Ent *e = find(square_key("avatars", ida[i], hsh), K_AV, 4, 2);
            if (e) { ImgCell *c2 = malloc(sizeof(ImgCell) * 8); memset(c2, ' ', sizeof(ImgCell) * 8); put_ready(e, c2); }
        }
        u32 ebuf[20 * 10];
        const char *eu = "https://cdn.discordapp.com/attachments/1/2/e.jpg";
        char ue[700];
        u64 ek = 0;
        att_url(eu, 40, 20, false, ue, sizeof ue, &ek);
        img_bgra(eu, 0, 0, 20, 10, 0x0d0e10u, ebuf);
        Ent *be = find_bg(ek);
        if (be) {
            u32 *pp = malloc((size_t)be->w * be->h * 4);
            if (pp) { memset(pp, 0x40, (size_t)be->w * be->h * 4); put_ready_pix(be, pp); }
        }
        u64 ak = 0xabcdef12u;
        Ent *ae = want(ak, K_AV, 4, 2, "https://cdn.discordapp.com/avatars/9191/aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.jpg?size=128", 0);
        if (ae) {
            ae->animn = 2;
            ae->anim = calloc((size_t)2 * ae->w * ae->h, sizeof(ImgCell));
            ae->adel = calloc(2, sizeof(u16));
            ae->astk = 0;
            ae->anim_t = now_ms();
            s_anbytes += anim_bytes(ae);
            ent_set(ae, ST_READY);
        }
        memset(&s_pa[0], 0, sizeof s_pa[0]);
        s_pa[0].frames = malloc(16);
        s_pa[0].w = 2; s_pa[0].h = 2; s_pa[0].n = 1;
        s_pa[0].gen = s_gen;
        s_pa[0].shown_at = now_ms();
        s_pabytes += 16;
        img_frame();                                /* новый кадр: запрошенное в прошлом кадре ещё живо */
        bool eco_ok = count_used() == 4 && ae && ae->state == ST_READY && s_pa[0].frames != NULL;
        snprintf(hsh, sizeof hsh, "%032x", 2);
        img_avatar(ida[1], hsh, 4, 2, av);          /* на экране остаётся только аватар 9102 */
        img_bgra(eu, 0, 0, 20, 10, 0x0d0e10u, ebuf);        /* и растровый кадр */
        img_frame();                                /* начало следующего кадра: невидимое — сразу вон */
        Ent *a2 = find(square_key("avatars", ida[1], hsh), K_AV, 4, 2);
        char h1[40];
        snprintf(h1, sizeof h1, "%032x", 1);
        Ent *a1 = find(square_key("avatars", ida[0], h1), K_AV, 4, 2);
        Ent *bg2 = find_bg(ek);
        eco_ok = eco_ok && a2 && a2->state == ST_READY && !a1 && !find(ak, K_AV, 4, 2) &&
                 bg2 && bg2->state == ST_READY && count_used() == 2 && s_pa[0].frames == NULL && s_pabytes == 0;
        img_forget();
        prefs()->eco = eco0;
        img_frame();
        check(eco_ok, "картинки: сверх экономия — вне экрана аватары, растры, GIF-кадры и потоковые анимации освобождаются сразу");
    }
    /* предел кадра и память неудач */
    img_frame();
    bool lim = true;
    for (int i = 0; i < 12; i++) {              /* 12 просмотров 256x64 (114 КБ каждый) */
        char au2[128], uu[700];
        u64 kk;
        snprintf(au2, sizeof au2, "https://media.discordapp.net/attachments/1/%d/p.jpg", i + 1);
        ImgCell *big2 = malloc(sizeof(ImgCell) * IMG_MAX_W * IMG_MAX_H);
        if (big2 && att_url(au2, 512, 128, false, uu, sizeof uu, &kk)) {
            want(kk, K_PV, IMG_MAX_W, IMG_MAX_H, uu, 0);
            Ent *e = find(kk, K_PV, IMG_MAX_W, IMG_MAX_H);
            if (e) { memset(big2, ' ', sizeof(ImgCell) * IMG_MAX_W * IMG_MAX_H); put_ready(e, big2); big2 = NULL; }
        }
        free(big2);
        if (s_bytes > FRAME_MAX_BYTES) lim = false;
    }
    Ent *f = &s_e[0];
    dl_fail(f, 60000);
    u64 fk = f->key;
    img_forget();
    fail_add(square_key("avatars", 5, "0123456789abcdef0123456789abcdef"), now_ms() + 60000);
    lim = lim && !img_avatar(5, "0123456789abcdef0123456789abcdef", 4, 2, av) && count_used() == 0 && fk;
    img_forget();
    check(lim && s_bytes == 0, "картинки: предел клеток кадра 512 КБ; неудача помнится ключом и не качается снова");
    /* 6. значки серверов и размер запроса: не меньше 128 px (требование владельца) */
    ImgCell ic[18];
    bool icn = !img_icon(42, NULL, 6, 3, ic) && !img_icon(42, "", 6, 3, ic) && !img_icon(42, "zz", 6, 3, ic) &&
               !img_icon(42, "0123456789abcdef0123456789abcdef", 6, 3, ic) &&
               !img_icon_round(42, NULL, 6, 3, NULL, ic);
    Ent *ie = find(square_key("icons", 42, "0123456789abcdef0123456789abcdef"), K_AV, 6, 3);
    icn = icn && ie && ie->state == ST_WANT &&
          !strcmp(ie->url, "https://cdn.discordapp.com/icons/42/0123456789abcdef0123456789abcdef.jpg?size=128") &&
          !find(square_key("avatars", 42, "0123456789abcdef0123456789abcdef"), K_AV, 6, 3);
    img_forget();
    check(icn, "картинки: значок сервера — icons/{id}/{hash}.jpg?size=128, свой ключ, без значка false");
    img_icon(42, "0123456789abcdef0123456789abcdef", 24, 12, ic);
    img_avatar(7, "0123456789abcdef0123456789abcdef", 12, 6, ic);
    img_avatar(7, "0123456789abcdef0123456789abcdef", 16, 8, ic);
    img_avatar(7, "0123456789abcdef0123456789abcdef", 96, 48, ic);
    Ent *i24 = find(square_key("icons", 42, "0123456789abcdef0123456789abcdef"), K_AV, 24, 12);
    Ent *a12 = find(square_key("avatars", 7, "0123456789abcdef0123456789abcdef"), K_AV, 12, 6);
    Ent *a16 = find(square_key("avatars", 7, "0123456789abcdef0123456789abcdef"), K_AV, 16, 8);
    Ent *a96 = find(square_key("avatars", 7, "0123456789abcdef0123456789abcdef"), K_AV, 96, 48);
    int pw, ph, pw2, ph2, pw3, ph3;
    att_px(128, 32, 0, 0, &pw, &ph);            /* 256x128 -> меньшая сторона 256: 512x256 */
    att_px(10, 5, 0, 0, &pw2, &ph2);            /* 20x20 -> 256x256 */
    att_px(10, 5, 100, 100, &pw3, &ph3);        /* исходник 100x100: не больше него */
    check(i24 && a12 && a16 && a96 && a12 != a16 && strstr(i24->url, ".jpg?size=128") && strstr(a12->url, ".jpg?size=128") &&
          strstr(a16->url, ".jpg?size=128") && strstr(a96->url, ".jpg?size=256") &&
          pw == 512 && ph == 256 && pw2 == 256 && ph2 == 256 && pw3 == 100 && ph3 == 100,
          "картинки: размер запроса >= 128 px (96x48 -> 256), превью >= 256 по меньшей стороне, <= исходника; ключ с размером");
    img_forget();
    /* 7. круглая маска: снаружи прозрачно, середина цела, на краю один из цветов — фон колонки,
     * видимая площадь картинки ~ площадь эллипса (тонкая дуга без ступенек), левое = правому */
    static const u8 IMGC[3] = { 200, 100, 50 }, COLB[3] = { 10, 20, 30 };
    static const int RSZ[][2] = { { 2, 1 }, { 4, 2 }, { 6, 3 }, { 8, 4 }, { 12, 6 }, { 16, 8 }, { 24, 12 }, { 48, 24 } };
    bool rnd_ok = true;
    for (size_t s = 0; s < sizeof RSZ / sizeof *RSZ; s++) {
        int w = RSZ[s][0], h = RSZ[s][1];
        ImgCell rc[48 * 24];
        for (int i = 0; i < w * h; i++) { rc[i].ch = ' '; memcpy(rc[i].fg, IMGC, 3); memcpy(rc[i].bg, IMGC, 3); }
        img_round(rc, w, h, COLB);
        const int corner[4] = { 0, w - 1, (h - 1) * w, h * w - 1 };
        for (int k = 0; k < 4; k++) {
            const ImgCell *a = &rc[corner[k]];
            if (a->ch && memcmp(a->bg, COLB, 3) && memcmp(a->fg, COLB, 3)) rnd_ok = false;
        }
        if (h >= 3 && (rc[(h / 2) * w + w / 2].ch != ' ' || memcmp(rc[(h / 2) * w + w / 2].bg, IMGC, 3))) rnd_ok = false;
        double area = 0, d2 = 0;
        for (int k = 0; k < 3; k++) d2 += (double)(IMGC[k] - COLB[k]) * (IMGC[k] - COLB[k]);
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                const ImgCell *a = &rc[y * w + x], *m = &rc[y * w + (w - 1 - x)];
                if (a->ch && (a->ch < 0x20 || a->ch > 0x7E)) rnd_ok = false;
                bool same = a->ch == ' ' && !memcmp(a->bg, IMGC, 3);
                if (!same && a->ch && memcmp(a->bg, COLB, 3) && memcmp(a->fg, COLB, 3)) rnd_ok = false;
                if (!a->ch != !m->ch) rnd_ok = false;
                double p[3];
                for (int i = 0; i < 8; i++) {
                    cell_part(a, i, COLB, p);
                    double dot = 0;
                    for (int k = 0; k < 3; k++) dot += (p[k] - COLB[k]) * (IMGC[k] - COLB[k]);
                    area += dot / d2 / 8;
                }
            }
        double want_area = 3.14159265 / 4 * w * h;
        if (area < want_area * 0.85 || area > want_area * 1.15) rnd_ok = false;
    }
    check(rnd_ok, "картинки: круглая маска 2x1..48x24 — прозрачно снаружи, край на фоне колонки, площадь ~ круга, симметрия");
    /* 8. класс BGRA (просмотр растром): разбор в пиксели, вписывание с полями, пределы, кэш по буферу */
    {
        u32 *pix = NULL;
        int bw2 = 0, bh2 = 0;
        bool okb = img_decode_bgra(T_RGB16, sizeof T_RGB16, &pix, &bw2, &bh2);
        bool bgra = okb && bw2 == 16 && bh2 == 16 && pix && (pix[0] >> 24) == 0xff &&
                    (pix[2 * 16 + 2] >> 16 & 255) > 170 && (pix[2 * 16 + 2] >> 8 & 255) < 80 &&      /* верх, лево — красный */
                    (pix[2 * 16 + 13] >> 8 & 255) > 170 && (pix[2 * 16 + 13] >> 16 & 255) < 80 &&   /* верх, право — зелёный */
                    (pix[12 * 16 + 2] & 255) > 170 && (pix[12 * 16 + 2] >> 16 & 255) < 80 &&        /* низ, лево — синий */
                    (pix[12 * 16 + 13] >> 16 & 255) > 200 && (pix[12 * 16 + 13] >> 8 & 255) > 200;  /* низ, право — белый */
        u32 dstr[8 * 6];
        memset(dstr, 0, sizeof dstr);
        bg_fit(pix, 16, 16, 0x0d0e10u, dstr, 8, 6, false);      /* уменьшение — как раньше */
        bgra = bgra && dstr[0] == 0xff0d0e10u && dstr[7] == 0xff0d0e10u &&                  /* поля — фон просмотра */
               (dstr[3 * 8 + 4] >> 16 & 255) > 200 && (dstr[3 * 8 + 4] >> 8 & 255) > 200 && (dstr[3 * 8 + 4] & 255) > 200;
        u32 dstr2[64 * 64];                          /* no_up: 16x16 в 64x64 — натуральный размер по центру, без растяжения */
        memset(dstr2, 0, sizeof dstr2);
        bg_fit(pix, 16, 16, 0x0d0e10u, dstr2, 64, 64, true);
        bgra = bgra && dstr2[0] == 0xff0d0e10u && dstr2[24 * 64 + 40] == 0xff0d0e10u &&     /* поля вокруг картинки */
               dstr2[24 * 64 + 24] == pix[0] && dstr2[(24 + 15) * 64 + 24 + 15] == pix[255];    /* 1:1, пиксель в пиксель */
        free(pix);
        u8 big2[sizeof T_RGB16];
        memcpy(big2, T_RGB16, sizeof big2);
        int sof2 = sof_at(big2, sizeof big2);
        bool cap2 = sof2 > 0;
        if (cap2) {
            big2[sof2 + 5] = 0x08; big2[sof2 + 6] = 0x34; big2[sof2 + 7] = 0x08; big2[sof2 + 8] = 0x34;   /* 2100x2100: декод 1:1 — влезает в предел декода */
            u32 *p2 = NULL;
            cap2 = img_decode_bgra(big2, sizeof big2, &p2, &bw2, &bh2) && p2 && bw2 == 2100 && bh2 == 2100;
            free(p2);
            if (cap2) {
                big2[sof2 + 5] = 0x0f; big2[sof2 + 6] = 0xa0; big2[sof2 + 7] = 0x0f; big2[sof2 + 8] = 0xa0;   /* 4000x4000: DCT-масштаб 5/8 -> 2500x2500 */
                cap2 = img_decode_bgra(big2, sizeof big2, &p2, &bw2, &bh2) && p2 && bw2 == 2500 && bh2 == 2500;
                free(p2);
            }
            if (cap2) {
                big2[sof2 + 5] = 0x80; big2[sof2 + 6] = 0x01; big2[sof2 + 7] = 0x80; big2[sof2 + 8] = 0x01;   /* 32769: даже 1/8 (4097) больше предела */
                cap2 = !img_decode_bgra(big2, sizeof big2, &p2, &bw2, &bh2) && !p2;
                big2[sof2 + 5] = 0; big2[sof2 + 6] = 0;                                        /* высота 0 */
                cap2 = cap2 && !img_decode_bgra(big2, sizeof big2, &p2, &bw2, &bh2);
                free(p2);
            }
        }
        bool safeb = true;
        for (size_t n = 0; n < sizeof T_RGB16 && safeb; n++) {
            u32 *p2 = NULL;
            if (img_decode_bgra(T_RGB16, n, &p2, &bw2, &bh2) && (!p2 || bw2 < 1 || bh2 < 1)) safeb = false;
            free(p2);
            if (s_jmem || t_jmem) safeb = false;
        }
        u32 seed2 = 0x9e3779b9u;
        for (int it = 0; it < 500 && safeb; it++) {
            const u8 *src2 = (it & 1) ? T_PROG16 : T_RGB16;
            size_t n2 = (it & 1) ? sizeof T_PROG16 : sizeof T_RGB16;
            memcpy(big2, src2, n2);
            int flips = 1 + (int)(rnd(&seed2) % 4);
            for (int fl = 0; fl < flips; fl++) big2[3 + rnd(&seed2) % (n2 - 3)] = (u8)rnd(&seed2);
            u32 *p2 = NULL;
            if (img_decode_bgra(big2, n2, &p2, &bw2, &bh2) && (!p2 || bw2 < 1 || bh2 < 1 || (u64)bw2 * bh2 > BG_DEC_PX || bw2 > BG_REQ_SIDE || bh2 > BG_REQ_SIDE)) safeb = false;
            free(p2);
            if (s_jmem || t_jmem) safeb = false;
        }
        int rq1, rq2, rq3, rq4, rq5, rq6;
        bg_req(5000, 1000, 0, 0, &rq1, &rq2);      /* суперсэмплинг x2 -> 10000x2000, предел площади: 3232x640 */
        bg_req(400, 1200, 0, 0, &rq3, &rq4);       /* портрет x2 в пределах площади: 800x2400 */
        bg_req(640, 640, 320, 320, &rq5, &rq6);    /* не больше исходника */
        static const u8 T_PNG4[] = {               /* 4x4 RGBA PNG: углы красный/зелёный/синий/белый */
            0x89,0x50,0x4e,0x47,0x0d,0x0a,0x1a,0x0a,0x00,0x00,0x00,0x0d,0x49,0x48,0x44,0x52,
            0x00,0x00,0x00,0x04,0x00,0x00,0x00,0x04,0x08,0x06,0x00,0x00,0x00,0xa9,0xf1,0x9e,
            0x7e,0x00,0x00,0x00,0x01,0x73,0x52,0x47,0x42,0x00,0xae,0xce,0x1c,0xe9,0x00,0x00,
            0x00,0x04,0x67,0x41,0x4d,0x41,0x00,0x00,0xb1,0x8f,0x0b,0xfc,0x61,0x05,0x00,0x00,
            0x00,0x09,0x70,0x48,0x59,0x73,0x00,0x00,0x0e,0xc3,0x00,0x00,0x0e,0xc3,0x01,0xc7,
            0x6f,0xa8,0x64,0x00,0x00,0x00,0x1a,0x49,0x44,0x41,0x54,0x18,0x57,0x63,0xf8,0xcf,
            0x00,0x42,0x50,0xf0,0x1f,0x89,0x8d,0x0f,0xfc,0x87,0x2b,0xfb,0xff,0xff,0xff,0x7f,
            0x00,0x11,0x41,0x09,0xf7,0x0d,0xe1,0x5a,0x67,0x00,0x00,0x00,0x00,0x49,0x45,0x4e,
            0x44,0xae,0x42,0x60,0x82,
        };
        u32 *pp = NULL;
        int pnw = 0, pnh = 0;
        bool pngok = img_decode_png_bgra(T_PNG4, sizeof T_PNG4, &pp, &pnw, &pnh) &&
                     pp && pnw == 4 && pnh == 4 &&
                     pp[0] == 0xffff0000u && pp[3] == 0xff00ff00u &&
                     pp[12] == 0xff0000ffu && pp[15] == 0xffffffffu;
        free(pp);
        /* адрес просмотра: небольшой png/jpeg — оригинал CDN (1:1, без прокси), gif/крупное — прокси */
        char ou2[700];
        u64 ok1 = 0, ok2 = 0;
        const char *pu = "https://cdn.discordapp.com/attachments/1/2/photo.png?ex=6a1&is=6b2&hm=ff00";
        bool ourl = view_url(pu, 722, 790, 720, 784, ou2, sizeof ou2, &ok1) == 1 &&
                    !strcmp(ou2, "https://cdn.discordapp.com/attachments/1/2/photo.png?ex=6a1&is=6b2&hm=ff00") &&
                    att_url(pu, 720, 784, false, ou2, sizeof ou2, &ok2) && ok1 == ok2 &&
                    view_url(pu, 5000, 5000, 720, 784, ou2, sizeof ou2, &ok1) == 0 &&
                    strstr(ou2, "media.discordapp.net") && strstr(ou2, "format=jpeg") &&
                    view_url(pu, 722, 790, 1440, 1568, ou2, sizeof ou2, &ok1) == 0 &&
                    view_url("https://cdn.discordapp.com/attachments/1/2/anim.gif?ex=6a1", 100, 100, 96, 96, ou2, sizeof ou2, &ok1) == 0;
        bgra = bgra && safeb && cap2 && pngok && ourl && rq1 == 3232 && rq2 == 640 && rq3 == 800 && rq4 == 2400 && rq5 == 320 && rq6 == 320;
        check(bgra, "картинки: BGRA-класс — JPEG/PNG в пиксели (альфа FF), оригинал 1:1 без прокси, вписывание с полями, пределы размеров и памяти");
        /* кэш: запрос -> очередь; готовый растр — вписали, тот же буфер без пересборки */
        img_forget();
        s_on = true;
        O.demo = false;
        u32 *bbuf = malloc((size_t)200 * 120 * 4), *bbuf2 = malloc((size_t)200 * 120 * 4);
        const char *bu = "https://cdn.discordapp.com/attachments/1/2/x.jpg";
        int r1 = img_bgra(bu, 0, 0, 200, 120, 0x0d0e10u, bbuf);
        char uu2[700];
        u64 bk = 0;
        att_url(bu, 400, 240, false, uu2, sizeof uu2, &bk);   /* тот же размер, что заказал img_bgra (200x120 x2) */
        Ent *be = find_bg(bk);
        bool q2 = r1 == IMG_BG_NONE && be && be->state == ST_WANT && !strncmp(be->url, "https://media.discordapp.net/", 29) && strstr(be->url, "width=400");
        if (be) {
            u32 *bp = malloc((size_t)be->w * (size_t)be->h * 4);   /* пришёл запрошенный размер */
            memset(bp, 0x40, (size_t)be->w * (size_t)be->h * 4);
            put_ready_pix(be, bp);
        }
        int r2 = img_bgra(bu, 0, 0, 200, 120, 0x0d0e10u, bbuf);
        int r3 = img_bgra(bu, 0, 0, 200, 120, 0x0d0e10u, bbuf);
        int r4 = img_bgra(bu, 0, 0, 200, 120, 0x0d0e10u, bbuf2);
        int r6 = img_bgra_zoom(bu, 0, 0, 200, 120, 0x0d0e10u, bbuf, 200, -1, -1);   /* зум 200%: холст 800x480 > кэша 400x240 — перекачка крупнее */
        bool q6 = r6 == IMG_BG_NONE && be && be->state == ST_WANT && be->up == 800 && be->w == 800 && be->h == 480 &&
                  be->url && strstr(be->url, "width=800");
        if (be && be->state == ST_WANT) {           /* крупный заказ пришёл */
            u32 *bpz = malloc((size_t)be->w * (size_t)be->h * 4);
            if (bpz) { memset(bpz, 0x40, (size_t)be->w * (size_t)be->h * 4); put_ready_pix(be, bpz); }
        }
        int r6b = img_bgra_zoom(bu, 0, 0, 200, 120, 0x0d0e10u, bbuf, 200, -1, -1);
        int r7 = img_bgra_zoom(bu, 0, 0, 200, 120, 0x0d0e10u, bbuf, 200, -1, -1);
        int zx = 0, zy = 0, zwi = 0, zhi = 0;
        bool zok = q6 && r6b == IMG_BG_NEW && r7 == IMG_BG_KEEP &&   /* перекачка -> пересборка; повтор — «без изменений» */
                   bbuf[0] == 0x40404040u && bbuf[200 * 120 - 1] == 0x40404040u && /* холст накрывает окно целиком */
                   img_bg_rect_zoom(bu, 0, 0, 200, 120, 200, -1, -1, &zx, &zy, &zwi, &zhi) &&
                   zx == 0 && zy == 0 && zwi == 200 && zhi == 120 &&
                   img_bgra(bu, 0, 0, 200, 120, 0x0d0e10u, bbuf) == IMG_BG_NEW;    /* к вписанию: ключ кэша включает зум */
        u32 avd[20 * 20];
        int r5 = img_avatar_bgra(4u << 22, NULL, 20, 20, 0, avd);
        bgra = bgra && q2 && r2 == IMG_BG_NEW && r3 == IMG_BG_KEEP && r4 == IMG_BG_NEW && zok &&
               r5 == IMG_BG_NEW && (avd[0] >> 24) == 0xff && avd[0] == avd[399];
        /* выгрузка по времени: не показывали BG_KEEP_MS — растр затёрт и забыт; снова запросили — качается заново */
        bool texp = false;
        if (be && be->state == ST_READY && be->pix) {
            be->shown_at -= BG_KEEP_MS + 1000;   /* «не показывали 2,5 мин» */
            img_frame();                         /* кадр: gen уходит вперёд; сам кадр be пока не выгружает */
            texp = be->state == ST_READY && img_expire_deadline() <= now_ms();   /* будка звенит */
            img_expire();                        /* ui_tick без кадра (окно простаивает): выгрузка по сроку */
            texp = texp && be->state == ST_FREE && s_bgbytes == 0 && count_used() == 0 &&
                  img_expire_deadline() == INT64_MAX;
            texp = texp && img_bgra(bu, 0, 0, 200, 120, 0x0d0e10u, bbuf) == IMG_BG_NONE && count_used() == 1;
        }
        bgra = bgra && texp;
        /* неудача - не навсегда: срок паузы вышел, картинка ещё на экране - rearm прямо в кадре;
         * аватары и значки после плохого ответа ждут 30 с, картинки/превью - 10 мин */
        img_forget();
        check(img_avatar_bgra(9, "0123456789abcdef0123456789abcdef", 20, 20, 0, avd) == IMG_BG_NONE, "картинки: аватар без растра - заказ (BG_NONE)");
        u64 ak9 = square_key("avatars", 9, "0123456789abcdef0123456789abcdef");
        Ent *ae9 = find_bg(ak9);
        check(ae9 && ae9->state == ST_WANT && ae9->url && strstr(ae9->url, "size=32"), "картинки: аватар заказан у CDN size=32");
        if (ae9) {
            dl_fail(ae9, fail_penalty(ae9, 500));   /* ответ есть, но не картинка */
            check(ae9->state == ST_FAIL && ae9->url, "картинки: после неудачи url сохранён (rearm перезапустит тот же адрес)");
            check(fail_penalty(ae9, 500) == 30000 && fail_penalty(ae9, 0) == 30000, "картинки: аватар после плохого ответа ждёт 30 с");
            Ent zz = {0};
            check(fail_penalty(&zz, 500) == 600000, "картинки: не-аватар после плохого ответа ждёт 10 мин");
            check(find_bg(ak9) == ae9 && ae9->state == ST_FAIL, "картинки: пауза не вышла - на экране не повторяется");
            for (int i = 0; i < NFAIL; i++) if (s_fail[i].key == ak9) s_fail[i].until = now_ms() - 1;
            check(find_bg(ak9) == ae9 && ae9->state == ST_WANT, "картинки: срок паузы вышел - rearm без прокрутки с экрана");
        }
        /* кэш мельче заказа (список 32, открыт крупный): перекачать крупнее - один раз, без шторма */
        img_forget();
        bool upg = img_avatar_bgra(11, "0123456789abcdef0123456789abcdef", 20, 20, 0, avd) == IMG_BG_NONE;
        u64 uk11 = square_key("avatars", 11, "0123456789abcdef0123456789abcdef");
        Ent *ue11 = find_bg(uk11);
        if (ue11) {
            u32 *sp11 = malloc((size_t)ue11->w * ue11->h * 4);
            if (sp11) { memset(sp11, 0x40, (size_t)ue11->w * ue11->h * 4); put_ready_pix(ue11, sp11); }
        }
        upg = upg && ue11 && ue11->state == ST_READY && ue11->w == 32;
        upg = upg && img_avatar_bgra(11, "0123456789abcdef0123456789abcdef", 200, 120, 0, bbuf) == IMG_BG_NONE;   /* крупный: side 256 */
        upg = upg && ue11->state == ST_WANT && ue11->w == 256 && ue11->up == 256 && !ue11->pix;
        upg = upg && img_avatar_bgra(11, "0123456789abcdef0123456789abcdef", 200, 120, 0, bbuf) == IMG_BG_NONE;   /* ждём: второй заказ не нужен */
        if (ue11) {
            u32 *bp11 = malloc((size_t)ue11->w * ue11->h * 4);
            if (bp11) { memset(bp11, 0x40, (size_t)ue11->w * ue11->h * 4); put_ready_pix(ue11, bp11); }
        }
        upg = upg && ue11->state == ST_READY && img_avatar_bgra(11, "0123456789abcdef0123456789abcdef", 200, 120, 0, bbuf) == IMG_BG_NEW;
        ue11->w = ue11->h = 32;                     /* «CDN вернул меньше заказа»: up=1 - перекачки нет, upscaled как раньше */
        s_bgbytes -= (size_t)256 * 256 * 4 - (size_t)32 * 32 * 4;   /* счётчик байтов растров - по-настоящему */
        upg = upg && img_avatar_bgra(11, "0123456789abcdef0123456789abcdef", 200, 120, 0, bbuf) == IMG_BG_KEEP;
        bgra = bgra && upg;
        check(upg, "картинки: крупный заказ перекачивает мелкий кэш аватара - один раз, без шторма");
        /* LRU картинок: больше BG_KEEP_N растров - старейший невидимый вон, живут последние показанные */
        img_forget();
        s_on = true;
        O.demo = false;
        bool lru = true;
        for (int i = 0; i < BG_KEEP_N + 4; i++) {    /* каждый - в своём кадре: i-й показан позже (i-1)-го */
            char au3[128], uu3[700];
            u64 kk3 = 0;
            int rw3 = 0, rh3 = 0;
            snprintf(au3, sizeof au3, "https://cdn.discordapp.com/attachments/9/%d/l.jpg", i + 1);
            u32 *bb3 = malloc((size_t)80 * 48 * 4);
            int rr = bb3 ? img_bgra(au3, 0, 0, 80, 48, 0x0d0e10u, bb3) : IMG_BG_NONE;
            free(bb3);
            bg_req(80, 48, 0, 0, &rw3, &rh3);        /* тот же размер запроса, что у img_bgra: ключ совпадёт */
            if (att_url(au3, rw3, rh3, false, uu3, sizeof uu3, &kk3)) {
                Ent *e3 = find_bg(kk3);
                if (e3) {
                    u32 *pp3 = malloc((size_t)e3->w * (size_t)e3->h * 4);
                    if (pp3) { memset(pp3, 0x40, (size_t)e3->w * (size_t)e3->h * 4); put_ready_pix(e3, pp3); }
                    else ent_free(e3);
                }
            }
            lru = lru && (rr == IMG_BG_NONE || rr == IMG_BG_NEW);
            img_frame();
        }
        int keptn = 0;
        FOR_ACT(e)
            if (e->state == ST_READY && e->kind == K_BG && !e->av && e->pix) keptn++;
        lru = lru && keptn == BG_KEEP_N;
        /* лимит аватаров: счёт AV_BG_N и байты AV_BG_BYTES, старейший невидимый вон */
        img_forget();
        for (int i = 0; i < AV_BG_N + 22; i++) {
            char hsh2[40];
            snprintf(hsh2, sizeof hsh2, "%032x", 7000 + i);
            u32 *ab2 = malloc((size_t)32 * 32 * 4);
            int rr2 = ab2 ? img_avatar_bgra(7000 + (u64)i, hsh2, 32, 32, 0, ab2) : IMG_BG_NONE;
            free(ab2);
            Ent *e4 = find_bg(square_key("avatars", 7000 + (u64)i, hsh2));
            if (e4) {
                u32 *pp4 = malloc((size_t)e4->w * (size_t)e4->h * 4);
                if (pp4) { memset(pp4, 0x40, (size_t)e4->w * (size_t)e4->h * 4); put_ready_pix(e4, pp4); }
                else ent_free(e4);
            }
            (void)rr2;
            img_frame();
        }
        size_t avb3 = 0;
        int avn3 = av_bg_n(&avb3);
        lru = lru && avn3 <= AV_BG_N && avb3 <= AV_BG_BYTES && avn3 > 0;
        img_forget();
        lru = lru && count_used() == 0 && s_bgbytes == 0;
        bgra = bgra && lru;
        free(bbuf);
        free(bbuf2);
        img_forget();
        bgra = bgra && count_used() == 0 && s_bgbytes == 0;
        check(bgra, "картинки: BGRA-кэш — NEW/KEEP по буферу, 2-3 мин - выгружен, LRU не больше 10 картинок, аватары в своих лимитах, забыт целиком");
    }
    s_on = was;
    O.demo = demo;
    return 0;
}
