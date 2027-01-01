/* Box art: from sd:/virtualjaguar/covers, or else downloaded to there.  All of
 * it happens on a thread of its own, so the menu never waits. */
#ifndef VJ_COVERS_H
#define VJ_COVERS_H

#include <SDL.h>

typedef struct
{
   int     game;              /* as given to covers_want() */
   Uint32 *pixels;            /* ARGB, w * h; free() it.  NULL: no cover */
   int     w, h;
   char    note[96];          /* for the log; empty if nothing to say */
} cover_t;

/* Pictures are scaled to fit max_w x max_h. */
void covers_start(const char *folder, int max_w, int max_h);
void covers_stop(void);
/* Asks for a game's cover.  Only the latest request counts.  art_name is what
 * the server calls it; NULL means never download. */
void covers_want(int game, const char *file_name, const char *art_name);
int  covers_poll(cover_t *out);          /* 1 if something has arrived */
/* While a game runs nothing is loaded. */
void covers_pause(int paused);

extern const char *covers_server;
extern int covers_port;

#endif
