/*
 * line_thread.h -- draws scan lines on a second CPU core.
 *
 * The emulating thread still walks the object list, since that has effects
 * the program can see.  Filling the line buffer and turning it into pixels
 * for the screen has none, so it is queued here: each command carries a copy
 * of everything it needs, sprite data and palette included, which makes the
 * result independent of when the other core gets to it.
 *
 * The line buffer has one owner at a time.  While the drawing thread has it,
 * anything that wants to look at tomRam8[0x1800..] on the emulating thread
 * must first call LineThreadTakeBack().
 *
 * It does nothing until the frontend calls LineThreadStart() and runs
 * LineThreadMain() on a thread of its own.
 */
#ifndef VJ_LINE_THREAD_H
#define VJ_LINE_THREAD_H

#include <boolean.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct LineThreadOS
{
   void (*sleep)(void);        /* on the drawing thread: until the next wake */
   void (*wake)(void);         /* a wake with no sleeper must be remembered */
   /* On the drawing thread, after each row: get it out of this core's cache,
    * so that the picture can be read past it.  NULL if not needed. */
   void (*clean)(const void *start, uint32_t bytes);
   uint32_t (*ticks)(void);    /* any clock, for LineThreadStats; may wrap */
};

/* Why the emulating thread had to take the line buffer back. */
enum
{
   LINE_GUEST,                 /* the program or a mode looked at it */
   LINE_KIND,                  /* a kind of sprite only the OP code draws */
   LINE_SOURCE,                /* ...sprite data outside RAM and cartridge */
   LINE_PLACE,                 /* ...too wide or too far out */
   LINE_WHYS
};

struct LineThreadStats
{
   uint32_t lines;             /* drawn by the thread */
   uint32_t taken_back;        /* line buffer handed back to the emulator */
   uint32_t why[LINE_WHYS];
   uint32_t full;              /* waits because the queue was full */
   uint32_t wait_ticks;        /* the emulator waiting for the thread */
};

void LineThreadStart(const struct LineThreadOS *os);
void LineThreadMain(void);     /* returns after LineThreadStop */
void LineThreadStop(void);
/* The thread died (callable from its crash handler).  The emulator stops
 * waiting for it and draws by itself from then on. */
void LineThreadAbandon(void);
void LineThreadGetStats(struct LineThreadStats *out);

/* ---- the emulating thread ---- */

extern uint8_t lineThreadHasLine;   /* the thread owns the line buffer */
extern uint8_t lineThreadDrawing;   /* ...and draws the current line */
extern uint8_t lineThreadClutDirty;
/* Nobody will see this frame: sprites and clears are not even queued.  A
 * program that reads the line buffer back sees an older line then. */
extern uint8_t lineThreadDiscard;

bool LineThreadBeginLine(void);     /* true: queue this line */
void LineThreadClear(uint16_t colour);        /* host byte order, as stored */
/* A bitmap line.  `first` counts pixels from the start of the line buffer;
 * `hscale` 0 is unscaled.  Source phrases are `step` bytes apart. */
bool LineThreadBitmap(int32_t first, int32_t last, int delta,
      const uint8_t *source, uint32_t step, uint32_t phrases, uint32_t count,
      uint32_t pix, uint32_t rem, uint32_t hscale, uint32_t index,
      int depth, bool trans, bool rmw);
struct LineOutput
{
   uint32_t *row;
   const uint32_t *table;      /* 16-bit pixel to XRGB8888 */
   uint32_t  border;
   uint16_t  left, src, width, repeat;   /* src in bytes */
   uint16_t  fill_from, fill_to;
};
bool LineThreadOutput(const struct LineOutput *out);
void LineThreadTakeBack(void);
void LineThreadTakeBackFor(int why);
void LineThreadFlush(void);         /* until everything queued is drawn */

#ifdef __cplusplus
}
#endif
#endif
