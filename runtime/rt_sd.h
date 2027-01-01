/* Where the 3DS build keeps its files and which game it is built for.
 * A second game (e.g. ULES01372) can be built into its own folder without touching the GoW install. */
#pragma once
#ifndef RT_SD_DIR
#define RT_SD_DIR "sdmc:/3ds/gow-psp"
#endif
#ifndef RT_DISC_NAME
#define RT_DISC_NAME "ghost-of-sparta.iso"
#endif
#ifndef RT_COMPAT_ID
#define RT_COMPAT_ID "UCES01401"
#endif
#ifndef RT_GAME_NAME
#define RT_GAME_NAME "God of War: Ghost of Sparta"
#endif
extern char rt_active_disc_path[256];
