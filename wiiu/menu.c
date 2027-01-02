#include "menu.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "logger.h"
#include "platform.h"
#include "settings.h"
#include "ui.h"

enum { TAB_EMULATOR, TAB_AV, TAB_CONTROLS, TABS };
enum { ROW_ACTION, ROW_EDIT, ROW_SWITCH, ROW_BIND };
enum
{
   ID_RESET, ID_SAVE, ID_DISPLAY, ID_ASK_DISPLAY, ID_FOLDER, ID_COVERS, ID_FPS,
   ID_JIT, ID_CORE, ID_BLITTER,
   ID_AUDIO, ID_VOLUME, ID_UPSCALE, ID_STRETCH, ID_SMOOTH, ID_FRAMESKIP, ID_FILTER, ID_PAL,
   ID_REBIND, ID_EMULATED, ID_BUTTON
};

struct row
{
   int  kind, id, button;
   int *value;                   /* ROW_SWITCH */
   char label[64];
   char note[64];
};

#define MAX_ROWS    32
#define ROWS_SHOWN  7
/* The rows, in the middle with room around them. */
#define ROW_X       120
#define ROW_W       1040
#define ROW_STEP    74
#define ROW_H       46
#define ROW_Y(i)    (112 + (i) * ROW_STEP)
#define CELL_W      150          /* "Edit" or a switch, on the right */
#define BIND_W      340
#define CELL_GAP    20
#define TAB_X(i)    (190 + (i) * 310)
#define TAB_Y       14
#define TAB_W       280
#define TAB_H       50
#define BAR_H       78
#define MAX_CHOICES 256
#define CHOICES_SHOWN 7
#define REBIND_MS   6000

static int tab, focus, scroll, drag_from, in_game;
static int rebind_type;
static struct row rows[MAX_ROWS];
static int row_count;

/* The pop-up: a list to pick from, or waiting for a button. */
static struct
{
   int   open, id;
   char  title[96];
   char *choice[MAX_CHOICES];
   int   count, focus, scroll, drag_from;
   char  folder[256];            /* ID_FOLDER: where it is looking */
} popup;
static struct { int open, button, ready; Uint32 until; char name[64]; } rebind;

int touched(const struct touch *t, int x, int y, int w, int h)
{
   return t->ended && !t->dragged && t->start_x >= x && t->start_x < x + w
       && t->start_y >= y && t->start_y < y + h;
}

/* ---- what the tabs hold ------------------------------------------------- */

static struct row *add(int kind, int id, int *value, const char *label,
                       const char *note)
{
   struct row *r = &rows[row_count++];
   memset(r, 0, sizeof(*r));
   r->kind = kind;
   r->id = id;
   r->value = value;
   snprintf(r->label, sizeof(r->label), "%s", label);
   snprintf(r->note, sizeof(r->note), "%s", note);
   return r;
}

static void make_rows(void)
{
   const char *next = in_game ? "(From the next game on)" : "";
   char text[300];
   int i, b;

   row_count = 0;
   if (tab == TAB_EMULATOR)
   {
      add(ROW_ACTION, ID_RESET, NULL, "Reset to Defaults", "");
      add(ROW_ACTION, ID_SAVE, NULL, "Save and Exit", "");
      snprintf(text, sizeof(text), "Display Mode: %s",
               display_name(settings.display));
      add(ROW_EDIT, ID_DISPLAY, NULL, text, "");
      snprintf(text, sizeof(text), "(SD/%.40s)", settings.game_folder);
      add(ROW_EDIT, ID_FOLDER, NULL, "Game Folder", text);
      add(ROW_SWITCH, ID_ASK_DISPLAY, &settings.ask_display,
          "Ask for Display Mode at Start", "");
      add(ROW_SWITCH, ID_FPS, &settings.show_fps, "Show FPS in Games", "");
      add(ROW_SWITCH, ID_COVERS, &settings.download_covers,
          "Download Box Art", "");
      add(ROW_SWITCH, ID_JIT, &settings.jit, "JIT Recompiler",
          in_game ? next : "(Off is very slow)");
      add(ROW_SWITCH, ID_CORE, &settings.second_core, "Draw on a Second Core",
          in_game ? next : "(Faster)");
      add(ROW_SWITCH, ID_BLITTER, &settings.fast_blitter, "Old Blitter",
          "(Often slower, less exact)");
   }
   else if (tab == TAB_AV)
   {
      int scale = settings.upscale > max_upscale() ? max_upscale()
                                                   : settings.upscale;
      add(ROW_SWITCH, ID_AUDIO, &settings.audio, "Audio", "");
      snprintf(text, sizeof(text), "Volume: %d%%", settings.volume);
      add(ROW_EDIT, ID_VOLUME, NULL, text, "");
      if (scale == 1)
         strcpy(text, "Video Upscaling: Off");
      else
         snprintf(text, sizeof(text), "Video Upscaling: %dx", scale);
      add(ROW_EDIT, ID_UPSCALE, NULL, text, "(Done by the GPU)");
      add(ROW_EDIT, ID_FILTER, NULL,
          settings.filter == FILTER_OFF ? "Filter: Off"
          : settings.filter == FILTER_CRT ? "Filter: CRT"
          : "Filter: Curved CRT", "");
      add(ROW_EDIT, ID_FRAMESKIP, NULL,
          settings.frameskip == FRAMESKIP_OFF ? "Frameskip: Off"
          : settings.frameskip == FRAMESKIP_1 ? "Frameskip: 1"
          : settings.frameskip == FRAMESKIP_2 ? "Frameskip: 2"
          : "Frameskip: Auto", "");
      add(ROW_SWITCH, ID_STRETCH, &settings.stretch, "Stretch to 16:9", "");
      add(ROW_SWITCH, ID_SMOOTH, &settings.smooth, "Smooth Picture",
          settings.filter ? "(The CRT filter does this)" : "");
      add(ROW_SWITCH, ID_PAL, &settings.pal, "PAL Console (50 Hz)", next);
   }
   else
   {
      snprintf(text, sizeof(text), "Controller to rebind: Atari Jaguar %s",
               pad_type_name(rebind_type));
      add(ROW_EDIT, ID_REBIND, NULL, text, "");
      if (in_game)
      {
         snprintf(text, sizeof(text), "Emulated Controller: %s",
                  pad_type_name(settings.pad_type));
         add(ROW_EDIT, ID_EMULATED, NULL, text, "");
      }
      for (i = 0; (b = jag_button(rebind_type, i, text, sizeof(text))) >= 0; i++)
         add(ROW_BIND, ID_BUTTON, NULL, text, "")->button = b;
   }
   if (focus >= row_count)
      focus = row_count - 1;
}

static void show_focus(void)
{
   if (focus < scroll)
      scroll = focus;
   if (focus >= scroll + ROWS_SHOWN)
      scroll = focus - ROWS_SHOWN + 1;
}

static void open_tab(int which)
{
   tab = which;
   focus = scroll = 0;
   make_rows();
}

void menu_open(int game_running)
{
   in_game = game_running;
   rebind_type = settings.pad_type;
   memset(&rebind, 0, sizeof(rebind));
   open_tab(TAB_EMULATOR);
}

/* ---- the pop-up --------------------------------------------------------- */

static void close_popup(void)
{
   int i;
   for (i = 0; i < popup.count; i++)
      free(popup.choice[i]);
   popup.count = 0;
   popup.open = 0;
}

static void open_popup(int id, const char *title)
{
   close_popup();
   popup.open = 1;
   popup.id = id;
   popup.focus = popup.scroll = 0;
   snprintf(popup.title, sizeof(popup.title), "%s", title);
}

static void choice(const char *text, int current)
{
   if (popup.count == MAX_CHOICES)
      return;
   if (current)
      popup.focus = popup.count;
   popup.choice[popup.count++] = strdup(text);
}

static int by_name(const void *a, const void *b)
{
   return strcasecmp(*(char *const *)a, *(char *const *)b);
}

/* Lists the folders in popup.folder. */
static void browse(void)
{
   char full[1100], title[96], keep[256];
   DIR *dir;
   struct dirent *entry;

   snprintf(keep, sizeof(keep), "%s", popup.folder);
   snprintf(title, sizeof(title), "SD/%s", keep);
   open_popup(ID_FOLDER, title);
   snprintf(popup.folder, sizeof(popup.folder), "%s", keep);
   choice("Use this folder", 0);
   choice(keep[0] ? "Back" : "Default (SD/" DEFAULT_GAME_FOLDER ")", 0);
   snprintf(full, sizeof(full), "%s%s%s", plat_sd_root(),
            keep[0] ? "/" : "", keep);
   if (!(dir = opendir(full)))
      return;
   while ((entry = readdir(dir)))
   {
      char inside[1400];
      struct stat info;
      if (entry->d_name[0] == '.')
         continue;
      snprintf(inside, sizeof(inside), "%s/%s", full, entry->d_name);
      if (stat(inside, &info) == 0 && S_ISDIR(info.st_mode))
         choice(entry->d_name, 0);
   }
   closedir(dir);
   qsort(popup.choice + 2, popup.count - 2, sizeof(popup.choice[0]), by_name);
}

static void picked_folder(int n)
{
   char *slash;
   if (n == 0)
   {
      snprintf(settings.game_folder, sizeof(settings.game_folder), "%s",
               popup.folder);
      close_popup();
   }
   else if (n == 1 && !popup.folder[0])
   {
      strcpy(settings.game_folder, DEFAULT_GAME_FOLDER);
      close_popup();
   }
   else
   {
      if (n == 1)
      {
         if (!(slash = strrchr(popup.folder, '/')))
            slash = popup.folder;
         *slash = '\0';
      }
      else
      {
         size_t used = strlen(popup.folder);
         if (used + strlen(popup.choice[n]) + 2 >= sizeof(popup.folder))
            return;
         snprintf(popup.folder + used, sizeof(popup.folder) - used, "%s%s",
                  used ? "/" : "", popup.choice[n]);
      }
      browse();
   }
}

static void picked(int n)
{
   switch (popup.id)
   {
      case ID_RESET:
         if (n == 1)
         {
            settings_defaults();
            log_line("settings reset to defaults");
         }
         break;
      case ID_DISPLAY:  settings.display = n; break;
      case ID_VOLUME:   settings.volume = 100 - n * 10; break;
      case ID_UPSCALE:  settings.upscale = n + 1; break;
      case ID_FRAMESKIP: settings.frameskip = n; break;
      case ID_FILTER:   settings.filter = n; break;
      case ID_REBIND:   rebind_type = n; break;
      case ID_EMULATED:
         settings.pad_type = n;
         rebind_type = n;
         break;
      case ID_FOLDER:   picked_folder(n); return;
      default: break;
   }
   close_popup();
}

static void edit(int id)
{
   int i;
   char text[32];
   switch (id)
   {
      case ID_RESET:
         open_popup(id, "Reset all settings?");
         choice("No", 1);
         choice("Yes, reset them", 0);
         break;
      case ID_DISPLAY:
         open_popup(id, "Display Mode");
         for (i = 0; i < 3; i++)
            choice(display_name(i), i == settings.display);
         break;
      case ID_VOLUME:
         open_popup(id, "Volume");
         for (i = 100; i >= 0; i -= 10)
         {
            snprintf(text, sizeof(text), "%d%%", i);
            choice(text, i == settings.volume / 10 * 10);
         }
         break;
      case ID_UPSCALE:
         open_popup(id, "Video Upscaling");
         choice("Off", settings.upscale == 1);
         choice("2x", settings.upscale >= 2);
         if (max_upscale() >= 3)
            choice("3x", settings.upscale == 3);
         break;
      case ID_FILTER:
         open_popup(id, "Filter");
         choice("Off", settings.filter == FILTER_OFF);
         choice("CRT", settings.filter == FILTER_CRT);
         choice("Curved CRT", settings.filter == FILTER_CURVED);
         break;
      case ID_FRAMESKIP:
         open_popup(id, "Frameskip");
         choice("Off", settings.frameskip == FRAMESKIP_OFF);
         choice("1", settings.frameskip == FRAMESKIP_1);
         choice("2", settings.frameskip == FRAMESKIP_2);
         choice("Auto", settings.frameskip == FRAMESKIP_AUTO);
         break;
      case ID_REBIND:
      case ID_EMULATED:
         open_popup(id, id == ID_REBIND ? "Controller to rebind"
                                        : "Emulated Controller");
         i = id == ID_REBIND ? rebind_type : settings.pad_type;
         choice("Atari Jaguar PowerPad", i == POWERPAD);
         choice("Atari Jaguar Pro Controller", i == PRO_CONTROLLER);
         break;
      case ID_FOLDER:
         snprintf(popup.folder, sizeof(popup.folder), "%s",
                  settings.game_folder);
         browse();
         break;
      default: break;
   }
   if (popup.focus >= CHOICES_SHOWN)
      popup.scroll = popup.focus - CHOICES_SHOWN + 1;
}

static int popup_y(int shown) { return (720 - (shown * 72 + 96)) / 2; }

static void update_popup(uint32_t pressed, const struct touch *t)
{
   int i, shown = popup.count < CHOICES_SHOWN ? popup.count : CHOICES_SHOWN;
   int y = popup_y(shown);

   if (pressed & PAD_B)
   {
      close_popup();
      return;
   }
   if (pressed & PAD_UP)
      popup.focus = (popup.focus + popup.count - 1) % popup.count;
   if (pressed & PAD_DOWN)
      popup.focus = (popup.focus + 1) % popup.count;
   if (pressed & (PAD_UP | PAD_DOWN))
   {
      if (popup.focus < popup.scroll)
         popup.scroll = popup.focus;
      if (popup.focus >= popup.scroll + CHOICES_SHOWN)
         popup.scroll = popup.focus - CHOICES_SHOWN + 1;
   }
   if (pressed & PAD_A)
   {
      picked(popup.focus);
      return;
   }
   if (t->began)
      popup.drag_from = popup.scroll;
   if (t->held && t->dragged)
   {
      int at = popup.drag_from + (t->start_y - t->y) / 72;
      int last = popup.count - shown;
      popup.scroll = at < 0 ? 0 : at > last ? last : at;
   }
   for (i = 0; i < shown; i++)
      if (touched(t, 240, y + 84 + i * 72, 800, 62))
      {
         picked(popup.scroll + i);
         return;
      }
   if (t->ended && !t->dragged && !touched(t, 210, y, 860, shown * 72 + 96))
      close_popup();                 /* tapped next to it */
}

static void draw_popup(void)
{
   int i, shown = popup.count < CHOICES_SHOWN ? popup.count : CHOICES_SHOWN;
   int y = popup_y(shown);

   ui_box(0, 0, 1280, 720, UI_BLACK, 160);
   ui_round(210, y, 860, shown * 72 + 96, 40, UI_PANEL);
   ui_text(popup.title, TEXT_LARGE, 640, y + 44, 800, UI_WHITE);
   for (i = 0; i < shown; i++)
      ui_button(popup.choice[popup.scroll + i], TEXT_LARGE, 240,
                y + 84 + i * 72, 800, 62, 12, popup.scroll + i == popup.focus);
   if (popup.count > shown)
   {
      int track = shown * 72 - 10, thumb = track * shown / popup.count;
      thumb = thumb < 24 ? 24 : thumb;
      ui_round(1050, y + 84 + (track - thumb) * popup.scroll /
               (popup.count - shown), 6, thumb, 3, UI_RED);
   }
}

/* ---- picking a button --------------------------------------------------- */

static void start_rebind(const struct row *r)
{
   rebind.open = 1;
   rebind.ready = 0;
   rebind.button = r->button;
   rebind.until = SDL_GetTicks() + REBIND_MS;
   snprintf(rebind.name, sizeof(rebind.name), "%s", r->label);
}

static void bind(uint32_t button)
{
   uint32_t *all = settings.bind[rebind_type];
   int i;
   /* One button, one job. */
   for (i = 0; i < JAG_BUTTONS; i++)
      if (button && all[i] == button)
         all[i] = 0;
   all[rebind.button] = button;
   rebind.open = 0;
}

static void update_rebind(uint32_t pressed, uint32_t held,
                          const struct touch *t)
{
   if (!held)
      rebind.ready = 1;              /* the press that opened this is over */
   if (pressed & PAD_HOME)
      rebind.open = 0;
   else if (touched(t, 340, 400, 600, 62)
            || SDL_TICKS_PASSED(SDL_GetTicks(), rebind.until))
      bind(0);
   else if (rebind.ready && pressed)
      bind(pressed & (0u - pressed));
}

static void draw_rebind(void)
{
   char text[64];
   Uint32 now = SDL_GetTicks();
   int left = SDL_TICKS_PASSED(now, rebind.until) ? 0
            : (int)(rebind.until - now + 999) / 1000;

   ui_box(0, 0, 1280, 720, UI_BLACK, 160);
   ui_round(210, 210, 860, 300, 40, UI_PANEL);
   ui_text("Press a button for", TEXT_LARGE, 640, 262, 800, UI_WHITE);
   ui_text(rebind.name, TEXT_LARGE, 640, 306, 800, UI_WHITE);
   ui_text("HOME to cancel", TEXT_SMALL, 640, 356, 800, UI_WHITE);
   snprintf(text, sizeof(text), "Leave it unbinded (%d)", left);
   ui_button(text, TEXT_LARGE, 340, 400, 600, 62, 12, 0);
}

/* ---- the screen --------------------------------------------------------- */

static void activate(struct row *r)
{
   if (r->kind == ROW_SWITCH)
      *r->value = !*r->value;
   else if (r->kind == ROW_BIND)
      start_rebind(r);
   else
      edit(r->id);
}

int menu_update(uint32_t pressed, uint32_t held, const struct touch *t)
{
   int i, done = 0, chosen = -1;

   if (rebind.open)
      update_rebind(pressed, held, t);
   else if (popup.open)
      update_popup(pressed, t);
   else
   {
      if (pressed & PAD_L)
         open_tab((tab + TABS - 1) % TABS);
      if (pressed & PAD_R)
         open_tab((tab + 1) % TABS);
      if (pressed & PAD_UP)
         focus = (focus + row_count - 1) % row_count;
      if (pressed & PAD_DOWN)
         focus = (focus + 1) % row_count;
      if (pressed & (PAD_UP | PAD_DOWN))
         show_focus();
      if (pressed & PAD_A)
         chosen = focus;
      if (pressed & (PAD_B | PAD_HOME))
         done = 1;
      for (i = 0; i < TABS; i++)
         if (touched(t, TAB_X(i), 0, TAB_W, BAR_H))
            open_tab(i);
      if (t->began)
         drag_from = scroll;
      if (t->held && t->dragged && row_count > ROWS_SHOWN)
      {
         int at = drag_from + (t->start_y - t->y) / ROW_STEP;
         int last = row_count - ROWS_SHOWN;
         scroll = at < 0 ? 0 : at > last ? last : at;
      }
      for (i = 0; i < ROWS_SHOWN && scroll + i < row_count; i++)
         if (touched(t, ROW_X, ROW_Y(i) - 8, ROW_W, ROW_H + 16))
            chosen = focus = scroll + i;
      if (chosen >= 0 && rows[chosen].id == ID_SAVE
          && rows[chosen].kind == ROW_ACTION)
         done = 1;
      else if (chosen >= 0)
         activate(&rows[chosen]);
   }
   make_rows();
   if (done)
   {
      close_popup();
      if (!settings_save())
         log_line("could not save the settings");
   }
   return done;
}

/* A label on the left, its note on the right. */
static void label(const struct row *r, int x, int y, int w)
{
   ui_text_left(r->label, TEXT_SMALL, x + 20, y + ROW_H / 2 + 1, UI_WHITE);
   if (r->note[0])
      ui_text_left(r->note, TEXT_TINY,
                   x + w - 20 - (int)strlen(r->note) * TEXT_TINY,
                   y + ROW_H / 2 + 1, UI_WHITE);
}

static void draw_row(const struct row *r, int y, int chosen)
{
   int cell_w = r->kind == ROW_BIND ? BIND_W : CELL_W;
   int w = ROW_W - cell_w - CELL_GAP, cell = ROW_X + ROW_W - cell_w;

   if (r->kind == ROW_ACTION)
   {
      ui_button(r->label, TEXT_SMALL, ROW_X + 270, y, ROW_W - 540, ROW_H, 12,
                chosen);
      return;
   }
   /* The label is only text; what can be pressed stands out. */
   ui_round(ROW_X, y, w, ROW_H, 12, UI_PANEL);
   label(r, ROW_X, y, w);
   if (r->kind == ROW_BIND)
      ui_button(button_name(settings.bind[rebind_type][r->button]), TEXT_SMALL,
                cell, y, cell_w, ROW_H, 12, chosen);
   else if (r->kind == ROW_EDIT)
      ui_button("Edit", TEXT_SMALL, cell, y, cell_w, ROW_H, 12, chosen);
   else
   {
      int on = *r->value, pill = 96, x = cell + (cell_w - pill) / 2;
      if (chosen)
         ui_round(x - 4, y - 1, pill + 8, ROW_H + 2, ROW_H / 2 + 1, UI_BRIGHT);
      ui_round(x, y + 3, pill, ROW_H - 6, ROW_H / 2 - 3,
               on ? UI_RED : UI_DARK_RED);
      ui_disc(on ? x + pill - ROW_H / 2 + 3 : x + ROW_H / 2 - 3, y + ROW_H / 2,
              ROW_H / 2 - 7, on ? UI_DARK_RED : UI_RED);
   }
}

void menu_draw(void)
{
   static const char *const name[TABS] = {
      "Emulator", "Audio / Video", "Controls"
   };
   int i;

   ui_clear(UI_BACK);
   ui_box(0, 0, 1280, BAR_H, UI_DARK_RED, 255);
   for (i = 0; i < TABS; i++)
      if (i == tab)
         ui_button(name[i], TEXT_SMALL, TAB_X(i), TAB_Y, TAB_W, TAB_H, 14, 1);
      else
         ui_text(name[i], TEXT_SMALL, TAB_X(i) + TAB_W / 2, TAB_Y + TAB_H / 2,
                 TAB_W, UI_WHITE);
   ui_text("L", TEXT_SMALL, 140, TAB_Y + TAB_H / 2, 40, UI_WHITE);
   ui_text("R", TEXT_SMALL, 1140, TAB_Y + TAB_H / 2, 40, UI_WHITE);
   for (i = 0; i < ROWS_SHOWN && scroll + i < row_count; i++)
      draw_row(&rows[scroll + i], ROW_Y(i), scroll + i == focus);
   if (row_count > ROWS_SHOWN)
   {
      int track = ROW_Y(ROWS_SHOWN - 1) + ROW_H - ROW_Y(0);
      int thumb = track * ROWS_SHOWN / row_count;
      ui_round(1200, ROW_Y(0) + (track - thumb) * scroll /
               (row_count - ROWS_SHOWN), 6, thumb, 3, UI_RED);
   }
   ui_text(tab == TAB_CONTROLS
           ? "D-Pad / Touch: Select     A: Rebind     B: Save + Exit"
           : "D-Pad / Touch: Select     A: Change     B: Save + Exit",
           TEXT_TINY, 640, 690, 1200, UI_WHITE);
   if (rebind.open)
      draw_rebind();
   else if (popup.open)
      draw_popup();
}
