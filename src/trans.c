/* Перевод сообщений (src/trans.c).
 * Встроенный переводчик: по пункту меню сообщения («Перевести») или автоматически (prefs()->trauto)
 * переводит текст через translate.googleapis.com (POST application/x-www-form-urlencoded, без заголовков
 * Discord и без куки; сеть — net.c: http_async_ext, строгий белый список хоста).
 * Кэш переводов отдельно от Message: msg_id + целевой язык, состояния NONE/LOADING/OK/ERR. Записи
 * вытесняются по давности (LRU), кроме тех, что в полёте; до 4 запросов одновременно, у каждого свой
 * токен — поздний ответ не портит новую запись. Ответ — cJSON-массив: [0] — сегменты перевода
 * ([i][0] — строка), [2] — определённый сервисом язык оригинала.
 * Автоперевод идёт по видимым в ленте сообщениям (ui.c передаёт их через trans_set_view), затем
 * по последним TR_AUTO_SCAN сообщениям канала (входящие), затем по остальной загруженной истории
 * (от видимого окна вверх, к более старым) — так переводятся и старые сообщения после прокрутки.
 * Ошибочный запрос не блокирует очередь: сообщение пропускается на время паузы повтора. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mc.h"

#define TR_URL "https://translate.googleapis.com/translate_a/single"
#define TR_CACHE_MAX 512                        /* записей кэша: вся загруженная лента (MAX_MSGS=400) + запас */
#define TR_FLIGHTS 4                            /* запросов в полёте одновременно */
#define TR_TEXT_MAX 16000                       /* байт исходного текста на запрос: целиком даже 4000 символов CJK/эмодзи */
#define TR_AUTO_SCAN 40                         /* автоперевод: свежие сообщения канала (в дополнение к видимым) */
#define TR_AUTO_GAP_MS 250                      /* пауза между автозапросами (плюс небольшой разброс до 400 мс) */
#define TR_FAIL_MAX 96                           /* сообщений, ждущих повтора после ошибки автоперевода */
#define TR_FAIL_BASE_MS 15000                    /* первая пауза перед повтором ошибки автоперевода */
#define TR_FAIL_CAP_MS 600000                    /* максимальная пауза повтора (10 мин) */
#define TR_AUTO_BACKOFF_CAP_MS 30000             /* общая пауза после серии ошибок (до 30 с) */
#define TR_RATE_BASE_MS 60000                    /* HTTP 429: общая пауза запросов перевода (с удвоением) */
#define TR_RATE_CAP_MS 900000                    /* максимум общей паузы при 429 (15 мин) */

/* Названия языков — по-русски (кириллица допустима в подписях, ui_en.h переводит их для EN-интерфейса). */
static const struct { const char *code, *name; } LANGS[] = {
    { "ru", "Русский" }, { "en", "Английский" }, { "uk", "Украинский" }, { "de", "Немецкий" },
    { "fr", "Французский" }, { "es", "Испанский" }, { "it", "Итальянский" }, { "pt", "Португальский" },
    { "pl", "Польский" }, { "tr", "Турецкий" }, { "zh-CN", "Китайский" }, { "ja", "Японский" }, { "ko", "Корейский" },
};
_Static_assert(sizeof LANGS / sizeof *LANGS == TRANS_LANG_COUNT, "trans: таблица языков разошлась с TRANS_LANG_COUNT");

int trans_lang_count(void) { return TRANS_LANG_COUNT; }
const char *trans_lang_code(int i) {
    if (i < 0 || i >= TRANS_LANG_COUNT) i = 0;
    return LANGS[i].code;
}
const char *trans_lang_name(int i) {
    if (i < 0 || i >= TRANS_LANG_COUNT) i = 0;
    return LANGS[i].name;
}   /* русское название; ui.c показывает его через tr() */
int trans_lang_index(const char *code) {
    if (!code) return -1;
    for (int i = 0; i < TRANS_LANG_COUNT; i++) if (!strcmp(LANGS[i].code, code)) return i;
    return -1;
}

/* ---------- кэш (отдельно от Message) ---------- */
typedef struct {
    u64 id;
    char *text, *src;
    int lang;
    u8 state;
    bool auto_req;
    u32 stamp;
    u32 token;
} TrEnt;
static TrEnt s_e[TR_CACHE_MAX];
static int s_ne;
static u32 s_clock;
static int s_gen;
static int s_epoch;                             /* растёт при полной очистке: старые ответы игнорируются */

typedef struct { bool used, auto_req; u64 id; u32 token; i64 started; } TrFlight;
static TrFlight s_fl[TR_FLIGHTS];
static int s_nfl;
static u32 s_tok;
static i64 s_auto_next;
static int s_auto_fail;
static u64 s_vis[TRANS_VIEW_MAX];                /* видимые сообщения ленты, сверху вниз */
static int s_nvis;
typedef struct { u64 id; i64 retry_at; u8 n; } TrFail;
static TrFail s_fail[TR_FAIL_MAX];               /* ошибки автоперевода: id и время следующей попытки */
static int s_nfail;
static i64 s_rate_until;                         /* HTTP 429: до этого момента новые запросы не шлём */
static i64 s_rate_pause;                         /* текущая длительность общей паузы (растёт при повторе 429) */
static bool s_rate_notified;                     /* об уведомлении «слишком много запросов перевода» сказали один раз */

static TrFail *fail_find(u64 id) {
    for (int i = 0; i < s_nfail; i++) if (s_fail[i].id == id) return &s_fail[i];
    return NULL;
}
static void fail_note(u64 id) {
    TrFail *f = fail_find(id);
    if (!f) {
        if (s_nfail >= TR_FAIL_MAX) {             /* таблица полна: вытесняем самый старый повтор */
            int vic = 0;
            for (int i = 1; i < s_nfail; i++) if (s_fail[i].retry_at < s_fail[vic].retry_at) vic = i;
            f = &s_fail[vic];
        } else f = &s_fail[s_nfail++];
        memset(f, 0, sizeof *f);
        f->id = id;
    }
    if (f->n < 15) f->n++;
    i64 d = TR_FAIL_BASE_MS;
    for (int i = 1; i < f->n && d < TR_FAIL_CAP_MS; i++) d *= 2;
    if (d > TR_FAIL_CAP_MS) d = TR_FAIL_CAP_MS;
    f->retry_at = now_ms() + d;
}
static bool fail_blocked(u64 id, i64 now) {
    const TrFail *f = fail_find(id);
    return f && now < f->retry_at;
}
static i64 fail_next_wake(void) {
    i64 t = INT64_MAX;
    for (int i = 0; i < s_nfail; i++) if (s_fail[i].retry_at < t) t = s_fail[i].retry_at;
    return t;
}
static void fail_forget_all(void) {
    s_nfail = 0;
    memset(s_fail, 0, sizeof s_fail);
}
/* 429 от сервиса: общая пауза для всех запросов (растёт при повторах), уведомление один раз. */
static void rate_hit(void) {
    if (s_rate_pause <= 0) s_rate_pause = TR_RATE_BASE_MS;
    else if (s_rate_pause < TR_RATE_CAP_MS) s_rate_pause *= 2;
    if (s_rate_pause > TR_RATE_CAP_MS) s_rate_pause = TR_RATE_CAP_MS;
    s_rate_until = now_ms() + s_rate_pause;
    if (!s_rate_notified) {
        s_rate_notified = true;
        ui_notice("%s", ui_tr("слишком много запросов перевода"));
    }
}

static TrEnt *ent_find(u64 id) {
    for (int i = 0; i < s_ne; i++) if (s_e[i].id == id) return &s_e[i];
    return NULL;
}
static void ent_clear_text(TrEnt *e) {
    free(e->text); e->text = NULL;
    free(e->src); e->src = NULL;
}
static void ent_remove(TrEnt *e) {
    int i = (int)(e - s_e);
    ent_clear_text(e);
    if (i >= 0 && i < s_ne - 1) s_e[i] = s_e[s_ne - 1];
    if (s_ne > 0) { s_ne--; memset(&s_e[s_ne], 0, sizeof s_e[s_ne]); }
}
static void flight_cancel_id(u64 id) {
    for (int i = 0; i < TR_FLIGHTS; i++)
        if (s_fl[i].used && s_fl[i].id == id) { s_fl[i].used = false; s_fl[i].token = 0; s_nfl--; }
}
/* Место для нового запроса: до TR_FLIGHTS; при переполнении отменяем самый старый (его запись — ERR). */
static bool flight_room(void) {
    if (s_nfl < TR_FLIGHTS) return true;
    int old = -1;
    for (int i = 0; i < TR_FLIGHTS; i++)
        if (s_fl[i].used && (old < 0 || s_fl[i].started < s_fl[old].started)) old = i;
    if (old < 0) return false;
    TrEnt *e = ent_find(s_fl[old].id);
    if (e && e->state == TRANS_LOADING && e->token == s_fl[old].token) { e->state = TRANS_ERR; e->auto_req = false; }
    s_fl[old].used = false;
    s_fl[old].token = 0;
    s_nfl--;
    s_gen++;
    return true;
}
static TrEnt *ent_get(u64 id) {
    TrEnt *e = ent_find(id);
    if (e) { e->stamp = ++s_clock; return e; }
    if (s_ne >= TR_CACHE_MAX) {
        int vic = -1;
        for (int i = 0; i < s_ne; i++) {
            if (s_e[i].state == TRANS_LOADING) continue;
            if (vic < 0 || s_e[i].stamp < s_e[vic].stamp) vic = i;
        }
        if (vic < 0) vic = 0;
        if (s_e[vic].state == TRANS_LOADING) flight_cancel_id(s_e[vic].id);
        ent_remove(&s_e[vic]);
    }
    e = &s_e[s_ne++];
    memset(e, 0, sizeof *e);
    e->id = id;
    e->stamp = ++s_clock;
    return e;
}

int trans_gen(void) { return s_gen; }
int trans_state(u64 msg_id) { const TrEnt *e = ent_find(msg_id); return e ? e->state : TRANS_NONE; }
const char *trans_text(u64 msg_id) { const TrEnt *e = ent_find(msg_id); return e && e->state == TRANS_OK ? e->text : NULL; }
const char *trans_src(u64 msg_id) { const TrEnt *e = ent_find(msg_id); return e && e->state == TRANS_OK && e->src ? e->src : ""; }

/* ---------- подготовка текста ---------- */
bool trans_prepare(const char *in, Buf *out) {
    if (!in || !out) return false;
    const char *p = in;
    while (*p && out->len < TR_TEXT_MAX) {
        const char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len > 0 && p[len - 1] == '\r') len--;
        if (len > 0 && !memchr(p, ATT_MARK, len)) {   /* строки-вложения (0x01) не переводим */
            size_t sep = out->len > 0 ? 1 : 0;
            size_t avail = TR_TEXT_MAX - out->len;
            if (avail <= sep) break;
            size_t add = len, room = avail - sep;
            bool cut = add > room;
            if (cut) {
                add = room;
                while (add > 0 && ((unsigned char)p[add] & 0xC0) == 0x80) add--;   /* не рвать UTF-8 */
            }
            if (add > 0) {
                if (sep) buf_put(out, "\n", 1);
                buf_put(out, p, add);
            }
            if (cut) break;
        }
        if (!e) break;
        p = e + 1;
    }
    return out->len > 0;
}

/* Дописать строку эмбеда отдельной строкой запроса в пределах TR_TEXT_MAX (не рвать UTF-8). */
static void tr_add_line(Buf *out, const char *s) {
    if (!s || !*s || out->len >= TR_TEXT_MAX) return;
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\r' || s[len - 1] == '\n')) len--;
    if (!len) return;
    if (out->len > 0) {
        if (out->len + 1 >= TR_TEXT_MAX) return;
        buf_put(out, "\n", 1);
    }
    size_t room = TR_TEXT_MAX - out->len;
    size_t add = len > room ? room : len;
    if (add < len) while (add > 0 && ((unsigned char)s[add] & 0xC0) == 0x80) add--;
    if (add) buf_put(out, s, add);
}
/* Текст для перевода: содержимое сообщения (без строк-вложений) и видимые тексты эмбедов. */
bool trans_prepare_msg(const Message *m, Buf *out) {
    if (!m || !out) return false;
    if (m->content) trans_prepare(m->content, out);
    for (int ei = 0; ei < m->nemb; ei++) {
        const Embed *e = &m->emb[ei];
        if (!e) continue;
        tr_add_line(out, embed_str(e, EM_PROVIDER));
        tr_add_line(out, embed_str(e, EM_AUTHOR));
        tr_add_line(out, embed_str(e, EM_TITLE));
        tr_add_line(out, embed_str(e, EM_DESC));
        for (int fi = 0; fi < e->nf; fi++) {
            const char *nm = NULL, *val = NULL; bool inl = false;
            if (!embed_field(e, fi, &nm, &val, &inl)) continue;
            tr_add_line(out, nm);
            tr_add_line(out, val);
        }
        tr_add_line(out, embed_str(e, EM_FOOTER));
    }
    return out->len > 0;
}

/* ---------- маска ссылок, доменов и разметки Discord ----------
 * Сервис перевода не должен трогать адреса и токены (<@id>, <#id>, <:emoji:id>): на время запроса
 * они заменяются плейсхолдерами из скобок и цифр ([[0]], [[1]], ...), а после ответа возвращаются
 * как были. Глубина скобок — по максимальной серии '[' в исходнике + 1 (не короче двух), чтобы
 * плейсхолдер не совпал с собственным текстом сообщения. */
static bool tr_alnum(unsigned char c) { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }
static bool tr_hostch(unsigned char c) { return tr_alnum(c) || c == '-' || c == '_'; }
static bool tr_urldelim(unsigned char c) {
    return c == 0 || c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '<' || c == '>' ||
           c == '"' || c == '\'' || c == '`';
}
static bool tr_ci_prefix(const char *s, size_t n, size_t i, const char *pre) {
    size_t l = strlen(pre);
    if (i + l > n) return false;
    for (size_t k = 0; k < l; k++) {
        unsigned char a = (unsigned char)s[i + k], b = (unsigned char)pre[k];
        if (a >= 'A' && a <= 'Z') a = (unsigned char)(a + 32);
        if (a != b) return false;
    }
    return true;
}
/* Разметка Discord: <@id>, <@!id>, <@&id>, <#id>, <:name:id>, <a:name:id>, <t:...:R>. */
static bool tr_discord_tok(const char *s, size_t i, size_t n, size_t *end) {
    if (i + 3 >= n || s[i] != '<') return false;
    size_t j = i + 1;
    if (s[j] == '@' || s[j] == '#') {
        j++;
        if (j < n && (s[j] == '!' || s[j] == '&')) j++;
    } else if (s[j] == ':' || (s[j] == 't' && j + 1 < n && s[j + 1] == ':')) {
        j++;
    } else if (s[j] == 'a' && j + 1 < n && s[j + 1] == ':') {
        j += 2;
    } else return false;
    size_t lim = i + 1 + 96;
    if (lim > n) lim = n;
    size_t k = j;
    bool digit = false;
    for (; k < lim; k++) {
        unsigned char c = (unsigned char)s[k];
        if (c == '>') break;
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '<') return false;
        if (c >= '0' && c <= '9') digit = true;
        else if (!tr_alnum(c) && c != '_' && c != ':' && c != '-' && c != '+' && c != '.' && c != '~') return false;
    }
    if (k >= lim || s[k] != '>' || !digit) return false;
    *end = k + 1;
    return true;
}
/* Голый домен (discord.gg/incorrectly, example.com/a?b=1, www.site.ru): хост с точкой и буквенным
 * TLD (или xn--), необязательные порт и путь/запрос до разделителя. */
static bool tr_domain_at(const char *s, size_t i, size_t n, size_t *end) {
    size_t k = i;
    int labels = 0;
    size_t last_len = 0;
    const char *last = NULL;
    while (k < n) {
        size_t st = k;
        while (k < n && (tr_alnum((unsigned char)s[k]) || s[k] == '-')) k++;
        size_t l = k - st;
        if (!l || l > 63 || s[st] == '-' || s[k - 1] == '-') return false;
        labels++;
        last = s + st;
        last_len = l;
        if (k < n && s[k] == '.' && k + 1 < n && tr_alnum((unsigned char)s[k + 1])) { k++; continue; }
        break;
    }
    if (labels < 2 || last_len < 2 || last_len > 24) return false;
    bool alpha = true;
    for (size_t z = 0; z < last_len; z++)
        if (!((last[z] >= 'a' && last[z] <= 'z') || (last[z] >= 'A' && last[z] <= 'Z'))) { alpha = false; break; }
    if (!alpha) {
        bool puny = last_len > 4 && (last[0] | 32) == 'x' && (last[1] | 32) == 'n' && last[2] == '-' && last[3] == '-';
        if (!puny) return false;
    }
    size_t e = k;
    if (e < n && s[e] == ':' && e + 1 < n && s[e + 1] >= '0' && s[e + 1] <= '9') {
        e++;
        while (e < n && s[e] >= '0' && s[e] <= '9') e++;
    }
    if (e < n && (s[e] == '/' || s[e] == '?' || s[e] == '#'))
        while (e < n && !tr_urldelim((unsigned char)s[e])) e++;
    *end = e;
    return e > i;
}
bool trans_mask(const char *in, Buf *out, TrMask *mk) {
    if (!in || !out || !mk) return false;
    memset(mk, 0, sizeof *mk);
    int depth = 2;
    size_t run = 0;
    for (const char *p = in; *p; p++) {
        if (*p == '[') {
            if (++run + 1 > (size_t)depth) depth = (int)run + 1;
            if (depth > 8) depth = 8;
        } else run = 0;
    }
    mk->depth = depth;
    size_t n = strlen(in), i = 0;
    while (i < n) {
        size_t e = 0;
        bool m = false;
        if (in[i] == '<') m = tr_discord_tok(in, i, n, &e);
        if (!m && (tr_ci_prefix(in, n, i, "http://") || tr_ci_prefix(in, n, i, "https://"))) {
            e = i;
            while (e < n && !tr_urldelim((unsigned char)in[e])) e++;
            m = e > i;
        }
        if (!m) {
            bool bnd = i == 0 || !(tr_hostch((unsigned char)in[i - 1]) || in[i - 1] == '.');
            if (bnd && tr_alnum((unsigned char)in[i])) m = tr_domain_at(in, i, n, &e);
        }
        if (m && e > i) {
            if (mk->n >= mk->cap) {
                int nc = mk->cap ? mk->cap * 2 : 8;
                char **nt = xrealloc(mk->tok, (size_t)nc * sizeof *nt);
                mk->tok = nt; mk->cap = nc;
            }
            size_t tl = e - i;
            char *tok = xmalloc(tl + 1);
            memcpy(tok, in + i, tl); tok[tl] = 0;
            int idx = mk->n;
            mk->tok[mk->n++] = tok;
            for (int k = 0; k < depth; k++) buf_put(out, "[", 1);
            char num[24];
            int ln = snprintf(num, sizeof num, "%d", idx);
            if (ln > 0) buf_put(out, num, (size_t)ln);
            for (int k = 0; k < depth; k++) buf_put(out, "]", 1);
            i = e;
            continue;
        }
        buf_put(out, in + i, 1);
        i++;
    }
    return true;
}
void trans_mask_free(TrMask *mk) {
    if (!mk) return;
    for (int i = 0; i < mk->n; i++) free(mk->tok[i]);
    free(mk->tok);
    memset(mk, 0, sizeof *mk);
}
/* Плейсхолдер в переводе: скобки и цифры, между ними сервис мог вставить пробелы/переносы. */
static bool tr_ph_at(const char *s, size_t len, size_t i, const TrMask *mk, size_t *adv, const char **tok) {
    int depth = mk->depth > 0 ? mk->depth : 2;
    size_t p = i;
    int ob = 0;
    while (p < len && ob < depth) {
        if (s[p] == '[') { ob++; p++; }
        else if (s[p] == ' ' || s[p] == '\t' || s[p] == '\n' || s[p] == '\r') p++;
        else break;
    }
    if (ob < depth) return false;
    while (p < len && s[p] == '[') p++;
    while (p < len && (s[p] == ' ' || s[p] == '\t' || s[p] == '\n' || s[p] == '\r')) p++;
    int num = 0, nd = 0;
    while (p < len && s[p] >= '0' && s[p] <= '9' && nd < 9) { num = num * 10 + (s[p] - '0'); p++; nd++; }
    if (!nd || num < 0 || num >= mk->n) return false;
    while (p < len && (s[p] == ' ' || s[p] == '\t' || s[p] == '\n' || s[p] == '\r')) p++;
    int cb = 0;
    while (p < len && cb < depth) {
        if (s[p] == ']') { cb++; p++; }
        else if (s[p] == ' ' || s[p] == '\t' || s[p] == '\n' || s[p] == '\r') p++;
        else break;
    }
    if (cb < depth) return false;
    *adv = p - i;
    *tok = mk->tok[num];
    return true;
}
void trans_unmask(Buf *out, const TrMask *mk) {
    if (!out || !out->p || !out->len || !mk || !mk->n || mk->depth < 2) return;
    Buf r = {0};
    const char *s = out->p;
    size_t n = out->len;
    for (size_t i = 0; i < n; ) {
        if (s[i] == '[') {
            size_t adv = 0;
            const char *tok = NULL;
            if (tr_ph_at(s, n, i, mk, &adv, &tok) && tok && adv > 0) {
                buf_puts(&r, tok);
                i += adv;
                continue;
            }
        }
        buf_put(&r, s + i, 1);
        i++;
    }
    buf_free(out);
    *out = r;
}

/* ---------- определение языка по письменности ---------- */
enum { SC_LAT, SC_CYR, SC_HAN, SC_KANA, SC_HANG, SC_GREEK, SC_ARAB, SC_HEB, SC_THAI, SC_DEVA, SC_N };
const char *trans_detect(const char *s) {
    if (!s) return NULL;
    int cnt[SC_N] = {0}, order[SC_N], no = 0, total = 0;
    bool uk_soft = false, uk_strong = false, be_c = false;
    for (const char *p = s; *p; ) {
        u32 c;
        int n = utf8_dec(p, &c);
        p += n;
        int sc = -1;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= 0xC0 && c <= 0x24F && c != 0xD7 && c != 0xF7)) sc = SC_LAT;
        else if (c >= 0x400 && c <= 0x52F) {
            sc = SC_CYR;
            if (c == 0x456 || c == 0x406) uk_soft = true;
            if (c == 0x457 || c == 0x407 || c == 0x454 || c == 0x404 || c == 0x491 || c == 0x490) uk_strong = true;
            if (c == 0x45E || c == 0x40E) be_c = true;
        }
        else if (c >= 0x370 && c <= 0x3FF) sc = SC_GREEK;
        else if ((c >= 0x590 && c <= 0x5FF)) sc = SC_HEB;
        else if ((c >= 0x600 && c <= 0x6FF) || (c >= 0x750 && c <= 0x77F) || (c >= 0x8A0 && c <= 0x8FF) ||
                 (c >= 0xFB50 && c <= 0xFDFF) || (c >= 0xFE70 && c <= 0xFEFF)) sc = SC_ARAB;
        else if (c >= 0xE00 && c <= 0xE7F) sc = SC_THAI;
        else if (c >= 0x900 && c <= 0x97F) sc = SC_DEVA;
        else if ((c >= 0x3040 && c <= 0x30FF) || (c >= 0x31F0 && c <= 0x31FF)) sc = SC_KANA;
        else if ((c >= 0x4E00 && c <= 0x9FFF) || (c >= 0x3400 && c <= 0x4DBF) || (c >= 0xF900 && c <= 0xFAFF)) sc = SC_HAN;
        else if ((c >= 0xAC00 && c <= 0xD7AF) || (c >= 0x1100 && c <= 0x11FF) || (c >= 0x3130 && c <= 0x318F)) sc = SC_HANG;
        if (sc < 0) continue;
        if (!cnt[sc]) order[no++] = sc;
        cnt[sc]++;
        total++;
    }
    if (!total) return NULL;
    int best = order[0];
    for (int i = 1; i < no; i++) if (cnt[order[i]] > cnt[best]) best = order[i];
    switch (best) {
    case SC_LAT: return "en";
    case SC_CYR:
        if (be_c && !uk_strong) return "be";
        if (uk_soft || uk_strong) return "uk";
        return "ru";
    case SC_HAN: case SC_KANA: return cnt[SC_KANA] > 0 ? "ja" : "zh-CN";
    case SC_HANG: return "ko";
    case SC_GREEK: return "el";
    case SC_ARAB: return "ar";
    case SC_HEB: return "he";
    case SC_THAI: return "th";
    case SC_DEVA: return "hi";
    default: return NULL;
    }
}

/* ---------- разбор ответа translate_a/single ---------- */
bool trans_parse_response(const char *text, size_t len, Buf *out, char *src, size_t srcn) {
    if (src && srcn) src[0] = 0;
    if (!out || !text) return false;
    cJSON *root = json_parse(text, len);
    bool ok = false;
    if (cJSON_IsArray(root)) {
        const cJSON *segs = cJSON_GetArrayItem(root, 0);
        if (cJSON_IsArray(segs)) {
            const cJSON *seg;
            cJSON_ArrayForEach(seg, segs) {
                if (!cJSON_IsArray(seg)) continue;
                const cJSON *s0 = cJSON_GetArrayItem(seg, 0);
                if (cJSON_IsString(s0) && s0->valuestring) buf_puts(out, s0->valuestring);
            }
            ok = out->len > 0;
        }
        const cJSON *lang = cJSON_GetArrayItem(root, 2);
        if (src && srcn && cJSON_IsString(lang) && lang->valuestring) snprintf(src, srcn, "%s", lang->valuestring);
    }
    json_done();
    return ok;
}

/* ---------- запросы ---------- */
typedef struct { u32 token; int epoch; TrMask mk; } TrCtx;
static void tr_ctx_free(TrCtx *c) {
    if (!c) return;
    trans_mask_free(&c->mk);
    free(c);
}

static void tr_cb(Resp *r, void *ctx) {
    TrCtx *c = ctx;
    if (!c) return;
    int slot = -1;
    for (int i = 0; i < TR_FLIGHTS; i++) if (s_fl[i].used && s_fl[i].token == c->token) { slot = i; break; }
    if (slot < 0 || c->epoch != s_epoch) { tr_ctx_free(c); return; }
    u64 id = s_fl[slot].id;
    s_fl[slot].used = false;
    s_fl[slot].token = 0;
    s_nfl--;
    TrEnt *e = ent_find(id);
    if (!e || e->state != TRANS_LOADING || e->token != c->token) { tr_ctx_free(c); return; }
    Buf txt = {0};
    char src[24] = "";
    bool limited = r && r->status == 429;
    bool ok = r && r->status == 200 && r->body.p &&
              trans_parse_response(r->body.p, r->body.len, &txt, src, sizeof src) && txt.len > 0;
    if (ok) trans_unmask(&txt, &c->mk);
    if (ok && txt.len > 0) {
        ent_clear_text(e);
        e->text = xstrdup(txt.p ? txt.p : "");
        e->src = xstrdup(src);
        e->state = TRANS_OK;
        e->auto_req = false;
        s_rate_pause = 0;
        s_rate_until = 0;
        s_rate_notified = false;
        fail_forget_all();                      /* сервис ожил: снимаем паузы повтора у всех */
        s_auto_fail = 0;
    } else {
        if (limited) rate_hit();
        if (e->auto_req) {
            /* автоперевод: ошибку строкой в ленте не показываем — убираем запись и позже пробуем снова;
             * само сообщение на время паузы пропускается, чтобы ошибка не задерживала остальные */
            ent_remove(e);
            fail_note(id);
            if (s_auto_fail < 15) s_auto_fail++;
            i64 d = 2000LL * s_auto_fail;
            if (d > TR_AUTO_BACKOFF_CAP_MS) d = TR_AUTO_BACKOFF_CAP_MS;
            s_auto_next = now_ms() + d;
        } else {
            ent_clear_text(e);
            e->state = TRANS_ERR;
            e->auto_req = false;
        }
    }
    buf_free(&txt);
    s_gen++;
    tr_ctx_free(c);
    ui_dirty();
}

static bool tr_start(u64 id, bool auto_req) {
    Message *m = msg_find(id, NULL);
    if (!m) return false;
    Buf q = {0};
    if (!trans_prepare_msg(m, &q) || q.len == 0) {
        buf_free(&q);
        if (!auto_req) ui_notice("%s", ui_tr("нечего переводить"));
        return false;
    }
    int lang = prefs()->trlang;
    if (lang < 0 || lang >= TRANS_LANG_COUNT) lang = 0;
    if (now_ms() < s_rate_until) {              /* общая пауза после 429: не долбим сервис */
        buf_free(&q);
        if (!auto_req) {
            TrEnt *e0 = ent_find(id);
            if (!e0) e0 = ent_get(id);
            if (e0 && e0->state != TRANS_OK) { e0->state = TRANS_ERR; e0->auto_req = false; }
            s_gen++;
            ui_notice("%s", ui_tr("слишком много запросов перевода"));
            ui_dirty();
        }
        return false;
    }
    if (!flight_room()) {
        buf_free(&q);
        if (!auto_req) ui_notice("%s", ui_tr("слишком много запросов перевода"));
        return false;
    }
    TrMask mk = {0};
    Buf masked = {0};
    trans_mask(q.p ? q.p : "", &masked, &mk);
    buf_free(&q);
    flight_cancel_id(id);
    TrEnt *e = ent_get(id);
    ent_clear_text(e);
    e->lang = lang;
    e->state = TRANS_LOADING;
    e->auto_req = auto_req;
    e->token = ++s_tok;
    if (!e->token) e->token = ++s_tok;
    s_gen++;
    int slot = -1;
    for (int i = 0; i < TR_FLIGHTS; i++) if (!s_fl[i].used) { slot = i; break; }
    if (slot < 0) {
        if (auto_req) ent_remove(e); else e->state = TRANS_ERR;
        s_gen++;
        buf_free(&masked);
        trans_mask_free(&mk);
        return false;
    }
    Buf body = {0};
    buf_puts(&body, "client=gtx&sl=auto&tl=");
    buf_puts(&body, trans_lang_code(lang));
    buf_puts(&body, "&dt=t&q=");
    url_encode(masked.p ? masked.p : "", &body);
    buf_free(&masked);
    TrCtx *c = xmalloc(sizeof *c);
    c->token = e->token;
    c->epoch = s_epoch;
    c->mk = mk;
    s_fl[slot] = (TrFlight){ .used = true, .auto_req = auto_req, .id = id, .token = e->token, .started = now_ms() };
    s_nfl++;
    bool queued = http_async_ext(TR_URL, body.p ? body.p : "", tr_cb, c);
    buf_free(&body);
    if (!queued) {                              /* не поставили и cb не звали: снять полёт и пометить ошибкой */
        if (s_fl[slot].used && s_fl[slot].token == c->token) { s_fl[slot].used = false; s_fl[slot].token = 0; s_nfl--; }
        TrEnt *e2 = ent_find(id);
        if (e2 && e2->state == TRANS_LOADING && e2->token == c->token) {
            if (auto_req) ent_remove(e2);
            else { e2->state = TRANS_ERR; e2->auto_req = false; }
            s_gen++;
        }
        tr_ctx_free(c);
    }
    return true;
}

void trans_request(u64 msg_id) {
    tr_start(msg_id, false);
    ui_dirty();
}
void trans_action(u64 msg_id) {
    TrEnt *e = ent_find(msg_id);
    if (!e) { tr_start(msg_id, false); return; }
    if (e->state == TRANS_LOADING) flight_cancel_id(msg_id);
    ent_remove(e);
    s_gen++;
    ui_dirty();
}
void trans_msg_drop(u64 msg_id) {
    TrEnt *e = ent_find(msg_id);
    if (!e) return;
    if (e->state == TRANS_LOADING) flight_cancel_id(msg_id);
    ent_remove(e);
    s_gen++;
}
void trans_set_view(const u64 *ids, int n) {
    if (n < 0 || !ids) n = 0;
    if (n > TRANS_VIEW_MAX) n = TRANS_VIEW_MAX;
    if (n == s_nvis && (n == 0 || !memcmp(s_vis, ids, (size_t)n * sizeof *ids))) return;
    if (n) memcpy(s_vis, ids, (size_t)n * sizeof *ids);
    s_nvis = n;
}
void trans_clear(void) {
    for (int i = 0; i < s_ne; i++) ent_clear_text(&s_e[i]);
    memset(s_e, 0, sizeof s_e);
    s_ne = 0;
    memset(s_fl, 0, sizeof s_fl);
    s_nfl = 0;
    s_nvis = 0;
    s_nfail = 0;
    memset(s_fail, 0, sizeof s_fail);
    s_epoch++;
    s_gen++;
    s_auto_next = 0;
    s_auto_fail = 0;
    s_rate_until = 0;
    s_rate_pause = 0;
    s_rate_notified = false;
}

/* ---------- автоперевод ---------- */
/* Индекс сообщения по id: S.msgs отсортирован по возрастанию id (msg_insert). */
static int msg_index(u64 id) {
    int lo = 0, hi = S.nmsgs - 1;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        u64 v = S.msgs[mid].id;
        if (v == id) return mid;
        if (v < id) lo = mid + 1;
        else hi = mid - 1;
    }
    return -1;
}
static bool auto_ok(int i, const char *tcode, i64 now) {
    const Message *m = &S.msgs[i];
    if (!m->id || m->author_id == S.me_id || m->state != MS_SENT) return false;
    if (ent_find(m->id) || fail_blocked(m->id, now)) return false;
    Buf q = {0};
    if (!trans_prepare_msg(m, &q) || q.len == 0) { buf_free(&q); return false; }
    TrMask mk = {0};
    Buf mq = {0};
    trans_mask(q.p ? q.p : "", &mq, &mk);       /* язык — по тексту без ссылок и токенов */
    const char *det = mq.len ? trans_detect(mq.p) : NULL;
    bool ok = det && strcmp(det, tcode) != 0;
    trans_mask_free(&mk);
    buf_free(&mq);
    buf_free(&q);
    return ok;
}
static bool auto_candidate(i64 now, int *out_i) {
    if (!prefs()->trauto || O.demo || O.cli || S.nmsgs <= 0) return false;
    int tl = prefs()->trlang;
    if (tl < 0 || tl >= TRANS_LANG_COUNT) tl = 0;
    const char *tcode = trans_lang_code(tl);
    /* 1. Видимые в ленте сообщения, сверху вниз (как читает пользователь): после прокрутки
     * вверх переводятся именно они, а не только последние TR_AUTO_SCAN сообщений канала. */
    int first_vis = -1, last_vis = -1;
    for (int k = 0; k < s_nvis; k++) {
        int idx = msg_index(s_vis[k]);
        if (idx < 0) continue;
        if (first_vis < 0 || idx < first_vis) first_vis = idx;
        if (idx > last_vis) last_vis = idx;
        if (auto_ok(idx, tcode, now)) { *out_i = idx; return true; }
    }
    /* 2. Свежие входящие канала — новые первыми (и запас, если лента ещё не отрисована). */
    int lo = S.nmsgs - TR_AUTO_SCAN;
    if (lo < 0) lo = 0;
    for (int i = S.nmsgs - 1; i >= lo; i--) if (auto_ok(i, tcode, now)) { *out_i = i; return true; }
    /* 3. Остальная загруженная история: сначала ближайшие выше видимого окна (туда листают
     * дальше вверх), затем промежуток до свежих сообщений, затем дыры внутри видимого окна. */
    if (first_vis > 0) {
        for (int i = first_vis - 1; i >= 0; i--) if (auto_ok(i, tcode, now)) { *out_i = i; return true; }
    }
    if (last_vis >= 0) {
        for (int i = last_vis + 1; i < lo; i++) if (auto_ok(i, tcode, now)) { *out_i = i; return true; }
        for (int i = last_vis - 1; i > first_vis; i--) if (auto_ok(i, tcode, now)) { *out_i = i; return true; }
    } else {
        for (int i = lo - 1; i >= 0; i--) if (auto_ok(i, tcode, now)) { *out_i = i; return true; }
    }
    return false;
}
void trans_tick(void) {
    if (!prefs()->trauto || O.demo || O.cli || S.nmsgs <= 0) return;
    if (s_nfl > 0) return;                      /* один запрос перевода за раз (и автоперевод ждёт ручной) */
    i64 now = now_ms();
    if (now < s_rate_until) return;             /* 429: общая пауза всех запросов */
    if (now < s_auto_next) return;
    int idx = -1;
    if (!auto_candidate(now, &idx)) return;
    if (tr_start(S.msgs[idx].id, true)) s_auto_next = now + TR_AUTO_GAP_MS + (now % 150);
}
i64 trans_next_wake(void) {
    if (!prefs()->trauto || O.demo || O.cli || S.nmsgs <= 0) return INT64_MAX;
    if (s_nfl > 0) return INT64_MAX;
    i64 now = now_ms();
    if (s_rate_until > now) return s_rate_until;
    if (s_auto_next > now) return s_auto_next;
    int idx = -1;
    if (auto_candidate(now, &idx)) return s_auto_next;
    return fail_next_wake();
}
