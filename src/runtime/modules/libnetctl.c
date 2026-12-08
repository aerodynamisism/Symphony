/* libSceNetCtl: the network state the engine polls, and the callback pump it runs.
 *
 * The engine's boot starts a pump thread (guest 0x3a03f0) that calls
 * sceNetCtlCheckCallback() and then sceKernelUsleep(100 ms) forever, and it
 * registers a callback first: `sceNetCtlRegisterCallback(0x4039ddd0, arg, &cid)`
 * from guest 0x39dbde, where 0x4039ddd0 is the engine's own dispatcher (it fans
 * `(eventType, arg)` out over a vector at arg+0x168). Answering 0 from the pump
 * without ever invoking that callback left the engine's state machine waiting for
 * a network event that never arrived (docs/BOOTLOG.md, 2026-12-05 (o)).
 *
 * This module keeps the registry and delivers an event when the *host's* network
 * state differs from what it last told this guest, so the engine advances on its
 * own logic. Names and argument order are the PS4 exports (ps4libdoc):
 *   sceNetCtlInit(void)
 *   sceNetCtlGetState(int *state)
 *   sceNetCtlRegisterCallback(void (*func)(int eventType, void *arg), void *arg, int *cid)
 *   sceNetCtlCheckCallback(void)
 *
 * Event and state values are the PS4 ones: state 0 disconnected, 3 IPOBTAINED;
 * event 1 DISCONNECTED, 2 IPOBTAINED. Which event the engine acts on is printed
 * with every delivery, so the trace, not this comment, is the evidence.
 */
#include "runtime/modules.h"
#include "boot/boot.h"

#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#define P2_NET_CTL_STATE_DISCONNECTED 0
#define P2_NET_CTL_STATE_IPOBTAINED 3
#define P2_NET_CTL_EVENT_DISCONNECTED 1
#define P2_NET_CTL_EVENT_IPOBTAINED 2

#define P2_MAX_NETCTL_CALLBACKS 8

typedef void (*p2_netctl_fn)(int32_t event, void *arg);

static struct {
    p2_netctl_fn fn;
    void *arg;
    int used;
    int32_t last_event;
} g_netctl_callbacks[P2_MAX_NETCTL_CALLBACKS];

static pthread_mutex_t g_netctl_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_netctl_delivered = -1; /* last event delivered to any callback */
static unsigned g_netctl_reports;

/* The host's real connectivity: an interface that is up, is not loopback, and
 * has an address. This is asked afresh on every pump tick, so a cable or a
 * wireless link changing is what changes the guest's view, not a constant.
 * Returns -1 when the host cannot tell: a failed enumeration is not the same
 * answer as "no interface is up", and reporting it as one would deliver a
 * spurious disconnect event to the engine. */
static int host_connected(void)
{
    struct ifaddrs *list = NULL;
    if (getifaddrs(&list) != 0)
        return -1;
    int connected = 0;
    for (struct ifaddrs *ia = list; ia && !connected; ia = ia->ifa_next) {
        if (!ia->ifa_addr || !(ia->ifa_flags & IFF_UP) || (ia->ifa_flags & IFF_LOOPBACK))
            continue;
        if (ia->ifa_addr->sa_family != AF_INET && ia->ifa_addr->sa_family != AF_INET6)
            continue;
        if (ia->ifa_addr->sa_family == AF_INET) {
            const struct sockaddr_in *in4 = (const struct sockaddr_in *)ia->ifa_addr;
            if (in4->sin_addr.s_addr == 0)
                continue;
        }
        connected = 1;
    }
    freeifaddrs(list);
    return connected;
}

/* The last answer that was not "unknown": sceNetCtlGetState has to write a
 * value, so it writes this rather than inventing a state from a failed poll. */
static int g_netctl_known_state = P2_NET_CTL_STATE_DISCONNECTED;

static uint64_t h_netctl_init(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
    int connected = host_connected();
    fprintf(stderr, "[hle] sceNetCtlInit: host network %s\n",
            connected < 0 ? "unknown" : connected ? "connected" : "not connected");
    return 0;
}

static uint64_t h_netctl_term(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                              uint64_t f)
{
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
    return 0;
}

static uint64_t h_netctl_get_state(uint64_t state, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                   uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    if (!state || !p2_hle_guest_writable(state, sizeof(int32_t)))
        return 0x80a10005u; /* ORBIS_NET_CTL_ERROR_INVALID_ADDR */
    int connected = host_connected();
    if (connected >= 0)
        g_netctl_known_state = connected ? P2_NET_CTL_STATE_IPOBTAINED
                                         : P2_NET_CTL_STATE_DISCONNECTED;
    *(int32_t *)(uintptr_t)state = g_netctl_known_state;
    return 0;
}

static uint64_t h_netctl_register_callback(uint64_t func, uint64_t arg, uint64_t cid, uint64_t d,
                                           uint64_t e, uint64_t f)
{
    (void)d; (void)e; (void)f;
    if (!func || !cid || !p2_hle_guest_writable(cid, sizeof(int32_t)))
        return 0x80a10005u;
    pthread_mutex_lock(&g_netctl_lock);
    int slot = -1;
    for (int i = 0; i < P2_MAX_NETCTL_CALLBACKS; i++) {
        if (!g_netctl_callbacks[i].used) {
            slot = i;
            break;
        }
    }
    if (slot >= 0) {
        g_netctl_callbacks[slot].fn = (p2_netctl_fn)(uintptr_t)func;
        g_netctl_callbacks[slot].arg = (void *)(uintptr_t)arg;
        g_netctl_callbacks[slot].used = 1;
        g_netctl_callbacks[slot].last_event = -1;
    }
    pthread_mutex_unlock(&g_netctl_lock);
    if (slot < 0)
        return 0x80a10004u; /* ORBIS_NET_CTL_ERROR_EXCLUSIVE? no: registry full */
    *(int32_t *)(uintptr_t)cid = slot + 1;
    fprintf(stderr, "[hle] sceNetCtlRegisterCallback: callback 0x%llx arg 0x%llx -> cid %d\n",
            (unsigned long long)func, (unsigned long long)arg, slot + 1);
    return 0;
}

static uint64_t h_netctl_unregister_callback(uint64_t cid, uint64_t b, uint64_t c, uint64_t d,
                                             uint64_t e, uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    if (cid == 0 || cid > P2_MAX_NETCTL_CALLBACKS)
        return 0x80a10005u;
    pthread_mutex_lock(&g_netctl_lock);
    if (g_netctl_callbacks[cid - 1].used) {
        g_netctl_callbacks[cid - 1].used = 0;
        g_netctl_callbacks[cid - 1].fn = NULL;
        g_netctl_callbacks[cid - 1].arg = NULL;
    }
    pthread_mutex_unlock(&g_netctl_lock);
    return 0;
}

/* The pump. Each tick asks the host for its real state and, when that differs
 * from what this guest was last told, invokes every registered callback with the
 * event and the argument the guest registered. The guest's dispatcher then runs
 * on its own code path; nothing here knows what its subscribers do. */
static uint64_t h_netctl_check_callback(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                        uint64_t f)
{
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
    int connected = host_connected();
    if (connected < 0)
        return 0; /* the host could not say: nothing changed as far as we know */
    g_netctl_known_state = connected ? P2_NET_CTL_STATE_IPOBTAINED : P2_NET_CTL_STATE_DISCONNECTED;
    int32_t event = connected ? P2_NET_CTL_EVENT_IPOBTAINED : P2_NET_CTL_EVENT_DISCONNECTED;
    int deliver = 0, count = 0;
    p2_netctl_fn fns[P2_MAX_NETCTL_CALLBACKS];
    void *args[P2_MAX_NETCTL_CALLBACKS];

    pthread_mutex_lock(&g_netctl_lock);
    if (event != g_netctl_delivered) {
        g_netctl_delivered = event;
        for (int i = 0; i < P2_MAX_NETCTL_CALLBACKS; i++) {
            if (!g_netctl_callbacks[i].used || g_netctl_callbacks[i].last_event == event)
                continue;
            g_netctl_callbacks[i].last_event = event;
            fns[count] = g_netctl_callbacks[i].fn;
            args[count] = g_netctl_callbacks[i].arg;
            count++;
        }
        deliver = 1;
    }
    pthread_mutex_unlock(&g_netctl_lock);

    if (!deliver)
        return 0;
    if (g_netctl_reports < 8) {
        g_netctl_reports++;
        fprintf(stderr,
                "[hle] sceNetCtlCheckCallback: delivering event %d (host %s) to %d callback(s)\n",
                event, connected ? "connected" : "not connected", count);
    }
    for (int i = 0; i < count; i++) {
        if (!fns[i])
            continue;
        /* The callback is guest code: it must run with the guest's FS base, the
         * way the guest thread that pumps this call is running. */
        p2_hle_call_guest((uint64_t)(uintptr_t)fns[i], (uint64_t)(int64_t)event,
                          (uint64_t)(uintptr_t)args[i]);
    }
    return 0;
}

const p2_hle_export p2_hle_netctl[] = {
    {"libSceNetCtl", 0x824CB4FA868D3389ull, "sceNetCtlInit", h_netctl_init},
    {"libSceNetCtl", 0x678C3008588110B4ull, "sceNetCtlTerm", h_netctl_term},
    {"libSceNetCtl", 0xB813E5AF495BBA22ull, "sceNetCtlGetState", h_netctl_get_state},
    {"libSceNetCtl", 0x509F99ED0FB8724Dull, "sceNetCtlRegisterCallback",
     h_netctl_register_callback},
    {"libSceNetCtl", 0x890C378903E1BD44ull, "sceNetCtlCheckCallback", h_netctl_check_callback},
    {"libSceNetCtl", 0x53B3F1D0BD8C6A0Full, "sceNetCtlUnregisterCallback",
     h_netctl_unregister_callback},
    {NULL, 0, NULL, NULL},
};
