/* rem.c — напоминания по сообщениям (см. rem.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include "mc.h"
#include "rem.h"

static struct { Rem r[REM_CAP]; int n; bool loaded; } RM;

/* Первая содержательная строка (не вложение), до 88 байт по границе utf8. */
static void rem_snippet(const char *s, char *out, size_t on) {
    const char *pick = NULL;
    size_t pl = 0;
    for (const char *p = s ? s : ""; *p && !pick; ) {
        const char *e = strchr(p, '\n');
        size_t ll = e ? (size_t)(e - p) : strlen(p);
        if ((unsigned char)*p != (unsigned char)ATT_MARK) { pick = p; pl = ll; }
        p += ll + (e ? 1 : 0);
    }
    if (!pick) { pick = "[вложение]"; pl = strlen(pick); }   /* одни вложения: показываем, что это файл */
    size_t lim = on - 1 < 88 ? on - 1 : 88;
    size_t n = pl <= lim ? pl : lim;
    if (n == lim) while (n && ((unsigned char)pick[n] & 0xC0) == 0x80) n--;   /* не рвать символ */
    memcpy(out, pick, n);
    out[n] = 0;
    for (char *q = out; *q; q++) if (*q == '\t' || *q == '\n' || *q == '\r') *q = ' ';   /* формат строк — таб */
}
void rem_forget(void) { memset(&RM, 0, sizeof RM); }
void rem_clear(void) { rem_forget(); keyring_delete("remind"); }
void rem_init(void) {
    if (RM.loaded) return;
    RM.loaded = true;
    static char b[2400];
    int n = keyring_load("remind", b, sizeof b);
    if (n <= 0) return;
    if (n >= (int)sizeof b) n = (int)sizeof b - 1;   /* хранилище вернуло объём без запаса под 0 */
    char *p = b, *end = b + n;
    while (p < end && RM.n < REM_CAP) {
        char *nl = memchr(p, '\n', (size_t)(end - p));
        if (!nl) nl = end;
        *nl = 0;
        unsigned long long id = 0, cid = 0;
        long long at = 0;
        char text[96] = "";
        if (sscanf(p, "%llu\t%llu\t%lld\t%95[^\t\r\n]", &id, &cid, &at, text) == 4 && id && at > 0) {
            RM.r[RM.n].id = id;
            RM.r[RM.n].cid = cid;
            RM.r[RM.n].at = at;
            snprintf(RM.r[RM.n].text, sizeof RM.r[0].text, "%s", text);
            RM.n++;
        }
        p = nl < end ? nl + 1 : end;
    }
    wipe(b, sizeof b);
}
static void rem_save(void) {
    static char b[2400];
    size_t k = 0;
    for (int i = 0; i < RM.n && k + 220 < sizeof b; i++)
        k += (size_t)snprintf(b + k, sizeof b - k, "%llu\t%llu\t%lld\t%s\n",
                              (unsigned long long)RM.r[i].id, (unsigned long long)RM.r[i].cid,
                              (long long)RM.r[i].at, RM.r[i].text);
    if (RM.n) keyring_save("remind", b, k);
    else keyring_delete("remind");
    wipe(b, sizeof b);
}
int rem_count(void) { return RM.n; }
const Rem *rem_get(int i) { return i >= 0 && i < RM.n ? &RM.r[i] : NULL; }
bool rem_add(uint64_t id, uint64_t cid, const char *content, int tomorrow, int64_t *at, char *err, size_t errn) {
    if (!err || !errn) return false;
    err[0] = 0;
    rem_init();
    if (RM.n >= REM_CAP) { snprintf(err, errn, "%s", ui_tr("напоминаний уже 16 - дождитесь срабатывания")); return false; }
    if (!id) { snprintf(err, errn, "%s", ui_tr("сообщение недоступно")); return false; }
    i64 now = wall_ms() / 1000;
    i64 when = now + 3600;
    if (tomorrow) {
        struct tm t;
        plat_localtime(now, &t);
        i64 sod = (i64)t.tm_hour * 3600 + t.tm_min * 60 + t.tm_sec;
        when = now - sod + 24 * 3600 + 9 * 3600;   /* ближайшие следующие 9:00 по местному */
    }
    Rem *r = &RM.r[RM.n++];
    memset(r, 0, sizeof *r);
    r->id = id;
    r->cid = cid;
    r->at = when;
    rem_snippet(content, r->text, sizeof r->text);
    rem_save();
    if (at) *at = when;
    return true;
}
void rem_tick(void) {
    rem_init();
    i64 now = wall_ms() / 1000;
    bool changed = false;
    for (int i = RM.n - 1; i >= 0; i--) {
        if (RM.r[i].at > now) continue;
        char t[180];
        const Channel *c = chan_find(RM.r[i].cid);
        if (c) {
            char lb[64];
            chan_label(c, lb, sizeof lb);
            snprintf(t, sizeof t, "%s - %s", RM.r[i].text, lb);
        } else snprintf(t, sizeof t, "%s", RM.r[i].text);
        plat_notify(ui_tr("Напоминание"), t);
        for (int j = i; j + 1 < RM.n; j++) RM.r[j] = RM.r[j + 1];
        RM.n--;
        changed = true;
    }
    if (changed) rem_save();
}
int rem_selftest(void (*check)(bool ok, const char *what)) {
    keyring_test_mode();                         /* запись «remind» — только в тестовое хранилище */
    rem_clear();
    i64 at = 0;
    char err[160] = "";
    check(rem_add(990001, 3006, "вот гифка\n\x01[файл: мультик.gif] https://cdn.discordapp.com/attachments/1/15/happy.gif 0x0", 0, &at, err, sizeof err),
          "напоминание: создано");
    check(rem_count() == 1 && rem_get(0) && rem_get(0)->id == 990001 && !strcmp(rem_get(0)->text, "вот гифка"),
          "напоминание: текст — первая строка без вложений");
    check(at > wall_ms() / 1000 + 3500 && at <= wall_ms() / 1000 + 3700, "напоминание: срок — через час");
    i64 at2 = 0;
    check(rem_add(990002, 3006, "\x01[файл: голосовое.ogg] https://cdn.discordapp.com/attachments/1/30/v.ogg 0x0", 1, &at2, err, sizeof err),
          "напоминание: второе создано (только вложение — «[вложение]»)");
    check(rem_count() == 2 && rem_get(1) && !strcmp(rem_get(1)->text, "[вложение]"), "напоминание: вложение свёрнуто");
    struct tm lt;
    plat_localtime(at2, &lt);
    check(lt.tm_hour == 9 && lt.tm_min == 0, "напоминание: «завтра в 9:00» — 9:00 местного");
    rem_forget();                                /* «перезапуск»: память пуста, хранилище полно */
    check(rem_count() == 0, "напоминание: после перезапуска в памяти пусто");
    rem_init();
    check(rem_count() == 2 && rem_get(0) && rem_get(0)->id == 990001 && rem_get(1) && rem_get(1)->id == 990002,
          "напоминание: список восстановлен из хранилища");
    check(rem_get(0) && rem_get(1) && rem_get(0)->at == at && rem_get(1)->at == at2, "напоминание: сроки восстановлены");
    check(!rem_add(0, 0, "x", 0, NULL, err, sizeof err) && err[0], "напоминание: без id — отказ с пояснением");
    rem_clear();
    check(rem_count() == 0, "напоминание: очистка");
    return 0;
}
