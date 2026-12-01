/* Host stub */
#pragma once
#include <stdlib.h>
#define MALLOC_CAP_SPIRAM (1 << 10)
#define heap_caps_calloc(n, size, caps) calloc(n, size)
/* MALLOC_CAP_INTERNAL, MALLOC_CAP_8BIT and heap_caps_malloc: stubs_rdm's FreeRTOS.h */
