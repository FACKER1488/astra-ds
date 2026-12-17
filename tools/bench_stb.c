/* bench_stb.c — сколько стоит stb_image_resize2 на размерах демки: Y 3440x1440 -> 1552x649,
 * U/V 1720x720 -> 776x325, box-фильтр. Печатает avg/max по 30 прогонам. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include "stb_image_resize2.h"

static double ms(void) {
    struct timespec ts;
    timespec_get(&ts, TIME_UTC);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static void run1(const char *name, int sw, int sh, int dw, int dh, int stride, int nch) {
    size_t sn = (size_t)sw * sh * nch, dn = (size_t)dw * dh * nch;
    uint8_t *s = malloc(sn), *d = malloc(dn);
    memset(s, 100, sn);
    int outstride = dw * nch;
    double acc = 0, mx = 0;
    for (int it = 0; it < 40; it++) {
        STBIR_RESIZE r;
        double t0 = ms();
        stbir_resize_init(&r, s, sw, sh, stride, d, dw, dh, outstride,
                          nch == 1 ? STBIR_1CHANNEL : nch == 2 ? STBIR_2CHANNEL : STBIR_RGBA, STBIR_TYPE_UINT8);
        stbir_set_filters(&r, STBIR_FILTER_BOX, STBIR_FILTER_BOX);
        stbir_resize_extended(&r);
        double dt = ms() - t0;
        if (it >= 10) { acc += dt; if (dt > mx) mx = dt; }
    }
    printf("%-28s %dx%d -> %dx%d avg=%.2f ms max=%.2f\n", name, sw, sh, dw, dh, acc / 30, mx);
    free(s); free(d);
}

int main(void) {
    run1("Y 1ch", 3440, 1440, 1552, 649, 3440, 1);
    run1("U 1ch", 1720, 720, 776, 325, 1720, 1);
    run1("UV 2ch interleaved", 1720, 720, 776, 325, 3440, 2);
    return 0;
}
