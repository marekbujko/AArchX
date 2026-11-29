/*
 * libRosetta has no header and no .tbd in the SDK.  These are the three of its
 * exports a program was seen to ask for by name, declared from what each
 * answers when called, under Rosetta and in an arm64 process:
 *
 *   rosetta_get_runtime_version            0x16f0200000000 in the first result
 *                                          register and 0 in the second, on both
 *                                          architectures, on macOS 27.0.1
 *   rosetta_is_current_process_translated  1 under Rosetta, 0 in an arm64 process
 *   rosetta_is_process_translated          1 for a translated process's own pid,
 *                                          0 for an arm64 process, pid 1 and a pid
 *                                          nobody has
 *
 * The version is declared as two words so that both result registers cross:
 * right if it is a sixteen-byte structure, and harmless if it is one integer.
 */
#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

struct ocerz_rosetta_version {
    uint64_t first;
    uint64_t second;
};

struct ocerz_rosetta_version rosetta_get_runtime_version(void);
bool rosetta_is_current_process_translated(void);
bool rosetta_is_process_translated(pid_t pid);
