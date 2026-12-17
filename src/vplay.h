/* vplay.c — видео-вложения чата (mp4/webm/...) как настоящий плеер в окне.
 *
 * Поток: щелчок по блоку видео в ленте -> файл качается ОДИН раз и ТОЛЬКО по этому щелчку
 * (автоматически не качается никогда: превью не строится, никаких фоновых запросов) -> в
 * %TEMP%\astra-ds-video\<хэш>_<имя> -> Media Foundation Source Reader (видео в BGRA-кадры,
 * звук в PCM) -> кадры поверх клеток (тот же растровый слой, что у просмотра картинок, giv_*),
 * звук — через тот же аудиовыход, что и голосовые сообщения (48 кГц стерео).
 * Просмотренный файл — временный: через ~30 с после закрытия плеера удаляется сам; при выходе
 * программы стирается всё скачанное. Повторный щелчок, пока файл жив, — мгновенно, без скачивания. */
#ifndef VPLAY_H
#define VPLAY_H

#include <stdint.h>
#include <stdbool.h>
#include "plat.h"

enum { VP_DL = 0, VP_OPEN, VP_PLAY, VP_PAUSE, VP_DONE, VP_ERR };

typedef struct {
    bool on;                                    /* экран плеера открыт (щелчком) */
    int phase;                                  /* VP_* */
    int dl_pct;                                 /* скачивание: 0..100 (-1 — размер неизвестен) */
    int vol;                                    /* громкость звука: 0..100 */
    int64_t pos_ms, dur_ms;
    bool audio;                                 /* звук есть/играет */
    bool novideo;                               /* видеодорожки нет (песня): экран плеера — нота, играет звук */
    uint64_t frames;                            /* счётчик готовых кадров (для перерисовки) */
    char name[128];
    char err[160];
} VPlayState;

/* true — плеер на этой платформе есть (окно Windows + сборка Video). */
bool vplay_ok(void);

/* Открыть видео по щелчку: остановить прежнее, скачать при необходимости и играть.
 * url — адрес вложения (cdn/media.discordapp.net); name — имя файла для заголовка.
 * Ничего не качает без этого вызова. */
void vplay_open(const char *url, const char *name);

void vplay_close(void);                         /* Esc/x: остановить; файл удалится через ~30 с */
void vplay_toggle(void);                        /* пауза/продолжить; после конца — сначала */
void vplay_seek(int64_t delta_ms);              /* Left/Right: +/-10 с */
void vplay_seek_abs(int64_t pos_ms);            /* щелчок по полосе */
void vplay_vol_step(int delta);                 /* громкость: +/- процент (0..100) */
void vplay_mute_toggle(void);                   /* звук вкл/выкл (помнит прежнюю громкость) */
/* «Сохранить в файл» (папка Загрузки): url — адрес вложения (только Discord), name — имя файла.
 * Существующее не перезаписывается («имя (2).расш»). Путь подобранного файла — в out_path.
 * Блокирует цикл на время скачивания (вложения Discord небольшие). */
bool vplay_save_url(const char *url, const char *name, char *out_path, size_t pn, char *err, size_t errn);
/* То же для того, что играет в плеере (клип или песня): кэш есть — копия, нет — скачать. */
bool vplay_save_current(char *out_path, size_t pn, char *err, size_t errn);
const VPlayState *vplay_state(void);            /* снимок (валиден до следующего вызова) */

/* Отрисовка кадра (ui.c в окне): pw x ph — размер области растра в пикселях, bar — цвет полей
 * (0xRRGGBB). vplay_area сообщает размер области (worker масштабирует под неё);
 * vplay_frame кладёт готовый кадр с полями в dst (буфер на pw*ph пикселей); false — кадра нет. */
void vplay_area(int pw, int ph, uint32_t bar);
bool vplay_frame(uint32_t *dst, int pw, int ph, uint32_t bar);

void vplay_service(void);                       /* свип отложенных удалений (ui_tick) */
int64_t vplay_next_wake(void);                  /* ближайшее время удаления (ui_next_wake) */
void vplay_shutdown(void);                      /* выход: остановить, удалить всё скачанное */

/* Самотест: имя кэша стабильно и чисто; отложенное удаление удаляет файл. */
int vplay_selftest(void (*check)(bool ok, const char *what));

#endif
