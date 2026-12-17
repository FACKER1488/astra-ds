/* lottie.h — рендер Lottie (JSON) в кадры пикселей: анимационные стикеры Discord, format_type 3.
 *
 * Сюда приходит JSON со стикера (cdn.discordapp.com/stickers/<id>.json), а на выходе — те же
 * колбэки, что у gifdec: каждый кадр BGRA 0xAARRGGBB заданного размера с длительностью в мс.
 * Указатель на кадр действует только во время вызова (принимающая сторона перекодирует в клетки
 * и отпускает). false — не разобрать/не поддержать: вызывающая сторона оставляет стикер плашкой. */
#ifndef ASTRA_LOTTIE_H
#define ASTRA_LOTTIE_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

typedef void (*LottieFrameFn)(void *ud, const uint32_t *pix, int w, int h, int delay_ms);

/* json[0..len) — сцена Lottie; w x h — размер кадра (уже в пикселях); max_frames — предел кадров.
 * true — сцена разобрана, колбэк вызван хотя бы один раз. */
bool lottie_frames(const char *json, size_t len, int w, int h, int max_frames,
                   LottieFrameFn fn, void *ud);

/* Пошаговая раскадровка: разбор сцены один раз (begin), затем кадры порциями (step) — вызывающий
 * может разнести дорогой рендер по тикам главного цикла, а не морозить окно на всю анимацию.
 * step: frames — сколько кадров отрисовать за вызов; 1 — есть ещё, 0 — готово, -1 — ошибка.
 * Кадр отдаётся тем же колбэком, что у lottie_frames. end освобождает всё. */
typedef struct LottieRun LottieRun;
LottieRun *lottie_run_begin(const char *json, size_t len, int w, int h, int max_frames);
int lottie_run_step(LottieRun *r, int frames, LottieFrameFn fn, void *ud);
void lottie_run_end(LottieRun *r);
/* Покадровое управление живым рендером (анимация стикера растром): перейти на кадр i (по кругу),
 * сколько всего кадров и задержка последнего отрисованного кадра, мс. */
void lottie_run_seek(LottieRun *r, int frame);
int lottie_run_count(const LottieRun *r);
int lottie_run_delay(const LottieRun *r);

#endif
