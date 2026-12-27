/* layout.c — смещение direct map (0 при identity-раскладке). */
#include "mm/layout.h"

uint64_t g_dmap_off = 0; /* смещение direct map */
