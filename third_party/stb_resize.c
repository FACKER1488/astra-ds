/* Реализация stb_image_resize2 — отдельная единица: сторонний код собирается без -Werror
 * (как cJSON ниже в build.sh), вызывающий img.c включает только заголовок. */
#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include "stb_image_resize2.h"
