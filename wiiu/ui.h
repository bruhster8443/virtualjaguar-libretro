/* Shapes and text for the menus, on a 1280x720 screen. */
#ifndef VJ_UI_H
#define VJ_UI_H

#include <SDL.h>

/* The pixel font is sharp at multiples of 8 only.  Every letter is as wide as
 * the font is tall. */
enum { TEXT_TINY = 12, TEXT_SMALL = 16, TEXT_LARGE = 24, TEXT_HUGE = 40 };

/* Positions on the 1401x790 drawings the menus were designed on. */
#define UI_X(v) (((v) * 1280 + 700) / 1401)
#define UI_Y(v) (((v) * 720 + 395) / 790)

#define UI_BACK     0x141517
#define UI_PANEL    0x222428
#define UI_RED      0xD21404
#define UI_BRIGHT   0xFF0000
#define UI_LIT      0xFF6A50
#define UI_DARK_RED 0x6A0000
#define UI_WHITE    0xFFFFFF
#define UI_BLACK    0x000000

/* There can be two renderers, one per screen; everything goes to the one
 * started or used last. */
int  ui_start(SDL_Renderer *renderer);       /* 0 if the font fails */
void ui_use(SDL_Renderer *renderer);
void ui_stop(void);                          /* both */
void ui_clear(Uint32 colour);
void ui_box(int x, int y, int w, int h, Uint32 colour, int alpha);
void ui_round(int x, int y, int w, int h, int radius, Uint32 colour);
/* Makes the corners of an ARGB picture see-through. */
void ui_round_picture(Uint32 *pixels, int w, int h, int radius);
void ui_disc(int cx, int cy, int radius, Uint32 colour);
/* Text centred on (cx, cy); more than max_w ends in "...". */
void ui_text(const char *str, int size, int cx, int cy, int max_w, Uint32 colour);
void ui_text_left(const char *str, int size, int x, int cy, Uint32 colour);
/* A red button; the chosen one is a little larger, with a bright edge. */
void ui_button(const char *label, int size, int x, int y, int w, int h,
               int radius, int chosen);
/* Broken into lines, centred as a block.  Returns how many lines it has. */
int  ui_text_block(const char *str, int size, int cx, int cy, int max_w,
                   int max_lines, int line_height, Uint32 colour);

#endif
