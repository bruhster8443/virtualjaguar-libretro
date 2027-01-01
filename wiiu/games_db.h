#ifndef VJ_GAMES_DB_H
#define VJ_GAMES_DB_H

struct game_info
{
   const char *title, *genre, *year, *about;
   const char *art;           /* its name on the cover server, or NULL */
};

/* Finds a game by its file name, extension or not.  NULL if unknown. */
const struct game_info *games_db_find(const char *file_name);

#endif
