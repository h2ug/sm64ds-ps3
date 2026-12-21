/* spusim.c -- runs the SPUs' own program (spu_kernels.elf) on the laptop, on bottom-screen jobs taken from the game, and counts
   what a real SPU would take. debug/spusim.py builds it, hands it the program and reads its answer.
     spusim TABLE IMAGE SUB_RUN DMA_GET DMA_PUT PUT_START PUT_END PARTS OUT JOB...
     spusim ................................................... random FROM N     made-up screens, held against spusim_plain.c
   An SPU starts at most two instructions a cycle, in order, and nothing in it depends on chance: every result is ready after a
   fixed number of cycles, and a taken branch nobody announced costs eighteen more. So a count is close to the console's time.
   Not modelled: DMA is a guess (1,000 cycles and 1.6 bytes a cycle: five SPUs share the memory), and the local store is
   never busy. Whole numbers only: the sound mixer's instructions are not here (it stops at one it does not know). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64; typedef int32_t s32; typedef int16_t s16;

#define OPS X(a) X(ai) X(ah) X(ahi) X(sf) X(sfi) X(sfh) X(sfhi) X(addx) X(sfx) X(cg) X(bg) X(and) X(andc) X(andi) X(andhi) X(andbi) \
  X(or) X(orc) X(ori) X(orhi) X(orbi) X(orx) X(xor) X(xori) X(xorhi) X(xorbi) X(nor) X(nand) X(eqv) X(selb) X(shufb) X(il) X(ilh) X(ilhu) \
  X(ila) X(iohl) X(fsmbi) X(fsm) X(fsmh) X(fsmb) X(gb) X(gbh) X(gbb) X(xsbh) X(xshw) X(xswd) X(clz) X(cntb) X(sumb) X(avgb) X(absdb) \
  X(ceq) X(ceqi) X(ceqh) X(ceqhi) X(ceqb) X(ceqbi) X(cgt) X(cgti) X(cgth) X(cgthi) X(cgtb) X(cgtbi) X(clgt) X(clgti) X(clgth) X(clgthi) \
  X(clgtb) X(clgtbi) X(mpy) X(mpyi) X(mpyu) X(mpyui) X(mpyh) X(mpya) X(mpyhh) X(mpyhhu) X(mpys) X(shl) X(shli) X(shlh) X(shlhi) X(rot) X(roti) \
  X(roth) X(rothi) X(rotm) X(rotmi) X(rothm) X(rothmi) X(rotma) X(rotmai) X(rotmah) X(rotmahi) X(rotqby) X(rotqbyi) X(rotqbybi) X(rotqbi) \
  X(rotqbii) X(shlqby) X(shlqbyi) X(shlqbybi) X(shlqbi) X(shlqbii) X(rotqmby) X(rotqmbyi) X(rotqmbybi) X(rotqmbi) X(rotqmbii) \
  X(cbd) X(cbx) X(chd) X(chx) X(cwd) X(cwx) X(cdd) X(cdx) X(lqd) X(lqx) X(lqr) X(lqa) X(stqd) X(stqx) X(stqr) X(stqa) \
  X(br) X(bra) X(brsl) X(brasl) X(brz) X(brnz) X(brhz) X(brhnz) X(bi) X(bisl) X(biz) X(binz) X(bihz) X(bihnz) \
  X(hbr) X(hbrr) X(hbra) X(hbrp) X(nop) X(lnop) X(sync) X(dsync) X(stop) X(heq) X(heqi) X(other)
enum {
#define X(n) OP_##n,
  OPS
#undef X
  OP_N };
static const char *const names[] = {
#define X(n) #n,
  OPS
#undef X
};
typedef struct { u8 op, pipe, lat, nsrc, dst /* 255: none */, src[4]; s16 rt, ra, rb, rc; s32 imm, imm2; char name[12]; } Ins;
static Ins prog[65536];             /* by address / 4 */
typedef struct { u32 w[4]; } Reg;    /* w[0]: the preferred slot */
#define LS 0x40000u
static u8 ls[LS];
static Reg r[128];
static u64 ready[128];
static u64 at_pc[65536];
static u8 *H;                        /* the console's memory from address 0: the module's lies in it backwards */
#define MEM_END 0x100000000ull
#define JOB_EA 0x1000ull             /* over the module's top end, where it has nothing */
static u64 n_ins, n_dual, n_miss, n_dma, n_dma_bytes, t_dma; static u32 sp_low;
static struct { int on; u32 a, n; u64 ea, ready; u8 copy[16384]; } later;   /* a put on its way */
static void put_ends(void)
{
    if (!later.on) return;
    if (memcmp(ls + later.a, later.copy, later.n)) { fprintf(stderr, "a buffer was written while it was being sent (%x, %u bytes)\n", later.a, later.n); exit(3); }
    memcpy(H + later.ea, later.copy, later.n); later.on = 0;
}
static void bytes(const Reg *x, u8 *b) { for (int i = 0; i < 16; ++i) b[i] = x->w[i >> 2] >> (24 - 8 * (i & 3)); }
static Reg from(const u8 *b) { Reg x; for (int i = 0; i < 4; ++i) x.w[i] = (u32)b[i * 4] << 24 | b[i * 4 + 1] << 16 | b[i * 4 + 2] << 8 | b[i * 4 + 3]; return x; }
static Reg load(u32 a) { return from(ls + (a & (LS - 16))); }
static void store(u32 a, const Reg *x) { bytes(x, ls + (a & (LS - 16))); }
static Reg control(u32 a, int n) { u8 b[16]; for (int i = 0; i < 16; ++i) b[i] = 16 + i; a &= 16 - n; for (int i = 0; i < n; ++i) b[a + i] = (n == 1 ? 3 : n == 2 ? 2 : 0) + i; return from(b); }
static Reg qshl(Reg x, u32 n) { u8 a[16], b[16]; bytes(&x, a); for (u32 i = 0; i < 16; ++i) b[i] = i + n < 16 ? a[i + n] : 0; return from(b); }
static Reg qshr(Reg x, u32 n) { u8 a[16], b[16]; bytes(&x, a); for (u32 i = 0; i < 16; ++i) b[i] = i >= n ? a[i - n] : 0; return from(b); }
static Reg qrol(Reg x, u32 n) { u8 a[16], b[16]; bytes(&x, a); for (u32 i = 0; i < 16; ++i) b[i] = a[(i + n) & 15]; return from(b); }
static Reg qbl(Reg x, u32 n, int round) { Reg y; if (!n) return x; for (int i = 0; i < 4; ++i) y.w[i] = x.w[i] << n | (i < 3 ? x.w[i + 1] >> (32 - n) : round ? x.w[0] >> (32 - n) : 0); return y; }
static Reg qbr(Reg x, u32 n) { Reg y; if (!n) return x; for (int i = 0; i < 4; ++i) y.w[i] = x.w[i] >> n | (i ? x.w[i - 1] << (32 - n) : 0); return y; }
#define EACH for (int i = 0; i < 4; ++i)
#define HI(x) ((x) >> 16)
#define LO(x) ((x) & 0xFFFFu)
#define HALF(e) do { EACH { u32 p = A.w[i], q = B.w[i], x, y, z; x = HI(p); y = HI(q); z = (u32)(e) & 0xFFFFu; T.w[i] = z << 16; x = LO(p); y = LO(q); z = (u32)(e) & 0xFFFFu; T.w[i] |= z; } } while (0)
#define BYTE(e) do { u8 p_[16], q_[16], z_[16]; bytes(&A, p_); bytes(&B, q_); for (int k = 0; k < 16; ++k) { u32 x = p_[k], y = q_[k]; z_[k] = (u8)(e); } T = from(z_); } while (0)

typedef struct { u32 entry, end, get, put, start, wait; } Sym;
static void run(const Sym *at)
{
    const u32 end = at->end, get = at->get, put = at->put; u32 pc = at->entry;
    u64 t = 0, next = 1; u32 prev = 1; int prev_first = 0;
    u32 h_br = 1, h_to = 0; u64 h_t = 0;
    for (;;) {
        if (pc == end) { if (later.on) { fprintf(stderr, "ended with a put on its way\n"); exit(3); } break; }
        if (pc == at->start) {                  /* a transfer that goes on by itself */
            const u32 a = r[3].w[0], n = r[5].w[0]; const u64 ea = (u64)r[4].w[0] << 32 | r[4].w[1];
            if (later.on || (a & 15) || (ea & 15) || (n & 15) || n > 16384 || a + n > LS) { fprintf(stderr, "dma_put_start(%x, %llx, %u)\n", a, (unsigned long long)ea, n); exit(3); }
            later.on = 1; later.a = a; later.n = n; later.ea = ea; later.ready = next + 1000 + (u64)(n / 1.6); memcpy(later.copy, ls + a, n);
            next += 12; at_pc[pc >> 2] += 12; ++n_dma; n_dma_bytes += n; pc = r[0].w[0] & (LS - 4); prev_first = 0; continue;
        }
        if (pc == at->wait) {
            u64 c = 12; if (later.on && later.ready > next + c) c = later.ready - next;
            put_ends(); next += c; t_dma += c; at_pc[pc >> 2] += c; pc = r[0].w[0] & (LS - 4); prev_first = 0; continue;
        }
        if (pc == get || pc == put) {           /* the transfer done here */
            const u32 a = r[3].w[0], n = r[5].w[0]; const u64 ea = (u64)r[4].w[0] << 32 | r[4].w[1];
            if (((a ^ (u32)ea) & 15) && n) { fprintf(stderr, "DMA: ls %x and ea %llx disagree in their low bits\n", a, (unsigned long long)ea); exit(3); }
            if (a + n > LS || ea + n > MEM_END) { fprintf(stderr, "DMA: ls %x, ea %llx, %u bytes\n", a, (unsigned long long)ea, n); exit(3); }
            if (later.on && pc == get && a < later.a + later.n && later.a < a + n) { fprintf(stderr, "a DMA over a buffer on its way\n"); exit(3); }
            if (pc == get) memcpy(ls + a, H + ea, n); else memcpy(H + ea, ls + a, n);
            const u64 c = 1000 + (u64)(n / 1.6); next += c; t_dma += c; ++n_dma; n_dma_bytes += n; at_pc[pc >> 2] += c;
            pc = r[0].w[0] & (LS - 4); prev_first = 0; continue;
        }
        const Ins *I = &prog[pc >> 2];
        if (!I->name[0]) { fprintf(stderr, "no instruction at %x\n", pc); exit(3); }
        u64 need = 0;
        for (int k = 0; k < I->nsrc; ++k) if (ready[I->src[k]] > need) need = ready[I->src[k]];
        u64 now;
        if (prev_first && prev + 4 == pc && (pc & 4) && I->pipe && need <= t) { now = t; ++n_dual; prev_first = 0; }
        else { now = need > next ? need : next; prev_first = !(pc & 4) && !I->pipe; }
        at_pc[pc >> 2] += now - t; t = now; next = now + 1; ++n_ins; prev = pc;

        Reg T = {{0, 0, 0, 0}}; const Reg A = I->ra >= 0 ? r[I->ra] : T, B = I->rb >= 0 ? r[I->rb] : T, C = I->rc >= 0 ? r[I->rc] : T, O = I->rt >= 0 ? r[I->rt] : T;
        const s32 m = I->imm; const u32 um = (u32)m; u32 to = pc + 4; int branch = 0, taken = 0;
        switch (I->op) {
        case OP_a: EACH T.w[i] = A.w[i] + B.w[i]; break;
        case OP_ai: EACH T.w[i] = A.w[i] + um; break;
        case OP_ah: HALF(x + y); break;
        case OP_ahi: HALF(((void)y, x + um)); break;
        case OP_sf: EACH T.w[i] = B.w[i] - A.w[i]; break;
        case OP_sfi: EACH T.w[i] = um - A.w[i]; break;
        case OP_sfh: HALF(y - x); break;
        case OP_sfhi: HALF(((void)y, um - x)); break;
        case OP_addx: EACH T.w[i] = A.w[i] + B.w[i] + (O.w[i] & 1); break;
        case OP_sfx: EACH T.w[i] = B.w[i] + ~A.w[i] + (O.w[i] & 1); break;
        case OP_cg: EACH T.w[i] = ((u64)A.w[i] + B.w[i]) >> 32; break;
        case OP_bg: EACH T.w[i] = B.w[i] >= A.w[i]; break;
        case OP_and: EACH T.w[i] = A.w[i] & B.w[i]; break;
        case OP_andc: EACH T.w[i] = A.w[i] & ~B.w[i]; break;
        case OP_andi: EACH T.w[i] = A.w[i] & um; break;
        case OP_andhi: HALF(((void)y, x & um)); break;
        case OP_andbi: BYTE(((void)y, x & um)); break;
        case OP_or: EACH T.w[i] = A.w[i] | B.w[i]; break;
        case OP_orc: EACH T.w[i] = A.w[i] | ~B.w[i]; break;
        case OP_ori: EACH T.w[i] = A.w[i] | um; break;
        case OP_orhi: HALF(((void)y, x | um)); break;
        case OP_orbi: BYTE(((void)y, x | um)); break;
        case OP_orx: T.w[0] = A.w[0] | A.w[1] | A.w[2] | A.w[3]; break;
        case OP_xor: EACH T.w[i] = A.w[i] ^ B.w[i]; break;
        case OP_xori: EACH T.w[i] = A.w[i] ^ um; break;
        case OP_xorhi: HALF(((void)y, x ^ um)); break;
        case OP_xorbi: BYTE(((void)y, x ^ um)); break;
        case OP_nor: EACH T.w[i] = ~(A.w[i] | B.w[i]); break;
        case OP_nand: EACH T.w[i] = ~(A.w[i] & B.w[i]); break;
        case OP_eqv: EACH T.w[i] = ~(A.w[i] ^ B.w[i]); break;
        case OP_selb: EACH T.w[i] = (A.w[i] & ~C.w[i]) | (B.w[i] & C.w[i]); break;
        case OP_shufb: { u8 p[32], c[16], z[16]; bytes(&A, p); bytes(&B, p + 16); bytes(&C, c);
            for (int k = 0; k < 16; ++k) z[k] = (c[k] & 0xC0) == 0x80 ? 0 : (c[k] & 0xE0) == 0xC0 ? 0xFF : (c[k] & 0xE0) == 0xE0 ? 0x80 : p[c[k] & 31];
            T = from(z); break; }
        case OP_il: EACH T.w[i] = um; break;
        case OP_ilh: EACH T.w[i] = LO(um) << 16 | LO(um); break;
        case OP_ilhu: EACH T.w[i] = um << 16; break;
        case OP_ila: EACH T.w[i] = um & 0x3FFFF; break;
        case OP_iohl: EACH T.w[i] = O.w[i] | LO(um); break;
        case OP_fsmbi: { u8 z[16]; for (int k = 0; k < 16; ++k) z[k] = (um >> (15 - k)) & 1 ? 255 : 0; T = from(z); break; }
        case OP_fsm: EACH T.w[i] = (A.w[0] >> (3 - i)) & 1 ? ~0u : 0; break;
        case OP_fsmh: EACH T.w[i] = ((A.w[0] >> (7 - 2 * i)) & 1 ? 0xFFFF0000u : 0) | ((A.w[0] >> (6 - 2 * i)) & 1 ? 0xFFFFu : 0); break;
        case OP_fsmb: { u8 z[16]; for (int k = 0; k < 16; ++k) z[k] = (A.w[0] >> (15 - k)) & 1 ? 255 : 0; T = from(z); break; }
        case OP_gb: EACH T.w[0] |= (A.w[i] & 1) << (3 - i); break;
        case OP_gbh: EACH T.w[0] |= (HI(A.w[i]) & 1) << (7 - 2 * i) | (A.w[i] & 1) << (6 - 2 * i); break;
        case OP_gbb: { u8 z[16]; bytes(&A, z); for (int k = 0; k < 16; ++k) T.w[0] |= (z[k] & 1u) << (15 - k); break; }
        case OP_xsbh: EACH T.w[i] = LO((u32)(s32)(int8_t)HI(A.w[i])) << 16 | LO((u32)(s32)(int8_t)A.w[i]); break;
        case OP_xshw: EACH T.w[i] = (u32)(s32)(s16)A.w[i]; break;
        case OP_xswd: T.w[1] = A.w[1]; T.w[0] = (u32)((s32)A.w[1] >> 31); T.w[3] = A.w[3]; T.w[2] = (u32)((s32)A.w[3] >> 31); break;
        case OP_clz: EACH T.w[i] = A.w[i] ? (u32)__builtin_clz(A.w[i]) : 32; break;
        case OP_cntb: BYTE(((void)y, __builtin_popcount(x))); break;
        case OP_sumb: { u8 p[16], q[16]; bytes(&A, p); bytes(&B, q); EACH { u32 x = 0, y = 0; for (int k = 0; k < 4; ++k) { x += p[i * 4 + k]; y += q[i * 4 + k]; } T.w[i] = y << 16 | x; } break; }
        case OP_avgb: BYTE((x + y + 1) >> 1); break;
        case OP_absdb: BYTE(x > y ? x - y : y - x); break;
        case OP_ceq: EACH T.w[i] = A.w[i] == B.w[i] ? ~0u : 0; break;
        case OP_ceqi: EACH T.w[i] = A.w[i] == um ? ~0u : 0; break;
        case OP_ceqh: HALF(x == y ? 0xFFFF : 0); break;
        case OP_ceqhi: HALF(((void)y, x == LO(um) ? 0xFFFF : 0)); break;
        case OP_ceqb: BYTE(x == y ? 255 : 0); break;
        case OP_ceqbi: BYTE(((void)y, x == (um & 255) ? 255 : 0)); break;
        case OP_cgt: EACH T.w[i] = (s32)A.w[i] > (s32)B.w[i] ? ~0u : 0; break;
        case OP_cgti: EACH T.w[i] = (s32)A.w[i] > m ? ~0u : 0; break;
        case OP_cgth: HALF((s16)x > (s16)y ? 0xFFFF : 0); break;
        case OP_cgthi: HALF(((void)y, (s16)x > m ? 0xFFFF : 0)); break;
        case OP_cgtb: BYTE((int8_t)x > (int8_t)y ? 255 : 0); break;
        case OP_cgtbi: BYTE(((void)y, (int8_t)x > (int8_t)um ? 255 : 0)); break;
        case OP_clgt: EACH T.w[i] = A.w[i] > B.w[i] ? ~0u : 0; break;
        case OP_clgti: EACH T.w[i] = A.w[i] > um ? ~0u : 0; break;
        case OP_clgth: HALF(x > y ? 0xFFFF : 0); break;
        case OP_clgthi: HALF(((void)y, x > LO(um) ? 0xFFFF : 0)); break;
        case OP_clgtb: BYTE(x > y ? 255 : 0); break;
        case OP_clgtbi: BYTE(((void)y, x > (um & 255) ? 255 : 0)); break;
        case OP_mpy: EACH T.w[i] = (u32)((s32)(s16)A.w[i] * (s16)B.w[i]); break;
        case OP_mpyi: EACH T.w[i] = (u32)((s32)(s16)A.w[i] * m); break;
        case OP_mpyu: EACH T.w[i] = LO(A.w[i]) * LO(B.w[i]); break;
        case OP_mpyui: EACH T.w[i] = LO(A.w[i]) * LO(um); break;
        case OP_mpyh: EACH T.w[i] = (HI(A.w[i]) * LO(B.w[i])) << 16; break;
        case OP_mpya: EACH T.w[i] = (u32)((s32)(s16)A.w[i] * (s16)B.w[i]) + C.w[i]; break;
        case OP_mpyhh: EACH T.w[i] = (u32)((s32)(s16)HI(A.w[i]) * (s16)HI(B.w[i])); break;
        case OP_mpyhhu: EACH T.w[i] = HI(A.w[i]) * HI(B.w[i]); break;
        case OP_mpys: EACH T.w[i] = (u32)(((s32)(s16)A.w[i] * (s16)B.w[i]) >> 16); break;
#define SHL(n) ((n) < 32 ? A.w[i] << (n) : 0)
#define SHR(n) ((n) < 32 ? A.w[i] >> (n) : 0)
#define SAR(n) ((u32)((s32)A.w[i] >> ((n) < 32 ? (n) : 31)))
        case OP_shl: EACH { u32 n = B.w[i] & 63; T.w[i] = SHL(n); } break;
        case OP_shli: EACH { u32 n = um & 63; T.w[i] = SHL(n); } break;
        case OP_shlh: HALF((y & 31) < 16 ? x << (y & 31) : 0); break;
        case OP_shlhi: HALF(((void)y, (um & 31) < 16 ? x << (um & 31) : 0)); break;
        case OP_rot: EACH { u32 n = B.w[i] & 31; T.w[i] = n ? A.w[i] << n | A.w[i] >> (32 - n) : A.w[i]; } break;
        case OP_roti: EACH { u32 n = um & 31; T.w[i] = n ? A.w[i] << n | A.w[i] >> (32 - n) : A.w[i]; } break;
        case OP_roth: HALF(x << (y & 15) | x >> ((16 - (y & 15)) & 31)); break;
        case OP_rothi: HALF(((void)y, x << (um & 15) | x >> ((16 - (um & 15)) & 31))); break;
        case OP_rotm: EACH { u32 n = (0 - B.w[i]) & 63; T.w[i] = SHR(n); } break;
        case OP_rotmi: EACH { u32 n = (0 - um) & 63; T.w[i] = SHR(n); } break;
        case OP_rotma: EACH { u32 n = (0 - B.w[i]) & 63; T.w[i] = SAR(n); } break;
        case OP_rotmai: EACH { u32 n = (0 - um) & 63; T.w[i] = SAR(n); } break;
        case OP_rothm: HALF(((0 - y) & 31) < 16 ? x >> ((0 - y) & 31) : 0); break;
        case OP_rothmi: HALF(((void)y, ((0 - um) & 31) < 16 ? x >> ((0 - um) & 31) : 0)); break;
        case OP_rotmah: HALF((s32)(s16)x >> (((0 - y) & 31) < 16 ? (0 - y) & 31 : 15)); break;
        case OP_rotmahi: HALF(((void)y, (s32)(s16)x >> (((0 - um) & 31) < 16 ? (0 - um) & 31 : 15))); break;
        case OP_rotqby: T = qrol(A, B.w[0] & 15); break;
        case OP_rotqbyi: T = qrol(A, um & 15); break;
        case OP_rotqbybi: T = qrol(A, (B.w[0] >> 3) & 15); break;
        case OP_rotqbi: T = qbl(A, B.w[0] & 7, 1); break;
        case OP_rotqbii: T = qbl(A, um & 7, 1); break;
        case OP_shlqby: T = qshl(A, B.w[0] & 31); break;
        case OP_shlqbyi: T = qshl(A, um & 31); break;
        case OP_shlqbybi: T = qshl(A, (B.w[0] >> 3) & 31); break;
        case OP_shlqbi: T = qbl(A, B.w[0] & 7, 0); break;
        case OP_shlqbii: T = qbl(A, um & 7, 0); break;
        case OP_rotqmby: T = qshr(A, (0 - B.w[0]) & 31); break;
        case OP_rotqmbyi: T = qshr(A, (0 - um) & 31); break;
        case OP_rotqmbybi: T = qshr(A, (0 - (B.w[0] >> 3)) & 31); break;
        case OP_rotqmbi: T = qbr(A, (0 - B.w[0]) & 7); break;
        case OP_rotqmbii: T = qbr(A, (0 - um) & 7); break;
        case OP_cbd: T = control(A.w[0] + um, 1); break;
        case OP_cbx: T = control(A.w[0] + B.w[0], 1); break;
        case OP_chd: T = control(A.w[0] + um, 2); break;
        case OP_chx: T = control(A.w[0] + B.w[0], 2); break;
        case OP_cwd: T = control(A.w[0] + um, 4); break;
        case OP_cwx: T = control(A.w[0] + B.w[0], 4); break;
        case OP_cdd: T = control(A.w[0] + um, 8); break;
        case OP_cdx: T = control(A.w[0] + B.w[0], 8); break;
        case OP_lqd: T = load(A.w[0] + um); break;
        case OP_lqx: T = load(A.w[0] + B.w[0]); break;
        case OP_lqr: case OP_lqa: T = load(um); break;
        case OP_stqd: store(A.w[0] + um, &O); break;
        case OP_stqx: store(A.w[0] + B.w[0], &O); break;
        case OP_stqr: case OP_stqa: store(um, &O); break;
        case OP_br: case OP_bra: branch = taken = 1; to = um; break;
        case OP_brsl: case OP_brasl: branch = taken = 1; to = um; T.w[0] = pc + 4; break;
        case OP_brz: branch = 1; taken = O.w[0] == 0; to = um; break;
        case OP_brnz: branch = 1; taken = O.w[0] != 0; to = um; break;
        case OP_brhz: branch = 1; taken = LO(O.w[0]) == 0; to = um; break;
        case OP_brhnz: branch = 1; taken = LO(O.w[0]) != 0; to = um; break;
        case OP_bi: branch = taken = 1; to = A.w[0] & (LS - 4); break;
        case OP_bisl: branch = taken = 1; to = A.w[0] & (LS - 4); T.w[0] = pc + 4; break;
        case OP_biz: branch = 1; taken = O.w[0] == 0; to = A.w[0] & (LS - 4); break;
        case OP_binz: branch = 1; taken = O.w[0] != 0; to = A.w[0] & (LS - 4); break;
        case OP_bihz: branch = 1; taken = LO(O.w[0]) == 0; to = A.w[0] & (LS - 4); break;
        case OP_bihnz: branch = 1; taken = LO(O.w[0]) != 0; to = A.w[0] & (LS - 4); break;
        case OP_hbr: h_br = um; h_to = A.w[0] & (LS - 4); h_t = now; break;
        case OP_hbrr: case OP_hbra: h_br = um; h_to = (u32)I->imm2; h_t = now; break;
        case OP_hbrp: case OP_nop: case OP_lnop: case OP_sync: case OP_dsync: break;
        case OP_heq: if (A.w[0] == B.w[0]) { fprintf(stderr, "halt at %x\n", pc); exit(3); } break;
        case OP_heqi: if (A.w[0] == um) { fprintf(stderr, "halt at %x\n", pc); exit(3); } break;
        default: fprintf(stderr, "%x: %s is not known here\n", pc, I->name); exit(3);
        }
        if (I->dst != 255) { r[I->dst] = T; ready[I->dst] = now + I->lat; if (I->dst == 1 && T.w[0] < sp_low) sp_low = T.w[0]; }
        if (branch) {
            const int hinted = h_br == pc; u64 go = now + 1;
            if (taken ? !(hinted && h_to == to) : hinted) { go = now + 19; ++n_miss; }
            else if (taken && h_t + 16 > go) go = h_t + 16;
            at_pc[pc >> 2] += go - next; t += go - next; next = go;   /* the wait is the branch's */
            if (taken) prev_first = 0;
        }
        pc = taken ? to : pc + 4;
    }
}

/* ---- made-up screens ------------------------------------------------------------------------------------------ */
#include "job.h"
#include "kernel.h"
void plain_run(uint64_t job_ea, uint32_t part, uint32_t parts);
void dma_get(void *l, uint64_t e, uint32_t n) { memcpy(l, (void *)e, n); }
void dma_put(const void *l, uint64_t e, uint32_t n) { memcpy((void *)e, l, n); }

static u64 seed;
static u32 R(void) { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return seed >> 16; }
static u32 rnd(u32 n) { return R() % n; }
static void m8(u32 a, u32 v) { H[MEM_END - 1 - a] = v; }
static void m16(u32 a, u32 v) { m8(a, v); m8(a + 1, v >> 8); }
static void m32(u32 a, u32 v) { m16(a, v); m16(a + 2, v >> 16); }
static void fill(u32 a, u32 n, u32 zeros) { for (u32 i = 0; i < n; i += 4) { u32 v = rnd(100) < zeros ? 0 : R() ^ R() << 16; if (!rnd(3)) v &= R() << 8; m32(a + i, v); } }
/* the words of job number t, and the memory it reads. Every value the main processor could hand over, and many it never does. */
static void random_job(u32 t, u32 *w)
{
    enum { OAM = 0x06FFF000u, OVRAM = 0x06600000u, EXT = 0x06880000u };
    seed = 0x9E3779B97F4A7C15ull * (t + 1);
    memset(w, 0, 4 * SJ_WORDS);
    const u32 z = rnd(4) * 30;
    fill(0x06200000, 0x20000, z); fill(OVRAM, 0x40000, z); fill(EXT, 0x8000 + 0x2000, 0); fill(0x05000600, 512, 0);
    w[SJ_OBJ_OAM] = OAM + 4 * rnd(4);
    for (u32 i = 0; i < 128; ++i) {
        u32 a0 = R() & 0xFFFF, a1 = R() & 0xFFFF, a2 = R() & 0xFFFF;
        if (rnd(3)) a0 &= ~0x100u;
        if (rnd(3)) a0 &= ~0xC00u;
        if (rnd(3)) a0 &= ~0x200u;
        if (!rnd(5)) a0 = (a0 & ~0x100u) | 0x200;
        m16(w[SJ_OBJ_OAM] + i * 8, a0); m16(w[SJ_OBJ_OAM] + i * 8 + 2, a1); m16(w[SJ_OBJ_OAM] + i * 8 + 4, a2); m16(w[SJ_OBJ_OAM] + i * 8 + 6, rnd(2) ? 256 : R());
    }
    w[SJ_FB] = 0x02000000 + (rnd(8) ? 0 : 4 * rnd(4));
    w[SJ_PAL] = 0x02100000 + 4 * rnd(4); for (u32 i = 0; i < 256; ++i) m32(w[SJ_PAL] + i * 4, 0xFF000000u | R());
    w[SJ_WIN_RX1] = 0x02200000 + rnd(16); w[SJ_WIN_RX2] = 0x02200200 + rnd(16); w[SJ_WIN_RS] = 0x02200400 + rnd(16); fill(0x02200000, 0x600, 30);
    w[SJ_BACKDROP] = 0xFF000000u | R();
    for (int i = 0; i < 4; ++i) {
        u32 *g = w + SJ_BG + i * SJ_BG_WORDS; const u32 k = rnd(6), e = 128u << rnd(4), flat = rnd(3);
        g[BGW_KIND] = k; g[BGW_PRIO] = rnd(4); g[BGW_SCREEN] = 0x06200000 + rnd(32) * 0x800; g[BGW_CHARS] = 0x06200000 + rnd(16) * 0x4000;
        g[BGW_BPP8] = k == 3 || (k == 2 && rnd(8)) ? 1 : rnd(2);
        if (k == 1) { g[BGW_MAP_W] = rnd(2) ? 32 : 64; g[BGW_MAP_H] = rnd(2) ? 32 : 64; }
        else if (k >= 4) { const u32 s = rnd(4); g[BGW_MAP_W] = s == 0 ? 128 : s == 1 ? 256 : 512; g[BGW_MAP_H] = s == 0 ? 128 : s == 3 ? 512 : 256; g[BGW_SCREEN] = 0x06200000 + rnd(32) * 0x4000; }
        else g[BGW_MAP_W] = g[BGW_MAP_H] = e;
        g[BGW_WRAP] = rnd(2); g[BGW_HOFS] = rnd(512); g[BGW_VOFS] = rnd(512);
        g[BGW_PA] = flat ? 256 : (u32)(s32)(s16)R(); g[BGW_PB] = flat == 1 ? 0 : (u32)(s32)(s16)R(); g[BGW_PC] = flat ? 0 : (u32)(s32)(s16)R(); g[BGW_PD] = flat == 1 ? 256 : (u32)(s32)(s16)R();
        if (k > 1 && !rnd(3)) { const u32 near = 7 + rnd(3); g[BGW_PA] = (u32)((s32)g[BGW_PA] >> near); g[BGW_PB] = (u32)((s32)g[BGW_PB] >> near); g[BGW_PC] = (u32)((s32)g[BGW_PC] >> near); g[BGW_PD] = (u32)((s32)g[BGW_PD] >> near); }
        g[BGW_REFX] = (u32)((s32)(R() << 4) >> rnd(12) >> 4); g[BGW_REFY] = (u32)((s32)(R() << 4) >> rnd(12) >> 4);
        g[BGW_EXT] = k && k < 4 && g[BGW_BPP8] && !rnd(3) ? EXT + rnd(4) * 0x2000 : 0;
    }
    int n = 0;
    for (u32 p = 0; p < 4; ++p) for (int k = 0; k < 4; ++k) { const u32 *g = w + SJ_BG + k * SJ_BG_WORDS; if (g[BGW_KIND] && g[BGW_PRIO] == p) { w[SJ_FLAT + n] = k; w[SJ_FPRIO + n] = p; ++n; } }
    w[SJ_NFLAT] = n; w[SJ_BR_MODE] = rnd(4); w[SJ_BR_FACTOR] = rnd(2) ? 0 : rnd(17);
    w[SJ_BL_OFF] = !rnd(3); w[SJ_BL_MODE] = rnd(4); w[SJ_BL_FIRST] = rnd(64); w[SJ_BL_SECOND] = rnd(64); w[SJ_BL_EVA] = rnd(17); w[SJ_BL_EVB] = rnd(17); w[SJ_BL_EVY] = rnd(17);
    w[SJ_BL_FINE] = rnd(3); w[SJ_BL_E256] = rnd(4097);
    w[SJ_WIN_ANY] = !rnd(3); w[SJ_WIN_OBJ_ON] = rnd(2); w[SJ_WIN_OBJ_IN] = rnd(64); w[SJ_WIN_OUT] = rnd(64); w[SJ_WIN_ROWS_ON] = !rnd(4);
    for (int i = 0; i < 2; ++i) { w[SJ_WIN_X1 + i] = rnd(257); w[SJ_WIN_X2 + i] = rnd(257); w[SJ_WIN_Y1 + i] = rnd(193); w[SJ_WIN_Y2 + i] = rnd(193); w[SJ_WIN_ON + i] = rnd(2); w[SJ_WIN_IN + i] = rnd(64); }
    w[SJ_SIMPLE] = !w[SJ_WIN_ANY] && (w[SJ_BL_OFF] || !w[SJ_BL_MODE]);
    w[SJ_OBJ_DISPCNT] = R() ^ R() << 16; if (rnd(5)) w[SJ_OBJ_DISPCNT] |= 1u << 12;
    w[SJ_OBJ_VRAM] = OVRAM; w[SJ_OBJ_PLTT] = 0x05000600; w[SJ_OBJ_EXT] = w[SJ_OBJ_DISPCNT] >> 31 ? EXT + 0x8000 : 0;
    const u32 many = rnd(3);   /* sprites: a crowd, some, or one or two */
    for (int k = 0; k < 4; ++k) w[SJ_OBJ_SKIP + k] = many == 0 ? R() & (R() | R() << 16) : many == 1 ? ~(R() & R() & R() & (R() | R() << 16)) : ~(1u << rnd(32) | 1u << rnd(32));
}
static void job_out(const u32 *w, u32 n)       /* the job where the simulated SPU finds it, in the console's byte order */
{
    memset(H + JOB_EA, 0, 4096);
    for (int k = 0; k < 8; ++k) H[JOB_EA + k] = MEM_END >> (56 - 8 * k);
    for (u32 i = 0; i < n; ++i) for (int k = 0; k < 4; ++k) H[JOB_EA + 16 + i * 4 + k] = w[i] >> (24 - 8 * k);
}

static u32 rd32(FILE *f) { u32 v = 0; if (fread(&v, 4, 1, f) != 1) { fprintf(stderr, "short file\n"); exit(2); } return v; }
static u8 image[LS]; static Sym sym;
static u64 one_spu(int part, int parts)
{
    memcpy(ls, image, LS); memset(r, 0, sizeof r); memset(ready, 0, sizeof ready);
    r[1].w[0] = LS - 64; r[0].w[0] = sym.end; r[3].w[0] = JOB_EA >> 32; r[3].w[1] = (u32)JOB_EA; r[4].w[0] = part; r[5].w[0] = parts;
    u64 before = 0, after = 0; for (int k = 0; k < 65536; ++k) before += at_pc[k];
    run(&sym);
    for (int k = 0; k < 65536; ++k) after += at_pc[k];
    return after - before;
}
int main(int c, char **v)
{
    if (c < 11) return 2;
    FILE *f = fopen(v[1], "r"); char line[256];
    while (f && fgets(line, sizeof line, f)) {
        Ins I; unsigned pc; int pipe, lat, ns, d, s[4], rt, ra, rb, rc; long im, im2; memset(&I, 0, sizeof I);
        if (sscanf(line, "%x %11s %d %d %d %d %d %d %d %d %d %d %d %d %ld %ld", &pc, I.name, &pipe, &lat, &d, &ns, &s[0], &s[1], &s[2], &s[3], &rt, &ra, &rb, &rc, &im, &im2) != 16) { fprintf(stderr, "table: %s", line); return 2; }
        I.pipe = pipe; I.lat = lat; I.dst = d; I.nsrc = ns; for (int k = 0; k < 4; ++k) I.src[k] = s[k];
        I.rt = rt; I.ra = ra; I.rb = rb; I.rc = rc; I.imm = (s32)im; I.imm2 = (s32)im2; I.op = OP_other;
        for (int k = 0; k < OP_N; ++k) if (!strcmp(names[k], I.name)) I.op = k;
        prog[pc >> 2] = I;
    }
    f = fopen(v[2], "rb"); if (!f || !fread(image, 1, LS, f)) return 2; fclose(f);
    sym = (Sym){strtoul(v[3], 0, 16), LS - 16, strtoul(v[4], 0, 16), strtoul(v[5], 0, 16), strtoul(v[6], 0, 16), strtoul(v[7], 0, 16)};
    const int parts = atoi(v[8]); sp_low = LS;
    H = mmap(0, MEM_END, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0); if (H == MAP_FAILED) return 2;
    if (!strcmp(v[10], "random")) {
        const int from = atoi(v[11]), n = atoi(v[12]); int bad = 0, simple = 0, sprites = 0, kinds[6] = {0}, two = 0;
        static SubJob j; static u8 want[196608];
        for (int t = from; t < from + n; ++t) {
            random_job(t, j.w); j.mem_end = (uint64_t)(uintptr_t)H + MEM_END; seed += t; const int ps = rnd(3) ? 5 : 1 + rnd(6); u8 *const fb = H + MEM_END - j.w[SJ_FB] - 196608;
            int turned = 0; for (int i = 0; i < 4; ++i) { const u32 *g = j.w + SJ_BG + i * SJ_BG_WORDS; ++kinds[g[BGW_KIND]]; turned += (g[BGW_KIND] == 2 || g[BGW_KIND] == 3) && g[BGW_EXT]; }
            simple += j.w[SJ_SIMPLE]; sprites += j.w[SJ_OBJ_DISPCNT] >> 12 & 1; two += turned > 1;
            memset(fb, 0x5A, 196608); for (int p = 0; p < ps; ++p) plain_run((uint64_t)(uintptr_t)&j, p, ps);
            for (int i = 0; i < 49152; ++i) { u32 x; memcpy(&x, fb + i * 4, 4); x = __builtin_bswap32(x); memcpy(want + i * 4, &x, 4); }   /* the laptop's byte order made the console's */
            job_out(j.w, SJ_WORDS); memset(fb, 0xA5, 196608); for (int p = 0; p < ps; ++p) one_spu(p, ps);
            if (memcmp(want, fb, 196608)) {
                int dots = 0, first = -1; for (int i = 0; i < 49152; ++i) if (memcmp(want + i * 4, fb + i * 4, 4)) { ++dots; first = i; }
                if (++bad <= 5) { first = 49151 - first; const u8 *g = fb + 4 * (49151 - first), *q = want + 4 * (49151 - first);
                    printf("screen %d: %d dots differ, the first at %d,%d: %02x%02x%02x%02x, not %02x%02x%02x%02x; simple %u, %u layers of kinds %u %u %u %u, blend %u/%u, windows %u, sprites %u\n", t, dots, first % 256, first / 256, g[0], g[1], g[2], g[3], q[0], q[1], q[2], q[3],
                           j.w[SJ_SIMPLE], j.w[SJ_NFLAT], j.w[SJ_BG], j.w[SJ_BG + 17], j.w[SJ_BG + 34], j.w[SJ_BG + 51], j.w[SJ_BL_OFF], j.w[SJ_BL_MODE], j.w[SJ_WIN_ANY], j.w[SJ_OBJ_DISPCNT] >> 12 & 1); }
            }
        }
        printf("screens %d-%d: %d differ. %d without effects, %d with sprites, %d with two turned layers of extended palettes; layers off %d text %d affine %d extended %d bitmap %d direct %d; stack %u bytes\n", from, from + n - 1, bad, simple, sprites, two,
               kinds[0], kinds[1], kinds[2], kinds[3], kinds[4], kinds[5], LS - sp_low);
        return bad != 0;
    }
    FILE *out = fopen(v[9], "wb");
    for (int j = 10; j < c; ++j) {
        f = fopen(v[j], "rb"); char mg[4]; if (!f || fread(mg, 1, 4, f) != 4 || memcmp(mg, "SUBJ", 4)) { fprintf(stderr, "%s: not a job\n", v[j]); return 2; }
        static u32 w[1000]; const u32 n = rd32(f); if (n > 900) return 2;
        for (u32 i = 0; i < n; ++i) w[i] = rd32(f);
        job_out(w, n);
        const u32 segs = rd32(f); for (u32 i = 0; i < segs; ++i) { const u32 a = rd32(f), l = rd32(f); for (u32 k = 0; k < l; ++k) { const int b = getc(f); if (b == EOF) return 2; m8(a + k, b); } }
        fclose(f);
        u64 worst = 0, sum = 0; n_ins = n_dual = n_miss = n_dma = n_dma_bytes = t_dma = 0;
        printf("%s:", strrchr(v[j], '/') ? strrchr(v[j], '/') + 1 : v[j]);
        for (int p = 0; p < parts; ++p) { const u64 cyc = one_spu(p, parts); sum += cyc; if (cyc > worst) worst = cyc; printf(" %.0f", cyc / 3192.0); }
        printf(" | slowest %.3f ms, mean %.3f, %.0f cycles a dot; %.2f instructions a cycle, %llu branches not foreseen, %llu DMAs (%.0f us of the mean), stack %u\n", worst / 3192000.0,
               sum / 3192000.0 / parts, (double)sum / 49152, (double)n_ins / (sum - t_dma), (unsigned long long)n_miss, (unsigned long long)n_dma, t_dma / 3192.0 / parts, LS - sp_low);
        fwrite(H + MEM_END - w[0] - 196608, 1, 196608, out);
    }
    fclose(out);
    if (getenv("SPUSIM_PROF")) { f = fopen(getenv("SPUSIM_PROF"), "w"); for (int k = 0; k < 65536; ++k) if (at_pc[k]) fprintf(f, "%x %llu\n", k * 4, (unsigned long long)at_pc[k]); fclose(f); }
    return 0;
}
