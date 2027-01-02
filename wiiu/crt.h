/* A CRT look for the game's picture, drawn by the GPU. */
#ifndef VJ_CRT_H
#define VJ_CRT_H

#include <SDL.h>

/* Draws `from` of the picture, which shows `lines` lines of the game, into
 * `to`.  0 if it could not, and then nothing was drawn. */
int  crt_draw(SDL_Renderer *renderer, SDL_Texture *picture,
              const SDL_Rect *from, int lines, const SDL_Rect *to, int curved);
void crt_stop(void);

#endif
