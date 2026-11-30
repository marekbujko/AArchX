/*
 * Synthesized x86_64 system libraries for native mode.
 *
 * A guest that links /usr/lib/libSystem.B.dylib or CoreFoundation expects to
 * find an x86_64 Mach-O there.  On a machine with no Intel system libraries
 * left there is none, so ocerz builds one: a real Mach-O, header and load
 * commands and segments and an export trie, assembled in memory rather than
 * read off disk.  The loader cannot tell the difference, because it already
 * works out of a host buffer - map_segments memcpys segment contents out of
 * DynImage.slice, and the trie walker reads that same buffer - so a synthesized
 * image flows through mapping, import resolution, dlopen and dladdr unchanged.
 * That is the point of doing it this way rather than special-casing the
 * resolvers.  What a library exports is read from its file in the API database
 * (apidb.h) rather than compiled in, so ocerz_vdylib_have answers yes exactly
 * for the install names that have a file, and the builder treats every library
 * alike, however many exports its file declares.
 *
 * Every function export is twelve bytes of real x86 in the image's own __TEXT:
 *
 *     41 bb <id32>        mov r11d, <export id>
 *     ff 25 <rel32>       jmp qword [rip + rel32]
 *
 * where the slot the jump reads lives in __DATA and holds one address for the
 * whole process, OCERZ_DYLDAPI_LO + OCERZ_BRIDGE_OFF, inside the trap window
 * the decoder, the JIT and the interpreter already watch for.  So a call into
 * a virtual framework needs no new instruction, no new range check and no
 * widened window: the guest jumps to an address that traps, and r11 says which
 * export it was.  The slot is written at build time and never relocated, since
 * the trap address is a constant and the jump is rip-relative, so a synthesized
 * image needs no fixups at all.
 *
 * An export id is the library's position among the database's files in its top
 * twelve bits and the export's index in that file in the low twenty, so the
 * same database gives the same export the same id and the same stub bytes in
 * every process, whichever library a guest happens to load first.  The
 * dispatcher hands the call to src/bridge.c, which performs it for real when
 * the export has a descriptor and names the export and stops when it does not.
 *
 * Not every export is a stub.  A var record, such as the ___stack_chk_guard
 * canary a stack-protected program reads in every function prologue, is a slot
 * in __DATA holding its value, and the export trie points straight at it.
 *
 * And not every data export is a slot.  A CFSTR literal the compiler lays down
 * in the guest's own image carries the address of
 * ___CFConstantStringClassReference as its isa, and a guest hands
 * &kCFTypeArrayCallBacks to a CoreFoundation that may compare it with the
 * address of its own; a copy in __DATA would be a second object at a second
 * address that the native framework does not recognize.  So a data record's
 * export is the host's variable itself: an absolute export trie entry whose
 * value is the address ocerz_bridge_host_symbol finds for the record's host
 * symbol in the library the image stands for.  Native mode runs in an identity address map, so that host
 * address is already a valid guest address, and the loader binds the guest's
 * GOT entry or isa word straight to it.  A name the host does not have is left
 * out of the trie, so a guest importing it fails to bind and says which name it
 * wanted instead of running with a reference to address zero.
 *
 * ocerz_vdylib_image resolves native data through ocerz_bridge_host_symbol;
 * ocerz_vdylib_image_with takes the lookup as an argument, which is how an
 * image is built and checked against addresses the host does not have.
 * ocerz_vdylib_export_name turns an export id back into the library and symbol
 * it was minted for, the same pair the dispatcher hands the bridge.
 *
 * Translated code need not trap at all.  The JIT recognizes a block ending in
 * a stub's two instructions and calls ocerz_vdylib_fastcall from inside the
 * block instead (src/jit.c), with every guest register already in the cpu.  It
 * performs the crossing ocerz_vdylib_dispatch performs, with rip set to the
 * trap address first so that anything reading the cpu mid-crossing sees what
 * the trap path shows it, and answers zero when the crossing returned the way a
 * function returns, so translated code may run the ret itself, or the step
 * code plus one when the dispatcher has to take over.
 * ocerz_vdylib_xmm_contract tells the translator which xmm registers an
 * export's crossing reads and which it writes, or answers zero when the export
 * promises every register back or has no signature to go by.
 * ocerz_vdylib_trap_only names the exports translated code must not call from
 * inside a block at all: fork and vfork, whose child starts life without the
 * parent's translations and would return into a block that is gone.  Their
 * stubs are left to trap, so the child comes back through the dispatcher.
 * ocerz_vdylib_leaf answers, for an export id, the routine in src/leaf.s that
 * does the export's work with the guest's registers in place, or null.  It
 * answers only for a libSystem export whose record is still the plain function
 * the routine stands in for, same host symbol and same signature, so an
 * override that turns strlen into anything else also turns the routine off.
 * The limit it fills in is zero for a routine that only reads.  For one that
 * writes guest memory it is the largest third argument the routine is meant
 * for: past it the host's own memmove or memset is worth its crossing, and the
 * translator has to treat the call as one that may have rewritten code.
 * ocerz_vdylib_postfork_child puts the image builder's lock back to its initial
 * state in a fork child.
 *
 * Some x86 code guest code calls belongs to no library: a native block the
 * guest holds has an invoke word, and it has to be x86 code the guest can call
 * through.  ocerz_vdylib_trampoline answers the guest address of such a
 * trampoline, a stub of the same twelve bytes as an export's, in one page of
 * guest memory written the first time any is asked for and read-only and
 * executable after that.  Its id carries the last library ordinal, which no
 * database file may have, and the index of a handler ocerz keeps for itself,
 * so the dispatcher, the fast call and the xmm contract treat it as they treat
 * a special export, and ocerz_vdylib_export_name names it as a library called
 * ocerz.  OCERZ_VDYLIB_TRAMP_BLOCK_INVOKE is the one that calls a native block,
 * OCERZ_VDYLIB_TRAMP_NATIVE_IMP the one every thunk for a native Objective-C
 * implementation jumps to, and OCERZ_VDYLIB_TRAMP_NATIVE_FN the one every thunk
 * for a native C function jumps to, each with the thunk's number in r10.
 */
#ifndef OCERZ_VDYLIB_H
#define OCERZ_VDYLIB_H

#include "ocerz/types.h"
#include "ocerz/cpu.h"

#define OCERZ_BRIDGE_UNIMPL_EXIT 72

struct OcerzVM;

typedef void *(*OcerzVdylibHostSym)(const char *install_name, const char *host_sym);

int ocerz_vdylib_have(const char *install_name);
uint8_t *ocerz_vdylib_image(const char *install_name, size_t *len_out);
uint8_t *ocerz_vdylib_image_with(const char *install_name, OcerzVdylibHostSym host_sym,
                                 size_t *len_out);
int ocerz_vdylib_export_name(uint64_t id, const char **lib_out, const char **sym_out);
int ocerz_vdylib_dispatch(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_vdylib_fastcall(struct OcerzVM *vm, OcerzCPU *cpu);
/* For OCERZ_BRIDGESTAT: the crossings made from inside a translated block, and those the trap made. */
void ocerz_vdylib_ways(uint64_t *in_block, uint64_t *trapped);
int ocerz_vdylib_xmm_contract(uint64_t id, uint16_t *in, uint16_t *out);
int ocerz_vdylib_trap_only(uint64_t id);
const void *ocerz_vdylib_leaf(uint64_t id, uint64_t *rdx_limit);
void ocerz_vdylib_postfork_child(void);

enum {
    OCERZ_VDYLIB_TRAMP_BLOCK_INVOKE = 0,
    OCERZ_VDYLIB_TRAMP_NATIVE_IMP = 1,
    OCERZ_VDYLIB_TRAMP_NATIVE_FN = 2,
    OCERZ_VDYLIB_TRAMP_OBJC_EH_FALSE = 3,
    OCERZ_VDYLIB_TRAMP_OBJC_EH_DO_CATCH = 4,
    OCERZ_VDYLIB_TRAMP_OBJC_EH_DESTROY = 5,
    OCERZ_VDYLIB_TRAMP_OBJC_EH_TERMINATE = 6,
};
uint64_t ocerz_vdylib_trampoline(unsigned which);
void ocerz_vdylib_late_fill(const char *install_name, uint64_t (*slot_of)(void *ctx, const char *export_name),
                           void *ctx);

#endif
