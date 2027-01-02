/* What the player can change, kept in sd:/virtualjaguar/settings.ini. */
#ifndef VJ_SETTINGS_H
#define VJ_SETTINGS_H

#include <stdint.h>

enum { DISPLAY_GAMEPAD, DISPLAY_TV, DISPLAY_BOTH };
enum { FRAMESKIP_OFF, FRAMESKIP_1, FRAMESKIP_2, FRAMESKIP_AUTO };
enum { FILTER_OFF, FILTER_CRT, FILTER_CURVED };
enum { POWERPAD, PRO_CONTROLLER, PAD_TYPES };

#define JAG_BUTTONS 21                /* BUTTON_U .. BUTTON_PAUSE */
#define DEFAULT_GAME_FOLDER "roms/jaguar"

struct settings
{
   int  display, ask_display;
   int  upscale, smooth, stretch;     /* upscale: 1 to 3 */
   int  frameskip, filter;
   int  audio, volume;                /* volume: 0 to 100 */
   int  show_fps, jit, second_core, fast_blitter, pal, download_covers;
   int  pad_type;
   uint32_t bind[PAD_TYPES][JAG_BUTTONS];   /* a PAD_ bit, 0 for none */
   char game_folder[256];             /* from the root of the SD card */
};

extern struct settings settings;

void settings_defaults(void);
void settings_load(const char *folder);
/* Writes only if something changed.  0 if it could not. */
int  settings_save(void);

const char *display_name(int display);
const char *pad_type_name(int type);
const char *button_name(uint32_t button);     /* "ZL", "Unbinded"... */
/* The list of a controller's buttons, in menu order: fills in the name and
 * returns the Jaguar button, or -1 after the last. */
int jag_button(int type, int place, char *name, int size);

/* The most the screen in use can show. */
int max_upscale(void);

#endif
