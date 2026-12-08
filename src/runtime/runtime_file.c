/* libSceFios2 / libc file access.
 *
 * The game reaches its data through /app0, which is the game folder. The only
 * asset bundle it opens is /app0/game_data/main.rsb, a single 2.15 GiB PopCap
 * RSB file read by offset, so this layer has to be a thin, fast, large-offset
 * pass-through rather than an extracted tree. */
#include "runtime/runtime.h"

#include <stdio.h>
#include <string.h>

static int looks_like_dir(const char *path)
{
    char probe[P2_PATH_MAX];
    snprintf(probe, sizeof(probe), "%s/sce_sys/param.sfo", path);
    FILE *f = fopen(probe, "rb");
    if (!f)
        return 0;
    fclose(f);
    return 1;
}

int p2_runtime_init(p2_runtime *rt, const char *game_dir)
{
    if (!rt || !game_dir)
        return -1;
    memset(rt, 0, sizeof(*rt));
    if (!looks_like_dir(game_dir))
        return -1;
    size_t n = strlen(game_dir);
    if (n == 0 || n >= sizeof(rt->game_dir))
        return -1;
    memcpy(rt->game_dir, game_dir, n);
    while (n > 1 && (rt->game_dir[n - 1] == '/' || rt->game_dir[n - 1] == '\\'))
        rt->game_dir[--n] = '\0';
    return 0;
}

static p2_runtime g_runtime;
static int g_runtime_ready;

void p2_runtime_set_global(const p2_runtime *rt)
{
    if (!rt)
        return;
    g_runtime = *rt;
    g_runtime_ready = 1;
}

const char *p2_runtime_resolve_global(const char *guest_path, char *out, size_t out_len)
{
    if (!g_runtime_ready)
        return NULL;
    return p2_runtime_resolve(&g_runtime, guest_path, out, out_len);
}

const char *p2_runtime_game_dir(void)
{
    return g_runtime_ready ? g_runtime.game_dir : NULL;
}

const char *p2_runtime_resolve(const p2_runtime *rt, const char *guest_path, char *out, size_t out_len)
{
    static const char app0[] = "/app0";
    const size_t app0_len = sizeof(app0) - 1;

    if (!rt || !guest_path || !out || out_len == 0)
        return NULL;
    if (strncmp(guest_path, app0, app0_len) != 0)
        return NULL;
    if (guest_path[app0_len] != '\0' && guest_path[app0_len] != '/')
        return NULL;
    if (strstr(guest_path, "..") != NULL)
        return NULL; /* a guest path never leaves the mount */

    const char *rest = guest_path + app0_len;
    int written = snprintf(out, out_len, "%s%s", rt->game_dir, rest);
    if (written < 0 || (size_t)written >= out_len)
        return NULL;
    return out;
}
