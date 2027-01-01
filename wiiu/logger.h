#ifndef VJ_LOGGER_H
#define VJ_LOGGER_H

#include "libretro.h"
#include <SDL.h>
#include <stdarg.h>

/* Where the time of one emulated frame went, in performance-counter ticks. */
typedef struct
{
   Uint64 run, draw, present;
} log_frame_t;

void log_open(const char *dir);
void log_close(void);
/* Lines are kept in memory and written every LOG_FLUSH_MS, so that the SD
 * card is idle most of the time.  This writes them now. */
void log_flush(void);
/* After a crash the stream may be mid-write: starts a separate file. */
void log_crash(const char *dir, const char *text);
void log_line(const char *fmt, ...);
void log_core(enum retro_log_level level, const char *fmt, va_list args);

/* Answers RETRO_ENVIRONMENT_GET_PERF_INTERFACE, the core's per-chip timers. */
void log_perf_interface(struct retro_perf_callback *cb);
void log_game_start(double target_fps);
void log_frame(const log_frame_t *frame);
void log_audio(Uint32 queued_bytes, int dropped);
void log_upload(Uint64 ticks);     /* copying the picture, part of run */
void log_video(unsigned w, unsigned h, int duplicate);

#endif
