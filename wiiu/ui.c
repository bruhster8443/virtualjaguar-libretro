#include "ui.h"

#include <SDL_ttf.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_TEXTS 96
#define MAX_DISCS 32

/* The font travels inside the program. */
__asm__(
   ".section .rodata\n"
   ".balign 16\n"
   ".global vj_font_start\n"
   "vj_font_start:\n"
   ".incbin \"" FONT_FILE "\"\n"
   ".global vj_font_end\n"
   "vj_font_end:\n"
   ".balign 4\n"
   ".text\n");
extern const unsigned char vj_font_start[], vj_font_end[];

#define FONTS 4
static const int sizes[FONTS] = { TEXT_TINY, TEXT_SMALL, TEXT_LARGE, TEXT_HUGE };
static TTF_Font *fonts[FONTS];
static Uint32 clock_now;

/* Textures belong to the renderer that made them. */
static struct screen
{
   SDL_Renderer *target;
   struct
   {
      char str[96];
      int size, w, h;
      Uint32 used;
      SDL_Texture *texture;
   } text_cache[MAX_TEXTS];
   struct { int radius; SDL_Texture *texture; } disc_cache[MAX_DISCS];
} screens[2], *on = screens;
#define renderer (on->target)
#define texts    (on->text_cache)
#define discs    (on->disc_cache)

int ui_start(SDL_Renderer *r)
{
   int i;
   on = screens[0].target ? &screens[1] : &screens[0];
   renderer = r;
   for (i = 0; i < FONTS; i++)
   {
      SDL_RWops *data;
      if (fonts[i])
         continue;
      data = SDL_RWFromConstMem(vj_font_start,
            (int)(vj_font_end - vj_font_start));
      if (!data || !(fonts[i] = TTF_OpenFontRW(data, 1, sizes[i])))
         return 0;
   }
   return 1;
}

void ui_use(SDL_Renderer *r)
{
   on = screens[1].target == r ? &screens[1] : &screens[0];
}

void ui_stop(void)
{
   int i;
   for (on = screens; on < screens + 2; on++)
   {
      for (i = 0; i < MAX_TEXTS; i++)
         if (texts[i].texture)
            SDL_DestroyTexture(texts[i].texture);
      for (i = 0; i < MAX_DISCS; i++)
         if (discs[i].texture)
            SDL_DestroyTexture(discs[i].texture);
   }
   memset(screens, 0, sizeof(screens));
   on = screens;
   for (i = 0; i < FONTS; i++)
   {
      if (fonts[i])
         TTF_CloseFont(fonts[i]);
      fonts[i] = NULL;
   }
}

static void set_colour(Uint32 c, int alpha)
{
   SDL_SetRenderDrawColor(renderer, (c >> 16) & 0xFF, (c >> 8) & 0xFF,
                          c & 0xFF, alpha);
}

void ui_clear(Uint32 colour)
{
   set_colour(colour, 255);
   SDL_RenderClear(renderer);
}

void ui_box(int x, int y, int w, int h, Uint32 colour, int alpha)
{
   SDL_Rect r;
   if (w <= 0 || h <= 0)
      return;
   r.x = x;
   r.y = y;
   r.w = w;
   r.h = h;
   set_colour(colour, alpha);
   SDL_RenderFillRect(renderer, &r);
}

/* ---- round things ------------------------------------------------------- */

/* A smooth white disc; its quarters are the corners of every box. */
static SDL_Texture *disc(int radius)
{
   int i, x, y, size = radius * 2;
   Uint32 *pixels;
   SDL_Texture *t;

   for (i = 0; i < MAX_DISCS && discs[i].texture; i++)
      if (discs[i].radius == radius)
         return discs[i].texture;
   if (i == MAX_DISCS || !(pixels = malloc((size_t)size * size * 4)))
      return NULL;
   for (y = 0; y < size; y++)
      for (x = 0; x < size; x++)
      {
         int sx, sy, inside = 0;
         for (sy = 1; sy < 8; sy += 2)
            for (sx = 1; sx < 8; sx += 2)
            {
               int dx = x * 8 + sx - radius * 8, dy = y * 8 + sy - radius * 8;
               inside += dx * dx + dy * dy <= radius * radius * 64;
            }
         pixels[y * size + x] = (Uint32)(inside * 255 / 16) << 24 | 0xFFFFFF;
      }
   t = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888,
                         SDL_TEXTUREACCESS_STATIC, size, size);
   if (t)
   {
      SDL_UpdateTexture(t, NULL, pixels, size * 4);
      SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
      discs[i].radius  = radius;
      discs[i].texture = t;
   }
   free(pixels);
   return t;
}

void ui_round_picture(Uint32 *pixels, int w, int h, int radius)
{
   int i, x, y, sx, sy;
   for (y = 0; y < radius; y++)
      for (x = 0; x < radius; x++)
      {
         int inside = 0;
         Uint32 alpha;
         for (sy = 1; sy < 8; sy += 2)
            for (sx = 1; sx < 8; sx += 2)
            {
               int dx = x * 8 + sx - radius * 8, dy = y * 8 + sy - radius * 8;
               inside += dx * dx + dy * dy <= radius * radius * 64;
            }
         alpha = (Uint32)(inside * 255 / 16) << 24;
         for (i = 0; i < 4; i++)
         {
            Uint32 *p = pixels + ((i & 2) ? h - 1 - y : y) * w
                               + ((i & 1) ? w - 1 - x : x);
            *p = (*p & 0xFFFFFF) | alpha;
         }
      }
}

void ui_disc(int cx, int cy, int radius, Uint32 colour)
{
   SDL_Texture *t = disc(radius);
   SDL_Rect to;
   if (!t)
      return;
   to.x = cx - radius;
   to.y = cy - radius;
   to.w = to.h = radius * 2;
   SDL_SetTextureColorMod(t, (colour >> 16) & 0xFF, (colour >> 8) & 0xFF,
                          colour & 0xFF);
   SDL_RenderCopy(renderer, t, NULL, &to);
}

void ui_round(int x, int y, int w, int h, int radius, Uint32 colour)
{
   SDL_Texture *t;
   int i;

   if (radius * 2 > w)
      radius = w / 2;
   if (radius * 2 > h)
      radius = h / 2;
   if (radius < 1 || !(t = disc(radius)))
   {
      ui_box(x, y, w, h, colour, 255);
      return;
   }
   SDL_SetTextureColorMod(t, (colour >> 16) & 0xFF, (colour >> 8) & 0xFF,
                          colour & 0xFF);
   for (i = 0; i < 4; i++)
   {
      SDL_Rect from, to;
      from.w = from.h = to.w = to.h = radius;
      from.x = (i & 1) ? radius : 0;
      from.y = (i & 2) ? radius : 0;
      to.x = (i & 1) ? x + w - radius : x;
      to.y = (i & 2) ? y + h - radius : y;
      SDL_RenderCopy(renderer, t, &from, &to);
   }
   ui_box(x + radius, y, w - radius * 2, radius, colour, 255);
   ui_box(x, y + radius, w, h - radius * 2, colour, 255);
   ui_box(x + radius, y + h - radius, w - radius * 2, radius, colour, 255);
}

/* ---- text --------------------------------------------------------------- */

/* Drawn once, kept as a white texture while it is in use. */
static int find_text(const char *str, int size)
{
   static const SDL_Color white = { 255, 255, 255, 255 };
   SDL_Surface *surface;
   int i, oldest = 0, font = 0;

   while (font < FONTS - 1 && sizes[font] != size)
      font++;
   clock_now++;
   for (i = 0; i < MAX_TEXTS; i++)
   {
      if (texts[i].texture && texts[i].size == size
          && !strcmp(texts[i].str, str))
      {
         texts[i].used = clock_now;
         return i;
      }
      if (texts[i].used < texts[oldest].used)
         oldest = i;
   }
   i = oldest;
   if (texts[i].texture)
      SDL_DestroyTexture(texts[i].texture);
   texts[i].texture = NULL;
   texts[i].used = 0;
   if (!str[0] || strlen(str) >= sizeof(texts[i].str)
       || !(surface = TTF_RenderUTF8_Blended(fonts[font], str,
                                             white)))
      return -1;
   texts[i].texture = SDL_CreateTextureFromSurface(renderer, surface);
   texts[i].w = surface->w;
   texts[i].h = surface->h;
   SDL_FreeSurface(surface);
   if (!texts[i].texture)
      return -1;
   strcpy(texts[i].str, str);
   texts[i].size = size;
   texts[i].used = clock_now;
   return i;
}

static void put_text(const char *str, int size, int x, int cy, int centred,
                     Uint32 colour)
{
   int i = find_text(str, size);
   SDL_Rect to;
   if (i < 0)
      return;
   to.w = texts[i].w;
   to.h = texts[i].h;
   to.x = centred ? x - to.w / 2 : x;
   to.y = cy - to.h / 2;
   SDL_SetTextureColorMod(texts[i].texture, (colour >> 16) & 0xFF,
                          (colour >> 8) & 0xFF, colour & 0xFF);
   SDL_RenderCopy(renderer, texts[i].texture, NULL, &to);
}

void ui_text(const char *str, int size, int cx, int cy, int max_w,
             Uint32 colour)
{
   char cut[96];
   int room = max_w / size, n = 0, i = 0;

   if (room > 90)
      room = 90;
   while (str[i])                        /* count letters, not bytes */
      if ((str[i++] & 0xC0) != 0x80)
         n++;
   if (n <= room)
   {
      put_text(str, size, cx, cy, 1, colour);
      return;
   }
   for (i = 0, n = 0; str[i] && i < (int)sizeof(cut) - 4; i++)
   {
      if ((str[i] & 0xC0) != 0x80 && ++n > room - 3)
         break;
      cut[i] = str[i];
   }
   while (i > 0 && cut[i - 1] == ' ')
      i--;
   strcpy(cut + i, "...");
   put_text(cut, size, cx, cy, 1, colour);
}

void ui_text_left(const char *str, int size, int x, int cy, Uint32 colour)
{
   put_text(str, size, x, cy, 0, colour);
}

int ui_text_block(const char *str, int size, int cx, int cy, int max_w,
                  int max_lines, int line_height, Uint32 colour)
{
   char lines[10][64];
   int room = max_w / size, count = 0, n = 0, i;

   if (max_lines > 10)
      max_lines = 10;
   if (room > 62)
      room = 62;
   while (*str && count < max_lines)
   {
      int word = (int)strcspn(str, " ");
      if (word > room)
         word = room;
      if (n && n + 1 + word > room)
      {
         lines[count++][n] = '\0';
         n = 0;
         continue;
      }
      if (n)
         lines[count][n++] = ' ';
      memcpy(lines[count] + n, str, word);
      n += word;
      str += word;
      while (*str == ' ')
         str++;
   }
   if (n && count < max_lines)
      lines[count++][n] = '\0';
   for (i = 0; i < count; i++)
      put_text(lines[i], size, cx,
               cy - (count - 1) * line_height / 2 + i * line_height, 1, colour);
   return count;
}

void ui_button(const char *label, int size, int x, int y, int w, int h,
               int radius, int chosen)
{
   if (chosen)
   {
      ui_round(x - 3, y - 3, w + 6, h + 6, radius + 3, UI_BRIGHT);
      ui_round(x + 2, y + 2, w - 4, h - 4, radius - 2, UI_RED);
   }
   else
      ui_round(x, y, w, h, radius, UI_RED);
   if (label[0])
      ui_text(label, size, x + w / 2, y + h / 2, w - 20, UI_WHITE);
}
