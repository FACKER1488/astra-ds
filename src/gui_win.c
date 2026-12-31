/* Окно-терминал: бэкенд Windows (чистый Win32 + GDI).
 * Моноширинный системный шрифт (Cascadia Mono, иначе Consolas, иначе Courier New), размер по DPI
 * монитора (per-monitor DPI v2). Рисование — в WM_PAINT через ExtTextOutW по строкам сетки
 * (gui_grid.c), прогонами одинаковых атрибутов и цветов: только строки из области перерисовки,
 * без буфера на всё окно. Цвета по умолчанию — как у Discord (тёмная тема #313338/#dbdee1,
 * светлая — #ffffff/#313338, по теме системы); SGR-цвета — из палитры сетки.
 * Ожидание без опроса: term_waitables отдаёт признак W_WINMSG, plat_wait ждёт объекты и очередь
 * окна одним MsgWaitForMultipleObjectsEx.
 * Снимок (--shot, только с --demo): окно не показывается вовсе, сетка рисуется в DIB и пишется в BMP. */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <windowsx.h>
#include <dwmapi.h>
#include <sddl.h>
#include <shellapi.h>
#include <usp10.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gui.h"

int plat_win_map_vk(WORD vk);                   /* plat_win.c: виртуальная клавиша -> K_* */
void win_log(const char *fmt, ...);             /* plat_win.c: журнал окна (winlog.flag рядом с exe) */
void ui_invite_request(const char *url);        /* ui.c: входящая ссылка-приглашение Discord */
extern char g_invite_url[1024];                 /* main.c: ссылка из аргументов запуска */
#define ASTRA_CD_INVITE 0x41535452u             /* WM_COPYDATA dwData: ссылка-приглашение */

static void push(Key k);                        /* нажатие в очередь интерфейса (определение ниже) */
static HWND hwnd;
static bool hidden;
static double qpc_ms(void) {                     /* ASTRA_PERF: точные миллисекунды для фаз отрисовки */
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}
static bool s_diag_vis;                         /* ASTRA_DIAG_VIS: показать за экраном без активации (A/B CPU) */
static HFONT f_norm, f_bold;
static HFONT f_ital;                            /* курсив (SGR 3), при первой нужде */
#define FB_MAX 28
static const WCHAR *const f_fb_faces[FB_MAX] = { /* запасные шрифты для символов, которых нет в основном (CJK, значки, эмодзи и пр.) */
    L"MS Gothic", L"Yu Gothic", L"Microsoft YaHei", L"SimSun", L"Malgun Gothic",
    L"Segoe UI Symbol", L"Segoe UI Emoji", L"Segoe UI Historic", L"Segoe UI",
    L"Cambria Math", L"Ebrima", L"Gadugi", L"Javanese Text", L"Microsoft Himalaya",
    L"Mongolian Baiti", L"Nirmala UI", L"Leelawadee UI", L"Myanmar Text",
    L"Microsoft New Tai Lue", L"Microsoft Tai Le", L"Microsoft PhagsPa", L"MV Boli",
    L"Sylfaen", L"Tahoma", L"Lucida Sans Unicode"
};
static HFONT f_fb[FB_MAX];                      /* создаются лениво, по первому нужному символу */
static u8 f_fb_state[FB_MAX];                   /* 0 — ещё не пробовали, 1 — шрифта нет, 2 — создан */
static struct { u32 cp; u8 style; u8 res; } fb_cache[512];   /* кэш: cp+начертание -> шрифт (0 — основной, 1..FB_MAX — f_fb[res-1], 255 — нет ни в одном) */
static u8 s_cun_w[0x550];                       /* клинопись U+12000..U+1254F: сколько клеток занимает глиф (0 — ещё не мерили) */
static HDC s_width_dc;                          /* отдельный DC для измерения глифов вне BMP */
static int gf_width(u32 cp);
static HFONT f_small[5];                        /* мелкая сетка картинок: высота клетки / K, K = 2..4 */
static const WCHAR *face_used = L"Consolas";
static int cw = 8, chh = 16, asc = 12;          /* клетка и базовая линия, пикселы */
static UINT dpi = 96;
static int last_mx = -1, last_my = -1, wheel_acc;
static bool drag_on;                            /* левая зажата в окне (для WM_CAPTURECHANGED) */
#define WM_TRAY (WM_APP + 1)
#define WM_RAISE (WM_APP + 2)               /* второй экземпляр просит показать окно (см. single_instance) */
static NOTIFYICONDATAW nid;                     /* №124: значок в трее (появляется при первом уведомлении или --tray) */
static bool tray_added;
static UINT g_msg_taskbar;                       /* TaskbarCreated: панель задач создана/пересоздана — значок перерегистрировать */
static DWORD tray_deadline, tray_retry;          /* значок не удался на старте (ранняя загрузка ПК): молча долбить до дедлайна,
                                                  * не появился — показать окно (не терять приложение без значка) */
static int last_vk;                             /* №141: VK последнего нажатия в окне (выбор клавиши рации) */
static WCHAR hi_sur;

#define COLS0 110                               /* начальный размер окна в клетках */
#define ROWS0 34
#define PT 11                                   /* кегль шрифта, пункты */
static int zoom = 100;                          /* №15: масштаб шрифта, % */
static int font_h(void) { return -MulDiv(PT * zoom, (int)dpi, 7200); }

static COLORREF cref(u32 rgb) { return RGB((rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255); }

/* Тема: HKCU\...\Themes\Personalize\AppsUseLightTheme (нет значения — светлая). */
static void theme_load(void) {
    DWORD v = 1, sz = sizeof v;
    bool light = RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                              L"AppsUseLightTheme", RRF_RT_REG_DWORD, NULL, &v, &sz) == ERROR_SUCCESS && v != 0;
    G.def_bg = light ? 0xFFFFFF : 0x313338;
    G.def_fg = light ? 0x313338 : 0xDBDEE1;
    if (hwnd) {
        BOOL dark = !light;                      /* тёмный заголовок окна (DWMWA_USE_IMMERSIVE_DARK_MODE) */
        DwmSetWindowAttribute(hwnd, 20, &dark, sizeof dark);
    }
}

static HFONT font_try(const WCHAR *face, int h, int weight, HDC dc) {
    LOGFONTW lf = {0};
    lf.lfHeight = h;
    lf.lfWeight = weight;
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfOutPrecision = OUT_TT_PRECIS;
    lf.lfQuality = CLEARTYPE_QUALITY;
    lf.lfPitchAndFamily = FIXED_PITCH | FF_MODERN;
    wcsncpy(lf.lfFaceName, face, LF_FACESIZE - 1);
    HFONT f = CreateFontIndirectW(&lf);
    if (!f) return NULL;
    WCHAR got[LF_FACESIZE];
    HGDIOBJ old = SelectObject(dc, f);
    int k = GetTextFaceW(dc, LF_FACESIZE, got);
    SelectObject(dc, old);
    if (k <= 0 || _wcsicmp(got, face)) { DeleteObject(f); return NULL; }   /* подменён другим шрифтом */
    return f;
}

static void fonts_make(void) {
    HDC dc = GetDC(hwnd);
    int h = font_h();
    static const WCHAR *const faces[] = { L"Cascadia Mono", L"Consolas", L"Courier New" };
    HFONT n = NULL, b = NULL;
    for (int i = 0; i < 3 && !n; i++) {
        n = font_try(faces[i], h, FW_NORMAL, dc);
        if (n) { b = font_try(faces[i], h, FW_BOLD, dc); face_used = faces[i]; }
    }
    if (!n) {                                    /* последний запас: системный моноширинный */
        LOGFONTW lf = {0};
        lf.lfHeight = h;
        lf.lfPitchAndFamily = FIXED_PITCH | FF_MODERN;
        n = CreateFontIndirectW(&lf);
    }
    if (!b) b = n;
    if (f_bold && f_bold != f_norm) DeleteObject(f_bold);
    if (f_norm) DeleteObject(f_norm);
    for (int i = 0; i < FB_MAX; i++) { if (f_fb[i]) DeleteObject(f_fb[i]); f_fb[i] = NULL; }
    memset(f_fb_state, 0, sizeof f_fb_state);
    memset(fb_cache, 0, sizeof fb_cache);
    memset(s_cun_w, 0, sizeof s_cun_w);
    cp_width_hook(gf_width);
    if (f_ital) DeleteObject(f_ital);
    f_ital = NULL;
    f_norm = n;
    f_bold = b;
    HGDIOBJ old = SelectObject(dc, f_norm);
    TEXTMETRICW tm;
    SIZE s;
    if (GetTextMetricsW(dc, &tm)) { chh = tm.tmHeight; asc = tm.tmAscent; }
    if (GetTextExtentPoint32W(dc, L"M", 1, &s) && s.cx > 0) cw = s.cx;
    if (chh < 4) chh = 4;
    if (cw < 2) cw = 2;
    SelectObject(dc, old);
    /* мелкие шрифты: высота ячейки (положительная lfHeight) = высота клетки / K, не меньше 3 px */
    for (int k = 2; k <= 4; k++) {
        if (f_small[k]) DeleteObject(f_small[k]);
        f_small[k] = NULL;
        if (chh / k < 3) continue;
        LOGFONTW lf = {0};
        lf.lfHeight = chh / k;
        lf.lfWidth = cw / k > 0 ? cw / k : 1;
        lf.lfWeight = FW_NORMAL;
        lf.lfCharSet = DEFAULT_CHARSET;
        lf.lfOutPrecision = OUT_TT_PRECIS;
        lf.lfQuality = ANTIALIASED_QUALITY;
        lf.lfPitchAndFamily = FIXED_PITCH | FF_MODERN;
        wcsncpy(lf.lfFaceName, face_used, LF_FACESIZE - 1);
        f_small[k] = CreateFontIndirectW(&lf);
    }
    ReleaseDC(hwnd, dc);
}
int gb_fine_scale(void) {
    for (int k = 4; k >= 2; k--) if (f_small[k]) return k;
    return 0;
}
static void on_size(void);
/* №15: шаг 10 %, шрифт 10..28 px (при 96 dpi; на других — пропорционально); окно — прежнего размера.
 * GDI-шрифты пересоздаются (старые удаляются в fonts_make) — память не растёт. */
bool gb_zoom(int step) {
    int z = step ? zoom + 10 * step : 100;
    int px = MulDiv(PT * z, 96, 7200);          /* высота шрифта без учёта dpi монитора */
    if (step > 0 && px > 28) return false;
    if (step < 0 && px < 10) return false;
    if (z == zoom) return false;
    zoom = z;
    fonts_make();
    if (!hidden) on_size();                     /* число клеток по прежнему окну; K_RESIZE — если сменилось */
    if (hwnd) InvalidateRect(hwnd, NULL, FALSE);
    return true;
}
int gb_zoom_pct(void) { return zoom; }
/* Окно скрыто (трей/снимок) или свёрнуто/убрано с экрана: анимации и перерисовку можно не гнать.
 * Важно: hidden-флаг выставляется только при открытии (--shot/старт в трее), а ShowWindow(SW_HIDE)
 * и сворачивание в трей его не меняют — поэтому спрашиваем состояние окна у системы. */
bool gb_hidden(void) {
#ifdef ASTRA_DIAG_PREFIX
    return hidden;                               /* эмуляция «до фикса»: только флаг открытия */
#else
    if (hidden) return true;
    return hwnd && (!IsWindowVisible(hwnd) || IsIconic(hwnd));
#endif
}
/* Окно в фокусе (пользователь его видит и работает с ним). Перекрытое игрой окно остаётся
 * IsWindowVisible, но не foreground — живой растр Lottie там не тикаем: именно его отрисовка
 * и давала 10-35% ядра в фоне. GIF/стикеры (лёгкие) живут и без фокуса. */
bool gb_active(void) {
    if (!hwnd || hidden) return false;
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) return false;
    return GetForegroundWindow() == hwnd;
}
static void tray_add(void) {
    if (tray_added || hidden || !hwnd) return;
    nid.cbSize = sizeof nid;
    nid.hWnd = hwnd;
    nid.uID = 1;
    nid.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE;
    nid.uCallbackMessage = WM_TRAY;
    nid.hIcon = (HICON)LoadImageW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(1), IMAGE_ICON,
                                  GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR);
    wcscpy(nid.szTip, L"Astra DS");
    tray_added = Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;
    win_log("tray_add: Shell_NotifyIconW=%d (hidden=%d)", tray_added, hidden);
}
static void tray_del(void) { if (tray_added) { Shell_NotifyIconW(NIM_DELETE, &nid); tray_added = false; } }
/* Окно из трея: восстановить, отдать фокус и перерисовать клиента целиком. */
static void tray_show(HWND h) {
    win_log("show: tray_show");
    ShowWindow(h, SW_RESTORE);
    SetForegroundWindow(h);
    InvalidateRect(h, NULL, FALSE);            /* молот: даже если область обновления стёрта - рисуем всё */
    UpdateWindow(h);
}
/* №123: всплывающее уведомление (текст уже очищен store.c); строки в nid затираются после показа */
/* UTF-8 -> WCHAR не длиннее cap-1, по символам (не оборвать суррогатную пару) */
static void wcopy(WCHAR *dst, int cap, const char *s) {
    WCHAR tmp[512];
    int n = MultiByteToWideChar(CP_UTF8, 0, s ? s : "", -1, tmp, 512);
    if (n <= 0) { dst[0] = 0; return; }
    n--;                                        /* без завершающего 0 */
    if (n > cap - 1) { n = cap - 1; if (n > 0 && tmp[n - 1] >= 0xD800 && tmp[n - 1] <= 0xDBFF) n--; }
    memcpy(dst, tmp, (size_t)n * sizeof(WCHAR));
    dst[n] = 0;
    SecureZeroMemory(tmp, sizeof tmp);
}
/* Контекстное меню значка (правая кнопка): открыть окно или выйти. */
static void tray_menu(HWND h) {
    WCHAR op[48], ex[48];
    wcopy(op, 48, "Открыть Astra DS");
    wcopy(ex, 48, "Выход");
    HMENU m = CreatePopupMenu();
    if (!m) { tray_show(h); return; }
    AppendMenuW(m, MF_STRING, 1, op);
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, 2, ex);
    POINT p;
    GetCursorPos(&p);
    SetForegroundWindow(h);                    /* квирк: иначе меню не закрывается по щелчку мимо */
    int pick = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, p.x, p.y, 0, h, NULL);
    DestroyMenu(m);
    PostMessageW(h, WM_NULL, 0, 0);            /* квирк: дать циклу сообщений обработать щелчок */
    if (pick == 1) tray_show(h);
    else if (pick == 2) {                      /* выход — как крестик без «в трей» */
        tray_del();
        G.closed = true;
        ShowWindow(h, SW_HIDE);
        push((Key){ .code = K_CHAR, .ch = 'q', .ctrl = true });
    }
}
void *gb_hwnd(void) { return hwnd; }            /* хозяин модальных диалогов (диалог выбора файла) */
void gb_notify(const char *title, const char *text) {
    if (!hwnd) return;                         /* и когда окно скрыто в трее — уведомление нужнее всего */
    static ULONGLONG last;
    static int skipped;
    ULONGLONG now = GetTickCount64();
    if (last && now - last < 2000) { skipped++; return; }   /* У-3: не чаще раза в 2 с, остальное — счётчиком */
    last = now;
    tray_add();
    if (!tray_added) return;
    nid.uFlags = NIF_INFO;
    wcopy(nid.szInfoTitle, 64, title ? title : "Astra DS");
    if (skipped) {
        char t[300];
        snprintf(t, sizeof t, "%s (и ещё %d)", text ? text : "", skipped);
        wcopy(nid.szInfo, 256, t);
        SecureZeroMemory(t, sizeof t);
        skipped = 0;
    } else wcopy(nid.szInfo, 256, text);
    nid.dwInfoFlags = NIIF_INFO;
    Shell_NotifyIconW(NIM_MODIFY, &nid);
    sound_msg_diag(NULL, 0);                   /* уведомление со звуком (voice.c: prefs()->sound;
                                                * звонок не рвём - voice.c сам проверит) */
    SecureZeroMemory(nid.szInfo, sizeof nid.szInfo);
    SecureZeroMemory(nid.szInfoTitle, sizeof nid.szInfoTitle);
    if (hidden) gb_flash(false);               /* окно в трее: помигать значком, что есть новости */
}
void gb_title(const char *utf8) {              /* заголовок окна: счётчик непрочитанных (ui_tick) */
    if (!hwnd) return;
    WCHAR w[160];
    wcopy(w, 160, utf8 && *utf8 ? utf8 : "Astra DS");
    SetWindowTextW(hwnd, w);
}

/* Мигание значка на панели задач: until_focus — мигать, пока окно не поднимут (входящий звонок). */
void gb_flash(bool until_focus) {
    if (!hwnd) return;
    FLASHWINFO f;
    memset(&f, 0, sizeof f);
    f.cbSize = sizeof f;
    f.hwnd = hwnd;
    f.dwFlags = until_focus ? (FLASHW_ALL | FLASHW_TIMERNOFG) : FLASHW_ALL;
    f.uCount = 4;
    f.dwTimeout = 0;
    FlashWindowEx(&f);
}
int gb_last_vk(void) { return last_vk; }

/* ---------- глобальные клавиши (RegisterHotKey; pref.c HK_GSHOW и HK_MIC с Ctrl/Alt) ---------- */
/* Код клавиши для RegisterHotKey: F1..F12 — VK_F1+; буквы/цифры — по позиции QWERTY (ЙЦУКЕН ->
 * латиница, иначе Ctrl+Л не было бы Ctrl+K); прочее — 0 (не регистрируется). */
static u32 hotkey_vk(const Key *k) {
    if (k->code >= K_F1 && k->code <= K_F12) return (u32)(VK_F1 + (k->code - K_F1));
    if (k->code != K_CHAR) return 0;
    u32 c = hk_latin(k->ch);
    if (c >= 'a' && c <= 'z') return c - 'a' + 'A';
    if (c >= '0' && c <= '9') return c;
    return 0;
}
static void hotkey_apply(void) {
    if (!hwnd) return;
    UnregisterHotKey(hwnd, 1);
    const Key *k = hk_combo(HK_GSHOW);
    if (!k || k->code == K_NONE || k->code == K_MOUSE) goto mic;
    u32 mods = MOD_NOREPEAT;
    if (k->ctrl) mods |= MOD_CONTROL;
    if (k->alt) mods |= MOD_ALT;
    if (k->shift) mods |= MOD_SHIFT;
    u32 vk = hotkey_vk(k);
    if (vk) RegisterHotKey(hwnd, 1, mods, vk);
mic:                                             /* микрофон глобален сам: Ctrl/Alt+клавиша — RegisterHotKey
                                                  * (перехватывается: в игре такое сочетание чужое не сработает);
                                                  * одиночная и Shift+клавиша — voice_mic_poll, нажатие идёт
                                                  * насквозь, чужие программы его не теряют */
    UnregisterHotKey(hwnd, 2);
    k = hk_combo(HK_MIC);
    if (!k || !(k->ctrl || k->alt)) return;
    mods = MOD_NOREPEAT;
    if (k->ctrl) mods |= MOD_CONTROL;
    if (k->alt) mods |= MOD_ALT;
    if (k->shift) mods |= MOD_SHIFT;
    vk = hotkey_vk(k);
    if (vk) RegisterHotKey(hwnd, 2, mods, vk);
}
/* №16: полный экран — окно без рамки на весь монитор; обратно — прежние стиль и место */
int gb_fullscreen(int mode) {
    static WINDOWPLACEMENT prev;
    static LONG style;
    static bool on;
    if (!hwnd || hidden) return on;
    bool want = mode < 0 ? !on : mode != 0;
    if (want == on) return on;
    if (want) {
        style = GetWindowLongW(hwnd, GWL_STYLE);
        prev.length = sizeof prev;
        GetWindowPlacement(hwnd, &prev);
        MONITORINFO mi = { .cbSize = sizeof mi };
        if (!GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi)) return on;
        SetWindowLongW(hwnd, GWL_STYLE, style & ~WS_OVERLAPPEDWINDOW);
        SetWindowPos(hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    } else {
        SetWindowLongW(hwnd, GWL_STYLE, style);
        SetWindowPlacement(hwnd, &prev);
        SetWindowPos(hwnd, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    }
    on = want;
    return on;
}

/* ---------- рисование ---------- */
static void fill(HDC dc, const RECT *r, u32 rgb) {
    SetBkColor(dc, cref(rgb));
    ExtTextOutW(dc, 0, 0, ETO_OPAQUE, r, NULL, 0, NULL);
}
/* Курсив (SGR 3): тот же шрифт с наклоном, создаётся при первой нужде. */
static HFONT ital_font(HDC dc) {
    if (f_ital) return f_ital;
    LOGFONTW lf = {0};
    if (!GetObjectW(f_norm, sizeof lf, &lf)) return f_norm;
    lf.lfItalic = TRUE;
    f_ital = CreateFontIndirectW(&lf);
    (void)dc;
    return f_ital ? f_ital : f_norm;
}
/* Подстановка шрифтов для символов, которых нет в основном: GDI font linking срабатывает не для всех
 * шрифтов и блоков Unicode (Cascadia/Consolas не подхватывают CJK, значки и эмодзи — выходили
 * квадратики). Запасные шрифты той же высоты создаются лениво, по первому нужному символу; для
 * каждого символа один раз проверяется, в каком шрифте есть глиф (BMP — GetGlyphIndicesW, вне BMP —
 * ScriptShape из usp10), результат кладётся в fb_cache (сбрасывается в fonts_make). */
static bool glyph_has(HDC dc, HFONT f, u32 cp) {
    if (!f) return false;
    HGDIOBJ old = SelectObject(dc, f);
    bool ok = false;
    if (cp <= 0xFFFF) {
        WCHAR w = (WCHAR)cp;
        WORD gi = 0xFFFF;
        if (GetGlyphIndicesW(dc, &w, 1, &gi, GGI_MARK_NONEXISTING_GLYPHS) != GDI_ERROR && gi != 0xFFFF && gi != 0) {
            /* Пустой глиф (нулевой bbox) — не подходит: иначе ник из таких символов остаётся невидимым */
            GLYPHMETRICS gm;
            if (GetGlyphOutlineW(dc, w, GGO_METRICS, &gm, 0, NULL, NULL) != GDI_ERROR)
                ok = gm.gmBlackBoxX > 0 && gm.gmBlackBoxY > 0;
            else ok = true;
        }
    } else {
        WCHAR w[2];
        u32 v = cp - 0x10000;
        w[0] = (WCHAR)(0xD800 + (v >> 10));
        w[1] = (WCHAR)(0xDC00 + (v & 0x3FF));
        SCRIPT_CACHE sc = NULL;
        SCRIPT_ITEM it[4];
        SCRIPT_CONTROL ctl = {0};
        SCRIPT_STATE st = {0};
        int ni = 0;
        if (SUCCEEDED(ScriptItemize(w, 2, 4, &ctl, &st, it, &ni)) && ni >= 1) {
            SCRIPT_ANALYSIS sa = it[0].a;
            WORD gl[8], lc[8];
            SCRIPT_VISATTR va[8];
            int ng = 0;
            if (SUCCEEDED(ScriptShape(dc, &sc, w, 2, 8, &sa, gl, lc, va, &ng)) && !sa.fNoGlyphIndex && ng > 0 && gl[0] != 0) {
                bool ink = false, met = false;
                for (int j = 0; j < ng; j++) {
                    GLYPHMETRICS gm;
                    if (GetGlyphOutlineW(dc, gl[j], GGO_METRICS | GGO_GLYPH_INDEX, &gm, 0, NULL, NULL) != GDI_ERROR) {
                        met = true;
                        if (gm.gmBlackBoxX > 0 && gm.gmBlackBoxY > 0) ink = true;
                    }
                }
                ok = met ? ink : true;
            }
        }
        if (sc) ScriptFreeCache(&sc);
    }
    SelectObject(dc, old);
    return ok;
}
static HFONT fb_get(HDC dc, int i) {
    if (i < 0 || i >= FB_MAX) return NULL;
    if (!f_fb_state[i]) {
        f_fb[i] = f_fb_faces[i] ? font_try(f_fb_faces[i], font_h(), FW_NORMAL, dc) : NULL;
        f_fb_state[i] = f_fb[i] ? 2 : 1;
    }
    return f_fb_state[i] == 2 ? f_fb[i] : NULL;
}
static HFONT fb_pick(HDC dc, u32 cp, u8 style) {
    HFONT mainf = style == 1 ? f_bold : style == 2 ? ital_font(dc) : f_norm;
    if (cp <= 0x7E) return mainf;                /* ASCII есть в основном всегда */
    unsigned h = ((cp * 2654435761u) ^ (style * 0x9E3779B9u)) & 511u;
    u8 res;
    if (fb_cache[h].cp == cp && fb_cache[h].style == style) res = fb_cache[h].res;
    else {
        res = 0;
        if (!glyph_has(dc, mainf, cp)) {
            res = 255;
            for (int i = 0; i < FB_MAX; i++) {
                HFONT f = fb_get(dc, i);
                if (f && glyph_has(dc, f, cp)) { res = (u8)(i + 1); break; }
            }
        }
        fb_cache[h].cp = cp; fb_cache[h].style = style; fb_cache[h].res = res;
    }
    if (res >= 1 && res <= FB_MAX) return f_fb[res - 1];
    return mainf;
}
/* Ширина клинописи в клетках по реальному глифу запасного шрифта. В Segoe UI Historic знаки
 * U+12000..U+1254F пропорциональные и намного шире клетки (до 60-70 px при клетке 8 px);
 * без этого глиф рисовался в прямоугольнике одной-двух клеток и обрезался до нечитаемой полоски. */
static int gf_width(u32 cp) {
    if (cp < 0x12000 || cp > 0x1254F || !f_norm) return 0;
    u32 i = cp - 0x12000;
    if (s_cun_w[i]) return s_cun_w[i];
    int cells = 0;
    if (!s_width_dc) s_width_dc = CreateCompatibleDC(NULL);
    HDC dc = s_width_dc;
    if (dc) {
        HFONT f = fb_pick(dc, cp, 0);
        if (f) {
            HGDIOBJ old = SelectObject(dc, f);
            WCHAR w[2];
            u32 v = cp - 0x10000;
            w[0] = (WCHAR)(0xD800 + (v >> 10));
            w[1] = (WCHAR)(0xDC00 + (v & 0x3FF));
            SIZE sz;
            if (GetTextExtentPoint32W(dc, w, 2, &sz) && sz.cx > 0 && cw > 0)
                cells = (sz.cx + cw - 1) / cw;     /* вверх: глиф должен поместиться целиком */
            SelectObject(dc, old);
        }
    }
    if (cells < 2) cells = 2;                    /* блок уже в WIDE: минимум 2 клетки */
    if (cells > 12) cells = 12;
    s_cun_w[i] = (u8)cells;
    return cells;
}
static int s_grey_cells, s_grey_x, s_grey_y;    /* диагностика: клетки с bg=0 (тема #313338) в кадре */
static void draw_text(HDC dc, size_t ci, const RECT *r, const WCHAR *s, int n, const INT *dx) {
    u8 a = G.at[ci];
    u32 fg, bg;
    if (G.ui && !G.bg[ci]) {
        if (!s_grey_cells) { s_grey_x = (int)(ci % (size_t)G.cols); s_grey_y = (int)(ci / (size_t)G.cols); }
        s_grey_cells++;
    }
    grid_colors(a, G.fg[ci], G.bg[ci], &fg, &bg);
    if (G.ui && !G.bg[ci]) bg = 0x202225u;      /* как cell_bg: bg=0 — не тема #313338, а фон ленты */
    SetTextColor(dc, cref(fg));
    SetBkColor(dc, cref(bg));
    u8 style = (a & A_ITAL) ? 2 : (a & A_BOLD) ? 1 : 0;
    HFONT mainf = style == 2 ? ital_font(dc) : style == 1 ? f_bold : f_norm;
    bool ascii = true;
    for (int i = 0; i < n; i++) if ((u32)(unsigned short)s[i] > 0x7F) { ascii = false; break; }
    if (ascii) {
        SelectObject(dc, mainf);
        ExtTextOutW(dc, r->left, r->top, ETO_OPAQUE | ETO_CLIPPED, r, s, (UINT)n, dx);
    } else {
        /* прогон режется на отрезки с одинаковым выбранным шрифтом; позиции клеток сохраняются.
         * Фон — сразу на весь прямоугольник, каждый отрезок рисуется без ETO_OPAQUE и клипом по
         * всему прогону (не по своим клеткам): иначе широкие глифы запасных шрифтов обрезались
         * по краям клеток, а ETO_OPAQUE следующего отрезка стирал вылезшую часть предыдущего. */
        fill(dc, r, bg);
        int i = 0;
        while (i < n) {
            int start = i;
            u32 cp; int ul;
            if (s[i] >= 0xD800 && s[i] <= 0xDBFF && i + 1 < n && s[i + 1] >= 0xDC00 && s[i + 1] <= 0xDFFF) {
                cp = 0x10000u + (((u32)(unsigned short)s[i] - 0xD800u) << 10) + ((u32)(unsigned short)s[i + 1] - 0xDC00u);
                ul = 2;
            } else { cp = (u32)(unsigned short)s[i]; ul = 1; }
            HFONT use = fb_pick(dc, cp, style);
            i += ul;
            while (i < n) {
                u32 c2; int u2;
                if (s[i] >= 0xD800 && s[i] <= 0xDBFF && i + 1 < n && s[i + 1] >= 0xDC00 && s[i + 1] <= 0xDFFF) {
                    c2 = 0x10000u + (((u32)(unsigned short)s[i] - 0xD800u) << 10) + ((u32)(unsigned short)s[i + 1] - 0xDC00u);
                    u2 = 2;
                } else { c2 = (u32)(unsigned short)s[i]; u2 = 1; }
                if (fb_pick(dc, c2, style) != use) break;
                i += u2;
            }
            int off = 0;
            if (dx) for (int k = 0; k < start; k++) off += dx[k];
            SelectObject(dc, use);
            ExtTextOutW(dc, r->left + off, r->top, ETO_CLIPPED, r, s + start, (UINT)(i - start), dx ? dx + start : NULL);
        }
    }
    if (a & A_UL) {
        int t = (int)dpi / 96;
        RECT u = { r->left, r->top + asc + 1, r->right, r->top + asc + 1 + (t < 1 ? 1 : t) };
        if (u.bottom > r->bottom) { u.bottom = r->bottom; u.top = u.bottom - 1; }
        fill(dc, &u, fg);
    }
    if (a & A_STRIKE) {                         /* SGR 9: черта посередине клетки */
        int t = (int)dpi / 96;
        int my = r->top + (r->bottom - r->top) / 2;
        RECT u = { r->left, my, r->right, my + (t < 1 ? 1 : t) };
        fill(dc, &u, fg);
    }
}
/* Строка y целиком закрыта слоем мелкой сетки (он рисуется поверх): текст под ним не нужен.
 * Только если слой действительно будет нарисован (шрифт мелкой сетки создан). */
static bool row_covered(int x0, int x1, int y) {
    for (int li = 0; li < G.nlay; li++) {
        const Layer *l = &G.lay[li];
        if (!f_small[l->k]) continue;
        if (y < l->y || y >= l->y + l->h) continue;
        if (x0 >= l->x && x1 <= l->x + l->w) return true;
    }
    return false;
}
static void draw_row(HDC dc, int y) {
    static WCHAR wb[2000];
    static INT dx[2000];
    size_t row = (size_t)y * G.cols;
    const u32 *ch = G.ch + row;
    int x = 0;
    while (x < G.cols) {
        u32 c = ch[x];
        int w = 1;
        if (c != 0) while (x + w < G.cols && ch[x + w] == 0) w++;   /* клетки символа: 1, 2 или больше (клинопись) */
        if (c == 0 || w > 1 || c > 0xFFFF) {
            /* широкий символ, символ вне BMP или осиротевшая половина — по одному, в своих клетках */
            RECT r = { x * cw, y * chh, (x + w) * cw, (y + 1) * chh };
            WCHAR s[2];
            int n = 1;
            if (c == 0) s[0] = L' ';
            else if (c > 0xFFFF) { u32 v = c - 0x10000; s[0] = (WCHAR)(0xD800 + (v >> 10)); s[1] = (WCHAR)(0xDC00 + (v & 0x3FF)); n = 2; }
            else s[0] = (WCHAR)c;
            if (!row_covered(x, x + w, y)) draw_text(dc, row + (size_t)x, &r, s, n, NULL);
            x += w;
            continue;
        }
        /* прогон: одинаковые атрибуты и цвета, узкие символы BMP */
        int n = 0, x0 = x;
        size_t i0 = row + (size_t)x0;
        while (x < G.cols && ch[x] != 0 && ch[x] <= 0xFFFF && !(x + 1 < G.cols && ch[x + 1] == 0) &&
               G.at[row + x] == G.at[i0] && G.fg[row + x] == G.fg[i0] && G.bg[row + x] == G.bg[i0]) {
            wb[n] = (WCHAR)ch[x];
            dx[n] = cw;
            n++;
            x++;
        }
        RECT r = { x0 * cw, y * chh, x * cw, (y + 1) * chh };
        if (!row_covered(x0, x, y)) draw_text(dc, i0, &r, wb, n, dx);
    }
}
static long long s_lay_bmp, s_lay_glyph;   /* диагностика: сколько слоёв выведено битмапом/глифами */
/* Слои мелкой сетки поверх строки y: мелкие клетки, у которых верх внутри этой строки. Координаты
 * мелких клеток — пропорциональные (клетка не делится на K нацело), прогоны одинаковых цветов. */
static void draw_layers(HDC dc, int y) {
    static WCHAR wb[2000];
    static INT dx[2000];
    for (int li = 0; li < G.nlay; li++) {
        const Layer *l = &G.lay[li];
        if (y < l->y || y >= l->y + l->h || !f_small[l->k]) continue;
        int fw = l->k * l->w, fh = l->k * l->h, X0 = l->x * cw, Y0 = l->y * chh, PW = l->w * cw, PH = l->h * chh;
        if (l->px) {                             /* сплошной слой: один blit вместо тысяч текстовых вызовов */
            s_lay_bmp++;
            SetStretchBltMode(dc, COLORONCOLOR);  /* слой — готовые «пиксели»: без усреднения, в разы дешевле */
            BITMAPINFO bi;
            memset(&bi, 0, sizeof bi);
            bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bi.bmiHeader.biWidth = fw;
            bi.bmiHeader.biHeight = -fh;          /* сверху вниз, как храним */
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            bi.bmiHeader.biCompression = BI_RGB;
            StretchDIBits(dc, X0, y * chh, PW, chh, 0, (y - l->y) * l->k, fw, l->k, l->px, &bi, DIB_RGB_COLORS, SRCCOPY);
            continue;
        }
        SelectObject(dc, f_small[l->k]);
        s_lay_glyph++;
        for (int fy = (y - l->y) * l->k; fy < (y - l->y + 1) * l->k && fy < fh; fy++) {
            int top = Y0 + fy * PH / fh, bot = Y0 + (fy + 1) * PH / fh;
            const u8 *c = l->c + (size_t)fy * fw * 7;
            for (int fx = 0; fx < fw; ) {
                int f0 = fx, n = 0;
                const u8 *a = c + (size_t)fx * 7;
                while (fx < fw && n < 2000 && !memcmp(c + (size_t)fx * 7 + 1, a + 1, 6)) {
                    wb[n] = (WCHAR)c[(size_t)fx * 7];
                    dx[n] = (X0 + (fx + 1) * PW / fw) - (X0 + fx * PW / fw);
                    n++;
                    fx++;
                }
                RECT r = { X0 + f0 * PW / fw, top, X0 + fx * PW / fw, bot };
                SetTextColor(dc, RGB(a[1], a[2], a[3]));
                SetBkColor(dc, RGB(a[4], a[5], a[6]));
                ExtTextOutW(dc, r.left, r.top, ETO_OPAQUE | ETO_CLIPPED, &r, wb, (UINT)n, dx);
            }
        }
        SelectObject(dc, f_norm);
    }
}
#if defined(ASTRA_VIDEO) || defined(ASTRA_RASTER)
/* ---------- растр поверх клеток: кадр трансляции (в видео-сборке) и картинки просмотра (всегда) ---------- */
bool gb_video_ok(void) { return hwnd != NULL; }
bool gb_video_shown(void) { return hwnd && (hidden || (!IsIconic(hwnd) && IsWindowVisible(hwnd))); }   /* свёрнуто / в трее — нет */
void *gb_video_parent(void) { return hwnd; }
void *gb_vbuf_alloc(size_t n) { return malloc(n); }
void gb_vbuf_free(void *p, size_t n) { (void)n; free(p); }
void gb_cell_px(int *w, int *h) { *w = cw; *h = chh; }
void gb_video_inval(int x, int y, int w, int h) {   /* InvalidateRect можно звать из любого потока */
    if (!hwnd || hidden || !IsWindowVisible(hwnd) || IsIconic(hwnd) || w <= 0 || h <= 0) return;
    RECT r = { x, y, x + w, y + h };
    InvalidateRect(hwnd, &r, FALSE);
}
#define VID_RECTS 64                             /* трансляция + растр-картинка (просмотр) + превью ленты и аватары списков (GIV_PICS) + плитки камер (CAM_TILES) */
static int vid_rects(RECT *r) {                 /* области с кадром — текст под ними не рисуется */
    int n = 0;
    GvPaint g;
#ifdef ASTRA_VIDEO
    GvPaint t[VID_RECTS - 2];
#endif
#ifdef ASTRA_VIDEO
    if (gvid_paint_lock(&g)) { r[n++] = (RECT){ g.x, g.y, g.x + g.w, g.y + g.h }; gvid_paint_unlock(); }
#endif
    if (giv_paint_lock(&g)) { r[n++] = (RECT){ g.x, g.y, g.x + g.w, g.y + g.h }; giv_paint_unlock(); }
#ifdef ASTRA_VIDEO
    int k = gcam_paint_lock(t, VID_RECTS - 2);
    for (int i = 0; i < k; i++) r[n++] = (RECT){ t[i].x, t[i].y, t[i].x + t[i].w, t[i].y + t[i].h };
    gcam_paint_unlock();
    k = giv_pics_lock(t, VID_RECTS - 2 - k);    /* растровые превью ленты */
    for (int i = 0; i < k; i++) r[n++] = (RECT){ t[i].x, t[i].y, t[i].x + t[i].w, t[i].y + t[i].h };
    giv_pics_unlock();
#endif
    return n;
}
/* Слот задевает область перерисовки? Раньше vid_paint() blit'ил ВСЕ слоты на любой
 * WM_PAINT: один кадр гифки (30 раз в секунду) перерисовывал ещё и все аватары списков
 * и превью — это и жгло CPU. Красим только то, что реально попало в регион. */
static bool vp_hit(const RECT *rc, int x, int y, int w, int h) {
    RECT r = { x, y, x + w, y + h }, t;
    return IntersectRect(&t, &r, rc) != 0;
}
static void vid_blit(HDC dc, const GvPaint *gp) {
    GvPaint g = *gp;
    int dw, dh;                                  /* вписать с пропорциями (увеличение — силами GDI) */
    if ((long long)g.bw * g.h > (long long)g.bh * g.w) { dw = g.w; dh = (int)((long long)g.bh * g.w / g.bw); }
    else { dh = g.h; dw = (int)((long long)g.bw * g.h / g.bh); }
    int dx = g.x + (g.w - dw) / 2, dy = g.y + (g.h - dh) / 2;
    RECT bars[4] = { { g.x, g.y, g.x + g.w, dy }, { g.x, dy + dh, g.x + g.w, g.y + g.h },
                     { g.x, dy, dx, dy + dh }, { dx + dw, dy, g.x + g.w, dy + dh } };
    for (int i = 0; i < 4; i++) if (bars[i].left < bars[i].right && bars[i].top < bars[i].bottom) fill(dc, &bars[i], 0);
    BITMAPINFO bi = {0};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = g.bw;
    bi.bmiHeader.biHeight = -g.bh;               /* сверху вниз */
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    bool scaled = dw != g.bw || dh != g.bh;
    SetStretchBltMode(dc, scaled ? HALFTONE : COLORONCOLOR);   /* крупный вид: сглаживать, а не множить пиксели */
    if (scaled) SetBrushOrgEx(dc, 0, 0, NULL);
    StretchDIBits(dc, dx, dy, dw, dh, 0, 0, g.bw, g.bh, g.buf, &bi, DIB_RGB_COLORS, SRCCOPY);
}
static void vid_paint(HDC dc, const RECT *rc) {
    GvPaint g;
#ifdef ASTRA_VIDEO
    GvPaint t[VID_RECTS - 2];
#endif
#ifdef ASTRA_VIDEO
    if (gvid_paint_lock(&g)) { if (vp_hit(rc, g.x, g.y, g.w, g.h)) vid_blit(dc, &g); gvid_paint_unlock(); }
    int k = gcam_paint_lock(t, VID_RECTS - 2);  /* плитки камер */
    for (int i = 0; i < k; i++) if (vp_hit(rc, t[i].x, t[i].y, t[i].w, t[i].h)) vid_blit(dc, &t[i]);
    gcam_paint_unlock();
    k = giv_pics_lock(t, VID_RECTS - 2);        /* растровые превью ленты */
    for (int i = 0; i < k; i++) if (vp_hit(rc, t[i].x, t[i].y, t[i].w, t[i].h)) vid_blit(dc, &t[i]);
    giv_pics_unlock();
#endif
    if (giv_paint_lock(&g)) { if (vp_hit(rc, g.x, g.y, g.w, g.h)) vid_blit(dc, &g); giv_paint_unlock(); }   /* просмотр/аватар крупно — поверх всего */
}
#endif
/* Фон клетки сетки (с учётом инверсии A_INV): 0 — цвет темы, 1..255 — палитра окна. */
static u32 cell_bg(int x, int y) {
    size_t i = (size_t)y * (size_t)G.cols + (size_t)x;
    /* В полноэкранном интерфейсе клетка с bg 0 — ещё не нарисованная (только что добавленная
     * протяжкой окна): фон темы #313338 дал бы серую полосу до ближайшего кадра. */
    if (G.ui && G.bg[i] == 0) return 0x202225u;
    u32 f, b;
    grid_colors(G.at[i], G.fg[i], G.bg[i], &f, &b);
    return b;
}
/* Клетка под картинкой (аватар/значок): её фон — цвет пикселя, а не панели. Источники —
 * растровый слой окна (крупная картинка) и метка AT_IMG в сетке интерфейса (мелкая картинка
 * и заглушка, пока она качается). */
static bool img_cell(int x, int y) {
    if (ui_img_cell(x, y)) return true;
    for (int li = 0; li < G.nlay; li++) {
        const Layer *l = &G.lay[li];
        if (x >= l->x && x < l->x + l->w && y >= l->y && y < l->y + l->h) return true;
    }
    return false;
}
static bool plain_cell(int x, int y) {
    return x >= 0 && y >= 0 && x < G.cols && y < G.rows && !img_cell(x, y);
}
/* Фон для хвоста вне сетки. У клетки картинки (аватар, значок) bg — цвет пикселя, а не панели:
 * если продолжить его за сетку, под аватаркой вылезает цветная «удлинённая» полоса. Обычная
 * клетка продолжается своим фоном; для клетки картинки берём фон ближайшей обычной клетки в той
 * же строке (при равенстве — слева). Сверху — запасной путь, если строка целиком картинка. */
static u32 strip_bg(int x, int y) {
    if (!G.ui || plain_cell(x, y)) return cell_bg(x, y);
    int l = -1, r = -1;
    for (int d = 1; x - d >= 0; d++) if (plain_cell(x - d, y)) { l = x - d; break; }
    for (int d = 1; x + d < G.cols; d++) if (plain_cell(x + d, y)) { r = x + d; break; }
    if (l >= 0 && r >= 0) {
        u32 bl = cell_bg(l, y), br = cell_bg(r, y);
        if (bl != br) {                          /* разные панели: берём сторону более длинного прогона */
            int nl = 0, nr = 0;
            for (int xx = l; xx >= 0 && plain_cell(xx, y) && cell_bg(xx, y) == bl; xx--) nl++;
            for (int xx = r; xx < G.cols && plain_cell(xx, y) && cell_bg(xx, y) == br; xx++) nr++;
            return nl >= nr ? bl : br;
        }
        return bl;
    }
    if (l >= 0) return cell_bg(l, y);
    if (r >= 0) return cell_bg(r, y);
    for (int yy = y - 1; yy >= 0; yy--) if (plain_cell(x, yy)) return cell_bg(x, yy);
    return 0x202225u;
}
/* Хвосты клиента, не кратные клетке: при протяжке мышью размер окна произвольный, а сетка
 * закрывает только cols*cw x rows*chh. Остаток раньше заливался цветом темы #313338 — снизу
 * появлялась серая полоса (и справа тоже). Красим остаток цветом соседней клетки прогонами:
 * на обычном кадре это 1-3 ExtTextOutW вместо сотен заливок по клетке. */
static void edge_paint(HDC dc, const RECT *rc) {
    if (!G.ch || G.cols < 1 || G.rows < 1) return;
    const int gw = G.cols * cw, gh = G.rows * chh;
    int x0 = rc->left > 0 ? rc->left : 0, y0 = rc->top > 0 ? rc->top : 0;
    if (rc->bottom > gh) {                       /* полоса под последней строкой */
        int y = gh > y0 ? gh : y0, x = x0;
        while (x < rc->right) {
            int col = x / cw;
            if (col >= G.cols) col = G.cols - 1;
            int run = (col + 1) * cw;
            if (col == G.cols - 1 || run > rc->right) run = rc->right;   /* правый хвост — тем же цветом */
            RECT r = { x, y, run, rc->bottom };
            fill(dc, &r, strip_bg(col, G.rows - 1));
            x = run;
        }
    }
    if (rc->right > gw) {                        /* полоса справа от последней колонки */
        int y = y0, ye = rc->bottom < gh ? rc->bottom : gh;
        while (y < ye) {
            int row = y / chh;
            if (row >= G.rows) row = G.rows - 1;
            int run = (row + 1) * chh;
            if (run > ye) run = ye;
            RECT r = { gw, y, rc->right, run };
            fill(dc, &r, strip_bg(G.cols - 1, row));
            y = run;
        }
    }
}
static void paint(HDC dc, const RECT *rc) {
    static int pf = -1;
    if (pf < 0) pf = getenv("ASTRA_PERF") != NULL;
    double q0 = pf ? qpc_ms() : 0;
#if defined(ASTRA_VIDEO) || defined(ASTRA_RASTER)
    RECT vr[VID_RECTS];
    int nv = vid_rects(vr);
    bool vid = false;
    for (int i = 0; i < nv; i++) {
        RECT t;
        if (!IntersectRect(&t, &vr[i], rc)) continue;   /* область перерисовки видео не задевает — как раньше */
        vid = true;
        if (rc->left >= vr[i].left && rc->top >= vr[i].top && rc->right <= vr[i].right && rc->bottom <= vr[i].bottom) {
            vid_paint(dc, rc);                   /* новый кадр: перерисовка целиком внутри видео — текст не трогаем */
            return;
        }
    }
    if (vid) for (int i = 0; i < nv; i++) ExcludeClipRect(dc, vr[i].left, vr[i].top, vr[i].right, vr[i].bottom);
#endif
    double q1 = pf ? qpc_ms() : 0;
    SetBkMode(dc, OPAQUE);
    SetTextAlign(dc, TA_TOP | TA_LEFT | TA_NOUPDATECP);
    HGDIOBJ old = SelectObject(dc, f_norm);
    /* Подложку на всю область не заливаем: каждая строка рисуется с ETO_OPAQUE и сама
     * закрывает свои клетки. Сплошная заливка #313338 перед ними давала серую вспышку,
     * пока кадр (иногда десятки миллисекунд) дорисовывался. Хвосты вне сетки красит edge_paint. */
    int y0 = rc->top / chh, y1 = (rc->bottom + chh - 1) / chh;
    if (y1 > G.rows) y1 = G.rows;
    for (int y = y0 < 0 ? 0 : y0; y < y1; y++) { draw_row(dc, y); if (G.nlay) draw_layers(dc, y); }
    double q2 = pf ? qpc_ms() : 0;
    edge_paint(dc, rc);                          /* остаток вне сетки — не серой полосой */
    SelectObject(dc, old);
#if defined(ASTRA_VIDEO) || defined(ASTRA_RASTER)
    if (vid) { SelectClipRgn(dc, NULL); vid_paint(dc, rc); }
#endif
    if (pf) {
        double q3 = qpc_ms();
        win_log("paint2: rc=%ld,%ld %ldx%ld rows=%d..%d vid=%.2f rows=%.2f tail=%.2f total=%.2f",
                rc->left, rc->top, rc->right - rc->left, rc->bottom - rc->top, y0, y1,
                q1 - q0, q2 - q1, q3 - q2, q3 - q0);
    }
    if (s_grey_cells) {
        static i64 t;
        if (now_ms() - t >= 1000) {
            t = now_ms();
            win_log("paint grey: cells=%d first=%d,%d rc=%ld,%ld %ldx%ld rows=%d..%d", s_grey_cells,
                    s_grey_x, s_grey_y, rc->left, rc->top, rc->right - rc->left, rc->bottom - rc->top, y0, y1);
        }
        s_grey_cells = 0;
    }
}

#define GB_SCROLL_MAX 512
static struct {
    bool on;
    int x, w, ytop, ybot, dy, barcol;
    u8 keep[GB_SCROLL_MAX];
} s_sc;
static bool s_sc_arm;                            /* кадр листания: слоты, переехавшие с текстом, не invalidate'им */

void gb_scroll_arm(bool on) { s_sc_arm = on; }
bool gb_scroll_busy(void) { return s_sc_arm || s_sc.on; }
bool gb_scroll_ready(void) {                     /* области обновления нет: пиксели окна = прошлый кадр */
    if (!hwnd || hidden || !IsWindowVisible(hwnd) || IsIconic(hwnd)) return false;
    RECT r;
    return !GetUpdateRect(hwnd, &r, FALSE);
}

bool gb_scroll_covers(int px, int py, int pw, int ph) {
    if (!s_sc.on) return false;
    int l = s_sc.x * cw, t = s_sc.ytop * chh, r = (s_sc.x + s_sc.w) * cw, b = (s_sc.ybot + 1) * chh;
    return px < r && l < px + pw && py < b && t < py + ph;
}

void gb_scroll_plan(int x, int w, int ytop, int ybot, int dy, int barcol, const u8 *keep, int nkeep) {
    if (!hwnd || hidden || !IsWindowVisible(hwnd) || IsIconic(hwnd)) return;
    if (dy == 0 || w <= 0 || ybot < ytop || ytop < 0 || ybot >= G.rows) return;
    if (x < 0 || x + w > G.cols || ybot >= GB_SCROLL_MAX) return;
    memset(s_sc.keep, 0, sizeof s_sc.keep);
    int n = nkeep;                               /* маска всего кадра: полоса сдвига + изменившиеся строки */
    if (n > GB_SCROLL_MAX) n = GB_SCROLL_MAX;
    if (n > G.rows) n = G.rows;
    if (keep && n > 0) memcpy(s_sc.keep, keep, (size_t)n);
    s_sc.x = x; s_sc.w = w; s_sc.ytop = ytop; s_sc.ybot = ybot;
    s_sc.dy = dy; s_sc.barcol = barcol; s_sc.on = true;
}
void gb_scroll_cancel(void) { s_sc.on = false; }

/* Нарисовать строки-полосы из маски (0 — не трогать). */
static void paint_rows(HDC dc, const u8 *mask, int rows, const RECT *cl) {
    for (int y = 0; y < rows; ) {
        if (!mask[y]) { y++; continue; }
        int e = y + 1;
        while (e < rows && mask[e]) e++;
        RECT r = { 0, y * chh, cl->right, e == G.rows ? cl->bottom : e * chh };
        paint(dc, &r);
        y = e;
    }
}

/* Строки, попавшие в текущую область обновления (аватары/слоты, у которых сменился кадр).
 * Возвращает число строк, добавленных к маске (диагностика). */
static int mark_update_rows(u8 *mask, int rows) {
    int added = 0;
    HRGN rgn = CreateRectRgn(0, 0, 0, 0);
    if (!rgn) { memset(mask, 1, (size_t)rows); return rows; }
    int rt = GetUpdateRgn(hwnd, rgn, FALSE);
    if (rt == ERROR || rt == NULLREGION) { DeleteObject(rgn); return 0; }
    DWORD sz = GetRegionData(rgn, 0, NULL);
    RGNDATA *rd = sz ? malloc(sz) : NULL;
    if (rd && GetRegionData(rgn, sz, rd)) {
        const RECT *rr = (const RECT *)rd->Buffer;
        for (DWORD i = 0; i < rd->rdh.nCount; i++) {
            int y0 = rr[i].top / chh, y1 = (rr[i].bottom + chh - 1) / chh;
            if (y0 < 0) y0 = 0;
            if (y1 > rows) y1 = rows;
            for (int y = y0; y < y1; y++) if (!mask[y]) { mask[y] = 1; added++; }
        }
    } else {
        memset(mask, 1, (size_t)rows);            /* регион не разобрали - рисуем всё (как раньше) */
        added = rows;
    }
    free(rd);
    DeleteObject(rgn);
    return added;
}

void gb_flush(void) {
    if (!hwnd || !G.dirty) return;
    bool any = false;
    RECT cl;
    GetClientRect(hwnd, &cl);
    /* Кадр листания ленты: пиксели сдвигаем ScrollWindowEx (без invalidate — открывшуюся полосу
     * и строки с наложением дорисуем сами), ползунок перекрашиваем, UpdateWindow не зовём:
     * иначе в область обновления попадают аватары, переехавшие с текстом, и GDI перерисовывает
     * почти все 40 строк (~25 мс на щелчок колеса). */
    if (s_sc.on && !hidden && IsWindowVisible(hwnd) && !IsIconic(hwnd) && G.rows <= GB_SCROLL_MAX) {
        int x = s_sc.x, w = s_sc.w, ytop = s_sc.ytop, ybot = s_sc.ybot, dy = s_sc.dy, bc = s_sc.barcol;
        int sw = w;
        if (bc == x + w - 1) sw = w - 1;         /* полосу прокрутки не сдвигаем: её заливаем ниже */
        static u8 mask[GB_SCROLL_MAX];
        /* Маска кадра: в полосе сдвига — открывшаяся полоса + наложения, вне неё — только
         * реально изменившиеся строки. G.dirty взведён у всех строк, которые кадр перерисовал
         * (даже если клетки те же), поэтому его здесь не используем. */
        memset(mask, 0, sizeof mask);
        for (int y = 0; y < G.rows; y++) if (s_sc.keep[y]) mask[y] = 1;
        bool ok = sw > 0;
        double q0 = qpc_ms(), q1 = q0, q2 = q0;
        if (ok) {
            RECT r = { x * cw, ytop * chh, (x + sw) * cw, (ybot + 1) * chh };
            SetLastError(0);
            ScrollWindowEx(hwnd, 0, -dy * chh, &r, &r, NULL, NULL, 0);
            if (GetLastError() != 0) { ok = false; memset(mask + ytop, 1, (size_t)(ybot - ytop + 1)); }
        }
        if (!ok) memset(mask + ytop, 1, (size_t)(ybot - ytop + 1));   /* сдвиг не вышел - честно перерисовать ленту */
        q1 = qpc_ms();
        HDC dc = GetDC(hwnd);                    /* один DC на заливку полосы прокрутки и докраску строк */
        if (dc && bc >= x && bc < x + w) {       /* полоса прокрутки: фон клеток кадра (ползунок переехал) */
            for (int y = ytop; y <= ybot; ) {
                u32 rgb = cell_bg(bc, y);
                int e = y + 1;
                while (e <= ybot && cell_bg(bc, e) == rgb) e++;
                RECT br = { bc * cw, y * chh, (bc + 1) * cw, e * chh };
                fill(dc, &br, rgb);
                y = e;
            }
        }
        q2 = qpc_ms();
        double q3 = q2;
        int ex = 0;
        if (GetUpdateRect(hwnd, NULL, FALSE)) {  /* обычно пусто: на кадре листания все invalidate подавлены */
            ex = mark_update_rows(mask, G.rows); /* обновившиеся слоты попали в invalidate — их строки тоже */
            q3 = qpc_ms();
        }
        ValidateRect(hwnd, NULL);                /* всё учтено маской: чужой области обновления не оставляем */
        for (int y = 0; y < G.rows; y++) G.dirty[y] = 0;
        if (dc) { paint_rows(dc, mask, G.rows, &cl); ReleaseDC(hwnd, dc); }
        s_sc.on = false;
        double q4 = qpc_ms();
        {   static int pf = -1; static double qs, qf, qv, qp, ql; static int qn, qe;
            static char mb[256];
            if (pf < 0) pf = getenv("ASTRA_PERF") != NULL;
            if (pf) {
                int mo = 0;
                mb[0] = 0;
                for (int y = 0; y < G.rows && mo < (int)sizeof mb - 24; ) {
                    if (!mask[y]) { y++; continue; }
                    int e = y;
                    while (e < G.rows && mask[e]) e++;
                    mo += snprintf(mb + mo, sizeof mb - mo, "%d-%d ", y, e - 1);
                    y = e;
                }
                qs += q1 - q0; qf += q2 - q1; qv += q3 - q2; qp += q4 - q3; qn++; qe += ex;
                if (!ql) ql = qpc_ms();
                else if (qpc_ms() - ql >= 800) {
                    win_log("scrflush: n=%d sw=%.2f fill=%.2f val=%.2f paint=%.2f ex=%.1f mask=%s", qn,
                            qs / qn, qf / qn, qv / qn, qp / qn, (double)qe / qn, mb);
                    ql = qpc_ms(); qs = qf = qv = qp = 0; qn = qe = 0;
                }
            }
        }
        return;
    }
    s_sc.on = false;
    for (int y = 0; y < G.rows; ) {
        if (!G.dirty[y]) { y++; continue; }
        int y0 = y;
        while (y < G.rows && G.dirty[y]) G.dirty[y++] = 0;
        if (hidden) continue;                    /* снимок: рисуется целиком в gb_snapshot */
        RECT r = { 0, y0 * chh, G.cols * cw, y * chh };
        /* Остаток окна вне сетки (доли клетки) не входит в прямоугольник строк. Тянем строку
         * до края клиента, чтобы он перерисовался тем же кадром: справа — всегда, снизу —
         * у последней строки (от её цвета зависит полоса под ней). */
        if (cl.right > r.right) r.right = cl.right;
        if (y == G.rows && cl.bottom > r.bottom) r.bottom = cl.bottom;
        InvalidateRect(hwnd, &r, FALSE);
        any = true;
    }
    /* UpdateWindow скрытому окну (старт в трей: автозапуск, --minimized) нельзя: BeginPaint
     * обрезается пустой видимой областью - кадр рисуется в никуда, а область обновления стирается;
     * показанное позже окно навсегда белое (WM_PAINT не приходит - нечего перерисовывать).
     * Пока окно скрыто, область обновления копим: первый показ сам вызовет полную перерисовку. */
    if (any && IsWindowVisible(hwnd)) UpdateWindow(hwnd);   /* кадр сразу, но только у видимого окна */
}

/* Окно активно: отметки о прочтении уходят только тогда (без окна — консоль — считаем активным). */
bool win_focused(void) { return !hwnd || hidden || GetForegroundWindow() == hwnd; }

/* Один экземпляр на пользователя Windows: именованный мьютекс сеанса (без файлов). Уже запущен —
 * поднять его окно и выйти. Описатель держится до выхода процесса (система закроет сама). */
/* SECURITY Н3: имя мьютекса — с SID пользователя (другой пользователь того же сеанса не займёт имя);
 * окно поднимается, только если оно принадлежит процессу с тем же exe, что и наш. */
static bool same_exe(HWND w) {
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    if (!pid) return false;
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return false;
    WCHAR a[MAX_PATH], b[MAX_PATH];
    DWORD an = MAX_PATH;
    bool ok = QueryFullProcessImageNameW(p, 0, a, &an) && GetModuleFileNameW(NULL, b, MAX_PATH) && !_wcsicmp(a, b);
    CloseHandle(p);
    return ok;
}
#ifdef ASTRA_VIDEO
#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif
static bool cap_excl;                           /* скрывать окна из захвата экрана */
static bool cap_aff;                            /* affinity реально ставился окну в этом запуске */
static bool cap_apply(HWND w) {
    if (!w) return true;
    if (!cap_excl) {
        if (!cap_aff) return true;              /* фантомное окно при загрузке ПК: скрытому окну, которому
                                                   нечего сбрасывать, вызов SetWindowDisplayAffinity не нужен вовсе */
        cap_aff = false;
        return SetWindowDisplayAffinity(w, WDA_NONE) != 0;
    }
    bool ok = SetWindowDisplayAffinity(w, WDA_EXCLUDEFROMCAPTURE) || SetWindowDisplayAffinity(w, WDA_MONITOR);
    if (ok) cap_aff = true;
    return ok;
}
bool term_capture_exclude(bool on) { cap_excl = on; return cap_apply(hwnd); }
void capture_exclude_window(void *w) { if (cap_excl) cap_apply((HWND)w); }
#endif
static HANDLE g_single;                         /* мьютекс единственного экземпляра (держим до выхода) */
void single_instance_release(void) { if (g_single) { CloseHandle(g_single); g_single = NULL; } }
bool single_instance(void) {
    WCHAR name[160] = L"Local\\astra-ds-single-instance";
    HANDLE tok = NULL;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
        BYTE buf[128];
        DWORD n = 0;
        LPWSTR sid = NULL;
        if (GetTokenInformation(tok, TokenUser, buf, sizeof buf, &n) && ConvertSidToStringSidW(((TOKEN_USER *)buf)->User.Sid, &sid)) {
            _snwprintf(name, sizeof name / sizeof *name - 1, L"Local\\astra-ds-single-%ls", sid);
            LocalFree(sid);
        }
        CloseHandle(tok);
    }
    /* ревью 8 М4: запущен старый mincord.exe — тоже «уже запущен» (мьютекс прежнего имени только открываем) */
    WCHAR oldn[160];
    _snwprintf(oldn, sizeof oldn / sizeof *oldn - 1, L"%ls", name);
    oldn[sizeof oldn / sizeof *oldn - 1] = 0;
    WCHAR *pfx = wcsstr(oldn, L"astra-ds-single");
    if (pfx) {
        WCHAR rest[140];
        _snwprintf(rest, 139, L"%ls", pfx + 15);
        rest[139] = 0;
        _snwprintf(pfx, (size_t)(oldn + 159 - pfx), L"mincord-single%ls", rest);
        HANDLE om = OpenMutexW(SYNCHRONIZE, FALSE, oldn);
        if (om) { CloseHandle(om); return false; }
    }
    HANDLE m = CreateMutexW(NULL, FALSE, name);
    if (m && GetLastError() == ERROR_ALREADY_EXISTS) {
        /* Показывать чужое окно из этого потока нельзя: владелец может ещё не качать сообщения
         * (загрузка ПК: проверка туннеля VLESS идёт до ~15 с до старта цикла) - окно станет видимым,
         * белым и с мёртвыми кнопками. Просим владельца: он покажет и отрисует окно сам, когда его
         * цикл реально работает. */
        HWND w = FindWindowW(L"Astra DS", NULL);
        if (w && same_exe(w)) {
            win_log("single_instance: SECOND, raise -> 0x%llX", (unsigned long long)(size_t)w);
            if (g_invite_url[0]) {              /* второй экземпляр открыт по ссылке-приглашению: передать её владельцу */
                COPYDATASTRUCT cd;
                cd.dwData = ASTRA_CD_INVITE;
                cd.cbData = (DWORD)strlen(g_invite_url) + 1;
                cd.lpData = g_invite_url;
                DWORD_PTR res = 0;
                if (!SendMessageTimeoutW(w, WM_COPYDATA, 0, (LPARAM)&cd, SMTO_ABORTIFHUNG, 1500, &res))
                    win_log("single_instance: WM_COPYDATA invite failed err=%lu", (unsigned long)GetLastError());
            }
            PostMessageW(w, WM_RAISE, 0, 0);
        } else win_log("single_instance: SECOND, no window yet");
        CloseHandle(m);
        return false;
    }
    if (m && !g_single) g_single = m;
    return true;
}

/* SECURITY М4: профиль WebView2 капчи (%TEMP%\mincord-wv2-*) удаляется при закрытии окна, но после паники
 * или сбоя мог остаться. При старте удаляем такие каталоги старше 10 минут (свежие — возможно, капча в
 * другом процессе, например в параллельной проверке). Каталоги — только с нашим префиксом. */
void wv2_cleanup(void) {
    WCHAR tmp[MAX_PATH], pat[MAX_PATH + 32];
    DWORD n = GetTempPathW(MAX_PATH, tmp);
    if (!n || n >= MAX_PATH - 1) return;
    /* старое имя (mincord-wv2-*) и нейтральное (wv-XXXXXXXXXXXXXXXX: ровно 16 hex — чужие каталоги не трогаем) */
    for (int pass = 0; pass < 2; pass++) {
    _snwprintf(pat, sizeof pat / sizeof *pat - 1, pass ? L"%lsastra-wv-????????????????" : L"%lsmincord-wv2-*", tmp);
    pat[sizeof pat / sizeof *pat - 1] = 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) continue;
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    ULARGE_INTEGER t0 = { .LowPart = now.dwLowDateTime, .HighPart = now.dwHighDateTime };
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) continue;
        ULARGE_INTEGER t = { .LowPart = fd.ftLastWriteTime.dwLowDateTime, .HighPart = fd.ftLastWriteTime.dwHighDateTime };
        if (t0.QuadPart < t.QuadPart || t0.QuadPart - t.QuadPart < 10ULL * 60 * 10000000ULL) continue;
        WCHAR from[MAX_PATH + 64];
        int k = _snwprintf(from, MAX_PATH + 60, L"%ls%ls", tmp, fd.cFileName);
        if (k <= 0 || k >= MAX_PATH + 60) continue;
        from[k] = 0;
        from[k + 1] = 0;                         /* SHFileOperation: список, оканчивающийся двумя нулями */
        SHFILEOPSTRUCTW op = { 0 };
        op.wFunc = FO_DELETE;
        op.pFrom = from;
        op.fFlags = FOF_NO_UI | FOF_NOERRORUI | FOF_SILENT | FOF_NOCONFIRMATION;
        if (pass) {                              /* «astra-wv-» + 16 шестнадцатеричных и внутри EBWebView — только наш профиль */
            bool hex = wcslen(fd.cFileName) == 25;
            for (int i = 9; hex && i < 25; i++) hex = iswxdigit(fd.cFileName[i]) != 0;
            if (!hex) continue;
            WCHAR eb[MAX_PATH + 80];
            _snwprintf(eb, MAX_PATH + 79, L"%ls%ls\\EBWebView", tmp, fd.cFileName);
            eb[MAX_PATH + 79] = 0;
            DWORD at = GetFileAttributesW(eb);
            if (at == INVALID_FILE_ATTRIBUTES || !(at & FILE_ATTRIBUTE_DIRECTORY)) continue;
        }
        SHFileOperationW(&op);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    }
}

/* Открыть ссылку-приглашение в системном браузере: только https://discord.gg/КОД и https://discord.com/invite/КОД,
 * КОД — [A-Za-z0-9-]{2,32}; ничего другого ShellExecute не получает. */
bool open_url_browser(const char *url) {
    static const char *const PRE[] = { "https://discord.gg/", "https://discord.com/invite/" };
    const char *code = NULL;
    for (int i = 0; i < 2; i++) if (!strncmp(url, PRE[i], strlen(PRE[i]))) code = url + strlen(PRE[i]);
    if (!code) return false;
    size_t n = strlen(code);
    if (n < 2 || n > 32) return false;
    for (size_t i = 0; i < n; i++) if (!((code[i] >= 'a' && code[i] <= 'z') || (code[i] >= 'A' && code[i] <= 'Z') || (code[i] >= '0' && code[i] <= '9') || code[i] == '-')) return false;
    WCHAR w[96];
    if (!MultiByteToWideChar(CP_UTF8, 0, url, -1, w, 96)) return false;
    return (INT_PTR)ShellExecuteW(NULL, L"open", w, NULL, NULL, SW_SHOWNORMAL) > 32;
}

/* Показать сохранённый файл в проводнике (папка открыта, файл выбран). Путь приходит только из
 * нашей же плашки «сохранено»; длиннее 900 байт не берём. */
bool open_path_location(const char *path) {
    if (!path || !path[0] || strlen(path) > 900) return false;
    WCHAR w[1024], cmd[1100];
    if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, w, 1024)) return false;
    if (swprintf(cmd, 1100, L"/select,\"%ls\"", w) < 0) return false;
    return (INT_PTR)ShellExecuteW(NULL, L"open", L"explorer.exe", cmd, NULL, SW_SHOWNORMAL) > 32;
}

void gb_bell(void) {
    if (!hwnd || hidden) return;
    if (GetForegroundWindow() != hwnd) {
        FLASHWINFO fi = { sizeof fi, hwnd, FLASHW_TRAY | FLASHW_TIMERNOFG, 0, 0 };
        FlashWindowEx(&fi);
    } else MessageBeep(MB_OK);
}

/* ---------- снимок (--shot) ---------- */
bool gb_snapshot(const char *path) {
    if (!hwnd || !G.ch) return false;
    int w = G.cols * cw, h = G.rows * chh;
    HDC sdc = GetDC(hwnd), mdc = CreateCompatibleDC(sdc);
    BITMAPINFO bi = {0};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;                  /* сверху вниз */
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    void *bits = NULL;
    HBITMAP bm = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    bool ok = false;
    if (bm) {
        HGDIOBJ o = SelectObject(mdc, bm);
        RECT all = { 0, 0, w, h };
        paint(mdc, &all);
        GdiFlush();
        SelectObject(mdc, o);
        WCHAR wp[MAX_PATH];
        FILE *f = NULL;
        if (MultiByteToWideChar(CP_UTF8, 0, path, -1, wp, MAX_PATH)) f = _wfopen(wp, L"wb");
        if (f) {
            BITMAPFILEHEADER fh = {0};
            DWORD sz = (DWORD)w * (DWORD)h * 4;
            fh.bfType = 0x4D42;
            fh.bfOffBits = sizeof fh + sizeof bi.bmiHeader;
            fh.bfSize = fh.bfOffBits + sz;
            ok = fwrite(&fh, sizeof fh, 1, f) == 1 && fwrite(&bi.bmiHeader, sizeof bi.bmiHeader, 1, f) == 1 &&
                 fwrite(bits, 1, sz, f) == sz;
            ok = fclose(f) == 0 && ok;
        }
        DeleteObject(bm);
    }
    DeleteDC(mdc);
    ReleaseDC(hwnd, sdc);
    return ok;
}

/* ---------- ввод ---------- */
static void push(Key k) { kq_push(&k); }

static void mouse(int px, int py, int button, WPARAM wp) {
    if (!G.ui) return;
    int x = px / cw, y = py / chh;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x >= G.cols) x = G.cols - 1;
    if (y >= G.rows) y = G.rows - 1;
    if ((button == 0 || button == 6) && x == last_mx && y == last_my) return;   /* наведение/протяжка — при смене клетки */
    last_mx = x;
    last_my = y;
    push((Key){ .code = K_MOUSE, .x = x, .y = y, .button = button,
                .ctrl = (wp & MK_CONTROL) != 0, .shift = (wp & MK_SHIFT) != 0, .alt = GetKeyState(VK_MENU) < 0 });
}

/* Снимок: мышь — настоящими сообщениями окна (проверяется весь путь WM_* -> K_MOUSE), остальное — в очередь. */
void gb_inject(const Key *k) {
    if (k->code != K_MOUSE || !hwnd) { kq_push(k); return; }
    int px = k->x * cw + cw / 2, py = k->y * chh + chh / 2;
    WPARAM mk = (k->ctrl ? MK_CONTROL : 0) | (k->shift ? MK_SHIFT : 0);
    switch (k->button) {
    case 1: PostMessageW(hwnd, WM_LBUTTONDOWN, mk | MK_LBUTTON, MAKELPARAM(px, py)); PostMessageW(hwnd, WM_LBUTTONUP, mk, MAKELPARAM(px, py)); break;
    case 99: PostMessageW(hwnd, WM_LBUTTONDOWN, mk | MK_LBUTTON, MAKELPARAM(px, py)); break;          /* снимок: только нажатие (протяжка) */
    case 8: case 9: PostMessageW(hwnd, WM_XBUTTONDOWN, MAKEWPARAM(mk, k->button == 8 ? XBUTTON1 : XBUTTON2), MAKELPARAM(px, py)); break;
    case 6: PostMessageW(hwnd, WM_MOUSEMOVE, mk | MK_LBUTTON, MAKELPARAM(px, py)); break;
    case 7: PostMessageW(hwnd, WM_LBUTTONUP, mk, MAKELPARAM(px, py)); break;
    case 2: PostMessageW(hwnd, WM_MBUTTONDOWN, mk | MK_MBUTTON, MAKELPARAM(px, py)); PostMessageW(hwnd, WM_MBUTTONUP, mk, MAKELPARAM(px, py)); break;
    case 3: PostMessageW(hwnd, WM_RBUTTONDOWN, mk | MK_RBUTTON, MAKELPARAM(px, py)); PostMessageW(hwnd, WM_RBUTTONUP, mk, MAKELPARAM(px, py)); break;
    case 4: case 5: {
        POINT p = { px, py };
        ClientToScreen(hwnd, &p);
        PostMessageW(hwnd, WM_MOUSEWHEEL, MAKEWPARAM(mk, k->button == 4 ? WHEEL_DELTA : -WHEEL_DELTA), MAKELPARAM(p.x, p.y));
        break;
    }
    default: PostMessageW(hwnd, WM_MOUSEMOVE, mk, MAKELPARAM(px, py)); break;
    }
}

/* OSC 52: текст UTF-8 -> CF_UNICODETEXT (переводы строк — \r\n). Промежуточная копия затирается. */
void gb_clipboard(const char *utf8, size_t n) {
    if (!hwnd || hidden || !n || n > (1u << 20)) return;   /* --shot не трогает буфер владельца */
    int wn = MultiByteToWideChar(CP_UTF8, 0, utf8, (int)n, NULL, 0);
    if (wn <= 0) return;
    WCHAR *w = malloc(((size_t)wn + 1) * sizeof *w);
    if (!w) return;
    MultiByteToWideChar(CP_UTF8, 0, utf8, (int)n, w, wn);
    size_t lf = 0;
    for (int i = 0; i < wn; i++) lf += w[i] == L'\n' && (i == 0 || w[i - 1] != L'\r');
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, ((size_t)wn + lf + 1) * sizeof(WCHAR));
    WCHAR *d = g ? GlobalLock(g) : NULL;
    if (d) {
        size_t o = 0;
        for (int i = 0; i < wn; i++) {
            if (w[i] == L'\n' && (i == 0 || w[i - 1] != L'\r')) d[o++] = L'\r';
            d[o++] = w[i];
        }
        d[o] = 0;
        GlobalUnlock(g);
        if (OpenClipboard(hwnd)) {
            EmptyClipboard();
            if (SetClipboardData(CF_UNICODETEXT, g)) g = NULL;    /* теперь им владеет система */
            /* не в журнал буфера (Win+V) и не в облачную синхронизацию (SECURITY.md М7) */
            static UINT f_hist, f_cloud;
            if (!f_hist) f_hist = RegisterClipboardFormatW(L"CanIncludeInClipboardHistory");
            if (!f_cloud) f_cloud = RegisterClipboardFormatW(L"CanUploadToCloudClipboard");
            for (int k = 0; k < 2; k++) {
                UINT f = k ? f_cloud : f_hist;
                HGLOBAL z = f ? GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD)) : NULL;
                DWORD *zp = z ? GlobalLock(z) : NULL;
                if (zp) { *zp = 0; GlobalUnlock(z); if (!SetClipboardData(f, z)) GlobalFree(z); }
                else if (z) GlobalFree(z);
            }
            CloseClipboard();
        }
    }
    if (g) GlobalFree(g);
    SecureZeroMemory(w, ((size_t)wn + 1) * sizeof *w);
    free(w);
}

static void paste_clipboard(void) {
    if (!OpenClipboard(hwnd)) return;
    HANDLE h = GetClipboardData(CF_UNICODETEXT);
    if (h) {
        const WCHAR *s = GlobalLock(h);
        if (s) { kq_paste_utf16((const uint16_t *)s, GlobalSize(h) / sizeof(WCHAR)); GlobalUnlock(h); }
    }
    CloseClipboard();
}

/* Ctrl+клавиша -> Key интерфейса (чистая функция, проверяется selftest): Ctrl+буква — по виртуальной клавише
 * (в любой раскладке); №15 масштаб — Ctrl+= / Ctrl+- / Ctrl+0 и на цифровом блоке (WM_CHAR с Ctrl не приходит).
 * Ctrl+Alt — это AltGr: символ придёт в WM_CHAR. */
bool gb_vk_key(unsigned vk, bool ctrl, bool alt, Key *out) {
    if (!ctrl || alt) return false;
    uint32_t ch = 0;
    if (vk >= 'A' && vk <= 'Z') ch = (uint32_t)(vk - 'A' + 'a');
    else if (vk == VK_OEM_PLUS || vk == VK_ADD) ch = '=';
    else if (vk == VK_OEM_MINUS || vk == VK_SUBTRACT) ch = '-';
    else if (vk == '0' || vk == VK_NUMPAD0) ch = '0';
    if (!ch) return false;
    *out = (Key){ .code = K_CHAR, .ch = ch, .ctrl = true };
    return true;
}
static void on_key(WORD vk) {
    bool ctrl = GetKeyState(VK_CONTROL) < 0, alt = GetKeyState(VK_MENU) < 0, shift = GetKeyState(VK_SHIFT) < 0;
    int code = plat_win_map_vk(vk);
    if (code == K_ENTER) push(shift ? (Key){ .code = K_CHAR, .ch = '\n' } : (Key){ .code = K_ENTER, .ctrl = ctrl, .alt = alt });
    else if (code == K_TAB && shift) push((Key){ .code = K_BTAB });
    else if (code == K_INS && shift && !ctrl) paste_clipboard();
    else if (code != K_NONE) push((Key){ .code = code, .ctrl = ctrl, .alt = alt, .shift = shift });
    else if (ctrl && !alt && vk == 'V') paste_clipboard();
    /* Ctrl+буква (по виртуальной клавише — работает в любой раскладке); Ctrl+Alt — это AltGr: символ придёт в WM_CHAR */
    else { Key k; if (gb_vk_key(vk, ctrl, alt, &k)) push(k); }
}

static void on_char(WCHAR wc, bool alt) {
    uint32_t cp = wc;
    if (wc >= 0xD800 && wc <= 0xDBFF) { hi_sur = wc; return; }
    if (wc >= 0xDC00 && wc <= 0xDFFF) {
        if (!hi_sur) return;
        cp = 0x10000 + (((uint32_t)hi_sur - 0xD800) << 10) + (wc - 0xDC00u);
    }
    hi_sur = 0;
    if (cp < 0x20 || cp == 0x7F) return;         /* Enter, Tab, Backspace, Ctrl+буква — уже из WM_KEYDOWN */
    push((Key){ .code = K_CHAR, .ch = cp, .alt = alt });
}

static void on_size(void) {
    RECT c;
    GetClientRect(hwnd, &c);
    if (c.right <= 0 || c.bottom <= 0) return;   /* свёрнуто */
    int cols = c.right / cw, rows = c.bottom / chh;
    if (cols < 1) cols = 1;
    if (rows < 1) rows = 1;
    if (cols != G.cols || rows != G.rows) {
        grid_resize(cols, rows);
        if (G.ui) push((Key){ .code = K_RESIZE });
    }
    InvalidateRect(hwnd, NULL, FALSE);
}

static void gb_unpark(HWND h);                  /* определение ниже, перед gb_open (фантом при загрузке ПК) */

static LRESULT CALLBACK wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_SHOWWINDOW) {
#ifdef ASTRA_VIDEO
        win_log("WM_SHOWWINDOW wp=%d lp=%d video_shown=%d", (int)wp, (int)lp, gb_video_shown() ? 1 : 0);
#else
        win_log("WM_SHOWWINDOW wp=%d lp=%d", (int)wp, (int)lp);
#endif
        if (wp) {
            if (!s_diag_vis) gb_unpark(h);     /* первый показ спаркованного окна: вернуть в рабочую область */
            ui_dirty();                        /* показ: полный кадр (анимации стояли, пока окно было скрыто) */
            InvalidateRect(h, NULL, FALSE);
        }
    }
    if (msg == WM_COPYDATA) {                  /* второй экземпляр передал ссылку-приглашение Discord */
        const COPYDATASTRUCT *cd = (const COPYDATASTRUCT *)(uintptr_t)lp;
        if (cd && cd->dwData == ASTRA_CD_INVITE && cd->lpData && cd->cbData > 1 && cd->cbData <= sizeof g_invite_url) {
            char u[sizeof g_invite_url];
            memcpy(u, cd->lpData, cd->cbData);
            u[sizeof u - 1] = 0;
            win_log("WM_COPYDATA: invite link");
            ui_invite_request(u);
            if (!IsWindowVisible(h) || IsIconic(h)) { ShowWindow(h, SW_RESTORE); SetForegroundWindow(h); }
            InvalidateRect(h, NULL, FALSE);
            return TRUE;
        }
        return FALSE;
    }
    if (msg == WM_RAISE) {                     /* второй экземпляр: показать окно (его цикл мог ещё не работать) */
        win_log("WM_RAISE: show");
        if (!IsWindowVisible(h) || IsIconic(h)) { ShowWindow(h, SW_RESTORE); SetForegroundWindow(h); }
        else SetForegroundWindow(h);
        InvalidateRect(h, NULL, FALSE);        /* молот: после показа клиент рисуется целиком */
        UpdateWindow(h);
        return 0;
    }
    if (g_msg_taskbar && msg == g_msg_taskbar) {   /* панель задач создана (загрузка ПК) или Explorer перезапустился */
        win_log("TaskbarCreated");
        tray_del();                                /* tray_added устарел — сбросить и попытаться заново */
        if (!hidden && (O.tray || app_start_hidden())) tray_add();
        return 0;
    }
    switch (msg) {
    case WM_PAINT: {
#ifdef ASTRA_DIAG
        static int npaint;
        npaint++;
        if (npaint <= 15 || npaint % 500 == 0)
            win_log("WM_PAINT #%d grid=%d vis=%d", npaint, G.ch != 0, IsWindowVisible(h) ? 1 : 0);
#endif
        PAINTSTRUCT ps;
        static int pf4 = -1;
        if (pf4 < 0) pf4 = getenv("ASTRA_PERF") != NULL;
        double w0 = pf4 ? qpc_ms() : 0;
        HDC dc = BeginPaint(h, &ps);
        double w1 = pf4 ? qpc_ms() : 0;
#ifdef ASTRA_DIAG
        long long t0 = (long long)GetTickCount64();
#endif
        if (G.ch) paint(dc, &ps.rcPaint);
        double w2 = pf4 ? qpc_ms() : 0;
        EndPaint(h, &ps);
        double w3 = pf4 ? qpc_ms() : 0;
        if (pf4)
            win_log("paint4: begin=%.2f paint=%.2f end=%.2f rc=%ld,%ld %ldx%ld",
                    w1 - w0, w2 - w1, w3 - w2, ps.rcPaint.left, ps.rcPaint.top,
                    ps.rcPaint.right - ps.rcPaint.left, ps.rcPaint.bottom - ps.rcPaint.top);
#ifdef ASTRA_DIAG
        {   /* диагностика: сколько и почём стоит отрисовка окна (видно рядом с render rate) */
            static long long win_t, win_sum;
            static int win_n, slow_n;
            long long dt = (long long)GetTickCount64() - t0;
            if (dt >= 8 && slow_n < 200) {   /* диагностика: что именно дорого рисуется */
                slow_n++;
                win_log("paint slow: rc=%ld,%ld %ldx%ld dt=%lldms lay=%d", ps.rcPaint.left, ps.rcPaint.top,
                        ps.rcPaint.right - ps.rcPaint.left, ps.rcPaint.bottom - ps.rcPaint.top, dt, G.nlay);
            }
            win_n++;
            win_sum += dt;
            long long now = (long long)GetTickCount64();
            if (now - win_t >= 1000) {
                win_log("paint rate: n=%d avg=%lldms busy=%lldms/s bmp=%lld glyph=%lld", win_n, win_n ? win_sum / win_n : 0, win_sum, s_lay_bmp, s_lay_glyph);
                win_t = now;
                win_n = 0;
                win_sum = 0;
                s_lay_bmp = s_lay_glyph = 0;
            }
        }
#endif
        return 0;
    }
    case WM_ERASEBKGND: return 1;               /* фон рисует WM_PAINT вместе с текстом: без мерцания */
    case WM_SIZE:
        if (wp == SIZE_MINIMIZED) {
            /* кнопка «свернуть»: в трей (настройка) или обычно — на панель задач; в обоих случаях
             * тяжёлые буферы (GIF/стикеры/картинки/слои) освобождаем сразу, не дожидаясь ui_tick. */
            if (app_min_to_tray() && !hidden) {
                tray_add();
                if (tray_added) { ShowWindow(h, SW_HIDE); ui_mem_release(); return 0; }
            }
            if (!hidden) ui_mem_release();
            return 0;
        }
        if (!hidden) { on_size(); ui_dirty(); }
        return 0;
    case WM_DROPFILES: {                        /* перетащили файл в окно: первый — в отправку файла */
        HDROP hd = (HDROP)wp;
        WCHAR wp2[1024];
        UINT need = DragQueryFileW(hd, 0, NULL, 0);   /* D-1: длинный путь не обрезаем — отказ */
        if (need > 0 && need < 1023 && DragQueryFileW(hd, 0, wp2, 1024) == need) {
            char p8[3072];
            if (WideCharToMultiByte(CP_UTF8, 0, wp2, -1, p8, sizeof p8, NULL, NULL) > 0) {
                if (!text_unsafe(p8) && g_ui_drop) g_ui_drop(p8);   /* D-4: управляющие/BiDi в пути — отказ */
                SecureZeroMemory(p8, sizeof p8);
            }
            SecureZeroMemory(wp2, sizeof wp2);
        }
        DragFinish(hd);
        return 0;
    }
    case WM_TRAY: {                            /* щелчок по значку или по уведомлению — окно на экран */
        int m = LOWORD(lp);
        if (m == WM_RBUTTONUP) tray_menu(h);   /* правая кнопка — меню: открыть / выход */
        else if (m == WM_LBUTTONUP || m == NIN_BALLOONUSERCLICK) tray_show(h);
        return 0;
    }
    case WM_HOTKEY:                            /* глобальные клавиши: 1 — показать/спрятать (HK_GSHOW), 2 — микрофон (HK_MIC с Ctrl/Alt) */
        if (wp == 1) {
            if (IsWindowVisible(h) && !IsIconic(h)) { tray_add(); if (tray_added) { ShowWindow(h, SW_HIDE); ui_mem_release(); } }
            else tray_show(h);
        } else if (wp == 2) {
            voice_toggle_mute();               /* работает и без фокуса окна: игра или другая программа */
            voice_mic_mark();                  /* клавиша глобальная: опрос (50 мс) не должен тогглить второй раз */
        }
        return 0;
    case WM_TIMER:                             /* фоновый тоггл микрофона (voice.c voice_mic_poll): окно может быть скрыто */
        if (wp == 1) { voice_mic_poll(); return 0; }
        break;
    case WM_GETMINMAXINFO: {
        RECT r = { 0, 0, 50 * cw, 12 * chh };    /* меньше 50x12 интерфейс не помещается */
        AdjustWindowRectExForDpi(&r, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi);
        MINMAXINFO *mi = (MINMAXINFO *)lp;
        mi->ptMinTrackSize.x = r.right - r.left;
        mi->ptMinTrackSize.y = r.bottom - r.top;
        return 0;
    }
    case WM_DPICHANGED: {
        dpi = HIWORD(wp);
        fonts_make();
        const RECT *s = (const RECT *)lp;
        SetWindowPos(h, NULL, s->left, s->top, s->right - s->left, s->bottom - s->top, SWP_NOZORDER | SWP_NOACTIVATE);
        on_size();
        return 0;
    }
    case WM_SETTINGCHANGE:
        if (lp && !wcscmp((const WCHAR *)lp, L"ImmersiveColorSet")) { theme_load(); InvalidateRect(h, NULL, FALSE); }
        return 0;
    case WM_KEYDOWN: last_vk = (int)wp; on_key((WORD)wp); return 0;
    case WM_XBUTTONDOWN:                        /* боковые кнопки мыши: K_MOUSE button 8 / 9 (№141) */
        last_vk = GET_XBUTTON_WPARAM(wp) == XBUTTON1 ? VK_XBUTTON1 : VK_XBUTTON2;
        last_mx = -1;
        mouse(GET_X_LPARAM(lp), GET_Y_LPARAM(lp), GET_XBUTTON_WPARAM(wp) == XBUTTON1 ? 8 : 9, GET_KEYSTATE_WPARAM(wp));
        return TRUE;
    case WM_SYSKEYDOWN:
        last_vk = (int)wp;
        if (wp == VK_F4) break;                  /* Alt+F4 — закрыть, как обычно */
        on_key((WORD)wp);
        return 0;                                /* без меню окна по Alt/F10 */
    case WM_SYSKEYUP: if (wp == VK_F4) break; return 0;
    case WM_CHAR: on_char((WCHAR)wp, false); return 0;
    case WM_SYSCHAR: on_char((WCHAR)wp, true); return 0;     /* Alt+буква (Alt+V) — без писка */
    /* №38 выделение: левая зажата — движение приходит как button 6, отпускание — button 7 */
    case WM_LBUTTONDOWN: if (!hidden) SetCapture(h); drag_on = true; mouse(GET_X_LPARAM(lp), GET_Y_LPARAM(lp), 1, wp); return 0;
    case WM_CAPTURECHANGED:                     /* ревью 12 М3: захват отобрали (Alt+Tab и т. п.) — отпускание */
        if ((HWND)lp != h && last_mx >= 0 && G.ui && (GetKeyState(VK_LBUTTON) < 0 || drag_on)) {
            drag_on = false;
            push((Key){ .code = K_MOUSE, .x = last_mx, .y = last_my, .button = 7 });
        }
        return 0;
    case WM_LBUTTONUP:
        drag_on = false;
        if (GetCapture() == h) ReleaseCapture();
        last_mx = -1;                           /* отпускание — всегда событие */
        mouse(GET_X_LPARAM(lp), GET_Y_LPARAM(lp), 7, wp);
        return 0;
    case WM_MBUTTONDOWN: mouse(GET_X_LPARAM(lp), GET_Y_LPARAM(lp), 2, wp); return 0;
    case WM_RBUTTONDOWN: mouse(GET_X_LPARAM(lp), GET_Y_LPARAM(lp), 3, wp); return 0;
    case WM_MOUSEMOVE: mouse(GET_X_LPARAM(lp), GET_Y_LPARAM(lp), (wp & MK_LBUTTON) ? 6 : 0, wp); return 0;
    case WM_MOUSEWHEEL: {
        POINT p = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ScreenToClient(h, &p);
        wheel_acc += GET_WHEEL_DELTA_WPARAM(wp);
        for (; wheel_acc >= WHEEL_DELTA; wheel_acc -= WHEEL_DELTA) mouse(p.x, p.y, 4, GET_KEYSTATE_WPARAM(wp));
        for (; wheel_acc <= -WHEEL_DELTA; wheel_acc += WHEEL_DELTA) mouse(p.x, p.y, 5, GET_KEYSTATE_WPARAM(wp));
        return 0;
    }
    case WM_ACTIVATE:
        if (LOWORD(wp) != WA_INACTIVE) {       /* окно снова в фокусе: догнать кадры, снять паузу Lottie */
            win_log("WM_ACTIVATE: resume");
            ui_dirty();
            InvalidateRect(h, NULL, FALSE);
        }
        return 0;
    case WM_CLOSE:
        /* Крестик: настройка «в трей» — спрятать окно и остаться работать (значок в трее остаётся);
         * иначе — выход, как Ctrl+Q: интерфейс завершится сам и вернёт всё на место. */
        if (O.tray && prefs()->close_tray) {
            tray_add();
            if (tray_added) { ShowWindow(h, SW_HIDE); ui_mem_release(); return 0; }
        }
        tray_del();
        G.closed = true;
        ShowWindow(h, SW_HIDE);
        push((Key){ .code = K_CHAR, .ch = 'q', .ctrl = true });
        return 0;
    default: break;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* Фантомное окно при загрузке ПК: окно, рождённое скрытым (автозапуск в трей), получало позицию
 * в центре экрана, оставаясь невидимым, - и DWM в первые секунды после входа композитит его
 * непокрашенную (белую) поверхность с рамкой: на экране висит «окно Astra DS» с белым клиентом.
 * Фикс: такое окно паркуется off-screen (как минимизированные окна, -32000,-32000), а на первый
 * показ WM_SHOWWINDOW возвращает его в центр рабочей области. */
static bool parked;                             /* окно спарковано off-screen до первого показа */
static void gb_place(HWND h, bool park);
static void gb_unpark(HWND h);
static void gb_place(HWND h, bool park) {
    RECT r = { 0, 0, COLS0 * cw, ROWS0 * chh };  /* начальный размер — COLS0 x ROWS0 клеток */
    AdjustWindowRectExForDpi(&r, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi);
    int w = r.right - r.left, hh = r.bottom - r.top;
    if (park) {
        parked = true;
        win_log("gb_open: park off-screen");
        SetWindowPos(h, NULL, -32000, -32000, w, hh, SWP_NOZORDER | SWP_NOACTIVATE);
        return;
    }
    MONITORINFO mi = { sizeof mi };
    if (GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi)) {
        int mw = mi.rcWork.right - mi.rcWork.left, mh = mi.rcWork.bottom - mi.rcWork.top;
        if (w > mw) w = mw;
        if (hh > mh) hh = mh;
        SetWindowPos(h, NULL, mi.rcWork.left + (mw - w) / 2, mi.rcWork.top + (mh - hh) / 2, w, hh, SWP_NOZORDER | SWP_NOACTIVATE);
    } else SetWindowPos(h, NULL, 0, 0, w, hh, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
}
static void gb_unpark(HWND h) {
    if (!parked) return;
    parked = false;
    win_log("unpark: place to work area");
    gb_place(h, false);
}

bool gb_open(bool hide) {
    if (hwnd) return true;
    hidden = hide;
#ifdef ASTRA_DIAG
    s_diag_vis = getenv("ASTRA_DIAG_VIS") != NULL;   /* A/B: видимое окно за экраном, без активации */
#endif
    win_log("gb_open: hide=%d", hide);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    HINSTANCE hi = GetModuleHandleW(NULL);
    WNDCLASSEXW wc = { sizeof wc };
    wc.lpfnWndProc = wndproc;
    wc.hInstance = hi;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.lpszClassName = L"Astra DS";
    /* значок Astra DS из ресурса 1 (src/astra.rc): большой — системного размера, маленький — для заголовка */
    wc.hIcon = (HICON)LoadImageW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(1), IMAGE_ICON,
                                 GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR);
    wc.hIconSm = (HICON)LoadImageW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(1), IMAGE_ICON,
                                   GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR);
    if (!RegisterClassExW(&wc)) return false;
    theme_load();
    if (hidden) {
        /* снимок: окно никогда не показывается, не активируется и не попадает в панель задач */
        hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"Astra DS", L"Astra DS", WS_POPUP,
                               -32000, -32000, 100, 100, NULL, NULL, hi, NULL);
        if (!hwnd) return false;
#ifdef ASTRA_VIDEO
        if (cap_excl) cap_apply(hwnd);
#endif
        dpi = 96;                                /* снимки одинаковы на любом мониторе */
        fonts_make();
        grid_resize(COLS0, ROWS0);
        return true;
    }
    hwnd = CreateWindowExW(0, L"Astra DS", L"Astra DS", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                           CW_USEDEFAULT, CW_USEDEFAULT, NULL, NULL, hi, NULL);
    if (!hwnd) return false;
#ifdef ASTRA_VIDEO
    if (cap_excl) cap_apply(hwnd);
#endif
    dpi = GetDpiForWindow(hwnd);
    if (!dpi) dpi = 96;
    DragAcceptFiles(hwnd, TRUE);                /* перетаскивание файла в окно */
    theme_load();
    fonts_make();
    /* начальный размер — COLS0 x ROWS0 клеток; рождённое скрытым окно паркуется off-screen
     * (фантомное окно при загрузке ПК), обычное — в центр рабочей области монитора */
    int ash = app_start_hidden();
    win_log("gb_open: app_start_hidden=%d", ash);
    gb_place(hwnd, ash != 0);
    on_size();
    if (!G.ch) grid_resize(COLS0, ROWS0);
    if (ash) {                                 /* автозапуск Windows или --minimized: сразу свёрнуто в трей */
        g_msg_taskbar = RegisterWindowMessageW(L"TaskbarCreated");
        if (s_diag_vis) {
            win_log("show: diag VIS off-screen (noactivate)");
            ShowWindow(hwnd, SW_SHOWNOACTIVATE);   /* видимо системе/Windows, но не в фокусе и за экраном */
        } else {
        tray_add();
        if (tray_added) {
            win_log("show: gb_open tray-hide");
            ShowWindow(hwnd, SW_HIDE);
        } else {
            /* трей ещё не готов (окно рождается раньше панели задач при загрузке ПК): окно НЕ показывать —
             * оно и так невидимо; значок долбится из gb_pump, панель задач пришлёт TaskbarCreated;
             * если и за дедлайн не вышел — показать окно (не терять приложение без значка). При
             * автозапуске панель задач и сеть могут вставать минуту-другую — даём 3 минуты. */
            tray_deadline = GetTickCount() + (O.autostarted ? 180000 : 30000);
            tray_retry = GetTickCount();
        }
        }
    } else {
        g_msg_taskbar = RegisterWindowMessageW(L"TaskbarCreated");
        win_log("show: gb_open VISIBLE (not start-hidden)");
        ShowWindow(hwnd, SW_SHOWNORMAL);
        InvalidateRect(hwnd, NULL, FALSE);         /* молот: первый показ рисует клиента целиком */
        UpdateWindow(hwnd);
    }
    hotkey_apply();                            /* глобальные клавиши «показать/спрятать» и микрофон (HK_GSHOW, HK_MIC) */
    g_hk_change_hook = hotkey_apply;           /* переназначили в настройках — переегистрировать */
    SetTimer(hwnd, 1, 50, NULL);               /* фоновый тоггл микрофона (voice_mic_poll): Pause/Scroll/мышь
                                                * ловятся и когда окно не в фокусе или спрятано в трей */
    atexit(gui_atexit);
    return true;
}

void gb_pump(int timeout_ms) {
    if (tray_deadline && hwnd && !tray_added) {
        DWORD now = GetTickCount();
        if ((int)(now - tray_retry) >= 0) {        /* значок отсутствует: попытка раз в 2 с, панель ещё не готова */
            tray_retry = now + 2000;
            tray_add();
            if (tray_added) tray_deadline = 0;     /* значок дожил — окно остаётся скрытым в трее */
        }
        if (tray_deadline && (int)(now - tray_deadline) >= 0) {
            tray_deadline = 0;
            if (!IsWindowVisible(hwnd)) {          /* за 3 мин трея так и нет — показать окно, не терять приложение */
                win_log("show: tray deadline");
                ShowWindow(hwnd, SW_SHOWNORMAL);
                InvalidateRect(hwnd, NULL, FALSE); /* молот: полный клиент, даже если регион обновления пуст */
                UpdateWindow(hwnd);
            }
        }
    }
    if (timeout_ms != 0)
        MsgWaitForMultipleObjectsEx(0, NULL, timeout_ms < 0 ? INFINITE : (DWORD)timeout_ms, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    MSG m;
    while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
}

int gb_waitables(Waitable *out, int max) {
    if (max < 1) return 0;
    /* остаток очереди (длинная вставка) — разбудить ожидание сразу */
    if (kq_pending()) PostMessageW(hwnd, WM_NULL, 0, 0);
    out[0] = (Waitable){ 0, W_WINMSG };
    return 1;
}
#endif
