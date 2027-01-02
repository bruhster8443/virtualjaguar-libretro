/* The settings screen, its tabs and its pop-ups. */
#ifndef VJ_MENU_H
#define VJ_MENU_H

#include <stdint.h>

/* The GamePad's touch screen, in 1280x720 coordinates. */
struct touch
{
   int held, began, ended;       /* began and ended are true for one frame */
   int x, y, start_x, start_y;
   int dragged;                  /* moved too far to count as a tap */
};

int  touched(const struct touch *t, int x, int y, int w, int h);  /* a tap */

void menu_open(int in_game);
/* 1 once the player is done; the settings are saved then. */
int  menu_update(uint32_t pressed, uint32_t held, const struct touch *t);
void menu_draw(void);

#endif
