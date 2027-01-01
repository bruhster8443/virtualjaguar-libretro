/* Virtual Jaguar for Wii U: a small frontend around the libretro core. */
#include "platform.h"
#include "libretro.h"
#include "logger.h"

#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#define SCREEN_W     1280
#define SCREEN_H     720
#define MAX_GAMES    512
#define ROW_X        18
#define ROW_Y        16
#define ROW_H        76
#define ROW_STEP     91
#define ROWS_VISIBLE 7

enum { STATE_LIST, STATE_GAME, STATE_PAUSE, STATE_QUITTING };

static SDL_Renderer *renderer;
static SDL_Texture *frame_texture;
static SDL_AudioDeviceID audio_device;
static TTF_Font *font;

static char *games[MAX_GAMES];
static int game_count, selected, scroll_top, pause_choice;
static int state = STATE_LIST;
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
         /* The core's watchdog reads the whole picture every frame.  Every
          * other option stays at its default. */
         if (strcmp(var->key, "virtualjaguar_crash_detect"))
            return false;
         var->value = "disabled";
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
   if ((int)w > texture_w || (int)h > texture_h)
   {
      if (frame_texture)
         SDL_DestroyTexture(frame_texture);
      texture_w = (int)w > texture_w ? (int)w : texture_w;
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
   rect.w = (int)w;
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

/* ---- drawing ----------------------------------------------------------- */

static void fill(int x, int y, int w, int h, int grey, int alpha)
{
   SDL_Rect r;
   r.x = x;
   r.y = y;
   r.w = w;
   r.h = h;
   SDL_SetRenderDrawColor(renderer, grey, grey, grey, alpha);
   SDL_RenderFillRect(renderer, &r);
}

/* Text centred on (cx, cy), cut off at max_w. */
static void text(const char *str, int cx, int cy, int max_w)
{
   SDL_Color black = { 0, 0, 0, 255 };
   SDL_Surface *surface;
   SDL_Texture *texture;
   SDL_Rect src, dst;

   if (!font || !str[0] || !(surface = TTF_RenderUTF8_Blended(font, str, black)))
      return;
   src.x = 0;
   src.y = 0;
   src.w = surface->w > max_w ? max_w : surface->w;
   src.h = surface->h;
   dst.w = src.w;
   dst.h = src.h;
   dst.x = cx - dst.w / 2;
   dst.y = cy - dst.h / 2;
   texture = SDL_CreateTextureFromSurface(renderer, surface);
   SDL_FreeSurface(surface);
   if (texture)
   {
      SDL_RenderCopy(renderer, texture, &src, &dst);
      SDL_DestroyTexture(texture);
   }
}

static void row(const char *label, int y, int x, int w, int highlighted)
{
   if (highlighted)
      fill(x - 4, y - 4, w + 8, ROW_H + 8, 0x33, 255);
   fill(x, y, w, ROW_H, 0x99, 255);
   text(label, x + w / 2, y + ROW_H / 2, w - 24);
}

static void draw_list(void)
{
   int i;

   SDL_SetRenderDrawColor(renderer, 0xCC, 0xCC, 0xCC, 255);
   SDL_RenderClear(renderer);

   if (!game_count)
   {
      text("No games found", SCREEN_W / 2, 320, SCREEN_W - 40);
      text("Put them in sd:/roms/jaguar/", SCREEN_W / 2, 370, SCREEN_W - 40);
   }
   for (i = scroll_top; i < game_count && i < scroll_top + ROWS_VISIBLE; i++)
   {
      char label[512];
      char *dot;

      snprintf(label, sizeof(label), "%s", games[i]);
      if ((dot = strrchr(label, '.')))
         *dot = '\0';
      row(label, ROW_Y + (i - scroll_top) * ROW_STEP, ROW_X,
          SCREEN_W - ROW_X * 2, i == selected);
   }
   if (game_count > ROWS_VISIBLE)
   {
      int track = SCREEN_H - ROW_Y * 2;
      int thumb = track * ROWS_VISIBLE / game_count;
      if (thumb < 24)
         thumb = 24;
      fill(SCREEN_W - 11, ROW_Y + (track - thumb) * scroll_top /
           (game_count - ROWS_VISIBLE), 6, thumb, 0x66, 255);
   }
   if (message[0])
   {
      fill(0, SCREEN_H - 52, SCREEN_W, 52, 0xEE, 255);
      text(message, SCREEN_W / 2, SCREEN_H - 26, SCREEN_W - 40);
   }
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
   fill(0, 0, SCREEN_W, SCREEN_H, 0, 150);
   fill(300, 150, 680, 420, 0xCC, 255);
   for (i = 0; i < 3; i++)
      row(label[i], 176 + i * ROW_STEP, 326, 628, i == pause_choice);
   snprintf(speed, sizeof(speed), "Speed: %.1f of %.0f FPS", measured_fps,
            core_fps);
   text(speed, SCREEN_W / 2, 520, 628);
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
   if (!game_count)
      return;
   if (pressed & PAD_UP)
      selected = (selected + game_count - 1) % game_count;
   if (pressed & PAD_DOWN)
      selected = (selected + 1) % game_count;
   if (pressed & (PAD_UP | PAD_DOWN))
      message[0] = '\0';
   if (selected < scroll_top)
      scroll_top = selected;
   if (selected >= scroll_top + ROWS_VISIBLE)
      scroll_top = selected - ROWS_VISIBLE + 1;
   if (pressed & PAD_A)
   {
      message[0] = '\0';
      if (start_game(games[selected]))
      {
         state = STATE_GAME;
         plat_home_overlay(0);
      }
      else
         snprintf(message, sizeof(message), "Could not load that game");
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
   char cache_dir[1024];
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
   font = plat_open_font(28);
   if (!font)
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

      if (state == STATE_LIST)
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
         else
            draw_list();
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
   for (i = 0; i < game_count; i++)
      free(games[i]);
   if (frame_texture)
      SDL_DestroyTexture(frame_texture);
   if (audio_device)
      SDL_CloseAudioDevice(audio_device);
   if (font)
      TTF_CloseFont(font);
   SDL_DestroyRenderer(renderer);
   SDL_DestroyWindow(window);
   log_close();
   plat_shutdown();              /* last: it lets go of the SD card */
   TTF_Quit();
   SDL_Quit();
   return 0;
}
