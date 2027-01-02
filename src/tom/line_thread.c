/* line_thread.c -- see line_thread.h. */
#include "line_thread.h"

#include <string.h>

#include "op.h"
#include "tom.h"

#define RING_WORDS   0x10000u       /* a power of two */
/* The line buffer starts at 0x1800 in tomRam8.  A sprite hanging off its left
 * edge writes up to a phrase (64 pixels) before that, so keep those too. */
#define LINE_BASE    0x1700
#define LINE_LEFT    0x80
#define LINE_PIXELS  0x800
#define SPINS        20000          /* before the thread goes to sleep */

#if defined(__GNUC__) && (defined(__powerpc__) || defined(__PPC__))
#define BARRIER() __asm__ __volatile__("sync" : : : "memory")
#elif defined(__GNUC__)
#define BARRIER() __sync_synchronize()
#else
#define BARRIER() do { } while (0)
#endif

enum { CMD_WRAP, CMD_CLEAR, CMD_CLUT, CMD_BITMAP, CMD_OUTPUT };

struct Bitmap
{
   int32_t  first;
   int16_t  delta;
   uint16_t count, pix, rem, hscale, phrases;
   uint8_t  index, depth, trans, rmw;
};
#define BITMAP_WORDS ((sizeof(struct Bitmap) + 3) / 4)
#define OUTPUT_WORDS ((sizeof(struct LineOutput) + 3) / 4)

uint8_t lineThreadHasLine;
uint8_t lineThreadDrawing;
uint8_t lineThreadClutDirty;
uint8_t lineThreadDiscard;

static const struct LineThreadOS *lt_os;
static uint32_t lt_ring[RING_WORDS];
/* What both cores touch, a cache line (32 bytes) each so that they do not
 * keep taking it from each other.  head and tail count the words ever queued
 * and ever drawn; the position is modulo RING_WORDS. */
static volatile uint32_t lt_shared[5 * 8];
#define lt_head    lt_shared[8]
#define lt_tail    lt_shared[16]
#define lt_asleep  lt_shared[24]
#define lt_stop    lt_shared[25]
#define lt_dead    lt_shared[26]
static uint32_t lt_next;            /* queued but not yet shown to the thread */
static uint32_t lt_seen;            /* lt_tail when last looked at */
static struct LineThreadStats lt_stats;
static uint32_t lt_rest;            /* lines to leave alone after a take-back */

/* The thread's own line buffer and palette. */
static uint16_t lt_line[LINE_LEFT + LINE_PIXELS];
static uint32_t lt_trouble;         /* grows with take-backs, falls with lines */
static uint16_t lt_clut[256];

/* ---- the drawing thread ------------------------------------------------- */

static void draw_output(const struct LineOutput *o)
{
   const uint16_t *src = lt_line + LINE_LEFT + (o->src >> 1);
   const uint32_t *table = o->table;
   uint32_t *dst = o->row;
   uint32_t n, s;

   for (n = o->left; n; n--)
      *dst++ = o->border;
   n = o->width;
   if (o->repeat == 1)
   {
      for (; n >= 4; n -= 4, src += 4, dst += 4)
      {
         const uint8_t *p = (const uint8_t *)src;
         dst[0] = table[(p[0] << 8) | p[1]];
         dst[1] = table[(p[2] << 8) | p[3]];
         dst[2] = table[(p[4] << 8) | p[5]];
         dst[3] = table[(p[6] << 8) | p[7]];
      }
   }
   for (; n >= o->repeat; n -= o->repeat, src++)
   {
      const uint8_t *p = (const uint8_t *)src;
      uint32_t c = table[(p[0] << 8) | p[1]];
      for (s = 0; s < o->repeat; s++)
         *dst++ = c;
   }
   for (n = o->fill_from; n < o->fill_to; n++)
      o->row[n] = o->border;
}

static void draw(const struct LineThreadOS *os, const uint32_t *cmd)
{
   uint32_t i;
   switch (cmd[0] & 0xFF)
   {
      case CMD_CLEAR:
      {
         uint32_t *pair = (uint32_t *)(lt_line + LINE_LEFT);
         for (i = 0; i < 720 / 2; i++)
            pair[i] = cmd[1];
         break;
      }
      case CMD_CLUT:
         memcpy(lt_clut, cmd + 1, sizeof(lt_clut));
         break;
      case CMD_BITMAP:
      {
         struct Bitmap b;
         memcpy(&b, cmd + 1, sizeof(b));
         OPLineDraw(lt_line + LINE_LEFT + b.first, b.delta,
               (const uint8_t *)(cmd + 1 + BITMAP_WORDS), 8, b.phrases, b.count,
               b.pix, b.rem, b.hscale, lt_clut + b.index, b.depth, b.trans != 0,
               b.rmw != 0);
         break;
      }
      case CMD_OUTPUT:
      {
         struct LineOutput o;
         memcpy(&o, cmd + 1, sizeof(o));
         draw_output(&o);
         if (os->clean)
            os->clean(o.row, (uint32_t)((o.fill_to > o.left + o.width
                        ? o.fill_to : o.left + o.width) * 4));
         break;
      }
      default:
         break;
   }
}

void LineThreadMain(void)
{
   const struct LineThreadOS *os = lt_os;
   uint32_t spins = 0;

   if (!os)
      return;
   while (!lt_stop)
   {
      uint32_t tail = lt_tail;
      if (tail == lt_head)
      {
         if (++spins < SPINS)
            continue;
         spins = 0;
         lt_asleep = 1;
         BARRIER();
         if (tail == lt_head && !lt_stop)
            os->sleep();
         lt_asleep = 0;
         continue;
      }
      spins = 0;
      BARRIER();
      {
         const uint32_t *cmd = &lt_ring[tail & (RING_WORDS - 1)];
         uint32_t words = cmd[0] >> 8;
         draw(os, cmd);
         BARRIER();
         lt_tail = tail + words;
      }
   }
}

/* ---- the emulating thread ----------------------------------------------- */

static void publish(void)
{
   if (lt_head == lt_next)
      return;
   BARRIER();
   lt_head = lt_next;
   BARRIER();
   if (lt_asleep)
      lt_os->wake();
}

static void wait_for_room(uint32_t words)
{
   if (lt_next + words - lt_seen <= RING_WORDS)
      return;
   lt_seen = lt_tail;
   if (lt_next + words - lt_seen > RING_WORDS)
   {
      lt_stats.full++;
      publish();
      while (lt_next + words - (lt_seen = lt_tail) > RING_WORDS)
         if (lt_dead)
         {
            lt_seen = lt_next;      /* nobody reads it any more */
            break;
         }
   }
   BARRIER();
}

/* Room for one command, in one piece. */
static uint32_t *queue(int type, uint32_t words)
{
   uint32_t pos = lt_next & (RING_WORDS - 1), *cmd;
   words++;
   if (pos + words > RING_WORDS)
   {
      uint32_t rest = RING_WORDS - pos;
      wait_for_room(rest);
      lt_ring[pos] = CMD_WRAP | (rest << 8);
      lt_next += rest;
      pos = 0;
   }
   wait_for_room(words);
   cmd = &lt_ring[pos];
   cmd[0] = (uint32_t)type | (words << 8);
   lt_next += words;
   return cmd + 1;
}

void LineThreadFlush(void)
{
   uint32_t start;
   if (!lt_os)
      return;
   publish();
   if (lt_tail != lt_head)
   {
      start = lt_os->ticks();
      while (lt_tail != lt_head && !lt_dead) { }
      lt_stats.wait_ticks += lt_os->ticks() - start;
   }
   BARRIER();
}

void LineThreadTakeBackFor(int why)
{
   if (!lineThreadHasLine)
      return;
   LineThreadFlush();
   memcpy(tomRam8 + LINE_BASE, lt_line, sizeof(lt_line));
   lineThreadHasLine = 0;
   lineThreadDrawing = 0;
   /* Once in a while costs next to nothing.  If line after line needs it,
    * leave it to the emulating thread for a stretch. */
   lt_trouble += 4;
   if (lt_trouble > 40)
   {
      lt_trouble = 40;
      lt_rest    = 64;
   }
   lt_stats.taken_back++;
   lt_stats.why[why]++;
}

void LineThreadTakeBack(void) { LineThreadTakeBackFor(LINE_GUEST); }

bool LineThreadBeginLine(void)
{
   if (!lt_os || lt_dead)
      return false;
   if (lt_rest)
   {
      lt_rest--;
      return false;
   }
   if (!lineThreadHasLine)
   {
      /* Nothing is queued now, so the thread is not looking. */
      LineThreadFlush();
      memcpy(lt_line, tomRam8 + LINE_BASE, sizeof(lt_line));
      lineThreadClutDirty = 1;
      lineThreadHasLine   = 1;
   }
   lineThreadDrawing = 1;
   lt_stats.lines++;
   return true;
}

void LineThreadClear(uint16_t colour)
{
   if (lineThreadDiscard)
      return;
   queue(CMD_CLEAR, 1)[0] = ((uint32_t)colour << 16) | colour;
}

bool LineThreadBitmap(int32_t first, int32_t last, int delta,
      const uint8_t *source, uint32_t step, uint32_t phrases, uint32_t count,
      uint32_t pix, uint32_t rem, uint32_t hscale, uint32_t index,
      int depth, bool trans, bool rmw)
{
   struct Bitmap b;
   uint32_t *cmd, i;

   if (first < -LINE_LEFT || first >= LINE_PIXELS || last < -LINE_LEFT || last >= LINE_PIXELS)
      return false;
   if (hscale)
   {
      /* Phrases past the last visible pixel need no copying. */
      uint32_t used = ((pix + (rem + count * 0x20) / hscale) >> (6 - depth)) + 1;
      if (phrases > used)
         phrases = used;
   }
   if (phrases > 1024)
      return false;
   if (lineThreadDiscard)
      return true;
   if (lineThreadClutDirty)
   {
      memcpy(queue(CMD_CLUT, sizeof(lt_clut) / 4), tomRam8 + 0x400,
            sizeof(lt_clut));
      lineThreadClutDirty = 0;
   }
   b.first   = first;
   b.delta   = (int16_t)delta;
   b.count   = (uint16_t)count;
   b.pix     = (uint16_t)pix;
   b.rem     = (uint16_t)rem;
   b.hscale  = (uint16_t)hscale;
   b.phrases = (uint16_t)phrases;
   b.index   = (uint8_t)index;
   b.depth   = (uint8_t)depth;
   b.trans   = trans;
   b.rmw     = rmw;
   cmd = queue(CMD_BITMAP, BITMAP_WORDS + phrases * 2);
   memcpy(cmd, &b, sizeof(b));
   cmd += BITMAP_WORDS;
   for (i = 0; i < phrases; i++, source += step, cmd += 2)
   {
      cmd[0] = ((const uint32_t *)source)[0];
      cmd[1] = ((const uint32_t *)source)[1];
   }
   return true;
}

bool LineThreadOutput(const struct LineOutput *out)
{
   if (out->src + (uint32_t)out->width * 2 > LINE_PIXELS * 2)
      return false;
   memcpy(queue(CMD_OUTPUT, OUTPUT_WORDS), out, sizeof(*out));
   publish();
   if (lt_trouble)
      lt_trouble--;
   return true;
}

void LineThreadStart(const struct LineThreadOS *os)
{
   lt_stop = lt_asleep = lt_dead = 0;
   lt_head = lt_tail = lt_next = lt_seen = 0;
   lt_rest = lt_trouble = 0;
   lineThreadHasLine = lineThreadDrawing = 0;
   memset(&lt_stats, 0, sizeof(lt_stats));
   BARRIER();
   lt_os = os;
}

void LineThreadStop(void)
{
   const struct LineThreadOS *os = lt_os;
   if (!os)
      return;
   LineThreadTakeBack();
   lt_os   = NULL;
   lt_stop = 1;
   BARRIER();
   os->wake();
}

void LineThreadAbandon(void) { lt_dead = 1; }

void LineThreadGetStats(struct LineThreadStats *out) { *out = lt_stats; }
