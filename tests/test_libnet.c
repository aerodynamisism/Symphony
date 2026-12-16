/* libSceNet and the libScePosix socket entries, exercised on a real loopback socket.
 *
 * The point of this test is that nothing is mocked: `sceNetSocket` must return a
 * guest descriptor that names a host socket, `bind` must bind it, `sceNetSendto`
 * must put bytes on the wire and `recvfrom` must take them off again with the
 * sender's address in the guest's own sockaddr layout. A stub that returns zero
 * passes none of these.
 */
#include "runtime/modules.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(c)                                                                   \
    do {                                                                           \
        if (!(c)) {                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);           \
            return 1;                                                              \
        }                                                                          \
    } while (0)

/* One arena stands in for guest memory: the runtime validates every guest pointer
 * against one range, so every buffer a call writes lives inside this one. */
static uint8_t g_arena[512];
#define ARENA_ADDR_IN (g_arena + 0)     /* the guest's 16-byte sockaddr_in */
#define ARENA_OUT_ADDR (g_arena + 32)   /* a guest sockaddr filled by the runtime */
#define ARENA_RECV (g_arena + 128)      /* the received bytes */
#define ARENA_TEXT (g_arena + 224)      /* a NUL-terminated string */
#define ARENA_LEN32 (g_arena + 320)     /* a guest u32 addrlen */
#define ARENA_INT (g_arena + 352)       /* a guest s32 option value */

static uint32_t guest_u32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static void guest_put_u32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

/* The guest's sockaddr_in: length, family, port (network order), address, virtual
 * port, padding - the layout the title builds at 0x4063fe8a and passes to bind. */
static void set_loopback(uint16_t port)
{
    memset(ARENA_ADDR_IN, 0, 16);
    ARENA_ADDR_IN[0] = 16;
    ARENA_ADDR_IN[1] = 2; /* AF_INET */
    memcpy(ARENA_ADDR_IN + 2, &port, 2);
    ARENA_ADDR_IN[4] = 127;
    ARENA_ADDR_IN[7] = 1;
}

/* The handler registered at the library and NID the image imports, or NULL when the
 * registration itself is wrong (a NID one nibble off never matches at run time). */
static p2_hle_fn ex(const char *lib, const char *name, uint64_t nid)
{
    const p2_hle_export *e = p2_hle_lookup(lib, nid);
    if (!e || strcmp(e->name, name) != 0) {
        fprintf(stderr, "FAIL %s.%s is not registered at its NID\n", lib, name);
        return NULL;
    }
    return e->fn;
}

int main(void)
{
    p2_hle_set_guest_range((uint64_t)(uintptr_t)g_arena,
                           (uint64_t)(uintptr_t)(g_arena + sizeof(g_arena)));

    p2_hle_fn net_socket = ex("libSceNet", "sceNetSocket", 0x438A81B8DFDCD193ull);
    p2_hle_fn net_close = ex("libSceNet", "sceNetSocketClose", 0xE398201336A43C94ull);
    p2_hle_fn net_setsockopt = ex("libSceNet", "sceNetSetsockopt", 0xDA6297D92A6CA3B2ull);
    p2_hle_fn net_sendto = ex("libSceNet", "sceNetSendto", 0x82F0F582B782BB40ull);
    p2_hle_fn net_pton = ex("libSceNet", "sceNetInetPton", 0xF0A729E5DFEAD54Aull);
    p2_hle_fn net_ntop = ex("libSceNet", "sceNetInetNtop", 0xF6F036696F821EE0ull);
    p2_hle_fn net_pool = ex("libSceNet", "sceNetPoolCreate", 0x76024169E2671A9Aull);
    p2_hle_fn net_pool_free = ex("libSceNet", "sceNetPoolDestroy", 0x2BB465AD3908FE6Cull);
    p2_hle_fn net_errno = ex("libSceNet", "sceNetErrnoLoc", 0x1D03B09DF3068A94ull);
    p2_hle_fn posix_bind = ex("libScePosix", "bind", 0x2AE3A680AA2A09D6ull);
    p2_hle_fn posix_getname = ex("libScePosix", "getsockname", 0x45E9C8D652F55859ull);
    p2_hle_fn posix_recvfrom = ex("libScePosix", "recvfrom", 0x95493AC2B197C8CCull);
    if (!net_socket || !net_close || !net_setsockopt || !net_sendto || !net_pton || !net_ntop ||
        !net_pool || !net_pool_free || !net_errno || !posix_bind || !posix_getname ||
        !posix_recvfrom)
        return 1;

    /* A pool id is handed out and accepted back; an unknown one is refused. */
    int64_t pool = (int64_t)net_pool(0, 0x1000, 0, 0, 0, 0);
    CHECK(pool > 0);
    CHECK((int64_t)net_pool_free((uint64_t)pool, 0, 0, 0, 0, 0) == 0);
    CHECK((int64_t)net_pool_free((uint64_t)pool, 0, 0, 0, 0, 0) == -1);

    /* A datagram socket for the receiver, made non-blocking the way the guest does
     * it (SO_NBIO), then bound to loopback on any port. */
    int64_t sink = (int64_t)net_socket(0, 2, 2, 0, 0, 0);
    CHECK(sink > 0);
    guest_put_u32(ARENA_INT, 1);
    CHECK((int64_t)net_setsockopt((uint64_t)sink, 0xFFFF, 0x1200, (uint64_t)(uintptr_t)ARENA_INT, 4,
                                  0) == 0);
    CHECK((int64_t)net_setsockopt((uint64_t)sink, 0xFFFF, 0x0004, (uint64_t)(uintptr_t)ARENA_INT, 4,
                                  0) == 0);

    set_loopback(0);
    CHECK((int64_t)posix_bind((uint64_t)sink, (uint64_t)(uintptr_t)ARENA_ADDR_IN, 16, 0, 0, 0) == 0);

    /* Ask the socket which port it got, in the guest's own layout. */
    guest_put_u32(ARENA_LEN32, 64);
    memset(ARENA_OUT_ADDR, 0, 32);
    CHECK((int64_t)posix_getname((uint64_t)sink, (uint64_t)(uintptr_t)ARENA_OUT_ADDR,
                                 (uint64_t)(uintptr_t)ARENA_LEN32, 0, 0, 0) == 0);
    CHECK(guest_u32(ARENA_LEN32) == 16);
    CHECK(ARENA_OUT_ADDR[1] == 2);
    uint16_t port;
    memcpy(&port, ARENA_OUT_ADDR + 2, 2);
    CHECK(port != 0);
    set_loopback(port);

    /* Nothing has arrived: a non-blocking receive answers -1, not 0. A zero-length
     * answer means "the peer closed", which is what a missing implementation used to
     * report on every poll. */
    int *errno_slot = (int *)(uintptr_t)net_errno(0, 0, 0, 0, 0, 0);
    CHECK(errno_slot != NULL);
    CHECK((int64_t)posix_recvfrom((uint64_t)sink, (uint64_t)(uintptr_t)ARENA_RECV,
                                  sizeof(g_arena) - 128, 0, 0, 0) == -1);

    /* Send bytes to the port and take them off the wire. */
    int64_t sender = (int64_t)net_socket(0, 2, 2, 0, 0, 0);
    CHECK(sender > 0);
    memcpy(ARENA_TEXT, "hello", 6);
    CHECK((int64_t)net_sendto((uint64_t)sender, (uint64_t)(uintptr_t)ARENA_TEXT, 5, 0,
                              (uint64_t)(uintptr_t)ARENA_ADDR_IN, 16) == 5);

    int64_t got = -1;
    for (int spin = 0; spin < 200 && got < 0; spin++) {
        guest_put_u32(ARENA_LEN32, 16);
        memset(ARENA_OUT_ADDR, 0, 32);
        got = (int64_t)posix_recvfrom((uint64_t)sink, (uint64_t)(uintptr_t)ARENA_RECV, 64, 0,
                                      (uint64_t)(uintptr_t)ARENA_OUT_ADDR,
                                      (uint64_t)(uintptr_t)ARENA_LEN32);
    }
    CHECK(got == 5);
    CHECK(memcmp(ARENA_RECV, "hello", 5) == 0);
    CHECK(ARENA_OUT_ADDR[1] == 2);
    CHECK(ARENA_OUT_ADDR[4] == 127 && ARENA_OUT_ADDR[7] == 1);

    CHECK((int64_t)net_close((uint64_t)sender, 0, 0, 0, 0, 0) == 0);
    CHECK((int64_t)net_close((uint64_t)sink, 0, 0, 0, 0, 0) == 0);
    /* A closed descriptor is a failure on both interfaces. */
    CHECK((int64_t)net_close((uint64_t)sink, 0, 0, 0, 0, 0) == -1);
    CHECK((int64_t)posix_recvfrom((uint64_t)sink, (uint64_t)(uintptr_t)ARENA_RECV, 8, 0, 0, 0) == -1);

    /* A family the port does not serve is refused, not answered with a descriptor. */
    *errno_slot = 0;
    CHECK((int64_t)net_socket(0, 9, 2, 0, 0, 0) == -1);
    CHECK(*errno_slot == 47); /* EAFNOSUPPORT */

    /* Text <-> address, both directions. */
    memcpy(ARENA_TEXT, "10.1.2.3", 9);
    CHECK((int64_t)net_pton(2, (uint64_t)(uintptr_t)ARENA_TEXT,
                            (uint64_t)(uintptr_t)ARENA_OUT_ADDR, 0, 0, 0) == 1);
    CHECK(ARENA_OUT_ADDR[0] == 10 && ARENA_OUT_ADDR[1] == 1 && ARENA_OUT_ADDR[2] == 2 &&
          ARENA_OUT_ADDR[3] == 3);
    memset(ARENA_TEXT, 0, 64);
    CHECK(net_ntop(2, (uint64_t)(uintptr_t)ARENA_OUT_ADDR, (uint64_t)(uintptr_t)ARENA_TEXT, 64, 0, 0) ==
          (uint64_t)(uintptr_t)ARENA_TEXT);
    CHECK(strcmp((const char *)ARENA_TEXT, "10.1.2.3") == 0);

    /* Multi-instance port sharing (pass po). The title's PopNet startup binds its
     * RakNet P2P UDP socket (type 6) to a fixed port. A second instance, or an
     * unrelated host program, holding that port used to make the guest's bind fail
     * EADDRINUSE; PopNet then took its startup-failure path, deleted its wrapper
     * without clearing the global at 0x40c53270, and the next update faulted at
     * guest 0x18317. Two P2P sockets must share the port, and a host holder must
     * not make the guest's bind fail. */
    int64_t p2p_a = (int64_t)net_socket(0, 2, 6, 0, 0, 0);
    CHECK(p2p_a > 0);
    set_loopback(0);
    CHECK((int64_t)posix_bind((uint64_t)p2p_a, (uint64_t)(uintptr_t)ARENA_ADDR_IN, 16, 0, 0,
                              0) == 0);
    guest_put_u32(ARENA_LEN32, 64);
    memset(ARENA_OUT_ADDR, 0, 32);
    CHECK((int64_t)posix_getname((uint64_t)p2p_a, (uint64_t)(uintptr_t)ARENA_OUT_ADDR,
                                 (uint64_t)(uintptr_t)ARENA_LEN32, 0, 0, 0) == 0);
    uint16_t p2p_port;
    memcpy(&p2p_port, ARENA_OUT_ADDR + 2, 2);
    CHECK(p2p_port != 0);

    int64_t p2p_b = (int64_t)net_socket(0, 2, 6, 0, 0, 0);
    CHECK(p2p_b > 0);
    set_loopback(p2p_port);
    CHECK((int64_t)posix_bind((uint64_t)p2p_b, (uint64_t)(uintptr_t)ARENA_ADDR_IN, 16, 0, 0,
                              0) == 0);
    guest_put_u32(ARENA_LEN32, 64);
    memset(ARENA_OUT_ADDR, 0, 32);
    CHECK((int64_t)posix_getname((uint64_t)p2p_b, (uint64_t)(uintptr_t)ARENA_OUT_ADDR,
                                 (uint64_t)(uintptr_t)ARENA_LEN32, 0, 0, 0) == 0);
    uint16_t p2p_port_b;
    memcpy(&p2p_port_b, ARENA_OUT_ADDR + 2, 2);
    CHECK(p2p_port_b == p2p_port);
    CHECK((int64_t)net_close((uint64_t)p2p_b, 0, 0, 0, 0, 0) == 0);
    CHECK((int64_t)net_close((uint64_t)p2p_a, 0, 0, 0, 0, 0) == 0);

    /* A host program that holds the port without SO_REUSEPORT. */
    int holder = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(holder >= 0);
    struct sockaddr_in hsa;
    memset(&hsa, 0, sizeof(hsa));
    hsa.sin_family = AF_INET;
    hsa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(bind(holder, (const struct sockaddr *)&hsa, sizeof(hsa)) == 0);
    socklen_t hlen = sizeof(hsa);
    CHECK(getsockname(holder, (struct sockaddr *)&hsa, &hlen) == 0);
    CHECK(hsa.sin_port != 0);

    int64_t p2p_c = (int64_t)net_socket(0, 2, 6, 0, 0, 0);
    CHECK(p2p_c > 0);
    set_loopback(hsa.sin_port);
    CHECK((int64_t)posix_bind((uint64_t)p2p_c, (uint64_t)(uintptr_t)ARENA_ADDR_IN, 16, 0, 0,
                              0) == 0);
    guest_put_u32(ARENA_LEN32, 64);
    memset(ARENA_OUT_ADDR, 0, 32);
    CHECK((int64_t)posix_getname((uint64_t)p2p_c, (uint64_t)(uintptr_t)ARENA_OUT_ADDR,
                                 (uint64_t)(uintptr_t)ARENA_LEN32, 0, 0, 0) == 0);
    uint16_t p2p_port_c;
    memcpy(&p2p_port_c, ARENA_OUT_ADDR + 2, 2);
    CHECK(p2p_port_c != 0);
    CHECK(p2p_port_c != hsa.sin_port);
    CHECK((int64_t)net_close((uint64_t)p2p_c, 0, 0, 0, 0, 0) == 0);
    close(holder);

    printf("libnet: all checks passed\n");
    return 0;
}
