/*
 * AArchX.app: runs the Intel programs dropped on it under ocerz.
 *
 * A program reaches it by being dropped on its window or its Dock icon, by
 * Open With in Finder, or through Choose.  Each one runs as
 * `ocerz [-native] [-fex] <path>` with its output in ~/Library/Logs/AArchX, and the
 * window lists every run with how it ended.  ocerz is looked for inside the
 * bundle, then beside it, then in ~/.aarchx and Homebrew's bin.  A Windows
 * program runs as `ocerz <wine> <path>` with a Wine build found on the Mac,
 * in a prefix of the app's own.  CrossOver bottles can be switched to AArchX
 * one by one: the bottle's [Wine] BinPath, CrossOver's documented way to use
 * another Wine, puts two small scripts ahead of CrossOver's own bin, and they
 * run CrossOver's wineloader and wineserver under ocerz instead of Rosetta.
 * CrossOver's own files are not modified.  Those scripts, and the one put in
 * place of each launcher of a switched bottle, find ocerz and CrossOver when
 * they run, and every start of the app writes them again, so that a bottle
 * follows the AArchX and the CrossOver that are installed now rather than the
 * ones that were there when it was switched.  tests/run_app_tests.sh builds
 * this file with AARCHX_APP_TEST and runs what it writes.  -fex, FEX-Emu's translator in place
 * of AArchX's, applies to 64-bit Intel Mac programs only: 32-bit ones and Wine
 * need memory FEXCore cannot be given.  The app also keeps itself up to date:
 * see "updates" below.
 */
#import <AppKit/AppKit.h>
#include <CommonCrypto/CommonDigest.h>
#include <mach-o/fat.h>
#include <mach-o/loader.h>
#include <signal.h>
#include <sys/xattr.h>

enum { ARCH_X86_64 = 1, ARCH_I386 = 2, ARCH_ARM64 = 4 };

static uint32_t be32(uint32_t v) { return __builtin_bswap32(v); }

/* Which architectures a Mach-O file carries, from its header alone. */
static int macho_arches(NSString *path)
{
    NSFileHandle *fh = [NSFileHandle fileHandleForReadingAtPath:path];
    if (!fh)
        return 0;
    NSData *d = [fh readDataOfLength:4096];
    [fh closeFile];
    if (d.length < sizeof(uint32_t) * 2)
        return 0;
    const uint8_t *p = d.bytes;
    uint32_t magic;
    memcpy(&magic, p, 4);
    int arches = 0;
    if (magic == FAT_CIGAM || magic == FAT_CIGAM_64) {
        uint32_t n;
        memcpy(&n, p + 4, 4);
        n = be32(n);
        size_t each = magic == FAT_CIGAM_64 ? sizeof(struct fat_arch_64) : sizeof(struct fat_arch);
        for (uint32_t i = 0; i < n && 8 + (i + 1) * each <= d.length; i++) {
            int32_t cpu;
            memcpy(&cpu, p + 8 + i * each, 4);
            cpu = (int32_t)be32((uint32_t)cpu);
            if (cpu == CPU_TYPE_X86_64) arches |= ARCH_X86_64;
            if (cpu == CPU_TYPE_I386) arches |= ARCH_I386;
            if (cpu == CPU_TYPE_ARM64) arches |= ARCH_ARM64;
        }
    } else if (magic == MH_MAGIC_64 || magic == MH_MAGIC) {
        int32_t cpu;
        memcpy(&cpu, p + 4, 4);
        if (cpu == CPU_TYPE_X86_64) arches |= ARCH_X86_64;
        if (cpu == CPU_TYPE_I386) arches |= ARCH_I386;
        if (cpu == CPU_TYPE_ARM64) arches |= ARCH_ARM64;
    }
    return arches;
}

/* The executable a path stands for: an app bundle's, or the file itself. */
static NSString *executable_of(NSString *path)
{
    BOOL dir = NO;
    if (![[NSFileManager defaultManager] fileExistsAtPath:path isDirectory:&dir])
        return nil;
    if (!dir)
        return path;
    return [NSBundle bundleWithPath:path].executablePath;
}

static BOOL rosetta_cache_present(void)
{
    for (NSString *d in @[ @"/System/Volumes/Preboot/Cryptexes/Rosetta", @"/System/Volumes/Preboot/Cryptexes/OS" ]) {
        NSString *f = [d stringByAppendingPathComponent:@"System/Library/dyld/dyld_shared_cache_x86_64"];
        if ([[NSFileManager defaultManager] fileExistsAtPath:f])
            return YES;
    }
    return NO;
}

static NSString *find_ocerz(void)
{
    NSString *bundle = [NSBundle mainBundle].bundlePath;
    NSString *custom = [[NSUserDefaults standardUserDefaults] stringForKey:@"OcerzPath"];
    NSMutableArray *candidates = [NSMutableArray array];
    if (custom.length)
        [candidates addObject:custom];
    [candidates addObjectsFromArray:@[
        [bundle stringByAppendingPathComponent:@"Contents/Resources/aarchx/ocerz"],
        [[bundle stringByDeletingLastPathComponent] stringByAppendingPathComponent:@"ocerz"],
        [NSHomeDirectory() stringByAppendingPathComponent:@".aarchx/ocerz"],
        @"/opt/homebrew/bin/ocerz",
        @"/usr/local/bin/ocerz",
    ]];
    for (NSString *c in candidates)
        if ([[NSFileManager defaultManager] isExecutableFileAtPath:c])
            return c;
    return nil;
}

/* A Wine build the app can hand Windows programs to. */
@interface WineBuild : NSObject
@property(copy) NSString *name;
@property(copy) NSString *wine;
@end
@implementation WineBuild
@end

/* Wine builds on this Mac: WineHQ's app bundles wherever Launch Services or the
 * usual folders have them (MacNdCheese keeps its own in its deps), Whisky's,
 * the Game Porting Toolkit's and a wine on Homebrew's PATH.  Only x86_64 ones
 * count, and each appears once however many routes lead to it. */
static NSArray<WineBuild *> *find_wines(void)
{
    NSFileManager *fm = [NSFileManager defaultManager];
    NSMutableArray<WineBuild *> *found = [NSMutableArray array];
    NSMutableSet *seen = [NSMutableSet set];
    void (^add)(NSString *, NSString *) = ^(NSString *name, NSString *wine) {
        NSString *real = wine.stringByResolvingSymlinksInPath;
        if ([seen containsObject:real] || ![fm isExecutableFileAtPath:real] || !(macho_arches(real) & ARCH_X86_64))
            return;
        [seen addObject:real];
        WineBuild *b = [WineBuild new];
        b.name = name;
        b.wine = real;
        [found addObject:b];
    };

    NSString *home = NSHomeDirectory();
    NSMutableArray *apps = [NSMutableArray array];
    for (NSString *dir in @[ @"/Applications", [home stringByAppendingPathComponent:@"Applications"],
                             [home stringByAppendingPathComponent:@"Library/Application Support/MacNCheese/deps"] ])
        for (NSString *n in @[ @"Wine Staging.app", @"Wine Stable.app", @"Wine Devel.app" ])
            [apps addObject:[dir stringByAppendingPathComponent:n]];
    for (NSString *bid in @[ @"org.winehq.wine-staging.wine", @"org.winehq.wine-stable.wine", @"org.winehq.wine-devel.wine" ])
        for (NSURL *u in [[NSWorkspace sharedWorkspace] URLsForApplicationsWithBundleIdentifier:bid])
            [apps addObject:u.path];
    for (NSString *app in apps) {
        NSString *wine = [app stringByAppendingPathComponent:@"Contents/Resources/wine/bin/wine"];
        if (![fm fileExistsAtPath:wine])
            continue;
        NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:[app stringByAppendingPathComponent:@"Contents/Info.plist"]];
        NSString *version = info[@"CFBundleShortVersionString"];
        NSString *name = app.lastPathComponent.stringByDeletingPathExtension;
        if (version.length)
            name = [NSString stringWithFormat:@"%@ %@", name, version];
        if ([app rangeOfString:@"/MacNCheese/"].location != NSNotFound)
            name = [name stringByAppendingString:@" (MacNdCheese)"];
        add(name, wine);
    }
    add(@"Whisky's Wine", [home stringByAppendingPathComponent:@"Library/Application Support/com.isaacmarovitz.Whisky/Libraries/Wine/bin/wine64"]);
    add(@"Game Porting Toolkit", @"/usr/local/opt/game-porting-toolkit/bin/wine64");
    for (NSString *p in @[ @"/opt/homebrew/bin/wine", @"/usr/local/bin/wine", @"/usr/local/bin/wine64" ])
        add([NSString stringWithFormat:@"%@ (%@)", p.lastPathComponent, p.stringByDeletingLastPathComponent], p);
    return found;
}

/* An .msi, or anything that starts the way a DOS or Windows executable does. */
static BOOL is_windows_program(NSString *path)
{
    BOOL dir = NO;
    if (![[NSFileManager defaultManager] fileExistsAtPath:path isDirectory:&dir] || dir)
        return NO;
    if ([path.pathExtension.lowercaseString isEqualToString:@"msi"])
        return YES;
    NSFileHandle *fh = [NSFileHandle fileHandleForReadingAtPath:path];
    NSData *d = [fh readDataOfLength:2];
    [fh closeFile];
    return d.length == 2 && memcmp(d.bytes, "MZ", 2) == 0;
}

/* The WinePrefix default, else $WINEPREFIX, else one of the app's own so no
 * other Wine setup's prefix is touched. */
static NSString *wine_prefix(void)
{
    NSString *p = [[NSUserDefaults standardUserDefaults] stringForKey:@"WinePrefix"];
    if (!p.length)
        p = [NSProcessInfo processInfo].environment[@"WINEPREFIX"];
    if (!p.length)
        p = [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Application Support/AArchX/Wine"];
    return p.stringByExpandingTildeInPath;
}

/* Every place CrossOver.app may be: the CrossOverPath setting when there is one, and nothing else then, or
 * wherever Launch Services and the usual folders have it. */
static NSArray<NSString *> *crossover_candidates(void)
{
    NSString *custom = [[NSUserDefaults standardUserDefaults] stringForKey:@"CrossOverPath"];
    if (custom.length)
        return @[ custom.stringByExpandingTildeInPath ];
    NSMutableArray *candidates = [NSMutableArray array];
    for (NSURL *u in [[NSWorkspace sharedWorkspace] URLsForApplicationsWithBundleIdentifier:@"com.codeweavers.CrossOver"])
        [candidates addObject:u.path];
    [candidates addObjectsFromArray:@[
        @"/Applications/CrossOver.app", [NSHomeDirectory() stringByAppendingPathComponent:@"Applications/CrossOver.app"],
        [NSHomeDirectory() stringByAppendingPathComponent:@"Downloads/CrossOver.app"]
    ]];
    return candidates;
}

/* A path that stops existing by itself: inside the randomised read-only copy macOS runs a downloaded app
 * from, or on a volume that cannot be written, which is what an opened disk image is. */
static BOOL path_is_passing(NSString *path)
{
    if ([path rangeOfString:@"/AppTranslocation/"].location != NSNotFound)
        return YES;
    NSNumber *readonly = nil;
    [[NSURL fileURLWithPath:path] getResourceValue:&readonly forKey:NSURLVolumeIsReadOnlyKey error:nil];
    return readonly.boolValue;
}

/* CrossOver.app, wherever it is. */
static NSString *find_crossover(void)
{
    NSArray<NSString *> *candidates = crossover_candidates();
    for (NSString *c in candidates)
        if ([[NSFileManager defaultManager]
                isExecutableFileAtPath:[c stringByAppendingPathComponent:@"Contents/SharedSupport/CrossOver/bin/wineloader"]])
            return c;
    return nil;
}

static NSString *crossover_bottles(void)
{
    return [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Application Support/CrossOver/Bottles"];
}

static NSString *crossover_shims(void)
{
    return [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Application Support/AArchX/CrossOver/bin"];
}

/* The same two scripts with -native, for a bottle whose Wine is to run against the Mac's own libraries.  The
 * name begins with the other directory's, so that either one in a BinPath marks the bottle as AArchX's. */
static NSString *crossover_shims_native(void)
{
    return [crossover_shims() stringByAppendingString:@"-native"];
}

static NSString *crossover_binpath(BOOL native)
{
    return [(native ? crossover_shims_native() : crossover_shims()) stringByAppendingString:@":${CX_ROOT}/bin"];
}

static NSString *shell_quote(NSString *s)
{
    return [NSString stringWithFormat:@"'%@'", [s stringByReplacingOccurrencesOfString:@"'" withString:@"'\\''"]];
}

/* wineloader and wineserver in the shim directory, each running CrossOver's
 * own binary of that name under ocerz, or as it is when ocerz has gone.  WINELOADER and WINESERVER go back to
 * CrossOver's real binaries, so the processes Wine starts itself are x86 ones,
 * which ocerz keeps under itself.
 *
 * The script looks for ocerz when it runs.  It used to name one path, the ocerz of the AArchX that wrote it,
 * and a bottle went on running under that one whatever was installed since: a bottle switched by a build of
 * 0.9 still ran under 0.9 beside an installed 1.0.3, at twice the time to start a Windows program, and a
 * bottle switched by a copy that was then moved went back to Rosetta without a word.  The path written here
 * is still tried first, the places AArchX installs an ocerz after it, and every start of the app writes the
 * scripts again (refresh_crossover), so the AArchX opened last is the one bottles use.
 *
 * Both scripts set SDL_NO_SIGNAL_HANDLERS.  The winedevice.exe that hosts Wine's game-controller driver loads
 * SDL, and SDL catches signal 15 to make a quit event of it that nothing in Wine reads: that one process
 * ignores the signal every other Wine process dies of.  macOS sends it to all of a launcher's processes at
 * once when a launcher that has already exited is force-quit from the Dock, wineserver among them, and
 * wineserver leaves at once without ending its programs as it does when it shuts down by itself.  So that
 * winedevice.exe stayed, with nothing left that would end it: one of a Steam bottle was found running hours
 * after its session.  Rosetta leaves the same process behind; with the variable set none is left. */
static BOOL write_crossover_shims(NSString *ocerz)
{
    for (NSString *dir in @[ crossover_shims(), crossover_shims_native() ]) {
        BOOL native = [dir isEqualToString:crossover_shims_native()];
        if (![[NSFileManager defaultManager] createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil])
            return NO;
        for (NSString *name in @[ @"wineloader", @"wineserver" ]) {
            NSString *script = [NSString stringWithFormat:
                @"#!/bin/sh\n"
                @"# Written by AArchX.app: CrossOver's own %@, run by ocerz%@ instead of Rosetta.\n"
                @"# The first ocerz is the one of the AArchX opened last; the others are where AArchX installs one.\n"
                @"export WINELOADER=\"$CX_ROOT/bin/wineloader\"\n"
                @"export WINESERVER=\"$CX_ROOT/bin/wineserver\"\n"
                @"# SDL in Wine's game-controller driver would catch signal 15 and leave a winedevice.exe behind.\n"
                @"export SDL_NO_SIGNAL_HANDLERS=1\n"
                @"for ocerz in %@ \"$HOME/.aarchx/ocerz\" /Applications/AArchX.app/Contents/Resources/aarchx/ocerz \\\n"
                @"    \"$HOME/Applications/AArchX.app/Contents/Resources/aarchx/ocerz\" /opt/homebrew/bin/ocerz /usr/local/bin/ocerz; do\n"
                @"    [ -x \"$ocerz\" ] && exec \"$ocerz\"%@ -- \"$CX_ROOT/bin/%@\" \"$@\"\n"
                @"done\n"
                @"exec \"$CX_ROOT/bin/%@\" \"$@\"\n",
                name, native ? @" in native mode" : @"", shell_quote(ocerz), native ? @" -native" : @"", name, name];
            NSString *path = [dir stringByAppendingPathComponent:name];
            if (![script writeToFile:path atomically:YES encoding:NSUTF8StringEncoding error:nil])
                return NO;
            [[NSFileManager defaultManager] setAttributes:@{ NSFilePosixPermissions : @0755 } ofItemAtPath:path error:nil];
        }
    }
    return YES;
}

/* The [Wine] "BinPath" line of a cxbottle.conf, as an index into its lines, or
 * -1; *wine_at gets the index of the [Wine] header, or -1. */
static NSInteger binpath_line(NSArray<NSString *> *lines, NSInteger *wine_at)
{
    NSString *section = @"";
    NSInteger found = -1;
    *wine_at = -1;
    for (NSInteger i = 0; i < (NSInteger)lines.count; i++) {
        NSString *t = [lines[i] stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
        if ([t hasPrefix:@"["]) {
            section = t;
            if ([t caseInsensitiveCompare:@"[Wine]"] == NSOrderedSame && *wine_at < 0)
                *wine_at = i;
            continue;
        }
        if ([section caseInsensitiveCompare:@"[Wine]"] == NSOrderedSame && [t hasPrefix:@"\"BinPath\""])
            found = i;
    }
    return found;
}

static BOOL bottle_uses_aarchx(NSString *conf)
{
    NSString *text = [NSString stringWithContentsOfFile:conf encoding:NSUTF8StringEncoding error:nil];
    NSArray *lines = [text componentsSeparatedByString:@"\n"];
    NSInteger wine_at;
    NSInteger i = text ? binpath_line(lines, &wine_at) : -1;
    return i >= 0 && [lines[i] rangeOfString:crossover_shims()].location != NSNotFound;
}

/* Whether a switched bottle's BinPath names the scripts that pass -native. */
static BOOL bottle_is_native(NSString *conf)
{
    NSString *text = [NSString stringWithContentsOfFile:conf encoding:NSUTF8StringEncoding error:nil];
    NSArray *lines = [text componentsSeparatedByString:@"\n"];
    NSInteger wine_at;
    NSInteger i = text ? binpath_line(lines, &wine_at) : -1;
    return i >= 0 && [lines[i] rangeOfString:[crossover_shims_native() stringByAppendingString:@":"]].location != NSNotFound;
}

/* Sets or removes the bottle's BinPath; native picks the scripts that pass
 * -native.  A BinPath someone else set is left alone and reported as a
 * failure. */
static BOOL set_bottle_aarchx(NSString *conf, BOOL on, BOOL native)
{
    NSString *text = [NSString stringWithContentsOfFile:conf encoding:NSUTF8StringEncoding error:nil];
    if (!text)
        return NO;
    NSMutableArray<NSString *> *lines = [[text componentsSeparatedByString:@"\n"] mutableCopy];
    NSInteger wine_at;
    NSInteger i = binpath_line(lines, &wine_at);
    BOOL ours = i >= 0 && [lines[i] rangeOfString:crossover_shims()].location != NSNotFound;
    if (i >= 0 && !ours)
        return NO;
    NSString *line = [NSString stringWithFormat:@"\"BinPath\" = \"%@\"", crossover_binpath(native)];
    if (on && ours)
        lines[i] = line;
    else if (on && wine_at >= 0)
        [lines insertObject:line atIndex:wine_at + 1];
    else if (on)
        [lines addObjectsFromArray:@[ @"[Wine]", line, @"" ]];
    else if (ours)
        [lines removeObjectAtIndex:i];
    else
        return YES;
    return [[lines componentsJoinedByString:@"\n"] writeToFile:conf atomically:YES encoding:NSUTF8StringEncoding error:nil];
}

/* Where CrossOver lives, for the launcher scripts: never a translocated copy,
 * whose path is gone once that copy quits. */
static NSString *crossover_home(void)
{
    for (NSString *c in crossover_candidates())
        if ([c rangeOfString:@"/AppTranslocation/"].location == NSNotFound &&
            [[NSFileManager defaultManager]
                isExecutableFileAtPath:[c stringByAppendingPathComponent:@"Contents/SharedSupport/CrossOver/bin/wine"]])
            return c;
    return nil;
}

/* The launchers CrossOver wrote for a bottle into ~/Applications/CrossOver,
 * each naming its bottle in its Info.plist. */
static NSArray<NSString *> *crossover_launchers(NSString *bottle)
{
    NSString *root = [NSHomeDirectory() stringByAppendingPathComponent:@"Applications/CrossOver"];
    NSMutableArray *found = [NSMutableArray array];
    NSDirectoryEnumerator *e = [[NSFileManager defaultManager] enumeratorAtPath:root];
    for (NSString *rel in e) {
        if (![rel.pathExtension isEqualToString:@"app"])
            continue;
        [e skipDescendants];
        NSString *app = [root stringByAppendingPathComponent:rel];
        NSDictionary *info =
            [NSDictionary dictionaryWithContentsOfFile:[app stringByAppendingPathComponent:@"Contents/Info.plist"]];
        if ([info[@"CXHelperAppBottleName"] isEqual:bottle] && [info[@"CFBundleExecutable"] length])
            [found addObject:app];
    }
    return found;
}

static NSString *const kLauncherMark = @"# Written by AArchX.app";

/* What a switched launcher runs.  Opened from Finder, the Dock or CrossOver,
 * with no arguments, it runs the command CrossOver wrote for the program (its
 * CrossOverHelperCommand, a script that calls CrossOver's wine with the bottle
 * and the program) as it is: the launcher itself would add
 * --enable-alt-loader, whose processes do not run under ocerz yet.  With
 * arguments it is CrossOver asking for the launcher itself, and the original
 * gets them.  The script becomes that command, so the launcher stays running
 * while the program does, as CrossOver's own launcher would.
 *
 * CrossOver's command names its wine by a full path, the path of the CrossOver that wrote it, and that path
 * is dead once CrossOver has moved: one first opened from Downloads ran from a randomised copy
 * (/private/var/folders/.../AppTranslocation/...) and wrote that into every command, and dragging it to
 * Applications afterwards rewrote none of them.  The script used to run the command whenever the file was
 * there, so each launcher of such a bottle ended at once with status 126 and nothing on screen.  It now looks
 * at the path first, and when no wine is there, gives the same command to the CrossOver that is here: the
 * one the app found, or one in the usual places.  Its last resort used to hand the command file itself to
 * wine --start, which is a shell script and not a program of the bottle; the last resort is CrossOver's own
 * launcher now, under Rosetta. */
static NSString *launcher_script(NSString *exe, NSString *crossover)
{
    return [NSString stringWithFormat:
        @"#!/bin/sh\n"
        @"%@: starts this program through CrossOver's own wine without its\n"
        @"# alternate loader, so it runs under AArchX instead of Rosetta.  Switching the\n"
        @"# bottle off in AArchX puts the original launcher back.\n"
        @"here=$(cd \"$(dirname \"$0\")\" && pwd)\n"
        @"orig=\"$here/%@.cx-original\"\n"
        @"case \"$1\" in ''|-psn_*) ;; *) exec \"$orig\" \"$@\" ;; esac\n"
        @"info=\"$here/../Info.plist\"\n"
        @"target=$(/usr/bin/plutil -extract CrossOverHelperCommand raw \"$info\" 2>/dev/null | /usr/bin/sed 's/^\"//; s/\"$//')\n"
        @"if [ -f \"$target\" ]; then\n"
        @"    # CrossOver's command names its wine by a full path, which is dead once CrossOver has moved.\n"
        @"    theirs=$(/usr/bin/sed -n 's/^exec \"\\([^\"]*\\)\".*/\\1/p' \"$target\" | /usr/bin/head -1)\n"
        @"    if [ -x \"$target\" ] && { [ -z \"$theirs\" ] || [ -x \"$theirs\" ]; }; then\n"
        @"        exec \"$target\"\n"
        @"    fi\n"
        @"    # The same command, with the wine of the CrossOver that is here in place of the dead one.\n"
        @"    for app in %@ /Applications/CrossOver.app \"$HOME/Applications/CrossOver.app\"; do\n"
        @"        wine=\"$app/Contents/SharedSupport/CrossOver/bin/wine\"\n"
        @"        if [ -n \"$theirs\" ] && [ -x \"$wine\" ]; then\n"
        @"            exec /bin/sh -c \"$(/usr/bin/sed 's/^exec \"[^\"]*\"/exec \"$0\"/' \"$target\")\" \"$wine\"\n"
        @"        fi\n"
        @"    done\n"
        @"fi\n"
        @"exec \"$orig\" \"$@\"\n",
        kLauncherMark, exe, shell_quote(crossover ? crossover : @"/Applications/CrossOver.app")];
}

/* Points one launcher at that script, keeping its own executable beside it as
 * <name>.cx-original, or puts the original back.  Unticking leaves a launcher
 * CrossOver has written again since as CrossOver wrote it.  Ticking takes such
 * a launcher as the original from then on: it used to find the older
 * <name>.cx-original still beside it and refuse, so a launcher CrossOver had
 * written again could never be switched again. */
static BOOL set_launcher_aarchx(NSString *app, BOOL on, NSString *crossover)
{
    NSFileManager *fm = [NSFileManager defaultManager];
    NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:[app stringByAppendingPathComponent:@"Contents/Info.plist"]];
    NSString *exe = info[@"CFBundleExecutable"];
    if (!exe.length)
        return NO;
    NSString *path = [[app stringByAppendingPathComponent:@"Contents/MacOS"] stringByAppendingPathComponent:exe];
    NSString *orig = [path stringByAppendingString:@".cx-original"];
    NSString *current = [NSString stringWithContentsOfFile:path encoding:NSUTF8StringEncoding error:nil];
    BOOL ours = [current rangeOfString:kLauncherMark].location != NSNotFound;
    BOOL wrapped = [fm fileExistsAtPath:orig];
    if (!on) {
        if (!wrapped || !ours)
            return YES;
        return [fm removeItemAtPath:path error:nil] && [fm moveItemAtPath:orig toPath:path error:nil];
    }
    BOOL moved = NO;
    if (!wrapped) {
        if (![fm moveItemAtPath:path toPath:orig error:nil])
            return NO;
        moved = YES;
    } else if (!ours && [fm fileExistsAtPath:path]) {
        if (![fm removeItemAtPath:orig error:nil] || ![fm moveItemAtPath:path toPath:orig error:nil])
            return NO;
        moved = YES;
    }
    if (![launcher_script(exe, crossover) writeToFile:path atomically:YES encoding:NSUTF8StringEncoding error:nil] ||
        ![fm setAttributes:@{ NSFilePosixPermissions : @0755 } ofItemAtPath:path error:nil]) {
        if (moved) {
            [fm removeItemAtPath:path error:nil];
            [fm moveItemAtPath:orig toPath:path error:nil];
        }
        return NO;
    }
    return YES;
}

/* Every launcher of a bottle; NO if any of them could not be changed. */
static BOOL set_launchers_aarchx(NSString *bottle, BOOL on)
{
    NSString *crossover = crossover_home();
    BOOL ok = YES;
    for (NSString *app in crossover_launchers(bottle))
        ok = set_launcher_aarchx(app, on, crossover) && ok;
    return ok;
}

/* Bottles switched by an earlier AArchX go on using what that one wrote: the path of its ocerz in the two
 * scripts, and launcher scripts as it wrote them.  So each start of the app writes both again, when this copy
 * is one that stays where it is.  Nothing is written for someone who never switched a bottle. */
static void refresh_crossover(void)
{
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *ocerz = find_ocerz();
    BOOL is_dir = NO;
    if (!ocerz || path_is_passing(ocerz) || ![fm fileExistsAtPath:crossover_shims() isDirectory:&is_dir] || !is_dir)
        return;
    write_crossover_shims(ocerz);
    NSString *dir = crossover_bottles();
    for (NSString *b in [fm contentsOfDirectoryAtPath:dir error:nil])
        if (bottle_uses_aarchx([[dir stringByAppendingPathComponent:b] stringByAppendingPathComponent:@"cxbottle.conf"]))
            set_launchers_aarchx(b, YES);
}

/* A copy downloaded with a browser carries the quarantine flag on every file;
 * once the user has let the app open, ocerz inside it must not be stopped
 * again on its own. */
static void clear_own_quarantine(void)
{
    NSString *res = [[NSBundle mainBundle].bundlePath stringByAppendingPathComponent:@"Contents/Resources/aarchx"];
    NSDirectoryEnumerator *e = [[NSFileManager defaultManager] enumeratorAtPath:res];
    removexattr(res.fileSystemRepresentation, "com.apple.quarantine", 0);
    for (NSString *rel in e) {
        NSString *p = [res stringByAppendingPathComponent:rel];
        removexattr(p.fileSystemRepresentation, "com.apple.quarantine", XATTR_NOFOLLOW);
    }
}


/*
 * ---- updates ----
 * A day apart at most, the app asks GitHub which release of AArchX is the
 * latest and offers it when it is newer than itself.  What it can do then
 * depends on how this copy got here.  The self-contained app, the one in the
 * disk image and the zip, replaces itself: the release's AArchX.zip is
 * fetched, its SHA-256 compared with the .sha256 file published beside it,
 * unpacked next to the app, checked to be the version that was offered and to
 * carry a signature that verifies, and moved into the app's place.  The app
 * the one-line installer put in ~/Applications replaces ~/.aarchx with the
 * release's archive as the installer does, keeping the 32-bit runtimes, and
 * itself with the app in it.  A copy Homebrew installed is Homebrew's to
 * change, so the user is given its command, and any other copy the release's
 * page.
 *
 * Nothing here is signed with an identity Apple issued, so what vouches for
 * a download is GitHub's TLS and the checksum from the same release, and
 * files are taken from this repository's release downloads only.  Nothing
 * about the user is sent: the request names the app's version.  The defaults
 * key UpdateCheckOff turns the daily question off, and UpdateAutomatically
 * installs a release that is found without asking, when nothing is running.
 * An update is never put in while a program runs: its ocerz would be moved
 * from under it.
 */
static NSString *const UPDATE_FEED = @"https://api.github.com/repos/mont127/AArchX/releases/latest";
static NSString *const UPDATE_DOWNLOADS = @"https://github.com/mont127/AArchX/releases/download/";

/* -1, 0 or 1 for two dotted versions compared field by field as numbers, so that 1.0.10 is newer than 1.0.9. */
static int version_compare(NSString *a, NSString *b)
{
    NSArray<NSString *> *x = [a componentsSeparatedByString:@"."], *y = [b componentsSeparatedByString:@"."];
    for (NSUInteger i = 0; i < MAX(x.count, y.count); i++) {
        NSInteger p = i < x.count ? x[i].integerValue : 0, q = i < y.count ? y[i].integerValue : 0;
        if (p != q)
            return p < q ? -1 : 1;
    }
    return 0;
}

/* How the AArchX this app runs was installed, which decides how it can be replaced. */
enum { INSTALL_BUNDLED, INSTALL_HOME, INSTALL_HOMEBREW, INSTALL_OTHER };
static int install_kind(NSString *bundle, NSString *ocerz, NSString *home)
{
    NSString *real_bundle = bundle.stringByResolvingSymlinksInPath;
    NSString *real_ocerz = ocerz.stringByResolvingSymlinksInPath ?: @"";
    for (NSString *p in @[ real_bundle, real_ocerz ])
        if ([p rangeOfString:@"/Caskroom/"].location != NSNotFound || [p rangeOfString:@"/Cellar/"].location != NSNotFound)
            return INSTALL_HOMEBREW;
    if ([real_ocerz hasPrefix:[real_bundle stringByAppendingString:@"/Contents/Resources/aarchx/"]])
        return INSTALL_BUNDLED;
    if ([real_ocerz isEqualToString:[home stringByAppendingPathComponent:@"ocerz"].stringByResolvingSymlinksInPath])
        return INSTALL_HOME;
    return INSTALL_OTHER;
}

/* A release as the feed describes it: its version, its page, and the address of each of its files by name. */
@interface Release : NSObject
@property(copy) NSString *version;
@property(copy) NSString *page;
@property(strong) NSDictionary<NSString *, NSString *> *files;
@end
@implementation Release
@end

static Release *release_from_feed(NSData *json)
{
    id top = json ? [NSJSONSerialization JSONObjectWithData:json options:0 error:nil] : nil;
    if (![top isKindOfClass:[NSDictionary class]])
        return nil;
    NSDictionary *d = top;
    NSString *tag = d[@"tag_name"];
    if (![tag isKindOfClass:[NSString class]] || [d[@"draft"] boolValue] || [d[@"prerelease"] boolValue])
        return nil;
    Release *r = [Release new];
    r.version = [tag hasPrefix:@"v"] ? [tag substringFromIndex:1] : tag;
    NSCharacterSet *other = [NSCharacterSet characterSetWithCharactersInString:@"0123456789."].invertedSet;
    if (!r.version.length || [r.version rangeOfCharacterFromSet:other].location != NSNotFound)
        return nil;
    r.page = [d[@"html_url"] isKindOfClass:[NSString class]] ? d[@"html_url"] : nil;
    NSMutableDictionary *files = [NSMutableDictionary dictionary];
    NSArray *assets = [d[@"assets"] isKindOfClass:[NSArray class]] ? d[@"assets"] : @[];
    for (NSDictionary *a in assets)
        if ([a isKindOfClass:[NSDictionary class]] && [a[@"name"] isKindOfClass:[NSString class]] &&
            [a[@"browser_download_url"] isKindOfClass:[NSString class]])
            files[a[@"name"]] = a[@"browser_download_url"];
    r.files = files;
    return r;
}

static NSString *app_version(void)
{
    return [[NSBundle mainBundle] objectForInfoDictionaryKey:@"CFBundleShortVersionString"] ?: @"0";
}

/* The bytes at an address, or nil with *why set.  It waits for the answer, so it is not for the main thread.
 * `anywhere` is the tests', which serve a release from a folder: the app itself asks GitHub's API for the feed
 * and takes files from this repository's release downloads, and refuses any other address before asking it. */
static NSData *update_fetch(NSString *address, BOOL anywhere, NSString **why)
{
    NSURL *url = [NSURL URLWithString:address];
    if (!url || (!anywhere && ![address isEqualToString:UPDATE_FEED] && ![address hasPrefix:UPDATE_DOWNLOADS])) {
        *why = [NSString stringWithFormat:@"the release names an address that is not one of AArchX's downloads: %@", address];
        return nil;
    }
    if (url.isFileURL) {
        NSData *d = [NSData dataWithContentsOfURL:url];
        if (!d)
            *why = [NSString stringWithFormat:@"cannot read %@", url.path];
        return d;
    }
    NSMutableURLRequest *request = [NSMutableURLRequest requestWithURL:url
                                                           cachePolicy:NSURLRequestReloadIgnoringLocalCacheData
                                                       timeoutInterval:60];
    [request setValue:[@"AArchX/" stringByAppendingString:app_version()] forHTTPHeaderField:@"User-Agent"];
    NSURLSession *session = [NSURLSession sessionWithConfiguration:[NSURLSessionConfiguration ephemeralSessionConfiguration]];
    __block NSData *got = nil;
    __block NSString *failure = nil;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [[session dataTaskWithRequest:request completionHandler:^(NSData *data, NSURLResponse *response, NSError *error) {
        NSInteger status = [response isKindOfClass:[NSHTTPURLResponse class]] ? ((NSHTTPURLResponse *)response).statusCode : 0;
        if (error)
            failure = error.localizedDescription;
        else if (status != 200)
            failure = [NSString stringWithFormat:@"the server answered %ld", (long)status];
        else
            got = data;
        dispatch_semaphore_signal(done);
    }] resume];
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    [session finishTasksAndInvalidate];
    if (!got)
        *why = failure ?: @"no answer";
    return got;
}

static NSString *sha256_hex(NSData *d)
{
    unsigned char h[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(d.bytes, (CC_LONG)d.length, h);
    NSMutableString *s = [NSMutableString string];
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++)
        [s appendFormat:@"%02x", h[i]];
    return s;
}

/* A file of the release, and only if it is the one its .sha256 file names. */
static NSData *release_file(Release *r, NSString *name, BOOL anywhere, NSString **why)
{
    NSString *at = r.files[name], *sum_at = r.files[[name stringByAppendingString:@".sha256"]];
    if (!at || !sum_at) {
        *why = [NSString stringWithFormat:@"release %@ has no %@ with a checksum", r.version, name];
        return nil;
    }
    NSData *sum = update_fetch(sum_at, anywhere, why);
    if (!sum)
        return nil;
    NSString *said = [[NSString alloc] initWithData:sum encoding:NSUTF8StringEncoding] ?: @"";
    NSString *want = [said componentsSeparatedByCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]].firstObject.lowercaseString;
    if (want.length != 2 * CC_SHA256_DIGEST_LENGTH) {
        *why = @"the release's checksum file does not hold a SHA-256";
        return nil;
    }
    NSData *d = update_fetch(at, anywhere, why);
    if (!d)
        return nil;
    if (![sha256_hex(d) isEqualToString:want]) {
        *why = [NSString stringWithFormat:@"%@ is not the file the release's checksum names", name];
        return nil;
    }
    return d;
}

static int run_tool(NSString *tool, NSArray<NSString *> *arguments)
{
    NSTask *t = [NSTask new];
    t.executableURL = [NSURL fileURLWithPath:tool];
    t.arguments = arguments;
    t.standardOutput = [NSFileHandle fileHandleWithNullDevice];
    t.standardError = [NSFileHandle fileHandleWithNullDevice];
    if (![t launchAndReturnError:nil])
        return -1;
    [t waitUntilExit];
    return t.terminationStatus;
}

/* A folder beside `path`, on its volume, so that moving something out of it into place is a rename. */
static NSString *update_workplace(NSString *path)
{
    NSString *work = [path.stringByDeletingLastPathComponent
        stringByAppendingPathComponent:[@".aarchx-update-" stringByAppendingString:[NSUUID UUID].UUIDString]];
    return [[NSFileManager defaultManager] createDirectoryAtPath:work withIntermediateDirectories:NO attributes:nil error:nil] ? work : nil;
}

/* Puts the self-contained app of a release where `bundle` is.  The old app goes back if the new one cannot be
 * moved in, and nothing of the attempt is left beside it either way. */
static BOOL install_bundled_update(NSData *zip, NSString *version, NSString *bundle, NSString **why)
{
    NSFileManager *fm = [NSFileManager defaultManager];
    if ([bundle rangeOfString:@"/AppTranslocation/"].location != NSNotFound) {
        *why = @"macOS is running this AArchX from a temporary copy. Move it to Applications and open it from there.";
        return NO;
    }
    NSString *work = update_workplace(bundle);
    if (!work) {
        *why = [NSString stringWithFormat:@"the folder %@ is in cannot be written to", bundle.lastPathComponent];
        return NO;
    }
    NSString *archive = [work stringByAppendingPathComponent:@"AArchX.zip"];
    NSString *fresh = [work stringByAppendingPathComponent:@"AArchX.app"], *old = [work stringByAppendingPathComponent:@"old.app"];
    NSDictionary *info = nil;
    BOOL ok = NO;
    if (![zip writeToFile:archive atomically:NO])
        *why = @"the download could not be written";
    else if (run_tool(@"/usr/bin/ditto", @[ @"-x", @"-k", archive, work ]) != 0)
        *why = @"the download does not unpack";
    else if (!(info = [NSDictionary dictionaryWithContentsOfFile:[fresh stringByAppendingPathComponent:@"Contents/Info.plist"]]) ||
             ![info[@"CFBundleShortVersionString"] isEqual:version])
        *why = [NSString stringWithFormat:@"the download is not AArchX %@", version];
    else if (![fm isExecutableFileAtPath:[fresh stringByAppendingPathComponent:@"Contents/MacOS/AArchX"]] ||
             ![fm isExecutableFileAtPath:[fresh stringByAppendingPathComponent:@"Contents/Resources/aarchx/ocerz"]])
        *why = @"the download is not a whole AArchX";
    else if (run_tool(@"/usr/bin/codesign", @[ @"--verify", @"--strict", @"--deep", fresh ]) != 0)
        *why = @"the download's signature does not verify";
    else if (![fm moveItemAtPath:bundle toPath:old error:nil])
        *why = [NSString stringWithFormat:@"%@ cannot be moved aside", bundle.lastPathComponent];
    else if (![fm moveItemAtPath:fresh toPath:bundle error:nil]) {
        [fm moveItemAtPath:old toPath:bundle error:nil];
        *why = @"the new app could not be moved into place";
    } else
        ok = YES;
    [fm removeItemAtPath:work error:nil];
    return ok;
}

static NSString *ocerz_version(NSString *ocerz);

/* Puts a release's archive where ~/.aarchx (`home`) is, as docs/install.sh does: the 32-bit runtimes a user
 * fetched once are kept, and the app the archive carries takes the place of `app`, the one the installer put in
 * ~/Applications, when there is one. */
static BOOL install_home_update(NSData *archive, NSString *version, NSString *home, NSString *app, NSString **why)
{
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *work = update_workplace(home);
    if (!work) {
        *why = [NSString stringWithFormat:@"the folder %@ is in cannot be written to", home.lastPathComponent];
        return NO;
    }
    NSString *file = [work stringByAppendingPathComponent:@"aarchx.tar.gz"];
    NSString *fresh = [work stringByAppendingPathComponent:@"aarchx"], *old = [work stringByAppendingPathComponent:@"old"];
    NSString *fresh_ocerz = [fresh stringByAppendingPathComponent:@"ocerz"];
    BOOL ok = NO;
    if (![archive writeToFile:file atomically:NO])
        *why = @"the download could not be written";
    else if (run_tool(@"/usr/bin/tar", @[ @"-xzf", file, @"-C", work ]) != 0)
        *why = @"the download does not unpack";
    else if (![fm isExecutableFileAtPath:fresh_ocerz] ||
             ![ocerz_version(fresh_ocerz) isEqualToString:[@"AArchX " stringByAppendingString:version]])
        *why = [NSString stringWithFormat:@"the download is not AArchX %@", version];
    else if (![fm moveItemAtPath:home toPath:old error:nil])
        *why = [NSString stringWithFormat:@"%@ cannot be moved aside", home];
    else if (![fm moveItemAtPath:fresh toPath:home error:nil]) {
        [fm moveItemAtPath:old toPath:home error:nil];
        *why = @"the new files could not be moved into place";
    } else {
        ok = YES;
        NSString *kept = [old stringByAppendingPathComponent:@"runtime/guest32"];
        NSString *keep_at = [home stringByAppendingPathComponent:@"runtime/guest32"];
        if ([fm fileExistsAtPath:kept] && ![fm fileExistsAtPath:keep_at])
            [fm moveItemAtPath:kept toPath:keep_at error:nil];
        NSString *new_app = [home stringByAppendingPathComponent:@"AArchX.app"];
        NSString *old_app = [work stringByAppendingPathComponent:@"old.app"];
        if (app.length && [fm fileExistsAtPath:new_app] && [fm fileExistsAtPath:app] && [fm moveItemAtPath:app toPath:old_app error:nil] &&
            ![fm moveItemAtPath:new_app toPath:app error:nil])
            [fm moveItemAtPath:old_app toPath:app error:nil];
    }
    [fm removeItemAtPath:work error:nil];
    return ok;
}

/* Opens `bundle` once this process is gone, and ends it. */
static void relaunch(NSString *bundle)
{
    NSTask *t = [NSTask new];
    t.executableURL = [NSURL fileURLWithPath:@"/bin/sh"];
    t.arguments = @[ @"-c", @"while kill -0 \"$1\" 2>/dev/null; do sleep 0.2; done; exec /usr/bin/open \"$2\"", @"sh",
                     [NSString stringWithFormat:@"%d", getpid()], bundle ];
    [t launchAndReturnError:nil];
    [NSApp terminate:nil];
}

/* What `ocerz version` prints, e.g. "AArchX 0.7". */
static NSString *ocerz_version(NSString *ocerz)
{
    NSTask *t = [NSTask new];
    t.executableURL = [NSURL fileURLWithPath:ocerz];
    t.arguments = @[ @"version" ];
    NSPipe *pipe = [NSPipe pipe];
    t.standardOutput = pipe;
    t.standardError = [NSFileHandle fileHandleWithNullDevice];
    if (![t launchAndReturnError:nil])
        return @"ocerz";
    NSData *d = [pipe.fileHandleForReading readDataToEndOfFile];
    [t waitUntilExit];
    NSString *v = [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding];
    v = [v stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    return v.length ? v : @"ocerz";
}


enum { KIND_INTEL, KIND_I386, KIND_WINDOWS };

/* One run of one program: what the Activity list shows. */
@interface Run : NSObject
@property(copy) NSString *name;
@property(copy) NSString *path;
@property(copy) NSString *status;
@property(copy) NSString *log;
@property(copy) NSString *mode;
@property(copy) NSString *wine;
@property(copy) NSString *winePrefix;
@property(strong) NSDate *started;
@property(strong) NSTask *task;
/* For a run in native mode that has cache mode to fall back on: the arguments of that second run. */
@property(copy) NSArray *fallbackArgs;
@end
@implementation Run
@end

/* Whether the end of a run's log holds a line of ocerz's own.  An exit code alone does not say that native
 * mode gave up: 71 and 72 are also what a program may exit with by itself. */
static BOOL log_ends_with(NSString *log, NSString *line)
{
    NSFileHandle *h = [NSFileHandle fileHandleForReadingAtPath:log];
    if (!h)
        return NO;
    unsigned long long size = [h seekToEndOfFile];
    [h seekToFileOffset:size > 8192 ? size - 8192 : 0];
    NSString *tail = [[NSString alloc] initWithData:[h readDataToEndOfFile] encoding:NSUTF8StringEncoding];
    [h closeFile];
    return tail && [tail rangeOfString:line].location != NSNotFound;
}

/* A program in the library, and its latest run. */
@interface Item : NSObject
@property(copy) NSString *path;
@property(copy) NSString *name;
@property int kind;
@property(strong) NSImage *icon;
@property(strong) Run *run;
@end
@implementation Item
@end

/* What a path is to AArchX, or -1 with *why set when it cannot run it. */
static int program_kind(NSString *path, NSString **why)
{
    if (is_windows_program(path))
        return KIND_WINDOWS;
    NSString *exe = executable_of(path);
    int arches = exe ? macho_arches(exe) : 0;
    if (!arches) {
        *why = @"AArchX runs Intel macOS apps and command-line programs, and Windows programs through Wine.";
        return -1;
    }
    if (!(arches & (ARCH_X86_64 | ARCH_I386))) {
        *why = @"It is already an Apple silicon program and runs on this Mac by itself.";
        return -1;
    }
    return arches & ARCH_X86_64 ? KIND_INTEL : KIND_I386;
}

@class AppDelegate;

/* A scroll view's content starts at the top only in a flipped view. */
@interface FlippedView : NSView
@end
@implementation FlippedView
- (BOOL)isFlipped
{
    return YES;
}
@end

@interface AppDelegate : NSObject <NSApplicationDelegate, NSTableViewDataSource, NSTableViewDelegate,
                                   NSCollectionViewDataSource, NSCollectionViewDelegate, NSToolbarDelegate>
@property(strong) NSWindow *window;
@property(strong) NSTabView *tabs;
@property(strong) NSSegmentedControl *viewSwitch;
@property(strong) NSCollectionView *grid;
@property(strong) NSView *emptyState;
@property(strong) NSTableView *table;
@property(strong) NSButton *nativeBox;
@property(strong) NSButton *fexBox;
@property(strong) NSPopUpButton *winePopup;
@property(strong) NSButton *crossoverButton;
@property(strong) NSArray<WineBuild *> *wines;
@property(strong) NSTextField *footer;
@property(strong) NSMutableArray<Run *> *runs;
@property(strong) NSMutableArray<Item *> *items;
@property BOOL updateBusy;          /* a check or an install is under way */
- (void)addPaths:(NSArray<NSString *> *)paths run:(BOOL)run;
- (void)runItem:(Item *)item native:(BOOL)native;
- (void)runItem:(Item *)item native:(BOOL)native fex:(BOOL)fex;
- (NSMenu *)menuForItem:(Item *)item;
@end

/* The library's area: takes dropped files, and outlines itself while empty or
 * while something is dragged over it. */
@interface DropArea : NSView
@property(weak) AppDelegate *owner;
@property BOOL hot;
@property BOOL empty;
@end

@implementation DropArea

- (instancetype)initWithFrame:(NSRect)frame
{
    if ((self = [super initWithFrame:frame]))
        [self registerForDraggedTypes:@[ NSPasteboardTypeFileURL ]];
    return self;
}

- (void)drawRect:(NSRect)dirty
{
    if (!self.hot && !self.empty)
        return;
    NSBezierPath *b = [NSBezierPath bezierPathWithRoundedRect:NSInsetRect(self.bounds, 10, 10) xRadius:12 yRadius:12];
    CGFloat dash[] = { 6, 5 };
    [b setLineDash:dash count:2 phase:0];
    b.lineWidth = self.hot ? 2 : 1.5;
    [(self.hot ? [NSColor controlAccentColor] : [NSColor tertiaryLabelColor]) setStroke];
    [b stroke];
}

- (NSArray<NSString *> *)pathsFrom:(id<NSDraggingInfo>)info
{
    NSArray *urls = [info.draggingPasteboard readObjectsForClasses:@[ [NSURL class] ]
                                                           options:@{ NSPasteboardURLReadingFileURLsOnlyKey : @YES }];
    NSMutableArray *paths = [NSMutableArray array];
    for (NSURL *u in urls)
        [paths addObject:u.path];
    return paths;
}

- (NSDragOperation)draggingEntered:(id<NSDraggingInfo>)info
{
    if (![self pathsFrom:info].count)
        return NSDragOperationNone;
    self.hot = YES;
    [self setNeedsDisplay:YES];
    return NSDragOperationCopy;
}

- (void)draggingExited:(id<NSDraggingInfo>)info
{
    self.hot = NO;
    [self setNeedsDisplay:YES];
}

/* One program dropped is added and run, as a droplet would; several are only
 * added, so a whole folder of apps does not start at once. */
- (BOOL)performDragOperation:(id<NSDraggingInfo>)info
{
    self.hot = NO;
    [self setNeedsDisplay:YES];
    NSArray *paths = [self pathsFrom:info];
    [self.owner addPaths:paths run:paths.count == 1];
    return paths.count > 0;
}

@end

/* A library tile: the program's icon, its name, and one line saying what it
 * is or that it is running. */
@interface TileView : NSView
@property(weak) AppDelegate *owner;
@property(weak) Item *item;
@property BOOL selected;
@end

@implementation TileView

- (BOOL)wantsUpdateLayer
{
    return YES;
}

- (void)updateLayer
{
    self.layer.cornerRadius = 10;
    self.layer.backgroundColor =
        self.selected ? [[NSColor controlAccentColor] colorWithAlphaComponent:0.22].CGColor : NSColor.clearColor.CGColor;
}

- (void)mouseDown:(NSEvent *)e
{
    [super mouseDown:e];
    if (e.clickCount == 2 && self.item)
        [self.owner runItem:self.item native:NO];
}

- (NSMenu *)menuForEvent:(NSEvent *)e
{
    return self.item ? [self.owner menuForItem:self.item] : nil;
}

@end

@interface Tile : NSCollectionViewItem
@property(strong) NSTextField *caption;
@property(weak) AppDelegate *owner;
- (void)show:(Item *)item;
@end

@implementation Tile

- (void)loadView
{
    TileView *v = [[TileView alloc] initWithFrame:NSMakeRect(0, 0, 132, 136)];
    v.wantsLayer = YES;
    NSImageView *icon = [NSImageView new];
    icon.imageScaling = NSImageScaleProportionallyUpOrDown;
    NSTextField *name = [NSTextField labelWithString:@""];
    name.font = [NSFont systemFontOfSize:12 weight:NSFontWeightMedium];
    name.alignment = NSTextAlignmentCenter;
    name.maximumNumberOfLines = 2;
    name.lineBreakMode = NSLineBreakByTruncatingMiddle;
    name.cell.wraps = YES;
    self.caption = [NSTextField labelWithString:@""];
    self.caption.font = [NSFont systemFontOfSize:11];
    self.caption.alignment = NSTextAlignmentCenter;
    self.caption.textColor = [NSColor secondaryLabelColor];
    for (NSView *sub in @[ icon, name, self.caption ]) {
        sub.translatesAutoresizingMaskIntoConstraints = NO;
        [v addSubview:sub];
    }
    [NSLayoutConstraint activateConstraints:@[
        [icon.topAnchor constraintEqualToAnchor:v.topAnchor constant:10],
        [icon.centerXAnchor constraintEqualToAnchor:v.centerXAnchor],
        [icon.widthAnchor constraintEqualToConstant:64],
        [icon.heightAnchor constraintEqualToConstant:64],
        [name.topAnchor constraintEqualToAnchor:icon.bottomAnchor constant:6],
        [name.leadingAnchor constraintEqualToAnchor:v.leadingAnchor constant:6],
        [name.trailingAnchor constraintEqualToAnchor:v.trailingAnchor constant:-6],
        [self.caption.topAnchor constraintEqualToAnchor:name.bottomAnchor constant:2],
        [self.caption.leadingAnchor constraintEqualToAnchor:v.leadingAnchor constant:6],
        [self.caption.trailingAnchor constraintEqualToAnchor:v.trailingAnchor constant:-6],
    ]];
    self.view = v;
    self.imageView = icon;
    self.textField = name;
}

- (void)setSelected:(BOOL)selected
{
    [super setSelected:selected];
    TileView *v = (TileView *)self.view;
    v.selected = selected;
    [v setNeedsDisplay:YES];
}

- (void)show:(Item *)item
{
    TileView *v = (TileView *)self.view;
    v.item = item;
    v.owner = self.owner;
    self.imageView.image = item.icon;
    self.textField.stringValue = item.name;
    self.view.toolTip = item.path;
    if (item.run.task.running) {
        self.caption.stringValue = @"Running";
        self.caption.textColor = [NSColor systemGreenColor];
    } else {
        self.caption.stringValue = item.kind == KIND_WINDOWS ? @"Windows" : item.kind == KIND_I386 ? @"32-bit" : @"Intel";
        self.caption.textColor = [NSColor secondaryLabelColor];
    }
}

@end

@implementation AppDelegate

- (void)applicationWillFinishLaunching:(NSNotification *)n
{
    self.runs = [NSMutableArray array];
    self.items = [NSMutableArray array];
    clear_own_quarantine();
    refresh_crossover();
    [self buildMenu];
    [self buildWindow];
    [self loadLibrary];
}

- (void)applicationDidFinishLaunching:(NSNotification *)n
{
    [self.window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
    /* once the window is up, and then every hour in case the app stays open for days */
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{ [self updateCheckIfDue]; });
    [NSTimer scheduledTimerWithTimeInterval:3600 repeats:YES block:^(NSTimer *t) { [self updateCheckIfDue]; }];
}

/* ---- updates: see the functions of that name above ---- */

- (BOOL)anythingRunning
{
    for (Run *r in self.runs)
        if (r.task.running)
            return YES;
    return NO;
}

- (void)say:(NSString *)message details:(NSString *)details
{
    NSAlert *a = [NSAlert new];
    a.messageText = message;
    a.informativeText = details ?: @"";
    [a runModal];
}

- (void)updateCheckIfDue
{
    NSUserDefaults *settings = [NSUserDefaults standardUserDefaults];
    NSDate *last = [settings objectForKey:@"UpdateLastCheck"];
    if ([settings boolForKey:@"UpdateCheckOff"] || ([last isKindOfClass:[NSDate class]] && -last.timeIntervalSinceNow < 24 * 3600))
        return;
    [self updateCheckAsked:NO];
}

- (void)checkForUpdates:(id)sender
{
    [self updateCheckAsked:YES];
}

/* Asks which release is the latest.  One the user asked for says how it ended whatever that is; the daily one
 * speaks only when there is something newer. */
- (void)updateCheckAsked:(BOOL)asked
{
    if (self.updateBusy)
        return;
    self.updateBusy = YES;
    [[NSUserDefaults standardUserDefaults] setObject:[NSDate date] forKey:@"UpdateLastCheck"];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        NSString *why = nil;
        NSData *feed = update_fetch(UPDATE_FEED, NO, &why);
        Release *release = feed ? release_from_feed(feed) : nil;
        if (feed && !release)
            why = @"GitHub's answer did not describe a release";
        dispatch_async(dispatch_get_main_queue(), ^{
            self.updateBusy = NO;
            if (!release) {
                if (asked)
                    [self say:@"AArchX could not look for an update" details:why];
            } else if (version_compare(release.version, app_version()) <= 0) {
                if (asked)
                    [self say:[NSString stringWithFormat:@"AArchX %@ is the latest version", app_version()] details:nil];
            } else {
                [self updateFound:release asked:asked];
            }
        });
    });
}

- (void)updateFound:(Release *)release asked:(BOOL)asked
{
    NSUserDefaults *settings = [NSUserDefaults standardUserDefaults];
    NSString *home = [NSHomeDirectory() stringByAppendingPathComponent:@".aarchx"];
    int kind = install_kind([NSBundle mainBundle].bundlePath, find_ocerz(), home);
    BOOL replaceable = kind == INSTALL_BUNDLED || kind == INSTALL_HOME;
    if (!asked && replaceable && [settings boolForKey:@"UpdateAutomatically"]) {
        if (![self anythingRunning])            /* otherwise tomorrow's check, or the next start, finds it again */
            [self updateInstall:release kind:kind quiet:YES];
        return;
    }
    NSAlert *a = [NSAlert new];
    a.messageText = [NSString stringWithFormat:@"AArchX %@ is available", release.version];
    NSString *have = [NSString stringWithFormat:@"You have %@. ", app_version()];
    if (kind == INSTALL_HOMEBREW) {
        a.informativeText = [have stringByAppendingString:@"This copy was installed with Homebrew, which updates it with:\n\nbrew upgrade --cask aarchx"];
        [a addButtonWithTitle:@"Copy Command"];
    } else if (!replaceable) {
        a.informativeText = [have stringByAppendingString:@"This copy runs an ocerz it did not install, so it cannot replace itself."];
        [a addButtonWithTitle:@"Open the Release"];
    } else {
        a.informativeText = [have stringByAppendingString:@"The update comes from the release on GitHub, is checked against the release's SHA-256, and takes this copy's place."];
        [a addButtonWithTitle:@"Update Now"];
        a.showsSuppressionButton = YES;
        a.suppressionButton.title = @"Install updates without asking from now on";
        a.suppressionButton.state = [settings boolForKey:@"UpdateAutomatically"] ? NSControlStateValueOn : NSControlStateValueOff;
    }
    [a addButtonWithTitle:@"Later"];
    if (release.page.length && replaceable)
        [a addButtonWithTitle:@"Release Notes"];
    NSModalResponse chosen = [a runModal];
    if (replaceable)
        [settings setBool:a.suppressionButton.state == NSControlStateValueOn forKey:@"UpdateAutomatically"];
    NSURL *page = release.page.length ? [NSURL URLWithString:release.page] : nil;
    if (chosen == NSAlertThirdButtonReturn && page) {
        [[NSWorkspace sharedWorkspace] openURL:page];
    } else if (chosen == NSAlertFirstButtonReturn) {
        if (kind == INSTALL_HOMEBREW) {
            [[NSPasteboard generalPasteboard] clearContents];
            [[NSPasteboard generalPasteboard] setString:@"brew upgrade --cask aarchx" forType:NSPasteboardTypeString];
        } else if (!replaceable) {
            if (page)
                [[NSWorkspace sharedWorkspace] openURL:page];
        } else {
            [self updateInstall:release kind:kind quiet:NO];
        }
    }
}

/* Fetches the release's file for this kind of copy, puts it in place and starts the new app.  A quiet install
 * is the automatic one: when it cannot be done it says nothing and the next check tries again. */
- (void)updateInstall:(Release *)release kind:(int)kind quiet:(BOOL)quiet
{
    if (self.updateBusy)
        return;
    if ([self anythingRunning]) {
        if (!quiet)
            [self say:@"Programs are still running"
              details:@"An update replaces the ocerz they run on. Stop them or wait for them to end, then choose Check for Updates again."];
        return;
    }
    self.updateBusy = YES;
    self.footer.stringValue = [NSString stringWithFormat:@"Downloading AArchX %@…", release.version];
    NSString *bundle = [NSBundle mainBundle].bundlePath;
    NSString *home = [NSHomeDirectory() stringByAppendingPathComponent:@".aarchx"];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        NSString *why = nil;
        BOOL ok = NO;
        NSData *file = release_file(release, kind == INSTALL_BUNDLED ? @"AArchX.zip" : @"aarchx-macos-arm64.tar.gz", NO, &why);
        if (file)
            ok = kind == INSTALL_BUNDLED ? install_bundled_update(file, release.version, bundle, &why)
                                         : install_home_update(file, release.version, home, bundle, &why);
        dispatch_async(dispatch_get_main_queue(), ^{
            self.updateBusy = NO;
            if (ok) {
                relaunch(bundle);
                return;
            }
            [self updateFooter];
            if (!quiet)
                [self say:[NSString stringWithFormat:@"AArchX %@ was not installed", release.version] details:why];
        });
    });
}

- (void)toggleUpdateCheck:(id)sender
{
    NSUserDefaults *settings = [NSUserDefaults standardUserDefaults];
    [settings setBool:![settings boolForKey:@"UpdateCheckOff"] forKey:@"UpdateCheckOff"];
}

- (void)toggleUpdateAutomatically:(id)sender
{
    NSUserDefaults *settings = [NSUserDefaults standardUserDefaults];
    [settings setBool:![settings boolForKey:@"UpdateAutomatically"] forKey:@"UpdateAutomatically"];
}

- (void)applicationDidBecomeActive:(NSNotification *)n
{
    if (self.winePopup)
        [self fillWines];
    if (self.crossoverButton)
        self.crossoverButton.hidden = find_crossover() == nil;
}

/* Open With and the Dock icon: each program is added and run. */
- (void)application:(NSApplication *)app openURLs:(NSArray<NSURL *> *)urls
{
    NSMutableArray *paths = [NSMutableArray array];
    for (NSURL *u in urls)
        if (u.isFileURL)
            [paths addObject:u.path];
    for (NSString *p in paths)
        [self addPaths:@[ p ] run:YES];
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)app
{
    return YES;
}

- (void)buildMenu
{
    NSMenu *bar = [NSMenu new];
    NSMenuItem *appItem = [NSMenuItem new];
    [bar addItem:appItem];
    NSMenu *appMenu = [NSMenu new];
    [appMenu addItemWithTitle:@"About AArchX" action:@selector(orderFrontStandardAboutPanel:) keyEquivalent:@""];
    [appMenu addItem:[NSMenuItem separatorItem]];
    for (NSArray *entry in @[ @[ @"Check for Updates…", NSStringFromSelector(@selector(checkForUpdates:)) ],
                              @[ @"Look for Updates Every Day", NSStringFromSelector(@selector(toggleUpdateCheck:)) ],
                              @[ @"Install Updates Without Asking", NSStringFromSelector(@selector(toggleUpdateAutomatically:)) ] ])
        [appMenu addItemWithTitle:entry[0] action:NSSelectorFromString(entry[1]) keyEquivalent:@""].target = self;
    [appMenu addItem:[NSMenuItem separatorItem]];
    [appMenu addItemWithTitle:@"Hide AArchX" action:@selector(hide:) keyEquivalent:@"h"];
    [appMenu addItemWithTitle:@"Quit AArchX" action:@selector(terminate:) keyEquivalent:@"q"];
    appItem.submenu = appMenu;
    NSMenuItem *fileItem = [NSMenuItem new];
    [bar addItem:fileItem];
    NSMenu *fileMenu = [[NSMenu alloc] initWithTitle:@"File"];
    [fileMenu addItemWithTitle:@"Add to Library…" action:@selector(choose:) keyEquivalent:@"o"];
    [fileMenu addItemWithTitle:@"Close Window" action:@selector(performClose:) keyEquivalent:@"w"];
    fileItem.submenu = fileMenu;
    NSMenuItem *viewItem = [NSMenuItem new];
    [bar addItem:viewItem];
    NSMenu *viewMenu = [[NSMenu alloc] initWithTitle:@"View"];
    NSMenuItem *lib = [viewMenu addItemWithTitle:@"Library" action:@selector(showLibrary:) keyEquivalent:@"1"];
    NSMenuItem *act = [viewMenu addItemWithTitle:@"Activity" action:@selector(showActivity:) keyEquivalent:@"2"];
    lib.target = act.target = self;
    viewItem.submenu = viewMenu;
    NSApp.mainMenu = bar;
}

- (void)buildWindow
{
    self.window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 720, 500)
                                              styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                        NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
                                                backing:NSBackingStoreBuffered
                                                  defer:NO];
    self.window.title = @"AArchX";
    self.window.minSize = NSMakeSize(520, 380);
    self.window.releasedWhenClosed = NO;
    self.window.frameAutosaveName = @"Main";
    if (!self.window.frameAutosaveName.length || ![self.window setFrameUsingName:@"Main"])
        [self.window center];
    NSToolbar *toolbar = [[NSToolbar alloc] initWithIdentifier:@"main"];
    toolbar.delegate = self;
    toolbar.displayMode = NSToolbarDisplayModeIconOnly;
    if (@available(macOS 13.0, *))
        toolbar.centeredItemIdentifiers = [NSSet setWithObject:@"view"];
    self.window.toolbar = toolbar;
    if (@available(macOS 11.0, *))
        self.window.toolbarStyle = NSWindowToolbarStyleUnified;
    NSView *root = self.window.contentView;

    self.tabs = [NSTabView new];
    self.tabs.tabViewType = NSNoTabsNoBorder;
    self.tabs.translatesAutoresizingMaskIntoConstraints = NO;
    [root addSubview:self.tabs];

    NSTabViewItem *libTab = [[NSTabViewItem alloc] initWithIdentifier:@"library"];
    libTab.view = [self buildLibrary];
    [self.tabs addTabViewItem:libTab];
    NSTabViewItem *actTab = [[NSTabViewItem alloc] initWithIdentifier:@"activity"];
    actTab.view = [self buildActivity];
    [self.tabs addTabViewItem:actTab];

    NSBox *line = [NSBox new];
    line.boxType = NSBoxSeparator;
    line.translatesAutoresizingMaskIntoConstraints = NO;
    [root addSubview:line];
    NSView *bar = [self buildBottomBar];
    [root addSubview:bar];

    NSDictionary *v = @{ @"tabs" : self.tabs, @"line" : line, @"bar" : bar };
    for (NSString *f in @[ @"H:|[tabs]|", @"H:|[line]|", @"H:|-14-[bar]-14-|", @"V:|[tabs][line(1)]-8-[bar]-10-|" ])
        [root addConstraints:[NSLayoutConstraint constraintsWithVisualFormat:f options:0 metrics:nil views:v]];
    [self updateFooter];
}

- (NSView *)buildLibrary
{
    DropArea *area = [DropArea new];
    area.owner = self;

    NSCollectionViewFlowLayout *layout = [NSCollectionViewFlowLayout new];
    layout.itemSize = NSMakeSize(132, 136);
    layout.minimumInteritemSpacing = 6;
    layout.minimumLineSpacing = 10;
    layout.sectionInset = NSEdgeInsetsMake(18, 18, 18, 18);
    self.grid = [NSCollectionView new];
    self.grid.collectionViewLayout = layout;
    self.grid.dataSource = self;
    self.grid.delegate = self;
    self.grid.selectable = YES;
    self.grid.backgroundColors = @[ NSColor.clearColor ];
    [self.grid registerClass:[Tile class] forItemWithIdentifier:@"tile"];
    NSScrollView *scroll = [NSScrollView new];
    scroll.documentView = self.grid;
    scroll.hasVerticalScroller = YES;
    scroll.drawsBackground = NO;
    scroll.translatesAutoresizingMaskIntoConstraints = NO;
    [area addSubview:scroll];

    NSTextField *title = [NSTextField labelWithString:@"Drop an Intel app or a Windows program here"];
    title.font = [NSFont systemFontOfSize:15 weight:NSFontWeightMedium];
    title.textColor = [NSColor secondaryLabelColor];
    NSTextField *sub = [NSTextField labelWithString:@"It joins your library and runs under AArchX. Double-click it to run it again."];
    sub.font = [NSFont systemFontOfSize:12];
    sub.textColor = [NSColor tertiaryLabelColor];
    NSButton *choose = [NSButton buttonWithTitle:@"Choose…" target:self action:@selector(choose:)];
    NSStackView *empty = [NSStackView stackViewWithViews:@[ title, sub, choose ]];
    empty.orientation = NSUserInterfaceLayoutOrientationVertical;
    empty.spacing = 8;
    [empty setCustomSpacing:16 afterView:sub];
    empty.translatesAutoresizingMaskIntoConstraints = NO;
    [area addSubview:empty];
    self.emptyState = empty;

    NSDictionary *v = @{ @"scroll" : scroll };
    for (NSString *f in @[ @"H:|[scroll]|", @"V:|[scroll]|" ])
        [area addConstraints:[NSLayoutConstraint constraintsWithVisualFormat:f options:0 metrics:nil views:v]];
    [NSLayoutConstraint activateConstraints:@[
        [empty.centerXAnchor constraintEqualToAnchor:area.centerXAnchor],
        [empty.centerYAnchor constraintEqualToAnchor:area.centerYAnchor],
    ]];
    return area;
}

- (NSView *)buildActivity
{
    self.table = [NSTableView new];
    if (@available(macOS 11.0, *))
        self.table.style = NSTableViewStylePlain;
    NSArray *cols = @[ @[ @"name", @"Program", @220 ], @[ @"status", @"Status", @260 ], @[ @"started", @"Started", @90 ] ];
    for (NSArray *c in cols) {
        NSTableColumn *col = [[NSTableColumn alloc] initWithIdentifier:c[0]];
        col.title = c[1];
        col.width = [c[2] doubleValue];
        [self.table addTableColumn:col];
    }
    self.table.columnAutoresizingStyle = NSTableViewFirstColumnOnlyAutoresizingStyle;
    self.table.rowHeight = 24;
    self.table.dataSource = self;
    self.table.delegate = self;
    self.table.target = self;
    self.table.doubleAction = @selector(openLog:);
    self.table.usesAlternatingRowBackgroundColors = YES;
    NSMenu *menu = [NSMenu new];
    [menu addItemWithTitle:@"Show Log" action:@selector(openLog:) keyEquivalent:@""];
    [menu addItemWithTitle:@"Show in Finder" action:@selector(reveal:) keyEquivalent:@""];
    [menu addItemWithTitle:@"Run Again" action:@selector(runAgain:) keyEquivalent:@""];
    [menu addItem:[NSMenuItem separatorItem]];
    [menu addItemWithTitle:@"Stop" action:@selector(stop:) keyEquivalent:@""];
    for (NSMenuItem *item in menu.itemArray)
        item.target = self;
    self.table.menu = menu;
    NSScrollView *scroll = [NSScrollView new];
    scroll.documentView = self.table;
    scroll.hasVerticalScroller = YES;
    scroll.borderType = NSNoBorder;
    return scroll;
}

- (NSView *)buildBottomBar
{
    self.nativeBox = [NSButton checkboxWithTitle:@"Native mode" target:self action:@selector(nativeChanged:)];
    self.nativeBox.toolTip = @"Run Intel Mac programs against the Mac's own frameworks instead of Apple's Intel ones.";
    self.nativeBox.state = [[NSUserDefaults standardUserDefaults] boolForKey:@"Native"] ? NSControlStateValueOn
                                                                                       : NSControlStateValueOff;
    self.fexBox = [NSButton checkboxWithTitle:@"FEX" target:self action:@selector(fexChanged:)];
    self.fexBox.toolTip = @"Run Intel Mac programs' code on FEX-Emu's FEXCore instead of AArchX's own translator "
                          @"(experimental, macOS 14.4 or newer). 32-bit and Windows programs are not affected.";
    self.fexBox.state = [[NSUserDefaults standardUserDefaults] boolForKey:@"FEX"] ? NSControlStateValueOn
                                                                                 : NSControlStateValueOff;
    NSTextField *wineLabel = [NSTextField labelWithString:@"Windows programs:"];
    wineLabel.textColor = [NSColor secondaryLabelColor];
    self.winePopup = [NSPopUpButton new];
    self.winePopup.target = self;
    self.winePopup.action = @selector(wineChanged:);
    self.winePopup.controlSize = NSControlSizeSmall;
    self.winePopup.font = [NSFont systemFontOfSize:[NSFont smallSystemFontSize]];
    [self fillWines];
    self.crossoverButton = [NSButton buttonWithTitle:@"CrossOver Bottles…" target:self action:@selector(crossover:)];
    self.crossoverButton.controlSize = NSControlSizeSmall;
    self.crossoverButton.font = [NSFont systemFontOfSize:[NSFont smallSystemFontSize]];
    self.crossoverButton.toolTip = @"Choose which CrossOver bottles run under AArchX instead of Rosetta.";
    self.crossoverButton.hidden = find_crossover() == nil;
    NSView *gap = [NSView new];
    [gap setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
    NSStackView *row = [NSStackView stackViewWithViews:@[ self.nativeBox, self.fexBox, self.crossoverButton, gap,
                                                          wineLabel, self.winePopup ]];
    row.spacing = 8;
    self.footer = [NSTextField labelWithString:@""];
    self.footer.textColor = [NSColor tertiaryLabelColor];
    self.footer.font = [NSFont systemFontOfSize:11];
    self.footer.selectable = YES;
    self.footer.lineBreakMode = NSLineBreakByTruncatingMiddle;
    for (NSView *c in @[ self.nativeBox, self.fexBox, wineLabel ])
        ((NSControl *)c).font = [NSFont systemFontOfSize:[NSFont smallSystemFontSize]];
    self.nativeBox.controlSize = NSControlSizeSmall;
    self.fexBox.controlSize = NSControlSizeSmall;
    NSStackView *bar = [NSStackView stackViewWithViews:@[ row, self.footer ]];
    bar.orientation = NSUserInterfaceLayoutOrientationVertical;
    bar.alignment = NSLayoutAttributeLeading;
    bar.spacing = 4;
    bar.translatesAutoresizingMaskIntoConstraints = NO;
    [row.widthAnchor constraintEqualToAnchor:bar.widthAnchor].active = YES;
    return bar;
}

/* ---- toolbar ---- */

- (NSArray<NSToolbarItemIdentifier> *)toolbarDefaultItemIdentifiers:(NSToolbar *)toolbar
{
    return @[ @"view", NSToolbarFlexibleSpaceItemIdentifier, @"add" ];
}

- (NSArray<NSToolbarItemIdentifier> *)toolbarAllowedItemIdentifiers:(NSToolbar *)toolbar
{
    return [self toolbarDefaultItemIdentifiers:toolbar];
}

- (NSToolbarItem *)toolbar:(NSToolbar *)toolbar
        itemForItemIdentifier:(NSToolbarItemIdentifier)ident
    willBeInsertedIntoToolbar:(BOOL)flag
{
    NSToolbarItem *item = [[NSToolbarItem alloc] initWithItemIdentifier:ident];
    if ([ident isEqualToString:@"view"]) {
        self.viewSwitch = [NSSegmentedControl segmentedControlWithLabels:@[ @"Library", @"Activity" ]
                                                            trackingMode:NSSegmentSwitchTrackingSelectOne
                                                                  target:self
                                                                  action:@selector(switchView:)];
        self.viewSwitch.selectedSegment = 0;
        item.view = self.viewSwitch;
        item.label = @"View";
    } else {
        NSButton *add = [NSButton buttonWithImage:[NSImage imageWithSystemSymbolName:@"plus"
                                                            accessibilityDescription:@"Add to Library"]
                                           target:self
                                           action:@selector(choose:)];
        add.bezelStyle = NSBezelStyleTexturedRounded;
        add.toolTip = @"Add to Library";
        item.view = add;
        item.label = @"Add";
    }
    return item;
}

- (void)switchView:(id)sender
{
    [self.tabs selectTabViewItemAtIndex:self.viewSwitch.selectedSegment];
}

- (void)showLibrary:(id)sender
{
    self.viewSwitch.selectedSegment = 0;
    [self switchView:nil];
}

- (void)showActivity:(id)sender
{
    self.viewSwitch.selectedSegment = 1;
    [self switchView:nil];
}

/* ---- library ---- */

- (void)loadLibrary
{
    for (NSString *p in [[NSUserDefaults standardUserDefaults] stringArrayForKey:@"Library"])
        [self itemForPath:p create:YES];
    [self reloadLibrary];
}

- (void)saveLibrary
{
    NSMutableArray *paths = [NSMutableArray array];
    for (Item *i in self.items)
        [paths addObject:i.path];
    [[NSUserDefaults standardUserDefaults] setObject:paths forKey:@"Library"];
}

- (void)reloadLibrary
{
    [self.items sortUsingComparator:^NSComparisonResult(Item *a, Item *b) {
        return [a.name localizedStandardCompare:b.name];
    }];
    [self.grid reloadData];
    self.emptyState.hidden = self.items.count > 0;
    DropArea *area = (DropArea *)self.grid.enclosingScrollView.superview;
    area.empty = self.items.count == 0;
    [area setNeedsDisplay:YES];
}

/* The library's entry for a path; with create, one is made for a program that
 * exists and AArchX can run.  Programs that went missing are dropped. */
- (Item *)itemForPath:(NSString *)path create:(BOOL)create
{
    for (Item *i in self.items)
        if ([i.path isEqualToString:path])
            return i;
    if (!create || ![[NSFileManager defaultManager] fileExistsAtPath:path])
        return nil;
    NSString *why = nil;
    int kind = program_kind(path, &why);
    if (kind < 0)
        return nil;
    Item *i = [Item new];
    i.path = path;
    i.name = [[NSFileManager defaultManager] displayNameAtPath:path];
    if ([i.name.pathExtension.lowercaseString isEqualToString:@"exe"])
        i.name = i.name.stringByDeletingPathExtension;
    i.kind = kind;
    i.icon = [[NSWorkspace sharedWorkspace] iconForFile:path];
    [self.items addObject:i];
    return i;
}

- (void)addPaths:(NSArray<NSString *> *)paths run:(BOOL)run
{
    for (NSString *p in paths) {
        NSString *why = nil;
        if (program_kind(p, &why) < 0) {
            [self tell:[NSString stringWithFormat:@"%@ cannot run under AArchX",
                                                  [[NSFileManager defaultManager] displayNameAtPath:p]]
                detail:why];
            continue;
        }
        Item *i = [self itemForPath:p create:YES];
        if (run && i)
            [self runItem:i native:NO];
    }
    [self saveLibrary];
    [self reloadLibrary];
}

- (NSMenu *)menuForItem:(Item *)item
{
    NSMenu *m = [NSMenu new];
    NSMenuItem *(^add)(NSString *, SEL) = ^(NSString *title, SEL sel) {
        NSMenuItem *mi = [m addItemWithTitle:title action:sel keyEquivalent:@""];
        mi.target = self;
        mi.representedObject = item;
        return mi;
    };
    add(@"Run", @selector(itemRun:));
    if (item.kind == KIND_INTEL) {
        add(@"Run in Native Mode", @selector(itemRunNative:));
        add(@"Run with FEX", @selector(itemRunFex:));
    }
    if (item.run.task.running)
        add(@"Stop", @selector(itemStop:));
    [m addItem:[NSMenuItem separatorItem]];
    NSMenuItem *log = add(@"Show Last Log", @selector(itemLog:));
    log.enabled = item.run != nil;
    add(@"Show in Finder", @selector(itemReveal:));
    [m addItem:[NSMenuItem separatorItem]];
    add(@"Remove from Library", @selector(itemRemove:));
    m.autoenablesItems = NO;
    return m;
}

- (void)itemRun:(NSMenuItem *)mi
{
    [self runItem:mi.representedObject native:NO];
}

- (void)itemRunNative:(NSMenuItem *)mi
{
    [self runItem:mi.representedObject native:YES];
}

- (void)itemRunFex:(NSMenuItem *)mi
{
    [self runItem:mi.representedObject native:NO fex:YES];
}

- (void)itemStop:(NSMenuItem *)mi
{
    [self stopRun:((Item *)mi.representedObject).run];
}

- (void)itemLog:(NSMenuItem *)mi
{
    [self openLogOf:((Item *)mi.representedObject).run];
}

- (void)itemReveal:(NSMenuItem *)mi
{
    [[NSWorkspace sharedWorkspace]
        activateFileViewerSelectingURLs:@[ [NSURL fileURLWithPath:((Item *)mi.representedObject).path] ]];
}

- (void)itemRemove:(NSMenuItem *)mi
{
    [self.items removeObject:mi.representedObject];
    [self saveLibrary];
    [self reloadLibrary];
}

- (NSInteger)collectionView:(NSCollectionView *)cv numberOfItemsInSection:(NSInteger)section
{
    return (NSInteger)self.items.count;
}

- (NSCollectionViewItem *)collectionView:(NSCollectionView *)cv itemForRepresentedObjectAtIndexPath:(NSIndexPath *)ip
{
    Tile *t = [cv makeItemWithIdentifier:@"tile" forIndexPath:ip];
    t.owner = self;
    [t show:self.items[(NSUInteger)ip.item]];
    return t;
}

/* ---- settings in the bottom bar ---- */

- (void)updateFooter
{
    NSString *ocerz = find_ocerz();
    if (!ocerz) {
        self.footer.stringValue = @"ocerz was not found. Install it with: curl -fsSL https://mont127.github.io/AArchX/install.sh | sh";
        self.footer.textColor = [NSColor systemOrangeColor];
        return;
    }
    NSString *s = [NSString stringWithFormat:@"%@ · %@", ocerz_version(ocerz), ocerz.stringByAbbreviatingWithTildeInPath];
    if (!rosetta_cache_present())
        s = [s stringByAppendingString:@" · Rosetta is not installed, so Intel Mac programs run in native mode"];
    self.footer.stringValue = s;
}

- (void)fillWines
{
    self.wines = find_wines();
    [self.winePopup removeAllItems];
    if (!self.wines.count) {
        [self.winePopup addItemWithTitle:@"no Wine found"];
        self.winePopup.enabled = NO;
        return;
    }
    self.winePopup.enabled = YES;
    NSString *chosen = [[NSUserDefaults standardUserDefaults] stringForKey:@"Wine"];
    for (WineBuild *b in self.wines) {
        [self.winePopup addItemWithTitle:b.name];
        self.winePopup.lastItem.toolTip = b.wine;
        if ([b.wine isEqualToString:chosen])
            [self.winePopup selectItem:self.winePopup.lastItem];
    }
}

- (void)wineChanged:(id)sender
{
    NSInteger i = self.winePopup.indexOfSelectedItem;
    if (i >= 0 && i < (NSInteger)self.wines.count)
        [[NSUserDefaults standardUserDefaults] setObject:self.wines[i].wine forKey:@"Wine"];
}

- (WineBuild *)chosenWine
{
    NSInteger i = self.winePopup.indexOfSelectedItem;
    return i >= 0 && i < (NSInteger)self.wines.count ? self.wines[i] : nil;
}

/* A sheet with a box per CrossOver bottle: ticked means the bottle runs under
 * AArchX the next time it starts. */
- (void)crossover:(id)sender
{
    NSString *ocerz = find_ocerz();
    if (!ocerz) {
        [self tell:@"ocerz was not found" detail:@"Install AArchX first, then switch bottles to it."];
        return;
    }
    if (path_is_passing(ocerz)) {
        [self tell:@"Move AArchX to Applications first"
            detail:@"This copy is running from a disk image or a temporary place. A bottle switched to it would go "
                   @"back to Rosetta as soon as the copy is gone."];
        return;
    }
    NSString *dir = crossover_bottles();
    NSMutableArray *bottles = [NSMutableArray array];
    for (NSString *b in [[[NSFileManager defaultManager] contentsOfDirectoryAtPath:dir error:nil]
             sortedArrayUsingSelector:@selector(localizedStandardCompare:)])
        if ([[NSFileManager defaultManager] fileExistsAtPath:[[dir stringByAppendingPathComponent:b]
                                                                 stringByAppendingPathComponent:@"cxbottle.conf"]])
            [bottles addObject:b];
    if (!bottles.count) {
        [self tell:@"CrossOver has no bottles yet" detail:@"Create a bottle in CrossOver, then come back here."];
        return;
    }
    write_crossover_shims(ocerz);

    NSWindow *sheet = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 420, 300)
                                                  styleMask:NSWindowStyleMaskTitled
                                                    backing:NSBackingStoreBuffered
                                                      defer:NO];
    NSTextField *title = [NSTextField labelWithString:@"CrossOver Bottles"];
    title.font = [NSFont boldSystemFontOfSize:13];
    NSTextField *intro = [NSTextField wrappingLabelWithString:
        @"Ticked bottles run their Windows programs under AArchX instead of Rosetta, started from CrossOver or "
        @"from their launchers in ~/Applications/CrossOver as usual. Native runs the bottle's Wine against the "
        @"Mac's own libraries instead of the Intel ones that come with Rosetta; fewer programs run that way. "
        @"A change takes effect the next time the bottle starts, so quit its programs first. Unticking puts "
        @"every file back as CrossOver wrote it."];
    NSStackView *boxes = [NSStackView new];
    boxes.orientation = NSUserInterfaceLayoutOrientationVertical;
    boxes.alignment = NSLayoutAttributeLeading;
    for (NSString *b in bottles) {
        NSButton *box = [NSButton checkboxWithTitle:b target:self action:@selector(bottleToggled:)];
        box.identifier = [[dir stringByAppendingPathComponent:b] stringByAppendingPathComponent:@"cxbottle.conf"];
        box.state = bottle_uses_aarchx(box.identifier) ? NSControlStateValueOn : NSControlStateValueOff;
        if (box.state == NSControlStateValueOn)
            set_launchers_aarchx(b, YES);
        NSButton *native = [NSButton checkboxWithTitle:@"Native" target:self action:@selector(bottleNativeToggled:)];
        native.identifier = box.identifier;
        native.controlSize = NSControlSizeSmall;
        native.font = [NSFont systemFontOfSize:[NSFont smallSystemFontSize]];
        native.toolTip = @"Run this bottle's Wine in native mode: against the Mac's own libraries, with no need of Rosetta's.";
        native.enabled = box.state == NSControlStateValueOn;
        native.state = bottle_is_native(box.identifier) ? NSControlStateValueOn : NSControlStateValueOff;
        NSStackView *row = [NSStackView stackViewWithViews:@[ box, native ]];
        row.orientation = NSUserInterfaceLayoutOrientationHorizontal;
        row.spacing = 14;
        [boxes addArrangedSubview:row];
    }
    NSScrollView *scroll = [NSScrollView new];
    FlippedView *list = [FlippedView new];
    list.translatesAutoresizingMaskIntoConstraints = NO;
    boxes.translatesAutoresizingMaskIntoConstraints = NO;
    [list addSubview:boxes];
    scroll.documentView = list;
    scroll.hasVerticalScroller = YES;
    scroll.drawsBackground = NO;
    NSButton *done = [NSButton buttonWithTitle:@"Done" target:self action:@selector(endSheet:)];
    done.keyEquivalent = @"\r";
    NSView *root = sheet.contentView;
    for (NSView *v in @[ title, intro, scroll, done ]) {
        v.translatesAutoresizingMaskIntoConstraints = NO;
        [root addSubview:v];
    }
    NSDictionary *views = @{ @"title" : title, @"intro" : intro, @"scroll" : scroll, @"done" : done };
    for (NSString *f in @[ @"H:|-20-[title]-20-|", @"H:|-20-[intro]-20-|", @"H:|-20-[scroll]-20-|", @"H:[done]-20-|",
                           @"V:|-20-[title]-8-[intro]-14-[scroll(>=120)]-14-[done]-20-|" ])
        [root addConstraints:[NSLayoutConstraint constraintsWithVisualFormat:f options:0 metrics:nil views:views]];
    [NSLayoutConstraint activateConstraints:@[
        [list.topAnchor constraintEqualToAnchor:scroll.contentView.topAnchor],
        [list.leadingAnchor constraintEqualToAnchor:scroll.contentView.leadingAnchor],
        [list.widthAnchor constraintEqualToAnchor:scroll.contentView.widthAnchor],
        [boxes.topAnchor constraintEqualToAnchor:list.topAnchor],
        [boxes.leadingAnchor constraintEqualToAnchor:list.leadingAnchor],
        [boxes.bottomAnchor constraintEqualToAnchor:list.bottomAnchor],
    ]];
    [self.window beginSheet:sheet completionHandler:nil];
}

/* The Native box beside a bottle's own: the other button of its row. */
- (NSButton *)nativeBoxFor:(NSButton *)box
{
    for (NSView *v in box.superview.subviews)
        if (v != box && [v isKindOfClass:[NSButton class]])
            return (NSButton *)v;
    return nil;
}

- (void)bottleNativeToggled:(NSButton *)native
{
    if (!set_bottle_aarchx(native.identifier, YES, native.state == NSControlStateValueOn)) {
        native.state = native.state == NSControlStateValueOn ? NSControlStateValueOff : NSControlStateValueOn;
        NSAlert *a = [NSAlert new];
        a.messageText = @"The bottle was not changed";
        a.informativeText = @"Its cxbottle.conf could not be written.";
        [a beginSheetModalForWindow:native.window completionHandler:nil];
    }
}

- (void)bottleToggled:(NSButton *)box
{
    BOOL on = box.state == NSControlStateValueOn;
    NSButton *native = [self nativeBoxFor:box];
    NSString *why = nil;
    if (!set_bottle_aarchx(box.identifier, on, on && native.state == NSControlStateValueOn)) {
        box.state = on ? NSControlStateValueOff : NSControlStateValueOn;
        why = @"Its cxbottle.conf already sets [Wine] BinPath to something else, or could not be written.";
    } else if (!set_launchers_aarchx(box.title, on)) {
        why = on ? @"The bottle runs under AArchX, but some of its launchers in ~/Applications/CrossOver could not be "
                   @"changed, so they still start it under Rosetta."
                 : @"Some of its launchers in ~/Applications/CrossOver could not be put back.";
    }
    native.enabled = box.state == NSControlStateValueOn;
    if (why) {
        NSAlert *a = [NSAlert new];
        a.messageText = [NSString stringWithFormat:@"%@ was not fully changed", box.title];
        a.informativeText = why;
        [a beginSheetModalForWindow:box.window completionHandler:nil];
    }
}

- (void)endSheet:(NSButton *)sender
{
    [self.window endSheet:sender.window];
}

- (void)nativeChanged:(id)sender
{
    [[NSUserDefaults standardUserDefaults] setBool:self.nativeBox.state == NSControlStateValueOn forKey:@"Native"];
}

- (void)fexChanged:(id)sender
{
    [[NSUserDefaults standardUserDefaults] setBool:self.fexBox.state == NSControlStateValueOn forKey:@"FEX"];
}

- (void)choose:(id)sender
{
    NSOpenPanel *p = [NSOpenPanel openPanel];
    p.canChooseFiles = YES;
    p.canChooseDirectories = NO;
    p.allowsMultipleSelection = YES;
    p.treatsFilePackagesAsDirectories = NO;
    p.directoryURL = [NSURL fileURLWithPath:@"/Applications"];
    p.message = @"Add Intel apps and programs, or Windows programs, to the library";
    p.prompt = @"Add";
    [p beginSheetModalForWindow:self.window
              completionHandler:^(NSModalResponse r) {
                  if (r != NSModalResponseOK)
                      return;
                  NSMutableArray *paths = [NSMutableArray array];
                  for (NSURL *u in p.URLs)
                      [paths addObject:u.path];
                  [self addPaths:paths run:NO];
              }];
}

- (void)tell:(NSString *)title detail:(NSString *)detail
{
    NSAlert *a = [NSAlert new];
    a.messageText = title;
    a.informativeText = detail;
    [a beginSheetModalForWindow:self.window completionHandler:nil];
}

/* ---- running ---- */

- (void)runItem:(Item *)item native:(BOOL)forceNative
{
    [self runItem:item native:forceNative fex:NO];
}

- (void)runItem:(Item *)item native:(BOOL)forceNative fex:(BOOL)forceFex
{
    Run *r = [self runPath:item.path native:forceNative fex:forceFex];
    if (r)
        item.run = r;
    [self.grid reloadData];
}

- (Run *)runPath:(NSString *)path native:(BOOL)forceNative
{
    return [self runPath:path native:forceNative fex:NO];
}

- (Run *)runPath:(NSString *)path native:(BOOL)forceNative fex:(BOOL)forceFex
{
    NSString *name = [[NSFileManager defaultManager] displayNameAtPath:path];
    NSString *ocerz = find_ocerz();
    if (!ocerz) {
        [self tell:@"ocerz was not found"
            detail:@"Install AArchX in Terminal with\ncurl -fsSL https://mont127.github.io/AArchX/install.sh | sh\n"
                   @"and run the program again."];
        return nil;
    }
    NSString *why = nil;
    int kind = program_kind(path, &why);
    if (kind < 0) {
        [self tell:[NSString stringWithFormat:@"%@ cannot run under AArchX", name] detail:why];
        return nil;
    }
    if (kind == KIND_WINDOWS)
        return [self runWindows:path name:name ocerz:ocerz];

    BOOL native = forceNative || self.nativeBox.state == NSControlStateValueOn;
    NSString *reason = nil;
    if (kind == KIND_I386) {
        native = YES;
        reason = @"32-bit";
    } else if (!native && !rosetta_cache_present()) {
        native = YES;
        reason = @"no Rosetta";
    }
    BOOL fex = kind == KIND_INTEL && (forceFex || self.fexBox.state == NSControlStateValueOn);
    NSMutableArray *args = [NSMutableArray array];
    if (native)
        [args addObject:@"-native"];
    if (fex)
        [args addObject:@"-fex"];
    [args addObjectsFromArray:@[ @"--", path ]];
    NSString *mode = reason ? [NSString stringWithFormat:@"native, %@", reason] : native ? @"native" : nil;
    if (fex)
        mode = mode ? [mode stringByAppendingString:@", FEX"] : @"FEX";
    Run *run = [self launch:path name:name ocerz:ocerz args:args env:nil cwd:NSHomeDirectory() mode:mode wine:nil];
    /* Native mode refuses a program it cannot bind before any of it has run, and cache mode can run it then. */
    if (run && native && kind == KIND_INTEL && rosetta_cache_present())
        run.fallbackArgs = fex ? @[ @"-fex", @"--", path ] : @[ @"--", path ];
    return run;
}

/* Wine runs in cache mode, in the program's own folder, with the chosen build. */
- (Run *)runWindows:(NSString *)path name:(NSString *)name ocerz:(NSString *)ocerz
{
    WineBuild *w = [self chosenWine];
    if (!w) {
        [self tell:@"No Wine was found"
            detail:@"Windows programs run through Wine. Install Wine Stable or Wine Staging from winehq.org, or "
                   @"MacNdCheese, which also runs Windows games under AArchX, and run the program again."];
        return nil;
    }
    if (!rosetta_cache_present()) {
        [self tell:@"Windows programs need Rosetta installed"
            detail:@"Wine runs in cache mode, which reads Apple's x86-64 shared cache from Rosetta's package. "
                   @"Install it in Terminal with\nsoftwareupdate --install-rosetta --agree-to-license"];
        return nil;
    }
    NSString *prefix = wine_prefix();
    [[NSFileManager defaultManager] createDirectoryAtPath:prefix.stringByDeletingLastPathComponent
                              withIntermediateDirectories:YES
                                               attributes:nil
                                                    error:nil];
    NSArray *args = [path.pathExtension.lowercaseString isEqualToString:@"msi"]
                        ? @[ @"--", w.wine, @"msiexec", @"/i", path ]
                        : @[ @"--", w.wine, path ];
    return [self launch:path
                   name:name
                  ocerz:ocerz
                   args:args
                    env:@{ @"WINEPREFIX" : prefix }
                    cwd:path.stringByDeletingLastPathComponent
                   mode:w.name
                   wine:w.wine];
}

- (Run *)launch:(NSString *)path
           name:(NSString *)name
          ocerz:(NSString *)ocerz
           args:(NSArray *)args
            env:(NSDictionary *)env
            cwd:(NSString *)cwd
           mode:(NSString *)mode
           wine:(NSString *)wine
{
    NSString *logs = [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Logs/AArchX"];
    [[NSFileManager defaultManager] createDirectoryAtPath:logs withIntermediateDirectories:YES attributes:nil error:nil];
    NSDateFormatter *df = [NSDateFormatter new];
    df.dateFormat = @"yyyy-MM-dd HH.mm.ss";
    NSString *safe = [name stringByReplacingOccurrencesOfString:@"/" withString:@"-"];
    NSString *log = [logs stringByAppendingPathComponent:
                              [NSString stringWithFormat:@"%@ %@.log", safe, [df stringFromDate:[NSDate date]]]];
    [[NSFileManager defaultManager] createFileAtPath:log contents:nil attributes:nil];
    NSFileHandle *out = [NSFileHandle fileHandleForWritingAtPath:log];

    NSMutableString *head = [NSMutableString string];
    for (NSString *k in env)
        [head appendFormat:@"%@=%@ ", k, env[k]];
    [head appendFormat:@"%@ %@\n\n", ocerz, [args componentsJoinedByString:@" "]];
    [out writeData:[head dataUsingEncoding:NSUTF8StringEncoding]];

    Run *run = [Run new];
    run.name = name;
    run.path = path;
    run.log = log;
    run.mode = mode;
    run.wine = wine;
    run.winePrefix = env[@"WINEPREFIX"];
    run.started = [NSDate date];
    NSTask *t = [NSTask new];
    t.executableURL = [NSURL fileURLWithPath:ocerz];
    t.arguments = args;
    if (env.count) {
        NSMutableDictionary *all = [[NSProcessInfo processInfo].environment mutableCopy];
        [all addEntriesFromDictionary:env];
        t.environment = all;
    }
    t.currentDirectoryURL = [NSURL fileURLWithPath:cwd];
    t.standardOutput = out;
    t.standardError = out;
    t.standardInput = [NSFileHandle fileHandleWithNullDevice];
    __weak AppDelegate *weakSelf = self;
    t.terminationHandler = ^(NSTask *done) {
        dispatch_async(dispatch_get_main_queue(), ^{
            NSString *how;
            BOOL exited = done.terminationReason != NSTaskTerminationReasonUncaughtSignal;
            BOOL was_native = [args containsObject:@"-native"];
            BOOL refused = exited && was_native && done.terminationStatus == 71 &&
                           log_ends_with(run.log, @"unresolved imports, which no virtual library exports");
            BOOL stopped = exited && was_native && done.terminationStatus == 72 && log_ends_with(run.log, @" not implemented");
            if (!exited)
                how = [NSString stringWithFormat:@"Stopped by signal %d", done.terminationStatus];
            else if (done.terminationStatus == 0)
                how = @"Exited";
            else if (refused)
                how = @"Native mode cannot run it yet";
            else if (stopped)
                how = @"Stopped at a call native mode cannot make yet";
            else
                how = [NSString stringWithFormat:@"Exited with code %d", done.terminationStatus];
            run.status = refused || stopped ? how : run.mode ? [NSString stringWithFormat:@"%@ (%@)", how, run.mode] : how;
            run.task = nil;
            AppDelegate *me = weakSelf;
            if (refused && run.fallbackArgs && me) {
                /* Nothing of the program ran: it starts again in cache mode, and its tile follows the new run. */
                run.status = [how stringByAppendingString:@"; started it in cache mode"];
                Run *again = [me launch:path name:name ocerz:ocerz args:run.fallbackArgs env:env cwd:cwd
                                   mode:@"cache mode, after native mode could not" wine:wine];
                for (Item *i in me.items)
                    if (i.run == run && again)
                        i.run = again;
            } else if (stopped && run.fallbackArgs) {
                run.status = [how stringByAppendingString:@"; untick Native to run it in cache mode"];
            }
            [weakSelf.table reloadData];
            [weakSelf.grid reloadData];
        });
    };
    NSError *err = nil;
    if (![t launchAndReturnError:&err]) {
        run.status = [NSString stringWithFormat:@"Could not start: %@", err.localizedDescription];
    } else {
        run.task = t;
        run.status = run.mode ? [NSString stringWithFormat:@"Running (%@)", run.mode] : @"Running";
    }
    [out closeFile];
    [self.runs insertObject:run atIndex:0];
    [self.table reloadData];
    [[NSDocumentController sharedDocumentController] noteNewRecentDocumentURL:[NSURL fileURLWithPath:path]];
    return run;
}

/* SIGTERM first, as quitting would, and the prefix's wineserver for a Windows
 * program, which ends every Wine process in that prefix; SIGKILL if ocerz is
 * still there 5 s later. */
- (void)stopRun:(Run *)r
{
    NSTask *t = r.task;
    if (!t.running)
        return;
    [t terminate];
    if (r.wine && r.winePrefix) {
        NSString *ocerz = find_ocerz();
        NSString *server = [r.wine.stringByDeletingLastPathComponent stringByAppendingPathComponent:@"wineserver"];
        if (ocerz && [[NSFileManager defaultManager] isExecutableFileAtPath:server]) {
            NSTask *k = [NSTask new];
            k.executableURL = [NSURL fileURLWithPath:ocerz];
            k.arguments = @[ @"--", server, @"-k" ];
            NSMutableDictionary *all = [[NSProcessInfo processInfo].environment mutableCopy];
            all[@"WINEPREFIX"] = r.winePrefix;
            k.environment = all;
            k.standardOutput = k.standardError = [NSFileHandle fileHandleWithNullDevice];
            [k launchAndReturnError:nil];
        }
    }
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        if (t.running)
            kill(t.processIdentifier, SIGKILL);
    });
}

- (void)openLogOf:(Run *)r
{
    if (!r)
        return;
    NSURL *log = [NSURL fileURLWithPath:r.log];
    NSURL *console = [[NSWorkspace sharedWorkspace] URLForApplicationWithBundleIdentifier:@"com.apple.Console"];
    if (console)
        [[NSWorkspace sharedWorkspace] openURLs:@[ log ]
                           withApplicationAtURL:console
                                  configuration:[NSWorkspaceOpenConfiguration configuration]
                              completionHandler:nil];
    else
        [[NSWorkspace sharedWorkspace] openURL:log];
}

/* ---- activity ---- */

- (Run *)clickedRun
{
    NSInteger row = self.table.clickedRow;
    if (row < 0 || row >= (NSInteger)self.runs.count)
        return nil;
    return self.runs[(NSUInteger)row];
}

- (BOOL)validateMenuItem:(NSMenuItem *)item
{
    SEL a = item.action;
    if (a == @selector(choose:) || a == @selector(performClose:) || a == @selector(showLibrary:) ||
        a == @selector(showActivity:))
        return YES;
    NSUserDefaults *settings = [NSUserDefaults standardUserDefaults];
    if (a == @selector(checkForUpdates:))
        return !self.updateBusy;
    if (a == @selector(toggleUpdateCheck:)) {
        item.state = [settings boolForKey:@"UpdateCheckOff"] ? NSControlStateValueOff : NSControlStateValueOn;
        return YES;
    }
    if (a == @selector(toggleUpdateAutomatically:)) {
        item.state = [settings boolForKey:@"UpdateAutomatically"] ? NSControlStateValueOn : NSControlStateValueOff;
        return YES;
    }
    Run *r = [self clickedRun];
    if (!r)
        return NO;
    if (a == @selector(stop:))
        return r.task.running;
    return YES;
}

- (void)openLog:(id)sender
{
    [self openLogOf:[self clickedRun]];
}

- (void)reveal:(id)sender
{
    Run *r = [self clickedRun];
    if (r)
        [[NSWorkspace sharedWorkspace] activateFileViewerSelectingURLs:@[ [NSURL fileURLWithPath:r.path] ]];
}

- (void)runAgain:(id)sender
{
    Run *r = [self clickedRun];
    if (!r)
        return;
    Item *i = [self itemForPath:r.path create:NO];
    if (i)
        [self runItem:i native:NO];
    else
        [self runPath:r.path native:NO];
}

- (void)stop:(id)sender
{
    [self stopRun:[self clickedRun]];
}

- (NSInteger)numberOfRowsInTableView:(NSTableView *)tv
{
    return (NSInteger)self.runs.count;
}

- (NSView *)tableView:(NSTableView *)tv viewForTableColumn:(NSTableColumn *)col row:(NSInteger)row
{
    NSTableCellView *cell = [tv makeViewWithIdentifier:col.identifier owner:self];
    if (!cell) {
        cell = [NSTableCellView new];
        cell.identifier = col.identifier;
        NSTextField *label = [NSTextField labelWithString:@""];
        label.lineBreakMode = NSLineBreakByTruncatingTail;
        label.translatesAutoresizingMaskIntoConstraints = NO;
        [cell addSubview:label];
        cell.textField = label;
        [NSLayoutConstraint activateConstraints:@[
            [label.leadingAnchor constraintEqualToAnchor:cell.leadingAnchor constant:4],
            [label.trailingAnchor constraintEqualToAnchor:cell.trailingAnchor constant:-4],
            [label.centerYAnchor constraintEqualToAnchor:cell.centerYAnchor],
        ]];
    }
    Run *r = self.runs[(NSUInteger)row];
    NSString *ident = col.identifier;
    if ([ident isEqualToString:@"name"]) {
        cell.textField.stringValue = r.name;
        cell.toolTip = r.path;
    } else if ([ident isEqualToString:@"status"]) {
        cell.textField.stringValue = r.status;
        cell.toolTip = r.log;
    } else {
        cell.textField.stringValue = [NSDateFormatter localizedStringFromDate:r.started
                                                                    dateStyle:NSDateFormatterNoStyle
                                                                    timeStyle:NSDateFormatterShortStyle];
        cell.toolTip = nil;
    }
    cell.textField.textColor = [ident isEqualToString:@"started"] ? [NSColor secondaryLabelColor] : [NSColor labelColor];
    return cell;
}

@end

#ifdef AARCHX_APP_TEST
/* tests/run_app_tests.sh builds the file with this defined and drives the CrossOver functions without the
 * window: what they write is shell scripts, and the test runs those against a CrossOver and a home of its
 * own (the CrossOverPath and OcerzPath settings as arguments, CFFIXED_USER_HOME). */
int main(int argc, const char **argv)
{
    @autoreleasepool {
        NSString *verb = argc > 1 ? @(argv[1]) : @"";
        NSString *what = argc > 2 ? @(argv[2]) : @"";
        BOOL on = argc > 3 && strcmp(argv[3], "on") == 0;
        BOOL native = argc > 4 && strcmp(argv[4], "native") == 0;
        if ([verb isEqualToString:@"shims"])
            return write_crossover_shims(what) ? 0 : 1;
        if ([verb isEqualToString:@"bottle"])
            return set_bottle_aarchx(what, on, native) ? 0 : 1;
        if ([verb isEqualToString:@"uses"])
            return bottle_uses_aarchx(what) ? 0 : 1;
        if ([verb isEqualToString:@"native"])
            return bottle_is_native(what) ? 0 : 1;
        if ([verb isEqualToString:@"log"])
            return log_ends_with(what, argc > 3 ? @(argv[3]) : @"") ? 0 : 1;
        if ([verb isEqualToString:@"launchers"])
            return set_launchers_aarchx(what, on) ? 0 : 1;
        if ([verb isEqualToString:@"passing"])
            return path_is_passing(what) ? 0 : 1;
        if ([verb isEqualToString:@"refresh"]) {
            refresh_crossover();
            return 0;
        }
        /* the updater, against a release served from a folder: what each prints is what the test compares */
        NSString *third = argc > 3 ? @(argv[3]) : @"", *fourth = argc > 4 ? @(argv[4]) : @"";
        NSString *why = @"";
        if ([verb isEqualToString:@"vercmp"]) {
            printf("%d\n", version_compare(what, third));
            return 0;
        }
        if ([verb isEqualToString:@"kind"]) {
            printf("%s\n", (const char *[]){ "bundled", "home", "homebrew", "other" }[install_kind(what, third, fourth)]);
            return 0;
        }
        if ([verb isEqualToString:@"refuses"]) {
            if (update_fetch(what, NO, &why))
                return 1;
            printf("%s\n", [why hasPrefix:@"the release names an address that is not one of AArchX's downloads"] ? "refused unasked" : why.UTF8String);
            return 0;
        }
        if ([verb isEqualToString:@"feed"]) {
            Release *release = release_from_feed([NSData dataWithContentsOfFile:what]);
            if (!release)
                return 1;
            printf("%s %s\n", release.version.UTF8String,
                   release.files[@"AArchX.zip"] && release.files[@"AArchX.zip.sha256"] && release.files[@"aarchx-macos-arm64.tar.gz"] &&
                   release.files[@"aarchx-macos-arm64.tar.gz.sha256"] ? "with both files and their checksums" : "INCOMPLETE");
            return 0;
        }
        if ([verb isEqualToString:@"update-app"] || [verb isEqualToString:@"update-home"]) {
            Release *release = release_from_feed([NSData dataWithContentsOfFile:what]);
            if (!release) {
                printf("the feed does not describe a release\n");
                return 1;
            }
            BOOL whole = [verb isEqualToString:@"update-app"];
            NSData *file = release_file(release, whole ? @"AArchX.zip" : @"aarchx-macos-arm64.tar.gz", YES, &why);
            BOOL ok = file && (whole ? install_bundled_update(file, release.version, third, &why)
                                     : install_home_update(file, release.version, third, fourth, &why));
            printf("%s\n", ok ? [@"installed " stringByAppendingString:release.version].UTF8String : why.UTF8String);
            return ok ? 0 : 1;
        }
        return 2;
    }
}
#else
int main(int argc, const char **argv)
{
    @autoreleasepool {
        NSApplication *app = [NSApplication sharedApplication];
        AppDelegate *d = [AppDelegate new];
        app.delegate = d;
        [app setActivationPolicy:NSApplicationActivationPolicyRegular];
        [app run];
    }
    return 0;
}
#endif
