/* Токен: живёт только в закреплённых страницах (не уходят в подкачку и в дампы),
 * хранится только в системном хранилище секретов, вводится скрыто. Копии затираются. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mc.h"
#include "plat.h"

#define TOKEN_MAX 256
#define SCRATCH_CAP 8192

#define VLESS_AREA 16384

/* Раскладка защищённой области: [токен][заголовок Authorization][scratch для IDENTIFY/RESUME]
 * [область VLESS: ссылка, разобранные поля, логин и пароль локального SOCKS — её размечает vless.c] */
typedef struct {
    char token[TOKEN_MAX];
    char auth[TOKEN_MAX + 32];
    char scratch[SCRATCH_CAP];
    union { char raw[VLESS_AREA]; max_align_t align; } vless;
} Secret;

/* Временно здесь, до переноса в mc.h (раздел secret.c): защищённая область для vless.c,
 * NULL — область не выделена (secret_init не вызван или уже secret_destroy). */
void *secret_vless_area(size_t *cap);

static Secret *g_sec;
static size_t g_sec_size;

bool secret_init(void) {
    g_sec_size = (sizeof(Secret) + 4095) & ~(size_t)4095;
    g_sec = plat_pages(g_sec_size);
    if (!g_sec) return false;
    plat_lock(g_sec, g_sec_size);
    return true;
}

static bool token_ok(const char *t, size_t n) {
    if (n < 20 || n >= TOKEN_MAX) return false;
    for (size_t i = 0; i < n; i++) {
        char c = t[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-'))
            return false;
    }
    return true;
}

void secret_set(const char *token, size_t n) {
    plat_wipe(g_sec->token, sizeof g_sec->token);
    plat_wipe(g_sec->auth, sizeof g_sec->auth);
    if (!token_ok(token, n)) return;
    memcpy(g_sec->token, token, n);
    memcpy(g_sec->auth, "Authorization: ", 15);
    memcpy(g_sec->auth + 15, token, n);
}
const char *secret_token(void) { return g_sec && g_sec->token[0] ? g_sec->token : NULL; }
const char *secret_auth_header(void) { return g_sec->auth; }
char *secret_scratch(size_t *cap) { *cap = SCRATCH_CAP; return g_sec->scratch; }
void *secret_vless_area(size_t *cap) {
    *cap = g_sec ? VLESS_AREA : 0;
    return g_sec ? g_sec->vless.raw : NULL;
}

void secret_destroy(void) {
    if (!g_sec) return;
    plat_wipe(g_sec, g_sec_size);
    plat_unlock(g_sec, g_sec_size);
    plat_pages_free(g_sec, g_sec_size);
    g_sec = NULL;
}

/* ---------- несколько сохранённых аккаунтов ----------
 * Токены — в системном хранилище ("acct0".."acct5"), подписи — записью "accts" (строки
 * "slot<TAB>id<TAB>аватар<TAB>имя"). В памяти — только подписи; токены читаются в защищённую область. */
#define ACCT_KEY "accts"
typedef struct { int slot; u64 id; char av[40]; char name[80]; } Acct;
static Acct g_acct[ACCT_MAX];
static int g_nacct;
static bool g_acct_done;

static void acct_entry(int slot, char out[16]) { snprintf(out, 16, "acct%d", slot); }
/* имя/аватар для записи: без управляющих символов и табов, UTF-8 не рвём */
static void acct_clean(char *dst, size_t n, const char *s) {
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p && o + 1 < n; ) {
        unsigned char c = *p;
        if (c == '\t' || c == '\n' || c == '\r' || c < 0x20) { dst[o++] = ' '; p++; continue; }
        size_t ln = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 1;
        if (o + ln >= n) break;
        size_t k = 1;
        while (k < ln && p[k]) k++;
        for (size_t j = 0; j < k; j++) dst[o++] = (char)p[j];
        p += k;
    }
    dst[o] = 0;
}
static bool acct_save_meta(void) {
    Buf b = {0};
    for (int i = 0; i < g_nacct; i++)
        buf_printf(&b, "%d\t%llu\t%s\t%s\n", g_acct[i].slot, (unsigned long long)g_acct[i].id, g_acct[i].av, g_acct[i].name);
    bool ok = keyring_save(ACCT_KEY, b.p ? b.p : "", b.len);
    if (b.p) {
        if (b.len) plat_wipe(b.p, b.len);
        buf_free(&b);
    }
    return ok;
}
static void acct_parse(const char *s) {
    g_nacct = 0;
    g_acct_done = true;
    if (!s) return;
    const char *p = s;
    while (*p && g_nacct < ACCT_MAX) {
        const char *e = strchr(p, '\n');
        size_t ln = e ? (size_t)(e - p) : strlen(p);
        char line[256];
        if (ln >= sizeof line) ln = sizeof line - 1;
        memcpy(line, p, ln);
        line[ln] = 0;
        p = e ? e + 1 : p + strlen(p);
        char *t1 = strchr(line, '\t');
        if (!t1) continue;
        *t1++ = 0;
        char *t2 = strchr(t1, '\t');
        if (!t2) continue;
        *t2++ = 0;
        char *t3 = strchr(t2, '\t');
        if (!t3) continue;
        *t3++ = 0;
        int slot = atoi(line);
        u64 id = strtoull(t1, NULL, 10);
        if (slot < 0 || slot >= ACCT_MAX || !id) continue;
        bool dup = false;
        for (int i = 0; i < g_nacct; i++) if (g_acct[i].slot == slot || g_acct[i].id == id) dup = true;
        if (dup) continue;
        g_acct[g_nacct].slot = slot;
        g_acct[g_nacct].id = id;
        acct_clean(g_acct[g_nacct].av, sizeof g_acct[g_nacct].av, t2);
        acct_clean(g_acct[g_nacct].name, sizeof g_acct[g_nacct].name, t3);
        g_nacct++;
    }
}
static void acct_ensure(void) {
    if (g_acct_done) return;
    size_t cap;
    char *buf = secret_scratch(&cap);
    int n = keyring_load(ACCT_KEY, buf, cap < 2048 ? cap - 1 : 2048);
    if (n >= 0 && (size_t)n < cap) {
        buf[n] = 0;
        acct_parse(buf);
    } else {
        g_acct_done = true;
        g_nacct = 0;
    }
    plat_wipe(buf, cap);
}
int acct_count(void) {
    if (O.demo) return 0;
    acct_ensure();
    return g_nacct;
}
bool acct_info(int i, u64 *id, char *name, size_t nn, char *av, size_t an) {
    if (O.demo) return false;
    acct_ensure();
    if (i < 0 || i >= g_nacct) return false;
    if (id) *id = g_acct[i].id;
    if (name && nn) snprintf(name, nn, "%s", g_acct[i].name);
    if (av && an) snprintf(av, an, "%s", g_acct[i].av);
    return true;
}
bool acct_remember(u64 id, const char *name, const char *avatar) {
    if (!id || O.demo || O.no_save) return false;
    acct_ensure();
    const char *t = secret_token();
    if (!t || !*t) return false;
    int idx = -1;
    for (int i = 0; i < g_nacct; i++) if (g_acct[i].id == id) { idx = i; break; }
    int slot;
    if (idx >= 0) slot = g_acct[idx].slot;
    else {
        bool used[ACCT_MAX] = {false};
        for (int i = 0; i < g_nacct; i++) used[g_acct[i].slot] = true;
        slot = -1;
        for (int s = 0; s < ACCT_MAX && slot < 0; s++) if (!used[s]) slot = s;
        if (slot < 0) {                                  /* все места заняты: вытесняем самый старый (последний) */
            idx = g_nacct - 1;
            slot = g_acct[idx].slot;
            char old[16];
            acct_entry(slot, old);
            keyring_delete(old);
            g_nacct--;
            idx = -1;                                    /* новый аккаунт: сдвиг и добавление — как для нового */
        }
    }
    char ent[16];
    acct_entry(slot, ent);
    if (!keyring_save(ent, t, strlen(t))) return false;
    char nm[80], av[40];
    acct_clean(nm, sizeof nm, name);
    acct_clean(av, sizeof av, avatar);
    /* свежий/использованный — в начало списка */
    if (idx >= 0) {
        if (idx > 0) memmove(&g_acct[1], &g_acct[0], (size_t)idx * sizeof g_acct[0]);
    } else {
        memmove(&g_acct[1], &g_acct[0], (size_t)g_nacct * sizeof g_acct[0]);
        g_nacct++;
    }
    g_acct[0].slot = slot;
    g_acct[0].id = id;
    snprintf(g_acct[0].name, sizeof g_acct[0].name, "%s", nm);
    snprintf(g_acct[0].av, sizeof g_acct[0].av, "%s", av);
    acct_save_meta();
    return true;
}
bool acct_switch(int i) {
    if (O.demo) return false;
    acct_ensure();
    if (i < 0 || i >= g_nacct) return false;
    char ent[16];
    acct_entry(g_acct[i].slot, ent);
    size_t cap;
    char *buf = secret_scratch(&cap);
    int n = keyring_load(ent, buf, cap < TOKEN_MAX ? cap - 1 : TOKEN_MAX);
    bool ok = n > 0 && (size_t)n < TOKEN_MAX;
    if (ok) {
        secret_set(buf, (size_t)n);
        ok = secret_token() != NULL;
    }
    plat_wipe(buf, cap);
    if (ok && i > 0) {                                   /* использованный — в начало списка */
        Acct t = g_acct[i];
        memmove(&g_acct[1], &g_acct[0], (size_t)i * sizeof g_acct[0]);
        g_acct[0] = t;
        acct_save_meta();
    }
    return ok;
}
bool acct_forget(int i) {
    if (O.demo) return false;
    acct_ensure();
    if (i < 0 || i >= g_nacct) return false;
    char ent[16];
    acct_entry(g_acct[i].slot, ent);
    keyring_delete(ent);
    memmove(&g_acct[i], &g_acct[i + 1], (size_t)(g_nacct - i - 1) * sizeof g_acct[0]);
    g_nacct--;
    memset(&g_acct[g_nacct], 0, sizeof g_acct[0]);
    acct_save_meta();
    return true;
}
void acct_forget_all(void) {
    for (int s = 0; s < ACCT_MAX; s++) {
        char ent[16];
        acct_entry(s, ent);
        keyring_delete(ent);
    }
    keyring_delete(ACCT_KEY);
    memset(g_acct, 0, sizeof g_acct);
    g_nacct = 0;
    g_acct_done = true;
}

/* Временные буферы для обмена с хранилищем — тоже в защищённой области (scratch). */
bool cred_load(void) {
    size_t cap;
    char *buf = secret_scratch(&cap);
    int n = keyring_load("token", buf, TOKEN_MAX);
    bool ok = false;
    if (n > 0) { secret_set(buf, (size_t)n); ok = secret_token() != NULL; }
    plat_wipe(buf, cap);
    if (!ok && acct_count() > 0 && acct_switch(0)) {     /* активной записи нет — взять первый сохранённый */
        ok = cred_save();
    }
    return ok;
}
bool cred_save(void) {
    const char *t = secret_token();
    return t && keyring_save("token", t, strlen(t));
}
void cred_delete(void) { keyring_delete("token"); }

bool read_hidden(const char *prompt) {
    size_t cap;
    char *buf = secret_scratch(&cap);
    bool ok = term_read_secret(prompt, buf, TOKEN_MAX);
    if (ok) secret_set(buf, strlen(buf));
    plat_wipe(buf, cap);
    return ok && secret_token() != NULL;
}
