/* apng.h — разбор APNG (анимированный PNG) в кадры пикселей: официальные стикеры Discord
 * с format_type 2 приходят именно так (медиапрокси отдаёт их только как .png).
 *
 * Два режима:
 *  - потоковый (apng_info/apng_open/apng_next/apng_rewind/apng_close): сегменты сжатых данных
 *    ссылаются на исходные байты PNG (без копирования), кадр распаковывается по требованию в
 *    холст 0xAARRGGBB; можно перемотать на начало для цикла;
 *  - apng_decode — прежний обход всех кадров с колбэком (обёртка над потоковым).
 * Байты и холст освобождаются вызывающей стороной/декодером; на диск ничего не пишется. */
#ifndef APNG_H
#define APNG_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "gifdec.h"                             /* GifFrameFn: тот же приём кадра */

/* d[0..n) — байты PNG/APNG; max_frames — предел кадров (защита от битых/гигантских файлов).
 * fn зовётся для каждого кадра: pix — холст w x h (0xAARRGGBB, B — младший байт), delay_ms —
 * длительность кадра. false — не PNG, не APNG или ни одного кадра. */
bool apng_decode(const uint8_t *d, size_t n, int max_frames, GifFrameFn fn, void *ud);

/* План потокового разбора: размеры холста, число кадров (до max_frames) и сколько памяти
 * займёт декодер (холст, снимок для dispose 2, буфер распаковки кадра, сегменты; без самих
 * байт PNG и таблицы задержек). */
typedef struct {
    int w, h, n;
    size_t mem;
} ApngInfo;
bool apng_info(const uint8_t *d, size_t n, int max_frames, ApngInfo *gi);

typedef struct ApngDec ApngDec;
/* Открыть потоковый декодер (байты d[0..n) должны жить до apng_close). del[0..n_frames) —
 * необязательная таблица длительностей кадров (мс), заполняется при открытии. */
ApngDec *apng_open(const uint8_t *d, size_t n, int max_frames, uint16_t *del, int delcap);
int apng_frames(const ApngDec *g);
bool apng_rewind(ApngDec *g);
/* Декодировать очередной кадр: *pix — холст w x h (действует до следующего вызова/закрытия),
 * *delay_ms — длительность кадра. false — конец потока или ошибка. */
bool apng_next(ApngDec *g, const uint32_t **pix, int *delay_ms);
void apng_close(ApngDec *g);

#endif
