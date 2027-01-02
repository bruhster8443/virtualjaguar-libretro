#include "crt.h"

#include <math.h>
#include <stdlib.h>

#include "logger.h"

/* SDL has no shaders of our own to offer, so the look is made of layers: the
 * picture, blurred sideways by a second copy next to it, brightened by a third
 * to make up for the scanlines, and the scanlines over that.  For the curved
 * one all this goes into a texture first, which is then put on a bent grid. */

/* Twice the screen's height: at the same height the scanlines would come and go
 * in bands once bent. */
#define TALL        2
#define MASK_W      480
#define MASK_H      (720 * TALL)
#define DARKEST     120          /* of 255, between two lines */
#define GLOW        80           /* of 255 */
#define BEND_X      0.030f       /* how far the corners are pulled in */
#define BEND_Y      0.042f
#define COLUMNS     20
#define ROWS        14
#define PI          3.14159265f

static SDL_Texture *mask, *flat;
static int mask_lines, mask_curved, flat_w, flat_h;
static int failed;

/* The dark parts: between the lines and, on the curved one, towards the edges
 * and outside the round corners. */
static int make_mask(SDL_Renderer *renderer, int lines, int curved)
{
   Uint32 *pixels = malloc(MASK_W * MASK_H * 4);
   int x, y;

   if (!pixels)
      return 0;
   if (!mask)
      mask = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888,
            SDL_TEXTUREACCESS_STATIC, MASK_W, MASK_H);
   if (!mask)
   {
      free(pixels);
      return 0;
   }
   for (y = 0; y < MASK_H; y++)
   {
      float phase = (y + 0.5f) * lines / MASK_H;
      float line = DARKEST / 255.0f * (0.5f + 0.5f * cosf(2.0f * PI * phase));
      float v = (y + 0.5f) * 2.0f / MASK_H - 1.0f;
      for (x = 0; x < MASK_W; x++)
      {
         float light = 1.0f - line;
         if (curved)
         {
            const float r = 44.0f;         /* of the corners */
            float u = (x + 0.5f) * 2.0f / MASK_W - 1.0f;
            float dx = fabsf(u) * 480.0f - (480.0f - r);
            float dy = fabsf(v) * 360.0f - (360.0f - r);
            float inside;
            dx = dx > 0.0f ? dx : 0.0f;
            dy = dy > 0.0f ? dy : 0.0f;
            /* Screen pixels from the edge; the last ones fade, or it would be
             * jagged once bent. */
            inside = (r - sqrtf(dx * dx + dy * dy)) / 3.0f;
            inside = inside < 0.0f ? 0.0f : inside > 1.0f ? 1.0f : inside;
            light *= inside * (1.0f - 0.20f * u * u * v * v
                               - 0.05f * (u * u + v * v));
         }
         pixels[y * MASK_W + x] = (Uint32)(255.5f - 255.0f * light) << 24;
      }
   }
   SDL_UpdateTexture(mask, NULL, pixels, MASK_W * 4);
   free(pixels);
   SDL_SetTextureBlendMode(mask, SDL_BLENDMODE_BLEND);
   SDL_SetTextureScaleMode(mask, SDL_ScaleModeLinear);
   mask_lines = lines;
   mask_curved = curved;
   return 1;
}

static void draw_layers(SDL_Renderer *renderer, SDL_Texture *picture,
                        const SDL_Rect *from, const SDL_Rect *to)
{
   /* A game's pixel is about three screen pixels wide, four if stretched; the
    * second copy is most of one further right, and one narrower to fit. */
   int pixel = to->w / 320, zoom = from->w > 1000 ? 3 : from->w > 500 ? 2 : 1;
   SDL_Rect src = *from, dst = *to;

   SDL_SetTextureBlendMode(picture, SDL_BLENDMODE_NONE);
   SDL_RenderCopy(renderer, picture, from, to);

   src.w -= zoom;
   dst.w = (int)((Sint64)to->w * src.w / from->w);
   dst.x += pixel * 2 / 3;
   if (dst.x + dst.w > to->x + to->w)
      dst.w = to->x + to->w - dst.x;
   SDL_SetTextureBlendMode(picture, SDL_BLENDMODE_BLEND);
   SDL_SetTextureAlphaMod(picture, 128);
   SDL_RenderCopy(renderer, picture, &src, &dst);
   SDL_SetTextureAlphaMod(picture, 255);

   SDL_SetTextureBlendMode(picture, SDL_BLENDMODE_ADD);
   SDL_SetTextureColorMod(picture, GLOW, GLOW, GLOW);
   SDL_RenderCopy(renderer, picture, from, to);
   SDL_SetTextureColorMod(picture, 255, 255, 255);
   SDL_SetTextureBlendMode(picture, SDL_BLENDMODE_NONE);

   SDL_RenderCopy(renderer, mask, NULL, to);
}

/* Bends the flat picture: straight through the middle, corners pulled in. */
static int draw_bent(SDL_Renderer *renderer, const SDL_Rect *to)
{
   static SDL_Vertex vertex[(COLUMNS + 1) * (ROWS + 1)];
   static int index[COLUMNS * ROWS * 6];
   int x, y, n = 0;

   for (y = 0; y <= ROWS; y++)
      for (x = 0; x <= COLUMNS; x++)
      {
         SDL_Vertex *p = &vertex[y * (COLUMNS + 1) + x];
         float u = x * 2.0f / COLUMNS - 1.0f, v = y * 2.0f / ROWS - 1.0f;
         p->position.x = to->x + to->w * 0.5f
                         * (1.0f + u * (1.0f - BEND_X * v * v));
         p->position.y = to->y + to->h * 0.5f
                         * (1.0f + v * (1.0f - BEND_Y * u * u));
         p->color.r = p->color.g = p->color.b = p->color.a = 255;
         p->tex_coord.x = (float)x / COLUMNS;
         p->tex_coord.y = (float)y / ROWS;
      }
   for (y = 0; y < ROWS; y++)
      for (x = 0; x < COLUMNS; x++)
      {
         int a = y * (COLUMNS + 1) + x, b = a + COLUMNS + 1;
         index[n++] = a;
         index[n++] = a + 1;
         index[n++] = b;
         index[n++] = a + 1;
         index[n++] = b + 1;
         index[n++] = b;
      }
   return SDL_RenderGeometry(renderer, flat, vertex,
                             (COLUMNS + 1) * (ROWS + 1), index, n) == 0;
}

int crt_draw(SDL_Renderer *renderer, SDL_Texture *picture,
             const SDL_Rect *from, int lines, const SDL_Rect *to, int curved)
{
   SDL_Rect whole;

   if (failed)
      return 0;
   if (lines > 400)                      /* interlaced or doubled */
      lines /= 2;
   if ((!mask || lines != mask_lines || curved != mask_curved)
       && !make_mask(renderer, lines, curved))
      failed = 1;
   if (!failed && !curved)
   {
      draw_layers(renderer, picture, from, to);
      return 1;
   }
   if (!failed && (!flat || flat_w != to->w || flat_h != to->h * TALL))
   {
      if (flat)
         SDL_DestroyTexture(flat);
      flat_w = to->w;
      flat_h = to->h * TALL;
      /* RGBA, as the GPU writes it; see upscale() in main.c. */
      flat = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA8888,
            SDL_TEXTUREACCESS_TARGET, flat_w, flat_h);
      if (flat)
      {
         SDL_SetTextureBlendMode(flat, SDL_BLENDMODE_NONE);
         SDL_SetTextureScaleMode(flat, SDL_ScaleModeLinear);
      }
   }
   if (!failed && (!flat || SDL_SetRenderTarget(renderer, flat) != 0))
      failed = 1;
   if (failed)
   {
      log_line("no CRT filter: %s", SDL_GetError());
      return 0;
   }
   whole.x = 0;
   whole.y = 0;
   whole.w = flat_w;
   whole.h = flat_h;
   draw_layers(renderer, picture, from, &whole);
   SDL_SetRenderTarget(renderer, NULL);
   return draw_bent(renderer, to);
}

void crt_stop(void)
{
   if (mask)
      SDL_DestroyTexture(mask);
   if (flat)
      SDL_DestroyTexture(flat);
   mask = flat = NULL;
}
