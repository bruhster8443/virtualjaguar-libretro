/*
 * risc_rest.h -- a RISC core waiting in a loop, from slice to slice.
 *
 * Included by gpu.c and dsp.c.  Their idle-loop probes prove, within one
 * slice, that a wait loop changes nothing, and skip to the slice's last pass.
 * A core can spend thousands of slices per frame like that, and proving it
 * anew costs far more than the wait.
 *
 * So once the probe has found a loop whose pass leaves every register as it
 * was, one pass is recorded: pc, flags, registers and time spent before each
 * instruction.  A later slice that finds the core in one of those states,
 * with the code and the memory the loop uses unchanged, must go round the
 * same circle; where its budget ends is a matter of arithmetic.
 *
 * A register the loop only counts up or down with may differ: it is moved on by
 * as many steps as there were passes.  The probe proves that nothing else in
 * the loop looks at it.  If the counting sets the flags, those are only the
 * same while the count keeps its sign and stays clear of zero.
 *
 * Nothing has to be invalidated.  Every slice compares all the loop depends
 * on with the record: the registers it reads or writes, the flags, its code
 * and the words it loads or stores.  The caller checks interrupts and modes.
 *
 * The including file defines
 *   REST_NAME(x)              names for this core
 *   REST_BASE, REST_SIZE, REST_RAM      local RAM
 *   REST_PC, REST_REG, REST_ALT, REST_Z, REST_N, REST_C, REST_OPS
 *   REST_ZERO                 the table that turns operand 0 into 32
 *   REST_BANK0, REST_BANK1    both register banks
 *   REST_ADMITTED(idx)        the probe's list of harmless instructions
 *   REST_STEP(op)             runs one instruction, pc already advanced
 *   REST_CYCLES               cost of each instruction
 *   REST_OPERANDS             the probe's operand decoder
 *   REST_OP_FLAGS             per opcode: 1 reads field 1, 2 reads field 2,
 *                             4 writes field 2
 */

#define REST_UNITS 18        /* instructions of one pass, and one more */
#define REST_REGS  24
#define REST_WORDS 24
#define REST_CODE  40        /* bytes: 15 words, the jr and its delay slot */

static struct
{
   int       ready;          /* a pass is recorded */
   int       at;             /* where in it the last slice ended, or -1 */
   uint32_t  head, bytes;
   uint8_t   code[REST_CODE];
   uint32_t *bank;
   int       units, regs, loads;
   uint32_t *reg[REST_REGS];
   uint32_t  step[REST_REGS];       /* what one pass adds to it */
   uint8_t   flags[REST_REGS];      /* and whether that sets the flags */
   uint32_t  load[REST_WORDS], loaded[REST_WORDS];
   struct
   {
      uint32_t pc, ops;      /* ops and cycles since the head */
      int32_t  cycles;
      uint8_t  z, n, c;
      uint32_t value[REST_REGS];
   } pos[REST_UNITS];
} REST_NAME(rest);

/* A word the loop may load or store, as it is in memory; 0 if it may not.  The
 * GPU's probe allows stores to local RAM: each pass stores what is there
 * already, until someone else changes it. */
static int REST_NAME(rest_word)(uint32_t addr, uint32_t *out)
{
   addr &= ~(uint32_t)3;
   if (addr >= REST_BASE && addr < REST_BASE + REST_SIZE)
      memcpy(out, REST_RAM + (addr - REST_BASE), 4);
   else if (addr < 0x200000)
      memcpy(out, jaguarMainRAM + addr, 4);
   else
      return 0;
   return 1;
}

static int REST_NAME(rest_matches)(int at)
{
   int i;
   uint32_t word;

   if (REST_PC != REST_NAME(rest).pos[at].pc
         || REST_REG != REST_NAME(rest).bank
         || REST_Z != REST_NAME(rest).pos[at].z
         || REST_N != REST_NAME(rest).pos[at].n
         || REST_C != REST_NAME(rest).pos[at].c)
      return 0;
   for (i = 0; i < REST_NAME(rest).loads; i++)
      if (!REST_NAME(rest_word)(REST_NAME(rest).load[i], &word)
            || word != REST_NAME(rest).loaded[i])
         return 0;
   for (i = 0; i < REST_NAME(rest).regs; i++)
      if (!REST_NAME(rest).step[i]
            && *REST_NAME(rest).reg[i] != REST_NAME(rest).pos[at].value[i])
         return 0;
   return !memcmp(REST_NAME(rest).code,
         REST_RAM + (REST_NAME(rest).head - REST_BASE),
         REST_NAME(rest).bytes);
}

/* Whether a count that sets the flags goes from one value to another with the
 * same flags all the way, and within the passes at either end. */
static int REST_NAME(rest_clear)(uint32_t from, uint32_t to)
{
   return !((from ^ to) >> 31)
       && (from & 0x7FFFFFFF) - 0x400 < 0x7FFFF800
       && (to   & 0x7FFFFFFF) - 0x400 < 0x7FFFF800;
}

/* Spends the slice in the recorded loop, from state `at` of it.  0 if the
 * core is not in that state, and then nothing has changed.  *last gets what
 * was left of the budget before the last instruction, *over what is left after
 * it: zero or less. */
static int REST_NAME(rest_run)(int at, int32_t cycles, int32_t *last,
      int32_t *over)
{
   int32_t  total, left;
   uint32_t rounds;
   int      i, end;

   if (!REST_NAME(rest).ready || at < 0 || cycles <= 0
         || !REST_NAME(rest_matches)(at))
      return 0;
   total  = REST_NAME(rest).pos[REST_NAME(rest).units].cycles;
   left   = REST_NAME(rest).pos[at].cycles + cycles;
   rounds = (uint32_t)(left / total);
   left  -= (int32_t)rounds * total;
   for (i = 0; i < REST_NAME(rest).regs; i++)
      if (REST_NAME(rest).flags[i]
            && (((*REST_NAME(rest).reg[i]
                     ^ REST_NAME(rest).pos[0].value[i]) >> 31)
               || !REST_NAME(rest_clear)(*REST_NAME(rest).reg[i],
                     *REST_NAME(rest).reg[i]
                     + rounds * REST_NAME(rest).step[i])))
         return 0;
   /* The first instruction boundary at which the budget is gone. */
   for (end = 0; REST_NAME(rest).pos[end].cycles < left; end++) { }
   if (end == 0)
      *last = total - REST_NAME(rest).pos[REST_NAME(rest).units - 1].cycles;
   else
      *last = left - REST_NAME(rest).pos[end - 1].cycles;
   *over = left - REST_NAME(rest).pos[end].cycles;
   REST_OPS += rounds * REST_NAME(rest).pos[REST_NAME(rest).units].ops
             + REST_NAME(rest).pos[end].ops - REST_NAME(rest).pos[at].ops;
   for (i = 0; i < REST_NAME(rest).regs; i++)
      if (REST_NAME(rest).step[i])
         *REST_NAME(rest).reg[i] += rounds * REST_NAME(rest).step[i]
               + REST_NAME(rest).pos[end].value[i]
               - REST_NAME(rest).pos[at].value[i];
   if (end == REST_NAME(rest).units)
      end = 0;
   REST_PC = REST_NAME(rest).pos[end].pc;
   REST_Z  = REST_NAME(rest).pos[end].z;
   REST_N  = REST_NAME(rest).pos[end].n;
   REST_C  = REST_NAME(rest).pos[end].c;
   for (i = 0; i < REST_NAME(rest).regs; i++)
      if (!REST_NAME(rest).step[i])
         *REST_NAME(rest).reg[i] = REST_NAME(rest).pos[end].value[i];
   REST_NAME(rest).at = end;
   return 1;
}

static int REST_NAME(rest_add_reg)(uint32_t *reg)
{
   int i;
   for (i = 0; i < REST_NAME(rest).regs; i++)
      if (REST_NAME(rest).reg[i] == reg)
         return 1;
   if (i == REST_REGS)
      return 0;
   REST_NAME(rest).reg[i] = reg;
   REST_NAME(rest).step[i] = 0;
   REST_NAME(rest).flags[i] = 0;
   REST_NAME(rest).regs   = i + 1;
   return 1;
}

#define REST_FETCH(a) \
   ((uint16_t)((REST_RAM[(a) - REST_BASE] << 8) | REST_RAM[(a) - REST_BASE + 1]))

/* All registers of one instruction; 0 if it does not belong in such a loop. */
static int REST_NAME(rest_note)(uint16_t op)
{
   int src[3], nsrc, dst, i;
   if ((op >> 10) == 53)
      return 1;
   if ((op >> 10) == 52)
      return REST_NAME(rest_add_reg)(&REST_REG[(op >> 5) & 0x1F]);
   if (!REST_OPERANDS((uint32_t)(op >> 10), (op >> 5) & 0x1F, op & 0x1F, 0, 32,
            src, &nsrc, &dst))
      return 0;
   if (dst >= 0)
      src[nsrc++] = dst;     /* never more than two sources */
   for (i = 0; i < nsrc; i++)
      if (!REST_NAME(rest_add_reg)(src[i] < 32 ? &REST_REG[src[i]]
                                               : &REST_ALT[src[i] - 32]))
         return 0;
   return 1;
}

/* A load whose target the next instruction overwrites: the data lands after
 * it (#811), which the plain steps below do not do. */
static int REST_NAME(rest_lands_late)(uint16_t load, uint16_t next)
{
   int l = load >> 10, n = next >> 10, f = REST_OP_FLAGS[n];
   if (!((l >= 39 && l <= 44) || l == 58 || l == 59))
      return 0;
   return (load & 0x1F) == (next & 0x1F) && (f & 6) == 4
       && !((f & 1) && ((next >> 5) & 0x1F) == (next & 0x1F))
       && !((n >= 39 && n <= 50) || (n >= 58 && n <= 61));
}

static void REST_NAME(rest_save)(int i, uint32_t ops, int32_t cycles)
{
   int r;
   REST_NAME(rest).pos[i].pc     = REST_PC;
   REST_NAME(rest).pos[i].ops    = ops;
   REST_NAME(rest).pos[i].cycles = cycles;
   REST_NAME(rest).pos[i].z      = REST_Z;
   REST_NAME(rest).pos[i].n      = REST_N;
   REST_NAME(rest).pos[i].c      = REST_C;
   for (r = 0; r < REST_NAME(rest).regs; r++)
      REST_NAME(rest).pos[i].value[r] = *REST_NAME(rest).reg[r];
}

/* Runs one pass of the loop the probe has just proved to change nothing, and
 * records it.  pc is at its head, `jr` is the branch that closes it.  `delta`
 * has what a pass adds to each register of bank 0 and then 1, or is NULL for
 * nothing.  Returns the cycles that took; 0 if it will not, and then nothing
 * has run. */
static int32_t REST_NAME(rest_record)(uint32_t head, uint32_t jr,
      const uint32_t *delta)
{
   uint32_t ops = REST_OPS, pc;
   int32_t  cycles = 0;
   int      i;

   REST_NAME(rest).ready = 0;
   REST_NAME(rest).at    = -1;
   REST_NAME(rest).head  = head;
   REST_NAME(rest).bytes = jr + 4 - head;
   REST_NAME(rest).bank  = REST_REG;
   REST_NAME(rest).regs  = REST_NAME(rest).loads = 0;
   if (REST_NAME(rest).bytes > REST_CODE
         || jr + 4 > REST_BASE + REST_SIZE)
      return 0;
   for (pc = head; pc <= jr + 2; )
   {
      uint16_t op = REST_FETCH(pc);
      pc += (op >> 10) == 38 ? 6 : 2;
      if (!REST_NAME(rest_note)(op)
            || REST_NAME(rest_lands_late)(op,
                  REST_FETCH(pc <= jr + 2 ? pc : head)))
         return 0;
   }
   memcpy(REST_NAME(rest).code, REST_RAM + (head - REST_BASE),
         REST_NAME(rest).bytes);
   for (i = 0; delta && i < 64; i++)
   {
      uint32_t *reg = i < 32 ? &REST_BANK0[i] : &REST_BANK1[i - 32];
      int j;
      if (!delta[i])
         continue;
      for (j = 0; j < REST_NAME(rest).regs; j++)
         if (REST_NAME(rest).reg[j] == reg)
            REST_NAME(rest).step[j] = delta[i];
   }
   for (pc = head; delta && pc <= jr + 2; )
   {
      uint16_t op = REST_FETCH(pc);
      pc += (op >> 10) == 38 ? 6 : 2;
      for (i = 0; i < REST_NAME(rest).regs; i++)
         if (REST_NAME(rest).step[i]
               && REST_NAME(rest).reg[i] == &REST_REG[op & 0x1F]
               && (op >> 10) != 53 && (op >> 10) != 3 && (op >> 10) != 7)
            REST_NAME(rest).flags[i] = 1;
   }

   for (i = 0; i < REST_UNITS - 1; i++)
   {
      uint16_t op  = REST_FETCH(REST_PC);
      uint32_t idx = op >> 10, p1 = (op >> 5) & 0x1F, ea;
      int      load = 1, slot;

      REST_NAME(rest_save)(i, REST_OPS - ops, cycles);
      /* The jr's delay slot runs within it, and may load as well. */
      for (slot = 0; slot < 2; slot++)
      {
         load = 1;
         switch (idx)
         {
            case 39: case 40: case 41: case 47: ea = REST_REG[p1]; break;
            case 43: case 49: ea = REST_REG[14] + (REST_ZERO[p1] << 2); break;
            case 44: case 50: ea = REST_REG[15] + (REST_ZERO[p1] << 2); break;
            case 58: case 60: ea = REST_REG[14] + REST_REG[p1]; break;
            case 59: case 61: ea = REST_REG[15] + REST_REG[p1]; break;
            default: ea = 0; load = 0; break;
         }
         /* The GPU does not align every address: two words then. */
         for (load += load && (ea & 3); load; load--, ea += 4)
         {
            if (REST_NAME(rest).loads >= REST_WORDS
                  || !REST_NAME(rest_word)(ea,
                        &REST_NAME(rest).loaded[REST_NAME(rest).loads]))
               return cycles;
            REST_NAME(rest).load[REST_NAME(rest).loads++] = ea;
         }
         if (idx != 53 && idx != 52)
            break;
         op  = REST_FETCH(REST_PC + 2);
         idx = op >> 10;
         p1  = (op >> 5) & 0x1F;
      }
      op  = REST_FETCH(REST_PC);
      idx = op >> 10;
      REST_PC += 2;
      REST_OPS++;
      REST_STEP(op);
      cycles += REST_CYCLES[idx];
      if (REST_PC == head)
      {
         REST_NAME(rest_save)(i + 1, REST_OPS - ops, cycles);
         REST_NAME(rest).units = i + 1;
         /* Back where it began, as the probe said? */
         REST_NAME(rest).ready = cycles > 0 && REST_NAME(rest_matches)(0);
         for (slot = 0; slot < REST_NAME(rest).regs; slot++)
            if (*REST_NAME(rest).reg[slot] - REST_NAME(rest).pos[0].value[slot]
                  != REST_NAME(rest).step[slot]
                  || (REST_NAME(rest).flags[slot] && !REST_NAME(rest_clear)(
                        REST_NAME(rest).pos[0].value[slot],
                        *REST_NAME(rest).reg[slot])))
               REST_NAME(rest).ready = 0;
         return cycles;
      }
      if (REST_PC < head || REST_PC > jr)
         return cycles;
   }
   return cycles;
}

/* The probes look at jr only.  A loop closed by a jump through a register is
 * looked for here, before a slice, if the last one ended nearby.  Only loops
 * without stores and other branches: for those a pass that ends as it began is
 * proof enough, as all they do depends on what is compared.  Returns what is
 * left of the cycles. */
static int32_t REST_NAME(rest_jump_loop)(int32_t cycles)
{
   static uint32_t before, refused;
   uint32_t pc = REST_PC, head, at, i;
   uint16_t op = 0;
   int32_t  last, over;

   if (pc - before + 32 > 64 || pc < REST_BASE || pc >= REST_BASE + REST_SIZE - 48)
   {
      before = pc;
      return cycles;
   }
   for (at = pc, i = 0; i < 12; i++)
   {
      op = REST_FETCH(at);
      if ((op >> 10) == 52)
         break;
      if (!REST_ADMITTED(op >> 10))
         return cycles;
      at += (op >> 10) == 38 ? 6 : 2;
   }
   if (i == 12)
      return cycles;
   head = REST_REG[(op >> 5) & 0x1F];
   if ((head & 1) || head < REST_BASE || head > pc || at - head > 30
         || at == refused)
      return cycles;
   for (i = head; i <= at + 2; )
   {
      uint32_t idx = (op = REST_FETCH(i)) >> 10;
      if (i != at && ((idx >= 45 && idx <= 50) || idx == 60 || idx == 61
               || !REST_ADMITTED(idx) || (i > at && idx == 38)))
      {
         refused = at;
         return cycles;
      }
      i += idx == 38 ? 6 : 2;
      if (REST_NAME(rest_lands_late)(op, REST_FETCH(i <= at + 2 ? i : head)))
         return cycles;
   }
   /* On to the head, unless the loop ends first. */
   for (i = 0; REST_PC != head; i++)
   {
      if (cycles <= 0 || i == REST_UNITS || REST_PC < head || REST_PC > at)
         return cycles;
      op = REST_FETCH(REST_PC);
      REST_PC += 2;
      REST_OPS++;
      REST_STEP(op);
      cycles -= REST_CYCLES[op >> 10];
   }
   /* A pass takes at most this much; the slice must not be overrun. */
   if (cycles < 64)
      return cycles;
   if (!(REST_NAME(rest).ready && REST_NAME(rest).head == head
            && REST_NAME(rest_matches)(0)))
   {
      cycles -= REST_NAME(rest_record)(head, at, NULL);
      if (!REST_NAME(rest).ready)
         refused = at;
   }
   if (cycles > 0 && REST_NAME(rest_run)(0, cycles, &last, &over))
      return over;
   return cycles;
}
