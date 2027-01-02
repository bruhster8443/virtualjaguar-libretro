/*
 * blitter_direct.h -- one line of a blit, without the gate-level model.
 *
 * Included by blitter.c.  BlitterMidsummer2 steps the blitter's state machine
 * clock by clock and sends every pixel through models of its adders and
 * multiplexers.  For the usual kinds of blit the outcome of all that is known
 * in advance; the code here computes it directly, bit for bit the same:
 * memory, pointers and the data registers the next line starts from.
 *
 * Covered: 8 and 16 bpp in pixel and phrase mode (32 bpp in phrase mode
 * without comparators), any source stepping, Gouraud and Z computation,
 * source shading, colour and Z comparison, clipping.  Everything else (bit
 * to pixel expansion, source Z reads, ADDDSEL...) is left to the model.
 */
#ifndef BLITTER_DIRECT_H
#define BLITTER_DIRECT_H

#if defined(__GNUC__)
#define BLITTER_NOINLINE __attribute__((noinline))
#else
#define BLITTER_NOINLINE
#endif

struct BdChannel
{
   uint16_t x, y, fx, fy;        /* position and fraction */
   uint16_t dx, dy, dfx, dfy;    /* added per step, fraction with carry */
   uint16_t andx;                /* kept bits of x after a step */
   uint16_t maskx, masky;        /* for addressing only (A2_MASK) */
   uint32_t ya;                  /* of the current y */
   uint32_t base;                /* in phrases */
   uint8_t  ps, mul, width, z;
};

struct BdLine
{
   struct BdChannel src, dst;
   uint64_t srcd1, srcd2, dstd, patd, srcz1, srcz2, dstz;
   uint32_t iinc, zinc;
   uint16_t icount;
   uint16_t win_x, win_y;
   uint8_t  ps, lfu, zmode, srcshift;
   bool srcen, srcenx, dsten, dstenz, dstwrz, gourd, gourz, topben, patdsel;
   bool cmpdst, dcompen, bkgwren, srcshade;
   uint8_t  clip;                /* 0 none, 1 A1 is dst, 2 A1 is src */
};

/* ---- memory ------------------------------------------------------------- */

/* Set for each line: the cartridge, if reading it is all there is to it, and
 * the GPU's local RAM. */
static const uint8_t *bd_rom;
static uint8_t *bd_gpu_ram;

#define BD_IN_ROM(addr) ((addr) - 0x800000u < 0x5FFEF8u && bd_rom)
#define BD_IN_GPU(addr) ((addr) - 0xF03000u < 0xFF9u)

static BLITTER_ALWAYS_INLINE uint32_t bd_get32(const uint8_t *p)
{
#ifdef MSB_FIRST
   uint32_t v;
   memcpy(&v, p, 4);
   return v;
#else
   return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16)
        | ((uint32_t)p[2] << 8) | p[3];
#endif
}

static BLITTER_ALWAYS_INLINE void bd_put32(uint8_t *p, uint32_t v)
{
#ifdef MSB_FIRST
   memcpy(p, &v, 4);
#else
   p[0] = (uint8_t)(v >> 24);
   p[1] = (uint8_t)(v >> 16);
   p[2] = (uint8_t)(v >> 8);
   p[3] = (uint8_t)v;
#endif
}

static BLITTER_ALWAYS_INLINE uint64_t bd_read_phrase(uint32_t addr)
{
   if (addr < 0x200000)
      return ((uint64_t)bd_get32(jaguarMainRAM + addr) << 32)
           | bd_get32(jaguarMainRAM + addr + 4);
   if (BD_IN_ROM(addr) || BD_IN_GPU(addr))
   {
      const uint8_t *p = addr < 0xF00000 ? bd_rom + (addr - 0x800000)
                                         : bd_gpu_ram + (addr & 0xFFF);
      return ((uint64_t)bd_get32(p) << 32) | bd_get32(p + 4);
   }
   return ((uint64_t)JaguarReadLong(addr, BLITTER) << 32)
        | JaguarReadLong(addr + 4, BLITTER);
}

static BLITTER_ALWAYS_INLINE void bd_write_phrase(uint32_t addr, uint64_t v)
{
   if (addr < 0x200000)
   {
      bd_put32(jaguarMainRAM + addr, (uint32_t)(v >> 32));
      bd_put32(jaguarMainRAM + addr + 4, (uint32_t)v);
      return;
   }
   if (BD_IN_GPU(addr))
   {
      uint32_t off = addr & 0xFFF;
      RISC_JIT_NOTE_WRITE(0, off, 4);
      RISC_JIT_NOTE_WRITE(0, off + 4, 4);
      bd_put32(bd_gpu_ram + off, (uint32_t)(v >> 32));
      bd_put32(bd_gpu_ram + off + 4, (uint32_t)v);
      return;
   }
   JaguarWriteLong(addr, (uint32_t)(v >> 32), BLITTER);
   JaguarWriteLong(addr + 4, (uint32_t)v, BLITTER);
}

static BLITTER_ALWAYS_INLINE uint32_t bd_get_pixel(const uint8_t *p, int ps)
{
   if (ps == 3)
      return p[0];
#ifdef MSB_FIRST
   {
      uint16_t w;
      memcpy(&w, p, 2);
      return w;
   }
#else
   return ((uint32_t)p[0] << 8) | p[1];
#endif
}

static BLITTER_ALWAYS_INLINE void bd_put_pixel(uint8_t *p, uint32_t v, int ps)
{
   if (ps == 3)
      p[0] = (uint8_t)v;
   else
   {
#ifdef MSB_FIRST
      uint16_t w = (uint16_t)v;
      memcpy(p, &w, 2);
#else
      p[0] = (uint8_t)(v >> 8);
      p[1] = (uint8_t)v;
#endif
   }
}

/* The model always reads eight bytes and keeps the first pixel.  Where that
 * can have effects, so do the same. */
static BLITTER_NOINLINE uint32_t bd_read_pixel_far(uint32_t addr, int ps)
{
   uint32_t v;
   if (BD_IN_GPU(addr))
      return bd_get_pixel(bd_gpu_ram + (addr & 0xFFF), ps);
   if (BD_IN_ROM(addr))
      return bd_get_pixel(bd_rom + (addr - 0x800000), ps);
   v = JaguarReadLong(addr, BLITTER);
   if (addr < 0x800000 || addr >= 0xDFFF00)
      JaguarReadLong(addr + 4, BLITTER);
   return ps == 3 ? v >> 24 : v >> 16;
}

static BLITTER_ALWAYS_INLINE uint32_t bd_read_pixel(uint32_t addr, int ps)
{
   if (addr < 0x200000)
      return bd_get_pixel(jaguarMainRAM + addr, ps);
   return bd_read_pixel_far(addr, ps);
}

static BLITTER_NOINLINE void bd_write_pixel_far(uint32_t addr, uint32_t v,
      int ps)
{
   if (BD_IN_GPU(addr))
   {
      RISC_JIT_NOTE_WRITE(0, addr & 0xFFF, ps == 3 ? 1 : 2);
      bd_put_pixel(bd_gpu_ram + (addr & 0xFFF), v, ps);
   }
   else if (ps == 3)
      JaguarWriteByte(addr, (uint8_t)v, BLITTER);
   else
      JaguarWriteWord(addr, (uint16_t)v, BLITTER);
}

static BLITTER_ALWAYS_INLINE void bd_write_pixel(uint32_t addr, uint32_t v,
      int ps)
{
   if (addr < 0x200000)
      bd_put_pixel(jaguarMainRAM + addr, v, ps);
   else
      bd_write_pixel_far(addr, v, ps);
}

/* ---- addresses ---------------------------------------------------------- */

static BLITTER_ALWAYS_INLINE uint32_t bd_address(const struct BdChannel *c,
      uint32_t z)
{
   uint32_t bit = (c->ya + (uint32_t)(uint16_t)(c->x & c->maskx)) << c->ps;
   return (((c->base + (bit >> 6) * c->mul + z) & 0x1FFFFF) << 3)
        | ((bit >> 3) & 7);
}

static BLITTER_ALWAYS_INLINE void bd_step(struct BdChannel *c)
{
   uint32_t fx = (uint32_t)c->fx + c->dfx, fy = (uint32_t)c->fy + c->dfy;
   uint16_t y  = (uint16_t)(c->y + c->dy + (fy >> 16));
   c->fx = (uint16_t)fx;
   c->fy = (uint16_t)fy;
   c->x  = (uint16_t)(c->x + c->dx + (fx >> 16)) & c->andx;
   if (y != c->y)
   {
      c->y  = y;
      c->ya = addrgen_ya((uint16_t)(y & c->masky), c->width);
   }
}

static BLITTER_ALWAYS_INLINE bool bd_outside(const struct BdLine *l,
      const struct BdChannel *a1)
{
   return (a1->x & 0x8000) || (a1->y & 0x8000)
       || a1->x >= l->win_x || a1->y >= l->win_y;
}

/* ---- arithmetic --------------------------------------------------------- */

static BLITTER_ALWAYS_INLINE uint64_t bd_lfu(uint64_t s, uint64_t d, int f)
{
   if (f == 0x0C)
      return s;
   return ((f & 1) ? ~s & ~d : 0) | ((f & 2) ? ~s & d : 0)
        | ((f & 4) ? s & ~d : 0) | ((f & 8) ? s & d : 0);
}

static BLITTER_ALWAYS_INLINE uint32_t bd_lfu32(uint32_t s, uint32_t d, int f)
{
   if (f == 0x0C)
      return s;
   return ((f & 1) ? ~s & ~d : 0) | ((f & 2) ? ~s & d : 0)
        | ((f & 4) ? s & ~d : 0) | ((f & 8) ? s & d : 0);
}

/* The intensity byte, saturating; b is signed in effect. */
static BLITTER_ALWAYS_INLINE uint32_t bd_add_sat8(uint32_t a, uint32_t b,
      uint32_t carry)
{
   uint32_t q = (a & 0xFF) + (b & 0xFF) + carry;
   if (((b >> 7) ^ (q >> 8)) & 1)
      return (q & 0x100) ? 0xFF : 0;
   return q & 0xFF;
}

static BLITTER_ALWAYS_INLINE uint32_t bd_add_sat16(uint32_t a, uint32_t b,
      uint32_t carry)
{
   uint32_t q = a + b + carry;
   if (((b >> 15) ^ (q >> 16)) & 1)
      return (q & 0x10000) ? 0xFFFF : 0;
   return q & 0xFFFF;
}

/* The carry from the fraction is lost when SRCSHADE uses the same adder. */
static BLITTER_ALWAYS_INLINE uint32_t bd_gouraud(uint32_t pat, uint32_t inc,
      uint32_t carry, bool topben)
{
   if (topben)
      return bd_add_sat16(pat, inc, carry);
   return bd_add_sat8(pat, inc, carry)
        | (((pat & 0x0F00) + (inc & 0x0F00)) & 0x0F00)
        | (((pat & 0xF000) + (inc & 0xF000)) & 0xF000);
}

static BLITTER_ALWAYS_INLINE bool bd_zstop(uint32_t s, uint32_t d, int zmode)
{
   return s < d ? (zmode & 1) != 0 : s == d ? (zmode & 2) != 0
                                            : (zmode & 4) != 0;
}

/* ---- pixel mode --------------------------------------------------------- */

/* `plain`: only source, LFU or pattern, shading and the colour comparator.  Z
 * may step along unused: games set GOURZ for SRCSHADE to work at all. */
static BLITTER_ALWAYS_INLINE void bd_pixels(struct BdLine *line, const int ps,
      const bool plain, const bool copy)
{
   struct BdLine l = *line;      /* lets the compiler keep it in registers */
   uint32_t count  = l.icount ? l.icount : 1;
   uint32_t srcd   = (uint32_t)l.srcd1 & 0xFFFF;
   uint32_t dstd   = (uint32_t)l.dstd & 0xFFFF;
   uint32_t pat    = (uint32_t)l.patd & 0xFFFF;
   uint32_t z      = (uint32_t)l.srcz1 & 0xFFFF;
   uint32_t zfrac  = (uint32_t)l.srcz2 & 0xFFFF;
   uint32_t dstz   = (uint32_t)l.dstz & 0xFFFF;
   uint32_t shade  = (l.iinc >> 16) & 0xFF;
   const int lfu   = copy ? 0x0C : l.lfu;

   while (count--)
   {
      bool outside = l.clip && bd_outside(&l, l.clip == 1 ? &l.dst : &l.src);
      bool stop = false;
      uint32_t addr, data, key, write_z = 0;

      if (plain || l.srcen)
      {
         srcd = bd_read_pixel(bd_address(&l.src, 0), ps);
         bd_step(&l.src);
      }
      addr = bd_address(&l.dst, 0);
      if (!plain && l.dsten)
         dstd = bd_read_pixel(addr, ps);
      if (!plain && l.dstenz)
         dstz = bd_read_pixel(bd_address(&l.dst, l.dst.z), 4);
      if (l.dcompen)
      {
         uint32_t other = l.cmpdst ? dstd : srcd;
         key = other ^ pat;
         if (ps == 3)
            stop = !(key & 0xFF) || (!l.cmpdst && !(srcd & 0xFF));
         else
            stop = (!(key & 0xFF) || (!l.cmpdst && !(srcd & 0xFF)))
                && (!(key & 0xFF00) || (!l.cmpdst && !(srcd & 0xFF00)));
      }
      if (!plain)
      {
         write_z = z;
         if (ps == 4 && l.zmode && bd_zstop(z, dstz, l.zmode))
            stop = true;
      }
      if (l.gourz)
      {
         uint32_t f = zfrac + (l.zinc & 0xFFFF);
         zfrac = f & 0xFFFF;
         z = bd_add_sat16(z, l.zinc >> 16, f >> 16);
      }
      data = srcd;
      if (l.srcshade)
         data = (srcd & 0xFF00) | bd_add_sat8(srcd, shade, 0);
      if (!plain && l.gourd)
      {
         uint32_t f = data + (l.iinc & 0xFFFF), before = pat;
         pat  = bd_gouraud(pat, l.iinc >> 16, l.srcshade ? 0 : f >> 16, l.topben);
         data = l.patdsel ? before : bd_lfu32(data, dstd, lfu);
         srcd = f & 0xFFFF;
      }
      else
         data = l.patdsel ? pat : bd_lfu32(data, dstd, lfu);

      if (l.bkgwren)
         bd_write_pixel(addr, stop ? dstd : data, ps);
      else if (!stop && !outside)
         bd_write_pixel(addr, data, ps);
      if (!plain && l.dstwrz && !outside && (!stop || l.bkgwren))
         bd_write_pixel(bd_address(&l.dst, l.dst.z), stop ? dstz : write_z, 4);
      bd_step(&l.dst);
   }
   line->src = l.src;
   line->dst = l.dst;
   /* Only the low lane matters to the lines that follow. */
   line->srcd1 = srcd;
   line->dstd  = dstd;
   line->patd  = (l.patd & ~(uint64_t)0xFFFF) | pat;
   line->srcz1 = z;
   line->srcz2 = zfrac;
   line->dstz  = dstz;
}

/* ---- phrase mode -------------------------------------------------------- */

#define BD_7F 0x7F7F7F7F7F7F7F7FULL
#define BD_LO 0x00FF00FF00FF00FFULL

/* FF in every byte of v that is zero. */
static BLITTER_ALWAYS_INLINE uint64_t bd_zero_bytes(uint64_t v)
{
   uint64_t t = (v & BD_7F) + BD_7F;
   t = ~(t | v | BD_7F);
   return (t >> 7) * 0xFF;
}

/* Bytes from..to-1 of a phrase, the first being the most significant.  Ends
 * before the start as the hardware has it: through to the last byte. */
static BLITTER_ALWAYS_INLINE uint64_t bd_range(uint32_t from, uint32_t to)
{
   uint64_t m = ~(uint64_t)0 >> (from * 8);
   if (to == from)
      return 0;
   if (to > from && to < 8)
      m &= ~(~(uint64_t)0 >> (to * 8));
   return m;
}

static BLITTER_ALWAYS_INLINE void bd_phrases(struct BdLine *line,
      const bool plain)
{
   struct BdLine l = *line;
   const uint32_t ppp = 64u >> l.ps;
   bool last = false;

   if (l.srcenx)
   {
      l.srcd2 = l.srcd1;
      l.srcd1 = bd_read_phrase(bd_address(&l.src, 0) & 0xFFFFF8);
      bd_step(&l.src);
   }
   while (!last)
   {
      bool outside = l.clip && bd_outside(&l, l.clip == 1 ? &l.dst : &l.src);
      uint16_t before = l.icount;
      uint32_t part = l.dst.x & (ppp - 1), from, to = 8, addr;
      uint64_t srcd, data, mask, srcz = 0;
      int i;

      if (l.srcen)
      {
         l.srcd2 = l.srcd1;
         l.srcd1 = bd_read_phrase(bd_address(&l.src, 0) & 0xFFFFF8);
         bd_step(&l.src);
      }
      addr = bd_address(&l.dst, 0) & 0xFFFFF8;
      if (l.dsten || !l.bkgwren)
         l.dstd = bd_read_phrase(addr);
      if (!plain && l.dstenz)
         l.dstz = bd_read_phrase(bd_address(&l.dst, l.dst.z) & 0xFFFFF8);

      l.icount = (uint16_t)(before - (ppp - part));
      last = l.icount == 0 || ((l.icount & 0x8000) && !(before & 0x8000));

      /* Which bytes this write may touch. */
      from = (part << l.ps) >> 3;
      if (l.clip && !(((l.dst.x ^ l.win_x) & 0x7FFE) & ~(ppp - 1)))
      {
         uint32_t end = ((l.win_x & (ppp - 1)) << l.ps) >> 3;
         if (end)
            to = end;
      }
      if (last)
      {
         uint32_t end = ((l.icount & (ppp - 1)) << l.ps) >> 3;
         if (end && end < to)
            to = end;
      }
      mask = bd_range(from, to);

      srcd = l.srcshift ? (l.srcd2 << (64 - l.srcshift))
                        | (l.srcd1 >> l.srcshift) : l.srcd1;
      if (l.dcompen)
      {
         uint64_t m = bd_zero_bytes(l.patd ^ (l.cmpdst ? l.dstd : srcd));
         if (!l.cmpdst)
            m |= bd_zero_bytes(srcd);
         if (l.ps == 4)
            m &= ((m >> 8) & BD_LO) | ((m & BD_LO) << 8);
         mask &= ~m;
      }
      if (!plain)
      {
         int zs = l.srcshift & 0x30;
         srcz = zs ? (l.srcz2 << (64 - zs)) | (l.srcz1 >> zs) : l.srcz1;
         if (l.zmode && l.ps == 4)
            for (i = 0; i < 64; i += 16)
               if (bd_zstop((uint32_t)(srcz >> i) & 0xFFFF,
                        (uint32_t)(l.dstz >> i) & 0xFFFF, l.zmode))
                  mask &= ~((uint64_t)0xFFFF << i);
         if (l.gourz)
         {
            uint64_t zi = 0, zf = 0;
            for (i = 0; i < 64; i += 16)
            {
               uint32_t f = ((uint32_t)(l.srcz2 >> i) & 0xFFFF)
                          + (l.zinc & 0xFFFF);
               zf |= (uint64_t)(f & 0xFFFF) << i;
               zi |= (uint64_t)bd_add_sat16((uint32_t)(l.srcz1 >> i) & 0xFFFF,
                        l.zinc >> 16, f >> 16) << i;
            }
            l.srcz1 = zi;
            l.srcz2 = zf;
         }
      }
      if (l.srcshade)
      {
         uint32_t shade = (l.iinc >> 16) & 0xFF;
         uint64_t s = srcd & ~BD_LO;
         for (i = 0; i < 64; i += 16)
            s |= (uint64_t)bd_add_sat8((uint32_t)(srcd >> i), shade, 0) << i;
         srcd = s;
      }
      data = l.patdsel ? l.patd : bd_lfu(srcd, l.dstd, l.lfu);
      if (!plain && l.gourd)
      {
         uint64_t p = 0, fr = 0;
         for (i = 0; i < 64; i += 16)
         {
            uint32_t f = ((uint32_t)(srcd >> i) & 0xFFFF) + (l.iinc & 0xFFFF);
            fr |= (uint64_t)(f & 0xFFFF) << i;
            p  |= (uint64_t)bd_gouraud((uint32_t)(l.patd >> i) & 0xFFFF,
                     l.iinc >> 16, l.srcshade ? 0 : f >> 16, l.topben) << i;
         }
         l.patd  = p;
         l.srcd1 = fr;
      }

      if (!outside || l.bkgwren)
         bd_write_phrase(addr, (data & mask) | (l.dstd & ~mask));
      if (!plain && l.dstwrz && !outside)
         bd_write_phrase(bd_address(&l.dst, l.dst.z) & 0xFFFFF8,
               (srcz & mask) | (l.dstz & ~mask));
      bd_step(&l.dst);
   }
   *line = l;
}

static void bd_run(struct BdLine *l, bool phrase_mode)
{
   bool plain = !l->dstenz && !l->dstwrz && !l->gourd && !l->gourz
             && l->zmode == 0;
   bd_rom     = JaguarCartReadsPlain() ? jaguarMainROM : NULL;
   bd_gpu_ram = GPULocalRAM();
   if (phrase_mode)
   {
      if (plain)
         bd_phrases(l, true);
      else
         bd_phrases(l, false);
      return;
   }
   plain = !l->dstenz && !l->dstwrz && !l->gourd && l->zmode == 0
        && l->srcen && !l->dsten;
   if (l->ps == 3)
   {
      if (plain && l->lfu == 0x0C)
         bd_pixels(l, 3, true, true);
      else
         bd_pixels(l, 3, false, false);
   }
   else if (plain && l->lfu == 0x0C)
      bd_pixels(l, 4, true, true);
   else if (plain)
      bd_pixels(l, 4, true, false);
   else
      bd_pixels(l, 4, false, false);
}

#endif
