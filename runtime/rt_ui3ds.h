/* Screens of the 3DS version itself (rt_ui3ds.c): the list of games at the start and the PSP's list of saves. They are
 * drawn by the processor when something changes, and nothing of them stays in memory while the game runs. */
#pragma once
#include <stdint.h>
typedef struct {
    int used;                  /* 0: an empty slot */
    char title[128], detail[512], date[32];
    uint8_t *icon;             /* a PNG file (malloc), or NULL */
    uint32_t icon_size;
} UiSlot;
extern const char *rt_ui_keys;   /* tests: buttons pressed one after another (U D A B), a picture is saved after each */
const char *rt_ui_pick_game(void);                         /* path of the image, NULL: leave */
const char *rt_ui_game_id(void);
int rt_ui_pick_slot(int save, UiSlot *s, int n, int at);   /* index, or -1: cancelled */
void rt_ui_note(const char *title, const char *text);      /* a message, until a button is pressed */
void rt_ui_panel(void);                                    /* initializes the lower screen dashboard */
void rt_ui_panel_touch(int held, int tx, int ty);          /* safe debounced utility taps on lower screen */
void rt_ui_panel_tick(uint64_t frame, float fps, float frame_ms, uint32_t play_sec, uint32_t buttons);
extern int rt_ui_quiet;                                    /* what is printed only goes to the log */
