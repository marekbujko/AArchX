/*
 * Objective-C classes, categories and protocols an x86 guest defines, made the
 * host's native arm64 runtime's own.
 *
 * In native mode no x86 libobjc exists, so nothing reads a guest image's class
 * lists the way the translated runtime does in cache mode.  A class the guest
 * compiled is a class_t in the guest's __DATA, and every reference the guest
 * holds to it - a class reference, a superclass reference for [super ...], a
 * GOT entry another guest image bound - is that class_t's address.  Native code
 * has to call the guest's methods too: NSSet asks a guest object for -hash, a
 * view asks for -drawRect:, the runtime itself sends +initialize and calls
 * .cxx_destruct.  ocerz_objcbridge_define_image makes each class, category and
 * protocol of one image known to the native runtime, after the loader has bound
 * the image's fixups and canonicalized its selectors and before any guest code
 * runs, and ocerz_objcbridge_run_loads calls the +load methods that definition
 * queued.
 *
 * ---- the class stays where the guest put it ----
 * objc_readClassPair realizes a compiler-emitted class pair in writable memory
 * without moving it: it answers the same pointer, registers the class by name,
 * realizes it against its superclass and slides its ivars.  So a guest class
 * keeps its address, and no class reference, superclass reference or bound
 * pointer is rewritten.  A probe in a plain arm64 process established the rest
 * before any of this was built.  The runtime realizes an untouched native
 * superclass itself.  A subclass of a class read this way works, super sends
 * included.  An NSView subclass whose ivar offset variable held 152 had it
 * slid to 536, arm64 NSView's size, and cacheDisplayInRect: called its
 * drawRect:.  Raw C function addresses as implementations need no pointer
 * authentication.  A duplicate name is not fatal: the runtime prints that the
 * class is implemented in both places, answers the new class, and keeps the
 * first for lookups by name, as it does for images dyld loads.  A class whose
 * superclass is a class_t the runtime has never seen is not refused either: the
 * call answers the class and the runtime aborts at realization with "Attempt to
 * use unknown class", which is why ocerz orders superclasses first and refuses
 * by name before the call.  class_t, class_ro_t, method_t, ivar_t, property_t,
 * category_t and protocol_t are laid out identically on x86_64 and arm64, both
 * being LP64, so the runtime reads the guest's structures as they are.
 *
 * Three words of the class_t and of its metaclass are written before the call.
 * The cache word becomes the native _objc_empty_cache, which the guest's import
 * already bound it to.  The word after it becomes zero: the x86 ABI calls it the
 * vtable and an older image binds _objc_empty_vtable there, while the arm64
 * runtime keeps its cache mask and flags in it.  And the data word, which on
 * disk points at the guest's class_ro_t, points at a copy of it on the host
 * heap whose method list and protocol list are replaced as below.  The guest's
 * own class_ro_t, in __objc_const, is never written.  The copy keeps the name,
 * flags, instance start and size, ivar list, ivar layouts and property list
 * exactly as the guest's, so the runtime reads ARC's ivarLayout and
 * weakIvarLayout as the compiler wrote them.  The runtime writes the low 32
 * bits of each ivar offset variable when it slides; an x86 compiler emits that
 * variable as 64 bits and reads all of them, and the upper half is zero on disk,
 * so the two agree.  A class whose layout is known when compiled, NSObject's
 * subclasses in one image, uses constant offsets instead, and NSObject is eight
 * bytes on both.
 *
 * ---- methods ----
 * Every method list, instance and class, is copied into an absolute list of
 * 24-byte entries on the host heap.  A relative list has to be copied anyway,
 * because its 32-bit offsets cannot reach a trampoline in ocerz's image, and a
 * relative list built by hand on the heap crashed the runtime's method scanner
 * at +initialize in the probe.  An entry's selector is sel_registerName of its
 * name, reached through the selector reference a relative entry names, already
 * canonical by then, or directly when the list says its selectors are direct.
 * A relative list of an image of the x86_64 shared cache (src/cacheguest.c)
 * says more: its selectors, and with flag 0x20000000 its type strings too, are
 * offsets from the one base the cache's Objective-C optimization header names,
 * @selector(🤯) in libobjc's __OBJC_RO, not from the entry, since a string
 * pooled there can lie gigabytes from an image in another subcache.
 * Its types are the guest's own string, so method_getTypeEncoding answers the
 * x86 encoding, and its implementation is a callback slot bound to the guest's
 * function under the notation ocerz_objc_method_notation converts those types
 * to.  That is ocerz_objc_notation, which reads c as b - an x86 BOOL is a
 * signed char, where arm64's bool is B, which it also reads as b - and q as l,
 * the way an LP64 compiler encodes long, and a method's first two arguments,
 * self and _cmd, must be pointers.  A slot is the same slot for the same
 * function and notation, so a getter shared by two lists is one address.
 *
 * A method whose types do not cross - a long double, a union, a bitfield, more
 * arguments than the ABI engine carries - does not keep its class out.  Its
 * implementation is one native function, the same for every such method, and
 * the class, selector, types, reason and guest function are recorded beside it;
 * called, it walks the receiver's classes for the record and stops with
 * OCERZ_BRIDGE_UNIMPL_EXIT naming the method and why.  A guest send of it needs
 * no crossing, and ocerz_objcbridge_dead_guest_imp hands objc_msgSend the guest
 * function: VLC's interface initializes its menu items with a vlc_value_t, a
 * union, by value.  A method the callback bank has no slot left for
 * is bound to it the same way, so a full bank is a named refusal when the method
 * is called and not before.  The records are an append-only list read without
 * a lock.
 *
 * ---- what is refused ----
 * A class is refused by name, and the process stopped, when its class_ro_t
 * already carries the flags only a running runtime sets; when its metaclass is
 * not a guest class marked as one; and when its superclass is a guest class
 * ocerz has not defined, including one in a chain of superclasses that comes
 * back to itself.  A class whose superclass is null without its class_ro_t
 * saying it is a root, which is what a weak-linked superclass the host lacks
 * leaves, is left out with a log line the way the native runtime leaves it
 * unrealized.  A root class is defined: the Swift runtime's own root,
 * Swift._SwiftObject, is one, and every Swift class descends from it.  Within an image the class
 * list is put in superclass order first: the classes are sorted by address and
 * each chain is walked to the first superclass outside the list, so a subclass
 * listed before its superclass waits for it.  A superclass in another guest
 * image is already defined, since the loader defines a dylib as it loads it and
 * loads dependencies first.
 *
 * ---- Swift classes ----
 * A Swift class is an Objective-C class with Swift metadata around it.  The
 * low bits of its data word say so, 2 for the stable ABI, and Swift's own
 * fields follow the class_t, among them its flags, instance size, type
 * descriptor and vtable.  The word just before the class_t is its value
 * witness table and the one before that its destroy function.  The guest's x86
 * libswiftCore reads and writes all of it (src/objcbridge.c says where that
 * library comes from), and the native runtime needs only the Objective-C part.
 * So a Swift class is defined like any other, and the data word that points at
 * the copy keeps the Swift bits, which the guest's runtime tests to tell a
 * Swift class from a pure Objective-C one and the native runtime to know it
 * has one.  Three things differ.
 *
 * A class whose class_ro_t has a Swift metadata initializer, flag 0x40, is
 * incomplete on disk.  The guest's runtime completes it on first use and then
 * registers it through _objc_realizeClassFromSwift, so it waits instead of
 * being defined at image load, and a subclass of a waiting class in the same
 * list waits with it; ocerz_objcbridge_prepare_class installs the pair when the
 * runtime's call arrives.  The copy of its class_ro_t has the flag cleared, so
 * the native runtime never calls the initializer, an x86 function, itself.
 * ocerz_objc_read_ro reads the initializer's address from the word after the
 * 72 bytes.
 *
 * The native runtime knows only classes it was told about, and the Swift
 * runtime reaches some without passing anything ocerz watches.  A generic
 * class the compiler specialized ahead of time, _ContiguousArrayStorage of one
 * element type for instance, is in no class list: its metadata accessor hands
 * it straight to objc_opt_self, and the native runtime stops with "Attempt to
 * use unknown class".  ocerz_objcbridge_ensure_object and
 * ocerz_objcbridge_ensure_class define such a class, superclasses first, the
 * first time a special or a send hands it, or an object of it, to the native
 * runtime (src/objcbridge.c).
 *
 * Two Swift runtimes share the process.  Native Foundation loads the native
 * libswiftCore and the guest brings its own, and both define the same
 * Objective-C classes: Swift._SwiftObject, the string, array, dictionary and
 * set storage, __SwiftValue and the __SwiftNativeNS*Base roots, 42 in all, and
 * libswiftDispatch's work item and fourteen of the Foundation overlay's besides.
 * Each pair has to stay two classes, because the Swift metadata around each is
 * its own runtime's, x86 code on one side and arm64 on the other.
 * objc_readClassPair registers the guest's copy, prints that the class is
 * implemented in both places, and keeps answering the native class for its
 * name.  That is right for native code and wrong for the guest.  The guest
 * runtime's swift_stdlib_connectNSBaseClasses looks up __SwiftNativeNSStringBase
 * and its five siblings and NSString and the other Foundation roots with
 * objc_lookUpClass, and moves each base from NSObject to under its root with
 * class_setSuperclass.  It moved the native bases instead, so a guest string
 * reached native Foundation as an NSObject with no
 * stringByReplacingOccurrencesOfString:withString:, and a guest array failed
 * NSArray's own type check.  So once objc_readClassPair has registered a guest
 * class from an image loaded out of a guest root, oc_note_twin asks the native
 * runtime for the class of that name, and when the answer is a native class it
 * records the pair, and the pair of metaclasses; the guest's objc_getClass,
 * objc_lookUpClass, objc_getRequiredClass, objc_getMetaClass and
 * NSClassFromString then answer the guest's class where the native runtime
 * answered its twin
 * (ocerz_objcbridge_guest_twin, src/objcbridge.c).  The name was just
 * registered, so the lookup cannot miss and never reaches the guest's getClass
 * hook while the definitions' lock is held, and the table has a lock of its
 * own, so a guest's lookup never waits for a class being defined.  The guest
 * runtime calls swift_stdlib_connectNSBaseClasses lazily from its own bridging
 * code, but the Foundation overlay is a Swift 5.0 build whose inlined array
 * bridging predates that call, and on a Mac other Swift code in the process
 * has always made it first.  So the +load runners call it once, as guest code,
 * as soon as the guest libswiftCore is loaded and the +load methods have run,
 * before any initializer.  Only a guest root's images get twins, because only
 * they stand in for system libraries.  An application's own class that shares
 * a system class's name is the duplicate natively: a native arm64 program
 * defining its own NSConcreteNotification gets Foundation's from
 * objc_getClass, objc_lookUpClass and NSClassFromString, and so does the
 * guest.  The "implemented in both" lines still print: renaming either copy
 * would change what class_getName answers.  What they warn of is now left
 * only where native code looks one of these classes up by name and is handed
 * a guest object of it, which does not match.
 *
 * The last difference is the end of an object's life.  Both runtimes keep a
 * Swift object's reference count in the same 64-bit header word, and the
 * native libobjc passes a Swift object's retains and releases to the native
 * swift_retain and swift_release.  That is right until a release reaches zero,
 * when the native runtime calls the class's destroy function, which is x86
 * code.  An autorelease pool drained natively ends there, and so does any
 * native holder of a guest Swift object letting go of the last reference.  The
 * call faults, since guest code is not executable to the host, and the fault
 * handler in src/vm.c asks ocerz_objcbridge_swift_destroy_fault whether the
 * fault is exactly this: a pc inside the guest reservation, and an object in
 * x20, the arm64 register Swift passes a destroy function its object in, whose
 * isa has that pc as its destroy word.  The three words are read with
 * mach_vm_read_overwrite, since a signal handler must not fault on a bad x20.
 * When they match, the handler resumes the thread in
 * ocerz_objcbridge_swift_destroy with the object and the function, as though
 * the native runtime had called that: it runs the guest function with the
 * object in R13, the x86-64 register for the same purpose, on the thread's
 * guest cpu, attaching one to a native thread the way a callback does, and
 * returns to the native runtime's return address.  Any other jump into guest
 * memory still stops with the bridge-fault report.  A guest's own objc_release
 * avoids the fault altogether: ocerz_objcbridge_guest_swift_object recognizes
 * a guest Swift object by a raw isa, the stable Swift bit in its data word, the
 * Swift-refcounting flag in its class flags, and a destroy function inside the
 * guest reservation, which separates the guest's classes from native Swift
 * ones a framework hands back, and src/objcbridge.c sends such a release to the
 * guest's swift_release.
 *
 * ---- categories ----
 * __objc_catlist and then __objc_catlist2 are applied in list order.  Each
 * instance method is class_replaceMethod on the class, which adds the method
 * when the class itself has none of that name, overriding a superclass's, and
 * replaces the implementation of the class's own when it has one; the last
 * category in the lists wins, as natively.  Class methods go to the metaclass
 * the same way, protocols through class_addProtocol, properties through
 * class_addProperty, and class properties to the metaclass when the image
 * info's flag says category_t carries them.  A property the class or a
 * superclass already declares keeps that declaration.  class_replaceProperty
 * would rewrite the declaration it finds, on whichever class in the chain it
 * finds it, and a native class's property list lies in the shared cache,
 * read-only: the Swift runtime an app bundles for systems before 10.14.4
 * declares count again on classes under NSArray, NSDictionary and NSSet, and
 * the NSObject protocol's properties again on NSNumber, NSDictionary and Core
 * Data's classes, and iGlance stopped with a bus error while that libswiftCore
 * loaded.  Natively the category's declaration would come first for
 * class_getProperty; here the one already there does, which differs at most
 * in the attribute string.  A category may be on a native class or on a
 * guest class defined earlier.  One whose class is null, as a category on a
 * missing weak-linked class is, is left out with a log line; one on a guest
 * class ocerz has not defined is refused by name.  The static linker already
 * merges a category into its class's own method lists when both are in one
 * image, so such a category arrives as the class's own methods.
 *
 * ---- protocols ----
 * A guest image carries its own protocol_t for every protocol it names,
 * NSObject and NSCopying included, and none of them is an object the native
 * runtime knows.  Each one in __objc_protolist, and each one a list or
 * reference names, is resolved once: objc_getProtocol by name when the host has
 * it, and otherwise objc_allocateProtocol, with the protocols it adopts
 * resolved and registered first - protocol_addProtocol refuses one still under
 * construction - its four method description lists added with the guest's
 * types, its instance and class properties, and objc_registerProtocol.  The
 * runtime has no call that sets a protocol's extended method types, the
 * encodings that spell out a block argument's own arguments and which
 * NSXPCInterface refuses a protocol without, so before the protocol is
 * registered the guest's array of them is copied, as host pointers, into the
 * word the runtime's own protocol_t keeps them in, at offset 72 when the
 * protocol's size says it has that word.  The runtime indexes that array by
 * position across the four method lists in the order they were added, which is
 * the order the compiler lays them down in.  Every
 * word of __objc_protorefs, which is what @protocol compiles to, is rewritten to
 * the native protocol, and a class's protocol list is copied with native
 * protocols in it.
 *
 * ---- +load ----
 * The runtime calls +load only for images dyld loaded, so ocerz queues them.
 * For each class __objc_nlclslist names, its guest superclasses are queued
 * first, each class once, with the +load of the class's own class_ro_t - never
 * a category's - and then each category __objc_nlcatlist names that has a
 * +load of its own.  ocerz_objcbridge_run_loads runs the queue in that order
 * inside one native autorelease pool, calling each guest implementation
 * directly as guest code on the current thread, the class in rdi and the load
 * selector in rsi, which is how the runtime calls one.  The loader runs it
 * once, after every load-time image is defined and before main, so a
 * dependency's +load methods run before its dependents'.  A +load stays in the
 * method lists as well, as natively.  +initialize needs nothing: the runtime
 * sends it lazily through the method list like any other message.
 *
 * ---- lifetime ----
 * An image, by header address, is defined once.  Nothing here is ever freed:
 * the copies are what the runtime reads for as long as the class exists, which
 * is the life of the process.  The tables are guarded by one mutex, which the
 * loader and the Swift paths above both take.  .cxx_construct and .cxx_destruct are ordinary methods;
 * the runtime calls them with the object as the only argument, so the slot hands
 * the guest whatever x1 held as _cmd, which neither reads.  An image a dlopen
 * loads is defined the same way, after all of its fixups have bound, and every
 * +load its definition queues is tagged with that image, so
 * ocerz_objcbridge_run_image_loads can run one image's +load methods just before
 * that image's initializers and leave any other image's queued, which is dyld's
 * order: every new image mapped into the runtime first, then each one's +load
 * and initializers, dependencies first.  A plug-in whose class subclasses a class
 * of the main executable finds it defined, because the main image was defined
 * before main ran.  OCERZ_OBJCLOG prints each class, category, protocol and method as it is
 * defined, each method that cannot cross, each +load as it runs, and each guest
 * class that has a native twin.
 */
#include "ocerz/objcbridge.h"
#include "ocerz/abi.h"
#include "ocerz/bridge.h"
#include "ocerz/cacheguest.h"
#include "ocerz/dyld.h"
#include "ocerz/mem.h"
#include "ocerz/vdylib.h"
#include "ocerz/vm.h"

#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach-o/loader.h>

#define OC_RO_META 0x1u
#define OC_RO_ROOT 0x2u
#define OC_RO_SWIFT_INIT 0x40u
#define OC_RO_FUTURE 0x40000000u
#define OC_RO_REALIZED 0x80000000u
#define OC_FAST_SWIFT 0x3ull
#define OC_SWIFT_STABLE 0x2ull
#define OC_SWIFT_RC 0x2u
#define OC_FAST_DATA 0x00007ffffffffff8ull
#define OC_METHOD_FLAGS 0xffff0003u
#define OC_METHOD_RELATIVE 0x80000000u
#define OC_METHOD_DIRECT_SEL 0x40000000u
#define OC_METHOD_CACHE_TYPES 0x20000000u
#define OC_IMAGE_CLASS_PROPERTIES 0x40u
#define OC_RO_BYTES 72
#define OC_PROTOCOL_BASE 72
#define OC_ATTRS_MAX 32

typedef struct OcSym {
    const char *name;
    void *_Atomic addr;
} OcSym;

#define OC_SYM(name) { (name), NULL }

static OcSym g_oc_readClassPair = OC_SYM("objc_readClassPair");
static OcSym g_oc_empty_cache = OC_SYM("_objc_empty_cache");
static OcSym g_oc_sel_registerName = OC_SYM("sel_registerName");
static OcSym g_oc_sel_getName = OC_SYM("sel_getName");
static OcSym g_oc_object_getClass = OC_SYM("object_getClass");
static OcSym g_oc_class_getName = OC_SYM("class_getName");
static OcSym g_oc_class_getSuperclass = OC_SYM("class_getSuperclass");
static OcSym g_oc_objc_lookUpClass = OC_SYM("objc_lookUpClass");
static OcSym g_oc_class_isMetaClass = OC_SYM("class_isMetaClass");
static OcSym g_oc_class_replaceMethod = OC_SYM("class_replaceMethod");
static OcSym g_oc_class_addProtocol = OC_SYM("class_addProtocol");
static OcSym g_oc_class_addProperty = OC_SYM("class_addProperty");
static OcSym g_oc_objc_getProtocol = OC_SYM("objc_getProtocol");
static OcSym g_oc_objc_allocateProtocol = OC_SYM("objc_allocateProtocol");
static OcSym g_oc_objc_registerProtocol = OC_SYM("objc_registerProtocol");
static OcSym g_oc_protocol_addProtocol = OC_SYM("protocol_addProtocol");
static OcSym g_oc_protocol_addMethodDescription = OC_SYM("protocol_addMethodDescription");
static OcSym g_oc_protocol_addProperty = OC_SYM("protocol_addProperty");
static OcSym g_oc_pool_push = OC_SYM("objc_autoreleasePoolPush");
static OcSym g_oc_pool_pop = OC_SYM("objc_autoreleasePoolPop");
static OcSym g_oc_setHook_getImageName = OC_SYM("objc_setHook_getImageName");

static void *oc_sym(OcSym *s)
{
    void *a = s->addr;
    if (!a) {
        a = ocerz_bridge_host_symbol(OCERZ_OBJC_LIBOBJC, s->name);
        if (a)
            s->addr = a;
    }
    return a;
}

static _Noreturn void oc_stop(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static _Noreturn void oc_stop(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("ocerz: bridge: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    fflush(stderr);
    exit(OCERZ_BRIDGE_UNIMPL_EXIT);
}

static void *oc_need(OcSym *s)
{
    void *a = oc_sym(s);
    if (!a)
        oc_stop("the host %s has no %s, which defining a guest class needs", OCERZ_OBJC_LIBOBJC, s->name);
    return a;
}

static int oc_logging(void)
{
    static int en = -1;
    if (en < 0)
        en = getenv("OCERZ_OBJCLOG") ? 1 : 0;
    return en;
}

static void *oc_sel(const char *name)
{
    return ((void *(*)(const char *))oc_need(&g_oc_sel_registerName))(name);
}

static const char *oc_sel_name(void *sel)
{
    return ((const char *(*)(void *))oc_need(&g_oc_sel_getName))(sel);
}

static void *oc_object_getClass(void *obj)
{
    return ((void *(*)(void *))oc_need(&g_oc_object_getClass))(obj);
}

static const char *oc_class_name(void *cls)
{
    return ((const char *(*)(void *))oc_need(&g_oc_class_getName))(cls);
}

static void *oc_superclass(void *cls)
{
    return ((void *(*)(void *))oc_need(&g_oc_class_getSuperclass))(cls);
}

static int oc_is_meta(void *cls)
{
    return ((bool (*)(void *))oc_need(&g_oc_class_isMetaClass))(cls);
}

static uint64_t oc_word(uint64_t addr)
{
    return ocerz_ld(addr, 8);
}

static uint32_t oc_u32(uint64_t addr)
{
    return (uint32_t)ocerz_ld(addr, 4);
}

static int32_t oc_rel(uint64_t addr)
{
    return (int32_t)(uint32_t)ocerz_ld(addr, 4);
}

static const char *oc_str(uint64_t addr)
{
    return addr ? (const char *)ocerz_g2h(addr) : NULL;
}

static int oc_is_guest(uint64_t addr)
{
    return addr && ocerz_host_in_guest_reservation(ocerz_g2h(addr));
}

int ocerz_objc_read_class(uint64_t addr, OcerzObjcClass *out)
{
    memset(out, 0, sizeof *out);
    if (!addr)
        return OCERZ_OBJC_NULL;
    out->isa = oc_word(addr);
    out->superclass = oc_word(addr + 8);
    out->cache = oc_word(addr + 16);
    out->vtable = oc_word(addr + 24);
    uint64_t bits = oc_word(addr + 32);
    out->ro = bits & OC_FAST_DATA;
    out->swift = (uint32_t)(bits & OC_FAST_SWIFT);
    if (!out->ro)
        return OCERZ_OBJC_NULL;
    return OCERZ_OBJC_OK;
}

int ocerz_objc_read_ro(uint64_t addr, OcerzObjcRo *out)
{
    memset(out, 0, sizeof *out);
    if (!addr)
        return OCERZ_OBJC_NULL;
    out->flags = oc_u32(addr);
    out->instance_start = oc_u32(addr + 4);
    out->instance_size = oc_u32(addr + 8);
    out->reserved = oc_u32(addr + 12);
    out->ivar_layout = oc_word(addr + 16);
    out->name = oc_word(addr + 24);
    out->base_methods = oc_word(addr + 32);
    out->base_protocols = oc_word(addr + 40);
    out->ivars = oc_word(addr + 48);
    out->weak_ivar_layout = oc_word(addr + 56);
    out->base_properties = oc_word(addr + 64);
    if (out->flags & OC_RO_SWIFT_INIT)
        out->swift_initializer = oc_word(addr + OC_RO_BYTES);
    return OCERZ_OBJC_OK;
}

static int oc_list(uint64_t addr, uint32_t flagmask, uint32_t minsize, OcerzObjcList *out)
{
    memset(out, 0, sizeof *out);
    out->addr = addr;
    if (!addr)
        return OCERZ_OBJC_OK;
    uint32_t word = oc_u32(addr);
    out->flags = word & flagmask;
    out->entsize = word & ~flagmask;
    out->count = oc_u32(addr + 4);
    if (out->count && out->entsize < minsize)
        return OCERZ_OBJC_BAD_LIST;
    return OCERZ_OBJC_OK;
}

int ocerz_objc_method_list(uint64_t addr, OcerzObjcList *out)
{
    int rc = oc_list(addr, OC_METHOD_FLAGS, 12, out);
    if (rc != OCERZ_OBJC_OK || !out->count)
        return rc;
    if (out->flags & OC_METHOD_RELATIVE)
        return out->entsize == 12 ? OCERZ_OBJC_OK : OCERZ_OBJC_BAD_LIST;
    return out->entsize >= 24 ? OCERZ_OBJC_OK : OCERZ_OBJC_BAD_LIST;
}

int ocerz_objc_method_at(const OcerzObjcList *list, uint32_t index, OcerzObjcMethod *out)
{
    memset(out, 0, sizeof *out);
    if (!list->addr || index >= list->count)
        return OCERZ_OBJC_BAD_LIST;
    uint64_t e = list->addr + 8 + (uint64_t)index * list->entsize;
    if (!(list->flags & OC_METHOD_RELATIVE)) {
        out->name = oc_word(e);
        out->types = oc_word(e + 8);
        out->imp = oc_word(e + 16);
        return OCERZ_OBJC_OK;
    }
    uint64_t ref = e + (uint64_t)(int64_t)oc_rel(e);
    uint64_t cache_base = ocerz_cacheguest_selector_base(e);
    if (cache_base && (list->flags & OC_METHOD_DIRECT_SEL))
        out->name = cache_base + (uint64_t)(int64_t)oc_rel(e);
    else
        out->name = (list->flags & OC_METHOD_DIRECT_SEL) ? ref : oc_word(ref);
    if (cache_base && (list->flags & OC_METHOD_CACHE_TYPES))
        out->types = cache_base + (uint64_t)(int64_t)oc_rel(e + 4);
    else
        out->types = e + 4 + (uint64_t)(int64_t)oc_rel(e + 4);
    int32_t imp = oc_rel(e + 8);
    out->imp = imp ? e + 8 + (uint64_t)(int64_t)imp : 0;
    return OCERZ_OBJC_OK;
}

int ocerz_objc_ivar_list(uint64_t addr, OcerzObjcList *out)
{
    return oc_list(addr, 0, 32, out);
}

int ocerz_objc_ivar_at(const OcerzObjcList *list, uint32_t index, OcerzObjcIvar *out)
{
    memset(out, 0, sizeof *out);
    if (!list->addr || index >= list->count)
        return OCERZ_OBJC_BAD_LIST;
    uint64_t e = list->addr + 8 + (uint64_t)index * list->entsize;
    out->offset = oc_word(e);
    out->name = oc_word(e + 8);
    out->type = oc_word(e + 16);
    out->alignment = oc_u32(e + 24);
    out->size = oc_u32(e + 28);
    return OCERZ_OBJC_OK;
}

int ocerz_objc_property_list(uint64_t addr, OcerzObjcList *out)
{
    return oc_list(addr, 0, 16, out);
}

int ocerz_objc_property_at(const OcerzObjcList *list, uint32_t index, OcerzObjcProperty *out)
{
    memset(out, 0, sizeof *out);
    if (!list->addr || index >= list->count)
        return OCERZ_OBJC_BAD_LIST;
    uint64_t e = list->addr + 8 + (uint64_t)index * list->entsize;
    out->name = oc_word(e);
    out->attributes = oc_word(e + 8);
    return OCERZ_OBJC_OK;
}

uint64_t ocerz_objc_protocol_count(uint64_t list)
{
    return list ? oc_word(list) : 0;
}

uint64_t ocerz_objc_protocol_ref(uint64_t list, uint64_t index)
{
    return oc_word(list + 8 + 8 * index);
}

int ocerz_objc_read_category(uint64_t addr, int class_properties, OcerzObjcCategory *out)
{
    memset(out, 0, sizeof *out);
    if (!addr)
        return OCERZ_OBJC_NULL;
    out->name = oc_word(addr);
    out->cls = oc_word(addr + 8);
    out->instance_methods = oc_word(addr + 16);
    out->class_methods = oc_word(addr + 24);
    out->protocols = oc_word(addr + 32);
    out->instance_properties = oc_word(addr + 40);
    out->class_properties = class_properties ? oc_word(addr + 48) : 0;
    return OCERZ_OBJC_OK;
}

int ocerz_objc_read_protocol(uint64_t addr, OcerzObjcProtocol *out)
{
    memset(out, 0, sizeof *out);
    if (!addr)
        return OCERZ_OBJC_NULL;
    out->name = oc_word(addr + 8);
    out->protocols = oc_word(addr + 16);
    out->instance_methods = oc_word(addr + 24);
    out->class_methods = oc_word(addr + 32);
    out->optional_instance_methods = oc_word(addr + 40);
    out->optional_class_methods = oc_word(addr + 48);
    out->instance_properties = oc_word(addr + 56);
    out->size = oc_u32(addr + 64);
    out->flags = oc_u32(addr + 68);
    if (out->size >= OC_PROTOCOL_BASE + 8)
        out->extended_types = oc_word(addr + 72);
    if (out->size >= OC_PROTOCOL_BASE + 16)
        out->demangled_name = oc_word(addr + 80);
    if (out->size >= OC_PROTOCOL_BASE + 24)
        out->class_properties = oc_word(addr + 88);
    if (!out->name)
        return OCERZ_OBJC_NULL;
    return OCERZ_OBJC_OK;
}

int ocerz_objc_method_notation(const char *types, char *out, size_t outlen)
{
    int nargs = 0;
    int rc = ocerz_objc_notation(types, out, outlen, &nargs, NULL, NULL);
    if (rc != OCERZ_OBJC_OK)
        return rc;
    OcerzAbiSig sig;
    if (ocerz_abi_parse(out, &sig) != OCERZ_OK)
        return OCERZ_OBJC_ENGINE;
    if (sig.nargs < 2 || sig.arg[0] != 'p' || sig.arg[1] != 'p')
        return OCERZ_OBJC_NOT_METHOD;
    return OCERZ_OBJC_OK;
}

int ocerz_objc_property_attributes(const char *attrs, OcerzObjcAttribute *out, int max, char *storage,
                                   size_t storagelen)
{
    int n = 0;
    size_t used = 0;
    const char *p = attrs ? attrs : "";
    while (*p) {
        while (*p == ',')
            p++;
        if (!*p)
            break;
        if (n >= max)
            return -1;
        const char *value = p + 1;
        size_t vlen = strcspn(value, ",");
        if (used + 2 + vlen + 1 > storagelen)
            return -1;
        out[n].name = storage + used;
        storage[used++] = *p;
        storage[used++] = '\0';
        out[n].value = storage + used;
        memcpy(storage + used, value, vlen);
        used += vlen;
        storage[used++] = '\0';
        n++;
        p = value + vlen;
    }
    return n;
}

typedef struct OcOrder {
    uint64_t cls;
    int index;
} OcOrder;

static int oc_order_cmp(const void *a, const void *b)
{
    const OcOrder *x = a, *y = b;
    return x->cls < y->cls ? -1 : x->cls > y->cls ? 1 : x->index - y->index;
}

static int oc_order_find(const OcOrder *sorted, int n, uint64_t cls)
{
    int lo = 0, hi = n;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (sorted[mid].cls < cls)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo < n && sorted[lo].cls == cls ? sorted[lo].index : -1;
}

int ocerz_objc_class_order(const uint64_t *classes, const uint64_t *supers, int n, int *order, int *culprit)
{
    if (culprit)
        *culprit = -1;
    if (n <= 0)
        return OCERZ_OBJC_OK;
    OcOrder *sorted = malloc((size_t)n * sizeof *sorted);
    unsigned char *state = calloc((size_t)n, 1);
    int *stack = malloc((size_t)n * sizeof *stack);
    if (!sorted || !state || !stack) {
        free(sorted);
        free(state);
        free(stack);
        return OCERZ_OBJC_ENGINE;
    }
    for (int i = 0; i < n; i++) {
        sorted[i].cls = classes[i];
        sorted[i].index = i;
    }
    qsort(sorted, (size_t)n, sizeof *sorted, oc_order_cmp);

    int emitted = 0, rc = OCERZ_OBJC_OK;
    for (int i = 0; i < n && rc == OCERZ_OBJC_OK; i++) {
        if (state[i])
            continue;
        int depth = 0;
        int k = i;
        while (k >= 0 && !state[k]) {
            state[k] = 1;
            stack[depth++] = k;
            k = supers[k] ? oc_order_find(sorted, n, supers[k]) : -1;
        }
        if (k >= 0 && state[k] == 1) {
            rc = OCERZ_OBJC_CYCLE;
            if (culprit)
                *culprit = k;
            break;
        }
        while (depth > 0) {
            int j = stack[--depth];
            state[j] = 2;
            order[emitted++] = j;
        }
    }
    free(sorted);
    free(state);
    free(stack);
    return rc;
}

typedef struct OcMap {
    uint64_t *keys;
    uint64_t *vals;
    size_t cap;
    size_t n;
} OcMap;

static size_t oc_hash(uint64_t k, size_t cap)
{
    k *= 0x9e3779b97f4a7c15ull;
    return (size_t)(k ^ (k >> 29)) & (cap - 1);
}

static uint64_t *oc_map_find(const OcMap *m, uint64_t key)
{
    if (!m->cap)
        return NULL;
    for (size_t i = oc_hash(key, m->cap);; i = (i + 1) & (m->cap - 1)) {
        if (m->keys[i] == key)
            return &m->vals[i];
        if (!m->keys[i])
            return NULL;
    }
}

static uint64_t *oc_map_put(OcMap *m, uint64_t key, uint64_t val)
{
    if ((m->n + 1) * 2 > m->cap) {
        size_t cap = m->cap ? m->cap * 2 : 256;
        uint64_t *keys = calloc(cap, sizeof *keys), *vals = calloc(cap, sizeof *vals);
        if (!keys || !vals)
            oc_stop("no memory for the table of guest Objective-C definitions");
        for (size_t i = 0; i < m->cap; i++) {
            if (!m->keys[i])
                continue;
            size_t j = oc_hash(m->keys[i], cap);
            while (keys[j])
                j = (j + 1) & (cap - 1);
            keys[j] = m->keys[i];
            vals[j] = m->vals[i];
        }
        free(m->keys);
        free(m->vals);
        m->keys = keys;
        m->vals = vals;
        m->cap = cap;
    }
    size_t i = oc_hash(key, m->cap);
    while (m->keys[i] && m->keys[i] != key)
        i = (i + 1) & (m->cap - 1);
    if (!m->keys[i]) {
        m->keys[i] = key;
        m->n++;
    }
    m->vals[i] = val;
    return &m->vals[i];
}

typedef struct OcDefined {
    uint64_t meta;
    uint64_t load;
    int scheduled;
} OcDefined;

typedef struct OcLoad {
    uint64_t cls;
    uint64_t imp;
    uint64_t image;
    int category;
} OcLoad;

typedef struct OcDead {
    struct OcDead *next;
    void *cls;
    void *sel;
    const char *types;
    uint64_t imp;
    char why[];
} OcDead;

static pthread_mutex_t g_oc_lock = PTHREAD_MUTEX_INITIALIZER;
static OcMap g_oc_images;
static OcMap g_oc_swift_only;
static OcMap g_oc_classes;
static OcMap g_oc_protocols;
static OcMap g_oc_skipped;
static OcMap g_oc_deferred;
static OcMap g_oc_twins;
static pthread_mutex_t g_oc_twin_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int g_oc_twin_count;
static OcLoad *g_oc_loads;
static size_t g_oc_loads_n, g_oc_loads_cap;
static uint64_t g_oc_defining;
static OcDead *_Atomic g_oc_dead;

static OcDefined *oc_defined(uint64_t cls)
{
    uint64_t *v = oc_map_find(&g_oc_classes, cls);
    return v ? (OcDefined *)(uintptr_t)*v : NULL;
}

int ocerz_objcbridge_is_defined(uint64_t cls)
{
    pthread_mutex_lock(&g_oc_lock);
    int yes = oc_defined(cls) != NULL;
    pthread_mutex_unlock(&g_oc_lock);
    return yes;
}

static void oc_dead_imp(void *self, void *cmd)
{
    void *start = self ? oc_object_getClass(self) : NULL;
    for (void *c = start; c; c = oc_superclass(c)) {
        for (const OcDead *d = g_oc_dead; d; d = d->next) {
            if (d->cls == c && d->sel == cmd)
                oc_stop("%c[%s %s] is guest code native code cannot call: its type encoding %s has %s",
                        oc_is_meta(c) ? '+' : '-', oc_class_name(c), oc_sel_name(cmd),
                        d->types ? d->types : "(none)", d->why);
        }
    }
    oc_stop("a guest method native code cannot call was called%s%s", start ? " on a " : "",
            start ? oc_class_name(start) : "");
}

void *ocerz_objcbridge_dead_imp(void)
{
    return (void *)oc_dead_imp;
}

uint64_t ocerz_objcbridge_dead_guest_imp(void *cls, void *sel)
{
    for (void *c = cls; c; c = oc_superclass(c))
        for (const OcDead *d = g_oc_dead; d; d = d->next)
            if (d->cls == c && d->sel == sel)
                return d->imp;
    return 0;
}

static void *oc_bury(void *cls, const char *clsname, int meta, void *sel, const char *types, const char *why,
                     uint64_t imp)
{
    size_t len = strlen(why);
    OcDead *d = malloc(sizeof *d + len + 1);
    if (!d)
        oc_stop("no memory to record why a guest method cannot be called");
    d->cls = cls;
    d->sel = sel;
    d->types = types;
    d->imp = imp;
    memcpy(d->why, why, len + 1);
    d->next = g_oc_dead;
    g_oc_dead = d;
    if (oc_logging())
        fprintf(stderr, "ocerz: OBJCLOG[%d] define %c[%s %s] %s has no crossing: %s\n", (int)getpid(),
                meta ? '+' : '-', clsname, oc_sel_name(sel), types ? types : "(none)", why);
    return (void *)oc_dead_imp;
}

static void *oc_imp(void *cls, const char *clsname, int meta, void *sel, const char *types, uint64_t imp)
{
    if (!imp)
        return NULL;
    if (!ocerz_abi_is_guest_code(imp))
        return ocerz_g2h(imp);
    char notation[OCERZ_OBJC_NOTATION_MAX];
    int rc = ocerz_objc_method_notation(types, notation, sizeof notation);
    if (rc != OCERZ_OBJC_OK)
        return oc_bury(cls, clsname, meta, sel, types, ocerz_objc_refusal(rc), imp);
    void *tramp = ocerz_abi_callback_intern(imp, notation);
    if (!tramp)
        return oc_bury(cls, clsname, meta, sel, types, "no slot left in the callback bank", imp);
    if (oc_logging())
        fprintf(stderr, "ocerz: OBJCLOG[%d] define %c[%s %s] %s at %#llx\n", (int)getpid(), meta ? '+' : '-',
                clsname, oc_sel_name(sel), notation, (unsigned long long)imp);
    return tramp;
}

static void *oc_alloc(size_t bytes, const char *what, const char *clsname)
{
    void *p = calloc(1, bytes);
    if (!p)
        oc_stop("no memory for the %s of guest class %s", what, clsname);
    return p;
}

/*
 * A class of the x86_64 shared cache can have a list of lists where a list
 * belongs: the cache's Objective-C optimizer attaches categories to their
 * classes ahead of time and marks the pointer with its low bit.  Each eight-byte
 * entry of that relative_list_list_t holds the header-info index of the image
 * the list came from in its low 16 bits and, above them, the list's offset from
 * the entry, signed.  The lists of images mapped as guests are taken, in the
 * entries' order, categories before the class's own; a category from an image
 * native mode answers natively, UIKitCore's on Swift's _SwiftObject, belongs
 * to a class that is not this one there and is passed over.  An ordinary
 * pointer is the one list.
 */
#define OC_LISTS_MAX 64

static int oc_sublists(uint64_t tagged, uint64_t *lists)
{
    if (!(tagged & 1)) {
        lists[0] = tagged;
        return tagged ? 1 : 0;
    }
    uint64_t ll = tagged & ~1ull;
    uint32_t entsize = oc_u32(ll), count = oc_u32(ll + 4), n = 0;
    if (entsize != 8)
        oc_stop("a list of lists at %#llx has %u-byte entries, which ocerz cannot read", (unsigned long long)ll,
                entsize);
    for (uint32_t i = 0; i < count && n < OC_LISTS_MAX; i++) {
        uint64_t e = ll + 8 + (uint64_t)i * 8, v = oc_word(e);
        int64_t off = (int64_t)v >> 16;
        if (ocerz_cacheguest_objc_header((uint32_t)(v & 0xffff)))
            lists[n++] = e + (uint64_t)off;
    }
    return (int)n;
}

static void *oc_methods(uint64_t tagged, void *cls, const char *clsname, int meta, uint64_t *load)
{
    uint64_t lists[OC_LISTS_MAX];
    int nlists = oc_sublists(tagged, lists);
    OcerzObjcList l[OC_LISTS_MAX];
    uint32_t total = 0;
    for (int k = 0; k < nlists; k++) {
        int rc = ocerz_objc_method_list(lists[k], &l[k]);
        if (rc != OCERZ_OBJC_OK)
            oc_stop("guest class %s has a %s method list at %#llx whose entries are %u bytes, which ocerz"
                    " cannot read", clsname, meta ? "class" : "instance", (unsigned long long)lists[k], l[k].entsize);
        total += l[k].count;
    }
    if (!total)
        return NULL;
    uint8_t *copy = oc_alloc(8 + 24 * (size_t)total, "method list", clsname);
    uint32_t head = 24, count = total, at = 0;
    memcpy(copy, &head, 4);
    memcpy(copy + 4, &count, 4);
    void *load_sel = load ? oc_sel("load") : NULL;
    for (int k = 0; k < nlists; k++) {
        for (uint32_t i = 0; i < l[k].count; i++, at++) {
            OcerzObjcMethod m;
            ocerz_objc_method_at(&l[k], i, &m);
            const char *name = oc_str(m.name);
            if (!name)
                oc_stop("guest class %s has a %s method with no selector", clsname, meta ? "class" : "instance");
            void *sel = oc_sel(name);
            const char *types = oc_str(m.types);
            void *imp = oc_imp(cls, clsname, meta, sel, types, m.imp);
            if (load && sel == load_sel && m.imp)
                *load = m.imp;
            uint64_t w[3] = { (uint64_t)(uintptr_t)sel, (uint64_t)(uintptr_t)types, (uint64_t)(uintptr_t)imp };
            memcpy(copy + 8 + 24 * (size_t)at, w, sizeof w);
        }
    }
    return copy;
}

static void *oc_protocol(uint64_t ref, int depth);

static void oc_protocol_methods(void *proto, uint64_t list, int required, int instance, const char *name)
{
    OcerzObjcList l;
    if (ocerz_objc_method_list(list, &l) != OCERZ_OBJC_OK)
        oc_stop("guest protocol %s has a method list at %#llx whose entries are %u bytes, which ocerz"
                " cannot read", name, (unsigned long long)list, l.entsize);
    for (uint32_t i = 0; i < l.count; i++) {
        OcerzObjcMethod m;
        ocerz_objc_method_at(&l, i, &m);
        if (!m.name)
            continue;
        ((void (*)(void *, void *, const char *, bool, bool))oc_need(&g_oc_protocol_addMethodDescription))(
            proto, oc_sel(oc_str(m.name)), oc_str(m.types), required, instance);
    }
}

static int oc_attrs(uint64_t attrs, OcerzObjcAttribute *out, char *storage, size_t len, const char *owner,
                    const char *prop)
{
    int n = ocerz_objc_property_attributes(oc_str(attrs), out, OC_ATTRS_MAX, storage, len);
    if (n < 0)
        oc_stop("the property %s of %s has attributes \"%.200s\" longer than ocerz reads", prop, owner,
                oc_str(attrs));
    return n;
}

static void oc_protocol_properties(void *proto, uint64_t list, int instance, const char *name)
{
    OcerzObjcList l;
    if (ocerz_objc_property_list(list, &l) != OCERZ_OBJC_OK)
        oc_stop("guest protocol %s has a property list whose entries are %u bytes", name, l.entsize);
    for (uint32_t i = 0; i < l.count; i++) {
        OcerzObjcProperty p;
        OcerzObjcAttribute attrs[OC_ATTRS_MAX];
        char storage[1024];
        ocerz_objc_property_at(&l, i, &p);
        int n = oc_attrs(p.attributes, attrs, storage, sizeof storage, name, oc_str(p.name));
        ((void (*)(void *, const char *, const OcerzObjcAttribute *, unsigned, bool, bool))oc_need(
            &g_oc_protocol_addProperty))(proto, oc_str(p.name), attrs, (unsigned)n, true, instance);
    }
}

static void oc_protocol_extended_types(void *proto, const OcerzObjcProtocol *gp, const char *name)
{
    const uint64_t lists[4] = { gp->instance_methods, gp->class_methods, gp->optional_instance_methods,
                                gp->optional_class_methods };
    uint64_t n = 0;
    uint32_t size;

    if (!gp->extended_types)
        return;
    for (int k = 0; k < 4; k++) {
        OcerzObjcList l;
        if (lists[k] && ocerz_objc_method_list(lists[k], &l) == OCERZ_OBJC_OK)
            n += l.count;
    }
    memcpy(&size, (const char *)proto + OC_PROTOCOL_BASE - 8, sizeof size);
    if (!n || size < OC_PROTOCOL_BASE + 8)
        return;
    const char **types = oc_alloc((size_t)n * sizeof *types, "extended method types", name);
    for (uint64_t i = 0; i < n; i++)
        types[i] = oc_str(oc_word(gp->extended_types + 8 * i));
    memcpy((char *)proto + OC_PROTOCOL_BASE, &types, sizeof types);
}

static void *oc_protocol(uint64_t ref, int depth)
{
    if (!ref)
        return NULL;
    if (!oc_is_guest(ref))
        return ocerz_g2h(ref);
    uint64_t *known = oc_map_find(&g_oc_protocols, ref);
    if (known)
        return (void *)(uintptr_t)*known;

    OcerzObjcProtocol gp;
    if (ocerz_objc_read_protocol(ref, &gp) != OCERZ_OBJC_OK)
        oc_stop("the guest protocol at %#llx has no name", (unsigned long long)ref);
    const char *name = oc_str(gp.name);
    void *native = ((void *(*)(const char *))oc_need(&g_oc_objc_getProtocol))(name);
    if (native) {
        oc_map_put(&g_oc_protocols, ref, (uint64_t)(uintptr_t)native);
        return native;
    }
    if (depth > 64)
        oc_stop("guest protocol %s adopts protocols more than 64 deep", name);

    void *made = ((void *(*)(const char *))oc_need(&g_oc_objc_allocateProtocol))(name);
    if (!made)
        oc_stop("the native runtime would not allocate guest protocol %s", name);
    oc_map_put(&g_oc_protocols, ref, (uint64_t)(uintptr_t)made);
    for (uint64_t i = 0, n = ocerz_objc_protocol_count(gp.protocols); i < n; i++) {
        void *adopted = oc_protocol(ocerz_objc_protocol_ref(gp.protocols, i), depth + 1);
        if (adopted)
            ((void (*)(void *, void *))oc_need(&g_oc_protocol_addProtocol))(made, adopted);
    }
    oc_protocol_methods(made, gp.instance_methods, 1, 1, name);
    oc_protocol_methods(made, gp.class_methods, 1, 0, name);
    oc_protocol_methods(made, gp.optional_instance_methods, 0, 1, name);
    oc_protocol_methods(made, gp.optional_class_methods, 0, 0, name);
    oc_protocol_properties(made, gp.instance_properties, 1, name);
    oc_protocol_properties(made, gp.class_properties, 0, name);
    oc_protocol_extended_types(made, &gp, name);
    ((void (*)(void *))oc_need(&g_oc_objc_registerProtocol))(made);
    if (oc_logging())
        fprintf(stderr, "ocerz: OBJCLOG[%d] define protocol %s\n", (int)getpid(), name);
    return made;
}

static void *oc_protocol_list(uint64_t tagged, const char *owner)
{
    uint64_t lists[OC_LISTS_MAX];
    int nlists = oc_sublists(tagged, lists);
    uint64_t n = 0;
    for (int k = 0; k < nlists; k++)
        n += ocerz_objc_protocol_count(lists[k]);
    if (!n)
        return NULL;
    uint64_t *copy = oc_alloc(8 * ((size_t)n + 1), "protocol list", owner);
    copy[0] = n;
    uint64_t at = 1;
    for (int k = 0; k < nlists; k++)
        for (uint64_t i = 0; i < ocerz_objc_protocol_count(lists[k]); i++)
            copy[at++] = (uint64_t)(uintptr_t)oc_protocol(ocerz_objc_protocol_ref(lists[k], i), 0);
    return copy;
}

typedef struct OcSect {
    uint64_t addr;
    uint64_t size;
} OcSect;

typedef struct OcImage {
    OcSect classlist;
    OcSect nlclslist;
    OcSect catlist;
    OcSect catlist2;
    OcSect nlcatlist;
    OcSect protolist;
    OcSect protorefs;
    OcSect imageinfo;
} OcImage;

static void oc_scan(const uint8_t *mh, int64_t slide, OcImage *im)
{
    static const struct {
        const char *name;
        size_t off;
    } kSects[] = {
        { "__objc_classlist", offsetof(OcImage, classlist) },
        { "__objc_nlclslist", offsetof(OcImage, nlclslist) },
        { "__objc_catlist", offsetof(OcImage, catlist) },
        { "__objc_catlist2", offsetof(OcImage, catlist2) },
        { "__objc_nlcatlist", offsetof(OcImage, nlcatlist) },
        { "__objc_protolist", offsetof(OcImage, protolist) },
        { "__objc_protorefs", offsetof(OcImage, protorefs) },
        { "__objc_imageinfo", offsetof(OcImage, imageinfo) },
    };
    struct mach_header_64 h;
    memset(im, 0, sizeof *im);
    if (!mh)
        return;
    memcpy(&h, mh, sizeof h);
    if (h.magic != MH_MAGIC_64)
        return;
    const uint8_t *lc = mh + sizeof h;
    for (uint32_t i = 0; i < h.ncmds; i++) {
        struct load_command l;
        memcpy(&l, lc, sizeof l);
        if (l.cmdsize < sizeof l)
            break;
        if (l.cmd == LC_SEGMENT_64) {
            struct segment_command_64 seg;
            memcpy(&seg, lc, sizeof seg);
            for (uint32_t s = 0; strncmp(seg.segname, "__DATA", 6) == 0 && s < seg.nsects; s++) {
                struct section_64 sc;
                memcpy(&sc, lc + sizeof seg + (size_t)s * sizeof sc, sizeof sc);
                for (size_t k = 0; k < sizeof kSects / sizeof kSects[0]; k++) {
                    if (strncmp(sc.sectname, kSects[k].name, sizeof sc.sectname) != 0)
                        continue;
                    OcSect *out = (OcSect *)((char *)im + kSects[k].off);
                    if (!out->addr) {
                        out->addr = (uint64_t)((int64_t)sc.addr + slide);
                        out->size = sc.size;
                    }
                }
            }
        }
        lc += l.cmdsize;
    }
}

static const char *oc_ro_name(uint64_t ro)
{
    const char *name = ro ? oc_str(oc_word(ro + 24)) : NULL;
    return name ? name : "(unnamed)";
}

static const char *oc_class_label(uint64_t cls)
{
    if (!cls)
        return "(null)";
    if (!oc_is_guest(cls))
        return oc_class_name(ocerz_g2h(cls));
    OcerzObjcClass c;
    ocerz_objc_read_class(cls, &c);
    return oc_ro_name(c.ro);
}

static uint8_t *oc_ro_copy(uint64_t ro, void *methods, void *protocols, const char *clsname)
{
    uint8_t *copy = oc_alloc(OC_RO_BYTES, "class_ro_t", clsname);
    memcpy(copy, ocerz_g2h(ro), OC_RO_BYTES);
    uint32_t flags;
    memcpy(&flags, copy, 4);
    flags &= ~OC_RO_SWIFT_INIT;
    memcpy(copy, &flags, 4);
    uint64_t m = (uint64_t)(uintptr_t)methods, p = (uint64_t)(uintptr_t)protocols;
    memcpy(copy + 32, &m, 8);
    memcpy(copy + 40, &p, 8);
    uint64_t props;
    memcpy(&props, copy + 64, 8);
    if (props & 1) {
        uint64_t lists[OC_LISTS_MAX];
        int n = oc_sublists(props, lists);
        props = n ? lists[n - 1] : 0;
        memcpy(copy + 64, &props, 8);
    }
    return copy;
}

static void oc_install_pair(uint64_t addr, const OcerzObjcClass *c, const OcerzObjcRo *ro,
                            const OcerzObjcClass *mc, const OcerzObjcRo *mro, const char *name, uint64_t *load)
{
    void *cls = ocerz_g2h(addr), *meta = ocerz_g2h(c->isa);
    void *protos = oc_protocol_list(ro->base_protocols, name);
    void *mprotos =
        mro->base_protocols == ro->base_protocols ? protos : oc_protocol_list(mro->base_protocols, name);
    void *im = oc_methods(ro->base_methods, cls, name, 0, NULL);
    void *cm = oc_methods(mro->base_methods, meta, name, 1, load);
    uint8_t *rocopy = oc_ro_copy(c->ro, im, protos, name);
    uint8_t *mrocopy = oc_ro_copy(mc->ro, cm, mprotos, name);

    uint64_t empty = ocerz_h2g(oc_need(&g_oc_empty_cache));
    ocerz_st(addr + 16, 8, empty);
    ocerz_st(addr + 24, 8, 0);
    ocerz_st(addr + 32, 8, ocerz_h2g(rocopy) | c->swift);
    ocerz_st(c->isa + 16, 8, empty);
    ocerz_st(c->isa + 24, 8, 0);
    ocerz_st(c->isa + 32, 8, ocerz_h2g(mrocopy) | mc->swift);
}

static void oc_record(uint64_t addr, uint64_t meta, uint64_t load, const char *name)
{
    OcDefined *d = oc_alloc(sizeof *d, "record", name);
    d->meta = meta;
    d->load = load;
    oc_map_put(&g_oc_classes, addr, (uint64_t)(uintptr_t)d);
}

static void oc_note_twin(uint64_t addr, uint64_t meta, uint64_t ro)
{
    const char *name = ro ? oc_str(oc_word(ro + 24)) : NULL;
    if (!name || !*name || !ocerz_dyld_guest_root_containing(addr))
        return;
    void *cls = ocerz_g2h(addr);
    void *named = ((void *(*)(const char *))oc_need(&g_oc_objc_lookUpClass))(name);
    uint64_t native = (uint64_t)(uintptr_t)named;
    if (!named || named == cls || ocerz_host_in_guest_reservation(named))
        return;
    void *native_meta = oc_object_getClass(named);
    pthread_mutex_lock(&g_oc_twin_lock);
    int first = oc_map_find(&g_oc_twins, native) == NULL;
    if (first) {
        oc_map_put(&g_oc_twins, native, addr);
        if (native_meta && meta)
            oc_map_put(&g_oc_twins, (uint64_t)(uintptr_t)native_meta, meta);
        atomic_fetch_add(&g_oc_twin_count, 1);
    }
    pthread_mutex_unlock(&g_oc_twin_lock);
    if (first && oc_logging())
        fprintf(stderr, "ocerz: OBJCLOG[%d] guest class %s at %#llx has a native twin of the same name at %p,"
                        " and the guest's own lookups of that name answer the guest's class\n",
                (int)getpid(), name, (unsigned long long)addr, named);
}

uint64_t ocerz_objcbridge_unrealized_ro(uint64_t cls)
{
    OcerzObjcClass c;
    OcerzObjcRo ro;
    if (!cls || !oc_is_guest(cls) || ocerz_objc_read_class(cls, &c) != OCERZ_OBJC_OK || !c.ro ||
        ocerz_objc_read_ro(c.ro, &ro) != OCERZ_OBJC_OK || (ro.flags & (OC_RO_FUTURE | OC_RO_REALIZED)))
        return 0;
    return c.ro;
}

void ocerz_objcbridge_note_twin(uint64_t cls, uint64_t ro)
{
    OcerzObjcClass c;
    if (cls && ro && ocerz_objc_read_class(cls, &c) == OCERZ_OBJC_OK)
        oc_note_twin(cls, c.isa, ro);
}

uint64_t ocerz_objcbridge_guest_twin(const void *native)
{
    if (!native || !atomic_load(&g_oc_twin_count))
        return 0;
    pthread_mutex_lock(&g_oc_twin_lock);
    uint64_t *twin = oc_map_find(&g_oc_twins, (uint64_t)(uintptr_t)native);
    uint64_t guest = twin ? *twin : 0;
    pthread_mutex_unlock(&g_oc_twin_lock);
    return guest;
}

static int oc_read_pair(uint64_t addr, OcerzObjcClass *c, OcerzObjcRo *ro, OcerzObjcClass *mc, OcerzObjcRo *mro)
{
    return ocerz_objc_read_class(addr, c) == OCERZ_OBJC_OK && ocerz_objc_read_ro(c->ro, ro) == OCERZ_OBJC_OK &&
           c->isa && ocerz_objc_read_class(c->isa, mc) == OCERZ_OBJC_OK &&
           ocerz_objc_read_ro(mc->ro, mro) == OCERZ_OBJC_OK && (mro->flags & OC_RO_META);
}

static void oc_define_class(uint64_t addr, uint32_t image_flags)
{
    if (oc_defined(addr))
        return;
    OcerzObjcClass c, mc;
    OcerzObjcRo ro, mro;
    int rc = ocerz_objc_read_class(addr, &c);
    if (rc != OCERZ_OBJC_OK)
        oc_stop("guest class at %#llx has no class_ro_t", (unsigned long long)addr);
    ocerz_objc_read_ro(c.ro, &ro);
    const char *name = oc_ro_name(c.ro);
    if (ro.flags & OC_RO_SWIFT_INIT) {
        OCERZ_LOG("objc: guest class %s at %#llx is a Swift class its runtime initializes, and waits for it\n",
                  name, (unsigned long long)addr);
        oc_map_put(&g_oc_deferred, addr, 1);
        return;
    }
    if (ro.flags & (OC_RO_FUTURE | OC_RO_REALIZED))
        oc_stop("guest class %s carries class_ro_t flags %#x that only a running runtime sets", name, ro.flags);
    int root = (ro.flags & OC_RO_ROOT) != 0;
    if (!root && !c.superclass) {
        OCERZ_LOG("objc: guest class %s at %#llx has a null superclass, as a class whose weak-linked superclass the host lacks does,"
                  " and is left out\n", name, (unsigned long long)addr);
        oc_map_put(&g_oc_skipped, addr, 1);
        return;
    }
    if (!root && oc_is_guest(c.superclass) && !oc_defined(c.superclass)) {
        if (oc_map_find(&g_oc_deferred, c.superclass)) {
            OCERZ_LOG("objc: guest class %s at %#llx has the superclass %s, which waits for the Swift runtime,"
                      " and waits with it\n", name, (unsigned long long)addr, oc_class_label(c.superclass));
            oc_map_put(&g_oc_deferred, addr, 1);
            return;
        }
        if (oc_map_find(&g_oc_skipped, c.superclass)) {
            OCERZ_LOG("objc: guest class %s at %#llx has the superclass %s at %#llx, which was left out,"
                      " and is left out\n", name, (unsigned long long)addr,
                      oc_class_label(c.superclass), (unsigned long long)c.superclass);
            oc_map_put(&g_oc_skipped, addr, 1);
            return;
        }
        oc_stop("guest class %s has the superclass %s at %#llx, which is not a class ocerz has defined", name,
                oc_class_label(c.superclass), (unsigned long long)c.superclass);
    }
    if (!oc_is_guest(c.isa) || ocerz_objc_read_class(c.isa, &mc) != OCERZ_OBJC_OK ||
        ocerz_objc_read_ro(mc.ro, &mro) != OCERZ_OBJC_OK || !(mro.flags & OC_RO_META))
        oc_stop("guest class %s has no guest metaclass at %#llx", name, (unsigned long long)c.isa);

    void *cls = ocerz_g2h(addr);
    uint64_t load = 0;
    oc_install_pair(addr, &c, &ro, &mc, &mro, name, &load);
    struct {
        uint32_t version;
        uint32_t flags;
    } info = { 0, image_flags };
    void *got = ((void *(*)(void *, void *))oc_need(&g_oc_readClassPair))(cls, &info);
    if (got != cls)
        oc_stop("the native runtime would not read guest class %s at %#llx (objc_readClassPair gave %p)", name,
                (unsigned long long)addr, got);

    oc_record(addr, c.isa, load, name);
    oc_note_twin(addr, c.isa, c.ro);
    if (oc_logging())
        fprintf(stderr, "ocerz: OBJCLOG[%d] define %sclass %s at %#llx, superclass %s, %u bytes\n", (int)getpid(),
                c.swift ? "Swift " : root ? "root " : "", name, (unsigned long long)addr,
                root ? "(none)" : oc_class_label(c.superclass), ro.instance_size);
}

static int oc_prepare_locked(uint64_t addr, int depth)
{
    if (oc_defined(addr))
        return 1;
    OcerzObjcClass c, mc;
    OcerzObjcRo ro, mro;
    if (depth > 64 || !oc_read_pair(addr, &c, &ro, &mc, &mro) || (ro.flags & OC_RO_REALIZED))
        return 0;
    if (c.superclass && oc_map_find(&g_oc_deferred, c.superclass))
        oc_prepare_locked(c.superclass, depth + 1);
    const char *name = oc_ro_name(c.ro);
    uint64_t load = 0;
    oc_install_pair(addr, &c, &ro, &mc, &mro, name, &load);
    oc_record(addr, c.isa, 0, name);
    uint64_t *deferred = oc_map_find(&g_oc_deferred, addr);
    if (deferred)
        *deferred = 0;
    if (oc_logging())
        fprintf(stderr, "ocerz: OBJCLOG[%d] prepare Swift-initialized class %s at %#llx, superclass %s, %u bytes\n",
                (int)getpid(), name, (unsigned long long)addr, oc_class_label(c.superclass), ro.instance_size);
    return 0;
}

static void oc_late_define_locked(uint64_t addr, int depth)
{
    OcerzObjcClass c, mc;
    OcerzObjcRo ro, mro;
    if (depth > 64 || oc_defined(addr) || oc_map_find(&g_oc_deferred, addr) || oc_map_find(&g_oc_skipped, addr) ||
        !oc_read_pair(addr, &c, &ro, &mc, &mro) || (ro.flags & (OC_RO_SWIFT_INIT | OC_RO_FUTURE | OC_RO_REALIZED)))
        return;
    if (c.superclass && oc_is_guest(c.superclass) && !oc_defined(c.superclass))
        oc_late_define_locked(c.superclass, depth + 1);
    const char *name = oc_ro_name(c.ro);
    uint64_t load = 0;
    oc_install_pair(addr, &c, &ro, &mc, &mro, name, &load);
    struct {
        uint32_t version;
        uint32_t flags;
    } info = { 0, 0 };
    void *cls = ocerz_g2h(addr);
    void *got = ((void *(*)(void *, void *))oc_need(&g_oc_readClassPair))(cls, &info);
    if (got != cls)
        oc_stop("the native runtime would not read guest class %s at %#llx when it was first used"
                " (objc_readClassPair gave %p)", name, (unsigned long long)addr, got);
    oc_record(addr, c.isa, 0, name);
    oc_note_twin(addr, c.isa, c.ro);
    if (oc_logging())
        fprintf(stderr, "ocerz: OBJCLOG[%d] define %sclass %s at %#llx when first used, superclass %s, %u bytes\n",
                (int)getpid(), c.swift ? "Swift " : "", name, (unsigned long long)addr,
                oc_class_label(c.superclass), ro.instance_size);
}

void ocerz_objcbridge_ensure_object(void *obj)
{
    uint64_t o = (uint64_t)(uintptr_t)obj;
    if (!o || (o & 1) || (o >> 63))
        return;
    uint64_t g = ocerz_h2g(obj);
    void *isa = oc_object_getClass(obj);
    uint64_t c = isa ? ocerz_h2g(isa) : 0;
    if (!oc_is_guest(c))
        return;
    pthread_mutex_lock(&g_oc_lock);
    if (!(oc_is_guest(g) && oc_defined(g)) && !oc_defined(c)) {
        OcerzObjcClass cc;
        OcerzObjcRo r;
        int meta = ocerz_objc_read_class(c, &cc) == OCERZ_OBJC_OK && ocerz_objc_read_ro(cc.ro, &r) == OCERZ_OBJC_OK &&
                   (r.flags & OC_RO_META);
        if (meta && oc_is_guest(g))
            oc_late_define_locked(g, 0);
        else if (!meta)
            oc_late_define_locked(c, 0);
    }
    pthread_mutex_unlock(&g_oc_lock);
}

void ocerz_objcbridge_ensure_class(void *cls)
{
    uint64_t c = (uint64_t)(uintptr_t)cls;
    if (!c || !oc_is_guest(ocerz_h2g(cls)))
        return;
    pthread_mutex_lock(&g_oc_lock);
    oc_late_define_locked(ocerz_h2g(cls), 0);
    pthread_mutex_unlock(&g_oc_lock);
}

int ocerz_objcbridge_prepare_class(uint64_t addr)
{
    if (!addr)
        return 0;
    pthread_mutex_lock(&g_oc_lock);
    int known = oc_prepare_locked(addr, 0);
    pthread_mutex_unlock(&g_oc_lock);
    return known;
}

static int oc_peek(uint64_t haddr, uint64_t *out)
{
    mach_vm_size_t got = 0;
    return mach_vm_read_overwrite(mach_task_self(), (mach_vm_address_t)haddr, 8,
                                  (mach_vm_address_t)(uintptr_t)out, &got) == KERN_SUCCESS && got == 8;
}

int ocerz_objcbridge_guest_swift_object(const void *obj)
{
    uint64_t o = (uint64_t)(uintptr_t)obj;
    if (!o || (o >> 63) || (o & 7))
        return 0;
    uint64_t isa = *(const uint64_t *)obj;
    if (!isa || (isa & 7))
        return 0;
    const uint8_t *cls = ocerz_g2h(isa);
    if (!(*(const uint64_t *)(cls + 32) & OC_SWIFT_STABLE) || !(*(const uint32_t *)(cls + 40) & OC_SWIFT_RC))
        return 0;
    return ocerz_host_in_guest_reservation(ocerz_g2h(*(const uint64_t *)(cls - 16)));
}

int ocerz_objcbridge_swift_destroy_fault(uint64_t pc, uint64_t context)
{
    uint64_t isa, destroy;
    if (!context || !ocerz_host_in_guest_reservation((const void *)(uintptr_t)pc) || !oc_peek(context, &isa) ||
        !isa || (isa & 7) || !oc_peek((uint64_t)(uintptr_t)ocerz_g2h(isa - 16), &destroy))
        return 0;
    return (uint64_t)(uintptr_t)ocerz_g2h(destroy) == pc;
}

void ocerz_objcbridge_swift_destroy(void *object, uint64_t destroy)
{
    int entered = errno;
    OcerzCPU *cpu = ocerz_vm_current_cpu();
    if (!cpu)
        cpu = ocerz_thread_attach(ocerz_vm_process());
    if (!cpu || !cpu->vm) {
        fprintf(stderr, "ocerz: objc: native code released the last reference to guest Swift object %p on a thread"
                        " no guest personality could be attached to, so its destroy function %#llx cannot run\n",
                object, (unsigned long long)ocerz_h2g((const void *)(uintptr_t)destroy));
        _exit(OCERZ_BRIDGE_UNIMPL_EXIT);
    }
    if (cpu->vm->exited)
        return;
    if (oc_logging())
        fprintf(stderr, "ocerz: OBJCLOG[%d] native code destroys guest Swift object %p through %#llx\n",
                (int)getpid(), object, (unsigned long long)ocerz_h2g((const void *)(uintptr_t)destroy));
    uint64_t stack_top = (cpu->gpr[OCERZ_RSP] - 128) & ~0xfull;
    struct OcerzBridgeFrame saved;
    ocerz_bridge_guest_enter(&saved);
    uint64_t fpcr = ocerz_abi_round_swap(ocerz_abi_round_of_mxcsr(cpu->mxcsr));
    ocerz_vm_call_swift_context(cpu->vm, ocerz_h2g((const void *)(uintptr_t)destroy), ocerz_h2g(object), stack_top);
    ocerz_abi_round_swap(fpcr & OCERZ_ABI_ROUND_MASK);
    ocerz_bridge_guest_leave(&saved);
    errno = entered;
}

static void *oc_category_class(const OcerzObjcCategory *cat, uint64_t addr)
{
    const char *catname = oc_str(cat->name);
    if (!cat->cls) {
        OCERZ_LOG("objc: category %s at %#llx names no class, as a category on a missing weak class does,"
                  " and is left out\n", catname ? catname : "(unnamed)", (unsigned long long)addr);
        return NULL;
    }
    if (oc_is_guest(cat->cls) && !oc_defined(cat->cls))
        oc_stop("guest category %s is on the class %s at %#llx, which is not a class ocerz has defined",
                catname ? catname : "(unnamed)", oc_class_label(cat->cls), (unsigned long long)cat->cls);
    return ocerz_g2h(cat->cls);
}

static void oc_category_methods(void *cls, uint64_t list, int meta, const char *catname)
{
    OcerzObjcList l;
    const char *clsname = oc_class_name(cls);
    if (ocerz_objc_method_list(list, &l) != OCERZ_OBJC_OK)
        oc_stop("guest category %s on %s has a method list whose entries are %u bytes, which ocerz cannot read",
                catname, clsname, l.entsize);
    for (uint32_t i = 0; i < l.count; i++) {
        OcerzObjcMethod m;
        ocerz_objc_method_at(&l, i, &m);
        const char *name = oc_str(m.name);
        if (!name)
            continue;
        void *sel = oc_sel(name);
        const char *types = oc_str(m.types);
        void *imp = oc_imp(cls, clsname, meta, sel, types, m.imp);
        ((void *(*)(void *, void *, void *, const char *))oc_need(&g_oc_class_replaceMethod))(cls, sel, imp,
                                                                                               types);
    }
}

static void oc_category_properties(void *cls, uint64_t list, const char *catname)
{
    OcerzObjcList l;
    if (ocerz_objc_property_list(list, &l) != OCERZ_OBJC_OK)
        oc_stop("guest category %s has a property list whose entries are %u bytes", catname, l.entsize);
    for (uint32_t i = 0; i < l.count; i++) {
        OcerzObjcProperty p;
        OcerzObjcAttribute attrs[OC_ATTRS_MAX];
        char storage[1024];
        ocerz_objc_property_at(&l, i, &p);
        int n = oc_attrs(p.attributes, attrs, storage, sizeof storage, catname, oc_str(p.name));
        ((bool (*)(void *, const char *, const OcerzObjcAttribute *, unsigned))oc_need(
            &g_oc_class_addProperty))(cls, oc_str(p.name), attrs, (unsigned)n);
    }
}

static void oc_define_category(uint64_t addr, uint32_t image_flags)
{
    OcerzObjcCategory cat;
    if (ocerz_objc_read_category(addr, (image_flags & OC_IMAGE_CLASS_PROPERTIES) != 0, &cat) != OCERZ_OBJC_OK)
        return;
    void *cls = oc_category_class(&cat, addr);
    if (!cls)
        return;
    const char *catname = oc_str(cat.name) ? oc_str(cat.name) : "(unnamed)";
    void *meta = oc_object_getClass(cls);
    oc_category_methods(cls, cat.instance_methods, 0, catname);
    oc_category_methods(meta, cat.class_methods, 1, catname);
    for (uint64_t i = 0, n = ocerz_objc_protocol_count(cat.protocols); i < n; i++) {
        void *proto = oc_protocol(ocerz_objc_protocol_ref(cat.protocols, i), 0);
        if (proto)
            ((bool (*)(void *, void *))oc_need(&g_oc_class_addProtocol))(cls, proto);
    }
    oc_category_properties(cls, cat.instance_properties, catname);
    oc_category_properties(meta, cat.class_properties, catname);
    if (oc_logging())
        fprintf(stderr, "ocerz: OBJCLOG[%d] define category %s(%s)\n", (int)getpid(), oc_class_name(cls),
                catname);
}

static void oc_queue_load(uint64_t cls, uint64_t imp, int category)
{
    if (g_oc_loads_n == g_oc_loads_cap) {
        size_t cap = g_oc_loads_cap ? g_oc_loads_cap * 2 : 64;
        OcLoad *grown = realloc(g_oc_loads, cap * sizeof *grown);
        if (!grown)
            oc_stop("no memory to queue +load methods");
        g_oc_loads = grown;
        g_oc_loads_cap = cap;
    }
    g_oc_loads[g_oc_loads_n].cls = cls;
    g_oc_loads[g_oc_loads_n].imp = imp;
    g_oc_loads[g_oc_loads_n].image = g_oc_defining;
    g_oc_loads[g_oc_loads_n].category = category;
    g_oc_loads_n++;
}

static void oc_schedule_class(uint64_t cls)
{
    OcDefined *d = oc_defined(cls);
    if (!d || d->scheduled)
        return;
    OcerzObjcClass c;
    ocerz_objc_read_class(cls, &c);
    if (oc_is_guest(c.superclass))
        oc_schedule_class(c.superclass);
    d->scheduled = 1;
    if (d->load)
        oc_queue_load(cls, d->load, 0);
}

static void oc_schedule_category(uint64_t addr, uint32_t image_flags)
{
    OcerzObjcCategory cat;
    OcerzObjcList l;
    if (ocerz_objc_read_category(addr, (image_flags & OC_IMAGE_CLASS_PROPERTIES) != 0, &cat) != OCERZ_OBJC_OK ||
        !cat.cls || ocerz_objc_method_list(cat.class_methods, &l) != OCERZ_OBJC_OK)
        return;
    for (uint32_t i = 0; i < l.count; i++) {
        OcerzObjcMethod m;
        ocerz_objc_method_at(&l, i, &m);
        const char *name = oc_str(m.name);
        if (name && m.imp && strcmp(name, "load") == 0) {
            oc_queue_load(cat.cls, m.imp, 1);
            return;
        }
    }
}

/*
 * Which image a class came from.  Foundation's +[NSBundle bundleForClass:] asks class_getImageName, and libobjc
 * asks the host's dyld, which never heard of a guest image: every guest class then answered the main bundle, and
 * a framework's resources were not found in it (Sparkle's nibs, in Sequel Pro).  A guest class lives in its
 * image's own memory, since objc_readClassPair realizes it in place, so the image whose segments hold it is
 * the answer; any other class goes to the hook before ours.
 */
static bool (*g_oc_prev_image_name)(void *cls, const char **out);

static bool oc_guest_image_name(void *cls, const char **out)
{
    if (cls && ocerz_host_in_guest_space(cls)) {
        const char *name = ocerz_dyld_path_containing(ocerz_h2g(cls));
        if (name) {
            *out = name;
            return true;
        }
    }
    return g_oc_prev_image_name ? g_oc_prev_image_name(cls, out) : false;
}

static void oc_hook_image_names(void)
{
    static int done;
    if (done || getenv("OCERZ_NO_GUEST_IMAGE_NAME"))
        return;
    done = 1;
    ((void (*)(void *, void *))oc_need(&g_oc_setHook_getImageName))((void *)oc_guest_image_name,
                                                                    (void *)&g_oc_prev_image_name);
}

int ocerz_objcbridge_define_images(const uint8_t *const *mhs, const int64_t *slides, int n)
{
    if (n <= 0)
        return 0;
    OcImage *im = calloc((size_t)n, sizeof *im);
    uint32_t *flags = calloc((size_t)n, sizeof *flags);
    int *take = calloc((size_t)n, sizeof *take);
    if (!im || !flags || !take)
        oc_stop("no memory to define %d guest images", n);
    pthread_mutex_lock(&g_oc_lock);
    int any = 0, nclasses = 0;
    for (int i = 0; i < n; i++) {
        uint64_t key = (uint64_t)(uintptr_t)mhs[i];
        oc_scan(mhs[i], slides[i], &im[i]);
        if ((!im[i].classlist.size && !im[i].catlist.size && !im[i].catlist2.size && !im[i].protolist.size &&
             !im[i].protorefs.size) || oc_map_find(&g_oc_images, key))
            continue;
        oc_map_put(&g_oc_images, key, 1);
        take[i] = 1;
        any = 1;
        flags[i] = im[i].imageinfo.size >= 8 ? oc_u32(im[i].imageinfo.addr + 4) : 0;
        nclasses += (int)(im[i].classlist.size / 8);
    }
    if (!any) {
        pthread_mutex_unlock(&g_oc_lock);
        free(im);
        free(flags);
        free(take);
        return 0;
    }
    oc_hook_image_names();
    int defined = 0;

    for (int i = 0; i < n; i++) {
        if (!take[i])
            continue;
        for (uint64_t off = 0; off + 8 <= im[i].protolist.size; off += 8)
            oc_protocol(oc_word(im[i].protolist.addr + off), 0);
        for (uint64_t off = 0; off + 8 <= im[i].protorefs.size; off += 8) {
            uint64_t word = im[i].protorefs.addr + off, ref = oc_word(word);
            void *native = oc_protocol(ref, 0);
            if (native && ocerz_h2g(native) != ref)
                ocerz_st(word, 8, ocerz_h2g(native));
        }
    }

    if (nclasses > 0) {
        uint64_t *classes = malloc((size_t)nclasses * sizeof *classes);
        uint64_t *supers = malloc((size_t)nclasses * sizeof *supers);
        uint32_t *cflags = malloc((size_t)nclasses * sizeof *cflags);
        int *order = malloc((size_t)nclasses * sizeof *order);
        if (!classes || !supers || !cflags || !order)
            oc_stop("no memory to order %d guest classes", nclasses);
        int k = 0;
        for (int i = 0; i < n; i++) {
            if (!take[i])
                continue;
            int swift_only = oc_map_find(&g_oc_swift_only, (uint64_t)(uintptr_t)mhs[i]) != NULL;
            for (uint64_t off = 0; off + 8 <= im[i].classlist.size; off += 8) {
                uint64_t cls = oc_word(im[i].classlist.addr + off);
                OcerzObjcClass c;
                ocerz_objc_read_class(cls, &c);
                if (swift_only && !c.swift)
                    continue;
                classes[k] = cls;
                supers[k] = c.superclass;
                cflags[k] = flags[i];
                k++;
            }
        }
        nclasses = k;
        int culprit = -1;
        int rc = ocerz_objc_class_order(classes, supers, nclasses, order, &culprit);
        if (rc == OCERZ_OBJC_CYCLE)
            oc_stop("guest class %s is its own superclass, through a chain of superclasses",
                    oc_class_label(classes[culprit]));
        if (rc != OCERZ_OBJC_OK)
            oc_stop("cannot order %d guest classes by superclass: %s", nclasses, ocerz_objc_refusal(rc));
        for (int c = 0; c < nclasses; c++)
            oc_define_class(classes[order[c]], cflags[order[c]]);
        defined += nclasses;
        free(classes);
        free(supers);
        free(cflags);
        free(order);
    }

    for (int i = 0; i < n; i++) {
        if (!take[i] || oc_map_find(&g_oc_swift_only, (uint64_t)(uintptr_t)mhs[i]))
            continue;
        for (uint64_t off = 0; off + 8 <= im[i].catlist.size; off += 8, defined++)
            oc_define_category(oc_word(im[i].catlist.addr + off), flags[i]);
        for (uint64_t off = 0; off + 8 <= im[i].catlist2.size; off += 8, defined++)
            oc_define_category(oc_word(im[i].catlist2.addr + off), flags[i]);
    }

    for (int i = 0; i < n; i++) {
        if (!take[i] || oc_map_find(&g_oc_swift_only, (uint64_t)(uintptr_t)mhs[i]))
            continue;
        g_oc_defining = (uint64_t)(uintptr_t)mhs[i];
        for (uint64_t off = 0; off + 8 <= im[i].nlclslist.size; off += 8)
            oc_schedule_class(oc_word(im[i].nlclslist.addr + off));
        for (uint64_t off = 0; off + 8 <= im[i].nlcatlist.size; off += 8)
            oc_schedule_category(oc_word(im[i].nlcatlist.addr + off), flags[i]);
    }
    g_oc_defining = 0;
    pthread_mutex_unlock(&g_oc_lock);
    free(im);
    free(flags);
    free(take);
    return defined;
}

void ocerz_objcbridge_swift_only(const uint8_t *mh)
{
    pthread_mutex_lock(&g_oc_lock);
    oc_map_put(&g_oc_swift_only, (uint64_t)(uintptr_t)mh, 1);
    pthread_mutex_unlock(&g_oc_lock);
}

int ocerz_objcbridge_define_image(const uint8_t *mh, int64_t slide)
{
    return ocerz_objcbridge_define_images(&mh, &slide, 1);
}

static int oc_run_load_list(struct OcerzVM *vm, const OcLoad *loads, size_t n, uint64_t stack_top)
{
    int ran = 0;
    void *pool = ((void *(*)(void))oc_need(&g_oc_pool_push))();
    uint64_t sel = ocerz_h2g(oc_sel("load"));
    for (size_t i = 0; i < n && !vm->exited; i++) {
        if (oc_logging())
            fprintf(stderr, "ocerz: OBJCLOG[%d] +[%s load]%s at %#llx\n", (int)getpid(),
                    oc_class_name(ocerz_g2h(loads[i].cls)), loads[i].category ? " (category)" : "",
                    (unsigned long long)loads[i].imp);
        uint64_t args[2] = { loads[i].cls, sel };
        ocerz_vm_call(vm, loads[i].imp, args, 2, stack_top);
        ran++;
    }
    if (!vm->exited)
        ((void (*)(void *))oc_need(&g_oc_pool_pop))(pool);
    return ran;
}

static _Atomic int g_oc_swift_bases_connected;

static void oc_connect_swift_bases(struct OcerzVM *vm, uint64_t stack_top)
{
    if (atomic_load(&g_oc_swift_bases_connected) || vm->exited)
        return;
    uint64_t fn = ocerz_dyld_native_image_export("/usr/lib/swift/libswiftCore.dylib",
                                                 "_swift_stdlib_connectNSBaseClasses");
    if (!fn || !ocerz_host_in_guest_reservation(ocerz_g2h(fn)) || atomic_exchange(&g_oc_swift_bases_connected, 1))
        return;
    if (oc_logging())
        fprintf(stderr, "ocerz: OBJCLOG[%d] swift_stdlib_connectNSBaseClasses at %#llx runs now\n", (int)getpid(),
                (unsigned long long)fn);
    ocerz_vm_call(vm, fn, NULL, 0, stack_top);
}

int ocerz_objcbridge_run_loads(struct OcerzVM *vm, uint64_t stack_top)
{
    int ran = 0;
    for (;;) {
        pthread_mutex_lock(&g_oc_lock);
        OcLoad *loads = g_oc_loads;
        size_t n = g_oc_loads_n;
        g_oc_loads = NULL;
        g_oc_loads_n = g_oc_loads_cap = 0;
        pthread_mutex_unlock(&g_oc_lock);
        if (!n) {
            free(loads);
            oc_connect_swift_bases(vm, stack_top);
            return ran;
        }
        ran += oc_run_load_list(vm, loads, n, stack_top);
        free(loads);
        if (vm->exited)
            return ran;
    }
}

int ocerz_objcbridge_run_image_loads(struct OcerzVM *vm, const uint8_t *mh, uint64_t stack_top)
{
    uint64_t key = (uint64_t)(uintptr_t)mh;
    pthread_mutex_lock(&g_oc_lock);
    size_t n = 0, kept = 0;
    OcLoad *mine = g_oc_loads_n ? malloc(g_oc_loads_n * sizeof *mine) : NULL;
    for (size_t i = 0; i < g_oc_loads_n; i++) {
        if (g_oc_loads[i].image == key && mine)
            mine[n++] = g_oc_loads[i];
        else
            g_oc_loads[kept++] = g_oc_loads[i];
    }
    g_oc_loads_n = kept;
    pthread_mutex_unlock(&g_oc_lock);
    int ran = n ? oc_run_load_list(vm, mine, n, stack_top) : 0;
    free(mine);
    oc_connect_swift_bases(vm, stack_top);
    return ran;
}
