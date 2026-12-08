/* The HLE runtime: one C file per PS4 module family, each implementing exactly
 * the exports Peggle 2 imports (see docs/MODULES.md). Nothing here emulates a
 * CPU or a kernel: the game's own code calls these as ordinary C functions. */
#ifndef P2_RUNTIME_H
#define P2_RUNTIME_H

#include <stddef.h>
#include <stdint.h>

#define P2_PATH_MAX 1024

typedef struct {
    char game_dir[P2_PATH_MAX]; /* host folder holding eboot.bin and game_data/ */
} p2_runtime;

/* Fills the runtime from the game folder. Returns 0 on success. */
int p2_runtime_init(p2_runtime *rt, const char *game_dir);

/* Translates a guest path such as /app0/game_data/main.rsb to a host path.
 * Returns out on success, NULL when the guest path is outside the mapping. */
const char *p2_runtime_resolve(const p2_runtime *rt, const char *guest_path, char *out, size_t out_len);

/* The one instance the HLE modules use. The loader fills it from the game folder
 * before the entry point runs, so a Fios2 or libc call made by guest code can turn
 * /app0/... into a host path without carrying an argument of its own. */
void p2_runtime_set_global(const p2_runtime *rt);
const char *p2_runtime_resolve_global(const char *guest_path, char *out, size_t out_len);
const char *p2_runtime_game_dir(void);

#endif /* P2_RUNTIME_H */
