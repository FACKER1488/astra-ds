/* emoji.h - шорткоды эмодзи (CLDR: ":gift:" -> 🎁). Таблица - emoji_names.h,
 * сгенерирована из официального emoji-test.txt Unicode. */
#ifndef EMOJI_H
#define EMOJI_H

#include <stddef.h>

/* Имя шорткода (через подчёркивания: "gift", "sparkles") -> UTF-8 символ эмодзи.
 * NULL - такого имени нет (текст остаётся как есть). */
const char *emoji_by_name(const char *nm, size_t len);

#endif
