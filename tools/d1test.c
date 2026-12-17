/* d1test.c — офлайн-проверка кадра AV1 тем же dav1d, что в клиенте.
 * usage: d1test <file> [frame_size_limit]   (0 = без лимита)
 * Печатает сообщения dav1d (размер кадра) и результат декодирования. Диагностика, не входит в сборку. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <dav1d/dav1d.h>

static void logcb(void *cookie, const char *fmt, va_list ap) {
    (void)cookie;
    fprintf(stderr, "dav1d log: ");
    vfprintf(stderr, fmt, ap);
}
static char *rd(const char *p, size_t *n) {
    FILE *f = fopen(p, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return NULL; }
    char *b = malloc((size_t)sz);
    if (!b) { fclose(f); return NULL; }
    if (fread(b, 1, (size_t)sz, f) != (size_t)sz) { free(b); fclose(f); return NULL; }
    *n = (size_t)sz;
    fclose(f);
    return b;
}
int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: d1test <file> [limit]\n"); return 2; }
    size_t n = 0;
    unsigned char *buf = rd(argv[1], &n);
    if (!buf) { fprintf(stderr, "read fail\n"); return 2; }
    Dav1dSettings s;
    dav1d_default_settings(&s);
    s.n_threads = 1;
    s.max_frame_delay = 1;
    s.apply_grain = 0;
    s.frame_size_limit = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 0) : 0;
    s.logger.callback = logcb;
    Dav1dContext *c = NULL;
    int r = dav1d_open(&c, &s);
    printf("open=%d limit=%u n=%zu head=", r, s.frame_size_limit, n);
    for (size_t i = 0; i < 24 && i < n; i++) printf("%02x", buf[i]);
    printf("\n");
    if (r < 0) return 1;
    Dav1dData d = { 0 };
    unsigned char *b = dav1d_data_create(&d, n);
    if (!b) return 2;
    memcpy(b, buf, n);
    r = dav1d_send_data(c, &d);
    printf("send=%d left=%zu\n", r, d.sz);
    if (d.sz) dav1d_data_unref(&d);
    Dav1dPicture p = { 0 };
    int g = dav1d_get_picture(c, &p);
    printf("get=%d", g);
    if (g == 0) {
        printf(" w=%d h=%d bpc=%d layout=%d", p.p.w, p.p.h, p.p.bpc, p.p.layout);
        dav1d_picture_unref(&p);
    }
    printf("\n");
    dav1d_close(&c);
    free(buf);
    return g == 0 ? 0 : 1;
}
