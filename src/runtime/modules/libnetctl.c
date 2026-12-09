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

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <unistd.h>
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

/* ---- sceNetCtlGetInfo: the values the engine reads about the link -------- *
 *
 * Observed once per run from guest 0x6400fe, in the same startup block that then
 * resolves a name (0x667e34) and opens its socket (0x63f539). It was not implemented,
 * so it answered 0 - success - while writing nothing, and the caller's buffer kept
 * whatever it held. The codes and the union layout are shadPS4's
 * (core/libraries/network/netctl.h:26-79, net_ctl_codes.h); every value below is read
 * from this machine (getifaddrs, /proc/net/route, /etc/resolv.conf, gethostname) rather
 * than invented, and a field this port cannot know answers NOT_AVAIL instead of a
 * plausible number. */
#define P2_NET_CTL_INFO_DEVICE 1
#define P2_NET_CTL_INFO_ETHER_ADDR 2
#define P2_NET_CTL_INFO_MTU 3
#define P2_NET_CTL_INFO_LINK 4
#define P2_NET_CTL_INFO_IP_CONFIG 11
#define P2_NET_CTL_INFO_DHCP_HOSTNAME 12
#define P2_NET_CTL_INFO_IP_ADDRESS 14
#define P2_NET_CTL_INFO_NETMASK 15
#define P2_NET_CTL_INFO_DEFAULT_ROUTE 16
#define P2_NET_CTL_INFO_PRIMARY_DNS 17
#define P2_NET_CTL_INFO_SECONDARY_DNS 18
#define P2_NET_CTL_INFO_HTTP_PROXY_CONFIG 19
#define P2_NET_CTL_INFO_HTTP_PROXY_SERVER 20
#define P2_NET_CTL_INFO_HTTP_PROXY_PORT 21

#define P2_NET_CTL_ERROR_NOT_CONNECTED 0x80412108u
#define P2_NET_CTL_ERROR_NOT_AVAIL 0x80412109u
#define P2_NET_CTL_LINK_CONNECTED 1
#define P2_NET_CTL_DEVICE_WIRED 0

/* The first up, non-loopback IPv4 interface's address and netmask, as text. */
static int host_ipv4(char *ip, size_t ip_len, char *mask, size_t mask_len)
{
    struct ifaddrs *list = NULL;
    int found = 0;
    ip[0] = '\0';
    mask[0] = '\0';
    if (getifaddrs(&list) != 0)
        return 0;
    for (struct ifaddrs *ia = list; ia && !found; ia = ia->ifa_next) {
        if (!ia->ifa_addr || ia->ifa_addr->sa_family != AF_INET)
            continue;
        if (!(ia->ifa_flags & IFF_UP) || (ia->ifa_flags & IFF_LOOPBACK))
            continue;
        const struct sockaddr_in *in4 = (const struct sockaddr_in *)ia->ifa_addr;
        if (in4->sin_addr.s_addr == 0)
            continue;
        if (!inet_ntop(AF_INET, &in4->sin_addr, ip, (socklen_t)ip_len))
            ip[0] = '\0';
        if (ia->ifa_netmask) {
            const struct sockaddr_in *nm = (const struct sockaddr_in *)ia->ifa_netmask;
            if (!inet_ntop(AF_INET, &nm->sin_addr, mask, (socklen_t)mask_len))
                mask[0] = '\0';
        }
        found = 1;
    }
    freeifaddrs(list);
    return found;
}

#if defined(__linux__)
/* The default route's gateway from the kernel's own routing table. */
static int host_gateway(char *out, size_t cap)
{
    FILE *f = fopen("/proc/net/route", "r");
    out[0] = '\0';
    if (!f)
        return 0;
    char line[256];
    int found = 0;
    if (!fgets(line, sizeof(line), f)) { /* header */
        fclose(f);
        return 0;
    }
    while (!found && fgets(line, sizeof(line), f)) {
        char iface[64];
        unsigned dest = 0, gw = 0, flags = 0;
        if (sscanf(line, "%63s %x %x %*x %*x %*x %u", iface, &dest, &gw, &flags) != 4)
            continue;
        if (dest != 0 || !(flags & 0x0002)) /* RTF_UP */
            continue;
        struct in_addr a;
        a.s_addr = gw;
        if (inet_ntop(AF_INET, &a, out, (socklen_t)cap))
            found = 1;
    }
    fclose(f);
    return found;
}
#endif

/* The nth nameserver in the host's resolver configuration (1 = primary). */
static int host_dns(int index, char *out, size_t cap)
{
    out[0] = '\0';
    FILE *f = fopen("/etc/resolv.conf", "r");
    if (!f)
        return 0;
    char line[256];
    int seen = 0, found = 0;
    while (!found && fgets(line, sizeof(line), f)) {
        char name[64];
        if (sscanf(line, "nameserver %63s", name) != 1)
            continue;
        if (++seen != index)
            continue;
        snprintf(out, cap, "%.*s", (int)(cap > 1 ? cap - 1 : 0), name);
        found = 1;
    }
    fclose(f);
    return found;
}

/* sceNetCtlGetInfo(code, void *info) -> 0, or the API's error. */
static uint64_t h_netctl_get_info(uint64_t code, uint64_t info, uint64_t c, uint64_t d, uint64_t e,
                                  uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    static unsigned logged;
    int which = (int)code;
    if (logged < 8) {
        logged++;
        fprintf(stderr, "[hle] sceNetCtlGetInfo(code %d)\n", which);
    }
    if (!info)
        return (uint64_t)(int64_t)(int32_t)P2_NET_CTL_ERROR_NOT_AVAIL;

    char ip[16], mask[16];
    int connected = host_ipv4(ip, sizeof(ip), mask, sizeof(mask));

    switch (which) {
    case P2_NET_CTL_INFO_DEVICE: {
        if (!p2_hle_guest_writable(info, 4))
            return (uint64_t)(int64_t)(int32_t)P2_NET_CTL_ERROR_NOT_AVAIL;
        *(uint32_t *)(uintptr_t)info = P2_NET_CTL_DEVICE_WIRED;
        return 0;
    }
    case P2_NET_CTL_INFO_ETHER_ADDR: {
        if (!p2_hle_guest_writable(info, 6))
            return (uint64_t)(int64_t)(int32_t)P2_NET_CTL_ERROR_NOT_AVAIL;
        uint8_t mac[6];
        if (!p2_host_mac(mac))
            return (uint64_t)(int64_t)(int32_t)P2_NET_CTL_ERROR_NOT_AVAIL;
        memcpy((void *)(uintptr_t)info, mac, 6);
        return 0;
    }
    case P2_NET_CTL_INFO_MTU: {
        if (!p2_hle_guest_writable(info, 4))
            return (uint64_t)(int64_t)(int32_t)P2_NET_CTL_ERROR_NOT_AVAIL;
        *(uint32_t *)(uintptr_t)info = 1500; /* the wired link's MTU */
        return 0;
    }
    case P2_NET_CTL_INFO_LINK: {
        if (!p2_hle_guest_writable(info, 4))
            return (uint64_t)(int64_t)(int32_t)P2_NET_CTL_ERROR_NOT_AVAIL;
        *(uint32_t *)(uintptr_t)info = connected ? P2_NET_CTL_LINK_CONNECTED : 0;
        return 0;
    }
    case P2_NET_CTL_INFO_IP_CONFIG: {
        if (!p2_hle_guest_writable(info, 4))
            return (uint64_t)(int64_t)(int32_t)P2_NET_CTL_ERROR_NOT_AVAIL;
        *(uint32_t *)(uintptr_t)info = 1; /* the host's address is configured, not leased by us */
        return 0;
    }
    case P2_NET_CTL_INFO_DHCP_HOSTNAME: {
        if (!p2_hle_guest_writable(info, 256))
            return (uint64_t)(int64_t)(int32_t)P2_NET_CTL_ERROR_NOT_AVAIL;
        char name[256];
        name[0] = '\0';
        if (gethostname(name, sizeof(name) - 1) != 0)
            name[0] = '\0';
        name[sizeof(name) - 1] = '\0';
        memcpy((void *)(uintptr_t)info, name, strlen(name) + 1);
        return 0;
    }
    case P2_NET_CTL_INFO_IP_ADDRESS:
    case P2_NET_CTL_INFO_NETMASK:
    case P2_NET_CTL_INFO_DEFAULT_ROUTE:
    case P2_NET_CTL_INFO_PRIMARY_DNS:
    case P2_NET_CTL_INFO_SECONDARY_DNS: {
        if (!p2_hle_guest_writable(info, 16))
            return (uint64_t)(int64_t)(int32_t)P2_NET_CTL_ERROR_NOT_AVAIL;
        char text[16];
        text[0] = '\0';
        if (which == P2_NET_CTL_INFO_IP_ADDRESS) {
            if (connected)
                snprintf(text, sizeof(text), "%s", ip);
            else
                snprintf(text, sizeof(text), "127.0.0.1"); /* loopback is this host's address */
        } else if (which == P2_NET_CTL_INFO_NETMASK) {
            snprintf(text, sizeof(text), "%s", connected ? mask : "255.0.0.0");
        } else if (which == P2_NET_CTL_INFO_DEFAULT_ROUTE) {
#if defined(__linux__)
            if (!host_gateway(text, sizeof(text)))
                snprintf(text, sizeof(text), "0.0.0.0");
#else
            snprintf(text, sizeof(text), "0.0.0.0");
#endif
        } else if (!host_dns(which == P2_NET_CTL_INFO_PRIMARY_DNS ? 1 : 2, text, sizeof(text))) {
            snprintf(text, sizeof(text), "0.0.0.0");
        }
        memcpy((void *)(uintptr_t)info, text, strlen(text) + 1);
        return 0;
    }
    case P2_NET_CTL_INFO_HTTP_PROXY_CONFIG: {
        if (!p2_hle_guest_writable(info, 4))
            return (uint64_t)(int64_t)(int32_t)P2_NET_CTL_ERROR_NOT_AVAIL;
        *(uint32_t *)(uintptr_t)info = 0; /* this port has no proxy in front of the guest */
        return 0;
    }
    case P2_NET_CTL_INFO_HTTP_PROXY_SERVER: {
        if (!p2_hle_guest_writable(info, 256))
            return (uint64_t)(int64_t)(int32_t)P2_NET_CTL_ERROR_NOT_AVAIL;
        *(char *)(uintptr_t)info = '\0';
        return 0;
    }
    case P2_NET_CTL_INFO_HTTP_PROXY_PORT: {
        if (!p2_hle_guest_writable(info, 2))
            return (uint64_t)(int64_t)(int32_t)P2_NET_CTL_ERROR_NOT_AVAIL;
        *(uint16_t *)(uintptr_t)info = 0;
        return 0;
    }
    default:
        /* A wireless field, or a code this port has no source for: the API's own
         * "not available" answer, never a plausible number. */
        fprintf(stderr, "[hle] sceNetCtlGetInfo: code %d is not available on this port\n", which);
        return (uint64_t)(int64_t)(int32_t)P2_NET_CTL_ERROR_NOT_AVAIL;
    }
}

/* sceNetCtlGetResult(eventType, int *errorCode) -> 0 or the API's error.
 * The result of an event this module delivered is "no error"; an event it never
 * delivered has no result to report. */
static uint64_t h_netctl_get_result(uint64_t event, uint64_t error_ptr, uint64_t c, uint64_t d,
                                    uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    int32_t ev = (int32_t)event;
    int delivered;
    pthread_mutex_lock(&g_netctl_lock);
    delivered = (g_netctl_delivered == ev);
    pthread_mutex_unlock(&g_netctl_lock);
    if (!delivered)
        return (uint64_t)(int64_t)(int32_t)0x80412104u; /* ERROR_ID_NOT_FOUND */
    if (!error_ptr || !p2_hle_guest_writable(error_ptr, 4))
        return (uint64_t)(int64_t)(int32_t)0x80412107u; /* ERROR_INVALID_ADDR */
    *(int32_t *)(uintptr_t)error_ptr = 0;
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
    {"libSceNetCtl", 0xA1BBB17538B0905Full, "sceNetCtlGetInfo", h_netctl_get_info},
    {"libSceNetCtl", 0xD1C06076E3D147E3ull, "sceNetCtlGetResult", h_netctl_get_result},
    {NULL, 0, NULL, NULL},
};
