#include "settings.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "joystick.h"
#include "platform.h"

struct settings settings;
static struct settings saved;
static char path[1100];

static const struct { uint32_t button; const char *key, *name; } buttons[] = {
   { PAD_UP, "up", "D-Pad Up" }, { PAD_DOWN, "down", "D-Pad Down" },
   { PAD_LEFT, "left", "D-Pad Left" }, { PAD_RIGHT, "right", "D-Pad Right" },
   { PAD_A, "a", "A" }, { PAD_B, "b", "B" }, { PAD_X, "x", "X" },
   { PAD_Y, "y", "Y" }, { PAD_L, "l", "L" }, { PAD_R, "r", "R" },
   { PAD_ZL, "zl", "ZL" }, { PAD_ZR, "zr", "ZR" }, { PAD_PLUS, "plus", "+" },
   { PAD_MINUS, "minus", "-" }, { PAD_STICKL, "lstick", "L-Stick Click" },
   { PAD_STICKR, "rstick", "R-Stick Click" },
   { PAD_RUP, "rstick_up", "R-Stick Up" },
   { PAD_RDOWN, "rstick_down", "R-Stick Down" },
   { PAD_RLEFT, "rstick_left", "R-Stick Left" },
   { PAD_RRIGHT, "rstick_right", "R-Stick Right" }
};
#define BUTTONS (sizeof(buttons) / sizeof(buttons[0]))

/* By Jaguar button number, for the file. */
static const char *const jag_key[JAG_BUTTONS] = {
   "up", "down", "left", "right", "star", "7", "4", "1", "0", "8", "5", "2",
   "hash", "9", "6", "3", "a", "b", "c", "option", "pause"
};

static const struct { int button; const char *name; }
   powerpad[] = {
      { BUTTON_A, "A" }, { BUTTON_B, "B" }, { BUTTON_C, "C" },
      { BUTTON_PAUSE, "Pause" }, { BUTTON_OPTION, "Option" },
      { BUTTON_U, "Up" }, { BUTTON_D, "Down" }, { BUTTON_L, "Left" },
      { BUTTON_R, "Right" }, { BUTTON_1, "(Numpad) 1" },
      { BUTTON_2, "(Numpad) 2" }, { BUTTON_3, "(Numpad) 3" },
      { BUTTON_4, "(Numpad) 4" }, { BUTTON_5, "(Numpad) 5" },
      { BUTTON_6, "(Numpad) 6" }, { BUTTON_7, "(Numpad) 7" },
      { BUTTON_8, "(Numpad) 8" }, { BUTTON_9, "(Numpad) 9" },
      { BUTTON_s, "(Numpad) *" }, { BUTTON_0, "(Numpad) 0" },
      { BUTTON_d, "(Numpad) #" }, { -1, NULL }
   },
   /* Its five extra buttons are wired to number keys: that is how the real
    * one works, so games see 7 when Z is pressed. */
   pro[] = {
      { BUTTON_A, "A" }, { BUTTON_B, "B" }, { BUTTON_C, "C" },
      { BUTTON_9, "X" }, { BUTTON_8, "Y" }, { BUTTON_7, "Z" },
      { BUTTON_4, "L" }, { BUTTON_6, "R" },
      { BUTTON_PAUSE, "Pause" }, { BUTTON_OPTION, "Option" },
      { BUTTON_U, "Up" }, { BUTTON_D, "Down" }, { BUTTON_L, "Left" },
      { BUTTON_R, "Right" }, { BUTTON_1, "(Numpad) 1" },
      { BUTTON_2, "(Numpad) 2" }, { BUTTON_3, "(Numpad) 3" },
      { BUTTON_5, "(Numpad) 5" }, { BUTTON_s, "(Numpad) *" },
      { BUTTON_0, "(Numpad) 0" }, { BUTTON_d, "(Numpad) #" }, { -1, NULL }
   };

const char *display_name(int display)
{
   return display == DISPLAY_GAMEPAD ? "Wii U Gamepad"
        : display == DISPLAY_TV ? "TV" : "TV + Gamepad";
}

const char *pad_type_name(int type)
{
   return type == PRO_CONTROLLER ? "Pro Controller" : "PowerPad";
}

const char *button_name(uint32_t button)
{
   size_t i;
   for (i = 0; i < BUTTONS; i++)
      if (buttons[i].button == button)
         return buttons[i].name;
   return "Unbinded";
}

int jag_button(int type, int place, char *name, int size)
{
   int button = type == PRO_CONTROLLER ? pro[place].button
                                       : powerpad[place].button;
   if (button >= 0)
      snprintf(name, size, "%s %s", pad_type_name(type),
               type == PRO_CONTROLLER ? pro[place].name : powerpad[place].name);
   return button;
}

int max_upscale(void)
{
   return settings.display == DISPLAY_GAMEPAD ? 2 : 3;
}

void settings_defaults(void)
{
   int type;

   memset(&settings, 0, sizeof(settings));
   settings.display = DISPLAY_BOTH;
   settings.ask_display = 1;
   settings.upscale = 1;
   settings.audio = 1;
   settings.volume = 100;
   settings.jit = 1;
   settings.second_core = 1;
   settings.download_covers = 1;
   strcpy(settings.game_folder, DEFAULT_GAME_FOLDER);
   for (type = 0; type < PAD_TYPES; type++)
   {
      uint32_t *bind = settings.bind[type];
      bind[BUTTON_U] = PAD_UP;
      bind[BUTTON_D] = PAD_DOWN;
      bind[BUTTON_L] = PAD_LEFT;
      bind[BUTTON_R] = PAD_RIGHT;
      bind[BUTTON_A] = PAD_A;
      bind[BUTTON_B] = PAD_B;
      bind[BUTTON_C] = PAD_X;
      bind[BUTTON_PAUSE] = PAD_MINUS;
      bind[BUTTON_OPTION] = PAD_PLUS;
      bind[BUTTON_4] = PAD_L;
      bind[BUTTON_6] = PAD_R;
   }
   settings.bind[PRO_CONTROLLER][BUTTON_9] = PAD_Y;
   settings.bind[PRO_CONTROLLER][BUTTON_8] = PAD_ZL;
   settings.bind[PRO_CONTROLLER][BUTTON_7] = PAD_ZR;
   settings.bind[POWERPAD][BUTTON_8] = PAD_Y;
   settings.bind[POWERPAD][BUTTON_7] = PAD_ZL;
   settings.bind[POWERPAD][BUTTON_9] = PAD_ZR;
}

/* ---- the file ----------------------------------------------------------- */

static const struct { const char *key; int *value, low, high; } numbers[] = {
   { "display", &settings.display, 0, 2 },
   { "ask_display", &settings.ask_display, 0, 1 },
   { "upscale", &settings.upscale, 1, 3 },
   { "smooth", &settings.smooth, 0, 1 },
   { "stretch", &settings.stretch, 0, 1 },
   { "frameskip", &settings.frameskip, 0, FRAMESKIP_AUTO },
   { "filter", &settings.filter, 0, FILTER_CURVED },
   { "audio", &settings.audio, 0, 1 },
   { "volume", &settings.volume, 0, 100 },
   { "show_fps", &settings.show_fps, 0, 1 },
   { "jit", &settings.jit, 0, 1 },
   { "second_core", &settings.second_core, 0, 1 },
   { "fast_blitter", &settings.fast_blitter, 0, 1 },
   { "pal", &settings.pal, 0, 1 },
   { "download_covers", &settings.download_covers, 0, 1 },
   { "pad_type", &settings.pad_type, 0, PAD_TYPES - 1 }
};
#define NUMBERS (sizeof(numbers) / sizeof(numbers[0]))
static const char *const type_key[PAD_TYPES] = { "powerpad", "pro" };

static void read_line(char *line)
{
   char *value = strchr(line, '=');
   size_t i;
   int type, b;

   line[strcspn(line, "\r\n")] = '\0';
   if (!value)
      return;
   *value++ = '\0';
   if (!strcmp(line, "game_folder"))
   {
      /* Nothing outside the card, and no empty name. */
      if (value[0] != '/' && !strstr(value, ".."))
         snprintf(settings.game_folder, sizeof(settings.game_folder), "%s",
                  value);
      return;
   }
   for (i = 0; i < NUMBERS; i++)
      if (!strcmp(line, numbers[i].key))
      {
         int n = atoi(value);
         if (n >= numbers[i].low && n <= numbers[i].high)
            *numbers[i].value = n;
         return;
      }
   for (type = 0; type < PAD_TYPES; type++)
   {
      size_t n = strlen(type_key[type]);
      if (strncmp(line, type_key[type], n) || line[n] != '.')
         continue;
      for (b = 0; b < JAG_BUTTONS; b++)
      {
         if (strcmp(line + n + 1, jag_key[b]))
            continue;
         if (!strcmp(value, "none"))
            settings.bind[type][b] = 0;
         for (i = 0; i < BUTTONS; i++)
            if (!strcmp(value, buttons[i].key))
               settings.bind[type][b] = buttons[i].button;
      }
   }
}

void settings_load(const char *folder)
{
   char line[400], fresh[1110];
   FILE *file;

   settings_defaults();
   snprintf(path, sizeof(path), "%s/settings.ini", folder);
   snprintf(fresh, sizeof(fresh), "%s.new", path);
   file = fopen(path, "r");
   if (!file)                     /* power lost while saving? */
      file = fopen(fresh, "r");
   if (file)
   {
      while (fgets(line, sizeof(line), file))
         read_line(line);
      fclose(file);
   }
   saved = settings;
}

int settings_save(void)
{
   char fresh[1110];
   FILE *file;
   size_t i;
   int type, b, ok;

   if (!memcmp(&saved, &settings, sizeof(settings)))
      return 1;
   snprintf(fresh, sizeof(fresh), "%s.new", path);
   if (!(file = fopen(fresh, "w")))
      return 0;
   for (i = 0; i < NUMBERS; i++)
      fprintf(file, "%s=%d\n", numbers[i].key, *numbers[i].value);
   fprintf(file, "game_folder=%s\n", settings.game_folder);
   for (type = 0; type < PAD_TYPES; type++)
      for (b = 0; b < JAG_BUTTONS; b++)
      {
         const char *key = "none";
         for (i = 0; i < BUTTONS; i++)
            if (buttons[i].button == settings.bind[type][b])
               key = buttons[i].key;
         fprintf(file, "%s.%s=%s\n", type_key[type], jag_key[b], key);
      }
   ok = !ferror(file);
   ok = fclose(file) == 0 && ok;
   if (!ok)
   {
      remove(fresh);
      return 0;
   }
   remove(path);
   if (rename(fresh, path) != 0)
      return 0;
   saved = settings;
   return 1;
}
