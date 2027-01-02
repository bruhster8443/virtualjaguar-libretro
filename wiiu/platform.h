#ifndef VJ_PLATFORM_H
#define VJ_PLATFORM_H

#include <SDL.h>
#include <SDL_ttf.h>
#include <stdint.h>

/* Buttons, independent of which controller they came from. */
enum
{
   PAD_UP = 1 << 0, PAD_DOWN = 1 << 1, PAD_LEFT = 1 << 2, PAD_RIGHT = 1 << 3,
   PAD_A = 1 << 4, PAD_B = 1 << 5, PAD_X = 1 << 6, PAD_Y = 1 << 7,
   PAD_L = 1 << 8, PAD_R = 1 << 9, PAD_ZL = 1 << 10, PAD_ZR = 1 << 11,
   PAD_PLUS = 1 << 12, PAD_MINUS = 1 << 13, PAD_STICKL = 1 << 14,
   PAD_STICKR = 1 << 15, PAD_HOME = 1 << 16,
   /* The right stick, as buttons. */
   PAD_RUP = 1 << 17, PAD_RDOWN = 1 << 18, PAD_RLEFT = 1 << 19,
   PAD_RRIGHT = 1 << 20
};

void        plat_init(void);
void        plat_shutdown(void);
uint32_t    plat_buttons(void);                /* buttons held right now */
void        plat_home_overlay(int enabled);    /* system HOME Menu on/off */
void        plat_quit_to_system(void);         /* SDL_QUIT follows */
/* The GamePad's touch screen, as of the last plat_buttons(): 1 and a place
 * on 1280x720 if it is being touched. */
int         plat_touch(int *x, int *y);
/* Flags for the app's window, shown on both screens, and for the one that
 * goes over it on the GamePad.  Once they are drawn, plat_swap() shows them. */
Uint32      plat_window_flags(void);
Uint32      plat_pad_window_flags(void);
void        plat_swap(void);
/* Does what is presented next reach the GamePad too? */
void        plat_gamepad_gets(int on);
void        plat_screens(int tv, int gamepad);  /* on or off */
const char *plat_sd_root(void);
const char *plat_data_dir(void);
/* Can the app run code it generates?  1 yes, 0 no.  Details go to the log. */
int         plat_test_codegen(void);
/* Lends the core that memory for its JIT, or takes it away. */
void        plat_jit(int enabled);
/* Lends the core a second CPU core to draw with, or takes it away. */
void        plat_line_thread(int enabled);
/* Logs which CPU cores can run generated code. */
void        plat_test_cores(void);
/* Calls `landing` on this thread, with a description, if it ever crashes. */
void        plat_catch_crashes(void (*landing)(const char *what));

#endif
