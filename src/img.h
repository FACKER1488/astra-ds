/* img.c — аватарки и картинки Discord как цветной ASCII в сетке символов.
 *
 * Поток: CDN Discord (только https://cdn.discordapp.com и https://media.discordapp.net, тот же маршрут,
 * что и весь трафик, — напрямую или через VLESS) -> JPEG не меньше 128 px (аватар/значок size=128..512,
 * превью — меньшая сторона 256, не больше исходника) -> libjpeg-turbo с DCT-масштабированием до 2x4
 * пикселя на клетку, построчно, в RGB -> клетки {символ, цвет символа, цвет фона}: символ подбирается по
 * закраске шрифта, цвета — так, чтобы смесь повторяла картинку. Картинки не хранятся: скачанные байты и
 * пиксели затираются сразу после перекодировки, готовые клетки живут, только пока картинка на экране
 * (жёсткий предел 512 КБ на кадр); на диск — никогда. Не больше одной загрузки одновременно; загрузка
 * начинается, если картинка видна не меньше 150 мс (прокрутка не долбит CDN). */
#ifndef IMG_H
#define IMG_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "plat.h"

/* ch — 0x20..0x7E; после круглой маски ещё и 0 — «прозрачная клетка: не рисовать, оставить фон колонки» */
typedef struct { char ch; uint8_t fg[3], bg[3]; } ImgCell;

#define IMG_MAX_W 256                           /* наибольшая картинка в клетках (просмотр 192x48) */
#define IMG_MAX_H 128                           /* мелкая сетка: гифка 22 строки рисуется в 4x (88), а не 2x */
#define IMG_ANIM_MAX_PX (256 << 10)             /* предел площади кадра анимации (img_anim_bgra), пикселей */

/* Включить модуль (main.c: выключен при --no-images и в --cli). Выключенный модуль ничего не
 * скачивает и не держит, все запросы возвращают false. */
void img_enable(bool on);

/* Пиксельный режим (ui.c включает для картинок слоёв мелкой сетки окна, на кадр): клетка —
 * сплошной цвет (символ-пробел, fg = bg = средний цвет), буквы не подбираются — картинка выглядит
 * как настоящая. Выключен — цветной ASCII (терминал, большие окна просмотра). */
void img_pixels(bool on);
bool img_pixels_on(void);                       /* текущий режим (чтобы временно включить и вернуть) */
/* Начало кадра отрисовки (ui.c, ОБЯЗАТЕЛЬНО в каждом кадре, до запросов картинок): всё, что не
 * запрашивали в прошлом кадре, ушло с экрана — клетки затираются и освобождаются, загрузка
 * прерывается. Вернулось на экран — будет скачано и перекодировано заново. */
void img_frame(void);

/* Листание ленты (ui.c: колесо, PgUp/PgDn): пока пользователь листает, НОВЫЕ загрузки картинок
 * не начинаются — иначе каждая прокрутка тянет и раскадровывает новую пачку, CPU занят
 * листанием, а на экране всё равно мелькание. Через ms после последнего щелчка загрузки
 * продолжаются, и ui перерисовывается (img_service сам зовёт ui_dirty). */
void img_scroll_hold(int ms);

/* Аватар w x h клеток (для квадрата w = 2*h; мелкая сетка — 12x6, 16x8). avatar_hash — поле avatar пользователя ("a_" + 32 hex
 * или 32 hex); NULL/"" — стандартный аватар Discord (рисуется на месте, без сети).
 * true — out[w*h] заполнен; false — ещё не готов (поставлен в очередь) или не получился: рисуйте
 * инициалы. Готовность сообщается через ui_dirty(). out каждый раз копируется заново (w*h*7 байт). */
bool img_avatar(uint64_t user_id, const char *avatar_hash, int w, int h, ImgCell *out);

/* Значок сервера (Guild.icon, тот же формат хэша): cdn.discordapp.com/icons/{id}/{hash}.jpg, тот же
 * порядок «только видимое». Мелкая сетка — 18x9, 24x12. NULL/"" — значка нет: false (рисуйте сокращение названия, как Discord). */
bool img_icon(uint64_t guild_id, const char *icon_hash, int w, int h, ImgCell *out);

/* Круглая маска (как кружки Discord): эллипс, вписанный в w x h клеток с учётом того, что клетка
 * вдвое выше ширины (w = 2h — круг: 2x1 ... 48x24). Клетки вне круга -> ch = 0 (прозрачные, fg = bg =
 * colbg); граничные -> символ дуги . , ' ` " _ - ( ) / \ | [ ] < > ^ ~ : ; — один из двух цветов
 * клетки ровно colbg (фон колонки, RGB; NULL — чёрный), другой — картинка, подобраны по доле площади
 * (тонкая дуга без ступенек); внутренние — без изменений. */
void img_round(ImgCell *c, int w, int h, const uint8_t colbg[3]);
bool img_avatar_round(uint64_t user_id, const char *avatar_hash, int w, int h, const uint8_t colbg[3], ImgCell *out);
bool img_icon_round(uint64_t guild_id, const char *icon_hash, int w, int h, const uint8_t colbg[3], ImgCell *out);

/* Превью вложения. url — url или proxy_url вложения (https://cdn.discordapp.com/attachments/... или
 * https://media.discordapp.net/attachments/...; подписи ex/is/hm сохраняются, остальное
 * отбрасывается). src_w/src_h — width/height вложения из сообщения (0 — неизвестно). Картинка
 * вписывается в maxw x maxh клеток с сохранением пропорций (превью до 128x32, просмотр 192x48);
 * out — буфер на maxw*maxh клеток.
 * true — готово, *outw x *outh клеток (строки подряд, шаг *outw). */
bool img_attachment(const char *url, int src_w, int src_h, int maxw, int maxh, ImgCell *out, int *outw, int *outh);
/* То же без копии: указатель на готовые клетки в кэше (*outw x *outh, шаг *outw) или NULL (не готово —
 * поставлено в очередь). Действителен только до конца текущего кадра (до img_frame/img_service/img_forget):
 * рисовать сразу, не хранить. Экономит буфер maxw*maxh клеток у вызывающего. */
const ImgCell *img_attachment_peek(const char *url, int src_w, int src_h, int maxw, int maxh, int max_frames, int *outw, int *outh);
/* Стикер (sticker_items.id, fmt — format_type из сообщения): квадрат через медиапрокси
 * (.jpg?size=160; fmt 3 — Lottie: .json и рендер кадров здесь же), вписан в maxw x maxh клеток.
 * max_frames > 0 — предел кадров анимации (0 — общий): статичная версия под растром слоя.
 * Как img_attachment_peek: указатель на клетки в кэше до конца кадра или NULL (в очереди). */
const ImgCell *img_sticker_peek(uint64_t sticker_id, unsigned fmt, int maxw, int maxh, int max_frames, int *outw, int *outh);
/* Анимация: 0 — адрес не анимированный (или картинки ещё нет), иначе номер текущего кадра (с 1).
 * Меняется только при смене кадра — слой мелкой сетки пересылается заново, когда картинка оживает. */
uint32_t img_anim_seq(const char *url);
/* true — адрес ведёт на GIF (запрос с format=gif): растр класса BGRA его не берёт (там JPEG-разбор),
 * анимацию рисуют клетки. */
bool img_url_gif(const char *url);
/* true — вложение-фото png/jpg/jpeg: в просмотрщике его можно рисовать растром 1:1. GIF, webp и
 * прочее — клетками, как раньше: прокси отдаёт GIF статичным JPEG, а растр BGRA его не разбирает. */
bool img_view_photo(const char *url);
/* Текст вложения для превью: первые КБ файла с CDN (не весь файл). 1 — готово
 * (text/len/size/trunc), 0 — качается, -1 — нельзя показать. */
int img_text_peek(const char *url, size_t max, const char **text, size_t *len, long *size, bool *trunc);
/* Тяжёлая анимация (сотни кадров) не запускается: true — это вложение уже признано слишком тяжёлым
 * (интерфейс пишет об этом вместо картинки). url: адрес вложения или «st:<id>:<fmt>». */
bool img_anim_heavy(const char *url);
/* Переключатель «Поддержка тяжёлых стикеров»: забыть отметки «слишком тяжёлая» и паузы —
 * отброшенные анимации переспрашиваются по новой настройке. */
void img_heavy_reset(void);

/* Настоящие пиксели для окна (просмотр картинки и аватар крупно): растр BGRA (0xAARRGGBB, B —
 * младший байт) поверх клеток, см. gui_grid.c: giv_*. aw x ah — размер области в ПИКСЕЛЯХ окна;
 * dst — буфер на aw*ah пикселей. Пока картинка не готова (0) — область растра не заявлять, клетки
 * видны («загрузка...»). Готово: 1 — dst перезаполнен этим вызовом (растр в окно отдать); 2 — dst
 * уже верен (без изменений; область заявить, не пересылая). Скачивается у медиапрокси уменьшенная
 * копия (сторона <= 4096, <= ~4,2 Мп — ответ <= BG_DL_MAX); поля вокруг картинки — bar (0xRRGGBB).
 * Картинка меньше области — в натуральную величину по центру (не растягивается: мелкая растянутая
 * мыльная, а «10x20 на весь экран» странно); крупнее — вписывается с уменьшением. */
enum { IMG_BG_NONE = 0, IMG_BG_NEW = 1, IMG_BG_KEEP = 2 };
int img_bgra(const char *url, int src_w, int src_h, int aw, int ah, uint32_t bar, uint32_t *dst);
/* Стикер растром (кроме Lottie fmt 3: CDN отдаёт его только .json): медиапрокси .jpg, size= по
 * области. Как img_avatar_bgra: 1/2 — растр в dst, 0 — ещё качается. */
int img_sticker_bgra(uint64_t id, unsigned fmt, int aw, int ah, uint32_t bar, uint32_t *dst);
/* Lottie-стикер живым растром: сцена качается и разбирается один раз, кадр в dst (aw x ah пикселей
 * ровно) рендерится по требованию и меняется по времени анимации. 2 — dst уже верен, 1 — отрисован
 * сейчас, 0 — ещё не готов (качается/нет сцены). */
int img_sticker_live(uint64_t id, unsigned fmt, int aw, int ah, uint32_t bar, uint32_t *dst);
/* Растровые кадры анимации (APNG/GIF) для слота окна: url «st:<id>:<fmt>» или адрес вложения.
 * aw x ah — размер области в пикселях; мелкая сетка иначе рисует текстовыми подклетками (2x4,5 px).
 * 2/1 — dst заполнен кадром, 0 — ещё качается или область слишком крупная (клетками). */
int img_anim_bgra(const char *url, int aw, int ah, uint32_t bar, uint32_t *dst);
/* То же с приближением: zoom_pct — проценты от ВПИСАННОГО размера (<= 100 — вписать, дальше 200,
 * 400, ...); px/py — левый/верхний угол видимого окна на УВЕЛИЧЕННОМ холсте (-1 — центр; выход за
 * пределы ограничится). Рисуется только видимая часть; поля, если холст меньше области. */
int img_bgra_zoom(const char *url, int src_w, int src_h, int aw, int ah, uint32_t bar, uint32_t *dst, int zoom_pct, int px, int py);
/* Прямоугольник вписанной картинки в dst-коробке aw x ah (тот же расчёт, что у img_bgra:
 * меньше области целиком — натуральный размер): false — картинки ещё нет в кэше.
 * Для хит-зон поверх растрового просмотра. */
bool img_bg_rect(const char *url, int sw, int sh, int aw, int ah, int *ix, int *iy, int *iw, int *ih);
/* Прямоугольник ВИДИМОЙ части при том же zoom/панораме, что у img_bgra_zoom, — для хит-зон. */
bool img_bg_rect_zoom(const char *url, int sw, int sh, int aw, int ah, int zoom_pct, int px, int py, int *ix, int *iy, int *iw, int *ih);
int img_avatar_bgra(uint64_t user_id, const char *avatar_hash, int aw, int ah, uint32_t bar, uint32_t *dst);
/* Значок сервера растром (PNG: у иконок нет jpg-артефактов при size=128/256). */
int img_icon_bgra(uint64_t guild_id, const char *icon_hash, int aw, int ah, uint32_t bar, uint32_t *dst);
/* Буфер dst заявителя перевыделён/освобождён — сбросить кэш вписывания: иначе «без изменений» (2)
 * вернётся для recycled-адреса с чужим содержимым (на экране мусор вместо картинки). */
void img_bg_inval(void);

/* Главный цикл: ведёт загрузку (curl_multi), разбирает готовое. Опрос — только пока идёт загрузка. */
void img_service(void);
int img_waitables(Waitable *out, int max);      /* пока всегда 0: загрузка опрашивается, как REST */
int64_t img_next_wake(void);

void img_forget(void);                          /* паника/выход: прервать загрузку, затереть всё */
void img_set_anim_bg(u32 c);                    /* цвет фона для прозрачности GIF/Lottie (меняется темой интерфейса) */
/* Выгрузка растров по сроку (кэш картинок в чате 2-3 мин): не показывали BG_KEEP_MS — затереть и
 * забыть; видимые не трогаются. img_frame зовёт каждый кадр, ui_tick — чтобы выгрузка случалась,
 * пока окно простаивает и кадры не идут. */
void img_expire(void);
i64 img_expire_deadline(void);                  /* ближайший срок выгрузки растра (будка цикла ожидания) */
/* Освободить тяжёлые буферы растров (класс BGRA), не выключая модуль: all — все (окно в трее,
 * выход), иначе — только не видимые в текущем кадре и отжившие свой срок. Лёгкие клетки (аватары)
 * остаются. Буферы заявителей (dst) не трогаются. После освобождения картинка перекачается при показе. */
void img_mem_free(bool all);
size_t img_cache_bytes(void);                   /* сколько занимают клетки видимых картинок (замеры) */

/* Разбор JPEG в клетки w x h (без сети и без кэша). false — не JPEG, битый, больше 512x512,
 * не 8 бит, не RGB/серый, слишком много сканов или памяти. Ничего не выводит. */
bool img_decode(const uint8_t *jpg, size_t n, int w, int h, ImgCell *out);
size_t img_decode_peak(void);                   /* пик памяти libjpeg в последнем разборе, байт */

int img_selftest(void (*check)(bool ok, const char *what));
int img_limits_selftest(void (*check)(bool ok, const char *what));   /* жёсткие пределы анимаций в памяти */

#ifdef ASTRA_DIAG
void img_diag_spin(uint64_t id);                /* diag: запустить полную клеточную раскадровку Lottie */
#endif

#endif
