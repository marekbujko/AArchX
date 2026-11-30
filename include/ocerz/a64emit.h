/*
 * arm64 instruction emitter: each call appends one instruction to an A64Buf.
 */
#ifndef OCERZ_A64EMIT_H
#define OCERZ_A64EMIT_H

#include "ocerz/types.h"

enum {
    A64_EQ = 0, A64_NE = 1, A64_CS = 2, A64_CC = 3,
    A64_MI = 4, A64_PL = 5, A64_VS = 6, A64_VC = 7,
    A64_HI = 8, A64_LS = 9, A64_GE = 10, A64_LT = 11,
    A64_GT = 12, A64_LE = 13, A64_AL = 14, A64_NV = 15,
};

#define A64_INV(cc) ((cc) ^ 1)
#define A64_ZR 31

typedef struct A64Buf {
    uint32_t *start;
    uint32_t *p;
    uint32_t *end;
    int overflow;

    uint32_t sink;
} A64Buf;

extern uint64_t a64_reloc_lo, a64_reloc_hi;
extern void (*a64_reloc_imm)(A64Buf *b, int rd, uint64_t v);

void a64_emit32(A64Buf *b, uint32_t w);
uint32_t *a64_label(A64Buf *b);

void a64_movz(A64Buf *b, int rd, uint16_t imm, int hw);
void a64_movk(A64Buf *b, int rd, uint16_t imm, int hw);
void a64_movn(A64Buf *b, int rd, uint16_t imm, int hw);
void a64_mov_imm64(A64Buf *b, int rd, uint64_t v);
void a64_mov_reg(A64Buf *b, int sf, int rd, int rm);

int a64_try_and_imm(A64Buf *b, int sf, int rd, int rn, uint64_t imm);
int a64_try_ands_imm(A64Buf *b, int sf, int rd, int rn, uint64_t imm);
int a64_try_orr_imm(A64Buf *b, int sf, int rd, int rn, uint64_t imm);
int a64_try_eor_imm(A64Buf *b, int sf, int rd, int rn, uint64_t imm);

void a64_ldr(A64Buf *b, int size, int rt, int rn, uint32_t off);
void a64_str(A64Buf *b, int size, int rt, int rn, uint32_t off);
void a64_ldr_post64(A64Buf *b, int rt, int rn, int imm);
void a64_str_pre64(A64Buf *b, int rt, int rn, int imm);
void a64_ldr_regoff(A64Buf *b, int size, int rt, int rn, int rm, int scaled);
void a64_ldr_v_regoff(A64Buf *b, int size, int vt, int rn, int rm, int scaled);
void a64_str_v_regoff(A64Buf *b, int size, int vt, int rn, int rm, int scaled);
void a64_str_regoff(A64Buf *b, int size, int rt, int rn, int rm, int scaled);
void a64_ldr_regoff_uxtw(A64Buf *b, int size, int rt, int rn, int rm);
void a64_str_regoff_uxtw(A64Buf *b, int size, int rt, int rn, int rm);
void a64_ldar(A64Buf *b, int size, int rt, int rn);
void a64_stlr(A64Buf *b, int size, int rt, int rn);
void a64_ldapr(A64Buf *b, int size, int rt, int rn);
void a64_ldapur(A64Buf *b, int size, int rt, int rn, int32_t simm9);
void a64_ldapurs(A64Buf *b, int size, int sf, int rt, int rn, int32_t simm9);
void a64_stlur(A64Buf *b, int size, int rt, int rn, int32_t simm9);
void a64_dmb_ish(A64Buf *b);
void a64_dmb_ishld(A64Buf *b);
void a64_dmb_ishst(A64Buf *b);
void a64_ldrsb(A64Buf *b, int sf, int rt, int rn, uint32_t off);
void a64_ldrsh(A64Buf *b, int sf, int rt, int rn, uint32_t off);
void a64_ldrsw(A64Buf *b, int rt, int rn, uint32_t off);

void a64_add_imm(A64Buf *b, int sf, int rd, int rn, uint32_t imm12);
void a64_sub_imm(A64Buf *b, int sf, int rd, int rn, uint32_t imm12);
void a64_adds_imm(A64Buf *b, int sf, int rd, int rn, uint32_t imm12);
void a64_subs_imm(A64Buf *b, int sf, int rd, int rn, uint32_t imm12);

void a64_add_reg(A64Buf *b, int sf, int rd, int rn, int rm, int lsl);
void a64_adds_reg(A64Buf *b, int sf, int rd, int rn, int rm, int lsl);
void a64_sub_reg(A64Buf *b, int sf, int rd, int rn, int rm, int lsl);
void a64_subs_reg(A64Buf *b, int sf, int rd, int rn, int rm, int lsl);
void a64_add_ext_uxtw(A64Buf *b, int rd, int rn, int rm, int shift);
void a64_adcs_reg(A64Buf *b, int sf, int rd, int rn, int rm);
void a64_sbcs_reg(A64Buf *b, int sf, int rd, int rn, int rm);

void a64_and_reg(A64Buf *b, int sf, int rd, int rn, int rm, int lsl);
void a64_ands_reg(A64Buf *b, int sf, int rd, int rn, int rm, int lsl);
void a64_orr_reg(A64Buf *b, int sf, int rd, int rn, int rm, int lsl);
void a64_orn_reg(A64Buf *b, int sf, int rd, int rn, int rm, int lsl);
void a64_eor_reg(A64Buf *b, int sf, int rd, int rn, int rm, int lsl);
void a64_bic_reg(A64Buf *b, int sf, int rd, int rn, int rm, int lsl);

void a64_lslv(A64Buf *b, int sf, int rd, int rn, int rm);
void a64_rorv(A64Buf *b, int sf, int rd, int rn, int rm);
void a64_udiv(A64Buf *b, int sf, int rd, int rn, int rm);
void a64_sdiv(A64Buf *b, int sf, int rd, int rn, int rm);
void a64_msub(A64Buf *b, int sf, int rd, int rn, int rm, int ra);
void a64_extr(A64Buf *b, int sf, int rd, int rn, int rm, int lsb);
void a64_lsrv(A64Buf *b, int sf, int rd, int rn, int rm);
void a64_asrv(A64Buf *b, int sf, int rd, int rn, int rm);

void a64_ubfm(A64Buf *b, int sf, int rd, int rn, int immr, int imms);
void a64_sbfm(A64Buf *b, int sf, int rd, int rn, int immr, int imms);
void a64_bfm(A64Buf *b, int sf, int rd, int rn, int immr, int imms);
void a64_ubfx(A64Buf *b, int sf, int rd, int rn, int lsb, int width);
void a64_sbfx(A64Buf *b, int sf, int rd, int rn, int lsb, int width);
void a64_bfi(A64Buf *b, int sf, int rd, int rn, int lsb, int width);
void a64_lsl_imm(A64Buf *b, int sf, int rd, int rn, int sh);
void a64_lsr_imm(A64Buf *b, int sf, int rd, int rn, int sh);
void a64_asr_imm(A64Buf *b, int sf, int rd, int rn, int sh);
void a64_uxtb(A64Buf *b, int rd, int rn);
void a64_uxth(A64Buf *b, int rd, int rn);
void a64_sxtb(A64Buf *b, int sf, int rd, int rn);
void a64_sxth(A64Buf *b, int sf, int rd, int rn);
void a64_sxtw(A64Buf *b, int rd, int rn);

void a64_cset(A64Buf *b, int rd, int cond);
void a64_csetm(A64Buf *b, int rd, int cond);
void a64_csel(A64Buf *b, int sf, int rd, int rn, int rm, int cond);
void a64_csinc(A64Buf *b, int sf, int rd, int rn, int rm, int cond);
void a64_csneg(A64Buf *b, int sf, int rd, int rn, int rm, int cond);

void a64_mul(A64Buf *b, int sf, int rd, int rn, int rm);
void a64_umulh(A64Buf *b, int rd, int rn, int rm);
void a64_smulh(A64Buf *b, int rd, int rn, int rm);
void a64_rev(A64Buf *b, int sf, int rd, int rn);

void a64_b(A64Buf *b, int32_t off_words);
void a64_bcond(A64Buf *b, int cond, int32_t off_words);
void a64_cbz(A64Buf *b, int sf, int rt, int32_t off_words);
void a64_cbnz(A64Buf *b, int sf, int rt, int32_t off_words);
void a64_tbz(A64Buf *b, int rt, int bit, int32_t off_words);
void a64_tbnz(A64Buf *b, int rt, int bit, int32_t off_words);
void a64_patch_b(uint32_t *at, uint32_t *target);

int a64_try_patch_b(uint32_t *at, uint32_t *target);
void a64_patch_bcond(uint32_t *at, uint32_t *target);
void a64_patch_cbz(uint32_t *at, uint32_t *target);
void a64_patch_tbz(uint32_t *at, uint32_t *target);
int a64_try_patch_tbz(uint32_t *at, uint32_t *target);
/* a short branch was asked to reach further than it can; a word in reach of a test-bit branch that goes on to target */
extern int a64_range_bad;
extern uint32_t *(*a64_tbz_island)(uint32_t *at, uint32_t *target);
void a64_ret(A64Buf *b);
void a64_br(A64Buf *b, int rn);
void a64_blr(A64Buf *b, int rn);

void a64_stp_pre(A64Buf *b, int rt, int rt2, int rn, int imm);
void a64_ldp_post(A64Buf *b, int rt, int rt2, int rn, int imm);
void a64_stp_off(A64Buf *b, int rt, int rt2, int rn, int imm);
void a64_ldp_off(A64Buf *b, int rt, int rt2, int rn, int imm);
void a64_stp_d_pre(A64Buf *b, int dt, int dt2, int rn, int imm);
void a64_ldp_d_post(A64Buf *b, int dt, int dt2, int rn, int imm);
void a64_stp_q_pre(A64Buf *b, int qt, int qt2, int rn, int imm);
void a64_ldp_q_post(A64Buf *b, int qt, int qt2, int rn, int imm);
void a64_stp_q_off(A64Buf *b, int qt, int qt2, int rn, int imm);
void a64_ldp_q_off(A64Buf *b, int qt, int qt2, int rn, int imm);

void a64_ldr_v(A64Buf *b, int size, int vt, int rn, uint32_t off);
void a64_str_v(A64Buf *b, int size, int vt, int rn, uint32_t off);
void a64_ldur(A64Buf *b, int size, int rt, int rn, int32_t simm9);
void a64_stur(A64Buf *b, int size, int rt, int rn, int32_t simm9);
void a64_ldur_v(A64Buf *b, int size, int vt, int rn, int32_t simm9);
void a64_stur_v(A64Buf *b, int size, int vt, int rn, int32_t simm9);
void a64_fadd_s(A64Buf *b, int dbl, int vd, int vn, int vm);
void a64_fsub_s(A64Buf *b, int dbl, int vd, int vn, int vm);
void a64_fmul_s(A64Buf *b, int dbl, int vd, int vn, int vm);
void a64_fdiv_s(A64Buf *b, int dbl, int vd, int vn, int vm);
void a64_fmax_s(A64Buf *b, int dbl, int vd, int vn, int vm);
void a64_fmin_s(A64Buf *b, int dbl, int vd, int vn, int vm);
void a64_fsqrt_s(A64Buf *b, int dbl, int vd, int vn);
void a64_fmov_d_d(A64Buf *b, int vd, int vn);
void a64_fmov_s_s(A64Buf *b, int vd, int vn);
void a64_fcmp(A64Buf *b, int dbl, int vn, int vm);
void a64_fcvt_d2s(A64Buf *b, int vd, int vn);
void a64_fcvt_s2d(A64Buf *b, int vd, int vn);
void a64_fcvtzs(A64Buf *b, int sf, int dbl, int rd, int vn);
void a64_fcvtns(A64Buf *b, int sf, int dbl, int rd, int vn);
void a64_fcvtps(A64Buf *b, int sf, int dbl, int rd, int vn);
void a64_fcvtms(A64Buf *b, int sf, int dbl, int rd, int vn);
void a64_fcmp_zero(A64Buf *b, int dbl, int vn);
void a64_scvtf(A64Buf *b, int sf, int dbl, int vd, int rn);
void a64_fmov_x_from_v(A64Buf *b, int sf, int rd, int vn);
void a64_fmov_v_from_x(A64Buf *b, int sf, int vd, int rn);
void a64_v_fadd(A64Buf *b, int dbl, int vd, int vn, int vm);
void a64_v_fsub(A64Buf *b, int dbl, int vd, int vn, int vm);
void a64_v_fmul(A64Buf *b, int dbl, int vd, int vn, int vm);
void a64_v_fdiv(A64Buf *b, int dbl, int vd, int vn, int vm);
void a64_v_fmax(A64Buf *b, int dbl, int vd, int vn, int vm);
void a64_v_fmin(A64Buf *b, int dbl, int vd, int vn, int vm);
void a64_v_fsqrt(A64Buf *b, int dbl, int vd, int vn);
void a64_v_and(A64Buf *b, int vd, int vn, int vm);
void a64_v_orr(A64Buf *b, int vd, int vn, int vm);
void a64_v_eor(A64Buf *b, int vd, int vn, int vm);
void a64_v_bic(A64Buf *b, int vd, int vn, int vm);
void a64_v_mov(A64Buf *b, int vd, int vn);
void a64_v_add(A64Buf *b, int esz, int vd, int vn, int vm);
void a64_v_sub(A64Buf *b, int esz, int vd, int vn, int vm);
void a64_v_zero(A64Buf *b, int vd);
void a64_ins_d_x(A64Buf *b, int vd, int idx, int rn);
void a64_umov_x_d(A64Buf *b, int rd, int vn, int idx);
void a64_ins_d_d(A64Buf *b, int vd, int i1, int vn, int i2);
void a64_ins_s_s(A64Buf *b, int vd, int i1, int vn, int i2);
void a64_v_fcvtl(A64Buf *b, int vd, int vn);
void a64_v_fcvtn(A64Buf *b, int vd, int vn);
void a64_v_scvtf_4s(A64Buf *b, int vd, int vn);
void a64_v_fcvtzs_4s(A64Buf *b, int vd, int vn);
void a64_v_fcvtzs_2d(A64Buf *b, int vd, int vn);
void a64_v_faddp(A64Buf *b, int dbl, int vd, int vn, int vm);
void a64_v_tbl2(A64Buf *b, int vd, int vn, int vm);
void a64_v_fcvtl2(A64Buf *b, int vd, int vn);
void a64_v_cmeq(A64Buf *b, int esz, int vd, int vn, int vm);
void a64_v_cmgt(A64Buf *b, int esz, int vd, int vn, int vm);
void a64_v_dup_d(A64Buf *b, int vd, int vn, int idx);
void a64_v_dup_s(A64Buf *b, int vd, int vn, int idx);
void a64_v_zip1(A64Buf *b, int esz, int vd, int vn, int vm);
void a64_v_zip2(A64Buf *b, int esz, int vd, int vn, int vm);
void a64_v_uzp1(A64Buf *b, int esz, int vd, int vn, int vm);
void a64_v_uzp2(A64Buf *b, int esz, int vd, int vn, int vm);
void a64_v_bsl(A64Buf *b, int vd, int vn, int vm);
void a64_v_sshr_2d(A64Buf *b, int vd, int vn, int sh);
void a64_ins_gpr(A64Buf *b, int esize, int vd, int idx, int rn);
void a64_umov_gpr(A64Buf *b, int esize, int rd, int vn, int idx);
void a64_v_xtl(A64Buf *b, int is_signed, int from, int vd, int vn);
void a64_frint_s(A64Buf *b, int dbl, int mode, int vd, int vn);
void a64_v_frint(A64Buf *b, int dbl, int mode, int vd, int vn);
void a64_v_tbl1(A64Buf *b, int vd, int vn, int vm);
void a64_v_ext(A64Buf *b, int vd, int vn, int vm, int idx);
void a64_v_rev64_4s(A64Buf *b, int vd, int vn);
void a64_ldop_al(A64Buf *b, int size, int opc, int rs, int rt, int rn);
void a64_swpal(A64Buf *b, int size, int rs, int rt, int rn);
void a64_casal(A64Buf *b, int size, int rs, int rt, int rn);
void a64_caspal(A64Buf *b, int rs, int rt, int rn);
void a64_neg_reg(A64Buf *b, int sf, int rd, int rm);
void a64_mvn_reg(A64Buf *b, int sf, int rd, int rm);
void a64_rbit(A64Buf *b, int sf, int rd, int rn);
void a64_clz(A64Buf *b, int sf, int rd, int rn);
void a64_v_sshr_16b(A64Buf *b, int vd, int vn, int sh);
void a64_v_addp_16b(A64Buf *b, int vd, int vn, int vm);
void a64_umov_w_h(A64Buf *b, int rd, int vn, int idx);
void a64_umov_w_b(A64Buf *b, int rd, int vn, int idx);
void a64_v_cnt_8b(A64Buf *b, int vd, int vn);
void a64_addv_b_8b(A64Buf *b, int vd, int vn);
void a64_v_sshr_4s(A64Buf *b, int vd, int vn, int sh);
void a64_v_fcmeq(A64Buf *b, int dbl, int vd, int vn, int vm);
void a64_v_uminv_4s(A64Buf *b, int vd, int vn);
void a64_v_umaxv_4s(A64Buf *b, int vd, int vn);
void a64_v_bit(A64Buf *b, int vd, int vn, int vm);
void a64_v_bif(A64Buf *b, int vd, int vn, int vm);
void a64_fmaxv_4s(A64Buf *b, int vd, int vn);
void a64_fmaxp_d(A64Buf *b, int dd, int vn);
void a64_v_fcmgt(A64Buf *b, int dbl, int vd, int vn, int vm);
void a64_v_fcmge(A64Buf *b, int dbl, int vd, int vn, int vm);
void a64_fcmeq_s(A64Buf *b, int dbl, int vd, int vn, int vm);
void a64_fcmgt_s(A64Buf *b, int dbl, int vd, int vn, int vm);
void a64_fcmge_s(A64Buf *b, int dbl, int vd, int vn, int vm);
void a64_v_not(A64Buf *b, int vd, int vn);
void a64_fcsel(A64Buf *b, int dbl, int vd, int vn, int vm, int cond);
void a64_v_smull_h(A64Buf *b, int hi, int vd, int vn, int vm);
void a64_v_umull_s(A64Buf *b, int vd, int vn, int vm);
void a64_v_addp_4s(A64Buf *b, int vd, int vn, int vm);
void a64_v_sqxtn_s(A64Buf *b, int hi, int vd, int vn);
void a64_v_sqxtun_h(A64Buf *b, int hi, int vd, int vn);
void a64_v_rshrn_s15(A64Buf *b, int hi, int vd, int vn);
void a64_ins_h_h(A64Buf *b, int vd, int i1, int vn, int i2);
void a64_v_xtn(A64Buf *b, int esz, int vd, int vn);
void a64_v_xtl2(A64Buf *b, int is_signed, int from, int vd, int vn);
void a64_v_umin(A64Buf *b, int esz, int vd, int vn, int vm);
void a64_v_umax(A64Buf *b, int esz, int vd, int vn, int vm);
void a64_v_smin(A64Buf *b, int esz, int vd, int vn, int vm);
void a64_v_smax(A64Buf *b, int esz, int vd, int vn, int vm);
void a64_v_mul(A64Buf *b, int esz, int vd, int vn, int vm);
void a64_v_uqadd(A64Buf *b, int esz, int vd, int vn, int vm);
void a64_v_uqsub(A64Buf *b, int esz, int vd, int vn, int vm);
void a64_v_sqadd(A64Buf *b, int esz, int vd, int vn, int vm);
void a64_v_sqsub(A64Buf *b, int esz, int vd, int vn, int vm);
void a64_v_urhadd(A64Buf *b, int esz, int vd, int vn, int vm);
void a64_v_dup_b(A64Buf *b, int vd, int vn, int idx);
void a64_v_dup_h(A64Buf *b, int vd, int vn, int idx);
void a64_v_dup_gpr(A64Buf *b, int esize, int vd, int rn);
void a64_v_shl_imm(A64Buf *b, int esz, int vd, int vn, int sh);
void a64_v_ushr_imm(A64Buf *b, int esz, int vd, int vn, int sh);
void a64_v_sshr_imm(A64Buf *b, int esz, int vd, int vn, int sh);
void a64_v_fneg(A64Buf *b, int dbl, int vd, int vn);
void a64_fmadd_s(A64Buf *b, int dbl, int neg_mul, int neg_add, int vd, int vn, int vm, int va);
void a64_v_fmla(A64Buf *b, int dbl, int vd, int vn, int vm);
void a64_v_fmls(A64Buf *b, int dbl, int vd, int vn, int vm);
void a64_cmn_imm(A64Buf *b, int sf, int rn, int imm12);
void a64_ccmn_imm(A64Buf *b, int sf, int rn, int imm5, int nzcv, int cond);
void a64_ccmp_imm(A64Buf *b, int sf, int rn, int imm5, int nzcv, int cond);
void a64_ccmp_reg(A64Buf *b, int sf, int rn, int rm, int nzcv, int cond);
void a64_subs_imm_sh12(A64Buf *b, int sf, int rd, int rn, uint32_t imm12);
void a64_cmp_ext_sxtw(A64Buf *b, int rn, int rm);

void a64_v_sshl(A64Buf *b, int esz, int vd, int vn, int vm);
void a64_v_ushl(A64Buf *b, int esz, int vd, int vn, int vm);
void a64_v_umull_h(A64Buf *b, int hi, int vd, int vn, int vm);
void a64_v_smull_s(A64Buf *b, int vd, int vn, int vm);
void a64_v_uzp(A64Buf *b, int esz, int two, int vd, int vn, int vm);
void a64_v_trn(A64Buf *b, int esz, int two, int vd, int vn, int vm);
void a64_v_sqxtn_h(A64Buf *b, int hi, int vd, int vn);
void a64_v_sqxtun_s(A64Buf *b, int hi, int vd, int vn);
void a64_v_uabd(A64Buf *b, int esz, int vd, int vn, int vm);
void a64_v_uaddlp(A64Buf *b, int esz, int vd, int vn);
void a64_v_abs(A64Buf *b, int esz, int vd, int vn);
void a64_v_neg(A64Buf *b, int esz, int vd, int vn);
void a64_v_cmeq0(A64Buf *b, int esz, int vd, int vn);
void a64_v_addp(A64Buf *b, int esz, int vd, int vn, int vm);
void a64_v_movi_s_lsl24(A64Buf *b, int vd, unsigned imm8);
void a64_v_scvtf_2d(A64Buf *b, int vd, int vn);
void a64_v_addv_4s(A64Buf *b, int vd, int vn);
void a64_addp_d(A64Buf *b, int vd, int vn);
void a64_crc32c(A64Buf *b, int size, int rd, int rn, int rm);

void a64_aese(A64Buf *b, int vd, int vn);
void a64_aesd(A64Buf *b, int vd, int vn);
void a64_aesmc(A64Buf *b, int vd, int vn);
void a64_aesimc(A64Buf *b, int vd, int vn);
void a64_v_pmull_d(A64Buf *b, int hi, int vd, int vn, int vm);

#endif
