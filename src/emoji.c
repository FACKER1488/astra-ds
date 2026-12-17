/* emoji.c - шорткоды эмодзи: ":gift:" -> 🎁 (см. emoji.h).
 *
 * Таблица имён CLDR (1571 имя) сгенерирована из emoji-test.txt Unicode 15.1 и
 * отсортирована по имени - поиск двоичный, без выделения памяти. */
#include <string.h>
#include "emoji.h"
#include "emoji_names.h"

const char *emoji_by_name(const char *nm, size_t len) {
    if (!nm || !len) return NULL;
    int lo = 0, hi = (int)(sizeof EMOJI_NAMES / sizeof *EMOJI_NAMES) - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        const char *t = EMOJI_NAMES[mid].n;
        size_t tl = strlen(t), m = len < tl ? len : tl;
        int c = memcmp(nm, t, m);
        if (c == 0) c = len < tl ? -1 : len > tl ? 1 : 0;
        if (c == 0) return EMOJI_NAMES[mid].e;
        if (c < 0) hi = mid - 1;
        else lo = mid + 1;
    }
    return NULL;
}
