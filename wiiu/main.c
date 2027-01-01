/* Virtual Jaguar for Wii U: a small frontend around the libretro core. */
#include "covers.h"
#include "games_db.h"
#include "platform.h"
#include "ui.h"
#include "libretro.h"
#include "logger.h"

#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#define VERSION      "v0.6.0"
#define SCREEN_W     1280
#define SCREEN_H     720
#define MAX_GAMES    512
#define KEPT_COVERS  16

/* Positions are those of the 1401x790 drawings this was designed on. */
#define X(v)         (((v) * SCREEN_W + 700) / 1401)
#define Y(v)         (((v) * SCREEN_H + 395) / 790)
#define ROW_STEP     Y(80)
#define ROWS_VISIBLE 8

enum { STATE_DISPLAY, STATE_LIST, STATE_GAME, STATE_PAUSE, STATE_QUITTING };

static SDL_Renderer *renderer;
static SDL_Texture *frame_texture;
static SDL_AudioDeviceID audio_device;

static char *games[MAX_GAMES];
static char *labels[MAX_GAMES];       /* as the list shows them */
static int display_choice;            /* 0 GamePad, 1 TV, 2 both */
static int on_settings;               /* the list's Settings button */
static int cover_asked = -1;          /* game last asked for */
static struct { int game; SDL_Texture *texture; int w, h; Uint32 used; }
   covers[KEPT_COVERS];
static Uint32 cover_clock;
static int game_count, selected, scroll_top, pause_choice;
static int state = STATE_DISPLAY;
static int core_loaded;
static int texture_w, texture_h;
static unsigned frame_w = 320, frame_h = 240;
static uint32_t buttons;
static double core_fps = 60.0, measured_fps;
static char message[256];
static char save_path[1024];
static void *rom_data;
static void *saved_copy;      /* what the save file holds */
static int jit_available;

/* ---- libretro callbacks ------------------------------------------------ */

static void core_log(enum retro_log_level level, const char *fmt, ...)
{
   va_list args;
   va_start(args, fmt);
   log_core(level, fmt, args);
   va_end(args);
}

static bool environment(unsigned cmd, void *data)
{
   switch (cmd)
   {
      case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:
         return *(const enum retro_pixel_format *)data ==
                RETRO_PIXEL_FORMAT_XRGB8888;
      case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:
         ((struct retro_log_callback *)data)->log = core_log;
         return true;
      case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
      case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
         *(const char **)data = plat_data_dir();
         return true;
      case RETRO_ENVIRONMENT_GET_PERF_INTERFACE:
         log_perf_interface((struct retro_perf_callback *)data);
         return true;
      case RETRO_ENVIRONMENT_GET_VARIABLE:
      {
         struct retro_variable *var = (struct retro_variable *)data;
         /* The core's watchdog reads the whole picture every frame, and its
          * game database turns on double resolution for some games, which
          * takes four times the work.  Everything else stays at its default. */
         if (!strcmp(var->key, "virtualjaguar_crash_detect"))
            var->value = "disabled";
         else if (!strcmp(var->key, "virtualjaguar_enhancement_profile"))
            var->value = "performance";
         else
            return false;
         return true;
      }
      default:
         return false;
   }
}

static void video_refresh(const void *data, unsigned w, unsigned h, size_t pitch)
{
   SDL_Rect rect;
   Uint64 start;

   log_video(w, h, !data);
   if (!data || !w || !h)
      return;
   /* The copy is done by DMA only if the texture's rows are exactly as far
    * apart as the core's, which a multiple of 64 pixels makes them. */
   if ((int)(pitch / 4) != texture_w || (int)h > texture_h)
   {
      if (frame_texture)
         SDL_DestroyTexture(frame_texture);
      texture_w = (int)(pitch / 4);
      texture_h = (int)h > texture_h ? (int)h : texture_h;
      frame_texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888,
            SDL_TEXTUREACCESS_STREAMING, texture_w, texture_h);
      /* The core leaves the alpha byte empty. */
      SDL_SetTextureBlendMode(frame_texture, SDL_BLENDMODE_NONE);
   }
   frame_w = w;
   frame_h = h;
   rect.x = 0;
   rect.y = 0;
   rect.w = (int)(pitch / 4);
   rect.h = (int)h;
   start = SDL_GetPerformanceCounter();
   SDL_UpdateTexture(frame_texture, &rect, data, (int)pitch);
   log_upload(SDL_GetPerformanceCounter() - start);
}

static void queue_audio(const int16_t *data, size_t frames)
{
   /* Never let more than about 1/8 s pile up, or sound lags the picture. */
   Uint32 queued;
   int full;

   if (!audio_device)
      return;
   queued = SDL_GetQueuedAudioSize(audio_device);
   full = queued >= 48000 / 8 * 4;
   log_audio(queued, full);
   if (!full)
      SDL_QueueAudio(audio_device, data, (Uint32)(frames * 4));
}

static void audio_sample(int16_t left, int16_t right)
{
   int16_t pair[2];
   pair[0] = left;
   pair[1] = right;
   queue_audio(pair, 1);
}

static size_t audio_batch(const int16_t *data, size_t frames)
{
   queue_audio(data, frames);
   return frames;
}

static void input_poll(void) {}

static int16_t input_state(unsigned port, unsigned device, unsigned index,
                           unsigned id)
{
   /* Indexed by RETRO_DEVICE_ID_JOYPAD_*.  The core turns these into the
    * Jaguar's A, B, C, Pause, Option and keypad buttons. */
   static const uint32_t map[16] = {
      PAD_B, PAD_Y, PAD_MINUS, PAD_PLUS, PAD_UP, PAD_DOWN, PAD_LEFT, PAD_RIGHT,
      PAD_A, PAD_X, PAD_L, PAD_R, PAD_ZL, PAD_ZR, PAD_STICKL, PAD_STICKR
   };
   (void)index;
   if (port != 0 || device != RETRO_DEVICE_JOYPAD || id >= 16)
      return 0;
   return (buttons & map[id]) ? 1 : 0;
}

/* ---- games ------------------------------------------------------------- */

static int has_extension(const char *name, const char *ext)
{
   const char *dot = strrchr(name, '.');
   return dot && !strcasecmp(dot + 1, ext);
}

static int is_disc(const char *name)
{
   return has_extension(name, "cue") || has_extension(name, "cdi") ||
          has_extension(name, "chd");
}

static int is_game(const char *name)
{
   static const char *const ext[] = { "j64", "jag", "rom", "abs", "cof", "bin",
                                      "prg", "cue", "cdi", "chd" };
   size_t i;
   if (name[0] == '.')
      return 0;
   for (i = 0; i < sizeof(ext) / sizeof(ext[0]); i++)
      if (has_extension(name, ext[i]))
         return 1;
   return 0;
}

/* A .bin that belongs to a .cue is a disc track, not a cartridge. */
static int is_disc_track(const char *name)
{
   int i;
   if (!has_extension(name, "bin"))
      return 0;
   for (i = 0; i < game_count; i++)
      if (has_extension(games[i], "cue") &&
          !strncasecmp(name, games[i], strlen(games[i]) - 4))
         return 1;
   return 0;
}

static int by_name(const void *a, const void *b)
{
   return strcasecmp(*(char *const *)a, *(char *const *)b);
}

/* Without the extension and, if `brief`, without "(World)" and the like. */
static char *label_of(const char *file_name, int brief)
{
   char *label = strdup(file_name), *end;
   if ((end = strrchr(label, '.')))
      *end = '\0';
   if (brief && ((end = strstr(label, " (")) || (end = strstr(label, " ["))))
      *end = '\0';
   return label;
}

/* Brief ones, except where two games would look the same. */
static void make_labels(void)
{
   static char same[MAX_GAMES];
   int i, j;

   for (i = 0; i < game_count; i++)
      labels[i] = label_of(games[i], 1);
   for (i = 0; i < game_count; i++)
      for (j = 0; j < i; j++)
         if (!strcasecmp(labels[i], labels[j]))
            same[i] = same[j] = 1;
   for (i = 0; i < game_count; i++)
      if (same[i])
      {
         free(labels[i]);
         labels[i] = label_of(games[i], 0);
      }
}

static void scan_games(void)
{
   DIR *dir = opendir(plat_rom_dir());
   struct dirent *entry;
   int i, kept = 0;
   char *track[MAX_GAMES];
   int tracks = 0;

   if (!dir)
      return;
   while (game_count < MAX_GAMES && (entry = readdir(dir)))
      if (is_game(entry->d_name))
         games[game_count++] = strdup(entry->d_name);
   closedir(dir);

   for (i = 0; i < game_count; i++)
      if (is_disc_track(games[i]))
         track[tracks++] = games[i];
   for (i = 0; i < game_count; i++)
   {
      int t;
      for (t = 0; t < tracks && track[t] != games[i]; t++) {}
      if (t == tracks)
         games[kept++] = games[i];
   }
   for (i = 0; i < tracks; i++)
      free(track[i]);
   game_count = kept;
   qsort(games, game_count, sizeof(games[0]), by_name);
   make_labels();
}

static void write_save(void)
{
   void *data;
   size_t size, written;
   FILE *file;
   char fresh[1100];

   if (!core_loaded)
      return;
   data = retro_get_memory_data(RETRO_MEMORY_SAVE_RAM);
   size = retro_get_memory_size(RETRO_MEMORY_SAVE_RAM);
   if (!data || !size)
      return;
   /* Leave the SD card alone unless the game really saved something. */
   if (saved_copy && !memcmp(saved_copy, data, size))
      return;
   /* Write a new file and only then replace the old one, so that losing
    * power part-way never costs the player their save. */
   snprintf(fresh, sizeof(fresh), "%s.new", save_path);
   file = fopen(fresh, "wb");
   if (!file)
   {
      log_line("could not write %s", fresh);
      return;
   }
   written = fwrite(data, 1, size, file);
   if (fclose(file) != 0 || written != size)
   {
      log_line("could not finish %s", fresh);
      remove(fresh);
      return;
   }
   remove(save_path);
   if (rename(fresh, save_path) != 0)
   {
      log_line("could not rename %s", fresh);
      return;
   }
   if (saved_copy)
      memcpy(saved_copy, data, size);
   log_line("saved %u bytes to %s", (unsigned)size, save_path);
}

static void read_save(void)
{
   void *data = retro_get_memory_data(RETRO_MEMORY_SAVE_RAM);
   size_t size = retro_get_memory_size(RETRO_MEMORY_SAVE_RAM);
   FILE *file;

   if (!data || !size)
      return;
   file = fopen(save_path, "rb");
   if (!file)                    /* power lost between the last two steps? */
   {
      char fresh[1100];
      snprintf(fresh, sizeof(fresh), "%s.new", save_path);
      file = fopen(fresh, "rb");
   }
   if (file)
   {
      if (fread(data, 1, size, file) != size)
         log_line("short save file %s", save_path);
      fclose(file);
   }
   if ((saved_copy = malloc(size)))
      memcpy(saved_copy, data, size);
}

static void stop_game(void)
{
   if (!core_loaded)
      return;
   log_line("closing game");
   write_save();
   plat_line_thread(0);
   retro_unload_game();
   retro_deinit();
   core_loaded = 0;
   free(saved_copy);
   saved_copy = NULL;
   free(rom_data);
   rom_data = NULL;
   log_flush();
   if (audio_device)
   {
      SDL_PauseAudioDevice(audio_device, 1);
      SDL_ClearQueuedAudio(audio_device);
   }
}

static int start_game(const char *name)
{
   struct retro_game_info info;
   struct retro_system_av_info av;
   char path[1024];
   const char *dot = strrchr(name, '.');

   snprintf(path, sizeof(path), "%s/%s", plat_rom_dir(), name);
   snprintf(save_path, sizeof(save_path), "%s/%.*s.srm", plat_data_dir(),
            (int)(dot ? dot - name : (int)strlen(name)), name);
   memset(&info, 0, sizeof(info));
   info.path = path;

   /* Discs are read from their path; cartridges are handed over in memory. */
   if (!is_disc(name))
   {
      FILE *file = fopen(path, "rb");
      long size;

      if (!file)
         return 0;
      fseek(file, 0, SEEK_END);
      size = ftell(file);
      rewind(file);
      if (size <= 0 || !(rom_data = malloc(size)) ||
          fread(rom_data, 1, size, file) != (size_t)size)
      {
         fclose(file);
         free(rom_data);
         rom_data = NULL;
         return 0;
      }
      fclose(file);
      info.data = rom_data;
      info.size = size;
   }

   log_line("loading %s (%u bytes)", path, (unsigned)info.size);
   retro_set_environment(environment);
   retro_set_video_refresh(video_refresh);
   retro_set_audio_sample(audio_sample);
   retro_set_audio_sample_batch(audio_batch);
   retro_set_input_poll(input_poll);
   retro_set_input_state(input_state);
   /* Holding ZL while picking a game runs it without the JIT, to compare. */
   plat_jit(jit_available && !(buttons & PAD_ZL));
   log_line("jit: %s", !jit_available ? "not available"
            : (buttons & PAD_ZL) ? "off, ZL was held" : "on");
   /* Likewise ZR and the second core. */
   plat_line_thread(!(buttons & PAD_ZR));
   log_line("drawing on a second core: %s",
            (buttons & PAD_ZR) ? "off, ZR was held" : "on");
   log_flush();
   retro_init();
   if (!retro_load_game(&info))
   {
      log_line("the core could not load it");
      plat_line_thread(0);
      retro_deinit();
      free(rom_data);
      rom_data = NULL;
      return 0;
   }
   core_loaded = 1;
   read_save();
   retro_get_system_av_info(&av);
   core_fps = av.timing.fps > 1.0 ? av.timing.fps : 60.0;
   if (audio_device)
      SDL_PauseAudioDevice(audio_device, 0);
   log_game_start(core_fps);
   return 1;
}

/* ---- startup ----------------------------------------------------------- */

/* sd:/virtualjaguar/Logs and /Cache.  Saves stay in the folder itself. */
static void start_folders_and_log(char *cache, size_t cache_size)
{
   char path[1024];

   mkdir(plat_data_dir(), 0777);
   snprintf(cache, cache_size, "%s/Cache", plat_data_dir());
   mkdir(cache, 0777);
   snprintf(path, sizeof(path), "%s/Logs", plat_data_dir());
   mkdir(path, 0777);
   log_open(path);
}

/* The JIT needs the console to run generated code.  The test runs once; its
 * result is kept.  A marker left behind means it crashed: no JIT then. */
static void test_codegen(const char *cache)
{
   char running[1100], passed[1100];
   FILE *file;

   snprintf(running, sizeof(running), "%s/codetest.running", cache);
   snprintf(passed, sizeof(passed), "%s/codetest.passed", cache);
   if ((file = fopen(passed, "r")))
   {
      fclose(file);
      jit_available = 1;
      return;
   }
   if ((file = fopen(running, "r")))
   {
      fclose(file);
      log_line("code test: skipped, the last one did not finish");
      snprintf(message, sizeof(message), "JIT off: its test crashed last time");
      return;
   }
   if ((file = fopen(running, "w")))
      fclose(file);
   jit_available = plat_test_codegen();
   remove(running);
   log_line("code test: %s", jit_available ? "PASSED" : "FAILED");
   if (jit_available && (file = fopen(passed, "w")))
      fclose(file);
   if (!jit_available)
      snprintf(message, sizeof(message), "JIT off: its test failed");
}

/* Once: can the other cores run generated code?  Only for the log. */
static void test_cores(const char *cache)
{
   char marker[1100];
   FILE *file;

   snprintf(marker, sizeof(marker), "%s/coretest.done", cache);
   if (!jit_available || (file = fopen(marker, "r")))
   {
      if (jit_available)
         fclose(file);
      return;
   }
   /* Written first, so that it can never stop the app from starting twice. */
   if (!(file = fopen(marker, "w")))
      return;
   fclose(file);
   plat_test_cores();
}

/* ---- covers ------------------------------------------------------------ */

/* Its place in covers[], or -1 while it is not there. */
static int cover_of(int game)
{
   int i;
   for (i = 0; i < KEPT_COVERS; i++)
      if (covers[i].used && covers[i].game == game)
      {
         covers[i].used = ++cover_clock;
         return i;
      }
   return -1;
}

static void forget_covers(void)
{
   int i;
   for (i = 0; i < KEPT_COVERS; i++)
      if (covers[i].texture)
         SDL_DestroyTexture(covers[i].texture);
   memset(covers, 0, sizeof(covers));
   cover_asked = -1;
}

static void update_covers(void)
{
   cover_t fresh;

   if (covers_poll(&fresh))
   {
      int i, oldest = 0;
      for (i = 0; i < KEPT_COVERS; i++)
         if (covers[i].used < covers[oldest].used)
            oldest = i;
      if (fresh.note[0])
         log_line("%s: %s", labels[fresh.game], fresh.note);
      if (covers[oldest].texture)
         SDL_DestroyTexture(covers[oldest].texture);
      covers[oldest].texture = NULL;
      covers[oldest].game = fresh.game;
      covers[oldest].used = ++cover_clock;
      if (fresh.pixels)
      {
         SDL_Texture *t = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888,
               SDL_TEXTUREACCESS_STATIC, fresh.w, fresh.h);
         if (t)
         {
            if (fresh.w > 64 && fresh.h > 64)
               ui_round_picture(fresh.pixels, fresh.w, fresh.h, X(16));
            SDL_UpdateTexture(t, NULL, fresh.pixels, fresh.w * 4);
            SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
         }
         covers[oldest].texture = t;
         covers[oldest].w = fresh.w;
         covers[oldest].h = fresh.h;
         free(fresh.pixels);
      }
   }
   if (game_count && selected != cover_asked && cover_of(selected) < 0)
   {
      const struct game_info *info = games_db_find(games[selected]);
      covers_want(selected, games[selected], info ? info->art : NULL);
      cover_asked = selected;
   }
}

/* ---- drawing ----------------------------------------------------------- */

/* A red button; the chosen one is a little larger, with a bright edge. */
static void button(const char *label, int x, int y, int w, int h, int radius,
                   int chosen)
{
   if (chosen)
   {
      ui_round(x - 3, y - 3, w + 6, h + 6, radius + 3, UI_BRIGHT);
      ui_round(x + 2, y + 2, w - 4, h - 4, radius - 2, UI_RED);
   }
   else
      ui_round(x, y, w, h, radius, UI_RED);
   ui_text(label, TEXT_LARGE, x + w / 2, y + h / 2, w - 20, UI_WHITE);
}

/* ---- "Display Options", at every start ---- */

static void draw_gamepad(int x, int y, int w, int h, int radius, int stick)
{
   ui_round(x, y, w, h, radius, UI_RED);
   ui_box(x + w * 73 / 343, y + h * 34 / 180, w * 197 / 343, h * 111 / 180,
          UI_DARK_RED, 255);
   ui_disc(x + w * 38 / 343, y + h * 41 / 180, stick, UI_DARK_RED);
   ui_disc(x + w * 305 / 343, y + h * 41 / 180, stick, UI_DARK_RED);
}

static void draw_tv(int x, int y)
{
   ui_round(x + X(104), y + Y(205), X(137), Y(44), Y(17), UI_RED);
   ui_round(x, y, X(343), Y(219), X(30), UI_RED);
   ui_box(x + X(27), y + Y(28), X(289), Y(163), UI_DARK_RED, 255);
}

static void draw_display_options(void)
{
   static const char *const title[3] = { "Wii U Gamepad", "TV", "TV + Gamepad" };
   static const int left[3] = { 38, 495, 951 };
   int i;

   ui_clear(UI_BACK);
   ui_text("Display Options:", TEXT_LARGE, SCREEN_W / 2, Y(40), SCREEN_W,
           UI_WHITE);
   for (i = 0; i < 3; i++)
   {
      int x = X(left[i]), y = Y(87), w = X(408), h = Y(686);
      if (i == display_choice)
         ui_round(x - 5, y - 5, w + 10, h + 10, X(45) + 5, UI_BRIGHT);
      ui_round(x, y, w, h, X(45), UI_PANEL);
      ui_text(title[i], TEXT_LARGE, x + w / 2, Y(143), w - 10, UI_WHITE);
   }
   draw_gamepad(X(71), Y(306), X(343), Y(179), X(45), X(20));
   draw_tv(X(528), Y(286));
   draw_tv(X(996), Y(286));
   ui_round(X(970), Y(436), X(217), Y(115), X(27), UI_BLACK);
   draw_gamepad(X(973), Y(439), X(211), Y(109), X(25), X(12));
}

static void update_display_options(uint32_t pressed)
{
   static const char *const name[3] = { "GamePad", "TV", "TV and GamePad" };
   if (pressed & PAD_LEFT)
      display_choice = (display_choice + 2) % 3;
   if (pressed & PAD_RIGHT)
      display_choice = (display_choice + 1) % 3;
   if (pressed & PAD_A)
   {
      /* Every choice shows the same on both screens for now. */
      log_line("display option: %s", name[display_choice]);
      state = STATE_LIST;
   }
}

/* ---- the game list ---- */

static void draw_cover(int x, int y, int w, int h)
{
   int i = cover_of(selected);
   SDL_Rect to;

   if (i >= 0 && covers[i].texture)
   {
      to.w = covers[i].w;
      to.h = covers[i].h;
      to.x = x + (w - to.w) / 2;
      to.y = y + (h - to.h) / 2;
      SDL_RenderCopy(renderer, covers[i].texture, NULL, &to);
      return;
   }
   ui_round(x, y, w, h, X(16), UI_WHITE);
   ui_text_block(i < 0 ? "Looking for the cover" : "No cover",
                 TEXT_SMALL, x + w / 2, y + h / 2, w - 24, 4, 24, UI_BLACK);
}

static void draw_info(int x, int y, int w, int h)
{
   const struct game_info *info = games_db_find(games[selected]);
   char line[64];
   int lines;

   ui_round(x, y, w, h, X(24), UI_RED);
   lines = ui_text_block(info ? info->title : labels[selected], TEXT_SMALL,
                         x + w / 2, y + 36, w - 20, 3, 20, UI_WHITE);
   ui_text_block(info ? info->about : "No description for this game.",
                 TEXT_SMALL, x + w / 2, y + 156 + (lines > 2 ? 10 : 0), w - 20,
                 7, 24, UI_WHITE);
   snprintf(line, sizeof(line), "Type: %s",
            is_disc(games[selected]) ? "Jaguar CD" : "Jag. Cart");
   ui_text_left(line, TEXT_SMALL, x + 12, y + h - 82, UI_WHITE);
   snprintf(line, sizeof(line), "Genre: %s", info ? info->genre : "Unknown");
   ui_text_left(line, TEXT_SMALL, x + 12, y + h - 56, UI_WHITE);
   /* "Prototype" and "Homebrew" have no date, and would not fit after it. */
   if (info && (info->year[0] < '0' || info->year[0] > '9'))
      snprintf(line, sizeof(line), "Release: %s", info->year);
   else
      snprintf(line, sizeof(line), "Release Date: %s",
               info ? info->year : "?");
   ui_text_left(line, TEXT_SMALL, x + 12, y + h - 30, UI_WHITE);
}

static void draw_list(void)
{
   int i, panel_y = Y(90), panel_h = Y(685);

   ui_clear(UI_BACK);
   ui_box(0, 0, SCREEN_W, Y(70), UI_RED, 255);
   ui_text_left("Virtual Jaguar U", TEXT_LARGE, X(12), Y(32), UI_WHITE);
   ui_text_left(VERSION, TEXT_LARGE,
                SCREEN_W - X(12) - (int)strlen(VERSION) * TEXT_LARGE, Y(32),
                UI_WHITE);
   ui_round(X(15), panel_y, X(677), panel_h, X(54), UI_PANEL);
   ui_round(X(709), panel_y, X(677), panel_h, X(54), UI_PANEL);

   if (!game_count)
   {
      ui_text("No games found", TEXT_LARGE, X(353), Y(390), X(640), UI_WHITE);
      ui_text("Put them in sd:/roms/jaguar", TEXT_SMALL, X(353), Y(430),
              X(640), UI_WHITE);
   }
   for (i = scroll_top; i < game_count && i < scroll_top + ROWS_VISIBLE; i++)
      button(labels[i], X(35), Y(103) + (i - scroll_top) * ROW_STEP, X(637),
             Y(68), X(18), i == selected && !on_settings);
   if (game_count > ROWS_VISIBLE)
   {
      int top = Y(103), track = ROW_STEP * ROWS_VISIBLE - Y(12);
      int thumb = track * ROWS_VISIBLE / game_count;
      if (thumb < 24)
         thumb = 24;
      ui_round(X(679), top + (track - thumb) * scroll_top /
               (game_count - ROWS_VISIBLE), 6, thumb, 3, UI_RED);
   }
   if (game_count)
   {
      draw_cover(X(752), Y(126), X(246), Y(383));
      draw_info(X(1018), Y(126), X(344), Y(383));
   }
   if (message[0])
      ui_text_block(message, TEXT_SMALL, X(1047), Y(612), X(620), 3, 24,
                    UI_WHITE);
   button("Settings", X(887), Y(714), X(321), Y(50), X(14), on_settings);
}

static void draw_game(void)
{
   SDL_Rect src, dst;

   SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
   SDL_RenderClear(renderer);
   if (!frame_texture)
      return;
   src.x = 0;
   src.y = 0;
   src.w = (int)frame_w;
   src.h = (int)frame_h;
   dst.w = SCREEN_H * 4 / 3;
   dst.h = SCREEN_H;
   dst.x = (SCREEN_W - dst.w) / 2;
   dst.y = 0;
   SDL_RenderCopy(renderer, frame_texture, &src, &dst);
}

static void draw_pause(void)
{
   static const char *const label[3] = {
      "Resume", "Back to game list", "Quit Virtual Jaguar"
   };
   char speed[64];
   int i;

   draw_game();
   ui_box(0, 0, SCREEN_W, SCREEN_H, UI_BLACK, 150);
   ui_round(340, 190, 600, 340, 48, UI_PANEL);
   for (i = 0; i < 3; i++)
      button(label[i], 370, 220 + i * ROW_STEP, 540, Y(68), X(18),
             i == pause_choice);
   snprintf(speed, sizeof(speed), "Speed: %.1f of %.0f FPS", measured_fps,
            core_fps);
   ui_text(speed, TEXT_SMALL, SCREEN_W / 2, 480, 560, UI_WHITE);
}

/* ---- input ------------------------------------------------------------- */

/* Newly pressed buttons, with key repeat for up and down. */
static uint32_t pressed_buttons(void)
{
   static uint32_t previous;
   static Uint32 repeat_at;
   uint32_t pressed = buttons & ~previous;
   uint32_t direction = buttons & (PAD_UP | PAD_DOWN);
   Uint32 now = SDL_GetTicks();

   if (pressed & (PAD_UP | PAD_DOWN))
      repeat_at = now + 350;
   else if (direction && SDL_TICKS_PASSED(now, repeat_at))
   {
      pressed |= direction;
      repeat_at = now + 90;
   }
   previous = buttons;
   return pressed;
}

static void update_list(uint32_t pressed)
{
   if (pressed)
      message[0] = '\0';
   if (pressed & (PAD_LEFT | PAD_RIGHT))
      on_settings = (pressed & PAD_RIGHT) != 0;
   if (on_settings)
   {
      if (pressed & PAD_A)
         snprintf(message, sizeof(message),
                  "Settings will come in the next version");
      return;
   }
   if (!game_count)
      return;
   if (pressed & PAD_UP)
      selected = (selected + game_count - 1) % game_count;
   if (pressed & PAD_DOWN)
      selected = (selected + 1) % game_count;
   if (selected < scroll_top)
      scroll_top = selected;
   if (selected >= scroll_top + ROWS_VISIBLE)
      scroll_top = selected - ROWS_VISIBLE + 1;
   if (pressed & PAD_A)
   {
      covers_pause(1);
      if (start_game(games[selected]))
      {
         state = STATE_GAME;
         plat_home_overlay(0);
      }
      else
      {
         covers_pause(0);
         cover_asked = -1;
         snprintf(message, sizeof(message), "Could not load that game");
      }
   }
}

static void update_pause(uint32_t pressed)
{
   int resume = (pressed & (PAD_B | PAD_HOME)) != 0;

   if (pressed & PAD_UP)
      pause_choice = (pause_choice + 2) % 3;
   if (pressed & PAD_DOWN)
      pause_choice = (pause_choice + 1) % 3;
   if (pressed & PAD_A)
   {
      if (pause_choice == 0)
         resume = 1;
      else if (pause_choice == 1)
      {
         stop_game();
         covers_pause(0);
         cover_asked = -1;
         state = STATE_LIST;
         plat_home_overlay(1);
         return;
      }
      else
      {
         stop_game();
         state = STATE_QUITTING;
         plat_quit_to_system();
         return;
      }
   }
   if (resume)
   {
      log_line("resumed");
      log_game_start(core_fps);
      state = STATE_GAME;
      if (audio_device)
         SDL_PauseAudioDevice(audio_device, 0);
   }
}

/* ---- crashes ----------------------------------------------------------- */

/* Nothing about the emulator can be trusted now.  Keep the report, let go of
 * the SD card and go back to the Wii U Menu instead of freezing. */
static void crash_landing(const char *what)
{
   SDL_Event event;

   log_crash(plat_data_dir(), what);
   plat_home_overlay(1);
   plat_quit_to_system();
   for (;;)
   {
      while (SDL_PollEvent(&event))
         if (event.type == SDL_QUIT)
         {
            plat_shutdown();
            SDL_Quit();
            _Exit(0);
         }
      SDL_Delay(16);
   }
}

/* ---- main -------------------------------------------------------------- */

int main(int argc, char **argv)
{
   SDL_Window *window;
   SDL_AudioSpec want;
   char cache_dir[1024], covers_dir[1024];
   int running = 1, foreground = 1;
   int frames = 0, i;
   Uint64 frequency, next_frame, fps_start;

   (void)argc;
   (void)argv;

   if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO) != 0 || TTF_Init() != 0)
      return 1;
   plat_init();
   start_folders_and_log(cache_dir, sizeof(cache_dir));

   window = SDL_CreateWindow("Virtual Jaguar", SDL_WINDOWPOS_UNDEFINED,
         SDL_WINDOWPOS_UNDEFINED, SCREEN_W, SCREEN_H, 0);
   renderer = window ? SDL_CreateRenderer(window, -1, 0) : NULL;
   if (!renderer)
   {
      log_line("no renderer: %s", SDL_GetError());
      return 1;
   }
   SDL_RenderSetLogicalSize(renderer, SCREEN_W, SCREEN_H);
   SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
   if (!ui_start(renderer))
      log_line("no font: %s", TTF_GetError());

   memset(&want, 0, sizeof(want));
   want.freq = 48000;
   want.format = AUDIO_S16SYS;
   want.channels = 2;
   want.samples = 1024;
   audio_device = SDL_OpenAudioDevice(NULL, 0, &want, NULL, 0);
   if (!audio_device)
      log_line("no audio: %s", SDL_GetError());

   plat_catch_crashes(crash_landing);
   test_codegen(cache_dir);
   test_cores(cache_dir);
   scan_games();
   log_line("%d games in %s", game_count, plat_rom_dir());
   snprintf(covers_dir, sizeof(covers_dir), "%s/covers", plat_data_dir());
   mkdir(covers_dir, 0777);
   covers_start(covers_dir, X(246), Y(383));
   plat_home_overlay(1);

   frequency = SDL_GetPerformanceFrequency();
   next_frame = fps_start = SDL_GetPerformanceCounter();

   while (running)
   {
      SDL_Event event;
      uint32_t pressed;
      Uint64 now;

      while (SDL_PollEvent(&event))
      {
         if (event.type == SDL_QUIT)
            running = 0;
         else if (event.type == SDL_APP_WILLENTERBACKGROUND)
         {
            log_line("left the foreground");
            write_save();
            log_flush();
            foreground = 0;
         }
         else if (event.type == SDL_APP_DIDENTERFOREGROUND)
         {
            log_line("back in the foreground");
            foreground = 1;
         }
      }
      if (!running)
         break;
      if (!foreground || state == STATE_QUITTING)
      {
         SDL_Delay(16);
         continue;
      }

      buttons = plat_buttons();
      pressed = pressed_buttons();
      if (state == STATE_GAME && pressed)
         log_line("buttons held 0x%05x", (unsigned)buttons);

      if (state == STATE_DISPLAY)
         update_display_options(pressed);
      else if (state == STATE_LIST)
         update_list(pressed);
      else if (state == STATE_PAUSE)
         update_pause(pressed);
      else if (pressed & PAD_HOME)
      {
         state = STATE_PAUSE;
         pause_choice = 0;
         log_line("paused with HOME");
         write_save();
         log_flush();
         if (audio_device)
            SDL_PauseAudioDevice(audio_device, 1);
      }
      if (state == STATE_QUITTING)
         continue;

      if (state == STATE_GAME)
      {
         log_frame_t timing;
         Uint64 t0, t1, t2;

         t0 = SDL_GetPerformanceCounter();
         retro_run();
         t1 = SDL_GetPerformanceCounter();
         draw_game();
         t2 = SDL_GetPerformanceCounter();
         SDL_RenderPresent(renderer);
         timing.run = t1 - t0;
         timing.draw = t2 - t1;
         timing.present = SDL_GetPerformanceCounter() - t2;
         log_frame(&timing);
         frames++;
      }
      else
      {
         if (state == STATE_PAUSE)
            draw_pause();
         else if (state == STATE_DISPLAY)
            draw_display_options();
         else
         {
            update_covers();
            draw_list();
         }
         SDL_RenderPresent(renderer);
      }

      /* Run at the console's field rate (60 Hz, or 50 for PAL); menus at 60. */
      next_frame += (Uint64)(frequency /
            (state == STATE_GAME ? core_fps : 60.0));
      now = SDL_GetPerformanceCounter();
      if (next_frame > now)
         SDL_Delay((Uint32)((next_frame - now) * 1000 / frequency));
      else
         next_frame = now;

      if (state != STATE_GAME)
      {
         frames = 0;
         fps_start = now;
      }
      else if (now - fps_start >= frequency)
      {
         measured_fps = (double)frames * frequency / (now - fps_start);
         frames = 0;
         fps_start = now;
      }
   }

   stop_game();
   covers_stop();
   forget_covers();
   for (i = 0; i < game_count; i++)
   {
      free(games[i]);
      free(labels[i]);
   }
   if (frame_texture)
      SDL_DestroyTexture(frame_texture);
   if (audio_device)
      SDL_CloseAudioDevice(audio_device);
   ui_stop();
   SDL_DestroyRenderer(renderer);
   SDL_DestroyWindow(window);
   log_close();
   plat_shutdown();              /* last: it lets go of the SD card */
   TTF_Quit();
   SDL_Quit();
   return 0;
}
