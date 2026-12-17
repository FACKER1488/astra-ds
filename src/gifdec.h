/* gifdec.h — разбор GIF87a/89a в кадры пикселей (превью и растровые анимации).
 *
 * Два режима:
 *  - потоковый (gif_info/gif_open/gif_next/gif_rewind/gif_close): сжатые байты GIF остаются
 *    у вызывающей стороны, декодер по требованию отдаёт очередной кадр на холсте 0xAARRGGBB
 *    (B — младший байт); можно перемотать на начало для цикла;
 *  - gif_decode — прежний обход всех кадров с колбэком (обёртка над потоковым).
 * Байты и холст освобождаются вызывающей стороной/декодером; на диск ничего не пишется. */
#ifndef GIFDEC_H
#define GIFDEC_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

/* d[0..n) — байты GIF; max_frames — предел кадров (защита от битых/гигантских файлов).
 * fn зовётся для каждого кадра: pix — холст w x h (0xAARRGGBB, B — младший байт), delay_ms —
 * длительность кадра (уже в миллисекундах, минимум 20). false — не GIF или ни одного кадра. */
typedef void (*GifFrameFn)(void *ud, const uint32_t *pix, int w, int h, int delay_ms);
bool gif_decode(const uint8_t *d, size_t n, int max_frames, GifFrameFn fn, void *ud);

/* План потокового разбора: размеры холста, число кадров (до max_frames) и сколько памяти
 * займёт декодер (холст, снимок для disposal 3, индексы; без самих сжатых байт и таблицы
 * задержек). true — файл похож на корректный GIF и кадров не меньше одного. */
typedef struct {
    int w, h, n;
    size_t mem;
} GifInfo;
bool gif_info(const uint8_t *d, size_t n, int max_frames, GifInfo *gi);

typedef struct GifDec GifDec;
/* Открыть потоковый декодер (байты d[0..n) должны жить до gif_close). del[0..n_frames) —
 * необязательная таблица длительностей кадров (мс), заполняется при открытии. */
GifDec *gif_open(const uint8_t *d, size_t n, int max_frames, uint16_t *del, int delcap);
int gif_frames(const GifDec *g);
bool gif_rewind(GifDec *g);
/* Декодировать очередной кадр: *pix — холст w x h (действует до следующего вызова/закрытия),
 * *delay_ms — длительность кадра. false — конец потока или ошибка (дальше не читать). */
bool gif_next(GifDec *g, const uint32_t **pix, int *delay_ms);
void gif_close(GifDec *g);

#endif
