/*
 * Libraries of the Mac's own x86_64 shared cache, run as guest code in native
 * mode.
 *
 * ---- why ----
 * Native mode answers a C or Objective-C import with the host's arm64 library
 * through a crossing its API database describes.  A framework whose API is
 * Swift has no such crossing: Swift's calling convention, its metadata and its
 * generics give no signature to convert, so CryptoKit, Combine, SwiftUI and
 * the Swift halves of Foundation and the other frameworks cannot be bridged.
 * The only x86_64 code for them on a Mac with Apple silicon is the x86_64 dyld
 * shared cache macOS keeps for Rosetta, the one cache mode maps.  With
 * OCERZ_NATIVE_CACHE_SWIFT=1, native mode takes such a library from that cache
 * and runs it as guest code, as it runs a guest library from runtime/guest,
 * while every import the library makes of a library native mode does answer,
 * libSystem, libobjc, CoreFoundation, Foundation's Objective-C half, Security
 * and the rest, is pointed at the native answer.
 *
 * ---- what an image of the cache is like ----
 * An image in the cache is not a file that can be loaded.  Its segments keep
 * their cache addresses, which lie gigabytes apart (__TEXT in one subcache's
 * code mapping, __DATA_CONST and __DATA in its two data mappings, __LINKEDIT in
 * a symbol region shared by the whole subcache), and code reaches its data at
 * fixed distances, so an image can only run at those addresses, or with every
 * image it touches slid together.  It has no fixups: each pointer was bound
 * when the cache was built and is stored as a cache offset threaded into the
 * v2 slide info's per-page chains, which are the only record of which words
 * are pointers.  Its GOT entries are not its own: the builder coalesced the
 * GOTs of all the images of a subcache into one table at the start of the
 * subcache's first data mapping, and the image's own __got is left zero.  The
 * selector, class name and method type strings its Objective-C metadata names
 * are not its own either: they are uniqued into libobjc's __OBJC_RO segment,
 * and a relative method list in the cache measures its selector offsets from
 * one base, @selector(🤯), which the Objective-C optimization header names.
 *
 * Apple's dsc_extractor writes such an image out as a file, and the file keeps
 * all of that: the segments at their cache addresses with packed file
 * offsets, every pointer still in its slide-chain encoding with nothing left to
 * say which words are pointers, the __got empty, the strings missing.  It is
 * an image for reading, not for running, which is why this file reads the
 * cache itself.
 *
 * ---- mapping ----
 * The cache is slid as a whole, by one slide, so that its 28 GB window lies at
 * the top of the guest arena: everything in native mode that asks whether an
 * address is guest memory (an Objective-C class the guest defines, a pointer a
 * crossing converts, the fault report's guess at whose pointer was bad) asks
 * whether it is in the arena, and the cache's own addresses are not.  A single
 * slide keeps every distance inside the cache, so code still reaches its data
 * and its GOT, and the slide info exists exactly to add one: each unpacked
 * pointer gets it, as dyld's own sliding does.  The arena's allocator is kept
 * below the window (ocerz_mem_set_alloc_ceiling).  An image is mapped page by
 * page, 16 KB at a time: a page of a code or read-only mapping is the cache
 * file's page, mapped private and read-only, and a page of a data mapping is a
 * private copy whose slide chains are unpacked into slid pointers as it is
 * copied.  A page is mapped once whichever image asked first, because
 * neighbouring images share pages.  With an image come its subcache's coalesced
 * GOT, found as the span the patch table's GOT locations cover there, and
 * libobjc's __OBJC_RO and __OBJC_RW, the pooled strings and the canonical
 * protocols every image's protocol references were pointed at when the cache
 * was built.  Addresses this file hands out are slid; the image's own
 * load commands keep the cache's, and the loader records the slide as the
 * image's, as dyld does for a slid cache.
 *
 * ---- binding ----
 * Two images mapped in place need nothing to reach each other: the cache bound
 * them already.  What has to change is every use of a library native mode
 * answers, and the cache lists those uses itself: its patch table, the one dyld
 * uses to point the cache at a root that replaces one of its libraries, names
 * for every export of every image each location in another image that holds
 * it, and each coalesced GOT slot that holds it.  ocerz_cacheguest_each_use
 * walks that list for one exporting image, limited to mapped images and mapped
 * GOT pages, and the loader writes the native answer for each name there.  The
 * table is version 4 (dyld_cache_format.h in Apple's open-source dyld): eight-
 * byte data locations relative to the client's header and sixteen-byte GOT
 * locations relative to the cache.  A pointer into a native library that is
 * not an export, such as a string in libobjc's __OBJC_RO, is not in the table
 * and keeps pointing at the cache's copy, which is why those segments are mapped.
 *
 * ---- which libraries ----
 * ocerz_cacheguest_wants says which libraries come from the cache.  Those under
 * /usr/lib/swift, the Swift runtime and its overlays, come from it before the
 * guest root is consulted: a framework of the cache was built against Apple's
 * runtime and is bound to it, and one process holds one Swift runtime.  Any
 * other image of the cache comes from it when no API database describes it and
 * it is not one of libSystem's members, which libSystem's database answers.
 * libcorecrypto is the one member taken from the cache anyway: CryptoKit calls
 * corecrypto's C API, which no SDK header declares, so libSystem's database has
 * only stubs for it, and it is self-contained code that keeps no state of the
 * process's.  OCERZ_NATIVE_CACHE_SKIP names, colon-separated, path fragments of
 * images never to take.
 */
#include "ocerz/cacheguest.h"

#include "ocerz/mem.h"
#include "ocerz/mode.h"
#include "ocerz/types.h"
#include "ocerz/vdylib.h"

#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>

#ifndef LC_LAZY_LOAD_DYLIB_INFO
#define LC_LAZY_LOAD_DYLIB_INFO 0x3A
#endif

#define CG_STEM "dyld_shared_cache_x86_64"
#define CG_FILES_MAX 16
#define CG_MAPS_MAX (CG_FILES_MAX * 8)
#define CG_PAGE 0x4000ull
#define CG_SEGS_MAX 16

static const char *const g_cg_dirs[] = {
    "/System/Volumes/Preboot/Cryptexes/Rosetta/System/Library/dyld/",
    "/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/",
};

typedef struct CgMap {
    uint64_t addr, size, fileoff;
    int file;
    uint32_t initprot;
    const uint8_t *slide;
} CgMap;

typedef struct CgSeg {
    char name[17];
    uint64_t vmaddr, vmsize;
    uint32_t initprot;
} CgSeg;

typedef struct CgImage {
    uint64_t mh;
    const char *path;
    int nseg;
    CgSeg seg[CG_SEGS_MAX];
    int file;
    int mapped;
} CgImage;

typedef struct CgSpan {
    uint64_t lo, hi;
    int image;
} CgSpan;

static struct {
    int state;
    int nfiles;
    int fd[CG_FILES_MAX];
    const uint8_t *view[CG_FILES_MAX];
    size_t view_len[CG_FILES_MAX];
    CgMap map[CG_MAPS_MAX];
    int nmap;
    uint64_t base, end;
    const uint8_t *hdr;
    uint32_t nimages;
    CgImage *img;
    CgSpan *span;
    int nspan;
    int patches;
    uint64_t pt_table, pt_exports, pt_clients, pt_client_exports, pt_locations, pt_names;
    uint64_t pt_table_n, pt_exports_n, pt_clients_n, pt_client_exports_n, pt_locations_n, pt_names_size;
    uint64_t pt_got_clients, pt_got_client_exports, pt_got_locations;
    uint64_t pt_got_clients_n, pt_got_client_exports_n, pt_got_locations_n;
    uint64_t got_lo[CG_FILES_MAX], got_hi[CG_FILES_MAX];
    uint8_t got_mapped[CG_FILES_MAX];
    uint64_t selector_base;
    uint8_t *mapped;
    int objc_mapped;
    const uint8_t *dylibs_trie;
    uint64_t dylibs_trie_size;
    uint64_t slide;
    int slid;
} g_cg;

static pthread_mutex_t g_cg_lock = PTHREAD_MUTEX_INITIALIZER;

static uint32_t cg_rd32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static uint64_t cg_rd64(const uint8_t *p)
{
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}

static uint64_t cg_uleb(const uint8_t **pp, const uint8_t *end)
{
    uint64_t v = 0;
    int shift = 0;
    const uint8_t *p = *pp;
    while (p < end) {
        uint8_t b = *p++;
        v |= (uint64_t)(b & 0x7f) << shift;
        if (!(b & 0x80))
            break;
        shift += 7;
    }
    *pp = p;
    return v;
}

static int cg_logging(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("OCERZ_CACHEGUEST_LOG");
        on = e && e[0] ? atoi(e) > 0 ? atoi(e) : 1 : 0;
    }
    return on;
}

static CgMap *cg_map_of(uint64_t addr)
{
    int lo = 0, hi = g_cg.nmap - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        CgMap *m = &g_cg.map[mid];
        if (addr < m->addr)
            hi = mid - 1;
        else if (addr >= m->addr + m->size)
            lo = mid + 1;
        else
            return m;
    }
    return NULL;
}

/* the host's read-only view of len bytes of the cache at addr, or NULL when they are not in one mapping */
static const uint8_t *cg_view(uint64_t addr, uint64_t len)
{
    CgMap *m = cg_map_of(addr);
    if (!m || addr + len > m->addr + m->size || addr + len < addr)
        return NULL;
    uint64_t off = m->fileoff + (addr - m->addr);
    if (off + len > g_cg.view_len[m->file])
        return NULL;
    return g_cg.view[m->file] + off;
}

static const char *cg_cstr(uint64_t addr)
{
    CgMap *m = cg_map_of(addr);
    if (!m)
        return NULL;
    const uint8_t *p = cg_view(addr, 1);
    size_t room = (size_t)(m->addr + m->size - addr);
    return p && memchr(p, 0, room) ? (const char *)p : NULL;
}

static int cg_map_cmp(const void *a, const void *b)
{
    const CgMap *x = a, *y = b;
    return x->addr < y->addr ? -1 : x->addr > y->addr;
}

static int cg_span_cmp(const void *a, const void *b)
{
    const CgSpan *x = a, *y = b;
    return x->lo < y->lo ? -1 : x->lo > y->lo;
}

static int cg_open_file(const char *path, int index)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 0x400) {
        close(fd);
        return -1;
    }
    void *view = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (view == MAP_FAILED) {
        close(fd);
        return -1;
    }
    const uint8_t *h = view;
    if (memcmp(h, "dyld_v1", 7) != 0 || !strstr((const char *)h, "x86_64")) {
        munmap(view, (size_t)st.st_size);
        close(fd);
        return -1;
    }
    g_cg.fd[index] = fd;
    g_cg.view[index] = h;
    g_cg.view_len[index] = (size_t)st.st_size;
    uint32_t moff = cg_rd32(h + 0x138), mcnt = cg_rd32(h + 0x13c);
    if (!moff || !mcnt || mcnt > 8)
        return -1;
    for (uint32_t i = 0; i < mcnt && g_cg.nmap < CG_MAPS_MAX; i++) {
        const uint8_t *r = h + moff + i * 56;
        CgMap *m = &g_cg.map[g_cg.nmap++];
        memset(m, 0, sizeof *m);
        m->addr = cg_rd64(r);
        m->size = cg_rd64(r + 8);
        m->fileoff = cg_rd64(r + 16);
        uint64_t slide_off = cg_rd64(r + 24), slide_size = cg_rd64(r + 32);
        m->initprot = cg_rd32(r + 52);
        m->file = index;
        if (slide_size && slide_off + 40 <= (uint64_t)st.st_size && cg_rd32(h + slide_off) == 2)
            m->slide = h + slide_off;
        else if (slide_size)
            OCERZ_LOG("cacheguest: %s mapping %u has slide info version %u, which is not read\n", path, i,
                      cg_rd32(h + slide_off));
    }
    return 0;
}

static void cg_parse_image(CgImage *im)
{
    const uint8_t *h = cg_view(im->mh, 32);
    if (!h || cg_rd32(h) != MH_MAGIC_64)
        return;
    uint32_t ncmds = cg_rd32(h + 16), size = cg_rd32(h + 20);
    const uint8_t *lc = cg_view(im->mh + 32, size);
    if (!lc)
        return;
    const uint8_t *end = lc + size;
    for (uint32_t i = 0; i < ncmds && lc + 8 <= end; i++) {
        uint32_t cmd = cg_rd32(lc), csize = cg_rd32(lc + 4);
        if (csize < 8 || lc + csize > end)
            break;
        if (cmd == LC_SEGMENT_64 && im->nseg < CG_SEGS_MAX) {
            CgSeg *s = &im->seg[im->nseg++];
            memcpy(s->name, lc + 8, 16);
            s->name[16] = '\0';
            s->vmaddr = cg_rd64(lc + 24);
            s->vmsize = cg_rd64(lc + 32);
            s->initprot = cg_rd32(lc + 60);
        }
        lc += csize;
    }
    CgMap *m = cg_map_of(im->mh);
    im->file = m ? m->file : 0;
}

static void cg_find_got_spans(void)
{
    for (int f = 0; f < CG_FILES_MAX; f++) {
        g_cg.got_lo[f] = ~0ull;
        g_cg.got_hi[f] = 0;
    }
    const uint8_t *locs = cg_view(g_cg.pt_got_locations, g_cg.pt_got_locations_n * 16);
    if (!locs)
        return;
    for (uint64_t i = 0; i < g_cg.pt_got_locations_n; i++) {
        uint64_t at = g_cg.base + cg_rd64(locs + i * 16);
        CgMap *m = cg_map_of(at);
        if (!m)
            continue;
        if (at < g_cg.got_lo[m->file])
            g_cg.got_lo[m->file] = at;
        if (at + 8 > g_cg.got_hi[m->file])
            g_cg.got_hi[m->file] = at + 8;
    }
}

static void cg_read_patch_table(void)
{
    uint64_t info = cg_rd64(g_cg.hdr + 0x98);
    const uint8_t *p = info ? cg_view(info, 8 + 18 * 8) : NULL;
    if (!p) {
        OCERZ_LOG("cacheguest: the cache has no patch table\n");
        return;
    }
    if (cg_rd32(p) != 4) {
        OCERZ_LOG("cacheguest: patch table version %u is not read; only version 4 is\n", cg_rd32(p));
        return;
    }
    const uint8_t *q = p + 8;
    g_cg.pt_table = cg_rd64(q + 0);
    g_cg.pt_table_n = cg_rd64(q + 8);
    g_cg.pt_exports = cg_rd64(q + 16);
    g_cg.pt_exports_n = cg_rd64(q + 24);
    g_cg.pt_clients = cg_rd64(q + 32);
    g_cg.pt_clients_n = cg_rd64(q + 40);
    g_cg.pt_client_exports = cg_rd64(q + 48);
    g_cg.pt_client_exports_n = cg_rd64(q + 56);
    g_cg.pt_locations = cg_rd64(q + 64);
    g_cg.pt_locations_n = cg_rd64(q + 72);
    g_cg.pt_names = cg_rd64(q + 80);
    g_cg.pt_names_size = cg_rd64(q + 88);
    g_cg.pt_got_clients = cg_rd64(q + 96);
    g_cg.pt_got_clients_n = cg_rd64(q + 104);
    g_cg.pt_got_client_exports = cg_rd64(q + 112);
    g_cg.pt_got_client_exports_n = cg_rd64(q + 120);
    g_cg.pt_got_locations = cg_rd64(q + 128);
    g_cg.pt_got_locations_n = cg_rd64(q + 136);
    if (g_cg.pt_table_n != g_cg.nimages || g_cg.pt_got_clients_n != g_cg.nimages) {
        OCERZ_LOG("cacheguest: patch table covers %llu images of %u\n", (unsigned long long)g_cg.pt_table_n,
                  g_cg.nimages);
        return;
    }
    g_cg.patches = 1;
    cg_find_got_spans();
}

static int cg_open_locked(void)
{
    if (g_cg.state)
        return g_cg.state > 0 ? 0 : -1;
    g_cg.state = -1;
    const char *dir = NULL;
    char path[600];
    for (size_t d = 0; d < sizeof g_cg_dirs / sizeof g_cg_dirs[0] && !dir; d++) {
        snprintf(path, sizeof path, "%s%s", g_cg_dirs[d], CG_STEM);
        if (access(path, R_OK) == 0)
            dir = g_cg_dirs[d];
    }
    if (!dir)
        return -1;
    for (int i = 0; i < CG_FILES_MAX; i++) {
        if (i == 0)
            snprintf(path, sizeof path, "%s%s", dir, CG_STEM);
        else
            snprintf(path, sizeof path, "%s%s.%02d", dir, CG_STEM, i);
        if (cg_open_file(path, i) != 0) {
            if (i == 0)
                return -1;
            break;
        }
        g_cg.nfiles = i + 1;
    }
    qsort(g_cg.map, (size_t)g_cg.nmap, sizeof g_cg.map[0], cg_map_cmp);
    g_cg.hdr = g_cg.view[0];
    g_cg.base = cg_rd64(g_cg.hdr + 0xe0);
    g_cg.end = g_cg.base + cg_rd64(g_cg.hdr + 0xe8);
    if (!g_cg.base || g_cg.end <= g_cg.base)
        return -1;
    uint32_t ioff = cg_rd32(g_cg.hdr + 0x1c0), icnt = cg_rd32(g_cg.hdr + 0x1c4);
    if (!ioff || !icnt || (uint64_t)ioff + (uint64_t)icnt * 32 > g_cg.view_len[0])
        return -1;
    g_cg.img = calloc(icnt, sizeof *g_cg.img);
    g_cg.span = calloc((size_t)icnt * CG_SEGS_MAX, sizeof *g_cg.span);
    g_cg.mapped = calloc((size_t)((g_cg.end - g_cg.base) / CG_PAGE / 8 + 1), 1);
    if (!g_cg.img || !g_cg.span || !g_cg.mapped)
        return -1;
    g_cg.nimages = icnt;
    for (uint32_t i = 0; i < icnt; i++) {
        const uint8_t *e = g_cg.hdr + ioff + (size_t)i * 32;
        uint32_t poff = cg_rd32(e + 24);
        CgImage *im = &g_cg.img[i];
        im->mh = cg_rd64(e);
        im->path = poff < g_cg.view_len[0] ? (const char *)(g_cg.hdr + poff) : "";
        cg_parse_image(im);
        for (int s = 0; s < im->nseg; s++) {
            if (!im->seg[s].vmsize || strcmp(im->seg[s].name, "__LINKEDIT") == 0)
                continue;
            CgSpan *sp = &g_cg.span[g_cg.nspan++];
            sp->lo = im->seg[s].vmaddr;
            sp->hi = im->seg[s].vmaddr + im->seg[s].vmsize;
            sp->image = (int)i;
        }
    }
    qsort(g_cg.span, (size_t)g_cg.nspan, sizeof g_cg.span[0], cg_span_cmp);
    uint64_t taddr = cg_rd64(g_cg.hdr + 0x108), tsize = cg_rd64(g_cg.hdr + 0x110);
    if (taddr && tsize && tsize < (64u << 20)) {
        g_cg.dylibs_trie = cg_view(taddr, tsize);
        g_cg.dylibs_trie_size = g_cg.dylibs_trie ? tsize : 0;
    }
    uint64_t objc_opt = cg_rd64(g_cg.hdr + 0x1d0);
    const uint8_t *oo = objc_opt ? cg_view(g_cg.base + objc_opt, 0x38) : NULL;
    if (oo)
        g_cg.selector_base = g_cg.base + cg_rd64(oo + 0x30);
    cg_read_patch_table();
    g_cg.state = 1;
    OCERZ_LOG("cacheguest: x86_64 cache in %s, %d files, %u images, patch table %s, selector base %#llx\n",
              dir, g_cg.nfiles, g_cg.nimages, g_cg.patches ? "read" : "missing",
              (unsigned long long)g_cg.selector_base);
    return 0;
}

/* the slide that puts the cache's window at the top of the guest arena, 1 GB aligned, with the arena's
   allocator kept below it */
static int cg_choose_slide(void)
{
    uint64_t span = g_cg.end - g_cg.base;
    if (!ocerz_arena_hi || ocerz_arena_hi - ocerz_arena_lo < span * 2)
        return -1;
    uint64_t start = (ocerz_arena_hi - span) & ~((1ull << 30) - 1);
    if (ocerz_mem_set_alloc_ceiling(start) != OCERZ_OK)
        return -1;
    g_cg.slide = start - g_cg.base;
    g_cg.slid = 1;
    OCERZ_LOG("cacheguest: the x86_64 cache's window [%#llx, %#llx) lies at [%#llx, %#llx)\n",
              (unsigned long long)g_cg.base, (unsigned long long)g_cg.end, (unsigned long long)start,
              (unsigned long long)(start + span));
    return 0;
}

int ocerz_cacheguest_enabled(void)
{
    static int on = -1;
    if (on >= 0)
        return on;
    if (ocerz_mode != OCERZ_MODE_NATIVE || !getenv("OCERZ_NATIVE_CACHE_SWIFT") ||
        strcmp(getenv("OCERZ_NATIVE_CACHE_SWIFT"), "1") != 0) {
        on = 0;
        return on;
    }
    pthread_mutex_lock(&g_cg_lock);
    int rc = cg_open_locked();
    if (rc == 0 && g_cg.patches && cg_choose_slide() != 0) {
        fprintf(stderr, "ocerz: native: OCERZ_NATIVE_CACHE_SWIFT=1 but the guest arena has no room for the x86_64"
                        " cache's window, so its libraries are not used\n");
        g_cg.patches = 0;
    } else if (rc != 0) {
        fprintf(stderr, "ocerz: native: OCERZ_NATIVE_CACHE_SWIFT=1 but no readable x86_64 shared cache was found\n");
    } else if (!g_cg.patches) {
        fprintf(stderr, "ocerz: native: OCERZ_NATIVE_CACHE_SWIFT=1 but the x86_64 cache's patch table is not one"
                        " ocerz reads, so its libraries are not used\n");
    }
    pthread_mutex_unlock(&g_cg_lock);
    on = rc == 0 && g_cg.patches && g_cg.slid;
    return on;
}

uint64_t ocerz_cacheguest_slide(void)
{
    return g_cg.slide;
}

int ocerz_cacheguest_count(void)
{
    return g_cg.state > 0 ? (int)g_cg.nimages : 0;
}

const char *ocerz_cacheguest_path(int image)
{
    return image >= 0 && (uint32_t)image < g_cg.nimages ? g_cg.img[image].path : NULL;
}

uint64_t ocerz_cacheguest_header(int image)
{
    return image >= 0 && (uint32_t)image < g_cg.nimages ? g_cg.img[image].mh + g_cg.slide : 0;
}

static int cg_trie_alias(const char *path)
{
    const uint8_t *start = g_cg.dylibs_trie, *end = start + g_cg.dylibs_trie_size, *p = start;
    if (!start)
        return -1;
    const char *s = path;
    for (int depth = 0; depth < 512 && p < end; depth++) {
        uint64_t term = cg_uleb(&p, end);
        if (*s == '\0') {
            if (!term)
                return -1;
            const uint8_t *tp = p;
            uint64_t idx = cg_uleb(&tp, end);
            return idx < g_cg.nimages ? (int)idx : -1;
        }
        if (term > (uint64_t)(end - p))
            return -1;
        p += term;
        if (p >= end)
            return -1;
        uint8_t children = *p++;
        const uint8_t *next = NULL;
        for (uint8_t i = 0; i < children && p < end; i++) {
            const char *edge = (const char *)p;
            size_t elen = strnlen(edge, (size_t)(end - p));
            p += elen + 1;
            uint64_t child = cg_uleb(&p, end);
            if (!next && strncmp(s, edge, elen) == 0) {
                s += elen;
                next = start + child;
            }
        }
        if (!next)
            return -1;
        p = next;
    }
    return -1;
}

static uint32_t cg_hash(const char *s)
{
    uint32_t h = 2166136261u;
    while (*s)
        h = (h ^ (uint8_t)*s++) * 16777619u;
    return h;
}

/* image paths in an open-addressed table of 1 + index, built once */
static uint32_t *g_cg_path_index;
static uint32_t g_cg_path_mask;

static void cg_build_path_index(void)
{
    uint32_t cap = 1;
    while (cap < g_cg.nimages * 2)
        cap <<= 1;
    g_cg_path_index = calloc(cap, sizeof *g_cg_path_index);
    if (!g_cg_path_index)
        return;
    g_cg_path_mask = cap - 1;
    for (uint32_t i = 0; i < g_cg.nimages; i++) {
        uint32_t s = cg_hash(g_cg.img[i].path) & g_cg_path_mask;
        while (g_cg_path_index[s])
            s = (s + 1) & g_cg_path_mask;
        g_cg_path_index[s] = i + 1;
    }
}

int ocerz_cacheguest_find(const char *path)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    if (g_cg.state <= 0 || !path || path[0] != '/')
        return -1;
    pthread_once(&once, cg_build_path_index);
    if (g_cg_path_index) {
        for (uint32_t s = cg_hash(path) & g_cg_path_mask; g_cg_path_index[s]; s = (s + 1) & g_cg_path_mask)
            if (strcmp(g_cg.img[g_cg_path_index[s] - 1].path, path) == 0)
                return (int)g_cg_path_index[s] - 1;
    }
    return cg_trie_alias(path);
}

static int cg_skipped(const char *path)
{
    const char *list = getenv("OCERZ_NATIVE_CACHE_SKIP");
    if (!list || !list[0])
        return 0;
    char buf[1024];
    snprintf(buf, sizeof buf, "%s", list);
    for (char *tok = strtok(buf, ":"); tok; tok = strtok(NULL, ":"))
        if (tok[0] && strstr(path, tok))
            return 1;
    return 0;
}

int ocerz_cacheguest_wants(const char *install_name)
{
    if (!ocerz_cacheguest_enabled())
        return 0;
    int i = ocerz_cacheguest_find(install_name);
    if (i < 0)
        return 0;
    const char *path = g_cg.img[i].path;
    if (cg_skipped(path))
        return 0;
    if (strncmp(path, "/usr/lib/swift/", 15) == 0)
        return 2;
    if (strcmp(path, "/usr/lib/system/libcorecrypto.dylib") == 0)
        return 1;
    if (strncmp(path, "/usr/lib/system/", 16) == 0)
        return 0;
    if (ocerz_vdylib_have(install_name) || ocerz_vdylib_have(path))
        return 0;
    return 1;
}

static int cg_image_at_unslid(uint64_t addr)
{
    if (g_cg.state <= 0 || addr < g_cg.base || addr >= g_cg.end)
        return -1;
    int lo = 0, hi = g_cg.nspan - 1, best = -1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (g_cg.span[mid].lo <= addr) {
            best = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return best >= 0 && addr < g_cg.span[best].hi ? g_cg.span[best].image : -1;
}

int ocerz_cacheguest_image_at(uint64_t addr)
{
    return g_cg.slid ? cg_image_at_unslid(addr - g_cg.slide) : -1;
}

int ocerz_cacheguest_segment(int image, int n, char name[17], uint64_t *vmaddr, uint64_t *vmsize)
{
    if (image < 0 || (uint32_t)image >= g_cg.nimages || n < 0 || n >= g_cg.img[image].nseg)
        return 0;
    const CgSeg *s = &g_cg.img[image].seg[n];
    memcpy(name, s->name, 17);
    *vmaddr = s->vmaddr + g_cg.slide;
    *vmsize = s->vmsize;
    return 1;
}

uint64_t ocerz_cacheguest_selector_base(uint64_t addr)
{
    if (!g_cg.slid || !g_cg.selector_base || addr - g_cg.slide < g_cg.base || addr - g_cg.slide >= g_cg.end)
        return 0;
    return g_cg.selector_base + g_cg.slide;
}

/* ---- slide info ---- */

/* value_add here is the slide info's plus the cache's slide */
static void cg_unpack_chain(uint8_t *page, uint64_t page_size, uint32_t start, uint64_t delta_mask,
                            int delta_shift, uint64_t value_add)
{
    uint64_t off = (uint64_t)start * 4;
    while (off + 8 <= page_size) {
        uint64_t raw = cg_rd64(page + off);
        uint64_t value = raw & ~delta_mask;
        if (value)
            value += value_add;
        uint64_t delta = (raw & delta_mask) >> delta_shift;
        memcpy(page + off, &value, 8);
        if (!delta)
            break;
        off += delta;
    }
}

typedef void (*CgChainVisit)(void *ctx, uint64_t location, uint64_t value);

/* the pointers of one slide-info page of mapping m, read from the cache file's bytes */
static void cg_each_chain_slot(const CgMap *m, uint32_t pg, CgChainVisit visit, void *ctx)
{
    const uint8_t *si = m->slide;
    uint32_t page_size = cg_rd32(si + 4);
    uint32_t starts_off = cg_rd32(si + 8), starts_n = cg_rd32(si + 12);
    uint32_t extras_off = cg_rd32(si + 16), extras_n = cg_rd32(si + 20);
    uint64_t delta_mask = cg_rd64(si + 24), value_add = cg_rd64(si + 32);
    int delta_shift = __builtin_ctzll(delta_mask) - 2;
    if (pg >= starts_n)
        return;
    uint16_t start = (uint16_t)(si[starts_off + pg * 2] | (si[starts_off + pg * 2 + 1] << 8));
    if (start == 0x4000)
        return;
    uint64_t page_addr = m->addr + (uint64_t)pg * page_size;
    const uint8_t *bytes = cg_view(page_addr, page_size);
    if (!bytes)
        return;
    uint16_t chains[64];
    int nchains = 0;
    if (start & 0x8000) {
        for (uint32_t idx = start & 0x3fff; idx < extras_n && nchains < 64; idx++) {
            uint16_t e = (uint16_t)(si[extras_off + idx * 2] | (si[extras_off + idx * 2 + 1] << 8));
            chains[nchains++] = e & 0x3fff;
            if (e & 0x8000)
                break;
        }
    } else {
        chains[nchains++] = start;
    }
    for (int c = 0; c < nchains; c++) {
        uint64_t off = (uint64_t)chains[c] * 4;
        while (off + 8 <= page_size) {
            uint64_t raw = cg_rd64(bytes + off);
            uint64_t value = raw & ~delta_mask;
            if (value)
                value += value_add + g_cg.slide;
            visit(ctx, page_addr + off + g_cg.slide, value);
            uint64_t delta = (raw & delta_mask) >> delta_shift;
            if (!delta)
                break;
            off += delta;
        }
    }
}

static void cg_unpack_page(const CgMap *m, uint64_t page_addr, uint8_t *dst)
{
    const uint8_t *si = m->slide;
    uint32_t page_size = cg_rd32(si + 4);
    uint32_t starts_off = cg_rd32(si + 8), starts_n = cg_rd32(si + 12);
    uint32_t extras_off = cg_rd32(si + 16), extras_n = cg_rd32(si + 20);
    uint64_t delta_mask = cg_rd64(si + 24), value_add = cg_rd64(si + 32) + g_cg.slide;
    int delta_shift = __builtin_ctzll(delta_mask) - 2;
    uint32_t pg = (uint32_t)((page_addr - m->addr) / page_size);
    if (pg >= starts_n)
        return;
    uint16_t start = (uint16_t)(si[starts_off + pg * 2] | (si[starts_off + pg * 2 + 1] << 8));
    if (start == 0x4000)
        return;
    if (start & 0x8000) {
        for (uint32_t idx = start & 0x3fff; idx < extras_n; idx++) {
            uint16_t e = (uint16_t)(si[extras_off + idx * 2] | (si[extras_off + idx * 2 + 1] << 8));
            cg_unpack_chain(dst, page_size, e & 0x3fff, delta_mask, delta_shift, value_add);
            if (e & 0x8000)
                break;
        }
    } else {
        cg_unpack_chain(dst, page_size, start, delta_mask, delta_shift, value_add);
    }
}

typedef struct CgSlotCtx {
    uint64_t lo, hi;
    OcerzCacheSlotVisit visit;
    void *ctx;
} CgSlotCtx;

static void cg_slot_filter(void *ctx, uint64_t location, uint64_t value)
{
    CgSlotCtx *c = ctx;
    if (location >= c->lo && location < c->hi)
        c->visit(c->ctx, location, value);
}

void ocerz_cacheguest_each_slot(uint64_t lo, uint64_t hi, OcerzCacheSlotVisit visit, void *ctx)
{
    CgSlotCtx c = { lo, hi, visit, ctx };
    lo -= g_cg.slide;
    hi -= g_cg.slide;
    for (uint64_t a = lo; a < hi;) {
        CgMap *m = cg_map_of(a);
        if (!m)
            return;
        uint64_t mend = m->addr + m->size < hi ? m->addr + m->size : hi;
        if (m->slide) {
            uint32_t page_size = cg_rd32(m->slide + 4);
            for (uint32_t pg = (uint32_t)((a - m->addr) / page_size);
                 m->addr + (uint64_t)pg * page_size < mend; pg++)
                cg_each_chain_slot(m, pg, cg_slot_filter, &c);
        }
        a = mend;
    }
}

/* ---- mapping ---- */

static int cg_page_mapped(uint64_t page)
{
    uint64_t i = (page - g_cg.base) / CG_PAGE;
    return (g_cg.mapped[i >> 3] >> (i & 7)) & 1;
}

static void cg_page_mark(uint64_t page)
{
    uint64_t i = (page - g_cg.base) / CG_PAGE;
    g_cg.mapped[i >> 3] |= (uint8_t)(1u << (i & 7));
}

static int cg_map_run(CgMap *m, uint64_t lo, uint64_t hi)
{
    uint64_t at = lo + g_cg.slide;
    if (ocerz_map_fixed(at, hi - lo, PROT_READ | PROT_WRITE) != OCERZ_OK) {
        OCERZ_FATAL("cacheguest: cannot map [%#llx, %#llx)\n", (unsigned long long)at,
                    (unsigned long long)(at + (hi - lo)));
        return -1;
    }
    uint64_t off = m->fileoff + (lo - m->addr);
    if (m->slide) {
        uint8_t *dst = ocerz_g2h(at);
        memcpy(dst, g_cg.view[m->file] + off, (size_t)(hi - lo));
        uint32_t page_size = cg_rd32(m->slide + 4);
        for (uint64_t p = lo; p < hi; p += page_size)
            cg_unpack_page(m, p, dst + (p - lo));
    } else {
        void *want = ocerz_g2h(at);
        void *got = mmap(want, (size_t)(hi - lo), PROT_READ, MAP_PRIVATE | MAP_FIXED, g_cg.fd[m->file], (off_t)off);
        if (got != want) {
            OCERZ_FATAL("cacheguest: cannot map the cache's file at %#llx\n", (unsigned long long)at);
            return -1;
        }
        ocerz_protect(at, hi - lo, PROT_READ);
    }
    for (uint64_t p = lo; p < hi; p += CG_PAGE)
        cg_page_mark(p);
    return 0;
}

static int cg_map_range(uint64_t lo, uint64_t hi)
{
    lo &= ~(CG_PAGE - 1);
    hi = (hi + CG_PAGE - 1) & ~(CG_PAGE - 1);
    for (uint64_t p = lo; p < hi;) {
        if (p < g_cg.base || p >= g_cg.end)
            return -1;
        if (cg_page_mapped(p)) {
            p += CG_PAGE;
            continue;
        }
        CgMap *m = cg_map_of(p);
        if (!m)
            return -1;
        uint64_t q = p;
        while (q < hi && q < m->addr + m->size && !cg_page_mapped(q))
            q += CG_PAGE;
        if (cg_map_run(m, p, q) != 0)
            return -1;
        p = q;
    }
    return 0;
}

static int cg_map_objc_strings(void)
{
    if (g_cg.objc_mapped)
        return 0;
    int objc = ocerz_cacheguest_find("/usr/lib/libobjc.A.dylib");
    if (objc < 0)
        return -1;
    for (int s = 0; s < g_cg.img[objc].nseg; s++) {
        const CgSeg *seg = &g_cg.img[objc].seg[s];
        if ((strcmp(seg->name, "__OBJC_RO") == 0 || strcmp(seg->name, "__OBJC_RW") == 0) &&
            cg_map_range(seg->vmaddr, seg->vmaddr + seg->vmsize) != 0)
            return -1;
    }
    g_cg.objc_mapped = 1;
    return 0;
}

int ocerz_cacheguest_map_image(int image)
{
    if (g_cg.state <= 0 || image < 0 || (uint32_t)image >= g_cg.nimages)
        return -1;
    CgImage *im = &g_cg.img[image];
    if (im->mapped)
        return 0;
    pthread_mutex_lock(&g_cg_lock);
    int rc = 0;
    for (int s = 0; s < im->nseg && rc == 0; s++) {
        const CgSeg *seg = &im->seg[s];
        if (!seg->vmsize || strcmp(seg->name, "__LINKEDIT") == 0)
            continue;
        rc = cg_map_range(seg->vmaddr, seg->vmaddr + seg->vmsize);
    }
    int f = im->file;
    if (rc == 0 && !g_cg.got_mapped[f] && g_cg.got_hi[f] > g_cg.got_lo[f]) {
        rc = cg_map_range(g_cg.got_lo[f], g_cg.got_hi[f]);
        g_cg.got_mapped[f] = rc == 0;
    }
    if (rc == 0)
        rc = cg_map_objc_strings();
    if (rc == 0)
        im->mapped = 1;
    pthread_mutex_unlock(&g_cg_lock);
    if (rc == 0)
        OCERZ_LOG("cacheguest: mapped %s at %#llx\n", im->path, (unsigned long long)im->mh);
    return rc;
}

/* ---- the host-side file image ---- */

typedef struct CgBuf {
    uint8_t *p;
    size_t n, cap;
} CgBuf;

static int cg_put(CgBuf *b, const void *data, size_t len)
{
    if (b->n + len > b->cap) {
        size_t cap = b->cap ? b->cap * 2 : 65536;
        while (cap < b->n + len)
            cap *= 2;
        uint8_t *np = realloc(b->p, cap);
        if (!np)
            return -1;
        b->p = np;
        b->cap = cap;
    }
    if (data)
        memcpy(b->p + b->n, data, len);
    else
        memset(b->p + b->n, 0, len);
    b->n += len;
    return 0;
}

static void cg_align(CgBuf *b)
{
    while (b->n & 7)
        cg_put(b, NULL, 1);
}

static void cg_wr32(uint8_t *p, uint32_t v)
{
    memcpy(p, &v, 4);
}

static void cg_wr64(uint8_t *p, uint64_t v)
{
    memcpy(p, &v, 8);
}

uint8_t *ocerz_cacheguest_slice(int image, size_t *len_out)
{
    *len_out = 0;
    if (g_cg.state <= 0 || image < 0 || (uint32_t)image >= g_cg.nimages)
        return NULL;
    const CgImage *im = &g_cg.img[image];
    const uint8_t *h = cg_view(im->mh, 32);
    if (!h)
        return NULL;
    uint32_t ncmds = cg_rd32(h + 16), sizeofcmds = cg_rd32(h + 20);
    const uint8_t *src = cg_view(im->mh, 32 + sizeofcmds);
    if (!src)
        return NULL;
    CgBuf b = { 0 };
    if (cg_put(&b, src, 32 + sizeofcmds) != 0)
        return NULL;
    cg_align(&b);
    uint64_t le_vmaddr = 0, le_fileoff = 0;
    for (uint32_t i = 0, off = 32; i < ncmds; i++) {
        const uint8_t *lc = b.p + off;
        if (cg_rd32(lc) == LC_SEGMENT_64 && memcmp(lc + 8, "__LINKEDIT", 11) == 0) {
            le_vmaddr = cg_rd64(lc + 24);
            le_fileoff = cg_rd64(lc + 40);
        }
        off += cg_rd32(lc + 4);
    }
    size_t le_start = b.n;
    for (uint32_t i = 0, off = 32; i < ncmds; i++) {
        uint32_t cmd = cg_rd32(b.p + off), csize = cg_rd32(b.p + off + 4);
        if (cmd == LC_DYLD_EXPORTS_TRIE || cmd == LC_DYLD_INFO || cmd == LC_DYLD_INFO_ONLY) {
            int info = cmd != LC_DYLD_EXPORTS_TRIE;
            uint32_t toff = cg_rd32(b.p + off + (info ? 40 : 8)), tsize = cg_rd32(b.p + off + (info ? 44 : 12));
            const uint8_t *trie = tsize ? cg_view(le_vmaddr + (toff - le_fileoff), tsize) : NULL;
            size_t at = b.n;
            if (trie && cg_put(&b, trie, tsize) == 0) {
                cg_align(&b);
            } else {
                tsize = 0;
            }
            uint8_t *lc = b.p + off;
            if (info) {
                memset(lc + 8, 0, 32);
                cg_wr32(lc + 40, tsize ? (uint32_t)at : 0);
                cg_wr32(lc + 44, tsize);
            } else {
                cg_wr32(lc + 8, tsize ? (uint32_t)at : 0);
                cg_wr32(lc + 12, tsize);
            }
        } else if (cmd == LC_SYMTAB) {
            uint32_t symoff = cg_rd32(b.p + off + 8), nsyms = cg_rd32(b.p + off + 12);
            uint32_t stroff = cg_rd32(b.p + off + 16), strsize = cg_rd32(b.p + off + 20);
            const uint8_t *syms = nsyms ? cg_view(le_vmaddr + (symoff - le_fileoff), (uint64_t)nsyms * 16) : NULL;
            const uint8_t *strs = strsize ? cg_view(le_vmaddr + (stroff - le_fileoff), strsize) : NULL;
            if (!syms || !strs)
                nsyms = 0;
            size_t sym_at = b.n;
            cg_put(&b, syms, (size_t)nsyms * 16);
            size_t str_at = b.n;
            cg_put(&b, NULL, 2);
            for (uint32_t k = 0; k < nsyms; k++) {
                uint8_t *nl = b.p + sym_at + (size_t)k * 16;
                uint32_t strx = cg_rd32(nl);
                const char *name = strx < strsize ? (const char *)strs + strx : "";
                size_t len = strnlen(name, strsize - (strx < strsize ? strx : strsize));
                uint32_t at = (uint32_t)(b.n - str_at);
                cg_put(&b, name, len);
                cg_put(&b, NULL, 1);
                nl = b.p + sym_at + (size_t)k * 16;
                cg_wr32(nl, len ? at : 0);
            }
            cg_align(&b);
            uint8_t *lc = b.p + off;
            cg_wr32(lc + 8, nsyms ? (uint32_t)sym_at : 0);
            cg_wr32(lc + 12, nsyms);
            cg_wr32(lc + 16, (uint32_t)str_at);
            cg_wr32(lc + 20, (uint32_t)(b.n - str_at));
        } else if (cmd == LC_LAZY_LOAD_DYLIB_INFO) {
            /* the record of a library the image links lazily, which _dyld_lazy_load reads (src/dyld.c) */
            uint32_t doff = cg_rd32(b.p + off + 8), dsize = cg_rd32(b.p + off + 12);
            const uint8_t *data = dsize ? cg_view(le_vmaddr + (doff - le_fileoff), dsize) : NULL;
            size_t at = b.n;
            if (data && cg_put(&b, data, dsize) == 0)
                cg_align(&b);
            else
                dsize = 0;
            uint8_t *lc = b.p + off;
            cg_wr32(lc + 8, dsize ? (uint32_t)at : 0);
            cg_wr32(lc + 12, dsize);
        } else if (cmd == LC_DYSYMTAB) {
            uint8_t *lc = b.p + off;
            memset(lc + 32, 0, csize > 32 ? csize - 32 : 0);
        } else if (cmd == LC_FUNCTION_STARTS || cmd == LC_DATA_IN_CODE || cmd == LC_SEGMENT_SPLIT_INFO ||
                   cmd == LC_CODE_SIGNATURE || cmd == LC_DYLD_CHAINED_FIXUPS || cmd == LC_DYLIB_CODE_SIGN_DRS ||
                   cmd == LC_LINKER_OPTIMIZATION_HINT || cmd == LC_ATOM_INFO) {
            uint8_t *lc = b.p + off;
            memset(lc + 8, 0, 8);
        }
        off += csize;
    }
    for (uint32_t i = 0, off = 32; i < ncmds; i++) {
        uint8_t *lc = b.p + off;
        if (cg_rd32(lc) == LC_SEGMENT_64) {
            uint64_t fileoff = 0, filesize = 0;
            if (memcmp(lc + 8, "__TEXT", 7) == 0) {
                filesize = 32 + sizeofcmds;
            } else if (memcmp(lc + 8, "__LINKEDIT", 11) == 0) {
                fileoff = le_start;
                filesize = b.n - le_start;
                cg_wr32(lc + 56, 0);
                cg_wr32(lc + 60, 0);
            }
            cg_wr64(lc + 40, fileoff);
            cg_wr64(lc + 48, filesize);
        }
        off += cg_rd32(lc + 4);
    }
    *len_out = b.n;
    return b.p;
}

/* ---- the patch table ---- */

static const char *cg_export_name(uint64_t export_index, uint32_t *impl_out)
{
    if (export_index >= g_cg.pt_exports_n)
        return NULL;
    const uint8_t *e = cg_view(g_cg.pt_exports + export_index * 8, 8);
    if (!e)
        return NULL;
    if (impl_out)
        *impl_out = cg_rd32(e);
    uint32_t name_off = cg_rd32(e + 4) & 0x0fffffffu;
    return name_off < g_cg.pt_names_size ? cg_cstr(g_cg.pt_names + name_off) : NULL;
}

static uint64_t cg_addend(uint32_t bits)
{
    return (bits & 1) ? 0 : (bits >> 9) & 0x7fffffu;
}

void ocerz_cacheguest_each_use(int exporter, OcerzCacheUseVisit visit, void *ctx)
{
    if (g_cg.state <= 0 || !g_cg.patches || exporter < 0 || (uint32_t)exporter >= g_cg.nimages)
        return;
    const uint8_t *t = cg_view(g_cg.pt_table + (uint64_t)exporter * 16, 16);
    if (!t)
        return;
    uint32_t clients = cg_rd32(t), nclients = cg_rd32(t + 4);
    for (uint32_t c = clients; c < clients + nclients && c < g_cg.pt_clients_n; c++) {
        const uint8_t *ce = cg_view(g_cg.pt_clients + (uint64_t)c * 12, 12);
        if (!ce)
            return;
        uint32_t client = cg_rd32(ce), pe = cg_rd32(ce + 4), npe = cg_rd32(ce + 8);
        if (client >= g_cg.nimages || !g_cg.img[client].mapped)
            continue;
        uint64_t client_mh = g_cg.img[client].mh + g_cg.slide;
        for (uint32_t e = pe; e < pe + npe && e < g_cg.pt_client_exports_n; e++) {
            const uint8_t *x = cg_view(g_cg.pt_client_exports + (uint64_t)e * 12, 12);
            if (!x)
                return;
            const char *name = cg_export_name(cg_rd32(x), NULL);
            uint32_t loc = cg_rd32(x + 4), nloc = cg_rd32(x + 8);
            if (!name)
                continue;
            for (uint32_t l = loc; l < loc + nloc && l < g_cg.pt_locations_n; l++) {
                const uint8_t *le = cg_view(g_cg.pt_locations + (uint64_t)l * 8, 8);
                if (le && visit(ctx, name, client_mh + cg_rd32(le), cg_addend(cg_rd32(le + 4)), 0))
                    return;
            }
        }
    }
    const uint8_t *g = cg_view(g_cg.pt_got_clients + (uint64_t)exporter * 8, 8);
    if (!g)
        return;
    uint32_t ge = cg_rd32(g), nge = cg_rd32(g + 4);
    for (uint32_t e = ge; e < ge + nge && e < g_cg.pt_got_client_exports_n; e++) {
        const uint8_t *x = cg_view(g_cg.pt_got_client_exports + (uint64_t)e * 12, 12);
        if (!x)
            return;
        const char *name = NULL;
        uint32_t loc = cg_rd32(x + 4), nloc = cg_rd32(x + 8);
        for (uint32_t l = loc; l < loc + nloc && l < g_cg.pt_got_locations_n; l++) {
            const uint8_t *le = cg_view(g_cg.pt_got_locations + (uint64_t)l * 16, 16);
            if (!le)
                return;
            uint64_t at = g_cg.base + cg_rd64(le);
            if (at < g_cg.base || at >= g_cg.end || !cg_page_mapped(at & ~(CG_PAGE - 1)))
                continue;
            if (!name && !(name = cg_export_name(cg_rd32(x), NULL)))
                break;
            if (visit(ctx, name, at + g_cg.slide, cg_addend(cg_rd32(le + 8)), 1))
                return;
        }
    }
}

const char *ocerz_cacheguest_describe(uint64_t slid, char *buf, size_t n)
{
    uint64_t addr = slid - g_cg.slide;
    int image = cg_image_at_unslid(addr);
    if (image < 0) {
        CgMap *m = g_cg.state > 0 ? cg_map_of(addr) : NULL;
        if (m)
            snprintf(buf, n, "the x86_64 cache at %#llx (cache address %#llx), outside every image",
                     (unsigned long long)slid, (unsigned long long)addr);
        else
            snprintf(buf, n, "%#llx", (unsigned long long)slid);
        return buf;
    }
    const CgImage *im = &g_cg.img[image];
    const char *best = NULL;
    uint64_t best_at = 0;
    const uint8_t *t = g_cg.patches ? cg_view(g_cg.pt_table + (uint64_t)image * 16, 16) : NULL;
    if (t) {
        uint32_t ex = cg_rd32(t + 8), nex = cg_rd32(t + 12);
        for (uint32_t k = ex; k < ex + nex; k++) {
            uint32_t impl = 0;
            const char *name = cg_export_name(k, &impl);
            uint64_t at = im->mh + impl;
            if (name && at <= addr && (!best || at > best_at)) {
                best = name;
                best_at = at;
            }
        }
    }
    const char *leaf = strrchr(im->path, '/');
    if (best)
        snprintf(buf, n, "%s %s+%#llx", leaf ? leaf + 1 : im->path, best, (unsigned long long)(addr - best_at));
    else
        snprintf(buf, n, "%s+%#llx", leaf ? leaf + 1 : im->path, (unsigned long long)(addr - im->mh));
    return buf;
}

int ocerz_cacheguest_logging(void)
{
    return cg_logging();
}

int ocerz_cacheguest_mapped(uint64_t slid)
{
    uint64_t addr = slid - g_cg.slide;
    if (!g_cg.slid || addr < g_cg.base || addr >= g_cg.end)
        return 0;
    return cg_page_mapped(addr & ~(CG_PAGE - 1));
}

uint64_t ocerz_cacheguest_peek_pointer(uint64_t slid)
{
    uint64_t addr = slid - g_cg.slide;
    CgMap *m = g_cg.slid ? cg_map_of(addr) : NULL;
    const uint8_t *p = m ? cg_view(addr, 8) : NULL;
    if (!p)
        return 0;
    uint64_t raw = cg_rd64(p);
    if (!m->slide)
        return raw;
    uint64_t value = raw & ~cg_rd64(m->slide + 24);
    return value ? value + cg_rd64(m->slide + 32) + g_cg.slide : 0;
}

const char *ocerz_cacheguest_peek_cstr(uint64_t slid)
{
    return g_cg.slid ? cg_cstr(slid - g_cg.slide) : NULL;
}

/* whether an image's export trie has a node for the prefix _$s, that is, whether it exports Swift names */
int ocerz_cacheguest_exports_swift(int image)
{
    static uint8_t *known;
    if (g_cg.state <= 0 || image < 0 || (uint32_t)image >= g_cg.nimages)
        return 0;
    if (!known)
        known = calloc(g_cg.nimages, 1);
    if (known && known[image])
        return known[image] - 1;
    int answer = 0;
    {
    size_t len = 0;
    uint8_t *slice = ocerz_cacheguest_slice(image, &len);
    if (!slice)
        return 0;
    int found = 0;
    uint32_t ncmds = cg_rd32(slice + 16);
    const uint8_t *lc = slice + 32;
    uint32_t toff = 0, tsize = 0;
    for (uint32_t i = 0; i < ncmds; i++, lc += cg_rd32(lc + 4)) {
        if (cg_rd32(lc) == LC_DYLD_EXPORTS_TRIE) {
            toff = cg_rd32(lc + 8);
            tsize = cg_rd32(lc + 12);
        }
    }
    const uint8_t *start = slice + toff, *end = start + tsize, *p = start;
    const char *want = "_$s";
    while (tsize && p < end && !found) {
        uint64_t term = cg_uleb(&p, end);
        if (*want == '\0') {
            found = 1;
            break;
        }
        if (term > (uint64_t)(end - p))
            break;
        p += term;
        if (p >= end)
            break;
        uint8_t children = *p++;
        const uint8_t *next = NULL;
        for (uint8_t c = 0; c < children && p < end; c++) {
            const char *edge = (const char *)p;
            size_t elen = strnlen(edge, (size_t)(end - p));
            p += elen + 1;
            uint64_t child = cg_uleb(&p, end);
            size_t rest = strlen(want);
            size_t common = elen < rest ? elen : rest;
            if (!next && strncmp(want, edge, common) == 0) {
                if (elen >= rest)
                    found = 1;
                want += common;
                next = start + child;
            }
        }
        if (!next)
            break;
        p = next;
    }
    free(slice);
    answer = found;
    }
    if (known)
        known[image] = (uint8_t)(answer + 1);
    return answer;
}

/* the names of an export trie, counted as Swift (_$s) or not */
static void cg_trie_count(const uint8_t *start, const uint8_t *end, uint64_t off, char *name, size_t len, int depth,
                          unsigned *swift, unsigned *other)
{
    if (depth > 256 || off >= (uint64_t)(end - start))
        return;
    const uint8_t *p = start + off;
    uint64_t term = cg_uleb(&p, end);
    if (term > (uint64_t)(end - p))
        return;
    if (term) {
        name[len] = '\0';
        if (strncmp(name, "_$s", 3) == 0)
            (*swift)++;
        else
            (*other)++;
    }
    p += term;
    if (p >= end)
        return;
    uint8_t children = *p++;
    for (uint8_t i = 0; i < children && p < end; i++) {
        size_t elen = strnlen((const char *)p, (size_t)(end - p));
        if (len + elen >= 1024)
            return;
        memcpy(name + len, p, elen);
        p += elen + 1;
        uint64_t child = cg_uleb(&p, end);
        cg_trie_count(start, end, child, name, len + elen, depth + 1, swift, other);
    }
}

/* whether an image's API is Swift and nothing else: it exports Swift names and fewer than 50 others, as the
   Swift overlays and Combine, CollectionsInternal or RuntimeInternal do, and SkyLight, with 2426 C names
   beside its 488 Swift ones, does not */
int ocerz_cacheguest_swift_only(int image)
{
    static uint8_t *known;
    if (g_cg.state <= 0 || image < 0 || (uint32_t)image >= g_cg.nimages)
        return 0;
    if (!known)
        known = calloc(g_cg.nimages, 1);
    if (known && known[image])
        return known[image] - 1;
    size_t len = 0;
    uint8_t *slice = ocerz_cacheguest_slice(image, &len);
    unsigned swift = 0, other = 0;
    if (slice) {
        uint32_t ncmds = cg_rd32(slice + 16), toff = 0, tsize = 0;
        const uint8_t *lc = slice + 32;
        for (uint32_t i = 0; i < ncmds; i++, lc += cg_rd32(lc + 4))
            if (cg_rd32(lc) == LC_DYLD_EXPORTS_TRIE) {
                toff = cg_rd32(lc + 8);
                tsize = cg_rd32(lc + 12);
            }
        char name[1024];
        if (tsize && (size_t)toff + tsize <= len)
            cg_trie_count(slice + toff, slice + toff + tsize, 0, name, 0, 0, &swift, &other);
        free(slice);
    }
    int answer = swift > 0 && other < 50;
    if (known)
        known[image] = (uint8_t)(answer + 1);
    return answer;
}

/* ---- re-exported aliases ----
 * The patch table names a use by the export of the image that implements it,
 * and libSystem's members implement several functions under names of their own:
 * libsystem_c's strncmp is a re-export of libsystem_platform's
 * _platform_strncmp, so a library that called strncmp has a GOT slot listed
 * under _platform_strncmp, a name libSystem's database knows only as a stub.
 * The aliases are read from the export tries of libSystem's members: every
 * re-export that renames, as (implementing image, its name, the alias). */

typedef struct CgAlias {
    int image;
    const char *name;
    const char *alias;
} CgAlias;

static CgAlias *g_cg_alias;
static int g_cg_alias_n, g_cg_alias_cap;

typedef struct CgTrieWalk {
    const uint8_t *start, *end;
    int image;
    const char **deps;
    int ndeps;
    char name[1024];
} CgTrieWalk;

static void cg_alias_add(int image, const char *name, const char *alias)
{
    if (g_cg_alias_n == g_cg_alias_cap) {
        int cap = g_cg_alias_cap ? g_cg_alias_cap * 2 : 256;
        CgAlias *grown = realloc(g_cg_alias, (size_t)cap * sizeof *grown);
        if (!grown)
            return;
        g_cg_alias = grown;
        g_cg_alias_cap = cap;
    }
    CgAlias *a = &g_cg_alias[g_cg_alias_n++];
    a->image = image;
    a->name = name;
    a->alias = strdup(alias);
}

static void cg_trie_aliases(CgTrieWalk *w, uint64_t off, size_t len, int depth)
{
    if (depth > 256 || off >= (uint64_t)(w->end - w->start))
        return;
    const uint8_t *p = w->start + off;
    uint64_t term = cg_uleb(&p, w->end);
    if (term > (uint64_t)(w->end - p))
        return;
    const uint8_t *after = p + term;
    if (term) {
        const uint8_t *tp = p;
        uint64_t flags = cg_uleb(&tp, after);
        if (flags & 0x08) {
            uint64_t ordinal = cg_uleb(&tp, after);
            const char *imported = (const char *)tp;
            w->name[len] = '\0';
            if (tp < after && imported[0] && strcmp(imported, w->name) != 0 && ordinal >= 1 &&
                ordinal <= (uint64_t)w->ndeps) {
                int target = ocerz_cacheguest_find(w->deps[ordinal - 1]);
                if (target >= 0)
                    cg_alias_add(target, imported, w->name);
            }
        }
    }
    p = after;
    if (p >= w->end)
        return;
    uint8_t children = *p++;
    for (uint8_t i = 0; i < children && p < w->end; i++) {
        size_t elen = strnlen((const char *)p, (size_t)(w->end - p));
        if (len + elen >= sizeof w->name)
            return;
        memcpy(w->name + len, p, elen);
        p += elen + 1;
        uint64_t child = cg_uleb(&p, w->end);
        cg_trie_aliases(w, child, len + elen, depth + 1);
    }
}

static void cg_build_aliases(void)
{
    for (uint32_t i = 0; i < g_cg.nimages; i++) {
        const CgImage *im = &g_cg.img[i];
        if (strncmp(im->path, "/usr/lib/system/", 16) != 0)
            continue;
        const uint8_t *h = cg_view(im->mh, 32);
        const uint8_t *lc = h ? cg_view(im->mh + 32, cg_rd32(h + 20)) : NULL;
        if (!lc)
            continue;
        const char *deps[64];
        int ndeps = 0;
        uint64_t le_vmaddr = 0, le_fileoff = 0;
        uint32_t toff = 0, tsize = 0;
        for (uint32_t k = 0, ncmds = cg_rd32(h + 16); k < ncmds; k++, lc += cg_rd32(lc + 4)) {
            uint32_t cmd = cg_rd32(lc);
            if ((cmd == LC_LOAD_DYLIB || cmd == LC_LOAD_WEAK_DYLIB || cmd == LC_REEXPORT_DYLIB ||
                 cmd == LC_LOAD_UPWARD_DYLIB) && ndeps < 64)
                deps[ndeps++] = (const char *)lc + cg_rd32(lc + 8);
            else if (cmd == LC_SEGMENT_64 && memcmp(lc + 8, "__LINKEDIT", 11) == 0) {
                le_vmaddr = cg_rd64(lc + 24);
                le_fileoff = cg_rd64(lc + 40);
            } else if (cmd == LC_DYLD_EXPORTS_TRIE) {
                toff = cg_rd32(lc + 8);
                tsize = cg_rd32(lc + 12);
            } else if ((cmd == LC_DYLD_INFO || cmd == LC_DYLD_INFO_ONLY) && !toff) {
                toff = cg_rd32(lc + 40);
                tsize = cg_rd32(lc + 44);
            }
        }
        const uint8_t *trie = tsize ? cg_view(le_vmaddr + (toff - le_fileoff), tsize) : NULL;
        if (!trie)
            continue;
        CgTrieWalk w = { trie, trie + tsize, (int)i, deps, ndeps, { 0 } };
        cg_trie_aliases(&w, 0, 0, 0);
    }
}

const char *ocerz_cacheguest_alias(int image, const char *name, int nth)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    if (g_cg.state <= 0)
        return NULL;
    pthread_once(&once, cg_build_aliases);
    for (int i = 0; i < g_cg_alias_n; i++)
        if (g_cg_alias[i].image == image && strcmp(g_cg_alias[i].name, name) == 0 && nth-- == 0)
            return g_cg_alias[i].alias;
    return NULL;
}

uint64_t ocerz_cacheguest_objc_header(uint32_t index)
{
    if (!g_cg.slid)
        return 0;
    uint64_t opt = cg_rd64(g_cg.hdr + 0x1d0);
    const uint8_t *oo = opt ? cg_view(g_cg.base + opt, 0x10) : NULL;
    uint64_t table = oo ? g_cg.base + cg_rd64(oo + 8) : 0;
    const uint8_t *t = table ? cg_view(table, 8) : NULL;
    if (!t || index >= cg_rd32(t) || cg_rd32(t + 4) < 8)
        return 0;
    uint64_t entry = table + 8 + (uint64_t)index * cg_rd32(t + 4);
    const uint8_t *e = cg_view(entry, 8);
    if (!e)
        return 0;
    uint64_t mh = entry + (uint64_t)(int64_t)cg_rd64(e);
    int image = cg_image_at_unslid(mh);
    return image >= 0 && g_cg.img[image].mapped && g_cg.img[image].mh == mh ? mh + g_cg.slide : 0;
}
