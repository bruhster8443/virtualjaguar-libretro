/* One log file per launch: events, the core's messages, and once a second a
 * summary of where the frame time went. */
#include "logger.h"
#include "line_thread.h"
#include "risc_jit.h"

#include <stdio.h>
#include <string.h>

#define MAX_COUNTERS        16
#define CORE_LINES_PER_SEC  50
#define LOG_FLUSH_MS        30000
/* Reading the clock twice per chip call costs time of its own, so the chips
 * are timed in one frame out of this many. */
#define SAMPLE_EVERY        8
#define LOG_BUFFER          (128 * 1024)

static FILE *file;
static Uint32 started, flushed;
static char buffer[LOG_BUFFER];

static struct retro_perf_counter *counters[MAX_COUNTERS];
static retro_perf_tick_t last_total[MAX_COUNTERS], last_calls[MAX_COUNTERS];
static int counter_count;

static Uint64 frequency, window_start;
static double target;
static unsigned frames, late_frames, duplicates, video_w, video_h;
static Uint64 sum_run, sum_draw, sum_present, max_run, min_run;
static Uint32 queue_min, queue_max;
static unsigned underruns, drops, core_lines, core_skipped;
static unsigned frame_number, sampled;
static int sampling;
static struct RiscJitStats last_jit[2];
static struct LineThreadStats last_lines;
static Uint64 sum_upload;

static double ms(Uint64 ticks)
{
   return ticks * 1000.0 / frequency;
}

void log_line(const char *fmt, ...)
{
   va_list args;
   if (!file)
      return;
   fprintf(file, "[%9.3f] ", (SDL_GetTicks() - started) / 1000.0);
   va_start(args, fmt);
   vfprintf(file, fmt, args);
   va_end(args);
   fputc('\n', file);
   if (SDL_GetTicks() - flushed >= LOG_FLUSH_MS)
      log_flush();
}

void log_flush(void)
{
   if (file)
      fflush(file);
   flushed = SDL_GetTicks();
}

void log_core(enum retro_log_level level, const char *fmt, va_list args)
{
   static const char *const name[] = { "debug", "info", "warn", "error" };
   size_t len = strlen(fmt);

   if (!file || level < RETRO_LOG_INFO)
      return;
   /* A chatty core must not slow down what is being measured. */
   if (level < RETRO_LOG_ERROR && ++core_lines > CORE_LINES_PER_SEC)
   {
      core_skipped++;
      return;
   }
   fprintf(file, "[%9.3f] core %s: ", (SDL_GetTicks() - started) / 1000.0,
           name[level <= RETRO_LOG_ERROR ? level : RETRO_LOG_ERROR]);
   vfprintf(file, fmt, args);
   if (!len || fmt[len - 1] != '\n')
      fputc('\n', file);
   if (level >= RETRO_LOG_ERROR)
      log_flush();
}

void log_open(const char *dir)
{
   char path[1024], previous[1024];

   snprintf(path, sizeof(path), "%s/virtualjaguar.log", dir);
   snprintf(previous, sizeof(previous), "%s/virtualjaguar-previous.log", dir);
   /* Keep the last run, in case the app is reopened before the log is read. */
   remove(previous);
   rename(path, previous);
   file = fopen(path, "w");
   if (file)
      setvbuf(file, buffer, _IOFBF, sizeof(buffer));
   started = SDL_GetTicks();
   frequency = SDL_GetPerformanceFrequency();
   log_line("Virtual Jaguar for Wii U, built %s %s", __DATE__, __TIME__);
   log_line("Once a second in game: speed, frame times (ms per frame), then "
            "each chip's time (ms per frame, calls per frame).");
   log_line("Chips are timed in one frame of %d.", SAMPLE_EVERY);
   log_line("Chip timers overlap: 68k includes gpu_sync and dsp_sync; gpu and "
            "dsp include their sync part; op includes GPU work it starts. "
            "Do not add them up.");
}

void log_crash(const char *dir, const char *text)
{
   char path[1024];
   FILE *report;

   snprintf(path, sizeof(path), "%s/Logs/crash.txt", dir);
   if ((report = fopen(path, "w")))
   {
      fputs(text, report);
      fclose(report);
   }
   log_line("CRASHED: %s", text);
   log_close();
}

void log_close(void)
{
   if (!file)
      return;
   log_line("closed normally");
   fclose(file);
   file = NULL;
}

/* ---- the core's timers ------------------------------------------------- */

static retro_time_t perf_time_usec(void)
{
   return (retro_time_t)(SDL_GetPerformanceCounter() * 1000000.0 /
                         SDL_GetPerformanceFrequency());
}

static uint64_t perf_cpu_features(void) { return 0; }

static retro_perf_tick_t perf_counter(void)
{
   return SDL_GetPerformanceCounter();
}

static void perf_register(struct retro_perf_counter *counter)
{
   if (counter_count >= MAX_COUNTERS)
      return;
   counters[counter_count++] = counter;
   counter->registered = true;
}

static void perf_start(struct retro_perf_counter *counter)
{
   if (!sampling)
      return;
   counter->call_cnt++;
   counter->start = SDL_GetPerformanceCounter();
}

static void perf_stop(struct retro_perf_counter *counter)
{
   if (!sampling)
      return;
   counter->total += SDL_GetPerformanceCounter() - counter->start;
}

static void perf_print(void) {}

void log_perf_interface(struct retro_perf_callback *cb)
{
   counter_count = 0;
   memset(last_total, 0, sizeof(last_total));
   memset(last_calls, 0, sizeof(last_calls));
   cb->get_time_usec = perf_time_usec;
   cb->get_cpu_features = perf_cpu_features;
   cb->get_perf_counter = perf_counter;
   cb->perf_register = perf_register;
   cb->perf_start = perf_start;
   cb->perf_stop = perf_stop;
   cb->perf_log = perf_print;
}

/* ---- once-a-second summary --------------------------------------------- */

static void reset_window(void)
{
   int i;

   window_start = SDL_GetPerformanceCounter();
   frames = late_frames = duplicates = underruns = drops = sampled = 0;
   sum_run = sum_draw = sum_present = max_run = sum_upload = 0;
   min_run = (Uint64)-1;
   queue_min = (Uint32)-1;
   queue_max = 0;
   core_lines = core_skipped = 0;
   for (i = 0; i < counter_count; i++)
   {
      last_total[i] = counters[i]->total;
      last_calls[i] = counters[i]->call_cnt;
   }
}

void log_game_start(double target_fps)
{
   target = target_fps;
   video_w = video_h = 0;
   RiscJitGetStats(0, &last_jit[0]);
   RiscJitGetStats(1, &last_jit[1]);
   LineThreadGetStats(&last_lines);
   log_line("game running, target %.2f FPS, %d chip timers", target,
            counter_count);
   reset_window();
}

void log_video(unsigned w, unsigned h, int duplicate)
{
   if (duplicate)
   {
      duplicates++;
      return;
   }
   if (w != video_w || h != video_h)
   {
      video_w = w;
      video_h = h;
      log_line("video size %ux%u", w, h);
   }
}

void log_upload(Uint64 ticks) { sum_upload += ticks; }

void log_audio(Uint32 queued_bytes, int dropped)
{
   if (!queued_bytes)
      underruns++;
   if (dropped)
      drops++;
   if (queued_bytes < queue_min)
      queue_min = queued_bytes;
   if (queued_bytes > queue_max)
      queue_max = queued_bytes;
}

static void report(Uint64 now)
{
   char chips[768];
   size_t used = 0;
   double seconds = (double)(now - window_start) / frequency;
   int i;

   log_line("speed %.1f/%.0f FPS | run avg %.1f min %.1f max %.1f | draw %.1f "
            "| present %.1f | over budget %u/%u | repeated frames %u",
            frames / seconds, target, ms(sum_run) / frames, ms(min_run),
            ms(max_run), ms(sum_draw) / frames, ms(sum_present) / frames,
            late_frames, frames, duplicates);
   chips[0] = '\0';
   for (i = 0; sampled && i < counter_count && used < sizeof(chips) - 80; i++)
   {
      const char *name = counters[i]->ident;
      if (!strncmp(name, "vj_", 3))
         name += 3;
      used += snprintf(chips + used, sizeof(chips) - used, " %s %.2f (%.0f)",
            name, ms(counters[i]->total - last_total[i]) / sampled,
            (double)(counters[i]->call_cnt - last_calls[i]) / sampled);
   }
   log_line("chips:%s", chips);
   {
      struct LineThreadStats lines;
      LineThreadGetStats(&lines);
      log_line("picture: copy %.2f ms | second core: %u lines per frame, "
               "waited for it %.2f ms, full %u | handed back per frame: program %u, "
               "sprite kind %u, source %u, place %u",
               ms(sum_upload) / frames,
               (lines.lines - last_lines.lines) / frames,
               ms(lines.wait_ticks - last_lines.wait_ticks) / frames,
               lines.full - last_lines.full,
               (lines.why[LINE_GUEST] - last_lines.why[LINE_GUEST]) / frames,
               (lines.why[LINE_KIND] - last_lines.why[LINE_KIND]) / frames,
               (lines.why[LINE_SOURCE] - last_lines.why[LINE_SOURCE]) / frames,
               (lines.why[LINE_PLACE] - last_lines.why[LINE_PLACE]) / frames);
      last_lines = lines;
   }
   log_line("audio: queued %u..%u bytes, ran dry %u times, dropped %u blocks",
            queue_min == (Uint32)-1 ? 0 : queue_min, queue_max, underruns, drops);
   for (i = 0; i < 2; i++)
   {
      struct RiscJitStats now_jit;
      double total;

      RiscJitGetStats(i, &now_jit);
      total = (double)(now_jit.cycles_total - last_jit[i].cycles_total);
      if (total > 0)
         log_line("jit %s: native %.1f%% | new blocks %u, reused %u, dropped %u, "
                  "flushes %u | code %u KB | per frame: interpreted %u, "
                  "stepped %u, slice ends %u", i ? "dsp" : "gpu",
                  100.0 * (now_jit.cycles_jit - last_jit[i].cycles_jit) / total,
                  now_jit.blocks - last_jit[i].blocks,
                  now_jit.relinks - last_jit[i].relinks,
                  now_jit.invalidated - last_jit[i].invalidated,
                  now_jit.flushes, now_jit.code_bytes / 1024,
                  (now_jit.exit_bail - last_jit[i].exit_bail) / frames,
                  (now_jit.steps - last_jit[i].steps) / frames,
                  (now_jit.exit_budget - last_jit[i].exit_budget) / frames);
      if (total > 0)
      {
         /* The three instructions handed to the interpreter most. */
         char top[160];
         size_t length = 0;
         int rank;

         top[0] = '\0';
         for (rank = 0; rank < 3; rank++)
         {
            uint32_t most = 0;
            int op, best = -1;
            for (op = 0; op < 64; op++)
            {
               uint32_t n = now_jit.bail_op[op] - last_jit[i].bail_op[op];
               if (n > most)
               {
                  most = n;
                  best = op;
               }
            }
            if (best < 0)
               break;
            length += snprintf(top + length, sizeof(top) - length,
                  " op%d %.0f/frame at $%06X", best, (double)most / frames,
                  (unsigned)now_jit.bail_addr[best] & 0xFFFFFF);
            now_jit.bail_op[best] = last_jit[i].bail_op[best];
         }
         if (top[0])
            log_line("jit %s interpreted:%s", i ? "dsp" : "gpu", top);
         RiscJitGetStats(i, &now_jit);
      }
      last_jit[i] = now_jit;
   }
   if (core_skipped)
      log_line("%u core messages left out this second", core_skipped);
}

void log_frame(const log_frame_t *frame)
{
   Uint64 now = SDL_GetPerformanceCounter();

   frames++;
   sampled += sampling;
   sampling = ++frame_number % SAMPLE_EVERY == 0;
   sum_run += frame->run;
   sum_draw += frame->draw;
   sum_present += frame->present;
   if (frame->run > max_run)
      max_run = frame->run;
   if (frame->run < min_run)
      min_run = frame->run;
   if (ms(frame->run + frame->draw + frame->present) > 1000.0 / target)
      late_frames++;
   if (now - window_start >= frequency)
   {
      report(now);
      reset_window();
   }
}
