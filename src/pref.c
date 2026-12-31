/* Настройки программы и горячие клавиши (src/pref.c).
 * Один текстовый блок в системном хранилище — запись «app» (как «voice» или «lang»: Диспетчер учётных
 * данных Windows / Secret Service / связка ключей; отдельных файлов нет). Формат «ключ=значение»
 * построчно с шапкой «app 1».
 *
 * Что здесь: трей по умолчанию, крестик окна — в трей, звук уведомлений, автозапуск с Windows
 * (реестр HKCU\...\Run, plat_autostart_apply) и переназначаемые горячие клавиши интерфейса.
 *
 * Горячие клавиши: сочетания хранятся как Key (plat.h): модификаторы + код клавиши. Разрешены
 * клавиши с Ctrl или Alt, буквы/цифры с модификатором, F1..F12 и Alt+Enter/стрелки — одиночные
 * буквы без модификаторов запрещены: иначе действие срабатывало бы при наборе текста. Сочетание
 * по умолчанию всегда совпадает с прежним поведением клиента. Кириллическая раскладка: сравнение
 * идёт через перевод ЙЦУКЕН -> QWERTY, поэтому Ctrl+K работает и как Ctrl+Л. Глобальная клавиша
 * (показать окно из любой программы) — RegisterHotKey, ей годятся только F1..F12, буквы и цифры.
 * Клавиша микрофона глобальна сама: Pause/Scroll/кнопки мыши опрашиваются в фоне (plat_win.c),
 * Ctrl/Alt-сочетание — RegisterHotKey (gui_win.c).
 * Самопроверка — prefs_selftest(); запись стирается --logout не трогает (настройки не секрет),
 * полная паника (--panic, panic_now) стирает всё; горячая клавиша в video-сборке только прячет окно
 * из захвата (panic.c). */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mc.h"
#include "img.h"

void win_log(const char *fmt, ...);              /* plat_win.c: журнал окна (winlog.flag рядом с exe) */

#define APP_HEAD "app 1\n"
#define APP_CAP 2048

/* ---------- настройки ---------- */

static AppPrefs PR = { .tray = true, .min_tray = true, .close_tray = true, .sound = true,
                       .autostart = true, .start_hidden = true, .notify = NOTIFY_PLAIN,
                       .photo = 1, .media = true, .stickopt = false, .stickheavy = true, .chatimg = false, .hwdec = true,
                       .opencode = false, .autoupdate = true, .tabs = true,
                       .trlang = 0, .trauto = false, .eco = false };
static bool loaded;                             /* настройки прочитаны: изменения сохраняются */

AppPrefs *prefs(void) { return &PR; }

/* Хук переегистрации глобальной клавиши (ставит gui_win.c после создания окна); на других
 * системах не ставится — интерфейс вызовет его только если он есть. */
void (*g_hk_change_hook)(void);

/* Включение картинок (img.c) по настройке: режим 2 «выкл» — ничего не качать с CDN.
 * main.c раньше вызывал img_enable сам; теперь одна точка и на старте, и при смене в настройках. */
void img_photo_apply(void) {
    bool on = !O.cli && !O.no_images && !O.demo && PR.photo != 2;
    win_log("img: photo=%d media=%d on=%d", PR.photo, PR.media, on);
    img_enable(on);
}

bool app_start_hidden(void) {                   /* старт свёрнутым в трей: флаг, автозапуск или настройка */
    /* --minimized — всегда в трей. Автозапуск Windows (--autostarted): в трей по настройке «Сразу
     * свёрнутым в трей» (включена по умолчанию — пользователь ждёт значок, а не окно; при выключенном
     * трее прятать нельзя — приложение стало бы невидимым). Обычный запуск (двойной щелчок) — окно
     * видно всегда: настройка в интерфейсе обещает только поведение автозапуска. */
    if (O.minimized) return true;
    if (O.autostarted) return PR.start_hidden && O.tray;
    return false;
}

/* Кнопка «свернуть»: в трей, только если трей включён и так выбрано в настройках;
 * иначе окно сворачивается обычно — на панель задач. */
bool app_min_to_tray(void) {
    return O.tray && !O.no_tray && PR.min_tray;
}

/* ---------- горячие клавиши ---------- */
/* HK и HK_DEF — одна таблица: дефолты работают и до prefs_load (ui-тесты, --demo). */
#define HK_DEF_LIST { \
    [HK_QS]     = { K_CHAR, 'k', .ctrl = true }, \
    [HK_FIND]   = { K_CHAR, 'f', .ctrl = true }, \
    [HK_INBOX]  = { K_CHAR, 'i', .ctrl = true }, \
    [HK_QUIT]   = { K_CHAR, 'q', .ctrl = true }, \
    [HK_FULL]   = { K_ENTER, .alt = true }, \
    [HK_HELP]   = { K_F1 }, \
    [HK_MIC]    = { K_F5 }, \
    [HK_SND]    = { K_F6 }, \
    [HK_LEAVE]  = { K_F7 }, \
    [HK_CALL]   = { K_F4 }, \
    [HK_ANSWER] = { K_F2 }, \
    [HK_DECLINE] = { K_F3 }, \
    [HK_VFX]    = { K_F11 }, \
    [HK_PTT]    = { K_F8 }, \
    [HK_VADDN]  = { K_F9 }, \
    [HK_VADUP]  = { K_F10 }, \
    [HK_GSHOW]  = { K_CHAR, 'a', .ctrl = true, .alt = true }, \
    [HK_PANIC]  = { K_NONE },                    /* паник-кей: по умолчанию не задан, назначается здесь же */ \
}
static const Key HK_DEF[HK_N] = HK_DEF_LIST;
static Key HK[HK_N] = HK_DEF_LIST;
static const char *const HK_ID[HK_N] = {        /* порядок = HK_* в mc.h */
    "qs", "find", "inbox", "quit", "full", "help", "mic", "snd", "leave",
    "call", "answer", "decline", "vfx", "ptt", "vaddn", "vadup", "gshow", "panic",
};

const Key *hk_combo(int action) { return action >= 0 && action < HK_N ? &HK[action] : &HK[0]; }

/* ЙЦУКЕН -> QWERTY: латиница позиции клавиши (латиница и цифры — как есть). */
u32 hk_latin(u32 cp) {
    static const u16 MAP[] = { 0x439, 'q', 0x446, 'w', 0x443, 'e', 0x43a, 'r', 0x435, 't', 0x43d, 'y',
        0x433, 'u', 0x448, 'i', 0x449, 'o', 0x437, 'p', 0x444, 'a', 0x44b, 's', 0x432, 'd', 0x430, 'f',
        0x43f, 'g', 0x440, 'h', 0x43e, 'j', 0x43b, 'k', 0x434, 'l', 0x44f, 'z', 0x447, 'x', 0x441, 'c',
        0x43c, 'v', 0x438, 'b', 0x442, 'n', 0x44c, 'm' };
    if (cp >= 0x410 && cp <= 0x42f) cp += 0x20;   /* А..Я -> а..я */
    for (size_t i = 0; i < sizeof MAP / sizeof *MAP; i += 2) if (cp == MAP[i]) return MAP[i + 1];
    return cp;
}

static u32 lower_cp(u32 cp) { return cp >= 'A' && cp <= 'Z' ? cp + 32 : cp; }

bool hk_match(int action, const Key *k) {
    if (action < 0 || action >= HK_N || !k || k->code == K_NONE || k->code == K_RESIZE) return false;
    const Key *c = &HK[action];
    if (k->code != c->code || k->ctrl != c->ctrl || k->alt != c->alt || k->shift != c->shift) return false;
    if (c->code == K_CHAR) return hk_latin(lower_cp(c->ch)) == hk_latin(lower_cp(k->ch));
    if (c->code == K_MOUSE) return k->button == c->button;   /* мышь 4/5: кнопка тоже различается */
    return true;
}

/* Годится ли клавиша для назначения: модифицированные символы, F1..F12, Alt+Enter/стрелки,
 * служебные Insert/NumLock/CapsLock/ScrollLock/Pause — даже без модификаторов (они заняты
 * набором текста, а эти клавиши — нет). Микрофону — ЛЮБАЯ клавиша, одиночная тоже (он глобален
 * сам: вне окна ловит voice_mic_poll, печатная клавиша при этом не перехватывается); нельзя
 * только Esc (им отменяют назначение) и мышь, кроме боковых кнопок 4/5. */
static bool combo_ok(int action, const Key *k) {
    if (action < 0 || action >= HK_N || !k) return false;
    if (action == HK_MIC) {
        if (k->code == K_CHAR) return k->ch > 0x20 && k->ch != 0x7f;
        if (k->code == K_MOUSE) return k->button == 8 || k->button == 9;
        return k->code != K_NONE && k->code != K_ESC && k->code != K_RESIZE;
    }
    if (k->code == K_CHAR) {
        if (!(k->ctrl || k->alt)) return false;
        return k->ch > 0x20 && k->ch != 0x7f;
    }
    if (k->code >= K_F1 && k->code <= K_F12) return true;
    if (k->code == K_INS || k->code == K_NUMLOCK || k->code == K_CAPS || k->code == K_SCROLL || k->code == K_PAUSE)
        return true;                            /* «голые» тоже можно — на набор текста не влияют */
    return k->alt && !k->ctrl && (k->code == K_ENTER || k->code == K_UP || k->code == K_DOWN);
}

bool hk_set(int action, const Key *k) {
    if (action < 0 || action >= HK_N || !k) return false;
    if (action == HK_PANIC) {                    /* паник-кей: тройное нажатие, свой набор клавиш */
        if (O.panic) return false;               /* задан флагом --panic: настройки его не перебивают */
        if (!panic_set_combo(k)) return false;
        HK[action] = *k;
        return true;
    }
    if (!combo_ok(action, k)) return false;
    if (action == HK_GSHOW) {                    /* RegisterHotKey: только VK F1..F12, A..Z, 0..9 */
        if (k->code == K_CHAR) {
            u32 c = hk_latin(lower_cp(k->ch));
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) return false;
        } else if (!(k->code >= K_F1 && k->code <= K_F12)) return false;
    }
    HK[action] = *k;
    return true;
}

bool hk_is_default(int action) {
    if (action < 0 || action >= HK_N) return false;
    return memcmp(&HK[action], &HK_DEF[action], sizeof(Key)) == 0;
}

void hk_reset(void) {
    memcpy(HK, HK_DEF, sizeof HK);
    if (!O.panic) panic_init(NULL);             /* сброс клавиш снимает и паник-кей (если он не из --panic) */
}

/* ---------- текстовое имя сочетания (для интерфейса и справки) ---------- */
static const struct { int code; const char *name; } CODES[] = {
    { K_ENTER, "enter" }, { K_TAB, "tab" }, { K_ESC, "esc" }, { K_BS, "bs" }, { K_DEL, "del" },
    { K_INS, "ins" }, { K_NUMLOCK, "numlock" }, { K_CAPS, "caps" }, { K_SCROLL, "scroll" }, { K_PAUSE, "pause" },
    { K_UP, "up" }, { K_DOWN, "down" }, { K_LEFT, "left" }, { K_RIGHT, "right" },
    { K_HOME, "home" }, { K_END, "end" }, { K_PGUP, "pgup" }, { K_PGDN, "pgdn" },
};

/* Имя клавиши без модификаторов: "f5", "enter", "u1082" (код символа). */
static void code_name(const Key *k, char *out, size_t n) {
    out[0] = 0;
    if (k->code == K_CHAR) snprintf(out, n, "u%u", (unsigned)k->ch);
    else if (k->code == K_MOUSE) snprintf(out, n, "%s", k->button == 9 ? "mouse5" : "mouse4");
    else if (k->code >= K_F1 && k->code <= K_F12) snprintf(out, n, "f%d", 1 + k->code - K_F1);
    else for (size_t i = 0; i < sizeof CODES / sizeof *CODES; i++)
        if (CODES[i].code == k->code) { snprintf(out, n, "%s", CODES[i].name); return; }
}

static bool code_from_name(const char *s, Key *k) {
    if (s[0] == 'u') {
        char *e = NULL;
        long cp = strtol(s + 1, &e, 10);
        return e && *e == 0 && cp > 0x20 && cp != 0x7f && cp < 0x110000 && (k->code = K_CHAR, k->ch = (u32)cp, true);
    }
    if (s[0] == 'f' && s[1] >= '1' && s[1] <= '9') {
        int f = s[1] - '0';
        if (s[2] >= '0' && s[2] <= '9' && !s[3]) f = f * 10 + (s[2] - '0');
        else if (s[2]) return false;
        if (f < 1 || f > 12) return false;
        k->code = K_F1 + f - 1;
        return true;
    }
    if (!strcmp(s, "mouse4")) { k->code = K_MOUSE; k->button = 8; return true; }
    if (!strcmp(s, "mouse5")) { k->code = K_MOUSE; k->button = 9; return true; }
    for (size_t i = 0; i < sizeof CODES / sizeof *CODES; i++)
        if (!strcmp(s, CODES[i].name)) { k->code = CODES[i].code; return true; }
    return false;
}

/* "ctrl+alt+a" -> Key; "f5"; "alt+enter"; "u1077" — символ по коду. */
static bool combo_parse(const char *s, Key *k) {
    memset(k, 0, sizeof *k);
    char buf[80];
    if (strlen(s) >= sizeof buf) return false;
    strcpy(buf, s);
    char *part = strtok(buf, "+");
    bool got = false;
    while (part) {
        char lo[16];
        size_t j = 0;
        for (; part[j] && j < sizeof lo - 1; j++) lo[j] = part[j] >= 'A' && part[j] <= 'Z' ? (char)(part[j] + 32) : part[j];
        lo[j] = 0;
        if (!strcmp(lo, "ctrl")) k->ctrl = true;
        else if (!strcmp(lo, "alt")) k->alt = true;
        else if (!strcmp(lo, "shift")) k->shift = true;
        else if (!got) { if (!code_from_name(lo, k)) return false; got = true; }
        else return false;
        part = strtok(NULL, "+");
    }
    return got;
}

static void combo_text(const Key *k, char *out, size_t n) {
    out[0] = 0;
    char key[24];
    code_name(k, key, sizeof key);
    if (!key[0]) { snprintf(out, n, "?"); return; }
    if (k->shift) { strncat(out, "shift+", n - strlen(out) - 1); }
    if (k->ctrl) strncat(out, "ctrl+", n - strlen(out) - 1);
    if (k->alt) strncat(out, "alt+", n - strlen(out) - 1);
    strncat(out, key, n - strlen(out) - 1);
}

/* Человекочитаемое: "Ctrl+K", "Alt+Enter", "F5", "Ctrl+Ё". */
const char *hk_key_name(const Key *k) {
    static char nm[32];
    if (k && k->code == K_MOUSE) { snprintf(nm, sizeof nm, "%s", k->button == 9 ? "Мышь 5" : k->button == 8 ? "Мышь 4" : "?"); return nm; }
    if (!k || k->code == K_NONE || k->code == K_RESIZE) { snprintf(nm, sizeof nm, "?"); return nm; }
    nm[0] = 0;
    if (k->shift) strncat(nm, "Shift+", sizeof nm - strlen(nm) - 1);
    if (k->ctrl) strncat(nm, "Ctrl+", sizeof nm - strlen(nm) - 1);
    if (k->alt) strncat(nm, "Alt+", sizeof nm - strlen(nm) - 1);
    char one[8];
    if (k->code == K_CHAR) {
        int ul = utf8_enc(hk_latin(lower_cp(k->ch)), one);   /* utf8_enc '\0' не пишет — завершаем сами по длине */
        if (ul < 1 || ul > 4) { strncat(nm, "?", sizeof nm - strlen(nm) - 1); return nm; }
        one[ul] = 0;
        u32 c = hk_latin(lower_cp(k->ch));
        if (c >= 'a' && c <= 'z') one[0] = (char)(c - 32);   /* буквы — заглавными */
        else if (c < 0x20 || c == 0x7f) { snprintf(one, sizeof one, "?"); }
        strncat(nm, one, sizeof nm - strlen(nm) - 1);
        return nm;
    }
    if (k->code >= K_F1 && k->code <= K_F12) snprintf(one, sizeof one, "F%d", 1 + k->code - K_F1);
    else for (size_t i = 0; i < sizeof CODES / sizeof *CODES; i++)
        if (CODES[i].code == k->code) { snprintf(one, sizeof one, "%s", CODES[i].name); break; }
    if (!strcmp(one, "numlock")) snprintf(one, sizeof one, "NumLock");
    else if (!strcmp(one, "caps")) snprintf(one, sizeof one, "CapsLock");
    else if (!strcmp(one, "scroll")) snprintf(one, sizeof one, "ScrollLock");
    else if (!strcmp(one, "ins")) snprintf(one, sizeof one, "Insert");
    else one[0] = one[0] >= 'a' && one[0] <= 'z' ? (char)(one[0] - 32) : one[0];   /* Enter, Esc, Up... */
    strncat(nm, one, sizeof nm - strlen(nm) - 1);
    return nm;
}

/* ---------- разбор и запись записи «app» ---------- */
static bool num_val(const char *v, bool *out) {
    return !strcmp(v, "1") ? (*out = true, true) : !strcmp(v, "0") ? (*out = false, true) : false;
}

static void prefs_parse(const char *s) {
    if (strncmp(s, APP_HEAD, strlen(APP_HEAD))) return;   /* чужая или испорченная запись — по умолчанию */
    s += strlen(APP_HEAD);
    while (*s) {
        const char *e = strchr(s, '\n');
        size_t n = e ? (size_t)(e - s) : strlen(s);
        if (n > 0 && n < 200) {
            char ln[200];
            memcpy(ln, s, n);
            ln[n] = 0;
            char *eq = strchr(ln, '=');
            if (eq) {
                *eq = 0;
                const char *key = ln, *val = eq + 1;
                bool v = false;
                if (!strcmp(key, "tray") && num_val(val, &v)) PR.tray = v;
                else if (!strcmp(key, "mintray") && num_val(val, &v)) PR.min_tray = v;
                else if (!strcmp(key, "close") && num_val(val, &v)) PR.close_tray = v;
                else if (!strcmp(key, "sound") && num_val(val, &v)) PR.sound = v;
                else if (!strcmp(key, "autostart") && num_val(val, &v)) PR.autostart = v;
                else if (!strcmp(key, "start") && num_val(val, &v)) PR.start_hidden = v;
                else if (!strcmp(key, "notify") && *val >= '0' && *val <= '2' && !val[1]) PR.notify = *val - '0';
                else if (!strcmp(key, "photo") && *val >= '0' && *val <= '2' && !val[1]) PR.photo = *val - '0';
                else if (!strcmp(key, "media") && num_val(val, &v)) PR.media = v;
                else if (!strcmp(key, "stickopt") && num_val(val, &v)) PR.stickopt = v;
                else if (!strcmp(key, "stickheavy") && num_val(val, &v)) PR.stickheavy = v;
                else if (!strcmp(key, "chatimg") && num_val(val, &v)) PR.chatimg = v;
                else if (!strcmp(key, "hwdec") && num_val(val, &v)) PR.hwdec = v;
                else if (!strcmp(key, "opencode") && num_val(val, &v)) PR.opencode = v;
                else if (!strcmp(key, "autoupdate") && num_val(val, &v)) PR.autoupdate = v;
                else if (!strcmp(key, "tabs") && num_val(val, &v)) PR.tabs = v;
                else if (!strcmp(key, "trlang")) {
                    int lv = 0;
                    bool ok = *val != 0;
                    for (const char *p = val; ok && *p; p++) {
                        if (*p < '0' || *p > '9' || lv > 99) ok = false;
                        else lv = lv * 10 + (*p - '0');
                    }
                    if (ok && lv >= 0 && lv < TRANS_LANG_COUNT) PR.trlang = lv;
                }
                else if (!strcmp(key, "trauto") && num_val(val, &v)) PR.trauto = v;
                else if (!strcmp(key, "eco") && num_val(val, &v)) PR.eco = v;
                else if (!strncmp(key, "hk_", 3) && *val) {
                    for (int i = 0; i < HK_N; i++)
                        if (!strcmp(key + 3, HK_ID[i])) {
                            Key k;
                            if (combo_parse(val, &k)) hk_set(i, &k);
                            break;
                        }
                }
            }
        }
        if (!e) break;
        s = e + 1;
    }
}

void prefs_load(void) {
    char b[APP_CAP];
    int n = keyring_load("app", b, sizeof b);
    if (n > 0) { b[n < (int)sizeof b - 1 ? n : (int)sizeof b - 1] = 0; prefs_parse(b); }
    loaded = !O.demo && !O.no_save;
}

void prefs_save(void) {
    if (!loaded) return;                         /* --demo, --no-save: значения только в памяти */
    char *b = xmalloc(APP_CAP);
    int k = snprintf(b, APP_CAP, APP_HEAD "tray=%d\nmintray=%d\nclose=%d\nsound=%d\nautostart=%d\nstart=%d\nnotify=%d\nphoto=%d\nmedia=%d\nstickopt=%d\nstickheavy=%d\nchatimg=%d\nhwdec=%d\nopencode=%d\nautoupdate=%d\ntabs=%d\ntrlang=%d\ntrauto=%d\neco=%d\n",
                     PR.tray ? 1 : 0, PR.min_tray ? 1 : 0, PR.close_tray ? 1 : 0, PR.sound ? 1 : 0,
                     PR.autostart ? 1 : 0, PR.start_hidden ? 1 : 0, PR.notify, PR.photo, PR.media ? 1 : 0, PR.stickopt ? 1 : 0,
                     PR.stickheavy ? 1 : 0, PR.chatimg ? 1 : 0, PR.hwdec ? 1 : 0, PR.opencode ? 1 : 0, PR.autoupdate ? 1 : 0,
                     PR.tabs ? 1 : 0, PR.trlang, PR.trauto ? 1 : 0, PR.eco ? 1 : 0);
    for (int i = 0; i < HK_N && k > 0 && (size_t)k < APP_CAP - 80; i++) {
        char c[48];
        combo_text(&HK[i], c, sizeof c);
        int m = snprintf(b + k, APP_CAP - (size_t)k, "hk_%s=%s\n", HK_ID[i], c);
        if (m < 0) break;
        k += m;
    }
    if (k > 0 && (size_t)k < APP_CAP) keyring_save("app", b, (size_t)k);
    wipe(b, (size_t)k > 0 ? (size_t)k : APP_CAP);
    free(b);
}

/* Паник-кей: стереть настройки программы и снять автозапуск Windows (машина без следов). */
void prefs_wipe(void) {
    keyring_delete("app");
    plat_autostart_apply(false);
}

void prefs_apply(void) {
    O.tray = PR.tray && !O.no_tray;
    notify_set(PR.notify);
    img_photo_apply();                           /* картинки: включены/выключены настройкой */
    if (!O.cli) ui_theme_sync();                 /* палитра интерфейса: старый / terminal opencode */
    /* реестр автозапуска сверяем с настройкой при каждом запуске (и --logout его не трогает:
     * запуск с Windows — свойство машины, а не аккаунта; паника стирает отдельно) */
    if (!O.demo && !O.no_save && !O.logout) plat_autostart_apply(PR.autostart);
}

/* ---------- самопроверка ---------- */
int prefs_selftest(void (*check)(bool ok, const char *what)) {
    int st = 0;
    int n0 = 0;
    {   /* сочетания по умолчанию совпадают со старым поведением клиента */
        Key k = { K_CHAR, 'k', .ctrl = true };
        check(hk_match(HK_QS, &k) && !hk_match(HK_FIND, &k), "pref: Ctrl+K — быстрый переход"); if (!hk_match(HK_QS, &k)) st |= 1;
        k = (Key){ K_CHAR, 0x43b, .ctrl = true };   /* кириллическая Л на месте K */
        check(hk_match(HK_QS, &k), "pref: Ctrl+Л == Ctrl+K (ЙЦУКЕН)"); if (!hk_match(HK_QS, &k)) st |= 1;
        k = (Key){ K_ENTER, .alt = true };
        check(hk_match(HK_FULL, &k) && !hk_match(HK_QUIT, &k), "pref: Alt+Enter — полный экран"); if (!hk_match(HK_FULL, &k)) st |= 1;
        k = (Key){ K_F5 };
        check(hk_match(HK_MIC, &k), "pref: F5 — микрофон"); if (!hk_match(HK_MIC, &k)) st |= 1;
        n0++;
    }
    {   /* одиночная буква и Ctrl без shift-вариантов — точное совпадение модификаторов */
        Key k = { K_CHAR, 'k' };
        check(!hk_match(HK_QS, &k), "pref: K без Ctrl не быстрый переход"); if (hk_match(HK_QS, &k)) st |= 1;
        k = (Key){ K_CHAR, 'k', .ctrl = true, .shift = true };
        check(!hk_match(HK_QS, &k), "pref: Ctrl+Shift+K — другое сочетание"); if (hk_match(HK_QS, &k)) st |= 1;
        n0++;
    }
    {   /* назначение: годится Ctrl+J и F7, не годится «j» без модификатора */
        Key k = { K_CHAR, 'j', .ctrl = true };
        check(hk_set(HK_QUIT, &k) && hk_match(HK_QUIT, &k) && !hk_is_default(HK_QUIT), "pref: назначить Ctrl+Q -> Ctrl+J");
        if (!(hk_set(HK_QUIT, &k) && hk_match(HK_QUIT, &k))) st |= 1;
        k = (Key){ K_CHAR, 'j' };
        check(!hk_set(HK_QUIT, &k) && hk_match(HK_QUIT, (Key[]){ { K_CHAR, 'j', .ctrl = true } }), "pref: буква без Ctrl не назначается");
        k = (Key){ K_F7 };
        check(hk_set(HK_LEAVE, &k) && hk_match(HK_LEAVE, &k), "pref: F7 — отключиться"); if (!(hk_set(HK_LEAVE, &k) && hk_match(HK_LEAVE, &k))) st |= 1;
        k = (Key){ K_ENTER };
        check(!hk_set(HK_LEAVE, &k), "pref: Enter без Alt не назначается"); if (hk_set(HK_LEAVE, &k)) st |= 1;
        n0++;
    }
    {   /* глобальная клавиша: F1..F12/буквы/цифры; прочее — отказ */
        Key k = { K_CHAR, 'a', .ctrl = true, .alt = true };
        check(hk_set(HK_GSHOW, &k), "pref: глобальная Ctrl+Alt+A"); if (!hk_set(HK_GSHOW, &k)) st |= 1;
        k = (Key){ K_F7 };
        check(hk_set(HK_GSHOW, &k), "pref: глобальная F7"); if (!hk_set(HK_GSHOW, &k)) st |= 1;
        k = (Key){ K_CHAR, 0x436, .ctrl = true, .alt = true };   /* ж -> ; в QWERTY: не буква/цифра */
        check(!hk_set(HK_GSHOW, &k), "pref: глобальная — только буквы и цифры"); if (hk_set(HK_GSHOW, &k)) st |= 1;
        n0++;
    }
    {   /* микрофон: ЛЮБАЯ клавиша — одна печатная и боковая кнопка мыши; Esc и прочие кнопки мыши нельзя */
        Key k = { K_CHAR, 'm' };
        check(hk_set(HK_MIC, &k), "pref: микрофону назначается одна клавиша без сочетаний"); if (!hk_set(HK_MIC, &k)) st |= 1;
        k = (Key){ K_MOUSE, .button = 8 };
        check(hk_set(HK_MIC, &k), "pref: микрофону назначается кнопка мыши 4"); if (!hk_set(HK_MIC, &k)) st |= 1;
        k = (Key){ K_MOUSE, .button = 1 };
        check(!hk_set(HK_MIC, &k), "pref: левая кнопка мыши микрофону нельзя"); if (hk_set(HK_MIC, &k)) st |= 1;
        k = (Key){ K_ESC };
        check(!hk_set(HK_MIC, &k), "pref: Esc микрофону нельзя (им отменяют назначение)"); if (hk_set(HK_MIC, &k)) st |= 1;
        n0++;
    }
    {   /* текст <-> сочетание */
        Key k, p;
        check(combo_parse("ctrl+alt+u1078", &k) && k.code == K_CHAR && k.ch == 0x436 && k.ctrl && k.alt,
              "pref: разбор ctrl+alt+u1078"); if (!combo_parse("ctrl+alt+u1078", &k) || k.ch != 0x436) st |= 1;
        char t[48];
        combo_text(&k, t, sizeof t);
        check(combo_parse(t, &p) && !memcmp(&k, &p, sizeof(Key)), "pref: текст сочетания читается назад");
        if (!combo_parse(t, &p) || memcmp(&k, &p, sizeof(Key))) st |= 1;
        check(combo_parse("f12", &p) && p.code == K_F12, "pref: разбор f12"); if (!combo_parse("f12", &p) || p.code != K_F12) st |= 1;
        check(!combo_parse("ctrl+ctrl+q", &p), "pref: мусор не разбирается"); if (combo_parse("ctrl+ctrl+q", &p)) st |= 1;
        check(!strcmp(hk_key_name(&(Key){ K_CHAR, 'k', .ctrl = true }), "Ctrl+K"), "pref: имя Ctrl+K");
        check(!strcmp(hk_key_name(&(Key){ K_ENTER, .alt = true }), "Alt+Enter"), "pref: имя Alt+Enter");
        check(!strcmp(hk_key_name(&(Key){ K_F5 }), "F5"), "pref: имя F5");
        n0++;
    }
    {   /* режим картинок: значение 0..2 читается из записи, чужое — игнор */
        int was = PR.photo;
        PR.photo = 0;
        prefs_parse(APP_HEAD "photo=2\n");
        check(PR.photo == 2, "pref: режим картинок читается"); if (PR.photo != 2) st |= 1;
        prefs_parse(APP_HEAD "photo=9\n");
        check(PR.photo == 2, "pref: режим картинок вне 0..2 игнор"); if (PR.photo != 2) st |= 1;
        PR.photo = was;
        n0++;
    }
    {   /* стикеры и GIF: по умолчанию включены, выключаются записью media=0 */
        bool was = PR.media;
        PR.media = true;
        prefs_parse(APP_HEAD "media=0\n");
        check(!PR.media, "pref: стикеры и GIF выключаются"); if (PR.media) st |= 1;
        prefs_parse(APP_HEAD "media=1\n");
        check(PR.media, "pref: стикеры и GIF включаются"); if (!PR.media) st |= 1;
        PR.media = was;
        n0++;
    }
    {   /* «Оптимизация стикера»: вкл — упрощённый рендер (дефолт), выкл — полное качество */
        bool was = PR.stickopt;
        PR.stickopt = true;
        prefs_parse(APP_HEAD "stickopt=0\n");
        check(!PR.stickopt, "pref: оптимизация стикера выключается"); if (PR.stickopt) st |= 1;
        prefs_parse(APP_HEAD "stickopt=1\n");
        check(PR.stickopt, "pref: оптимизация стикера включается"); if (!PR.stickopt) st |= 1;
        PR.stickopt = was;
        n0++;
    }
    {   /* «Поддержка тяжёлых стикеров»: по умолчанию вкл, выключается записью stickheavy=0 */
        bool was = PR.stickheavy;
        PR.stickheavy = true;
        prefs_parse(APP_HEAD "stickheavy=0\n");
        check(!PR.stickheavy, "pref: поддержка тяжёлых стикеров выключается"); if (PR.stickheavy) st |= 1;
        prefs_parse(APP_HEAD "stickheavy=1\n");
        check(PR.stickheavy, "pref: поддержка тяжёлых стикеров включается"); if (!PR.stickheavy) st |= 1;
        PR.stickheavy = was;
        n0++;
    }
    {   /* «Загружать картинки в чате (бета)»: по умолчанию выкл, включается записью chatimg=1 */
        bool was = PR.chatimg;
        PR.chatimg = false;
        prefs_parse(APP_HEAD "chatimg=1\n");
        check(PR.chatimg, "pref: картинки в чате включаются (бета)"); if (!PR.chatimg) st |= 1;
        prefs_parse(APP_HEAD "chatimg=0\n");
        check(!PR.chatimg, "pref: картинки в чате выключаются"); if (PR.chatimg) st |= 1;
        PR.chatimg = was;
        n0++;
    }
    {   /* аппаратное декодирование видео: включается и выключается */
        bool was = PR.hwdec;
        PR.hwdec = true;
        prefs_parse(APP_HEAD "hwdec=0\n");
        check(!PR.hwdec, "pref: аппаратное декодирование выключается"); if (PR.hwdec) st |= 1;
        prefs_parse(APP_HEAD "hwdec=1\n");
        check(PR.hwdec, "pref: аппаратное декодирование включается"); if (!PR.hwdec) st |= 1;
        PR.hwdec = was;
        n0++;
    }
    {   /* автообновление: по умолчанию включено, выключается записью autoupdate=0 */
        bool was = PR.autoupdate;
        PR.autoupdate = true;
        prefs_parse(APP_HEAD "autoupdate=0\n");
        check(!PR.autoupdate, "pref: автообновление выключается"); if (PR.autoupdate) st |= 1;
        prefs_parse(APP_HEAD "autoupdate=1\n");
        check(PR.autoupdate, "pref: автообновление включается"); if (!PR.autoupdate) st |= 1;
        PR.autoupdate = was;
        n0++;
    }
    {   /* интерфейс terminal opencode: по умолчанию старый, включается записью opencode=1 */
        bool was = PR.opencode;
        PR.opencode = false;
        prefs_parse(APP_HEAD "opencode=1\n");
        check(PR.opencode, "pref: интерфейс terminal opencode включается"); if (!PR.opencode) st |= 1;
        prefs_parse(APP_HEAD "opencode=0\n");
        check(!PR.opencode, "pref: интерфейс terminal opencode выключается (старый)"); if (PR.opencode) st |= 1;
        PR.opencode = was;
        n0++;
    }
    {   /* вкладки чатов и каналов сверху: по умолчанию включены, выключаются записью tabs=0 */
        bool was = PR.tabs;
        PR.tabs = true;
        prefs_parse(APP_HEAD "tabs=0\n");
        check(!PR.tabs, "pref: вкладки чатов и каналов сверху выключаются"); if (PR.tabs) st |= 1;
        prefs_parse(APP_HEAD "tabs=1\n");
        check(PR.tabs, "pref: вкладки чатов и каналов сверху включаются"); if (!PR.tabs) st |= 1;
        PR.tabs = was;
        n0++;
    }
    {   /* переводчик: целевой язык и автоперевод */
        int wl = PR.trlang; bool wa = PR.trauto;
        PR.trlang = 0; PR.trauto = false;
        prefs_parse(APP_HEAD "trlang=4\ntrauto=1\n");
        check(PR.trlang == 4 && PR.trauto, "pref: язык перевода и автоперевод читаются"); if (PR.trlang != 4 || !PR.trauto) st |= 1;
        prefs_parse(APP_HEAD "trlang=99\n");
        check(PR.trlang == 4, "pref: язык перевода вне таблицы игнор"); if (PR.trlang != 4) st |= 1;
        prefs_parse(APP_HEAD "trlang=\n");
        check(PR.trlang == 4, "pref: пустой язык перевода игнор"); if (PR.trlang != 4) st |= 1;
        prefs_parse(APP_HEAD "trauto=0\n");
        check(!PR.trauto, "pref: автоперевод выключается"); if (PR.trauto) st |= 1;
        PR.trlang = wl; PR.trauto = wa;
        n0++;
    }
    {   /* кнопка «свернуть»: трей по настройке mintray; без трея — всегда панель задач */
        bool was = PR.min_tray;
        PR.min_tray = true;
        prefs_parse(APP_HEAD "mintray=0\n");
        check(!PR.min_tray, "pref: кнопка свернуть — на панель задач (mintray=0)"); if (PR.min_tray) st |= 1;
        prefs_parse(APP_HEAD "mintray=1\n");
        check(PR.min_tray, "pref: кнопка свернуть — в трей (mintray=1)"); if (!PR.min_tray) st |= 1;
        PR.min_tray = was;
        bool wt = O.tray, wn = O.no_tray; PR.min_tray = true; O.no_tray = false; O.tray = true;
        bool a = app_min_to_tray();
        PR.min_tray = false; bool b = app_min_to_tray();
        PR.min_tray = true; O.tray = false; bool c = app_min_to_tray();
        O.tray = wt; O.no_tray = wn; PR.min_tray = was;
        check(a && !b && !c, "pref: сворачивание в трей — по mintray и только при включённом трее");
        if (!(a && !b && !c)) st |= 1;
        n0++;
    }
    {   /* режим сверх экономии: по умолчанию выкл, читается/сохраняется ключом eco */
        bool was = PR.eco;
        PR.eco = false;
        prefs_parse(APP_HEAD "eco=1\n");
        check(PR.eco, "pref: режим сверх экономии включается (eco=1)"); if (!PR.eco) st |= 1;
        prefs_parse(APP_HEAD "eco=0\n");
        check(!PR.eco, "pref: режим сверх экономии выключается (eco=0)"); if (PR.eco) st |= 1;
        prefs_parse(APP_HEAD "eco=2\n");
        check(!PR.eco, "pref: мусор в eco игнор"); if (PR.eco) st |= 1;
        PR.eco = was;
        n0++;
    }
    hk_reset();                                  /* проверки меняли сочетания — вернуть по умолчанию */
    check(hk_is_default(HK_QUIT) && hk_is_default(HK_GSHOW) && !hk_is_default(HK_QS + HK_N),
          "pref: сброс к умолчаниям");
    return st | (n0 > 0 ? 0 : 1);
}
