/*
 * risc_jit_ppc.c -- see risc_jit.h.
 *
 * Shape of the generated code
 *   A block is a trace: it follows the not-taken side of each branch, and a
 *   taken branch leaves it.  It is cut into segments that end at branches.
 *   Each segment takes its whole cycle cost up front and leaves (BUDGET) if
 *   the slice cannot pay it.  A step block then takes over: one segment that
 *   checks before every instruction, so a slice ends on exactly the one the
 *   interpreter would end on.  Step blocks also pick up where a slice or an
 *   interpreted instruction left off, until the next ordinary block; that
 *   keeps ordinary blocks to places the program really jumps to.
 *
 *   Blocks reach each other through a table indexed by the target's
 *   halfword, never by patching: executable memory is read-only while it
 *   runs, and switching it is slow.
 *
 * Host registers
 *   r31 context    r30 current register bank   r29 cycles left
 *   r28 local RAM  r27 main RAM                r23 block table
 *   r26 Z is set when this is 0
 *   r25 N is this one's top bit
 *   r24 C is set when this is not 0
 *   r14-r22 hold Jaguar registers inside a block
 *   r0, r3-r12 are scratch
 */
#include "risc_jit.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "vjag_memory.h"

static uint8_t         *rjit_mem;
static uint32_t         rjit_mem_size;
static risc_jit_write_t rjit_write;

#if !defined(VJ_RISC_JIT)

void RiscJitSetMemory(void *base, uint32_t size, risc_jit_write_t write)
{
   rjit_mem      = (uint8_t *)base;
   rjit_mem_size = size;
   rjit_write    = write;
}

void RiscJitGetStats(int cpu, struct RiscJitStats *out)
{
   (void)cpu;
   memset(out, 0, sizeof(*out));
}

#else

#include "blit_memo.h"
#include "blitter.h"
#include "bus_arbiter.h"
#include "bus_trace.h"
#include "crash_detect.h"
#include "hotspot.h"
#include "instr_trace.h"
#include "jaguar.h"
#include "settings.h"

#define MAX_INSNS     48
#define MAX_SEGMENT   12
#define MAX_CODE      8192     /* host instructions in one block */
#define MAX_STUBS     512
#define MAX_BLOCKS    12288
#define SOURCE_POOL   (768 * 1024)
#ifndef RJIT_HOT
#define RJIT_HOT      24       /* visits before a place is translated */
#endif
#define HOST_REGS     9
#define FIRST_HOST    14

#define FLAG_Z 1
#define FLAG_N 2
#define FLAG_C 4

struct Context                 /* what the generated code sees through r31 */
{
   uint32_t *reg, *alt;
   uint32_t  zres, nres, carry;
   uint8_t  *ram, *main_ram, *rom;
   uint32_t *table;
   uint8_t  *map;
   uint32_t  pc;               /* offset in local RAM, or an address */
   uint32_t  reason, jr;
   uint32_t  skip_idle;
   uint32_t  loop_ops;         /* a possible wait loop closed: instructions */
   uint32_t  loop_cost;        /* ...and cycles of one pass */
   uint32_t  target;
   uint32_t *acc, *hidata;
   uint32_t  op_thunk, step_thunk;
   uint32_t  cpu;
   const uint8_t *data;        /* RiscJitCore.table */
};

enum { WHY_MISS, WHY_BAIL, WHY_BUDGET, WHY_IDLE, WHY_RAW, WHY_STEP, WHY_COUNT };

struct Block
{
   uint16_t start, bytes;      /* what it was translated from */
   uint8_t  step;
   uint32_t entry;
   int32_t  next;              /* other blocks with the same start */
   uint32_t source;            /* copy of the Jaguar code, in source_pool */
};

struct Core
{
   struct RiscJitCore c;
   struct Context     ctx;
   struct RiscJitStats stats;
   uint8_t  *code;             /* this core's half of the memory */
   uint32_t  code_size, code_pos, code_start;
   uint32_t  stub[WHY_COUNT], leave, enter;
   uint32_t *table;            /* host entry per halfword */
   /* These have a second half, for the step blocks. */
   int32_t  *linked;           /* block for this halfword, or -1 */
   int32_t  *chain;            /* every block starting here, or -1 */
   uint8_t  *hot;
   struct Block *blocks;
   int       block_count;
   uint8_t  *source_pool;
   uint32_t  source_used;
   int       ready;
   int       running;          /* native code of this core is on the stack */
   uint32_t  unlinked;         /* counts blocks taken out of use */
};

uint8_t *risc_jit_map[2];
static struct Core cores[2];

/* ---- assembler ---------------------------------------------------------- */

static uint32_t code[MAX_CODE];
static int      ncode;
static int      failed;

static void emit(uint32_t w)
{
   if (ncode < MAX_CODE)
      code[ncode++] = w;
   else
      failed = 1;
}

#define D_FORM(op, d, a, i) \
   (((uint32_t)(op) << 26) | ((uint32_t)(d) << 21) | ((uint32_t)(a) << 16) \
    | ((uint32_t)(i) & 0xFFFF))
#define X_FORM(d, a, b, xo) \
   ((31u << 26) | ((uint32_t)(d) << 21) | ((uint32_t)(a) << 16) \
    | ((uint32_t)(b) << 11) | ((uint32_t)(xo) << 1))

#define ADDI(d, a, i)    emit(D_FORM(14, d, a, i))
#define ADDIS(d, a, i)   emit(D_FORM(15, d, a, i))
#define LI(d, i)         ADDI(d, 0, i)
#define ADDIC(d, a, i)   emit(D_FORM(12, d, a, i))
#define ADDIC_(d, a, i)  emit(D_FORM(13, d, a, i))
#define SUBFIC(d, a, i)  emit(D_FORM(8, d, a, i))
#define CMPWI(a, i)      emit(D_FORM(11, 0, a, i))
#define CMPLWI(a, i)     emit(D_FORM(10, 0, a, i))
#define ORI(a, s, i)     emit(D_FORM(24, s, a, i))
#define LWZ(d, i, a)     emit(D_FORM(32, d, a, i))
#define STW(s, i, a)     emit(D_FORM(36, s, a, i))
#define ADD(d, a, b)     emit(X_FORM(d, a, b, 266))
#define ADDC(d, a, b)    emit(X_FORM(d, a, b, 10))
#define ADDE(d, a, b)    emit(X_FORM(d, a, b, 138))
#define ADDZE(d, a)      emit(X_FORM(d, a, 0, 202))
#define SUBF(d, a, b)    emit(X_FORM(d, a, b, 40))     /* d = b - a */
#define SUBFC(d, a, b)   emit(X_FORM(d, a, b, 8))
#define SUBFE(d, a, b)   emit(X_FORM(d, a, b, 136))
#define NEG(d, a)        emit(X_FORM(d, a, 0, 104))
#define MULLW(d, a, b)   emit(X_FORM(d, a, b, 235))
#define CMPLW(a, b)      emit(X_FORM(0, a, b, 32))
#define AND(a, s, b)     emit(X_FORM(s, a, b, 28))
#define OR(a, s, b)      emit(X_FORM(s, a, b, 444))
#define XOR(a, s, b)     emit(X_FORM(s, a, b, 316))
#define NOR(a, s, b)     emit(X_FORM(s, a, b, 124))
#define MR(a, s)         OR(a, s, s)
#define EXTSH(a, s)      emit(X_FORM(s, a, 0, 922))
#define CNTLZW(a, s)     emit(X_FORM(s, a, 0, 26))
#define SLW(a, s, b)     emit(X_FORM(s, a, b, 24))
#define SRW(a, s, b)     emit(X_FORM(s, a, b, 536))
#define SRAW(a, s, b)    emit(X_FORM(s, a, b, 792))
#define SRAWI(a, s, n)   emit(X_FORM(s, a, n, 824))
#define LWZX(d, a, b)    emit(X_FORM(d, a, b, 23))
#define LHZX(d, a, b)    emit(X_FORM(d, a, b, 279))
#define LBZX(d, a, b)    emit(X_FORM(d, a, b, 87))
#define STWX(s, a, b)    emit(X_FORM(s, a, b, 151))
#define STHX(s, a, b)    emit(X_FORM(s, a, b, 407))
#define STBX(s, a, b)    emit(X_FORM(s, a, b, 215))
#define MTCTR(s)         emit(X_FORM(s, 9, 0, 467))
#define MTLR(s)          emit(X_FORM(s, 8, 0, 467))
#define MFLR(d)          emit(X_FORM(d, 8, 0, 339))
#define BCTR()           emit(0x4E800420u)
#define BCTRL()          emit(0x4E800421u)
#define BLR()            emit(0x4E800020u)
#define RLWINM(a, s, sh, mb, me) \
   emit((21u << 26) | ((uint32_t)(s) << 21) | ((uint32_t)(a) << 16) \
        | ((uint32_t)(sh) << 11) | ((uint32_t)(mb) << 6) | ((uint32_t)(me) << 1))
#define RLWINM_(a, s, sh, mb, me) \
   emit((21u << 26) | ((uint32_t)(s) << 21) | ((uint32_t)(a) << 16) \
        | ((uint32_t)(sh) << 11) | ((uint32_t)(mb) << 6) | ((uint32_t)(me) << 1) \
        | 1u)
#define RLWIMI(a, s, sh, mb, me) \
   emit((20u << 26) | ((uint32_t)(s) << 21) | ((uint32_t)(a) << 16) \
        | ((uint32_t)(sh) << 11) | ((uint32_t)(mb) << 6) | ((uint32_t)(me) << 1))
#define RLWNM(a, s, b, mb, me) \
   emit((23u << 26) | ((uint32_t)(s) << 21) | ((uint32_t)(a) << 16) \
        | ((uint32_t)(b) << 11) | ((uint32_t)(mb) << 6) | ((uint32_t)(me) << 1))

/* conditional branches: BO and the bit of cr0 */
#define BLT 12, 0
#define BGT 12, 1
#define BEQ 12, 2
#define BGE 4, 0
#define BLE 4, 1
#define BNE 4, 2

#define CTX(field) ((int)offsetof(struct Context, field))

/* Emits a branch to be pointed somewhere by land(). */
static int branch_if(int bo, int bi)
{
   emit((16u << 26) | ((uint32_t)bo << 21) | ((uint32_t)bi << 16));
   return ncode - 1;
}

static int branch(void)
{
   emit(18u << 26);
   return ncode - 1;
}

static void point(int from, int to)
{
   int32_t d = (to - from) * 4;
   if (failed)
      return;
   if ((code[from] >> 26) == 16)
   {
      if (d < -32768 || d > 32764)
         failed = 1;
      code[from] |= (uint32_t)d & 0xFFFC;
   }
   else
      code[from] |= (uint32_t)d & 0x03FFFFFC;
}

static void land(int from) { point(from, ncode); }

/* Branch to code already in executable memory (offsets in this core's
 * half; the block being built starts at code_pos). */
static void branch_out(const struct Core *k, uint32_t target)
{
   int32_t d = (int32_t)target - (int32_t)(k->code_pos + (uint32_t)ncode * 4);
   emit((18u << 26) | ((uint32_t)d & 0x03FFFFFC));
}

static void load_const(int d, uint32_t v)
{
   if (v < 0x8000 || v >= 0xFFFF8000u)
      LI(d, v);
   else
   {
      ADDIS(d, 0, v >> 16);
      if (v & 0xFFFF)
         ORI(d, d, v);
   }
}

/* ---- Jaguar registers held in host registers ---------------------------- */

struct Cache
{
   int8_t   host[32];          /* host slot of a Jaguar register, or -1 */
   int8_t   guest[HOST_REGS];
   uint8_t  dirty[HOST_REGS];
   uint32_t used[HOST_REGS];
   uint32_t clock;
   uint8_t  known[32];         /* value is a constant from movei/moveq */
   uint32_t value[32];
};

static struct Cache rc;

static void cache_reset(void)
{
   memset(&rc, 0, sizeof(rc));
   memset(rc.host, -1, sizeof(rc.host));
   memset(rc.guest, -1, sizeof(rc.guest));
}

static int cache_slot(void)
{
   int i, best = 0;
   for (i = 0; i < HOST_REGS; i++)
   {
      if (rc.guest[i] < 0)
         return i;
      if (rc.used[i] < rc.used[best])
         best = i;
   }
   if (rc.dirty[best])
      STW(FIRST_HOST + best, rc.guest[best] * 4, 30);
   rc.host[(int)rc.guest[best]] = -1;
   rc.guest[best] = -1;
   rc.dirty[best] = 0;
   return best;
}

static int reg_map(int g, int load)
{
   int s = rc.host[g];
   if (s < 0)
   {
      s = cache_slot();
      rc.host[g]  = (int8_t)s;
      rc.guest[s] = (int8_t)g;
      rc.dirty[s] = 0;
      if (load)
         LWZ(FIRST_HOST + s, g * 4, 30);
   }
   rc.used[s] = ++rc.clock;
   return FIRST_HOST + s;
}

static int reg_read(int g) { return reg_map(g, 1); }

/* For a result.  The old value is not loaded, so read sources first. */
static int reg_write(int g)
{
   int h = reg_map(g, 0);
   rc.dirty[h - FIRST_HOST] = 1;
   rc.known[g] = 0;
   return h;
}

static int reg_modify(int g)
{
   int h = reg_map(g, 1);
   rc.dirty[h - FIRST_HOST] = 1;
   rc.known[g] = 0;
   return h;
}

static void cache_store(const struct Cache *c)
{
   int i;
   for (i = 0; i < HOST_REGS; i++)
      if (c->guest[i] >= 0 && c->dirty[i])
         STW(FIRST_HOST + i, c->guest[i] * 4, 30);
}

/* ---- decoded code ------------------------------------------------------- */

struct Insn
{
   uint16_t off;               /* in local RAM */
   uint8_t  op, p1, p2;
   uint8_t  slot_op, slot_p1, slot_p2;      /* a branch's delay slot */
   uint8_t  late;              /* external load the next write loses to */
   uint8_t  flags;             /* flags something may still look at */
   uint8_t  seg_first;         /* cost of the segment that starts here */
   uint8_t  refund;            /* cycles unspent just before this one */
   uint32_t imm;
};

/* Everything a cold path needs; they are emitted after the hot code. */
enum { STUB_BAIL, STUB_TAKEN, STUB_MEMORY, STUB_STEP };
struct Stub
{
   int kind, from, resume;
   uint16_t off;
   uint8_t refund, why, slot;
   struct Cache cache;
   const struct Insn *in;
   uint8_t load, size, reg;    /* STUB_MEMORY; STUB_STEP but for size */
   uint8_t external;
   uint16_t opcode;            /* STUB_STEP */
};

static struct Stub  stubs[MAX_STUBS];
static int          nstubs;
static struct Insn  insns[MAX_INSNS];
static int          ninsns;
static struct Core *cur;
static int          cur_cpu;

/* The instruction being translated, for the cold paths. */
static uint16_t at_off;
static uint8_t  at_refund;
static int      in_slot;
static uint16_t at_opcode;
static int      slot_late;     /* Insn.late for the delay slot */
static struct Cache before;    /* the cache as the interpreter must find it */

static struct Stub *new_stub(int kind, int from)
{
   struct Stub *s;
   if (nstubs >= MAX_STUBS)
   {
      failed = 1;
      nstubs = 0;
   }
   s = &stubs[nstubs++];
   memset(s, 0, offsetof(struct Stub, cache));
   s->kind   = kind;
   s->from   = from;
   s->off    = at_off;
   s->refund = at_refund;
   s->why    = WHY_BAIL;
   s->slot   = (uint8_t)in_slot;
   s->cache  = before;
   return s;
}

/* Hands this instruction to the core's handler, and comes back to wherever
 * resume is set to.  In a delay slot the interpreter must redo the branch. */
static struct Stub *step_from(int from, int load, int h)
{
   struct Stub *s = new_stub(in_slot ? STUB_BAIL : STUB_STEP, from);
   s->load   = (uint8_t)load;
   s->reg    = (uint8_t)h;
   s->opcode = at_opcode;
   return s;
}

/* ---- which instructions ------------------------------------------------- */

/* Run by the interpreter's own handler, called from the block. */
static int op_is_thunk(int op)
{
   if (op == 21 || op == 54)            /* div, mmult */
      return 1;
   if (cur_cpu == RJIT_GPU)
      return op == 63;                  /* pack */
   return op == 32 || op == 42 || op == 48 || op == 63;
}

static int op_is_load(int op)
{
   return op == 39 || op == 40 || op == 41 || op == 43 || op == 44
       || op == 58 || op == 59 || (op == 42 && cur_cpu == RJIT_GPU);
}

static int op_is_store(int op)
{
   return op == 45 || op == 46 || op == 47 || op == 49 || op == 50
       || op == 60 || op == 61 || (op == 48 && cur_cpu == RJIT_GPU);
}

static uint16_t peek(uint32_t off)
{
   return (uint16_t)((cur->c.ram[off] << 8) | cur->c.ram[off + 1]);
}

/* The next instruction overwrites `dst` without reading it, so an external
 * load into dst would land after it: GPULoadOverwritePeek and
 * DSPLoadOverwritePeek.  Those stay with the interpreter. */
static int load_lands_late(uint32_t next, int dst)
{
   static const uint8_t writes_only[64] = {
      0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0, 0,0,0,1,0,0,0,0, 0,0,0,0,0,0,0,0,
      0,0,1,1,1,1,1,0, 0,0,0,0,0,0,0,0, 0,0,0,1,0,0,1,1, 1,0,0,0,0,0,0,0
   };
   int n;
   uint16_t w;
   if (next + 2 > cur->c.size)
      return 1;
   w = peek(next);
   n = w >> 10;
   /* A superset is safe: it only costs an interpreted instruction. */
   return writes_only[n] && (w & 31) == dst;
}

/* DSPDivStorePeek: an indexed store right after a divide into its data
 * register stores the old value. */
static int divide_stores_early(uint32_t next, int dst)
{
   int n;
   uint16_t w;
   if (cur_cpu != RJIT_DSP)
      return 0;
   if (next + 2 > cur->c.size)
      return 1;
   w = peek(next);
   n = w >> 10;
   return (n == 49 || n == 50 || n == 60 || n == 61) && (w & 31) == dst;
}

static int flags_set(int op)
{
   if (op_is_thunk(op))
      return 0;                         /* keeps earlier ones alive */
   switch (op)
   {
      case 0: case 1: case 2: case 4: case 5: case 6: case 8: case 22:
      case 23: case 24: case 25: case 26: case 27: case 28: case 29:
      case 30: case 31:
         return FLAG_Z | FLAG_N | FLAG_C;
      case 9: case 10: case 11: case 12: case 14: case 15: case 16: case 17:
      case 18: case 32: case 33: case 55: case 56:
         return FLAG_Z | FLAG_N;
      case 62:
         return cur_cpu == RJIT_GPU ? (FLAG_Z | FLAG_N) : 0;
      case 13:
         return FLAG_Z;
      default:
         return 0;
   }
}

static int flags_used(int op)
{
   if (op_is_thunk(op) || op_is_load(op) || op_is_store(op)
       || op == 52 || op == 53)
      return FLAG_Z | FLAG_N | FLAG_C;  /* may leave the block */
   if (op == 1 || op == 5)
      return FLAG_C;
   return 0;
}

/* Decodes the trace at `start`; returns how many bytes it depends on. */
static uint32_t decode(uint32_t start, int step)
{
   uint32_t off = start, end = start;
   int seg = 0, live, i, run = 0, cost = 0;

   ninsns = 0;
   while (ninsns < (step ? MAX_SEGMENT : MAX_INSNS))
   {
      struct Insn *in = &insns[ninsns];
      uint16_t w;
      uint32_t len = 2;

      if (off + 2 > cur->c.size
          || off + 10 - start > RJIT_MAX_HALFWORDS * 2)
         break;
      w = peek(off);
      memset(in, 0, sizeof(*in));
      in->off = (uint16_t)off;
      in->op  = (uint8_t)(w >> 10);
      in->p1  = (uint8_t)((w >> 5) & 31);
      in->p2  = (uint8_t)(w & 31);
      if (in->op == 38)
      {
         if (off + 6 > cur->c.size)
            break;
         in->imm = peek(off + 2) | ((uint32_t)peek(off + 4) << 16);
         len = 6;
      }
      else if (in->op == 21 && divide_stores_early(off + 2, in->p2))
         break;
      else if (op_is_load(in->op))
         in->late = (uint8_t)load_lands_late(off + 2, in->p2);
      else if (in->op == 52 || in->op == 53)
      {
         if (off + 4 > cur->c.size)
            break;
         w = peek(off + 2);
         in->slot_op = (uint8_t)(w >> 10);
         in->slot_p1 = (uint8_t)((w >> 5) & 31);
         in->slot_p2 = (uint8_t)(w & 31);
         /* branches, movei and move pc in a delay slot: interpreter */
         if (in->slot_op == 52 || in->slot_op == 53 || in->slot_op == 38
             || in->slot_op == 51)
            break;
      }
      if (run == MAX_SEGMENT)
         run = 0;
      if (run == 0)
      {
         seg  = ninsns;
         cost = 0;
      }
      run++;
      cost += cur->c.cycles[in->op];
      insns[seg].seg_first = (uint8_t)cost;
      ninsns++;
      off += len;
      end = off + 2;                    /* the next one was looked at too */
      if (in->op == 52 || in->op == 53)
      {
         run = 0;
         if (in->p2 == 0 || step)
            break;
      }
   }
   if (end > cur->c.size)
      end = cur->c.size;

   if (step)
   {
      for (i = 0; i < ninsns; i++)
      {
         insns[i].seg_first = 0;
         insns[i].refund    = cur->c.cycles[insns[i].op];
         insns[i].flags     = FLAG_Z | FLAG_N | FLAG_C;
      }
      return end - start;
   }
   for (i = 0, cost = 0; i < ninsns; i++)
   {
      if (insns[i].seg_first)
         cost = insns[i].seg_first;
      insns[i].refund = (uint8_t)cost;
      cost -= cur->c.cycles[insns[i].op];
   }
   live = FLAG_Z | FLAG_N | FLAG_C;
   for (i = ninsns - 1; i >= 0; i--)
   {
      insns[i].flags = (uint8_t)live;
      live = (live & ~flags_set(insns[i].op)) | flags_used(insns[i].op);
      if (insns[i].seg_first)
         live = FLAG_Z | FLAG_N | FLAG_C;
   }
   return end - start;
}

/* ---- translating instructions ------------------------------------------- */

static void set_zn(int h, int flags)
{
   if (flags & FLAG_Z)
      MR(26, h);
   if (flags & FLAG_N)
      MR(25, h);
}

static void carry_from_add(int flags)
{
   if (flags & FLAG_C)
   {
      LI(24, 0);
      ADDZE(24, 24);
   }
}

/* A subtraction leaves CA clear when it borrows, which is C set here. */
static void carry_from_sub(int flags)
{
   if (flags & FLAG_C)
      SUBFE(24, 24, 24);
}

static void carry_from_bit(int h, int bit, int flags)
{
   if (flags & FLAG_C)
      RLWINM(24, h, (32 - bit) & 31, 31, 31);
}

/* r3 = address.  *known is set when it is a constant, then in *value. */
static void address(int op, int p1, int *known, uint32_t *value)
{
   int dsp = (cur_cpu == RJIT_DSP);
   int b   = (op == 43 || op == 49 || op == 58 || op == 60) ? 14 : 15;
   int h, h2;
   uint32_t off;

   *known = 0;
   switch (op)
   {
      case 43: case 44: case 49: case 50:
         off = (uint32_t)(p1 ? p1 : 32) * 4;
         if (rc.known[b])
         {
            *known = 1;
            *value = (dsp ? rc.value[b] & ~3u : rc.value[b]) + off;
            return;
         }
         h = reg_read(b);
         if (dsp)
         {
            RLWINM(3, h, 0, 0, 29);
            ADDI(3, 3, off);
         }
         else
            ADDI(3, h, off);
         return;
      case 58: case 59: case 60: case 61:
         h  = reg_read(b);
         h2 = reg_read(p1);
         ADD(3, h, h2);
         if (dsp)
            RLWINM(3, 3, 0, 0, 29);
         return;
      default:
         break;
   }
   if (rc.known[p1])
   {
      *known = 1;
      *value = rc.value[p1];
   }
   if (op == 41 || (op == 47 && dsp))
   {
      *value &= ~3u;
      if (!*known)
         RLWINM(3, reg_read(p1), 0, 0, 29);
   }
   else if ((op == 40 || op == 46) && dsp)
   {
      /* only the external access is masked; local ones mask themselves */
      *value &= ~1u;
      if (!*known)
         RLWINM(3, reg_read(p1), 0, 0, 30);
   }
   else if (op == 48)
   {
      *value &= ~7u;
      if (!*known)
         RLWINM(3, reg_read(p1), 0, 0, 28);
   }
   else if (!*known)
      MR(3, reg_read(p1));
}

static int access_size(int op)
{
   if (op == 39 || op == 45)
      return 1;
   if (op == 40 || op == 46)
      return 2;
   if (op == 42 || op == 48)
      return 8;
   return 4;
}

static void emit_access(int load, int size, int h, int base, int index)
{
   if (load)
   {
      if (size == 1)
         LBZX(h, base, index);
      else if (size == 2)
         LHZX(h, base, index);
      else
         LWZX(h, base, index);
   }
   else if (size == 1)
      STBX(h, base, index);
   else if (size == 2)
      STHX(h, base, index);
   else
      STWX(h, base, index);
}

/* Branches away unless r3 is in main RAM.  Unaligned words and phrases that
 * would run past its end wrap or vanish, which is the interpreter's job. */
static int test_ram(int size)
{
   if (size == 8 || (size == 2 && cur_cpu == RJIT_GPU))
   {
      load_const(5, 0x1FFFF8);
      CMPLW(3, 5);
      return branch_if(BGE);
   }
   RLWINM_(5, 3, 11, 21, 31);
   return branch_if(BNE);
}

/* r4 = offset in local RAM; leaves for elsewhere through the branch. */
static int test_local(void)
{
   uint32_t neg = 0u - cur->c.base;
   uint32_t lo  = neg & 0xFFFF;
   uint32_t hi  = (neg + 0x8000) >> 16;
   ADDIS(4, 3, hi);
   if (lo)
      ADDI(4, 4, lo);
   CMPLWI(4, cur->c.size - 1);
   return branch_if(BGT);
}

/* The phrase accesses go through r5 (high long) and the GPU's G_HIDATA. */
static void emit_ram_phrase(int load, int h)
{
   ADD(5, 27, 3);
   LWZ(6, CTX(hidata), 31);
   if (load)
   {
      LWZ(7, 0, 5);
      STW(7, 0, 6);
      LWZ(h, 4, 5);
   }
   else
   {
      LWZ(7, 0, 6);
      STW(7, 0, 5);
      STW(h, 4, 5);
   }
}

static void emit_load(const struct Insn *in, int op, int p1, int p2, int late)
{
   int known, h, size = access_size(op), from;
   int external = !late;                /* see load_lands_late */
   uint32_t a = 0, local;
   struct Stub *s;

   (void)in;
   address(op, p1, &known, &a);
   before = rc;
   if (known)
   {
      local = a - cur->c.base;
      if (local < cur->c.size && size != 8)
      {
         h = reg_write(p2);
         LWZ(h, local & ~3u, 28);
         return;
      }
      if (a < 0x1FFFF8 && external && size == 4)
      {
         h = reg_write(p2);
         ADDIS(3, 27, (a + 0x8000) >> 16);
         LWZ(h, a, 3);
         return;
      }
      load_const(3, a);
   }
   if (size == 8)
   {
      if (!external)
      {
         new_stub(STUB_BAIL, branch());
         reg_write(p2);
         return;
      }
      h = reg_write(p2);
      s = step_from(test_ram(size), 1, h);
      emit_ram_phrase(1, h);
      s->resume = ncode;
      return;
   }
   h    = reg_write(p2);                /* may store another register */
   from = test_local();
   s    = new_stub(STUB_MEMORY, from);
   if (op != 41 && !(cur_cpu == RJIT_DSP && size == 4))
      RLWINM(4, 4, 0, 0, 29);
   LWZX(h, 28, 4);
   s->load     = 1;
   s->size     = (uint8_t)size;
   s->reg      = (uint8_t)h;
   s->external = (uint8_t)external;
   s->opcode   = at_opcode;
   s->resume   = ncode;
}

static void emit_store(int op, int p1, int p2)
{
   int known, h, size = access_size(op), from;
   uint32_t a = 0, local;
   struct Stub *s, *changed;

   h = reg_read(p2);
   address(op, p1, &known, &a);
   h = reg_read(p2);
   before = rc;
   if (known)
   {
      local = a - cur->c.base;
      if (a < 0x1FFFF8 && size == 4)
      {
         ADDIS(3, 27, (a + 0x8000) >> 16);
         STW(h, a, 3);
         return;
      }
      if (local >= cur->c.size && a >= 0x200000)
      {
         /* a hardware register: always the interpreter's */
         s = step_from(branch(), 0, 0);
         s->resume = ncode;
         return;
      }
      load_const(3, a);
   }
   if (size != 4)
   {
      s = step_from(test_ram(size), 0, 0);
      if (size == 8)
         emit_ram_phrase(0, h);
      else
         emit_access(0, size, h, 27, 3);
      s->resume = ncode;
      return;
   }
   from = test_local();
   s = new_stub(STUB_MEMORY, from);
   if (cur_cpu == RJIT_GPU)
      RLWINM(4, 4, 0, 0, 29);
   /* translated code there? */
   LWZ(5, CTX(map), 31);
   RLWINM(6, 4, 31, 1, 31);
   LHZX(5, 5, 6);
   CMPWI(5, 0);
   changed = step_from(branch_if(BNE), 0, 0);
   STWX(h, 28, 4);
   s->load     = 0;
   s->size     = 4;
   s->reg      = (uint8_t)h;
   s->external = 1;
   s->opcode   = at_opcode;
   s->resume   = changed->resume = ncode;
}

/* Runs one instruction through the interpreter's handler. */
static void emit_thunk(int op, int p1, int p2)
{
   int i;
   cache_store(&rc);
   for (i = 0; i < HOST_REGS; i++)
      rc.dirty[i] = 0;
   STW(26, CTX(zres), 31);
   STW(25, CTX(nres), 31);
   STW(24, CTX(carry), 31);
   if (in_slot)
      STW(12, CTX(target), 31);
   LWZ(0, CTX(op_thunk), 31);
   MR(3, 31);
   LI(4, 0);
   ORI(4, 4, ((uint32_t)op << 10) | ((uint32_t)p1 << 5) | (uint32_t)p2);
   MTCTR(0);
   BCTRL();
   LWZ(26, CTX(zres), 31);
   LWZ(25, CTX(nres), 31);
   LWZ(24, CTX(carry), 31);
   if (in_slot)
      LWZ(12, CTX(target), 31);
   if (rc.host[p2] >= 0)
   {
      rc.guest[(int)rc.host[p2]] = -1;
      rc.host[p2] = -1;
   }
   rc.known[p2] = 0;
}

static void op_thunk(struct Context *ctx, uint32_t opcode)
{
   const struct RiscJitCore *c = &cores[ctx->cpu].c;
   *c->flag_z = (uint8_t)(ctx->zres == 0);
   *c->flag_n = (uint8_t)(ctx->nres >> 31);
   *c->flag_c = (uint8_t)(ctx->carry != 0);
   c->exec_op(opcode);
   ctx->zres  = *c->flag_z ? 0 : 1;
   ctx->nres  = *c->flag_n ? 0x80000000u : 0;
   ctx->carry = *c->flag_c ? 1 : 0;
}

static void emit_clamp(int h, int lo_neg, uint32_t max)
{
   int a, b;
   if (lo_neg)                          /* sat16s: -32768..32767 */
   {
      CMPWI(h, -32768);
      a = branch_if(BGE);
      LI(h, -32768);
      land(a);
      CMPWI(h, 32767);
      b = branch_if(BLE);
      LI(h, 32767);
      land(b);
      return;
   }
   CMPWI(h, 0);
   a = branch_if(BGE);
   LI(h, 0);
   land(a);
   load_const(3, max);
   CMPLW(h, 3);
   b = branch_if(BLE);
   MR(h, 3);
   land(b);
}

/* sh and sha: right by RM, or left when RM is negative */
static void emit_shift(int rm, int rn, int arith, int flags)
{
   int left, ok, done;
   MR(4, rn);
   MR(3, rm);
   CMPWI(3, 0);
   left = branch_if(BLT);
   CMPLWI(3, 31);
   ok = branch_if(BLE);
   LI(3, 32);
   land(ok);
   if (arith)
      SRAW(rn, 4, 3);
   else
      SRW(rn, 4, 3);
   carry_from_bit(4, 0, flags);
   done = branch();
   land(left);
   NEG(3, 3);
   CMPLWI(3, 31);
   ok = branch_if(BLE);
   LI(3, 32);
   land(ok);
   SLW(rn, 4, 3);
   carry_from_bit(4, 31, flags);
   land(done);
}

static void translate(const struct Insn *in, int op, int p1, int p2,
                      int flags)
{
   int m, n;
   uint32_t q = (uint32_t)(p1 ? p1 : 32);

   at_opcode = (uint16_t)((op << 10) | (p1 << 5) | p2);
   if (op_is_thunk(op))
   {
      emit_thunk(op, p1, p2);
      return;
   }
   if (op_is_load(op))
   {
      emit_load(in, op, p1, p2, in_slot ? slot_late : in->late);
      return;
   }
   if (op_is_store(op))
   {
      emit_store(op, p1, p2);
      return;
   }
   switch (op)
   {
      case 0:                                               /* add */
         m = reg_read(p1); n = reg_modify(p2);
         if (flags & FLAG_C)
            ADDC(n, n, m);
         else
            ADD(n, n, m);
         carry_from_add(flags); set_zn(n, flags);
         break;
      case 1:                                               /* addc */
         m = reg_read(p1); n = reg_modify(p2);
         ADDIC(0, 24, -1);
         ADDE(n, n, m);
         carry_from_add(flags); set_zn(n, flags);
         break;
      case 2:                                               /* addq */
         n = reg_modify(p2);
         ADDIC(n, n, q);
         carry_from_add(flags); set_zn(n, flags);
         break;
      case 3:                                               /* addqt */
         n = reg_modify(p2);
         ADDI(n, n, q);
         break;
      case 4:                                               /* sub */
         m = reg_read(p1); n = reg_modify(p2);
         SUBFC(n, m, n);
         carry_from_sub(flags); set_zn(n, flags);
         break;
      case 5:                                               /* subc */
         m = reg_read(p1); n = reg_modify(p2);
         SUBFIC(0, 24, 0);
         SUBFE(n, m, n);
         carry_from_sub(flags); set_zn(n, flags);
         break;
      case 6:                                               /* subq */
         n = reg_modify(p2);
         ADDIC(n, n, 0u - q);
         carry_from_sub(flags); set_zn(n, flags);
         break;
      case 7:                                               /* subqt */
         n = reg_modify(p2);
         ADDI(n, n, 0u - q);
         break;
      case 8:                                               /* neg */
         n = reg_modify(p2);
         SUBFIC(n, n, 0);
         carry_from_sub(flags); set_zn(n, flags);
         break;
      case 9:                                               /* and */
         m = reg_read(p1); n = reg_modify(p2);
         AND(n, n, m); set_zn(n, flags);
         break;
      case 10:                                              /* or */
         m = reg_read(p1); n = reg_modify(p2);
         OR(n, n, m); set_zn(n, flags);
         break;
      case 11:                                              /* xor */
         m = reg_read(p1); n = reg_modify(p2);
         XOR(n, n, m); set_zn(n, flags);
         break;
      case 12:                                              /* not */
         n = reg_modify(p2);
         NOR(n, n, n); set_zn(n, flags);
         break;
      case 13:                                              /* btst */
         n = reg_read(p2);
         if (flags & FLAG_Z)
            RLWINM(26, n, 0, 31 - p1, 31 - p1);
         break;
      case 14:                                              /* bset */
         n = reg_modify(p2);
         LI(3, 1);
         if (p1)
            RLWINM(3, 3, p1, 0, 31);
         OR(n, n, 3); set_zn(n, flags);
         break;
      case 15:                                              /* bclr */
         n = reg_modify(p2);
         /* the wrapped mask: every bit but this one */
         RLWINM(n, n, 0, (32 - p1) & 31, (30 - p1) & 31);
         set_zn(n, flags);
         break;
      case 16:                                              /* mult */
         m = reg_read(p1); n = reg_modify(p2);
         RLWINM(3, m, 0, 16, 31);
         RLWINM(4, n, 0, 16, 31);
         MULLW(n, 3, 4); set_zn(n, flags);
         break;
      case 17:                                              /* imult */
         m = reg_read(p1); n = reg_modify(p2);
         EXTSH(3, m); EXTSH(4, n);
         MULLW(n, 3, 4); set_zn(n, flags);
         break;
      case 18:                                              /* imultn */
         m = reg_read(p1); n = reg_read(p2);
         EXTSH(3, m); EXTSH(4, n);
         MULLW(3, 3, 4);
         LWZ(5, CTX(acc), 31);
         if (cur_cpu == RJIT_GPU)
            STW(3, 0, 5);
         else
         {
            SRAWI(4, 3, 31);
            RLWINM(4, 4, 0, 24, 31);
            STW(4, 0, 5);
            STW(3, 4, 5);
         }
         set_zn(3, flags);
         break;
      case 19:                                              /* resmac */
         n = reg_write(p2);
         LWZ(5, CTX(acc), 31);
         LWZ(n, cur_cpu == RJIT_GPU ? 0 : 4, 5);
         break;
      case 20:                                              /* imacn */
         m = reg_read(p1); n = reg_read(p2);
         EXTSH(3, m); EXTSH(4, n);
         MULLW(3, 3, 4);
         LWZ(5, CTX(acc), 31);
         if (cur_cpu == RJIT_GPU)
         {
            LWZ(6, 0, 5);
            ADD(6, 6, 3);
            STW(6, 0, 5);
         }
         else                                               /* 40 bits */
         {
            SRAWI(4, 3, 31);
            LWZ(6, 4, 5);
            LWZ(7, 0, 5);
            ADDC(6, 6, 3);
            ADDE(7, 7, 4);
            RLWINM(7, 7, 0, 24, 31);
            STW(6, 4, 5);
            STW(7, 0, 5);
         }
         break;
      case 22:                                              /* abs */
         n = reg_modify(p2);
         carry_from_bit(n, 31, flags);
         SRAWI(3, n, 31);
         XOR(n, n, 3);
         SUBF(n, 3, n); set_zn(n, flags);
         break;
      case 23:                                              /* sh */
         m = reg_read(p1); n = reg_modify(p2);
         emit_shift(m, n, 0, flags); set_zn(n, flags);
         break;
      case 24:                                              /* shlq */
         n = reg_modify(p2);
         carry_from_bit(n, 31, flags);
         if (p1)
            RLWINM(n, n, 32 - p1, 0, p1 - 1);
         else
            LI(n, 0);
         set_zn(n, flags);
         break;
      case 25:                                              /* shrq */
         n = reg_modify(p2);
         carry_from_bit(n, 0, flags);
         if (p1)
            RLWINM(n, n, 32 - p1, p1, 31);
         else
            LI(n, 0);
         set_zn(n, flags);
         break;
      case 26:                                              /* sha */
         m = reg_read(p1); n = reg_modify(p2);
         emit_shift(m, n, 1, flags); set_zn(n, flags);
         break;
      case 27:                                              /* sharq */
         n = reg_modify(p2);
         carry_from_bit(n, 0, flags);
         SRAWI(n, n, p1 ? p1 : 31); set_zn(n, flags);
         break;
      case 28:                                              /* ror */
         m = reg_read(p1); n = reg_modify(p2);
         NEG(3, m);
         carry_from_bit(n, 31, flags);
         RLWNM(n, n, 3, 0, 31); set_zn(n, flags);
         break;
      case 29:                                              /* rorq */
         n = reg_modify(p2);
         carry_from_bit(n, 31, flags);
         if (p1)
            RLWINM(n, n, 32 - p1, 0, 31);
         set_zn(n, flags);
         break;
      case 30:                                              /* cmp */
         m = reg_read(p1); n = reg_read(p2);
         SUBFC(3, m, n);
         carry_from_sub(flags); set_zn(3, flags);
         break;
      case 31:                                              /* cmpq */
         n = reg_read(p2);
         LI(3, p1 < 16 ? p1 : p1 - 32);
         SUBFC(3, 3, n);
         carry_from_sub(flags); set_zn(3, flags);
         break;
      case 32:                                              /* sat8 (GPU) */
         n = reg_modify(p2);
         emit_clamp(n, 0, 0xFF); set_zn(n, flags);
         break;
      case 33:                                  /* sat16, or DSP sat16s */
         n = reg_modify(p2);
         emit_clamp(n, cur_cpu == RJIT_DSP, 0xFFFF); set_zn(n, flags);
         break;
      case 34:                                              /* move */
         m = reg_read(p1);
         if (p1 != p2)
         {
            int k = rc.known[p1];
            n = reg_write(p2);
            MR(n, m);
            rc.known[p2] = (uint8_t)k;
            rc.value[p2] = rc.value[p1];
         }
         break;
      case 35:                                              /* moveq */
         n = reg_write(p2);
         LI(n, p1);
         rc.known[p2] = 1;
         rc.value[p2] = (uint32_t)p1;
         break;
      case 36:                                              /* moveta */
         m = reg_read(p1);
         LWZ(3, CTX(alt), 31);
         STW(m, p2 * 4, 3);
         break;
      case 37:                                              /* movefa */
         n = reg_write(p2);
         LWZ(3, CTX(alt), 31);
         LWZ(n, p1 * 4, 3);
         break;
      case 38:                                              /* movei */
         n = reg_write(p2);
         load_const(n, in->imm);
         rc.known[p2] = 1;
         rc.value[p2] = in->imm;
         break;
      case 51:                                              /* move pc */
         n = reg_write(p2);
         load_const(n, cur->c.base + in->off);
         break;
      case 55:                                              /* mtoi */
         m = reg_read(p1);
         MR(3, m);
         n = reg_write(p2);
         SRAWI(n, 3, 8);
         RLWIMI(n, 3, 0, 9, 31); set_zn(n, flags);
         break;
      case 56:                                              /* normi */
      {
         int nonzero;
         m = reg_read(p1);
         CNTLZW(3, m);
         n = reg_write(p2);
         SUBFIC(n, 3, 8);
         CMPWI(3, 32);
         nonzero = branch_if(BNE);
         LI(n, -32);
         land(nonzero);
         set_zn(n, flags);
         break;
      }
      case 57:                                              /* nop */
         break;
      case 62:                              /* sat24, or illegal on the DSP */
         if (cur_cpu == RJIT_GPU)
         {
            n = reg_modify(p2);
            emit_clamp(n, 0, 0xFFFFFF); set_zn(n, flags);
         }
         break;
      default:
         failed = 1;
         break;
   }
}

/* Goes on at a known place: dirty registers must be stored already. */
static void emit_link(uint32_t off, uint32_t start)
{
   if (off == start)
   {
      point(branch(), 0);
      return;
   }
   LI(4, off >> 1);
   LWZ(3, (off >> 1) * 4, 23);
   MTCTR(3);
   BCTR();
}

/* The taken side of a branch: delay slot, then the target. */
static void emit_taken(const struct Insn *in, uint32_t start)
{
   uint32_t target = 0;
   int far_away, loop_ops;

   at_off    = in->off;                 /* leaving here redoes the branch */
   at_refund = cur->c.cycles[in->op];
   before    = rc;
   if (in->op == 52)
   {
      MR(12, reg_read(in->p1));
      before = rc;
   }
   else
      target = in->off + 2
             + (uint32_t)((in->p1 & 16 ? (int)in->p1 - 32 : in->p1) * 2);

   in_slot   = 1;
   slot_late = 1;
   if (in->op == 53 && op_is_load(in->slot_op) && target + 2 <= cur->c.size
       && !load_lands_late(target, in->slot_p2))
   {
      /* Fine as long as the target is still the instruction it is now. */
      emit(D_FORM(40, 5, 28, target));                      /* lhz */
      CMPLWI(5, peek(target));
      new_stub(STUB_BAIL, branch_if(BNE));
      slot_late = 0;
   }
   translate(in, in->slot_op, in->slot_p1, in->slot_p2,
             FLAG_Z | FLAG_N | FLAG_C);
   in_slot = 0;
   cache_store(&rc);

   if (in->op == 52)
   {
      /* r5 = halfword index; an odd address turns into a huge one */
      uint32_t neg = 0u - cur->c.base;
      ADDIS(5, 12, (neg + 0x8000) >> 16);
      if (neg & 0xFFFF)
         ADDI(5, 5, neg);
      RLWINM(4, 5, 31, 0, 31);
      CMPLWI(4, cur->c.size / 2);
      far_away = branch_if(BGE);
      RLWINM(5, 4, 2, 0, 29);
      LWZX(3, 23, 5);
      MTCTR(3);
      BCTR();
      land(far_away);
      branch_out(cur, cur->stub[WHY_RAW]);
      return;
   }
   if (target >= cur->c.size)
   {
      load_const(12, cur->c.base + target);
      branch_out(cur, cur->stub[WHY_RAW]);
      return;
   }
   loop_ops = 0;
   if (target <= in->off && in->off - target <= 30)
      loop_ops = cur->c.idle_loop(cur->c.base + target, cur->c.base + in->off);
   if (loop_ops)
   {
      int no;
      uint32_t at = target, loop_cost = 0;
      while (at <= in->off)
      {
         int op = peek(at) >> 10;
         loop_cost += cur->c.cycles[op];
         at += op == 38 ? 6 : 2;
      }
      LWZ(3, CTX(skip_idle), 31);
      CMPWI(3, 0);
      no = branch_if(BEQ);
      LI(3, loop_ops);
      STW(3, CTX(loop_ops), 31);
      LI(3, loop_cost);
      STW(3, CTX(loop_cost), 31);
      LI(4, target >> 1);
      LI(5, in->off);
      branch_out(cur, cur->stub[WHY_IDLE]);
      land(no);
   }
   emit_link(target, start);
}

static void emit_branch(const struct Insn *in, uint32_t start, int *ended)
{
   int cc = in->p2, nwant = 0, i, nfail = 0;
   int fail[4], bo[4], bi[4], test[4];
   int bit = (cc & 16) ? 25 : 24;
   struct Stub *s;

   *ended = 0;
   if (cc == 0)
   {
      emit_taken(in, start);
      *ended = 1;
      return;
   }
   if ((cc & 3) == 3 || (cc & 12) == 12)
      return;                           /* can never be taken */
   if (cc & 3)
   {
      test[nwant] = 26;                 /* taken when Z is clear / set */
      bo[nwant] = (cc & 1) ? 4 : 12;
      bi[nwant++] = 2;
   }
   if (cc & 12)
   {
      test[nwant] = bit;
      if (bit == 25)
      {
         bo[nwant] = (cc & 4) ? 4 : 12; /* N: less than zero */
         bi[nwant++] = 0;
      }
      else
      {
         bo[nwant] = (cc & 4) ? 12 : 4; /* C: not zero */
         bi[nwant++] = 2;
      }
   }
   if (!nwant)                          /* only the N/C selector is set */
   {
      emit_taken(in, start);
      *ended = 1;
      return;
   }
   for (i = 0; i < nwant - 1; i++)
   {
      CMPWI(test[i], 0);
      fail[nfail++] = branch_if(bo[i] ^ 8, bi[i]);
   }
   CMPWI(test[i], 0);
   before = rc;
   s = new_stub(STUB_TAKEN, branch_if(bo[i], bi[i]));
   s->in = in;
   for (i = 0; i < nfail; i++)
      land(fail[i]);
}

/* The parts of a memory access that are not local RAM. */
static void emit_memory_stub(struct Stub *s)
{
   int not_ram, cart = -1, cart2 = -1;

   if (s->external)
   {
      not_ram = test_ram(s->size);
      emit_access(s->load, s->size, s->reg, 27, 3);
      point(branch(), s->resume);
      land(not_ram);
      if (s->load)
      {
         ADDIS(5, 3, -0x80);
         ADDIS(6, 0, 0x5F);
         ORI(6, 6, 0xFF00 - 4);
         CMPLW(5, 6);
         cart = branch_if(BGE);
         LWZ(6, CTX(rom), 31);
         CMPLWI(6, 0);
         cart2 = branch_if(BEQ);
         emit_access(1, s->size, s->reg, 6, 5);
         point(branch(), s->resume);
         land(cart);
         land(cart2);
         if (cur->c.table)
         {
            int other;
            ADDIS(5, 3, (0u - cur->c.table_base + 0x8000) >> 16);
            if ((0u - cur->c.table_base) & 0xFFFF)
               ADDI(5, 5, 0u - cur->c.table_base);
            CMPLWI(5, 0xFFF);
            other = branch_if(BGT);
            LWZ(6, CTX(data), 31);
            emit_access(1, s->size, s->reg, 6, 5);
            point(branch(), s->resume);
            land(other);
         }
      }
   }
}

static void emit_leave(const struct Stub *s)
{
   cache_store(&s->cache);
   if (s->refund)
      ADDI(29, 29, s->refund);
   LI(4, s->off >> 1);
   branch_out(cur, cur->stub[s->why]);
}

/* One instruction through RiscJitCore.step. */
static int step_thunk(struct Context *ctx, uint32_t off, uint32_t opcode,
                      int32_t cycles)
{
   struct Core *k = &cores[ctx->cpu];
   const struct RiscJitCore *c = &k->c;
   uint32_t unlinked = k->unlinked, op = opcode >> 10;
   int leave;

   *c->flag_z = (uint8_t)(ctx->zres == 0);
   *c->flag_n = (uint8_t)(ctx->nres >> 31);
   *c->flag_c = (uint8_t)(ctx->carry != 0);
   k->stats.steps++;
   k->stats.bail_op[op]++;
   k->stats.bail_addr[op] =
      (*c->reg)[op == 43 || op == 49 || op == 58 || op == 60 ? 14
                : op == 44 || op == 50 || op == 59 || op == 61 ? 15
                : (opcode >> 5) & 31];
   leave = c->step(c->base + off, opcode, cycles);
   ctx->zres  = *c->flag_z ? 0 : 1;
   ctx->nres  = *c->flag_n ? 0x80000000u : 0;
   ctx->carry = *c->flag_c ? 1 : 0;
   return leave || k->unlinked != unlinked;
}

static void emit_step(const struct Stub *s)
{
   int stay;
   cache_store(&s->cache);
   STW(26, CTX(zres), 31);
   STW(25, CTX(nres), 31);
   STW(24, CTX(carry), 31);
   LWZ(0, CTX(step_thunk), 31);
   MR(3, 31);
   LI(4, s->off);
   LI(5, 0);
   ORI(5, 5, s->opcode);
   ADDI(6, 29, s->refund);
   MTCTR(0);
   BCTRL();
   LWZ(26, CTX(zres), 31);
   LWZ(25, CTX(nres), 31);
   LWZ(24, CTX(carry), 31);
   CMPWI(3, 0);
   stay = branch_if(BEQ);
   ADDI(29, 29, s->refund - cur->c.cycles[s->opcode >> 10]);
   branch_out(cur, cur->stub[WHY_STEP]);
   land(stay);
   if (s->load)
      LWZ(s->reg, (s->opcode & 31) * 4, 30);
   point(branch(), s->resume);
}

static int compile(uint32_t start, int step)
{
   int i, ended = 0;
   uint32_t bytes = decode(start, step), next;
   struct Block *b;
   uint32_t idx = (start >> 1) + (step ? cur->c.size / 2 : 0);
   /* Only an ordinary block may loop straight to its own beginning. */
   uint32_t self = step ? 0xFFFFFFFFu : start;

   if (!ninsns)
      return 0;
   ncode = nstubs = failed = in_slot = 0;
   cache_reset();
   for (i = 0; i < ninsns && !ended; i++)
   {
      const struct Insn *in = &insns[i];
      at_off    = in->off;
      at_refund = in->refund;
      before    = rc;
      if (in->seg_first)
      {
         struct Stub *s;
         ADDIC_(29, 29, 0u - in->seg_first);
         s = new_stub(STUB_BAIL, branch_if(BLT));
         s->why = WHY_BUDGET;
      }
      if (step)
      {
         if (i)                         /* the first is always affordable */
         {
            struct Stub *s;
            CMPWI(29, 0);
            s = new_stub(STUB_BAIL, branch_if(BLE));
            s->why    = WHY_BUDGET;
            s->refund = 0;
         }
         ADDI(29, 29, 0u - in->refund);
      }
      if (in->op == 52 || in->op == 53)
         emit_branch(in, self, &ended);
      else
         translate(in, in->op, in->p1, in->p2, in->flags);
   }
   if (!ended)
   {
      next = insns[ninsns - 1].off + (insns[ninsns - 1].op == 38 ? 6u : 2u);
      cache_store(&rc);
      if (next < cur->c.size)
         emit_link(next, self);
      else
      {
         load_const(12, cur->c.base + next);
         branch_out(cur, cur->stub[WHY_RAW]);
      }
   }
   /* Cold paths.  A taken side can add more of them. */
   for (i = 0; i < nstubs && !failed; i++)
   {
      struct Stub *s = &stubs[i];
      land(s->from);
      if (s->kind == STUB_TAKEN)
      {
         rc = s->cache;
         emit_taken(s->in, self);
      }
      else
      {
         if (s->kind == STUB_MEMORY)
            emit_memory_stub(s);
         if (s->kind == STUB_STEP
             || (s->kind == STUB_MEMORY && s->external && !s->slot))
            emit_step(s);
         else
            emit_leave(s);
      }
   }
   if (failed)
      return 0;

   if (cur->code_pos + (uint32_t)ncode * 4 > cur->code_size
       || cur->block_count >= MAX_BLOCKS
       || cur->source_used + bytes > SOURCE_POOL)
   {
      RiscJitFlush(cur_cpu);
      cur->stats.flushes++;
      return 0;                         /* still hot: comes straight back */
   }
   if (!rjit_write(cur->code + cur->code_pos, code, (uint32_t)ncode * 4))
   {
      cur->ready = 0;
      return 0;
   }
   b = &cur->blocks[cur->block_count];
   b->start  = (uint16_t)start;
   b->bytes  = (uint16_t)bytes;
   b->step   = (uint8_t)step;
   b->entry  = (uint32_t)(uintptr_t)(cur->code + cur->code_pos);
   b->source = cur->source_used;
   b->next   = cur->chain[idx];
   memcpy(cur->source_pool + b->source, cur->c.ram + start, bytes);
   cur->chain[idx]   = cur->block_count++;
   cur->source_used += bytes;
   cur->code_pos    += ((uint32_t)ncode * 4 + 31) & ~31u;
   cur->stats.blocks++;
   cur->stats.code_bytes = cur->code_pos;
   return 1;
}

/* ---- blocks ------------------------------------------------------------- */

static void link_block(struct Core *k, int cpu, int n)
{
   const struct Block *b = &k->blocks[n];
   uint32_t i;
   if (b->step)
      k->linked[(b->start >> 1) + k->c.size / 2] = n;
   else
   {
      k->linked[b->start >> 1] = n;
      k->table[b->start >> 1]  = b->entry;
   }
   for (i = b->start >> 1; i < (uint32_t)(b->start + b->bytes + 1) >> 1; i++)
      risc_jit_map[cpu][i]++;
}

static void unlink_block(struct Core *k, int cpu, int n)
{
   const struct Block *b = &k->blocks[n];
   uint32_t i;
   k->unlinked++;
   if (b->step)
      k->linked[(b->start >> 1) + k->c.size / 2] = -1;
   else
   {
      k->linked[b->start >> 1] = -1;
      k->table[b->start >> 1]  =
         (uint32_t)(uintptr_t)(k->code + k->stub[WHY_MISS]);
   }
   for (i = b->start >> 1; i < (uint32_t)(b->start + b->bytes + 1) >> 1; i++)
      risc_jit_map[cpu][i]--;
}

void RiscJitInvalidate(int cpu, uint32_t off, uint32_t len)
{
   struct Core *k = &cores[cpu];
   uint32_t first = off >> 1, last, i, from;
   const uint8_t *map = risc_jit_map[cpu];

   if (!map || off >= k->c.size)
      return;
   last = (off + len - 1) >> 1;
   if (last >= k->c.size >> 1)
      last = (k->c.size >> 1) - 1;
   for (i = first; i <= last && !map[i]; i++) { }
   if (i > last)
      return;
   from = first > RJIT_MAX_HALFWORDS ? first - RJIT_MAX_HALFWORDS : 0;
   for (i = from; i <= last; i++)
   {
      int step;
      for (step = 0; step < 2; step++)
      {
         int n = k->linked[i + (step ? k->c.size / 2 : 0)];
         if (n >= 0 && (uint32_t)k->blocks[n].start + k->blocks[n].bytes > off)
         {
            unlink_block(k, cpu, n);
            k->stats.invalidated++;
         }
      }
   }
}

void RiscJitFlush(int cpu)
{
   struct Core *k = &cores[cpu];
   uint32_t i;
   if (!k->table)
      return;
   k->unlinked++;
   for (i = 0; i < k->c.size / 2; i++)
   {
      k->table[i]  = (uint32_t)(uintptr_t)(k->code + k->stub[WHY_MISS]);
      k->linked[i] = k->linked[i + k->c.size / 2] = -1;
      k->chain[i]  = k->chain[i + k->c.size / 2]  = -1;
      risc_jit_map[cpu][i] = 0;
   }
   memset(k->hot, 0, k->c.size);
   k->block_count = 0;
   k->source_used = 0;
   k->code_pos    = k->code_start;
}

/* Finds or makes the block at `off`; 0 while the place is not hot. */
static int find_block(struct Core *k, int cpu, uint32_t off, int step)
{
   uint32_t idx = (off >> 1) + (step ? k->c.size / 2 : 0);
   int n;
   if (k->linked[idx] >= 0)
      return 1;
   for (n = k->chain[idx]; n >= 0; n = k->blocks[n].next)
   {
      const struct Block *b = &k->blocks[n];
      if (!memcmp(k->source_pool + b->source, k->c.ram + off, b->bytes))
      {
         link_block(k, cpu, n);
         k->stats.relinks++;
         return 1;
      }
   }
   if (k->hot[idx] < RJIT_HOT)
   {
      k->hot[idx]++;
      return 0;
   }
   cur     = k;
   cur_cpu = cpu;
   if (!compile(off, step))
      return 0;
   link_block(k, cpu, k->chain[idx]);
   return 1;
}

/* ---- entering and leaving ----------------------------------------------- */

typedef int32_t (*enter_t)(struct Context *ctx, uint32_t entry, int32_t cycles);

static int build_stubs(struct Core *k)
{
   int i;
   ncode = failed = 0;
   cur   = k;
   k->code_pos = 0;

   k->enter = 0;
   emit(D_FORM(37, 1, 1, -96));                             /* stwu */
   MFLR(0);
   STW(0, 100, 1);
   emit(D_FORM(47, 14, 1, 16));                             /* stmw r14 */
   MR(31, 3);
   MR(29, 5);
   MTCTR(4);
   LWZ(30, CTX(reg), 31);
   LWZ(28, CTX(ram), 31);
   LWZ(27, CTX(main_ram), 31);
   LWZ(26, CTX(zres), 31);
   LWZ(25, CTX(nres), 31);
   LWZ(24, CTX(carry), 31);
   LWZ(23, CTX(table), 31);
   BCTR();

   k->leave = (uint32_t)ncode * 4;
   STW(26, CTX(zres), 31);
   STW(25, CTX(nres), 31);
   STW(24, CTX(carry), 31);
   MR(3, 29);
   emit(D_FORM(46, 14, 1, 16));                             /* lmw r14 */
   LWZ(0, 100, 1);
   MTLR(0);
   ADDI(1, 1, 96);
   BLR();

   for (i = 0; i < WHY_COUNT; i++)
   {
      k->stub[i] = (uint32_t)ncode * 4;
      if (i == WHY_RAW)
         STW(12, CTX(pc), 31);
      else if (i != WHY_STEP)               /* the handler has set pc */
      {
         RLWINM(4, 4, 1, 0, 30);
         STW(4, CTX(pc), 31);
      }
      if (i == WHY_IDLE)
         STW(5, CTX(jr), 31);
      LI(3, i);
      STW(3, CTX(reason), 31);
      branch_out(k, k->leave);
   }
   if (failed || !rjit_write(k->code, code, (uint32_t)ncode * 4))
      return 0;
   k->code_start = k->code_pos = ((uint32_t)ncode * 4 + 31) & ~31u;
   return 1;
}

static void setup(int cpu)
{
   struct Core *k = &cores[cpu];
   uint32_t halves = k->c.size / 2;

   k->ready = 0;
   if (!rjit_mem || !k->c.size)
      return;
   if (!k->table)
   {
      k->table       = (uint32_t *)malloc(halves * sizeof(uint32_t));
      k->linked      = (int32_t *)malloc(2 * halves * sizeof(int32_t));
      k->chain       = (int32_t *)malloc(2 * halves * sizeof(int32_t));
      k->hot         = (uint8_t *)malloc(2 * halves);
      k->blocks      = (struct Block *)malloc(MAX_BLOCKS * sizeof(struct Block));
      k->source_pool = (uint8_t *)malloc(SOURCE_POOL);
      risc_jit_map[cpu] = (uint8_t *)malloc(halves + 4);
   }
   if (!k->table || !k->linked || !k->chain || !k->hot || !k->blocks
       || !k->source_pool || !risc_jit_map[cpu])
      return;
   k->code_size = (rjit_mem_size / 2) & ~31u;
   k->code      = rjit_mem + (cpu ? k->code_size : 0);
   if (k->code_size < 0x10000 || !build_stubs(k))
      return;
   RiscJitFlush(cpu);
   k->ready = 1;
}

void RiscJitSetMemory(void *base, uint32_t size, risc_jit_write_t write)
{
   rjit_mem      = (uint8_t *)base;
   rjit_mem_size = size;
   rjit_write    = write;
   setup(RJIT_GPU);
   setup(RJIT_DSP);
}

void RiscJitInitCore(int cpu, const struct RiscJitCore *core)
{
   cores[cpu].c = *core;
   memset(&cores[cpu].stats, 0, sizeof(cores[cpu].stats));
   setup(cpu);
}

void RiscJitGetStats(int cpu, struct RiscJitStats *out)
{
   *out = cores[cpu].stats;
}

int RiscJitUsable(int cpu)
{
   return cores[cpu].ready
       && !vjs.gpuPipelineTiming && !busArbiter.enabled
       && hwHazards == HAZARDS_OFF && !hotspotActive
       && !blitMemoMode && !blitMemoRecording
       && !BUSOBS_ON() && !crashDetectPollWatch
       && !(cpu == RJIT_GPU ? instrTraceGPU : instrTraceDSP);
}

void RiscJitCount(int cpu, int32_t cycles)
{
   if (cycles > 0)
      cores[cpu].stats.cycles_total += (uint32_t)cycles;
}

int32_t RiscJitRun(int cpu, int32_t cycles, int skip_idle, int *why,
                   uint32_t *jr_pc)
{
   struct Core *k = &cores[cpu];
   struct Context *x = &k->ctx;
   const struct RiscJitCore *c = &k->c;
   int32_t before_run = cycles;
   uint32_t off = *c->pc - c->base, entry, halves;

   *why = RJIT_INTERPRET;
   if (off >= c->size || (off & 1))
      return cycles;
   if (k->running)                     /* an access came back to this core */
   {
      *why = RJIT_BUDGET;
      return cycles;
   }
   halves = c->size / 2;
   if (k->linked[off >> 1] >= 0)
      entry = k->table[off >> 1];
   else if (cycles > 0 && find_block(k, cpu, off, 1))
      entry = k->blocks[k->linked[(off >> 1) + halves]].entry;
   else
      return cycles;

   x->reg       = *c->reg;
   x->alt       = *c->alt;
   x->zres      = *c->flag_z ? 0 : 1;
   x->nres      = *c->flag_n ? 0x80000000u : 0;
   x->carry     = *c->flag_c ? 1 : 0;
   x->ram       = c->ram;
   x->main_ram  = jaguarMainRAM;
   x->rom       = JaguarCartReadsPlain() ? jaguarMainROM : NULL;
   x->table     = k->table;
   x->map       = risc_jit_map[cpu];
   x->skip_idle = (uint32_t)skip_idle;
   x->loop_ops  = 0;
   x->acc       = (uint32_t *)c->acc;
   x->hidata    = c->hidata;
   x->op_thunk  = (uint32_t)(uintptr_t)op_thunk;
   x->step_thunk = (uint32_t)(uintptr_t)step_thunk;
   x->cpu       = (uint32_t)cpu;
   x->data      = c->table;

   for (;;)
   {
      k->running = 1;
      cycles = ((enter_t)(uintptr_t)(k->code + k->enter))
                  (x, entry, cycles);
      k->running = 0;
      if (x->reason == WHY_STEP)
         break;
      if (x->reason == WHY_RAW)
      {
         *c->pc = x->pc;
         break;
      }
      *c->pc = c->base + x->pc;
      if (cycles <= 0 || (x->reason != WHY_MISS && x->reason != WHY_BUDGET))
         break;
      off = x->pc;
      if (x->reason == WHY_MISS && find_block(k, cpu, off, 0))
         entry = k->table[off >> 1];
      else if (find_block(k, cpu, off, 1))
         entry = k->blocks[k->linked[(off >> 1) + halves]].entry;
      else
         break;
   }

   *c->flag_z = (uint8_t)(x->zres == 0);
   *c->flag_n = (uint8_t)(x->nres >> 31);
   *c->flag_c = (uint8_t)(x->carry != 0);
   /* The idle-loop probe wants exact counts for one plain pass of a loop.
    * Otherwise this is only a sign of life, so cycles will do. */
   if (x->reason == WHY_IDLE
       && (uint32_t)(before_run - cycles) == x->loop_cost)
   {
      *c->op_count += x->loop_ops;
      if (c->jr_taken)
         ++*c->jr_taken;
   }
   else
      *c->op_count += (uint32_t)(before_run - cycles);
   k->stats.cycles_jit += (uint32_t)(before_run - cycles);
   if (x->reason == WHY_BUDGET)
   {
      *why = RJIT_BUDGET;
      if (cycles > 0)
         k->stats.exit_budget++;
   }
   else if (x->reason == WHY_STEP)
      *why = RJIT_AGAIN;
   else if (x->reason == WHY_IDLE)
   {
      *why   = RJIT_IDLE;
      *jr_pc = c->base + x->jr;
   }
   else if (x->reason == WHY_BAIL)
   {
      const uint8_t *at = c->ram + x->pc;
      int op = at[0] >> 2;
      if (op == 52 || op == 53)
      {
         at += 2;
         op  = at[0] >> 2;
      }
      k->stats.exit_bail++;
      k->stats.bail_op[op]++;
      k->stats.bail_addr[op] =
         (*c->reg)[op == 43 || op == 49 || op == 58 || op == 60 ? 14
                   : op == 44 || op == 50 || op == 59 || op == 61 ? 15
                   : ((at[0] & 3) << 3) | (at[1] >> 5)];
   }
   return cycles;
}

#endif
