#include "platform.h"
#include "logger.h"
#include "line_thread.h"
#include "risc_jit.h"

#include <coreinit/cache.h>
#include <coreinit/codegen.h>
#include <coreinit/context.h>
#include <coreinit/core.h>
#include <coreinit/event.h>
#include <coreinit/exception.h>
#include <coreinit/foreground.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <coreinit/memory.h>
#include <gx2/display.h>
#include <gx2/event.h>
#include <gx2/mem.h>
#include <gx2/state.h>
#include <gx2/swap.h>
#include <padscore/kpad.h>
#include <padscore/wpad.h>
#include <sysapp/launch.h>
#include <vpad/input.h>
#include <whb/sdcard.h>

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#define STICK_DEADZONE 0.5f

static char sd_root[256];
static char data_dir[512];
static uint32_t drc_held;
static int touch_held, touch_x, touch_y;
static uint32_t pro_held[4];

typedef struct { uint32_t from, to; } map_t;

static uint32_t translate(uint32_t in, const map_t *map, size_t count)
{
   uint32_t out = 0;
   size_t i;
   for (i = 0; i < count; i++)
      if (in & map[i].from)
         out |= map[i].to;
   return out;
}

static uint32_t stick(float x, float y)
{
   uint32_t out = 0;
   if (x < -STICK_DEADZONE) out |= PAD_LEFT;
   if (x >  STICK_DEADZONE) out |= PAD_RIGHT;
   if (y >  STICK_DEADZONE) out |= PAD_UP;
   if (y < -STICK_DEADZONE) out |= PAD_DOWN;
   return out;
}

static uint32_t right_stick(float x, float y)
{
   uint32_t dir = stick(x, y);     /* UP to RIGHT are bits 0 to 3 */
   return dir * PAD_RUP;
}

void plat_init(void)
{
   WHBMountSdCard();
   snprintf(sd_root, sizeof(sd_root), "%s", WHBGetSdCardMountPath());
   snprintf(data_dir, sizeof(data_dir), "%s/virtualjaguar", sd_root);
   mkdir(data_dir, 0777);

   KPADInit();
   WPADEnableURCC(TRUE);
}

void plat_shutdown(void)
{
   KPADShutdown();
   WHBUnmountSdCard();
}

uint32_t plat_buttons(void)
{
   static const map_t drc_map[] = {
      { VPAD_BUTTON_UP, PAD_UP }, { VPAD_BUTTON_DOWN, PAD_DOWN },
      { VPAD_BUTTON_LEFT, PAD_LEFT }, { VPAD_BUTTON_RIGHT, PAD_RIGHT },
      { VPAD_BUTTON_A, PAD_A }, { VPAD_BUTTON_B, PAD_B },
      { VPAD_BUTTON_X, PAD_X }, { VPAD_BUTTON_Y, PAD_Y },
      { VPAD_BUTTON_L, PAD_L }, { VPAD_BUTTON_R, PAD_R },
      { VPAD_BUTTON_ZL, PAD_ZL }, { VPAD_BUTTON_ZR, PAD_ZR },
      { VPAD_BUTTON_PLUS, PAD_PLUS }, { VPAD_BUTTON_MINUS, PAD_MINUS },
      { VPAD_BUTTON_STICK_L, PAD_STICKL }, { VPAD_BUTTON_STICK_R, PAD_STICKR },
      { VPAD_BUTTON_HOME, PAD_HOME }
   };
   static const map_t pro_map[] = {
      { WPAD_PRO_BUTTON_UP, PAD_UP }, { WPAD_PRO_BUTTON_DOWN, PAD_DOWN },
      { WPAD_PRO_BUTTON_LEFT, PAD_LEFT }, { WPAD_PRO_BUTTON_RIGHT, PAD_RIGHT },
      { WPAD_PRO_BUTTON_A, PAD_A }, { WPAD_PRO_BUTTON_B, PAD_B },
      { WPAD_PRO_BUTTON_X, PAD_X }, { WPAD_PRO_BUTTON_Y, PAD_Y },
      { WPAD_PRO_TRIGGER_L, PAD_L }, { WPAD_PRO_TRIGGER_R, PAD_R },
      { WPAD_PRO_TRIGGER_ZL, PAD_ZL }, { WPAD_PRO_TRIGGER_ZR, PAD_ZR },
      { WPAD_PRO_BUTTON_PLUS, PAD_PLUS }, { WPAD_PRO_BUTTON_MINUS, PAD_MINUS },
      { WPAD_PRO_BUTTON_STICK_L, PAD_STICKL },
      { WPAD_PRO_BUTTON_STICK_R, PAD_STICKR },
      { WPAD_PRO_BUTTON_HOME, PAD_HOME }
   };
   VPADStatus drc;
   VPADReadError drc_error = VPAD_READ_SUCCESS;
   uint32_t out;
   int chan;

   /* "No samples" means nothing changed, so keep the last state. */
   if (VPADRead(VPAD_CHAN_0, &drc, 1, &drc_error) > 0 &&
       drc_error == VPAD_READ_SUCCESS)
   {
      drc_held = translate(drc.hold, drc_map,
                           sizeof(drc_map) / sizeof(drc_map[0])) |
                 stick(drc.leftStick.x, drc.leftStick.y) |
                 right_stick(drc.rightStick.x, drc.rightStick.y);
      touch_held = drc.tpNormal.touched != 0;
      if (touch_held && drc.tpNormal.validity == VPAD_VALID)
      {
         VPADTouchData at;
         VPADGetTPCalibratedPoint(VPAD_CHAN_0, &at, &drc.tpNormal);
         touch_x = at.x;
         touch_y = at.y;
      }
   }
   else if (drc_error == VPAD_READ_INVALID_CONTROLLER)
   {
      drc_held = 0;
      touch_held = 0;
   }
   out = drc_held;

   for (chan = 0; chan < 4; chan++)
   {
      KPADStatus pad;
      KPADError error = KPAD_ERROR_OK;

      if (KPADReadEx((KPADChan)chan, &pad, 1, &error) > 0 &&
          error == KPAD_ERROR_OK && pad.extensionType == WPAD_EXT_PRO_CONTROLLER)
         pro_held[chan] = translate(pad.pro.hold, pro_map,
                                    sizeof(pro_map) / sizeof(pro_map[0])) |
                          stick(pad.pro.leftStick.x, pad.pro.leftStick.y) |
                          right_stick(pad.pro.rightStick.x,
                                      pad.pro.rightStick.y);
      else if (error != KPAD_ERROR_OK && error != KPAD_ERROR_NO_SAMPLES)
         pro_held[chan] = 0;
      out |= pro_held[chan];
   }
   return out;
}

void plat_home_overlay(int enabled)
{
   OSEnableHomeButtonMenu(enabled ? TRUE : FALSE);
}

void plat_quit_to_system(void)
{
   SYSLaunchMenu();
}

int plat_touch(int *x, int *y)
{
   if (touch_held)
   {
      *x = touch_x;
      *y = touch_y;
   }
   return touch_held;
}

/* SDL would show each window as soon as it is drawn.  Both have to be there
 * first, or the GamePad would flicker between them. */
Uint32 plat_window_flags(void)
{
   return SDL_WINDOW_WIIU_PREVENT_SWAP;
}

Uint32 plat_pad_window_flags(void)
{
   return SDL_WINDOW_WIIU_PREVENT_SWAP | SDL_WINDOW_WIIU_GAMEPAD_ONLY;
}

/* SDL copies the app's window to both screens.  With the number pad there,
 * the GamePad must never get the game at all: the screen buffer may be on
 * display already, and the game would show in strips before the number pad
 * covers it again.  The linker sends SDL's copies through here. */
static int gamepad_gets = 1;

void __real_GX2CopyColorBufferToScanBuffer(const GX2ColorBuffer *buffer,
      GX2ScanTarget target);
void __wrap_GX2CopyColorBufferToScanBuffer(const GX2ColorBuffer *buffer,
      GX2ScanTarget target);

void __wrap_GX2CopyColorBufferToScanBuffer(const GX2ColorBuffer *buffer,
      GX2ScanTarget target)
{
   if (gamepad_gets || target != GX2_SCAN_TARGET_DRC)
      __real_GX2CopyColorBufferToScanBuffer(buffer, target);
}

void plat_gamepad_gets(int on) { gamepad_gets = on; }

void plat_swap(void)
{
   GX2SwapScanBuffers();
   GX2Flush();
}

void plat_screens(int tv, int gamepad)
{
   GX2SetTVEnable(tv ? TRUE : FALSE);
   GX2SetDRCEnable(gamepad ? TRUE : FALSE);
}

const char *plat_sd_root(void)  { return sd_root; }
const char *plat_data_dir(void) { return data_dir; }

/* Writes "return value" into the code area, then calls it. */
static int generate_and_run(uint32_t *code, uint16_t value)
{
   int (*function)(void) = (int (*)(void))code;

   if (!OSSwitchSecCodeGenMode(CODEGEN_RW_))
   {
      log_line("code test: could not make the area writable");
      return 0;
   }
   code[0] = 0x38600000u | value;   /* li r3, value */
   code[1] = 0x4E800020u;           /* blr          */
   DCFlushRange(code, 8);
   ICInvalidateRange(code, 8);
   if (!OSSwitchSecCodeGenMode(CODEGEN_R_X))
   {
      log_line("code test: could not make the area executable");
      return 0;
   }
   log_line("code test: calling generated code, expecting %d", value);
   log_flush();
   return function() == value;
}

int plat_test_codegen(void)
{
   void *address = NULL;
   uint32_t size = 0, core, home;
   Uint64 start;
   int i, passed;

   OSGetCodegenVirtAddrRange(&address, &size);
   core = OSGetCodegenCore();
   home = OSGetCoreId();
   log_line("code test: area %p, %u bytes, allowed core %u, app on core %u",
            address, (unsigned)size, (unsigned)core, (unsigned)home);
   if (!address || size < 8 || core > 2)
      return 0;

   if (core != home)
      OSSetThreadAffinity(OSGetCurrentThread(), 1 << core);

   /* Twice with different values, to prove code can be replaced. */
   passed = generate_and_run((uint32_t *)address, 42) &&
            generate_and_run((uint32_t *)address, 1234);
   if (passed)
   {
      start = SDL_GetPerformanceCounter();
      for (i = 0; i < 1000; i++)
      {
         OSSwitchSecCodeGenMode(CODEGEN_RW_);
         OSSwitchSecCodeGenMode(CODEGEN_R_X);
      }
      log_line("code test: 1000 write/run switches took %.2f ms",
               (SDL_GetPerformanceCounter() - start) * 1000.0 /
               SDL_GetPerformanceFrequency());
   }

   if (core != home)
      OSSetThreadAffinity(OSGetCurrentThread(), 1 << home);
   return passed;
}

static int write_code(void *dst, const void *src, uint32_t size)
{
   if (!OSSwitchSecCodeGenMode(CODEGEN_RW_))
      return 0;
   memcpy(dst, src, size);
   DCFlushRange(dst, size);
   ICInvalidateRange(dst, size);
   return OSSwitchSecCodeGenMode(CODEGEN_R_X) ? 1 : 0;
}

void plat_jit(int enabled)
{
   void *address = NULL;
   uint32_t size = 0, core = OSGetCodegenCore();

   OSGetCodegenVirtAddrRange(&address, &size);
   if (!enabled || !address || core > 2)
   {
      RiscJitSetMemory(NULL, 0, NULL);
      return;
   }
   /* Only this core may switch the area, so the emulator stays on it. */
   if (OSGetCoreId() != core)
      OSSetThreadAffinity(OSGetCurrentThread(), 1 << core);
   RiscJitSetMemory(address, size, write_code);
}

/* ---- the other cores ---------------------------------------------------- */

#define WORKER_STACK (64 * 1024)
/* One step below the app's, so that the system's own threads go first. */
#define WORKER_PRIORITY 17

static OSThread worker __attribute__((aligned(8)));
static uint8_t worker_stack[WORKER_STACK] __attribute__((aligned(16)));
static OSEvent line_event;
static int line_thread_running;
static volatile uint32_t worker_crash;     /* where, or 0 */
static void (*volatile on_worker_crash)(void);

static void end_worker(void)
{
   OSExitThread(0);
}

/* A crash there ends that thread only; the game goes on with one core. */
static BOOL worker_exception(OSContext *context)
{
   if (worker_crash)
      return FALSE;
   worker_crash = context->srr0 ? context->srr0 : 1;
   if (on_worker_crash)
      on_worker_crash();
   context->srr0   = (uint32_t)(uintptr_t)end_worker;
   context->gpr[1] = (uint32_t)(uintptr_t)(worker_stack + WORKER_STACK - 64);
   *(uint32_t *)(uintptr_t)context->gpr[1] = 0;
   return TRUE;
}

static void catch_worker_crashes(void)
{
   OSSetExceptionCallbackEx(OS_EXCEPTION_MODE_THREAD, OS_EXCEPTION_TYPE_DSI, worker_exception);
   OSSetExceptionCallbackEx(OS_EXCEPTION_MODE_THREAD, OS_EXCEPTION_TYPE_ISI, worker_exception);
   OSSetExceptionCallbackEx(OS_EXCEPTION_MODE_THREAD, OS_EXCEPTION_TYPE_PROGRAM, worker_exception);
   OSSetExceptionCallbackEx(OS_EXCEPTION_MODE_THREAD, OS_EXCEPTION_TYPE_ALIGNMENT, worker_exception);
}

static int start_worker(OSThreadEntryPointFn entry, int core, const char *name)
{
   worker_crash = 0;
   if (!OSCreateThread(&worker, entry, 0, NULL, worker_stack + WORKER_STACK,
            WORKER_STACK, WORKER_PRIORITY,
            (OSThreadAttributes)(1 << core)))
      return 0;
   OSSetThreadName(&worker, name);
   OSResumeThread(&worker);
   return 1;
}

static void line_sleep(void)     { OSWaitEvent(&line_event); }
static void line_wake(void)      { OSSignalEvent(&line_event); }
static uint32_t line_ticks(void) { return (uint32_t)OSGetTick(); }
/* The picture is copied by DMA, which does not look into this core's cache. */
static void line_clean(const void *start, uint32_t bytes)
{
   DCStoreRangeNoSync((void *)(uintptr_t)start, bytes);
}
static const struct LineThreadOS line_os = {
   line_sleep, line_wake, line_clean, line_ticks
};

static int line_main(int argc, void *argv)
{
   (void)argc;
   (void)argv;
   catch_worker_crashes();
   LineThreadMain();
   return 0;
}

void plat_line_thread(int enabled)
{
   if (!enabled)
   {
      if (!line_thread_running)
         return;
      LineThreadStop();
      OSJoinThread(&worker, NULL);
      line_thread_running = 0;
      on_worker_crash = NULL;
      if (worker_crash)
         log_line("drawing thread: CRASHED at %08X", (unsigned)worker_crash);
      return;
   }
   if (line_thread_running)
      return;
   OSInitEvent(&line_event, FALSE, OS_EVENT_MODE_AUTO);
   on_worker_crash = LineThreadAbandon;
   LineThreadStart(&line_os);
   if (start_worker(line_main, 2, "vj lines"))
      line_thread_running = 1;
   else
   {
      LineThreadStop();
      on_worker_crash = NULL;
      log_line("drawing thread: could not start it");
   }
}

static volatile int core_result;

static int run_generated(int argc, void *argv)
{
   void *address = NULL;
   uint32_t size = 0;

   (void)argc;
   (void)argv;
   catch_worker_crashes();
   OSGetCodegenVirtAddrRange(&address, &size);
   ICInvalidateRange(address, 8);
   core_result = ((int (*)(void))address)();
   return 0;
}

void plat_test_cores(void)
{
   void *address = NULL;
   uint32_t size = 0, home = OSGetCodegenCore();
   int core;

   OSGetCodegenVirtAddrRange(&address, &size);
   if (!address || size < 8 || home > 2 || OSGetCoreId() != home
       || !generate_and_run((uint32_t *)address, 77))
      return;
   for (core = 0; core < 3; core++)
   {
      if (core == (int)home)
         continue;
      core_result = 0;
      if (!start_worker(run_generated, core, "vj core test"))
         continue;
      OSJoinThread(&worker, NULL);
      log_line("core test: core %d %s generated code", core,
               core_result == 77 ? "CAN run" : "can not run");
      log_flush();
   }
}

/* ---- crashes ------------------------------------------------------------ */

static void (*crash_landing)(const char *what);
static char crash_text[1024];
static volatile int crashed;
static uint8_t crash_stack[64 * 1024] __attribute__((aligned(16)));

static void after_crash(void)
{
   crash_landing(crash_text);
   for (;;)
      OSSleepTicks(OSMillisecondsToTicks(100));
}

/* Runs inside the exception, where little is allowed.  It notes what happened
 * and sends the thread on to after_crash(), on a stack of its own. */
static BOOL on_exception(OSContext *context, const char *kind)
{
   int used, i;

   if (crashed)
      return FALSE;                  /* crashed again: let the system have it */
   crashed = 1;
   used = snprintf(crash_text, sizeof(crash_text),
         "%s at %08X, called from %08X, address %08X, dsisr %08X\n", kind,
         (unsigned)context->srr0, (unsigned)context->lr,
         (unsigned)context->dar, (unsigned)context->dsisr);
   for (i = 0; i < 32 && used < (int)sizeof(crash_text) - 32; i++)
      used += snprintf(crash_text + used, sizeof(crash_text) - used,
            "r%d %08X%s", i, (unsigned)context->gpr[i], i % 4 == 3 ? "\n" : "  ");
   context->srr0   = (uint32_t)(uintptr_t)after_crash;
   context->gpr[1] = (uint32_t)(uintptr_t)(crash_stack + sizeof(crash_stack) - 64);
   *(uint32_t *)(uintptr_t)context->gpr[1] = 0;
   return TRUE;
}

static BOOL on_dsi(OSContext *c)       { return on_exception(c, "bad memory access"); }
static BOOL on_isi(OSContext *c)       { return on_exception(c, "bad jump"); }
static BOOL on_program(OSContext *c)   { return on_exception(c, "bad instruction"); }
static BOOL on_alignment(OSContext *c) { return on_exception(c, "bad alignment"); }

void plat_catch_crashes(void (*landing)(const char *what))
{
   crash_landing = landing;
   OSSetExceptionCallbackEx(OS_EXCEPTION_MODE_THREAD, OS_EXCEPTION_TYPE_DSI, on_dsi);
   OSSetExceptionCallbackEx(OS_EXCEPTION_MODE_THREAD, OS_EXCEPTION_TYPE_ISI, on_isi);
   OSSetExceptionCallbackEx(OS_EXCEPTION_MODE_THREAD, OS_EXCEPTION_TYPE_PROGRAM, on_program);
   OSSetExceptionCallbackEx(OS_EXCEPTION_MODE_THREAD, OS_EXCEPTION_TYPE_ALIGNMENT, on_alignment);
}
