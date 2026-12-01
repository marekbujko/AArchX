/*
 * Images of the Mac's own x86_64 shared cache run as guest libraries in
 * native mode (src/cacheguest.c).
 *
 * Off unless OCERZ_NATIVE_CACHE_SWIFT=1.  The loader asks
 * ocerz_cacheguest_wants whether a library should come from the cache, maps it
 * in place with ocerz_cacheguest_map_image, gives it a host-side file image of
 * its own load commands and symbols from ocerz_cacheguest_slice, and once the
 * launch's libraries are all loaded asks for the cache's patch-table uses of
 * every library native mode answers, to point them at the native answers.
 */
#ifndef OCERZ_CACHEGUEST_H
#define OCERZ_CACHEGUEST_H

#include <stddef.h>
#include <stdint.h>

/* native mode with OCERZ_NATIVE_CACHE_SWIFT=1 and a readable x86_64 cache */
int ocerz_cacheguest_enabled(void);

/* the cache image a path names (its own path, an install name or one of the cache's aliases), or -1 */
int ocerz_cacheguest_find(const char *path);
const char *ocerz_cacheguest_path(int image);
int ocerz_cacheguest_count(void);

/* whether a library the loader is about to look for should be taken from the cache: 2 before the guest
   root is consulted (the Swift runtime and its overlays), 1 after it, 0 never */
int ocerz_cacheguest_wants(const char *install_name);

/* the one slide the whole cache is mapped with, which puts its window at the top of the guest arena; every
   address this interface hands out or takes is slid, and an image's own load commands are not */
uint64_t ocerz_cacheguest_slide(void);

/* the mach header address of a cache image, slid, which is where it is mapped */
uint64_t ocerz_cacheguest_header(int image);

/* maps an image's segments at their cache addresses, together with its subcache's coalesced GOT and the
   Objective-C strings every image's metadata points at; 0 on success */
int ocerz_cacheguest_map_image(int image);

/* a malloc'd Mach-O file image of a cache image: its load commands, export trie and symbols, with
   LINKEDIT offsets that point into the buffer and no fixups; segments keep their cache addresses */
uint8_t *ocerz_cacheguest_slice(int image, size_t *len_out);

/* the cache image whose segments hold addr, or -1 */
int ocerz_cacheguest_image_at(uint64_t addr);

/* what an address in the cache is: the image and the exported name at or before it, for reports */
const char *ocerz_cacheguest_describe(uint64_t addr, char *buf, size_t n);

/* every use, in a mapped image or a mapped GOT, of an export of image `exporter` that the patch table
   lists; visit returns nonzero to stop */
typedef int (*OcerzCacheUseVisit)(void *ctx, const char *name, uint64_t location, uint64_t addend, int got);
void ocerz_cacheguest_each_use(int exporter, OcerzCacheUseVisit visit, void *ctx);

/* the base relative method lists in the cache measure their selector offsets from (@selector(🤯)),
   when addr lies in the cache and cache guests are in use; 0 otherwise */
uint64_t ocerz_cacheguest_selector_base(uint64_t addr);

/* every pointer the slide info lists in [lo, hi), with the target it holds */
typedef void (*OcerzCacheSlotVisit)(void *ctx, uint64_t location, uint64_t target);
void ocerz_cacheguest_each_slot(uint64_t lo, uint64_t hi, OcerzCacheSlotVisit visit, void *ctx);

/* segment n of a cache image: 0 when there is none */
int ocerz_cacheguest_segment(int image, int n, char name[17], uint64_t *vmaddr, uint64_t *vmsize);

/* OCERZ_CACHEGUEST_LOG: 1 reports each binding pass, 2 also every pointer into a native library the passes
   left alone */
int ocerz_cacheguest_logging(void);

/* whether the page of a slid cache address is mapped */
int ocerz_cacheguest_mapped(uint64_t slid);

/* a pointer stored in the cache at a slid address, read from the cache's file whether or not the page is
   mapped, unpacked and slid; and a string there */
uint64_t ocerz_cacheguest_peek_pointer(uint64_t slid);
const char *ocerz_cacheguest_peek_cstr(uint64_t slid);

/* whether a cache image exports Swift names; and whether it exports little else (fewer than 50 other names) */
int ocerz_cacheguest_exports_swift(int image);
int ocerz_cacheguest_swift_only(int image);

/* the nth other name a member of libSystem re-exports export `name` of image `image` under (libsystem_c's
   strncmp for libsystem_platform's _platform_strncmp), or NULL */
const char *ocerz_cacheguest_alias(int image, const char *name, int nth);

/* the slid header of the image at an index of the cache's Objective-C header-info table, which the
   entries of a preattached list of lists name, when that image is mapped as a guest; 0 otherwise */
uint64_t ocerz_cacheguest_objc_header(uint32_t index);

#endif
