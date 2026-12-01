/*
 * Objective-C messages and formatted output from x86 guests, crossed into the
 * host's native arm64 runtime.
 *
 * In native mode an Intel program's imports from libobjc and Foundation bind to
 * synthesized images like every other system import, and the exports that no
 * fixed signature can describe are specials answered here: the objc_msgSend
 * family, objc_setUncaughtExceptionHandler, NSLog, the printf family and
 * CoreFoundation's two format functions.  The classes, categories and protocols
 * a guest image defines are made the native runtime's own here too.
 * src/objcbridge.c says how sends and formats work and src/objcclass.c how
 * definitions do; this header is the contract with the rest of ocerz.
 *
 * ---- selectors ----
 * A guest image's __objc_selrefs entries point at the image's own selector
 * strings, and a guest compares selectors by address, so every entry has to
 * hold the native runtime's canonical SEL before guest code runs.
 * ocerz_objcbridge_fix_selrefs does that for one mapped image: mh is the
 * image's mach header as the host sees it and slide what the loader added to
 * its addresses.  Every 8-byte entry of a __objc_selrefs section in a segment
 * whose name starts with __DATA becomes sel_registerName of the string it
 * points at, and the selector word at offset 8 of every 16-byte entry of a
 * __objc_msgrefs section is rewritten the same way, the implementation word
 * beside it left as it was bound.  The answer is the number of words
 * rewritten, or -1 when an image has entries and the host runtime has no
 * sel_registerName.  The loader calls it in native mode for the main image and
 * for every guest dylib after that image's fixups.
 *
 * ---- the uncaught-exception wall ----
 * ocerz_objcbridge_install_uncaught installs ocerz's own native uncaught
 * Objective-C exception handler, once per process, in front of whichever one
 * the native frameworks installed.  The loader calls it in native mode once a
 * guest links libobjc, before guest code runs.
 *
 * ---- type encodings ----
 * ocerz_objc_notation turns a native method type encoding, as
 * method_getTypeEncoding gives it, into the ABI notation of abi.h.  It returns
 * OCERZ_OBJC_OK and writes the notation, the argument count and two bit masks
 * of the argument positions that are blocks (@?) and function pointers (^?), or
 * returns one of the refusals below, which ocerz_objc_refusal names in words.
 *
 * ---- formats ----
 * ocerz_objc_format_classes reads a format string in one of the dialects below
 * and writes one class per argument it consumes, in order: i for an int-sized
 * integer, l for a long-sized one, L for a word whose value is printed rather
 * than followed (%p), p for a pointer that is followed, d for a double.  It
 * returns how many it wrote, or -1 with *why saying which conversion it
 * refuses.  OCERZ_OBJC_FMT_TYPES reads an Objective-C type list instead, one
 * pointer per type, the shape -encodeValuesOfObjCTypes: takes.
 *
 * ocerz_objc_variadic answers whether a selector is one of the Foundation
 * methods declared with an ellipsis, and which argument, counting self as 0,
 * describes what follows.
 *
 * ---- guest classes ----
 * ocerz_objcbridge_define_images defines a set of images at once, as dyld hands
 * the runtime every image a launch or a dlopen brings: the protocols of all of
 * them, then their classes in one order by superclass across the set, then
 * their categories.  Two libraries that link each other, as Photoshop's do,
 * can each subclass or extend a class of the other, which one image at a time
 * cannot define in any order.  Every image in the set must have had its fixups
 * and selector pass.  ocerz_objcbridge_define_image is the set of one.
 *
 * ocerz_objcbridge_define_image defines, in the native runtime, every
 * protocol, class and category of one mapped image, mh and slide as for
 * ocerz_objcbridge_fix_selrefs, whose pass must already have run over it.  The
 * sections are __objc_protolist, __objc_protorefs, __objc_classlist,
 * __objc_catlist, __objc_catlist2, __objc_nlclslist, __objc_nlcatlist and
 * __objc_imageinfo in any segment whose name starts with __DATA.  Every guest
 * class keeps its address; every method implementation native code reaches is
 * a callback slot bound to the guest's function, or ocerz_objcbridge_dead_imp
 * for a method whose types do not cross or for which the bank had no slot, and
 * that function stops the process naming the method when native code calls it
 * (a guest send reaches the guest's function through
 * ocerz_objcbridge_dead_guest_imp, which answers 0 for a method not buried); every
 * __objc_protorefs word holds a native protocol afterwards; and the image's
 * +load methods are queued.  The answer is the number of class and category
 * list entries, or 0 for an image with none of those sections or one defined
 * before.  A class or category that cannot be defined - a superclass or
 * category class that is a guest class not defined yet, a chain of superclasses
 * that loops, a list ocerz cannot read - stops the process with
 * OCERZ_BRIDGE_UNIMPL_EXIT and a line naming it.  A class with a null
 * superclass and no root flag is left out with a log line, and a Swift class
 * whose metadata its runtime completes first waits until that runtime
 * registers it (src/objcclass.c).  The loader calls
 * it in native mode for every guest dylib and the main image, right after
 * ocerz_objcbridge_fix_selrefs, dependencies before the images that load them.
 *
 * ocerz_objcbridge_run_loads runs every queued +load, in queue order, as guest
 * code on the calling thread below stack_top, inside a native autorelease pool,
 * and answers how many ran; the queue is empty afterwards.  The loader calls it
 * in native mode once, after the guest's thread state is set up and before
 * main.  ocerz_objcbridge_run_image_loads runs, the same way, only the queued
 * +load methods that defining the image at mh queued, and leaves the rest
 * queued; a dlopen calls it for each image it loaded, just before that image's
 * initializers.  ocerz_objcbridge_is_defined answers whether ocerz defined a
 * guest class at that address.
 *
 * ---- implementations the guest holds ----
 * The runtime hands out IMPs: method_setImplementation and class_replaceMethod
 * answer the implementation they displaced, method_getImplementation,
 * class_getMethodImplementation, -methodForSelector: and
 * +instanceMethodForSelector: the one in place.  A guest keeps such a pointer
 * and calls it, which is how every method swap that chains to the original
 * works: Chromium replaces +[NSObject allocWithZone:] and calls the one it
 * displaced on every allocation.  A native IMP is arm64 code, so handing its
 * address to x86 code is handing it a jump into the wrong instruction set.
 * ocerz_objc_imp_for_guest answers what the guest may call instead.  An IMP
 * that is one of ocerz's callback slots is the guest's own function wearing a
 * trampoline, and the answer is that function.  Any other is given a thunk: a
 * few bytes of x86 in a page of guest memory that load the thunk's number into
 * r10, which no calling convention a method uses reads, and jump to the one
 * trampoline ocerz_objc_imp_trap answers.  That trap is a message send in every
 * respect but its last step, which calls the native IMP where a send would call
 * objc_msgSend, so the receiver's class and the selector choose the signature
 * exactly as they do for a send, with the type encoding the thunk was made with
 * standing in when the class no longer answers the selector.  One native IMP
 * has one thunk for the life of the process, and the pages are written whole
 * before anything runs from them, so no page the guest executes is ever written
 * again.  ocerz_objc_imp_from_guest is the way back: a guest that hands a
 * thunk to the runtime, putting an implementation back where it found it, hands
 * over the native IMP the thunk stands for and not a trampoline onto a thunk.
 *
 * ---- guest layouts ----
 * The readers take guest addresses and read the LP64 layouts both
 * architectures share.  ocerz_objc_read_class splits a class_t into its words,
 * the data word's low bits masked off into swift, and refuses a null data word.
 * ocerz_objc_read_ro reads a class_ro_t, and the Swift metadata initializer
 * that follows it when its flags say one does.  ocerz_objc_method_list,
 * ocerz_objc_ivar_list and ocerz_objc_property_list read a list header - a null
 * address is an empty list - and refuse an entry size too small for the kind,
 * or for a method list an absolute one under 24 bytes or a relative one other
 * than 12; the _at
 * functions read one entry and refuse an index past the count.  A relative
 * method entry is resolved to the same three addresses an absolute one holds:
 * the selector name through the selector reference its first offset names, or
 * directly when the list's direct-selector flag is set, the types string, and
 * the implementation, 0 for a zero offset.  ocerz_objc_protocol_count and
 * ocerz_objc_protocol_ref read a protocol_list_t, whose count is 64 bits.
 * ocerz_objc_read_category reads a category_t, its class properties only when
 * class_properties says the image's category_t has them.
 * ocerz_objc_read_protocol reads a protocol_t, the fields past 72 bytes only
 * when its size covers them.
 *
 * ocerz_objc_method_notation converts a guest method's x86 type string to a
 * notation as ocerz_objc_notation does and also refuses, as
 * OCERZ_OBJC_NOT_METHOD, types whose first two arguments are not pointers.
 * ocerz_objc_property_attributes splits a property attribute string into at
 * most max name and value pairs whose strings it writes into storage, a
 * one-letter name each and a value up to the next comma, and answers how many,
 * or -1 when max or storage is too small.  ocerz_objc_class_order writes into
 * order a permutation of the n classes in which each comes after its
 * superclass when that superclass is among them, and refuses a loop with
 * OCERZ_OBJC_CYCLE and the index of a class in it in culprit.
 */
#ifndef OCERZ_OBJCBRIDGE_H
#define OCERZ_OBJCBRIDGE_H

#include "ocerz/types.h"
#include "ocerz/cpu.h"

struct OcerzVM;

#define OCERZ_OBJC_LIBOBJC "/usr/lib/libobjc.A.dylib"
#define OCERZ_OBJC_FOUNDATION "/System/Library/Frameworks/Foundation.framework/Versions/C/Foundation"
#define OCERZ_OBJC_NOTATION_MAX 256
#define OCERZ_OBJC_VARIADIC_MAX 256

enum {
    OCERZ_OBJC_OK = 0,
    OCERZ_OBJC_UNION,
    OCERZ_OBJC_BITFIELD,
    OCERZ_OBJC_LONG_DOUBLE,
    OCERZ_OBJC_COMPLEX,
    OCERZ_OBJC_INT128,
    OCERZ_OBJC_UNKNOWN,
    OCERZ_OBJC_OPAQUE,
    OCERZ_OBJC_VOID_VALUE,
    OCERZ_OBJC_TOO_MANY_ARGS,
    OCERZ_OBJC_TOO_LONG,
    OCERZ_OBJC_ENGINE,
    OCERZ_OBJC_MALFORMED,
    OCERZ_OBJC_NOT_METHOD,
    OCERZ_OBJC_NULL,
    OCERZ_OBJC_BAD_LIST,
    OCERZ_OBJC_CYCLE,
};

enum {
    OCERZ_OBJC_FMT_C = 1,
    OCERZ_OBJC_FMT_CF,
    OCERZ_OBJC_FMT_PREDICATE,
    OCERZ_OBJC_FMT_TYPES,
    OCERZ_OBJC_FMT_WIDE,
};

enum {
    OCERZ_OBJC_VA_FORMAT = 1,
    OCERZ_OBJC_VA_NIL_TERMINATED,
    OCERZ_OBJC_VA_LIST,
    OCERZ_OBJC_VA_OBJECT_DOUBLE,   /* nil-terminated pairs of an object and a double after the last named object */
};

typedef struct OcerzObjcVariadic {
    const char *sel;
    int kind;
    int arg;
    int dialect;
    int attributed;
    int va;
} OcerzObjcVariadic;

typedef struct OcerzObjcClass {
    uint64_t isa;
    uint64_t superclass;
    uint64_t cache;
    uint64_t vtable;
    uint64_t ro;
    uint32_t swift;
} OcerzObjcClass;

typedef struct OcerzObjcRo {
    uint32_t flags;
    uint32_t instance_start;
    uint32_t instance_size;
    uint32_t reserved;
    uint64_t ivar_layout;
    uint64_t name;
    uint64_t base_methods;
    uint64_t base_protocols;
    uint64_t ivars;
    uint64_t weak_ivar_layout;
    uint64_t base_properties;
    uint64_t swift_initializer;
} OcerzObjcRo;

typedef struct OcerzObjcList {
    uint64_t addr;
    uint32_t entsize;
    uint32_t count;
    uint32_t flags;
} OcerzObjcList;

typedef struct OcerzObjcMethod {
    uint64_t name;
    uint64_t types;
    uint64_t imp;
} OcerzObjcMethod;

typedef struct OcerzObjcIvar {
    uint64_t offset;
    uint64_t name;
    uint64_t type;
    uint32_t alignment;
    uint32_t size;
} OcerzObjcIvar;

typedef struct OcerzObjcProperty {
    uint64_t name;
    uint64_t attributes;
} OcerzObjcProperty;

typedef struct OcerzObjcCategory {
    uint64_t name;
    uint64_t cls;
    uint64_t instance_methods;
    uint64_t class_methods;
    uint64_t protocols;
    uint64_t instance_properties;
    uint64_t class_properties;
} OcerzObjcCategory;

typedef struct OcerzObjcProtocol {
    uint64_t name;
    uint64_t protocols;
    uint64_t instance_methods;
    uint64_t class_methods;
    uint64_t optional_instance_methods;
    uint64_t optional_class_methods;
    uint64_t instance_properties;
    uint32_t size;
    uint32_t flags;
    uint64_t extended_types;
    uint64_t demangled_name;
    uint64_t class_properties;
} OcerzObjcProtocol;

typedef struct OcerzObjcAttribute {
    const char *name;
    const char *value;
} OcerzObjcAttribute;

int ocerz_objcbridge_fix_selrefs(const uint8_t *mh, int64_t slide);
void ocerz_objcbridge_install_uncaught(void);
int ocerz_objcbridge_define_image(const uint8_t *mh, int64_t slide);
/* the image at mh is the Swift half of a library the host answers (src/cacheguest.c): when it is defined, only
   its Swift classes are, and none of its categories or +load methods */
void ocerz_objcbridge_swift_only(const uint8_t *mh);
int ocerz_objcbridge_define_images(const uint8_t *const *mhs, const int64_t *slides, int n);
int ocerz_objcbridge_run_loads(struct OcerzVM *vm, uint64_t stack_top);
int ocerz_objcbridge_run_image_loads(struct OcerzVM *vm, const uint8_t *mh, uint64_t stack_top);
int ocerz_objcbridge_is_defined(uint64_t cls);
int ocerz_objcbridge_prepare_class(uint64_t cls);
void ocerz_objcbridge_ensure_object(void *obj);
void ocerz_objcbridge_ensure_class(void *cls);
uint64_t ocerz_objcbridge_unrealized_ro(uint64_t cls);
void ocerz_objcbridge_note_twin(uint64_t cls, uint64_t ro);
uint64_t ocerz_objcbridge_guest_twin(const void *native);
int ocerz_objcbridge_guest_swift_object(const void *obj);
int ocerz_objcbridge_swift_destroy_fault(uint64_t pc, uint64_t context);
void ocerz_objcbridge_swift_destroy(void *object, uint64_t destroy);
void *ocerz_objcbridge_dead_imp(void);
uint64_t ocerz_objcbridge_dead_guest_imp(void *cls, void *sel);

int ocerz_objc_read_class(uint64_t addr, OcerzObjcClass *out);
int ocerz_objc_read_ro(uint64_t addr, OcerzObjcRo *out);
int ocerz_objc_method_list(uint64_t addr, OcerzObjcList *out);
int ocerz_objc_method_at(const OcerzObjcList *list, uint32_t index, OcerzObjcMethod *out);
int ocerz_objc_ivar_list(uint64_t addr, OcerzObjcList *out);
int ocerz_objc_ivar_at(const OcerzObjcList *list, uint32_t index, OcerzObjcIvar *out);
int ocerz_objc_property_list(uint64_t addr, OcerzObjcList *out);
int ocerz_objc_property_at(const OcerzObjcList *list, uint32_t index, OcerzObjcProperty *out);
uint64_t ocerz_objc_protocol_count(uint64_t list);
uint64_t ocerz_objc_protocol_ref(uint64_t list, uint64_t index);
int ocerz_objc_read_category(uint64_t addr, int class_properties, OcerzObjcCategory *out);
int ocerz_objc_read_protocol(uint64_t addr, OcerzObjcProtocol *out);
int ocerz_objc_method_notation(const char *types, char *out, size_t outlen);
int ocerz_objc_property_attributes(const char *attrs, OcerzObjcAttribute *out, int max, char *storage,
                                   size_t storagelen);
int ocerz_objc_class_order(const uint64_t *classes, const uint64_t *supers, int n, int *order, int *culprit);

int ocerz_objc_notation(const char *encoding, char *out, size_t outlen, int *nargs,
                        uint32_t *blocks, uint32_t *fnptrs);
const char *ocerz_objc_refusal(int code);
int ocerz_objc_format_classes(const char *fmt, int dialect, char *out, size_t outlen,
                              const char **why);
const OcerzObjcVariadic *ocerz_objc_variadic(const char *sel);

int ocerz_objc_msgSend(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_msgSendSuper(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_msgSendSuper2(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_msgSend_stret(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_msgSendSuper_stret(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_msgSendSuper2_stret(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_msgSend_fpret(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_msgSend_fp2ret(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_msgSend_fixup(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_msgSend_stret_fixup(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_msgSendSuper2_fixup(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_msgSendSuper2_stret_fixup(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_setUncaughtExceptionHandler(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_allocateClassPair(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_class_addMethod(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_methodSetImplementation(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_class_replaceMethod(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_method_getImplementation(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_class_getMethodImplementation(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_imp_trap(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_setExceptionPreprocessor(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_exception_throw(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_imp_implementationWithBlock(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_imp_getBlock(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_imp_removeBlock(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_NSGetUncaughtExceptionHandler(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_dictionary_of_variable_bindings(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_exception_rethrow(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_begin_catch(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_end_catch(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_terminate(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_personality_v0(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_eh_false(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_eh_do_catch(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_eh_destroy(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_eh_terminate(struct OcerzVM *vm, OcerzCPU *cpu);
void ocerz_objc_fill_ehtype_vtable(uint64_t slot, uint32_t size, const char *install_name,
                                   const char *export_name,
                                   void *(*host_sym)(const char *install_name, const char *host_sym));
void ocerz_objc_fill_ehtype(uint64_t slot, uint32_t size, const char *install_name, const char *export_name,
                            void *(*host_sym)(const char *install_name, const char *host_sym));
int ocerz_objc_realizeClassFromSwift(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_readClassPair(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_getClass(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_lookUpClass(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_getRequiredClass(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_getMetaClass(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_NSClassFromString(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_class_setSuperclass(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_setHook_getClass(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_setHook_getImageName(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_setHook_lazyClassNamer(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_opt_self(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_opt_class(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_alloc(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_alloc_init(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_allocWithZone(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_objc_release(struct OcerzVM *vm, OcerzCPU *cpu);

uint64_t ocerz_objc_imp_for_guest(void *native_imp, const char *types);
void *ocerz_objc_imp_from_guest(uint64_t guest_imp);

int ocerz_fmt_NSLog(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_printf(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_fprintf(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_sprintf(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_snprintf(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_snprintf_l(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_asprintf(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_asprintf_l(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_dprintf(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_swprintf(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_wprintf(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_fwprintf(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_vswprintf(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_vwprintf(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_vfwprintf(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_syslog(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_vsyslog(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_asl_log(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_asl_vlog(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_warn(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_warnx(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_vwarn(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_vwarnx(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_sprintf_chk(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_snprintf_chk(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_vprintf(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_vfprintf(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_vsprintf(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_vsnprintf(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_vsnprintf_l(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_vasprintf(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_vasprintf_l(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_vdprintf(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_vsprintf_chk(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_vsnprintf_chk(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_sscanf(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_sscanf_l(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_scanf(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_fscanf(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_vsscanf(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_vsscanf_l(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_vscanf(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_vfscanf(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_CFStringCreateWithFormat(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_CFStringAppendFormat(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_CFStringCreateWithFormatAndArguments(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_CFStringAppendFormatAndArguments(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_NSLogv(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_warnc(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_err(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_errx(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_errc(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_vwarnc(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_verr(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_verrx(struct OcerzVM *vm, OcerzCPU *cpu);
int ocerz_fmt_verrc(struct OcerzVM *vm, OcerzCPU *cpu);

#endif
