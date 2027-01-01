/*
 * risc_jit.h -- recompiler for the Jaguar's two RISC cores on 32-bit PowerPC.
 *
 * The GPU and the DSP share an instruction set, so one translator serves
 * both.  It turns the code in a core's local RAM into native code and is
 * bit-exact with the interpreter, cycle counts included.
 *
 * It never emulates anything with side effects itself.  An access outside
 * main RAM, local RAM and cartridge ROM, or a store onto translated code, is
 * run by the core's own handler (RiscJitCore.step), with every register, flag
 * and cycle as the interpreter would have them; the block goes on only if
 * that changed nothing it relies on.  Anything else it cannot do makes it
 * leave just before that instruction, for the interpreter.
 *
 * Built only with VJ_RISC_JIT.  Without executable memory from the frontend
 * (RiscJitSetMemory) it stays off.
 */
#ifndef VJ_RISC_JIT_H
#define VJ_RISC_JIT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Executable memory.  `write` copies finished code in and makes it
 * runnable; it returns 0 on failure, which turns the recompiler off. */
typedef int (*risc_jit_write_t)(void *dst, const void *src, uint32_t size);
void RiscJitSetMemory(void *base, uint32_t size, risc_jit_write_t write);

struct RiscJitStats
{
   uint32_t blocks;        /* translated since the game started */
   uint32_t relinks;       /* found again after code was swapped back in */
   uint32_t invalidated;   /* unlinked by a write */
   uint32_t flushes;       /* times the code memory filled up */
   uint32_t code_bytes;    /* in use now */
   uint64_t cycles_jit;    /* RISC cycles run as native code */
   uint64_t cycles_total;  /* RISC cycles run at all */
   uint32_t steps;         /* instructions run by the core's handler */
   uint32_t exit_bail;     /* instructions handed to the interpreter */
   uint32_t bail_op[64];   /* both by opcode; a branch counts its slot's */
   uint32_t bail_addr[64]; /* last address register of each */
   uint32_t exit_budget;   /* slices the interpreter had to finish */
};
/* cpu: 0 GPU, 1 DSP */
void RiscJitGetStats(int cpu, struct RiscJitStats *out);

#ifdef VJ_RISC_JIT

#define RJIT_MAX_HALFWORDS 128   /* longest stretch one block covers */

enum { RJIT_GPU = 0, RJIT_DSP = 1 };
enum                    /* why RiscJitRun returned */
{
   RJIT_INTERPRET = 0,  /* interpret one instruction, then come back */
   RJIT_BUDGET,         /* interpret the rest of the slice */
   RJIT_IDLE,           /* a wait loop closed: pc is its head, jr_pc its jr */
   RJIT_AGAIN           /* look at the core's state again, then come back */
};

/* What a core lends the recompiler. */
struct RiscJitCore
{
   uint32_t  base, size;           /* local RAM: Jaguar address, bytes */
   uint8_t  *ram;
   uint32_t *pc;
   uint32_t **reg, **alt;          /* current and other register bank */
   uint8_t  *flag_z, *flag_n, *flag_c;
   void     *acc;                  /* GPU: uint32_t, DSP: uint64_t */
   uint32_t *hidata;               /* GPU only */
   uint32_t *op_count;             /* instructions run */
   uint32_t *jr_taken;             /* DSP only */
   void    (*exec_op)(uint32_t opcode);        /* run one ALU instruction */
   /* Runs the instruction at pc exactly as the interpreter's loop does.
    * Nonzero if the block must be left: pc elsewhere, flags still settling,
    * an interrupt due, the other register bank, stopped... */
   int     (*step)(uint32_t pc, uint32_t opcode, int32_t cycles);
   uint32_t  table_base;           /* plain read-only data, as the program */
   const uint8_t *table;           /* ...sees it; 4 KB, or NULL */
   /* Instructions one pass of this loop counts, or 0 if it can never be a
    * wait loop the interpreter fast-forwards. */
   int     (*idle_loop)(uint32_t head, uint32_t jr);
   const uint8_t *cycles;          /* cost of each instruction */
};

extern uint8_t *risc_jit_map[2];   /* per halfword: blocks covering it */

void RiscJitInitCore(int cpu, const struct RiscJitCore *core);
/* Forget all translated code (reset, state load). */
void RiscJitFlush(int cpu);
/* Local RAM bytes [off, off + len) are about to change. */
void RiscJitInvalidate(int cpu, uint32_t off, uint32_t len);
/* Nonzero when nothing is active that must see every instruction. */
int  RiscJitUsable(int cpu);
int32_t RiscJitRun(int cpu, int32_t cycles, int skip_idle, int *why,
                   uint32_t *jr_pc);
void RiscJitCount(int cpu, int32_t cycles);

/* Call before a write to local RAM. */
#define RISC_JIT_NOTE_WRITE(cpu, off, len) \
   do { \
      const uint8_t *rjm = risc_jit_map[cpu]; \
      uint32_t rjo = (off) >> 1; \
      if (rjm && (rjm[rjo] | rjm[rjo + 1] | rjm[rjo + 2])) \
         RiscJitInvalidate((cpu), (off), (len)); \
   } while (0)

#else
#define RISC_JIT_NOTE_WRITE(cpu, off, len) do { } while (0)
#endif

#ifdef __cplusplus
}
#endif
#endif
