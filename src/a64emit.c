/*
 * arm64 instruction emitter: one function per instruction, each appending a
 * word to the buffer.  No scheduling, no register allocation and no peepholes -
 * the callers in jit.c decide what to emit; this file only knows how to spell
 * it.
 *
 * The encoders that carry real logic are the ones where arm64's encoding is not
 * a straight field packing.  A logical immediate must be a rotated run of ones
 * replicated at some element size, so the encoder finds the smallest element
 * that replicates the value and checks that the run (or its complement) does
 * not wrap.  Such a value always changes bit a power-of-two number of times
 * going round the register, so any other count is refused before the search:
 * mov_imm64 offers every 64-bit address it builds to the encoder first, almost
 * none are logical immediates, and the search was a tenth of translation time.
 * The rest is field assembly, with the aliases spelled out where the
 * architecture defines them that way (CSETM is CSINV with XZR twice, ROR is
 * EXTR with rn == rm).
 *
 * Two range limits matter to callers rather than to this file: TBZ/TBNZ carry a
 * signed imm14, which is +-32 KB and far shorter than the imm19 of B.cond, so a
 * large block can put a stub out of a tbz's reach; and the scaled immediate
 * forms of LDR/STR cover only non-negative multiples of the access size, which
 * is why the unscaled LDUR/STUR forms (signed 9-bit) are here too.  LDAPUR and
 * STLUR are the FEAT_LRCPC2 acquire-load and release-store with that same
 * unscaled offset, and they are what the JIT's ordered accesses are built from;
 * LDAPURSB, LDAPURSH and LDAPURSW are the acquire-loads that sign-extend, so an
 * ordered movsx from memory is one instruction as a plain one is.
 *
 * mov_imm64 hands a value inside [a64_reloc_lo, a64_reloc_hi) to
 * a64_reloc_imm instead of spelling it.  jit.c sets the range to the guest
 * image a translation it keeps comes from, so every address in that image the
 * translation builds goes out in one fixed shape the translation cache can
 * relocate, whichever path built it.
 */
#include "ocerz/a64emit.h"

uint64_t a64_reloc_lo, a64_reloc_hi;
void (*a64_reloc_imm)(A64Buf *b, int rd, uint64_t v);

void a64_emit32(A64Buf *b, uint32_t w)
{
    if (b->p >= b->end) {
        b->overflow = 1;
        return;
    }
    *b->p++ = w;
}

uint32_t *a64_label(A64Buf *b)
{

    if (b->p >= b->end)
        return &b->sink;
    return b->p;
}

void a64_movz(A64Buf *b, int rd, uint16_t imm, int hw)
{
    a64_emit32(b, 0xd2800000u | ((uint32_t)(hw & 3) << 21) | ((uint32_t)imm << 5) | (uint32_t)(rd & 31));
}

void a64_movk(A64Buf *b, int rd, uint16_t imm, int hw)
{
    a64_emit32(b, 0xf2800000u | ((uint32_t)(hw & 3) << 21) | ((uint32_t)imm << 5) | (uint32_t)(rd & 31));
}

void a64_movn(A64Buf *b, int rd, uint16_t imm, int hw)
{
    a64_emit32(b, 0x92800000u | ((uint32_t)(hw & 3) << 21) | ((uint32_t)imm << 5) | (uint32_t)(rd & 31));
}

static uint64_t low_mask(unsigned bits)
{
    return bits == 64 ? UINT64_MAX : (UINT64_C(1) << bits) - 1;
}

static uint64_t ror_element(uint64_t v, unsigned rot, unsigned bits)
{
    uint64_t mask = low_mask(bits);
    rot &= bits - 1;
    if (rot == 0)
        return v & mask;
    return ((v >> rot) | (v << (bits - rot))) & mask;
}

static int logical_imm_fields(int sf, uint64_t imm, uint32_t *fields)
{
    unsigned width = sf ? 64u : 32u;
    uint64_t width_mask = low_mask(width);
    imm &= width_mask;
    if (imm == 0 || imm == width_mask)
        return 0;
    uint64_t rot1 = ((imm >> 1) | (imm << (width - 1))) & width_mask;
    unsigned transitions = (unsigned)__builtin_popcountll(imm ^ rot1);
    if (transitions & (transitions - 1))
        return 0;

    unsigned esize = width;
    for (unsigned e = 2; e < width; e <<= 1) {
        uint64_t emask = low_mask(e);
        uint64_t element = imm & emask;
        uint64_t replicated = element;
        for (unsigned shift = e; shift < width; shift <<= 1)
            replicated |= replicated << shift;
        if ((replicated & width_mask) == imm) { esize = e; break; }
    }
    uint64_t emask = low_mask(esize);
    uint64_t element = imm & emask;
    unsigned ones = (unsigned)__builtin_popcountll(element);
    if (ones == 0 || ones == esize)
        return 0;
    unsigned rot;
    uint64_t v = element;
    uint64_t lowbit = v & (~v + 1);
    {
        uint64_t t = (v + lowbit) & emask;
        if ((t & (t - 1)) == 0) {
            unsigned sbit = (unsigned)__builtin_ctzll(v);
            rot = (esize - sbit) % esize;
        } else {
            uint64_t nv = ~v & emask;
            uint64_t nlow = nv & (~nv + 1);
            uint64_t nt = (nv + nlow) & emask;
            if ((nt & (nt - 1)) != 0)
                return 0;
            unsigned sp = (unsigned)__builtin_ctzll(nv);
            unsigned k = (unsigned)__builtin_popcountll(nv);
            rot = (esize - (sp + k)) % esize;
        }
    }
    uint64_t run = low_mask(ones);
    if (ror_element(run, rot, esize) != element)
        return 0;
    uint32_t n = esize == 64 ? 1u : 0u;
    uint32_t imms = ((~(esize * 2u - 1u)) & 0x3fu) | (ones - 1u);
    *fields = (n << 22) | ((rot & 0x3fu) << 16) | (imms << 10);
    return 1;
}

static int try_logic_imm(A64Buf *b, uint32_t base, int sf, int rd, int rn,
                         uint64_t imm)
{
    uint32_t fields;
    if (!logical_imm_fields(sf, imm, &fields))
        return 0;
    a64_emit32(b, base | ((uint32_t)(sf != 0) << 31) | fields |
                  ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31));
    return 1;
}

int a64_try_and_imm(A64Buf *b, int sf, int rd, int rn, uint64_t imm)
{
    return try_logic_imm(b, 0x12000000u, sf, rd, rn, imm);
}

int a64_try_ands_imm(A64Buf *b, int sf, int rd, int rn, uint64_t imm)
{
    return try_logic_imm(b, 0x72000000u, sf, rd, rn, imm);
}

int a64_try_orr_imm(A64Buf *b, int sf, int rd, int rn, uint64_t imm)
{
    return try_logic_imm(b, 0x32000000u, sf, rd, rn, imm);
}

int a64_try_eor_imm(A64Buf *b, int sf, int rd, int rn, uint64_t imm)
{
    return try_logic_imm(b, 0x52000000u, sf, rd, rn, imm);
}

void a64_mov_imm64(A64Buf *b, int rd, uint64_t v)
{
    if (v - a64_reloc_lo < a64_reloc_hi - a64_reloc_lo) {
        a64_reloc_imm(b, rd, v);
        return;
    }
    uint16_t lane[4] = {
        (uint16_t)(v), (uint16_t)(v >> 16), (uint16_t)(v >> 32), (uint16_t)(v >> 48),
    };
    int zero = 0, ones = 0;
    for (int i = 0; i < 4; i++) {
        if (lane[i] == 0x0000)
            zero++;
        if (lane[i] == 0xffff)
            ones++;
    }
    int wide_count = 4 - (zero > ones ? zero : ones);
    if (wide_count == 0)
        wide_count = 1;
    if (wide_count > 1 && a64_try_orr_imm(b, 1, rd, A64_ZR, v))
        return;
    if (ones > zero) {
        int seeded = 0;
        for (int i = 0; i < 4; i++) {
            if (lane[i] != 0xffff) {
                if (!seeded) {
                    a64_movn(b, rd, (uint16_t)~lane[i], i);
                    seeded = 1;
                } else {
                    a64_movk(b, rd, lane[i], i);
                }
            }
        }
        if (!seeded)
            a64_movn(b, rd, 0, 0);
        return;
    }
    int seeded = 0;
    for (int i = 0; i < 4; i++) {
        if (lane[i] != 0x0000) {
            if (!seeded) {
                a64_movz(b, rd, lane[i], i);
                seeded = 1;
            } else {
                a64_movk(b, rd, lane[i], i);
            }
        }
    }
    if (!seeded)
        a64_movz(b, rd, 0, 0);
}

void a64_mov_reg(A64Buf *b, int sf, int rd, int rm)
{
    a64_orr_reg(b, sf, rd, A64_ZR, rm, 0);
}

static uint32_t ldst_size_bits(int size)
{
    switch (size) {
    case 1: return 0;
    case 2: return 1;
    case 4: return 2;
    default: return 3;
    }
}

void a64_ldr(A64Buf *b, int size, int rt, int rn, uint32_t off)
{
    uint32_t sz = ldst_size_bits(size);
    uint32_t imm12 = off / (uint32_t)size;
    a64_emit32(b, 0x39400000u | (sz << 30) | (imm12 << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31));
}

void a64_str(A64Buf *b, int size, int rt, int rn, uint32_t off)
{
    uint32_t sz = ldst_size_bits(size);
    uint32_t imm12 = off / (uint32_t)size;
    a64_emit32(b, 0x39000000u | (sz << 30) | (imm12 << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31));
}

void a64_ldr_post64(A64Buf *b, int rt, int rn, int imm)
{
    a64_emit32(b, 0xf8400400u | (((uint32_t)imm & 0x1ffu) << 12) |
                  ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31));
}

void a64_str_pre64(A64Buf *b, int rt, int rn, int imm)
{
    a64_emit32(b, 0xf8000c00u | (((uint32_t)imm & 0x1ffu) << 12) |
                  ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31));
}

void a64_ldr_regoff(A64Buf *b, int size, int rt, int rn, int rm, int scaled)
{
    uint32_t sz = size == 8 ? 3u : size == 4 ? 2u : size == 2 ? 1u : 0u;
    a64_emit32(b, 0x38606800u | (sz << 30) |
                  ((uint32_t)(rm & 31) << 16) |
                  ((uint32_t)(scaled != 0) << 12) |
                  ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31));
}

void a64_ldr_regoff_uxtw(A64Buf *b, int size, int rt, int rn, int rm)
{
    uint32_t sz = size == 8 ? 3u : size == 4 ? 2u : size == 2 ? 1u : 0u;
    a64_emit32(b, 0x38604800u | (sz << 30) |
                  ((uint32_t)(rm & 31) << 16) |
                  ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31));
}

void a64_str_regoff_uxtw(A64Buf *b, int size, int rt, int rn, int rm)
{
    uint32_t sz = size == 8 ? 3u : size == 4 ? 2u : size == 2 ? 1u : 0u;
    a64_emit32(b, 0x38204800u | (sz << 30) |
                  ((uint32_t)(rm & 31) << 16) |
                  ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31));
}

void a64_str_regoff(A64Buf *b, int size, int rt, int rn, int rm, int scaled)
{
    uint32_t sz = size == 8 ? 3u : size == 4 ? 2u : size == 2 ? 1u : 0u;
    a64_emit32(b, 0x38206800u | (sz << 30) |
                  ((uint32_t)(rm & 31) << 16) |
                  ((uint32_t)(scaled != 0) << 12) |
                  ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31));
}

void a64_ldar(A64Buf *b, int size, int rt, int rn)
{
    uint32_t sz = ldst_size_bits(size);
    a64_emit32(b, 0x08dffc00u | (sz << 30) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31));
}

void a64_stlr(A64Buf *b, int size, int rt, int rn)
{
    uint32_t sz = ldst_size_bits(size);
    a64_emit32(b, 0x089ffc00u | (sz << 30) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31));
}

void a64_ldapr(A64Buf *b, int size, int rt, int rn)
{
    uint32_t sz = ldst_size_bits(size);
    a64_emit32(b, 0x38bfc000u | (sz << 30) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31));
}

void a64_dmb_ish(A64Buf *b)
{
    a64_emit32(b, 0xd5033bbfu);
}

void a64_ldrsb(A64Buf *b, int sf, int rt, int rn, uint32_t off)
{
    uint32_t opc = sf ? 2u : 3u;
    a64_emit32(b, 0x39000000u | (opc << 22) | (off << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31));
}

void a64_ldrsh(A64Buf *b, int sf, int rt, int rn, uint32_t off)
{
    uint32_t opc = sf ? 2u : 3u;
    a64_emit32(b, 0x79000000u | (opc << 22) | ((off / 2) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31));
}

void a64_ldrsw(A64Buf *b, int rt, int rn, uint32_t off)
{
    a64_emit32(b, 0xb9800000u | ((off / 4) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31));
}

static void addsub_imm(A64Buf *b, uint32_t base, int sf, int rd, int rn, uint32_t imm12)
{
    a64_emit32(b, base | ((uint32_t)sf << 31) | ((imm12 & 0xfff) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31));
}

void a64_add_imm(A64Buf *b, int sf, int rd, int rn, uint32_t imm12) { addsub_imm(b, 0x11000000u, sf, rd, rn, imm12); }
void a64_sub_imm(A64Buf *b, int sf, int rd, int rn, uint32_t imm12) { addsub_imm(b, 0x51000000u, sf, rd, rn, imm12); }
void a64_adds_imm(A64Buf *b, int sf, int rd, int rn, uint32_t imm12) { addsub_imm(b, 0x31000000u, sf, rd, rn, imm12); }
void a64_subs_imm(A64Buf *b, int sf, int rd, int rn, uint32_t imm12) { addsub_imm(b, 0x71000000u, sf, rd, rn, imm12); }

static void addsub_reg(A64Buf *b, uint32_t base, int sf, int rd, int rn, int rm, int lsl)
{
    a64_emit32(b, base | ((uint32_t)sf << 31) | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(lsl & 63) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31));
}

void a64_add_reg(A64Buf *b, int sf, int rd, int rn, int rm, int lsl) { addsub_reg(b, 0x0b000000u, sf, rd, rn, rm, lsl); }
void a64_adds_reg(A64Buf *b, int sf, int rd, int rn, int rm, int lsl) { addsub_reg(b, 0x2b000000u, sf, rd, rn, rm, lsl); }
void a64_sub_reg(A64Buf *b, int sf, int rd, int rn, int rm, int lsl) { addsub_reg(b, 0x4b000000u, sf, rd, rn, rm, lsl); }
void a64_subs_reg(A64Buf *b, int sf, int rd, int rn, int rm, int lsl) { addsub_reg(b, 0x6b000000u, sf, rd, rn, rm, lsl); }

void a64_add_ext_uxtw(A64Buf *b, int rd, int rn, int rm, int shift)
{
    a64_emit32(b, 0x8b200000u | ((uint32_t)(rm & 31) << 16) | (2u << 13) |
                  ((uint32_t)(shift & 7) << 10) | ((uint32_t)(rn & 31) << 5) |
                  (uint32_t)(rd & 31));
}

void a64_adcs_reg(A64Buf *b, int sf, int rd, int rn, int rm)
{
    a64_emit32(b, 0x3a000000u | ((uint32_t)sf << 31) | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31));
}

void a64_sbcs_reg(A64Buf *b, int sf, int rd, int rn, int rm)
{
    a64_emit32(b, 0x7a000000u | ((uint32_t)sf << 31) | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31));
}

static void logic_reg(A64Buf *b, uint32_t base, int sf, int rd, int rn, int rm, int lsl)
{
    a64_emit32(b, base | ((uint32_t)sf << 31) | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(lsl & 63) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31));
}

void a64_and_reg(A64Buf *b, int sf, int rd, int rn, int rm, int lsl) { logic_reg(b, 0x0a000000u, sf, rd, rn, rm, lsl); }
void a64_ands_reg(A64Buf *b, int sf, int rd, int rn, int rm, int lsl) { logic_reg(b, 0x6a000000u, sf, rd, rn, rm, lsl); }
void a64_orr_reg(A64Buf *b, int sf, int rd, int rn, int rm, int lsl) { logic_reg(b, 0x2a000000u, sf, rd, rn, rm, lsl); }
void a64_orn_reg(A64Buf *b, int sf, int rd, int rn, int rm, int lsl) { logic_reg(b, 0x2a200000u, sf, rd, rn, rm, lsl); }
void a64_eor_reg(A64Buf *b, int sf, int rd, int rn, int rm, int lsl) { logic_reg(b, 0x4a000000u, sf, rd, rn, rm, lsl); }
void a64_bic_reg(A64Buf *b, int sf, int rd, int rn, int rm, int lsl) { logic_reg(b, 0x0a200000u, sf, rd, rn, rm, lsl); }

static void datap2(A64Buf *b, uint32_t op, int sf, int rd, int rn, int rm)
{
    a64_emit32(b, 0x1ac00000u | ((uint32_t)sf << 31) | ((uint32_t)(rm & 31) << 16) | (op << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31));
}

void a64_lslv(A64Buf *b, int sf, int rd, int rn, int rm) { datap2(b, 0x8, sf, rd, rn, rm); }
void a64_lsrv(A64Buf *b, int sf, int rd, int rn, int rm) { datap2(b, 0x9, sf, rd, rn, rm); }
void a64_asrv(A64Buf *b, int sf, int rd, int rn, int rm) { datap2(b, 0xa, sf, rd, rn, rm); }
void a64_rorv(A64Buf *b, int sf, int rd, int rn, int rm) { datap2(b, 0xb, sf, rd, rn, rm); }
void a64_udiv(A64Buf *b, int sf, int rd, int rn, int rm) { datap2(b, 0x2, sf, rd, rn, rm); }
void a64_sdiv(A64Buf *b, int sf, int rd, int rn, int rm) { datap2(b, 0x3, sf, rd, rn, rm); }
void a64_msub(A64Buf *b, int sf, int rd, int rn, int rm, int ra)
{
    a64_emit32(b, 0x1b008000u | ((uint32_t)sf << 31) | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(ra & 31) << 10) |
               ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31));
}

void a64_extr(A64Buf *b, int sf, int rd, int rn, int rm, int lsb)
{
    uint32_t n = sf ? 1u : 0u;
    a64_emit32(b, 0x13800000u | ((uint32_t)sf << 31) | (n << 22) | ((uint32_t)(rm & 31) << 16) |
               ((uint32_t)(lsb & 63) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31));
}

static void bfm(A64Buf *b, uint32_t opc, int sf, int rd, int rn, int immr, int imms)
{
    uint32_t n = sf ? 1u : 0u;
    a64_emit32(b, 0x13000000u | (opc << 29) | ((uint32_t)sf << 31) | (n << 22) | ((uint32_t)(immr & 63) << 16) | ((uint32_t)(imms & 63) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31));
}

void a64_ubfm(A64Buf *b, int sf, int rd, int rn, int immr, int imms) { bfm(b, 2, sf, rd, rn, immr, imms); }
void a64_sbfm(A64Buf *b, int sf, int rd, int rn, int immr, int imms) { bfm(b, 0, sf, rd, rn, immr, imms); }
void a64_bfm(A64Buf *b, int sf, int rd, int rn, int immr, int imms) { bfm(b, 1, sf, rd, rn, immr, imms); }

void a64_ubfx(A64Buf *b, int sf, int rd, int rn, int lsb, int width) { a64_ubfm(b, sf, rd, rn, lsb, lsb + width - 1); }
void a64_sbfx(A64Buf *b, int sf, int rd, int rn, int lsb, int width) { a64_sbfm(b, sf, rd, rn, lsb, lsb + width - 1); }

void a64_bfi(A64Buf *b, int sf, int rd, int rn, int lsb, int width)
{
    int bits = sf ? 64 : 32;
    a64_bfm(b, sf, rd, rn, (bits - lsb) & (bits - 1), width - 1);
}

void a64_lsl_imm(A64Buf *b, int sf, int rd, int rn, int sh)
{
    int bits = sf ? 64 : 32;
    a64_ubfm(b, sf, rd, rn, (bits - sh) & (bits - 1), bits - 1 - sh);
}

void a64_lsr_imm(A64Buf *b, int sf, int rd, int rn, int sh)
{
    int bits = sf ? 64 : 32;
    a64_ubfm(b, sf, rd, rn, sh, bits - 1);
}

void a64_asr_imm(A64Buf *b, int sf, int rd, int rn, int sh)
{
    int bits = sf ? 64 : 32;
    a64_sbfm(b, sf, rd, rn, sh, bits - 1);
}

void a64_uxtb(A64Buf *b, int rd, int rn) { a64_ubfm(b, 0, rd, rn, 0, 7); }
void a64_uxth(A64Buf *b, int rd, int rn) { a64_ubfm(b, 0, rd, rn, 0, 15); }
void a64_sxtb(A64Buf *b, int sf, int rd, int rn) { a64_sbfm(b, sf, rd, rn, 0, 7); }
void a64_sxth(A64Buf *b, int sf, int rd, int rn) { a64_sbfm(b, sf, rd, rn, 0, 15); }
void a64_sxtw(A64Buf *b, int rd, int rn) { a64_sbfm(b, 1, rd, rn, 0, 31); }

void a64_cset(A64Buf *b, int rd, int cond)
{
    int inv = A64_INV(cond);
    a64_emit32(b, 0x1a9f07e0u | ((uint32_t)(inv & 15) << 12) | (uint32_t)(rd & 31));
}

void a64_csetm(A64Buf *b, int rd, int cond)
{
    int inv = A64_INV(cond);
    a64_emit32(b, 0xda9f03e0u | ((uint32_t)(inv & 15) << 12) | (uint32_t)(rd & 31));
}

void a64_csel(A64Buf *b, int sf, int rd, int rn, int rm, int cond)
{
    a64_emit32(b, 0x1a800000u | ((uint32_t)sf << 31) | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(cond & 15) << 12) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31));
}

void a64_csinc(A64Buf *b, int sf, int rd, int rn, int rm, int cond)
{
    a64_emit32(b, 0x1a800400u | ((uint32_t)sf << 31) | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(cond & 15) << 12) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31));
}

void a64_csneg(A64Buf *b, int sf, int rd, int rn, int rm, int cond)
{
    a64_emit32(b, 0x5a800400u | ((uint32_t)sf << 31) | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(cond & 15) << 12) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31));
}

void a64_mul(A64Buf *b, int sf, int rd, int rn, int rm)
{
    a64_emit32(b, 0x1b007c00u | ((uint32_t)sf << 31) | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31));
}

void a64_umulh(A64Buf *b, int rd, int rn, int rm)
{
    a64_emit32(b, 0x9bc07c00u | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31));
}

void a64_smulh(A64Buf *b, int rd, int rn, int rm)
{
    a64_emit32(b, 0x9b407c00u | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31));
}

void a64_rev(A64Buf *b, int sf, int rd, int rn)
{
    uint32_t base = sf ? 0xdac00c00u : 0x5ac00800u;
    a64_emit32(b, base | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31));
}

/*
 * A conditional branch reaches a megabyte and a test-bit branch 32 KB, and the
 * encoders keep the low bits of whatever distance they are given.  A block
 * whose body and other words lie apart (src/jit.c, "hot and cold") can ask for
 * more: a64_range_bad is set when one did, for the translator to give that
 * layout up, and a test-bit branch out of reach is first offered to
 * a64_tbz_island, which may answer with a word in reach that branches on.
 */
int a64_range_bad;
uint32_t *(*a64_tbz_island)(uint32_t *at, uint32_t *target);
static inline void range19(ptrdiff_t off)
{
    if (off < -(ptrdiff_t)(1 << 18) || off > (ptrdiff_t)((1 << 18) - 1))
        a64_range_bad = 1;
}
static inline void range14(ptrdiff_t off)
{
    if (off < -(ptrdiff_t)(1 << 13) || off > (ptrdiff_t)((1 << 13) - 1))
        a64_range_bad = 1;
}

void a64_b(A64Buf *b, int32_t off_words)
{
    a64_emit32(b, 0x14000000u | ((uint32_t)off_words & 0x03ffffffu));
}

void a64_bcond(A64Buf *b, int cond, int32_t off_words)
{
    range19(off_words);
    a64_emit32(b, 0x54000000u | (((uint32_t)off_words & 0x7ffff) << 5) | (uint32_t)(cond & 15));
}

void a64_cbz(A64Buf *b, int sf, int rt, int32_t off_words)
{
    range19(off_words);
    a64_emit32(b, 0x34000000u | ((uint32_t)sf << 31) | (((uint32_t)off_words & 0x7ffff) << 5) | (uint32_t)(rt & 31));
}

void a64_cbnz(A64Buf *b, int sf, int rt, int32_t off_words)
{
    range19(off_words);
    a64_emit32(b, 0x35000000u | ((uint32_t)sf << 31) | (((uint32_t)off_words & 0x7ffff) << 5) | (uint32_t)(rt & 31));
}

void a64_tbz(A64Buf *b, int rt, int bit, int32_t off_words)
{
    range14(off_words);
    a64_emit32(b, 0x36000000u | ((uint32_t)(bit & 0x20) << 26) |
                  ((uint32_t)(bit & 31) << 19) |
                  (((uint32_t)off_words & 0x3fff) << 5) |
                  (uint32_t)(rt & 31));
}

void a64_tbnz(A64Buf *b, int rt, int bit, int32_t off_words)
{
    range14(off_words);
    a64_emit32(b, 0x37000000u | ((uint32_t)(bit & 0x20) << 26) |
                  ((uint32_t)(bit & 31) << 19) |
                  (((uint32_t)off_words & 0x3fff) << 5) |
                  (uint32_t)(rt & 31));
}

void a64_patch_b(uint32_t *at, uint32_t *target)
{
    int32_t off = (int32_t)(target - at);
    *at = (*at & 0xfc000000u) | ((uint32_t)off & 0x03ffffffu);
}

int a64_try_patch_b(uint32_t *at, uint32_t *target)
{

    ptrdiff_t off = target - at;
    if (off < -(ptrdiff_t)(1 << 25) || off > (ptrdiff_t)((1 << 25) - 1))
        return 0;
    *at = (*at & 0xfc000000u) | ((uint32_t)(int32_t)off & 0x03ffffffu);
    return 1;
}

void a64_patch_bcond(uint32_t *at, uint32_t *target)
{
    int32_t off = (int32_t)(target - at);
    range19(target - at);
    *at = (*at & 0xff00001fu) | (((uint32_t)off & 0x7ffff) << 5);
}

void a64_patch_cbz(uint32_t *at, uint32_t *target)
{
    int32_t off = (int32_t)(target - at);
    range19(target - at);
    *at = (*at & 0xff00001fu) | (((uint32_t)off & 0x7ffff) << 5);
}

void a64_patch_tbz(uint32_t *at, uint32_t *target)
{
    ptrdiff_t far = target - at;
    if ((far < -(ptrdiff_t)(1 << 13) || far > (ptrdiff_t)((1 << 13) - 1)) && a64_tbz_island) {
        uint32_t *island = a64_tbz_island(at, target);
        if (island)
            target = island;
    }
    int32_t off = (int32_t)(target - at);
    range14(target - at);
    *at = (*at & 0xfff8001fu) | (((uint32_t)off & 0x3fff) << 5);
}

int a64_try_patch_tbz(uint32_t *at, uint32_t *target)
{
    ptrdiff_t off = target - at;
    if ((off < -(ptrdiff_t)(1 << 13) || off > (ptrdiff_t)((1 << 13) - 1)) && a64_tbz_island) {
        uint32_t *island = a64_tbz_island(at, target);
        if (island) {
            target = island;
            off = target - at;
        }
    }
    if (off < -(ptrdiff_t)(1 << 13) || off > (ptrdiff_t)((1 << 13) - 1))
        return 0;
    *at = (*at & 0xfff8001fu) | (((uint32_t)(int32_t)off & 0x3fff) << 5);
    return 1;
}

void a64_ret(A64Buf *b)
{
    a64_emit32(b, 0xd65f03c0u);
}

void a64_br(A64Buf *b, int rn)
{
    a64_emit32(b, 0xd61f0000u | ((uint32_t)(rn & 31) << 5));
}

void a64_blr(A64Buf *b, int rn)
{
    a64_emit32(b, 0xd63f0000u | ((uint32_t)(rn & 31) << 5));
}

static uint32_t ldstp_imm7(int imm)
{
    return (uint32_t)((imm / 8) & 0x7f);
}

void a64_stp_pre(A64Buf *b, int rt, int rt2, int rn, int imm)
{
    a64_emit32(b, 0xa9800000u | (ldstp_imm7(imm) << 15) | ((uint32_t)(rt2 & 31) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31));
}

void a64_ldp_post(A64Buf *b, int rt, int rt2, int rn, int imm)
{
    a64_emit32(b, 0xa8c00000u | (ldstp_imm7(imm) << 15) | ((uint32_t)(rt2 & 31) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31));
}

void a64_stp_off(A64Buf *b, int rt, int rt2, int rn, int imm)
{
    a64_emit32(b, 0xa9000000u | (ldstp_imm7(imm) << 15) | ((uint32_t)(rt2 & 31) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31));
}

void a64_ldp_off(A64Buf *b, int rt, int rt2, int rn, int imm)
{
    a64_emit32(b, 0xa9400000u | (ldstp_imm7(imm) << 15) | ((uint32_t)(rt2 & 31) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31));
}
void a64_stp_d_pre(A64Buf *b, int dt, int dt2, int rn, int imm)
{
    a64_emit32(b, 0x6d800000u | (ldstp_imm7(imm) << 15) | ((uint32_t)(dt2 & 31) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(dt & 31));
}
void a64_ldp_d_post(A64Buf *b, int dt, int dt2, int rn, int imm)
{
    a64_emit32(b, 0x6cc00000u | (ldstp_imm7(imm) << 15) | ((uint32_t)(dt2 & 31) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(dt & 31));
}
void a64_stp_q_pre(A64Buf *b, int qt, int qt2, int rn, int imm)
{
    a64_emit32(b, 0xad800000u | ((uint32_t)((imm / 16) & 0x7f) << 15) | ((uint32_t)(qt2 & 31) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(qt & 31));
}
void a64_ldp_q_post(A64Buf *b, int qt, int qt2, int rn, int imm)
{
    a64_emit32(b, 0xacc00000u | ((uint32_t)((imm / 16) & 0x7f) << 15) | ((uint32_t)(qt2 & 31) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(qt & 31));
}
void a64_stp_q_off(A64Buf *b, int qt, int qt2, int rn, int imm)
{
    a64_emit32(b, 0xad000000u | ((uint32_t)((imm / 16) & 0x7f) << 15) | ((uint32_t)(qt2 & 31) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(qt & 31));
}
void a64_ldp_q_off(A64Buf *b, int qt, int qt2, int rn, int imm)
{
    a64_emit32(b, 0xad400000u | ((uint32_t)((imm / 16) & 0x7f) << 15) | ((uint32_t)(qt2 & 31) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(qt & 31));
}

void a64_ldr_v(A64Buf *b, int size, int vt, int rn, uint32_t off)
{
    uint32_t base, scale;
    if (size == 16)      { base = 0x3dc00000u; scale = 16; }
    else if (size == 8)  { base = 0xfd400000u; scale = 8; }
    else                 { base = 0xbd400000u; scale = 4; }
    a64_emit32(b, base | ((off / scale) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(vt & 31));
}
void a64_str_v(A64Buf *b, int size, int vt, int rn, uint32_t off)
{
    uint32_t base, scale;
    if (size == 16)      { base = 0x3d800000u; scale = 16; }
    else if (size == 8)  { base = 0xfd000000u; scale = 8; }
    else                 { base = 0xbd000000u; scale = 4; }
    a64_emit32(b, base | ((off / scale) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(vt & 31));
}
void a64_ldur(A64Buf *b, int size, int rt, int rn, int32_t simm9)
{
    uint32_t sz = ldst_size_bits(size);
    a64_emit32(b, 0x38400000u | (sz << 30) | (((uint32_t)simm9 & 0x1ffu) << 12) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31));
}
void a64_stur(A64Buf *b, int size, int rt, int rn, int32_t simm9)
{
    uint32_t sz = ldst_size_bits(size);
    a64_emit32(b, 0x38000000u | (sz << 30) | (((uint32_t)simm9 & 0x1ffu) << 12) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31));
}
void a64_ldur_v(A64Buf *b, int size, int vt, int rn, int32_t simm9)
{
    uint32_t base = size == 16 ? 0x3cc00000u : size == 8 ? 0xfc400000u : 0xbc400000u;
    a64_emit32(b, base | (((uint32_t)simm9 & 0x1ffu) << 12) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(vt & 31));
}
void a64_stur_v(A64Buf *b, int size, int vt, int rn, int32_t simm9)
{
    uint32_t base = size == 16 ? 0x3c800000u : size == 8 ? 0xfc000000u : 0xbc000000u;
    a64_emit32(b, base | (((uint32_t)simm9 & 0x1ffu) << 12) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(vt & 31));
}
static void fp2(A64Buf *b, uint32_t opc, int dbl, int vd, int vn, int vm)
{
    a64_emit32(b, 0x1e200800u | ((uint32_t)dbl << 22) | ((uint32_t)(vm & 31) << 16) | (opc << 12) |
               ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31));
}
void a64_fadd_s(A64Buf *b, int dbl, int vd, int vn, int vm) { fp2(b, 0x2, dbl, vd, vn, vm); }
void a64_fsub_s(A64Buf *b, int dbl, int vd, int vn, int vm) { fp2(b, 0x3, dbl, vd, vn, vm); }
void a64_fmul_s(A64Buf *b, int dbl, int vd, int vn, int vm) { fp2(b, 0x0, dbl, vd, vn, vm); }
void a64_fdiv_s(A64Buf *b, int dbl, int vd, int vn, int vm) { fp2(b, 0x1, dbl, vd, vn, vm); }
void a64_fmax_s(A64Buf *b, int dbl, int vd, int vn, int vm) { fp2(b, 0x4, dbl, vd, vn, vm); }
void a64_fmin_s(A64Buf *b, int dbl, int vd, int vn, int vm) { fp2(b, 0x5, dbl, vd, vn, vm); }
void a64_fsqrt_s(A64Buf *b, int dbl, int vd, int vn)
{
    a64_emit32(b, 0x1e21c000u | ((uint32_t)dbl << 22) | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31));
}
void a64_fmov_d_d(A64Buf *b, int vd, int vn) { a64_emit32(b, 0x1e604000u | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31)); }
void a64_fmov_s_s(A64Buf *b, int vd, int vn) { a64_emit32(b, 0x1e204000u | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31)); }
void a64_fcmp(A64Buf *b, int dbl, int vn, int vm)
{
    a64_emit32(b, 0x1e202000u | ((uint32_t)dbl << 22) | ((uint32_t)(vm & 31) << 16) | ((uint32_t)(vn & 31) << 5));
}
void a64_fcvt_d2s(A64Buf *b, int vd, int vn) { a64_emit32(b, 0x1e624000u | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31)); }
void a64_fcvt_s2d(A64Buf *b, int vd, int vn) { a64_emit32(b, 0x1e22c000u | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31)); }
void a64_fcvtzs(A64Buf *b, int sf, int dbl, int rd, int vn)
{
    a64_emit32(b, 0x1e380000u | ((uint32_t)sf << 31) | ((uint32_t)dbl << 22) | ((uint32_t)(vn & 31) << 5) | (uint32_t)(rd & 31));
}
void a64_fcvtns(A64Buf *b, int sf, int dbl, int rd, int vn)
{
    a64_emit32(b, 0x1e200000u | ((uint32_t)sf << 31) | ((uint32_t)dbl << 22) | ((uint32_t)(vn & 31) << 5) | (uint32_t)(rd & 31));
}
void a64_fcvtps(A64Buf *b, int sf, int dbl, int rd, int vn)
{
    a64_emit32(b, 0x1e280000u | ((uint32_t)sf << 31) | ((uint32_t)dbl << 22) | ((uint32_t)(vn & 31) << 5) | (uint32_t)(rd & 31));
}
void a64_fcvtms(A64Buf *b, int sf, int dbl, int rd, int vn)
{
    a64_emit32(b, 0x1e300000u | ((uint32_t)sf << 31) | ((uint32_t)dbl << 22) | ((uint32_t)(vn & 31) << 5) | (uint32_t)(rd & 31));
}
void a64_fcmp_zero(A64Buf *b, int dbl, int vn)
{
    a64_emit32(b, 0x1e202008u | ((uint32_t)dbl << 22) | ((uint32_t)(vn & 31) << 5));
}
void a64_scvtf(A64Buf *b, int sf, int dbl, int vd, int rn)
{
    a64_emit32(b, 0x1e220000u | ((uint32_t)sf << 31) | ((uint32_t)dbl << 22) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(vd & 31));
}
void a64_fmov_x_from_v(A64Buf *b, int sf, int rd, int vn)
{
    a64_emit32(b, (sf ? 0x9e660000u : 0x1e260000u) | ((uint32_t)(vn & 31) << 5) | (uint32_t)(rd & 31));
}
void a64_fmov_v_from_x(A64Buf *b, int sf, int vd, int rn)
{
    a64_emit32(b, (sf ? 0x9e670000u : 0x1e270000u) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(vd & 31));
}
static void v3(A64Buf *b, uint32_t base, int vd, int vn, int vm)
{
    a64_emit32(b, base | ((uint32_t)(vm & 31) << 16) | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31));
}
void a64_v_fadd(A64Buf *b, int dbl, int vd, int vn, int vm) { v3(b, dbl ? 0x4e60d400u : 0x4e20d400u, vd, vn, vm); }
void a64_fmaxv_4s(A64Buf *b, int vd, int vn) { a64_emit32(b, 0x6e30f800u | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31)); }
void a64_fmaxp_d(A64Buf *b, int dd, int vn) { a64_emit32(b, 0x7e70f800u | ((uint32_t)(vn & 31) << 5) | (uint32_t)(dd & 31)); }
void a64_v_fsub(A64Buf *b, int dbl, int vd, int vn, int vm) { v3(b, dbl ? 0x4ee0d400u : 0x4ea0d400u, vd, vn, vm); }
void a64_v_fmul(A64Buf *b, int dbl, int vd, int vn, int vm) { v3(b, dbl ? 0x6e60dc00u : 0x6e20dc00u, vd, vn, vm); }
void a64_v_fdiv(A64Buf *b, int dbl, int vd, int vn, int vm) { v3(b, dbl ? 0x6e60fc00u : 0x6e20fc00u, vd, vn, vm); }
void a64_v_fmax(A64Buf *b, int dbl, int vd, int vn, int vm) { v3(b, dbl ? 0x4e60f400u : 0x4e20f400u, vd, vn, vm); }
void a64_v_fmin(A64Buf *b, int dbl, int vd, int vn, int vm) { v3(b, dbl ? 0x4ee0f400u : 0x4ea0f400u, vd, vn, vm); }
void a64_v_fsqrt(A64Buf *b, int dbl, int vd, int vn) { v3(b, dbl ? 0x6ee1f800u : 0x6ea1f800u, vd, vn, 0); }
void a64_v_and(A64Buf *b, int vd, int vn, int vm) { v3(b, 0x4e201c00u, vd, vn, vm); }
void a64_v_orr(A64Buf *b, int vd, int vn, int vm) { v3(b, 0x4ea01c00u, vd, vn, vm); }
void a64_v_eor(A64Buf *b, int vd, int vn, int vm) { v3(b, 0x6e201c00u, vd, vn, vm); }
void a64_v_bic(A64Buf *b, int vd, int vn, int vm) { v3(b, 0x4e601c00u, vd, vn, vm); }
void a64_v_mov(A64Buf *b, int vd, int vn) { v3(b, 0x4ea01c00u, vd, vn, vn); }
void a64_v_add(A64Buf *b, int esz, int vd, int vn, int vm) { v3(b, 0x4e208400u | ((uint32_t)esz << 22), vd, vn, vm); }
void a64_v_sub(A64Buf *b, int esz, int vd, int vn, int vm) { v3(b, 0x6e208400u | ((uint32_t)esz << 22), vd, vn, vm); }
void a64_v_zero(A64Buf *b, int vd) { a64_emit32(b, 0x6f00e400u | (uint32_t)(vd & 31)); }
void a64_ins_d_x(A64Buf *b, int vd, int idx, int rn) { a64_emit32(b, 0x4e081c00u | ((uint32_t)(idx & 1) << 20) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(vd & 31)); }
void a64_umov_x_d(A64Buf *b, int rd, int vn, int idx) { a64_emit32(b, 0x4e083c00u | ((uint32_t)(idx & 1) << 20) | ((uint32_t)(vn & 31) << 5) | (uint32_t)(rd & 31)); }
void a64_ins_d_d(A64Buf *b, int vd, int i1, int vn, int i2) { a64_emit32(b, 0x6e080400u | ((uint32_t)(i1 & 1) << 20) | ((uint32_t)(i2 & 1) << 14) | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31)); }
void a64_ins_s_s(A64Buf *b, int vd, int i1, int vn, int i2) { a64_emit32(b, 0x6e040400u | ((uint32_t)(i1 & 3) << 19) | ((uint32_t)(i2 & 3) << 13) | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31)); }
void a64_v_fcvtl(A64Buf *b, int vd, int vn) { v3(b, 0x0e617800u, vd, vn, 0); }
void a64_v_fcvtn(A64Buf *b, int vd, int vn) { v3(b, 0x0e616800u, vd, vn, 0); }
void a64_v_scvtf_4s(A64Buf *b, int vd, int vn) { v3(b, 0x4e21d800u, vd, vn, 0); }
void a64_v_fcvtzs_4s(A64Buf *b, int vd, int vn) { v3(b, 0x4ea1b800u, vd, vn, 0); }
void a64_v_fcvtzs_2d(A64Buf *b, int vd, int vn) { v3(b, 0x4ee1b800u, vd, vn, 0); }
void a64_v_faddp(A64Buf *b, int dbl, int vd, int vn, int vm) { v3(b, dbl ? 0x6e60d400u : 0x6e20d400u, vd, vn, vm); }
/* tbl Vd.16B, {Vn.16B, Vn+1.16B}, Vm.16B */
void a64_v_tbl2(A64Buf *b, int vd, int vn, int vm) { v3(b, 0x4e002000u, vd, vn, vm); }
void a64_v_fcvtl2(A64Buf *b, int vd, int vn) { v3(b, 0x4e617800u, vd, vn, 0); }
void a64_v_cmeq(A64Buf *b, int esz, int vd, int vn, int vm) { v3(b, 0x6e208c00u | ((uint32_t)esz << 22), vd, vn, vm); }
void a64_v_cmgt(A64Buf *b, int esz, int vd, int vn, int vm) { v3(b, 0x4e203400u | ((uint32_t)esz << 22), vd, vn, vm); }
void a64_v_dup_d(A64Buf *b, int vd, int vn, int idx) { a64_emit32(b, 0x4e080400u | ((uint32_t)(idx & 1) << 20) | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31)); }
void a64_v_dup_s(A64Buf *b, int vd, int vn, int idx) { a64_emit32(b, 0x4e040400u | ((uint32_t)(idx & 3) << 19) | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31)); }
void a64_v_zip1(A64Buf *b, int esz, int vd, int vn, int vm) { v3(b, 0x4e003800u | ((uint32_t)esz << 22), vd, vn, vm); }
void a64_v_zip2(A64Buf *b, int esz, int vd, int vn, int vm) { v3(b, 0x4e007800u | ((uint32_t)esz << 22), vd, vn, vm); }
void a64_v_uzp1(A64Buf *b, int esz, int vd, int vn, int vm) { v3(b, 0x4e001800u | ((uint32_t)esz << 22), vd, vn, vm); }
void a64_v_uzp2(A64Buf *b, int esz, int vd, int vn, int vm) { v3(b, 0x4e005800u | ((uint32_t)esz << 22), vd, vn, vm); }
void a64_v_bsl(A64Buf *b, int vd, int vn, int vm) { v3(b, 0x6e601c00u, vd, vn, vm); }
void a64_v_sshr_2d(A64Buf *b, int vd, int vn, int sh) { a64_emit32(b, 0x4f400400u | ((uint32_t)(128 - sh) << 16) | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31)); }
void a64_v_sshr_4s(A64Buf *b, int vd, int vn, int sh) { a64_emit32(b, 0x4f200400u | ((uint32_t)(64 - sh) << 16) | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31)); }
void a64_v_fcmeq(A64Buf *b, int dbl, int vd, int vn, int vm) { v3(b, dbl ? 0x4e60e400u : 0x4e20e400u, vd, vn, vm); }
void a64_v_uminv_4s(A64Buf *b, int vd, int vn) { a64_emit32(b, 0x6eb1a800u | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31)); }
void a64_v_umaxv_4s(A64Buf *b, int vd, int vn) { a64_emit32(b, 0x6eb0a800u | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31)); }
void a64_v_bit(A64Buf *b, int vd, int vn, int vm) { v3(b, 0x6ea01c00u, vd, vn, vm); }
void a64_v_bif(A64Buf *b, int vd, int vn, int vm) { v3(b, 0x6ee01c00u, vd, vn, vm); }
void a64_fcmeq_s(A64Buf *b, int dbl, int vd, int vn, int vm) { a64_emit32(b, (dbl ? 0x5e60e400u : 0x5e20e400u) | ((uint32_t)(vm & 31) << 16) | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31)); }
void a64_fcmgt_s(A64Buf *b, int dbl, int vd, int vn, int vm) { a64_emit32(b, (dbl ? 0x7ee0e400u : 0x7ea0e400u) | ((uint32_t)(vm & 31) << 16) | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31)); }
void a64_fcmge_s(A64Buf *b, int dbl, int vd, int vn, int vm) { a64_emit32(b, (dbl ? 0x7e60e400u : 0x7e20e400u) | ((uint32_t)(vm & 31) << 16) | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31)); }
void a64_v_fcmge(A64Buf *b, int dbl, int vd, int vn, int vm) { v3(b, dbl ? 0x6e60e400u : 0x6e20e400u, vd, vn, vm); }
void a64_v_not(A64Buf *b, int vd, int vn) { a64_emit32(b, 0x6e205800u | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31)); }
void a64_v_fcmgt(A64Buf *b, int dbl, int vd, int vn, int vm) { v3(b, dbl ? 0x6ee0e400u : 0x6ea0e400u, vd, vn, vm); }
void a64_fcsel(A64Buf *b, int dbl, int vd, int vn, int vm, int cond) { a64_emit32(b, (dbl ? 0x1e600c00u : 0x1e200c00u) | ((uint32_t)(vm & 31) << 16) | ((uint32_t)(cond & 15) << 12) | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31)); }
void a64_v_smull_h(A64Buf *b, int hi, int vd, int vn, int vm) { v3(b, hi ? 0x4e60c000u : 0x0e60c000u, vd, vn, vm); }
void a64_v_umull_s(A64Buf *b, int vd, int vn, int vm) { v3(b, 0x2ea0c000u, vd, vn, vm); }
void a64_v_addp_4s(A64Buf *b, int vd, int vn, int vm) { v3(b, 0x4ea0bc00u, vd, vn, vm); }
void a64_v_sqxtn_s(A64Buf *b, int hi, int vd, int vn) { v3(b, hi ? 0x4e614800u : 0x0e614800u, vd, vn, 0); }
void a64_v_sqxtun_h(A64Buf *b, int hi, int vd, int vn) { v3(b, hi ? 0x6e212800u : 0x2e212800u, vd, vn, 0); }
void a64_v_rshrn_s15(A64Buf *b, int hi, int vd, int vn) { v3(b, hi ? 0x4f118c00u : 0x0f118c00u, vd, vn, 0); }
void a64_ins_h_h(A64Buf *b, int vd, int i1, int vn, int i2) { a64_emit32(b, 0x6e020400u | ((uint32_t)(i1 & 7) << 18) | ((uint32_t)(i2 & 7) << 12) | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31)); }
void a64_v_xtn(A64Buf *b, int esz, int vd, int vn) { a64_emit32(b, 0x0e212800u | ((uint32_t)esz << 22) | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31)); }
void a64_cmp_ext_sxtw(A64Buf *b, int rn, int rm) { a64_emit32(b, 0xeb20c01fu | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(rn & 31) << 5)); }
void a64_subs_imm_sh12(A64Buf *b, int sf, int rd, int rn, uint32_t imm12) { a64_emit32(b, 0x71400000u | ((uint32_t)sf << 31) | ((imm12 & 0xfffu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31)); }
void a64_cmn_imm(A64Buf *b, int sf, int rn, int imm12) { a64_emit32(b, 0x3100001fu | ((uint32_t)sf << 31) | ((uint32_t)(imm12 & 0xfff) << 10) | ((uint32_t)(rn & 31) << 5)); }
void a64_ccmn_imm(A64Buf *b, int sf, int rn, int imm5, int nzcv, int cond)
{
    a64_emit32(b, 0x3a400800u | ((uint32_t)sf << 31) | ((uint32_t)(imm5 & 31) << 16) |
                  ((uint32_t)(cond & 15) << 12) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(nzcv & 15));
}
void a64_ccmp_imm(A64Buf *b, int sf, int rn, int imm5, int nzcv, int cond)
{
    a64_emit32(b, 0x7a400800u | ((uint32_t)sf << 31) | ((uint32_t)(imm5 & 31) << 16) |
                  ((uint32_t)(cond & 15) << 12) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(nzcv & 15));
}
void a64_ccmp_reg(A64Buf *b, int sf, int rn, int rm, int nzcv, int cond)
{
    a64_emit32(b, 0x7a400000u | ((uint32_t)sf << 31) | ((uint32_t)(rm & 31) << 16) |
                  ((uint32_t)(cond & 15) << 12) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(nzcv & 15));
}
void a64_ldr_v_regoff(A64Buf *b, int size, int vt, int rn, int rm, int scaled)
{
    uint32_t base = size == 16 ? 0x3ce06800u : size == 8 ? 0xfc606800u : 0xbc606800u;
    a64_emit32(b, base | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(scaled != 0) << 12) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(vt & 31));
}
void a64_str_v_regoff(A64Buf *b, int size, int vt, int rn, int rm, int scaled)
{
    uint32_t base = size == 16 ? 0x3ca06800u : size == 8 ? 0xfc206800u : 0xbc206800u;
    a64_emit32(b, base | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(scaled != 0) << 12) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(vt & 31));
}

void a64_rbit(A64Buf *b, int sf, int rd, int rn)
{ a64_emit32(b, (sf ? 0xdac00000u : 0x5ac00000u) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31)); }
void a64_clz(A64Buf *b, int sf, int rd, int rn)
{ a64_emit32(b, (sf ? 0xdac01000u : 0x5ac01000u) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31)); }
void a64_v_sshr_16b(A64Buf *b, int vd, int vn, int sh)
{ a64_emit32(b, 0x4f000400u | ((uint32_t)(16 - sh) << 16) | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31)); }
void a64_v_addp_16b(A64Buf *b, int vd, int vn, int vm)
{ a64_emit32(b, 0x4e20bc00u | ((uint32_t)(vm & 31) << 16) | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31)); }
void a64_umov_w_h(A64Buf *b, int rd, int vn, int idx)
{ a64_emit32(b, 0x0e023c00u | ((uint32_t)idx << 18) | ((uint32_t)(vn & 31) << 5) | (uint32_t)(rd & 31)); }
void a64_umov_w_b(A64Buf *b, int rd, int vn, int idx)
{ a64_emit32(b, 0x0e013c00u | ((uint32_t)idx << 17) | ((uint32_t)(vn & 31) << 5) | (uint32_t)(rd & 31)); }
void a64_v_cnt_8b(A64Buf *b, int vd, int vn)
{ a64_emit32(b, 0x0e205800u | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31)); }
void a64_addv_b_8b(A64Buf *b, int vd, int vn)
{ a64_emit32(b, 0x0e31b800u | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31)); }

static uint32_t lse_size_bits(int size) { return size == 8 ? 3u : size == 4 ? 2u : size == 2 ? 1u : 0u; }
void a64_ldop_al(A64Buf *b, int size, int opc, int rs, int rt, int rn)
{ a64_emit32(b, 0x38e00000u | (lse_size_bits(size) << 30) | ((uint32_t)(rs & 31) << 16) | ((uint32_t)opc << 12) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31)); }
void a64_swpal(A64Buf *b, int size, int rs, int rt, int rn)
{ a64_emit32(b, 0x38e08000u | (lse_size_bits(size) << 30) | ((uint32_t)(rs & 31) << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31)); }
void a64_casal(A64Buf *b, int size, int rs, int rt, int rn)
{ a64_emit32(b, 0x08e0fc00u | (lse_size_bits(size) << 30) | ((uint32_t)(rs & 31) << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31)); }
/* caspal Xs, X(s+1), Xt, X(t+1), [Xn]: rs and rt are even. */
void a64_caspal(A64Buf *b, int rs, int rt, int rn)
{ a64_emit32(b, 0x4860fc00u | ((uint32_t)(rs & 31) << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31)); }
void a64_neg_reg(A64Buf *b, int sf, int rd, int rm)
{ a64_emit32(b, (sf ? 0xcb0003e0u : 0x4b0003e0u) | ((uint32_t)(rm & 31) << 16) | (uint32_t)(rd & 31)); }
void a64_mvn_reg(A64Buf *b, int sf, int rd, int rm)
{ a64_emit32(b, (sf ? 0xaa2003e0u : 0x2a2003e0u) | ((uint32_t)(rm & 31) << 16) | (uint32_t)(rd & 31)); }

void a64_v_tbl1(A64Buf *b, int vd, int vn, int vm)
{ a64_emit32(b, 0x4e000000u | ((uint32_t)(vm & 31) << 16) | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31)); }
void a64_v_ext(A64Buf *b, int vd, int vn, int vm, int idx)
{ a64_emit32(b, 0x6e000000u | ((uint32_t)(vm & 31) << 16) | ((uint32_t)(idx & 15) << 11) | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31)); }
void a64_v_rev64_4s(A64Buf *b, int vd, int vn)
{ a64_emit32(b, 0x4ea00800u | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31)); }

void a64_ins_gpr(A64Buf *b, int esize, int vd, int idx, int rn)
{
    uint32_t imm5 = esize == 1 ? ((uint32_t)idx << 1) | 1u : esize == 2 ? ((uint32_t)idx << 2) | 2u :
                    esize == 4 ? ((uint32_t)idx << 3) | 4u : ((uint32_t)idx << 4) | 8u;
    a64_emit32(b, 0x4e001c00u | (imm5 << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(vd & 31));
}
void a64_umov_gpr(A64Buf *b, int esize, int rd, int vn, int idx)
{
    uint32_t imm5 = esize == 1 ? ((uint32_t)idx << 1) | 1u : esize == 2 ? ((uint32_t)idx << 2) | 2u :
                    esize == 4 ? ((uint32_t)idx << 3) | 4u : ((uint32_t)idx << 4) | 8u;
    a64_emit32(b, (esize == 8 ? 0x4e003c00u : 0x0e003c00u) | (imm5 << 16) | ((uint32_t)(vn & 31) << 5) | (uint32_t)(rd & 31));
}
void a64_v_xtl(A64Buf *b, int is_signed, int from, int vd, int vn)
{
    uint32_t immh = from == 1 ? 0x08u : from == 2 ? 0x10u : 0x20u;
    a64_emit32(b, (is_signed ? 0x0f00a400u : 0x2f00a400u) | (immh << 16) | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31));
}
void a64_v_xtl2(A64Buf *b, int is_signed, int from, int vd, int vn)
{
    uint32_t immh = from == 1 ? 0x08u : from == 2 ? 0x10u : 0x20u;
    a64_emit32(b, (is_signed ? 0x4f00a400u : 0x6f00a400u) | (immh << 16) | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31));
}
void a64_v_umin(A64Buf *b, int esz, int vd, int vn, int vm) { v3(b, 0x6e206c00u | ((uint32_t)esz << 22), vd, vn, vm); }
void a64_v_umax(A64Buf *b, int esz, int vd, int vn, int vm) { v3(b, 0x6e206400u | ((uint32_t)esz << 22), vd, vn, vm); }
void a64_v_smin(A64Buf *b, int esz, int vd, int vn, int vm) { v3(b, 0x4e206c00u | ((uint32_t)esz << 22), vd, vn, vm); }
void a64_v_smax(A64Buf *b, int esz, int vd, int vn, int vm) { v3(b, 0x4e206400u | ((uint32_t)esz << 22), vd, vn, vm); }
void a64_v_mul(A64Buf *b, int esz, int vd, int vn, int vm) { v3(b, 0x4e209c00u | ((uint32_t)esz << 22), vd, vn, vm); }
void a64_v_uqadd(A64Buf *b, int esz, int vd, int vn, int vm) { v3(b, 0x6e200c00u | ((uint32_t)esz << 22), vd, vn, vm); }
void a64_v_uqsub(A64Buf *b, int esz, int vd, int vn, int vm) { v3(b, 0x6e202c00u | ((uint32_t)esz << 22), vd, vn, vm); }
void a64_v_sqadd(A64Buf *b, int esz, int vd, int vn, int vm) { v3(b, 0x4e200c00u | ((uint32_t)esz << 22), vd, vn, vm); }
void a64_v_sqsub(A64Buf *b, int esz, int vd, int vn, int vm) { v3(b, 0x4e202c00u | ((uint32_t)esz << 22), vd, vn, vm); }
void a64_v_urhadd(A64Buf *b, int esz, int vd, int vn, int vm) { v3(b, 0x6e201400u | ((uint32_t)esz << 22), vd, vn, vm); }
void a64_v_dup_b(A64Buf *b, int vd, int vn, int idx) { a64_emit32(b, 0x4e010400u | ((uint32_t)(idx & 15) << 17) | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31)); }
void a64_v_dup_h(A64Buf *b, int vd, int vn, int idx) { a64_emit32(b, 0x4e020400u | ((uint32_t)(idx & 7) << 18) | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31)); }
void a64_v_dup_gpr(A64Buf *b, int esize, int vd, int rn) { a64_emit32(b, 0x4e000c00u | ((uint32_t)esize << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(vd & 31)); }
void a64_v_shl_imm(A64Buf *b, int esz, int vd, int vn, int sh)
{ a64_emit32(b, 0x4f005400u | ((uint32_t)((8 << esz) + sh) << 16) | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31)); }
void a64_v_ushr_imm(A64Buf *b, int esz, int vd, int vn, int sh)
{ a64_emit32(b, 0x6f000400u | ((uint32_t)((16 << esz) - sh) << 16) | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31)); }
void a64_v_sshr_imm(A64Buf *b, int esz, int vd, int vn, int sh)
{ a64_emit32(b, 0x4f000400u | ((uint32_t)((16 << esz) - sh) << 16) | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31)); }
void a64_fmadd_s(A64Buf *b, int dbl, int neg_mul, int neg_add, int vd, int vn, int vm, int va)
{
    uint32_t base = (dbl ? 0x1f400000u : 0x1f000000u) | (neg_add ? 0x00200000u : 0) | ((neg_mul ^ neg_add) ? 0x00008000u : 0);
    a64_emit32(b, base | ((uint32_t)(vm & 31) << 16) | ((uint32_t)(va & 31) << 10) | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31));
}
void a64_v_fneg(A64Buf *b, int dbl, int vd, int vn) { a64_emit32(b, (dbl ? 0x6ee0f800u : 0x6ea0f800u) | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31)); }
void a64_v_fmla(A64Buf *b, int dbl, int vd, int vn, int vm) { v3(b, dbl ? 0x4e60cc00u : 0x4e20cc00u, vd, vn, vm); }
void a64_v_fmls(A64Buf *b, int dbl, int vd, int vn, int vm) { v3(b, dbl ? 0x4ee0cc00u : 0x4ea0cc00u, vd, vn, vm); }
void a64_frint_s(A64Buf *b, int dbl, int mode, int vd, int vn)
{
    static const uint32_t opc[5] = { 0x1e244000u, 0x1e254000u, 0x1e24c000u, 0x1e25c000u, 0x1e27c000u };
    uint32_t base = opc[mode] | (dbl ? 0x00400000u : 0);
    a64_emit32(b, base | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31));
}
void a64_v_frint(A64Buf *b, int dbl, int mode, int vd, int vn)
{
    static const uint32_t opc[5] = { 0x4e218800u, 0x4e219800u, 0x4ea18800u, 0x4ea19800u, 0x6ea19800u };
    uint32_t base = opc[mode] | (dbl ? 0x00400000u : 0);
    a64_emit32(b, base | ((uint32_t)(vn & 31) << 5) | (uint32_t)(vd & 31));
}

void a64_ldapur(A64Buf *b, int size, int rt, int rn, int32_t simm9)
{
    uint32_t sz = ldst_size_bits(size);
    a64_emit32(b, 0x19400000u | (sz << 30) | (((uint32_t)simm9 & 0x1ffu) << 12) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31));
}
void a64_ldapurs(A64Buf *b, int size, int sf, int rt, int rn, int32_t simm9)
{
    uint32_t sz = ldst_size_bits(size);
    uint32_t opc = (size == 4 || sf) ? 2u : 3u;
    a64_emit32(b, 0x19000000u | (sz << 30) | (opc << 22) | (((uint32_t)simm9 & 0x1ffu) << 12) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31));
}
void a64_stlur(A64Buf *b, int size, int rt, int rn, int32_t simm9)
{
    uint32_t sz = ldst_size_bits(size);
    a64_emit32(b, 0x19000000u | (sz << 30) | (((uint32_t)simm9 & 0x1ffu) << 12) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31));
}

void a64_dmb_ishld(A64Buf *b) { a64_emit32(b, 0xd50339bfu); }
void a64_dmb_ishst(A64Buf *b) { a64_emit32(b, 0xd5033abfu); }
void a64_v_sshl(A64Buf *b, int esz, int vd, int vn, int vm) { v3(b, 0x4e204400u | ((uint32_t)esz << 22), vd, vn, vm); }
void a64_v_ushl(A64Buf *b, int esz, int vd, int vn, int vm) { v3(b, 0x6e204400u | ((uint32_t)esz << 22), vd, vn, vm); }
void a64_v_umull_h(A64Buf *b, int hi, int vd, int vn, int vm) { v3(b, hi ? 0x6e60c000u : 0x2e60c000u, vd, vn, vm); }
void a64_v_smull_s(A64Buf *b, int vd, int vn, int vm) { v3(b, 0x0ea0c000u, vd, vn, vm); }
void a64_v_uzp(A64Buf *b, int esz, int two, int vd, int vn, int vm) { v3(b, (two ? 0x4e005800u : 0x4e001800u) | ((uint32_t)esz << 22), vd, vn, vm); }
void a64_v_trn(A64Buf *b, int esz, int two, int vd, int vn, int vm) { v3(b, (two ? 0x4e006800u : 0x4e002800u) | ((uint32_t)esz << 22), vd, vn, vm); }
void a64_v_sqxtn_h(A64Buf *b, int hi, int vd, int vn) { v3(b, hi ? 0x4e214800u : 0x0e214800u, vd, vn, 0); }
void a64_v_sqxtun_s(A64Buf *b, int hi, int vd, int vn) { v3(b, hi ? 0x6e612800u : 0x2e612800u, vd, vn, 0); }
void a64_v_uabd(A64Buf *b, int esz, int vd, int vn, int vm) { v3(b, 0x6e207400u | ((uint32_t)esz << 22), vd, vn, vm); }
void a64_v_uaddlp(A64Buf *b, int esz, int vd, int vn) { v3(b, 0x6e202800u | ((uint32_t)esz << 22), vd, vn, 0); }
void a64_v_abs(A64Buf *b, int esz, int vd, int vn) { v3(b, 0x4e20b800u | ((uint32_t)esz << 22), vd, vn, 0); }
void a64_v_neg(A64Buf *b, int esz, int vd, int vn) { v3(b, 0x6e20b800u | ((uint32_t)esz << 22), vd, vn, 0); }
void a64_v_cmeq0(A64Buf *b, int esz, int vd, int vn) { v3(b, 0x4e209800u | ((uint32_t)esz << 22), vd, vn, 0); }
void a64_v_addp(A64Buf *b, int esz, int vd, int vn, int vm) { v3(b, 0x4e20bc00u | ((uint32_t)esz << 22), vd, vn, vm); }
void a64_v_movi_s_lsl24(A64Buf *b, int vd, unsigned imm8)
{
    a64_emit32(b, 0x4f006400u | ((uint32_t)(imm8 >> 5 & 7) << 16) | ((uint32_t)(imm8 & 31) << 5) | (uint32_t)(vd & 31));
}
void a64_v_scvtf_2d(A64Buf *b, int vd, int vn) { v3(b, 0x4e61d800u, vd, vn, 0); }
void a64_v_addv_4s(A64Buf *b, int vd, int vn) { v3(b, 0x4eb1b800u, vd, vn, 0); }
void a64_addp_d(A64Buf *b, int vd, int vn) { v3(b, 0x5ef1b800u, vd, vn, 0); }
void a64_crc32c(A64Buf *b, int size, int rd, int rn, int rm)
{
    uint32_t base = size == 1 ? 0x1ac05000u : size == 2 ? 0x1ac05400u : size == 4 ? 0x1ac05800u : 0x9ac05c00u;
    a64_emit32(b, base | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31));
}
void a64_aese(A64Buf *b, int vd, int vn) { v3(b, 0x4e284800u, vd, vn, 0); }
void a64_aesd(A64Buf *b, int vd, int vn) { v3(b, 0x4e285800u, vd, vn, 0); }
void a64_aesmc(A64Buf *b, int vd, int vn) { v3(b, 0x4e286800u, vd, vn, 0); }
void a64_aesimc(A64Buf *b, int vd, int vn) { v3(b, 0x4e287800u, vd, vn, 0); }
void a64_v_pmull_d(A64Buf *b, int hi, int vd, int vn, int vm) { v3(b, hi ? 0x4ee0e000u : 0x0ee0e000u, vd, vn, vm); }
