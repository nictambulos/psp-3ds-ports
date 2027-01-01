/* The game's movies on the 3DS (rt_movie3ds.c). */
#pragma once
#include <stdint.h>
int rt_movie3ds_play(const char *path, int channel, uint32_t stop_at);  /* channel: of the PSMF stream (language); stop_at: tests, 0 plays all */
