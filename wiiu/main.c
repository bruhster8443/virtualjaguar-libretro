/* Virtual Jaguar for Wii U: a small frontend around the libretro core. */
#include "covers.h"
#include "crt.h"
#include "games_db.h"
#include "menu.h"
#include "platform.h"
#include "settings.h"
#include "ui.h"
#include "joystick.h"
#include "libretro.h"
#include "logger.h"

#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#define VERSION      "v0.9.0"
#define SCREEN_W     1280
#define SCREEN_H     720
#define MAX_GAMES    512
#define KEPT_COVERS  16

#define X(v)         UI_X(v)
#define Y(v)         UI_Y(v)
#define ROW_STEP     Y(80)
#define ROWS_VISIBLE 8

enum
{
   STATE_DISPLAY, STATE_LIST, STATE_GAME, STATE_PAUSE, STATE_SETTINGS,
   STATE_QUITTING
};
enum { PAUSE_RESUME, PAUSE_LIST, PAUSE_EXIT, PAUSE_SETTINGS };

static SDL_Renderer *renderer;
static SDL_Texture *frame_texture;
static SDL_Texture *large_texture;    /* the upscaled picture */
static int large_w, large_h;
/* The GamePad's own picture, while it is the number pad. */
static SDL_Window *pad_window;
static SDL_Renderer *pad_renderer;
static int pad_failed, pad_redraw;
static SDL_AudioDeviceID audio_device;

static char *games[MAX_GAMES];
static char *labels[MAX_GAMES];       /* as the list shows them */
static int display_choice;
static int screens_shown = -1;        /* the display mode now in effect */
static struct touch touch;
static int settings_from;             /* the state to go back to */
static struct settings before;        /* as they were on opening the menu */
static int options_changed;
static int skipping;                  /* this frame will not be shown */
static int scan;                      /* counts scans of the game folder */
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
static uint32_t menu_press;           /* still held from a menu */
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
         else if (!strcmp(var->key, "virtualjaguar_usefastblitter"))
            var->value = settings.fast_blitter ? "enabled" : "disabled";
         else if (!strcmp(var->key, "virtualjaguar_pal"))
            var->value = settings.pal ? "enabled" : "disabled";
         else
            return false;
         return true;
      }
      case RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE:
         *(int *)data = RETRO_AV_ENABLE_AUDIO
                        | (skipping ? 0 : RETRO_AV_ENABLE_VIDEO);
         return true;
      case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE:
         *(bool *)data = options_changed != 0;
         options_changed = 0;
         return true;
      default:
         return false;
   }
}

static void video_refresh(const void *data, unsigned w, unsigned h, size_t pitch)
{
   SDL_Rect rect;
   Uint64 start;

   log_video(w, h, !data || skipping);
   if (skipping || !data || !w || !h)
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

   if (!audio_device || !settings.audio)
      return;
   queued = SDL_GetQueuedAudioSize(audio_device);
   full = queued >= 48000 / 8 * 4;
   log_audio(queued, full);
   if (full)
      return;
   if (settings.volume >= 100)
   {
      SDL_QueueAudio(audio_device, data, (Uint32)(frames * 4));
      return;
   }
   while (frames)
   {
      int16_t quiet[512];
      size_t n = frames < 256 ? frames : 256, i;
      for (i = 0; i < n * 2; i++)
         quiet[i] = (int16_t)(data[i] * settings.volume / 100);
      SDL_QueueAudio(audio_device, quiet, (Uint32)(n * 4));
      data += n * 2;
      frames -= n;
   }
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

/* The pad goes straight to the core; see jaguar_buttons(). */
static int16_t input_state(unsigned port, unsigned device, unsigned index,
                           unsigned id)
{
   (void)port;
   (void)device;
   (void)index;
   (void)id;
   return 0;
}

/* ---- games ------------------------------------------------------------- */

static void game_folder(char *out, size_t size)
{
   snprintf(out, size, "%s%s%s", plat_sd_root(),
            settings.game_folder[0] ? "/" : "", settings.game_folder);
}

/* Makes the folder, and those around it, if they are not there. */
static void make_game_folder(void)
{
   char path[1024], *p;

   game_folder(path, sizeof(path));
   for (p = path + strlen(plat_sd_root()) + 1; settings.game_folder[0]; p++)
      if (*p == '/' || !*p)
      {
         char was = *p;
         *p = '\0';
         mkdir(path, 0777);
         if (!(*p = was))
            break;
      }
}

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
   char same[MAX_GAMES] = { 0 };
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
   char path[1024];
   DIR *dir;
   struct dirent *entry;
   int i, kept = 0;
   char *track[MAX_GAMES];
   int tracks = 0;

   for (i = 0; i < game_count; i++)
   {
      free(games[i]);
      free(labels[i]);
   }
   game_count = selected = scroll_top = 0;
   scan++;
   make_game_folder();
   game_folder(path, sizeof(path));
   if (!(dir = opendir(path)))
   {
      log_line("could not open %s", path);
      return;
   }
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
   log_line("%d games in %s", game_count, path);
}

static void play_audio(int on)
{
   if (!audio_device)
      return;
   SDL_PauseAudioDevice(audio_device, !on || !settings.audio);
   if (!settings.audio)
      SDL_ClearQueuedAudio(audio_device);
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
   char folder[1024], path[1400];
   const char *dot = strrchr(name, '.');
   int jit = jit_available && settings.jit && !(buttons & PAD_ZL);
   int second = settings.second_core && !(buttons & PAD_ZR);

   game_folder(folder, sizeof(folder));
   snprintf(path, sizeof(path), "%s/%s", folder, name);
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
   /* Holding ZL while picking a game runs it without the JIT, to compare;
    * likewise ZR and the second core. */
   plat_jit(jit);
   log_line("jit: %s", jit_available ? jit ? "on" : "off" : "not available");
   plat_line_thread(second);
   log_line("drawing on a second core: %s", second ? "on" : "off");
   joypadDirectOn = true;
   joypadDirect = 0;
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
   play_audio(1);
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

   /* Each scan has numbers of its own, so that a cover still on its way when
    * the folder changes is not taken for another game's. */
   while (covers_poll(&fresh))
   {
      int i, oldest = 0;
      if (fresh.game / MAX_GAMES != scan)
      {
         free(fresh.pixels);
         continue;
      }
      fresh.game %= MAX_GAMES;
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
      covers_want(scan * MAX_GAMES + selected, games[selected],
                  info && settings.download_covers ? info->art : NULL);
      cover_asked = selected;
   }
}

/* ---- drawing ----------------------------------------------------------- */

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

/* Turns a screen off if the display mode leaves it out.  The system turns
 * both on again whenever the app is left. */
static void show_screens(int display)
{
   screens_shown = display;
   plat_screens(display != DISPLAY_GAMEPAD, display != DISPLAY_TV);
}

static void update_display_options(uint32_t pressed)
{
   static const int left[3] = { 38, 495, 951 };
   int i, chosen = (pressed & PAD_A) != 0;

   if (pressed & PAD_LEFT)
      display_choice = (display_choice + 2) % 3;
   if (pressed & PAD_RIGHT)
      display_choice = (display_choice + 1) % 3;
   for (i = 0; i < 3; i++)
      if (touched(&touch, X(left[i]), Y(87), X(408), Y(686)))
      {
         display_choice = i;
         chosen = 1;
      }
   if (chosen)
   {
      settings.display = display_choice;
      settings_save();
      log_line("display mode: %s", display_name(display_choice));
      show_screens(display_choice);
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
   char where[300];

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
      snprintf(where, sizeof(where), "Put them in SD/%s", settings.game_folder);
      ui_text(where, TEXT_SMALL, X(353), Y(430), X(640), UI_WHITE);
   }
   for (i = scroll_top; i < game_count && i < scroll_top + ROWS_VISIBLE; i++)
      ui_button(labels[i], TEXT_LARGE, X(35), Y(103) + (i - scroll_top) * ROW_STEP, X(637),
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
   ui_button("Settings", TEXT_LARGE, X(887), Y(714), X(321), Y(50), X(14), on_settings);
}

/* ---- the game ---- */

/* The GPU draws the picture at 2x or 3x first and then fits that to the
 * screen, which evens out the pixels' sizes. */
static SDL_Texture *upscale(SDL_Rect *src)
{
   int scale = settings.upscale > max_upscale() ? max_upscale()
                                                : settings.upscale;
   int w = src->w * scale, h = src->h * scale;
   SDL_Rect to;

   if (scale <= 1)
      return frame_texture;
   /* The texture is RGBA because that is how the GPU writes it.  SDL reads the
    * other orders through a swizzle that does not exist for writing. */
   if (w > large_w || h > large_h)
   {
      if (large_texture)
         SDL_DestroyTexture(large_texture);
      large_w = w > large_w ? w : large_w;
      large_h = h > large_h ? h : large_h;
      large_texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA8888,
            SDL_TEXTUREACCESS_TARGET, large_w, large_h);
      if (!large_texture)
      {
         log_line("no upscaling: %s", SDL_GetError());
         settings.upscale = 1;
         large_w = large_h = 0;
         return frame_texture;
      }
      SDL_SetTextureBlendMode(large_texture, SDL_BLENDMODE_NONE);
      SDL_SetTextureScaleMode(large_texture, SDL_ScaleModeLinear);
   }
   if (SDL_SetRenderTarget(renderer, large_texture) != 0)
      return frame_texture;
   to.x = 0;
   to.y = 0;
   to.w = w;
   to.h = h;
   SDL_RenderCopy(renderer, frame_texture, src, &to);
   SDL_SetRenderTarget(renderer, NULL);
   *src = to;
   return large_texture;
}

static void draw_game(void)
{
   SDL_Rect src, dst;
   SDL_Texture *picture;
   SDL_ScaleMode mode = settings.smooth || settings.filter
                        ? SDL_ScaleModeLinear : SDL_ScaleModeNearest;
   SDL_ScaleMode now;

   SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
   if (!frame_texture)
   {
      SDL_RenderClear(renderer);
      return;
   }
   if (SDL_GetTextureScaleMode(frame_texture, &now) == 0 && now != mode)
      SDL_SetTextureScaleMode(frame_texture, mode);
   src.x = 0;
   src.y = 0;
   src.w = (int)frame_w;
   src.h = (int)frame_h;
   picture = upscale(&src);
   SDL_RenderClear(renderer);
   dst.w = settings.stretch ? SCREEN_W : SCREEN_H * 4 / 3;
   dst.h = SCREEN_H;
   dst.x = (SCREEN_W - dst.w) / 2;
   dst.y = 0;
   if (!settings.filter || !crt_draw(renderer, picture, &src, (int)frame_h, &dst,
                                     settings.filter == FILTER_CURVED))
      SDL_RenderCopy(renderer, picture, &src, &dst);
   if (settings.show_fps && state == STATE_GAME)
   {
      char text[32];
      snprintf(text, sizeof(text), "%.0f FPS", measured_fps);
      ui_box(0, 0, (int)strlen(text) * TEXT_SMALL + 16, 28, UI_BLACK, 255);
      ui_text_left(text, TEXT_SMALL, 8, 15, UI_WHITE);
   }
}

/* ---- the pause menu ---- */

/* With the number pad on the GamePad, its Settings button is there. */
static int pause_items(int *item)
{
   int n = 0;
   if (screens_shown != DISPLAY_BOTH || pad_failed)
      item[n++] = PAUSE_RESUME;
   item[n++] = PAUSE_LIST;
   item[n++] = PAUSE_EXIT;
   if (screens_shown != DISPLAY_BOTH || pad_failed)
      item[n++] = PAUSE_SETTINGS;
   return n;
}

static SDL_Rect pause_place(const int *item, int n, int i)
{
   SDL_Rect at;
   int top = (SCREEN_H - (n * ROW_STEP + 100)) / 2;
   at.w = item[i] == PAUSE_SETTINGS ? 260 : 540;
   at.h = item[i] == PAUSE_SETTINGS ? Y(50) : Y(68);
   at.x = (SCREEN_W - at.w) / 2;
   at.y = top + 30 + i * ROW_STEP + (item[i] == PAUSE_SETTINGS ? 6 : 0);
   return at;
}

static void draw_pause(void)
{
   static const char *const label[4] = {
      "Resume", "Return to Gamelist", "Exit VirtualJaguar U", "Settings"
   };
   char speed[64];
   int i, item[4], n = pause_items(item), h = n * ROW_STEP + 100;
   int top = (SCREEN_H - h) / 2;

   draw_game();
   ui_box(0, 0, SCREEN_W, SCREEN_H, UI_BLACK, 150);
   ui_round(340, top, 600, h, 48, UI_PANEL);
   for (i = 0; i < n; i++)
   {
      SDL_Rect at = pause_place(item, n, i);
      ui_button(label[item[i]], item[i] == PAUSE_SETTINGS ? TEXT_SMALL
                : TEXT_LARGE, at.x, at.y, at.w, at.h, X(18), i == pause_choice);
   }
   snprintf(speed, sizeof(speed), "FPS: %.0f of %.0f   B: Resume",
            measured_fps, core_fps);
   ui_text(speed, TEXT_SMALL, SCREEN_W / 2, top + h - 38, 560, UI_WHITE);
}

/* ---- the number pad, on the GamePad ---- */

static const int number_key[12] = {
   BUTTON_1, BUTTON_2, BUTTON_3, BUTTON_4, BUTTON_5, BUTTON_6,
   BUTTON_7, BUTTON_8, BUTTON_9, BUTTON_s, BUTTON_0, BUTTON_d
};

static SDL_Rect number_place(int i)
{
   static const int x[3] = { 172, 538, 905 }, y[4] = { 101, 253, 404, 560 };
   SDL_Rect at;
   at.x = X(x[i % 3]);
   at.y = Y(y[i / 3]);
   at.w = X(327);
   at.h = Y(126);
   return at;
}

/* The key being touched, or -1.  Sliding from one to another works. */
static int number_touched(void)
{
   int i;
   if (!touch.held)
      return -1;
   for (i = 0; i < 12; i++)
   {
      SDL_Rect at = number_place(i);
      if (touch.x >= at.x && touch.x < at.x + at.w && touch.y >= at.y
          && touch.y < at.y + at.h)
         return i;
   }
   return -1;
}

static void draw_number_pad(int held)
{
   static const char *const label[12] = {
      "1", "2", "3", "4", "5", "6", "7", "8", "9", "\xE2\x98\x85", "0", "#"
   };
   char speed[48];
   int i;

   ui_use(pad_renderer);
   ui_clear(UI_BACK);
   ui_round(X(498), Y(10), X(408), Y(80), X(18), UI_RED);
   ui_text("Number-Pad", TEXT_LARGE, X(702), Y(50), X(400), UI_WHITE);
   for (i = 0; i < 12; i++)
   {
      SDL_Rect at = number_place(i);
      if (i == held)                        /* lit up */
      {
         ui_round(at.x - 5, at.y - 5, at.w + 10, at.h + 10, X(18) + 5, UI_WHITE);
         ui_round(at.x, at.y, at.w, at.h, X(18), UI_LIT);
         ui_text(label[i], TEXT_HUGE, at.x + at.w / 2, at.y + at.h / 2, at.w,
                 UI_WHITE);
      }
      else
         ui_button(label[i], TEXT_HUGE, at.x, at.y, at.w, at.h, X(18), 0);
   }
   snprintf(speed, sizeof(speed), "FPS: %.0f of %.0f", measured_fps, core_fps);
   ui_text_left(speed, TEXT_LARGE, X(20), Y(742), UI_WHITE);
   ui_button("Settings", TEXT_LARGE, X(905), Y(702), X(327), Y(79), X(18), 0);
   ui_use(renderer);
}

/* Once it is needed.  Without it the GamePad shows the same as the TV. */
static void start_number_pad(void)
{
   pad_redraw = 1;
   if (pad_renderer || pad_failed)
      return;
   pad_window = SDL_CreateWindow("Number-Pad", SDL_WINDOWPOS_UNDEFINED,
         SDL_WINDOWPOS_UNDEFINED, SCREEN_W, SCREEN_H, plat_pad_window_flags());
   if (pad_window)
      pad_renderer = SDL_CreateRenderer(pad_window, -1, 0);
   if (!pad_renderer)
   {
      log_line("no number pad: %s", SDL_GetError());
      if (pad_window)
         SDL_DestroyWindow(pad_window);
      pad_window = NULL;
      pad_failed = 1;
      return;
   }
   SDL_RenderSetLogicalSize(pad_renderer, SCREEN_W, SCREEN_H);
   SDL_SetRenderDrawBlendMode(pad_renderer, SDL_BLENDMODE_BLEND);
   if (!ui_start(pad_renderer))
      log_line("no font for the number pad");
   ui_use(renderer);
}

static int number_pad_on(void)
{
   return state == STATE_GAME && screens_shown == DISPLAY_BOTH && pad_renderer;
}

/* What is drawn goes to both screens, or only to the TV if the GamePad has the
 * number pad. */
static void present(void)
{
   static int held = -1;
   static double fps;
   static Uint32 lit_until;

   plat_gamepad_gets(!number_pad_on());
   SDL_RenderPresent(renderer);
   plat_gamepad_gets(1);
   if (number_pad_on())
   {
      int now = number_touched();
      /* Even the quickest tap lights its key long enough to be seen. */
      if (now >= 0)
         lit_until = SDL_GetTicks() + 120;
      else if (held >= 0 && !SDL_TICKS_PASSED(SDL_GetTicks(), lit_until))
         now = held;
      if (pad_redraw || now != held || fps != measured_fps)
         draw_number_pad(now);
      pad_redraw = 0;
      held = now;
      fps = measured_fps;
      SDL_RenderPresent(pad_renderer);
   }
   plat_swap();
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

/* The touch screen; what counts as a tap is decided by touched(). */
static void update_touch(void)
{
   int x = touch.x, y = touch.y;
   /* With only the TV on, nobody means to touch the dark screen. */
   int held = plat_touch(&x, &y) && screens_shown != DISPLAY_TV;

   touch.began = held && !touch.held;
   touch.ended = !held && touch.held;
   touch.held = held;
   if (!held)
      return;
   touch.x = x;
   touch.y = y;
   if (touch.began)
   {
      touch.start_x = x;
      touch.start_y = y;
      touch.dragged = 0;
   }
   else if (abs(x - touch.start_x) > 24 || abs(y - touch.start_y) > 24)
      touch.dragged = 1;
}

/* The Jaguar buttons held, one bit each. */
static uint32_t jaguar_buttons(void)
{
   const uint32_t *bind = settings.bind[settings.pad_type];
   uint32_t out = 0;
   int i;
   menu_press &= buttons;
   for (i = 0; i < JAG_BUTTONS; i++)
      if (buttons & ~menu_press & bind[i])
         out |= 1u << i;
   if (number_pad_on() && (i = number_touched()) >= 0)
      out |= 1u << number_key[i];
   return out;
}

static void pause_game(const char *how)
{
   state = STATE_PAUSE;
   pause_choice = 0;
   log_line("paused with %s", how);
   write_save();
   log_flush();
   play_audio(0);
}

static void resume_game(void)
{
   log_line("resumed");
   log_game_start(core_fps);
   state = STATE_GAME;
   menu_press = buttons;
   if (screens_shown == DISPLAY_BOTH)
      start_number_pad();
   play_audio(1);
}

static void open_settings(int from)
{
   settings_from = from;
   before = settings;
   state = STATE_SETTINGS;
   plat_home_overlay(0);         /* HOME belongs to the menu there */
   menu_open(core_loaded);
}

/* Puts what was changed into effect. */
static void close_settings(void)
{
   log_line("settings: %s, upscaling %dx%s%s%s, sound %d%%, jit %d, second core "
            "%d, fast blitter %d, pal %d, %s, SD/%s",
            display_name(settings.display), settings.upscale,
            settings.smooth ? ", smooth" : "",
            settings.filter == FILTER_CRT ? ", CRT" :
            settings.filter ? ", curved CRT" : "",
            settings.stretch ? ", 16:9" : "",
            settings.audio ? settings.volume : 0, settings.jit,
            settings.second_core, settings.fast_blitter, settings.pal,
            pad_type_name(settings.pad_type), settings.game_folder);
   options_changed = settings.fast_blitter != before.fast_blitter;
   if (settings.display != screens_shown)
      show_screens(settings.display);
   display_choice = settings.display;
   if (strcmp(settings.game_folder, before.game_folder))
   {
      scan_games();
      forget_covers();
   }
   else if (settings.download_covers != before.download_covers)
      forget_covers();
   state = settings_from;
   if (state == STATE_GAME)
      resume_game();
   else if (state == STATE_LIST)
      plat_home_overlay(1);
}

static void update_list(uint32_t pressed)
{
   static int drag_from;
   int i;

   if (pressed || touch.began)
      message[0] = '\0';
   if (touched(&touch, X(887), Y(700), X(321), Y(80)))
   {
      on_settings = 1;
      pressed |= PAD_A;
   }
   if (touch.began)
      drag_from = scroll_top;
   if (touch.held && touch.dragged && touch.start_x < X(692)
       && game_count > ROWS_VISIBLE)
   {
      int at = drag_from + (touch.start_y - touch.y) / ROW_STEP;
      int last = game_count - ROWS_VISIBLE;
      scroll_top = at < 0 ? 0 : at > last ? last : at;
   }
   for (i = scroll_top; i < game_count && i < scroll_top + ROWS_VISIBLE; i++)
      if (touched(&touch, X(35), Y(103) + (i - scroll_top) * ROW_STEP, X(637),
                  Y(68)))
      {
         /* The first tap shows the game, the second starts it. */
         if (i == selected && !on_settings)
            pressed |= PAD_A;
         selected = i;
         on_settings = 0;
      }
   if (pressed & (PAD_LEFT | PAD_RIGHT))
      on_settings = (pressed & PAD_RIGHT) != 0;
   if (on_settings)
   {
      if (pressed & PAD_A)
         open_settings(STATE_LIST);
      return;
   }
   if (!game_count)
      return;
   if (pressed & PAD_UP)
      selected = (selected + game_count - 1) % game_count;
   if (pressed & PAD_DOWN)
      selected = (selected + 1) % game_count;
   if (pressed & (PAD_UP | PAD_DOWN))
   {
      if (selected < scroll_top)
         scroll_top = selected;
      if (selected >= scroll_top + ROWS_VISIBLE)
         scroll_top = selected - ROWS_VISIBLE + 1;
   }
   if (pressed & PAD_A)
   {
      covers_pause(1);
      if (start_game(games[selected]))
      {
         state = STATE_GAME;
         menu_press = buttons;
         plat_home_overlay(0);
         if (screens_shown == DISPLAY_BOTH)
            start_number_pad();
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
   int item[4], n = pause_items(item), i, chosen = -1;

   if (pressed & PAD_UP)
      pause_choice = (pause_choice + n - 1) % n;
   if (pressed & PAD_DOWN)
      pause_choice = (pause_choice + 1) % n;
   if (pressed & PAD_A)
      chosen = item[pause_choice];
   for (i = 0; i < n; i++)
   {
      SDL_Rect at = pause_place(item, n, i);
      if (touched(&touch, at.x, at.y, at.w, at.h))
         chosen = item[pause_choice = i];
   }
   if (pressed & (PAD_B | PAD_HOME))
      chosen = PAUSE_RESUME;
   switch (chosen)
   {
      case PAUSE_RESUME:
         resume_game();
         break;
      case PAUSE_LIST:
         stop_game();
         covers_pause(0);
         cover_asked = -1;
         state = STATE_LIST;
         plat_home_overlay(1);
         break;
      case PAUSE_EXIT:
         stop_game();
         state = STATE_QUITTING;
         plat_quit_to_system();
         break;
      case PAUSE_SETTINGS:
         open_settings(STATE_PAUSE);
         break;
      default:
         break;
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

/* Whether to leave out the next picture.  `behind` is how late the game is, in
 * frames.  The game itself always runs every frame. */
static int skip_next(double behind)
{
   static int in_a_row;
   int most = settings.frameskip;

   if (most == FRAMESKIP_AUTO)
      most = behind >= 2.0 ? 2 : behind >= 0.5 ? 1 : 0;
   if (in_a_row < most)
      in_a_row++;
   else
      in_a_row = 0;
   return in_a_row != 0;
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
   double behind = 0.0;

   (void)argc;
   (void)argv;

   if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO) != 0 || TTF_Init() != 0)
      return 1;
   plat_init();
   start_folders_and_log(cache_dir, sizeof(cache_dir));
   settings_load(plat_data_dir());

   window = SDL_CreateWindow("Virtual Jaguar", SDL_WINDOWPOS_UNDEFINED,
         SDL_WINDOWPOS_UNDEFINED, SCREEN_W, SCREEN_H, plat_window_flags());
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
   snprintf(covers_dir, sizeof(covers_dir), "%s/covers", plat_data_dir());
   mkdir(covers_dir, 0777);
   covers_start(covers_dir, X(246), Y(383));
   plat_home_overlay(1);

   /* Holding any button brings the display options back, in case the mode
    * that was kept shows nothing. */
   display_choice = settings.display;
   for (i = 0; i < 10 && !settings.ask_display; i++)
   {
      if (plat_buttons())
         break;
      SDL_Delay(16);
   }
   if (!settings.ask_display && i == 10)
      state = STATE_LIST;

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
            pad_redraw = 1;
            if (screens_shown >= 0)
               show_screens(screens_shown);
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
      update_touch();
      if (state == STATE_GAME && pressed)
         log_line("buttons held 0x%06x", (unsigned)buttons);

      if (state == STATE_DISPLAY)
         update_display_options(pressed);
      else if (state == STATE_LIST)
         update_list(pressed);
      else if (state == STATE_PAUSE)
         update_pause(pressed);
      else if (state == STATE_SETTINGS)
      {
         if (menu_update(pressed, buttons, &touch))
            close_settings();
      }
      else if (pressed & PAD_HOME)
         pause_game("HOME");
      else if (number_pad_on()
               && touched(&touch, X(905), Y(702), X(327), Y(79)))
      {
         pause_game("the Settings button");
         open_settings(STATE_GAME);
      }
      if (state == STATE_QUITTING)
         continue;

      if (state == STATE_GAME)
      {
         log_frame_t timing;
         Uint64 t0, t1, t2;

         joypadDirect = jaguar_buttons();
         skipping = skip_next(behind);
         t0 = SDL_GetPerformanceCounter();
         retro_run();
         t1 = SDL_GetPerformanceCounter();
         if (!skipping)
            draw_game();
         t2 = SDL_GetPerformanceCounter();
         if (!skipping)
            present();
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
         else if (state == STATE_SETTINGS)
            menu_draw();
         else if (state == STATE_DISPLAY)
            draw_display_options();
         else
         {
            update_covers();
            draw_list();
         }
         present();
         /* Only once there is something to see: SDL turns both on first. */
         if (screens_shown < 0 && state != STATE_DISPLAY)
            show_screens(settings.display);
      }

      /* Run at the console's field rate (60 Hz, or 50 for PAL); menus at 60.
       * A game may make up for slow frames with the quick ones after them, up
       * to three frames' worth. */
      {
         Uint64 period = (Uint64)(frequency /
               (state == STATE_GAME ? core_fps : 60.0));
         Uint64 most = state == STATE_GAME ? 3 * period : 0;

         next_frame += period;
         now = SDL_GetPerformanceCounter();
         behind = 0.0;
         if (next_frame > now)
            SDL_Delay((Uint32)((next_frame - now) * 1000 / frequency));
         else
         {
            if (now - next_frame > most)
               next_frame = now - most;
            behind = (double)(now - next_frame) / period;
         }
      }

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
   crt_stop();
   if (large_texture)
      SDL_DestroyTexture(large_texture);
   if (pad_renderer)
      SDL_DestroyRenderer(pad_renderer);
   if (pad_window)
      SDL_DestroyWindow(pad_window);
   SDL_DestroyRenderer(renderer);
   SDL_DestroyWindow(window);
   log_close();
   plat_shutdown();              /* last: it lets go of the SD card */
   TTF_Quit();
   SDL_Quit();
   return 0;
}
