/* One log file per launch: events, the core's messages, and once a second a
 * summary of where the frame time went. */
#include "logger.h"
#include "line_thread.h"
#include "risc_jit.h"
#include "blitter.h"
#include "dsp.h"
#include "gpu.h"
#include "jaguar.h"
#include "m68000/m68kinterface.h"
#include "vjag_memory.h"

#include <stdio.h>
#include <string.h>

#define MAX_COUNTERS        16
#define CORE_LINES_PER_SEC  50
#define LOG_FLUSH_MS        30000
/* Reading the clock twice per chip call costs time of its own, so the chips
 * are timed in one frame out of this many. */
#define SAMPLE_EVERY        8
#define LOG_BUFFER          (256 * 1024)

static FILE *file;
static Uint32 started;
/* Lines collect in one buffer while the other is being written.  The SD card
 * can take seconds over a write, so a thread does it, not the game. */
static char buffer[2][LOG_BUFFER];
static size_t filled;
static int filling;
static SDL_mutex *lines_lock, *file_lock;
static SDL_sem *stop_writer;
static SDL_Thread *writer;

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

static void write_lines(void)
{
   const char *text;
   size_t size;

   if (!file)
      return;
   SDL_LockMutex(file_lock);
   SDL_LockMutex(lines_lock);
   text = buffer[filling];
   size = filled;
   filling ^= 1;
   filled = 0;
   SDL_UnlockMutex(lines_lock);
   if (size)
   {
      fwrite(text, 1, size, file);
      fflush(file);
   }
   SDL_UnlockMutex(file_lock);
}

static int writer_main(void *unused)
{
   (void)unused;
   SDL_SetThreadPriority(SDL_THREAD_PRIORITY_LOW);
   while (SDL_SemWaitTimeout(stop_writer, LOG_FLUSH_MS) == SDL_MUTEX_TIMEDOUT)
      write_lines();
   return 0;
}

void log_line(const char *fmt, ...)
{
   char line[1200];
   va_list args;
   int used, more, full;

   if (!file)
      return;
   used = snprintf(line, sizeof(line), "[%9.3f] ",
                   (SDL_GetTicks() - started) / 1000.0);
   va_start(args, fmt);
   more = vsnprintf(line + used, sizeof(line) - used - 1, fmt, args);
   va_end(args);
   if (more < 0)
      return;
   used += more;
   if (used > (int)sizeof(line) - 2)
      used = (int)sizeof(line) - 2;
   line[used++] = '\n';
   SDL_LockMutex(lines_lock);
   full = filled + used > LOG_BUFFER;
   if (!full)
   {
      memcpy(buffer[filling] + filled, line, used);
      filled += used;
   }
   SDL_UnlockMutex(lines_lock);
   /* Half a minute is some 50 KB, so this takes a very slow card. */
   if (full)
      write_lines();
}

void log_flush(void)
{
   write_lines();
}

void log_core(enum retro_log_level level, const char *fmt, va_list args)
{
   static const char *const name[] = { "debug", "info", "warn", "error" };
   char text[1024];

   if (!file || level < RETRO_LOG_INFO)
      return;
   /* A chatty core must not slow down what is being measured. */
   if (level < RETRO_LOG_ERROR && ++core_lines > CORE_LINES_PER_SEC)
   {
      core_skipped++;
      return;
   }
   vsnprintf(text, sizeof(text), fmt, args);
   text[strcspn(text, "\r\n")] = '\0';
   log_line("core %s: %s",
            name[level <= RETRO_LOG_ERROR ? level : RETRO_LOG_ERROR], text);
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
   started = SDL_GetTicks();
   lines_lock  = SDL_CreateMutex();
   file_lock   = SDL_CreateMutex();
   stop_writer = SDL_CreateSemaphore(0);
   writer = SDL_CreateThread(writer_main, "vj log", NULL);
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
   if (writer)
   {
      SDL_SemPost(stop_writer);
      SDL_WaitThread(writer, NULL);
      writer = NULL;
   }
   write_lines();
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

/* ---- profile, in the sampled frames only -------------------------------- */

extern uint32_t gpu_pc;

/* Where the GPU and the 68000 are after each slice: a loop they spend their
 * time in shows up again and again. */
static unsigned short gpu_at[2048];
static struct { Uint32 pc; unsigned hits; } cpu_at[256];
static unsigned slices;

static uint32_t census_clock(void)
{
   return (uint32_t)SDL_GetPerformanceCounter();
}

static void count_slice(void)
{
   Uint32 pc = m68k_get_reg(NULL, M68K_REG_PC) & 0xFFFFF0;
   int i = (pc >> 4) & 255;

   slices++;
   if (GPUIsRunning() && gpu_pc - 0xF03000u < 0x1000u)
      gpu_at[(gpu_pc & 0xFFF) >> 1]++;
   if (cpu_at[i].pc == pc)
      cpu_at[i].hits++;
   else if (!cpu_at[i].hits || !--cpu_at[i].hits)
   {
      cpu_at[i].pc   = pc;
      cpu_at[i].hits = 1;
   }
}

static void profile(int on)
{
   blitCensusClock = on ? census_clock : NULL;
   jaguarSliceHook = on ? count_slice : NULL;
}

static void report_profile(void)
{
   char code[256];
   int i, n, best;
   size_t used;

   for (n = 0; n < 4; n++)
   {
      struct BlitKind *k = blitCensus;
      for (i = 1; i < BLIT_KINDS; i++)
         if (blitCensus[i].ticks > k->ticks)
            k = &blitCensus[i];
      if (!k->calls || ms(k->ticks) < 0.3 * sampled)
         break;
      log_line("blit: %.2f ms per frame | cmd %08X a1 %08X a2 %08X | %u calls, "
               "%u pixels, %.0f ns each | from %03Xxxx to %03Xxxx",
               ms(k->ticks) / sampled, (unsigned)k->cmd, (unsigned)k->a1_flags,
               (unsigned)k->a2_flags, k->calls / sampled, k->pixels / sampled,
               k->pixels ? ms(k->ticks) * 1e6 / k->pixels : 0.0,
               (unsigned)k->from, (unsigned)k->to);
      k->ticks = 0;
   }
   memset(blitCensus, 0, sizeof(blitCensus));

   for (best = 0, i = 1; i < 2048; i++)
      if (gpu_at[i] > gpu_at[best])
         best = i;
   if (gpu_at[best] * 20u > slices)
   {
      int from = best - 14 < 0 ? 0 : best - 14;
      for (used = 0, i = from; i < from + 30 && i < 2048; i++)
         used += snprintf(code + used, sizeof(code) - used, "%s%04X",
               i == best ? " >" : " ", GPUReadWord(0xF03000 + i * 2, GPU));
      log_line("gpu is at $%05X in %u%% of slices:%s", 0xF03000 + best * 2,
               gpu_at[best] * 100u / slices, code);
   }
   memset(gpu_at, 0, sizeof(gpu_at));

   for (best = 0, i = 1; i < 256; i++)
      if (cpu_at[i].hits > cpu_at[best].hits)
         best = i;
   if (cpu_at[best].hits * 10u > slices)
   {
      Uint32 pc = cpu_at[best].pc;
      const uint8_t *at = pc < 0x1FFF00 ? jaguarMainRAM + pc
                        : pc >= 0x800000 && pc < 0xDFF000 && JaguarCartReadsPlain()
                        ? jaguarMainROM + (pc - 0x800000) : NULL;
      for (used = 0, i = 0; at && i < 24; i++)
         used += snprintf(code + used, sizeof(code) - used, " %02X%02X",
                          at[i * 2], at[i * 2 + 1]);
      code[used] = '\0';
      log_line("68000 is at $%06X in %u%% of slices:%s", (unsigned)pc,
               cpu_at[best].hits * 100u / slices, code);
   }
   memset(cpu_at, 0, sizeof(cpu_at));
   slices = 0;
}

static void report(Uint64 now)
{
   char chips[768];
   size_t used = 0;
   double seconds = (double)(now - window_start) / frequency;
   int i;

   log_line("speed %.1f/%.0f FPS | run avg %.1f min %.1f max %.1f | draw %.1f "
            "| present %.1f | over budget %u/%u | pictures skipped %u",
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
   if (sampled)
      report_profile();
   if (core_skipped)
      log_line("%u core messages left out this second", core_skipped);
}

void log_frame(const log_frame_t *frame)
{
   Uint64 now = SDL_GetPerformanceCounter();

   frames++;
   sampled += sampling;
   sampling = ++frame_number % SAMPLE_EVERY == 0;
   profile(sampling);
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
