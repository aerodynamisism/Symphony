/* libSceNet and the socket half of libScePosix.
 *
 * Why this file exists (measured 2026-12-09, pass mn). The guest's network layer
 * is RakNet, and it creates its socket through `libSceNet.sceNetSocket`:
 *
 *   0x63f539  sceNetSocket(name, family, type, protocol)      1 call
 *   0x63f561  sceNetSetsockopt(sock, level, optname, ...)     2 calls
 *   0x63f5ba  libScePosix.bind(sock, sockaddr, 16)            1 call
 *   0x4063fec3 libScePosix.recvfrom(sock->fd at +0x2c, ...)   34,209 calls in 45 s
 *
 * None of the sixteen libSceNet imports was implemented, so every one answered 0:
 * `sceNetSocket` reported descriptor 0 (the guest's stdin), `bind` reported success
 * without binding, and `recvfrom(0)` returned 0 - "the peer closed" - on every poll.
 * That is a real incompatibility, not a missing stub: a receive loop that cannot
 * tell "no packet" from "closed" never sees an error to act on.
 *
 * The behaviour is copied from two references, both of which implement this API
 * against host sockets (docs/BLOCKER-REFERENCES.md (mn)):
 *
 *   shadPS4  src/core/libraries/net/net_types.h   the family/type/level/option values
 *            src/core/libraries/net/net_error.h   the FreeBSD errno numbers
 *            src/core/libraries/net/net_translate.cpp  the sockaddr layouts
 *            src/core/libraries/net/net.cpp:2658-2700  sceNetSocket/Close/Abort
 *   Ryty     core/libs/prx/libSceNet/Export.cpp:213-360  the descriptor table and `fail()`
 *
 * Both are GPL-2.0-or-later; this repository is GPL-2.0, and the attribution is
 * recorded in gpu/VENDOR.txt's neighbour docs/REFERENCES.md. The code below is C,
 * because the runtime is C (AGENTS.md, "Languages and layout"): the translated
 * interfaces are the same, the containers are the runtime's own guest descriptor
 * table rather than a C++ map, and there is no P2P transport to fall back to.
 *
 * Two decisions worth stating, because a later reader will ask:
 *
 * - **A guest descriptor names one object.** A socket is registered in the same
 *   table as an open file (`p2_guest_fd_add`), so a descriptor returned by
 *   `sceNetSocket` is the number `libScePosix.bind`/`recvfrom`/`send` receive. That
 *   is what this title does with `sock+0x2c` (the call site above), and it is why a
 *   socket can never collide with a file descriptor.
 * - **libSceNet answers -1 and sets the net errno.** `sceNetErrnoLoc` is imported by
 *   this title, which is the API's own way to read that value, so the error travels
 *   there rather than in the return value (Ryty Export.cpp:213). The libScePosix
 *   entries answer -1 for the same reason the guest's own libc tests the sign of
 *   their result (docs/MODULES.md, the (lg) `recvfrom` reading).
 */
#include "runtime/modules.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#if defined(__linux__)
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netpacket/packet.h>
#endif

/* ---- the values of the PS4's own API ------------------------------------- *
 * Copied from shadPS4's net_types.h and net_error.h (see the header above). The
 * errno numbers are FreeBSD's, which the PS4 shares; the host's are different for
 * several of them (EWOULDBLOCK 35 vs 11, EMSGSIZE 40 vs 90, EISCONN 56 vs 106),
 * so nothing is passed through unmapped. */
#define P2_NET_AF_UNIX 1
#define P2_NET_AF_INET 2
#define P2_NET_AF_INET6 28

#define P2_NET_SOCK_STREAM 1
#define P2_NET_SOCK_DGRAM 2
#define P2_NET_SOCK_RAW 3
#define P2_NET_SOCK_DGRAM_P2P 6
#define P2_NET_SOCK_STREAM_P2P 10

#define P2_NET_SOL_SOCKET 0xFFFF

#define P2_NET_SO_REUSEADDR 0x00000004
#define P2_NET_SO_KEEPALIVE 0x00000008
#define P2_NET_SO_BROADCAST 0x00000020
#define P2_NET_SO_LINGER 0x00000080
#define P2_NET_SO_REUSEPORT 0x00000200
#define P2_NET_SO_SNDBUF 0x1001
#define P2_NET_SO_RCVBUF 0x1002
#define P2_NET_SO_NBIO 0x1200

#define P2_NET_MSG_PEEK 0x00000002
#define P2_NET_MSG_WAITALL 0x00000040
#define P2_NET_MSG_DONTWAIT 0x00000080

#define P2_NET_SHUT_RD 0
#define P2_NET_SHUT_WR 1
#define P2_NET_SHUT_RDWR 2

/* FreeBSD errno numbers, as libSceNet reports them through sceNetErrnoLoc. */
#define P2_NET_EPERM 1
#define P2_NET_EIO 5
#define P2_NET_EBADF 9
#define P2_NET_ENOMEM 12
#define P2_NET_EACCES 13
#define P2_NET_EFAULT 14
#define P2_NET_EINVAL 22
#define P2_NET_EMFILE 24
#define P2_NET_EPIPE 32
#define P2_NET_EAGAIN 35
#define P2_NET_EINPROGRESS 36
#define P2_NET_EALREADY 37
#define P2_NET_ENOTSOCK 38
#define P2_NET_EMSGSIZE 40
#define P2_NET_EPROTOTYPE 41
#define P2_NET_ENOPROTOOPT 42
#define P2_NET_EPROTONOSUPPORT 43
#define P2_NET_EOPNOTSUPP 45
#define P2_NET_EAFNOSUPPORT 47
#define P2_NET_EADDRINUSE 48
#define P2_NET_EADDRNOTAVAIL 49
#define P2_NET_ENETDOWN 50
#define P2_NET_ENETUNREACH 51
#define P2_NET_ECONNABORTED 53
#define P2_NET_ECONNRESET 54
#define P2_NET_ENOBUFS 55
#define P2_NET_EISCONN 56
#define P2_NET_ENOTCONN 57
#define P2_NET_ESHUTDOWN 58
#define P2_NET_ETIMEDOUT 60
#define P2_NET_ECONNREFUSED 61
#define P2_NET_EHOSTUNREACH 65

#define P2_NET_SOCKADDR_IN_SIZE 16
#define P2_NET_SOCKADDR_IN6_SIZE 28
#define P2_NET_FD_BITS 1024
#define P2_NET_FD_SET_BYTES (P2_NET_FD_BITS / 8)

/* The guest's own sockaddr layouts (shadPS4 net_types.h): the length byte first and
 * a P2P virtual port that the host layout does not have. */
typedef struct {
    uint8_t len;
    uint8_t family;
    uint16_t port;  /* network byte order */
    uint32_t addr;  /* network byte order */
    uint16_t vport; /* network byte order */
    char zero[6];
} p2_net_sockaddr_in;

typedef struct {
    uint8_t len;
    uint8_t family;
    uint16_t port;
    uint32_t flowinfo;
    uint8_t addr[16];
    uint32_t scope_id;
} p2_net_sockaddr_in6;

/* ---- module state -------------------------------------------------------- */

#define P2_NET_POOL_MAX 32
#define P2_NET_RESOLVER_MAX 32

static pthread_mutex_t g_net_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_net_inited;
static unsigned g_net_pool_busy;     /* bit 0 unused: pool ids start at 1 */
static unsigned g_net_resolver_busy; /* same, ids start at 1 */

/* The thread-local net errno. The import boundary restores the host FS base before
 * a handler runs (docs/ARCHITECTURE.md), so this is the calling guest thread's own
 * storage, and `sceNetErrnoLoc` hands the guest a pointer to it - the API's own
 * shape, and the reason a guest store through that pointer is correct. */
static __thread int g_net_errno;

static int net_log(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        const char *v = getenv("P2_NET_LOG");
        enabled = v && v[0] && v[0] != '0';
    }
    return enabled;
}

/* Bounded per-site logging: the first few calls of each export print their arguments
 * and result, so a run shows what the guest actually asked for. */
static int net_log_here(const char *what)
{
    static struct {
        const char *what;
        unsigned count;
    } seen[24];
    static unsigned used;
    unsigned i;
    if (!net_log())
        return 0;
    for (i = 0; i < used; i++)
        if (seen[i].what == what) {
            if (seen[i].count >= 6)
                return 0;
            seen[i].count++;
            return 1;
        }
    if (used < sizeof(seen) / sizeof(seen[0])) {
        seen[used].what = what;
        seen[used].count = 1;
        used++;
        return 1;
    }
    return 0;
}

/* The host errno of a failed socket call, in the PS4's numbering. */
static int net_errno_from_host(int host_errno)
{
    switch (host_errno) {
    case 0: return 0;
    case EPERM: return P2_NET_EPERM;
    case ENOENT: return 2;
    case EINTR: return 4;
    case EIO: return P2_NET_EIO;
    case EBADF: return P2_NET_EBADF;
    case ENOMEM: return P2_NET_ENOMEM;
    case EACCES: return P2_NET_EACCES;
    case EFAULT: return P2_NET_EFAULT;
    case EBUSY: return 16;
    case EEXIST: return 17;
    case EINVAL: return P2_NET_EINVAL;
    case EMFILE: return P2_NET_EMFILE;
    case ENOSPC: return 28;
    case EPIPE: return P2_NET_EPIPE;
    case ERANGE: return 34;
    case EAGAIN: return P2_NET_EAGAIN;
    case EINPROGRESS: return P2_NET_EINPROGRESS;
    case EALREADY: return P2_NET_EALREADY;
    case ENOTSOCK: return P2_NET_ENOTSOCK;
    case EMSGSIZE: return P2_NET_EMSGSIZE;
    case EPROTOTYPE: return P2_NET_EPROTOTYPE;
    case ENOPROTOOPT: return P2_NET_ENOPROTOOPT;
    case EPROTONOSUPPORT: return P2_NET_EPROTONOSUPPORT;
    case EOPNOTSUPP: return P2_NET_EOPNOTSUPP;
    case EAFNOSUPPORT: return P2_NET_EAFNOSUPPORT;
    case EADDRINUSE: return P2_NET_EADDRINUSE;
    case EADDRNOTAVAIL: return P2_NET_EADDRNOTAVAIL;
    case ENETDOWN: return P2_NET_ENETDOWN;
    case ENETUNREACH: return P2_NET_ENETUNREACH;
    case ECONNABORTED: return P2_NET_ECONNABORTED;
    case ECONNRESET: return P2_NET_ECONNRESET;
    case ENOBUFS: return P2_NET_ENOBUFS;
    case EISCONN: return P2_NET_EISCONN;
    case ENOTCONN: return P2_NET_ENOTCONN;
    case ETIMEDOUT: return P2_NET_ETIMEDOUT;
    case ECONNREFUSED: return P2_NET_ECONNREFUSED;
    case EHOSTUNREACH: return P2_NET_EHOSTUNREACH;
    default: return P2_NET_EIO;
    }
}

/* libSceNet's failure: -1, with the errno readable through sceNetErrnoLoc. */
static uint64_t net_fail(int orbis_errno)
{
    g_net_errno = orbis_errno;
    return (uint64_t)(int64_t)-1;
}

static uint64_t net_fail_host(void)
{
    return net_fail(net_errno_from_host(errno));
}

/* ---- addresses ----------------------------------------------------------- */

/* A guest sockaddr -> a host sockaddr_storage. Returns 0 or a PS4 errno. */
static int to_host_addr(uint64_t guest, uint32_t guest_len, struct sockaddr_storage *out,
                        socklen_t *out_len)
{
    if (!guest || guest_len < 2)
        return guest ? P2_NET_EINVAL : P2_NET_EFAULT;
    if (!p2_hle_guest_pointer(guest, 2))
        return P2_NET_EFAULT;
    uint8_t family = *(const uint8_t *)(uintptr_t)(guest + 1);
    memset(out, 0, sizeof(*out));
    if (family == P2_NET_AF_INET) {
        if (guest_len < P2_NET_SOCKADDR_IN_SIZE || !p2_hle_guest_pointer(guest, P2_NET_SOCKADDR_IN_SIZE))
            return P2_NET_EINVAL;
        p2_net_sockaddr_in in;
        memcpy(&in, (const void *)(uintptr_t)guest, sizeof(in));
        struct sockaddr_in *host = (struct sockaddr_in *)out;
        host->sin_family = AF_INET;
        host->sin_port = in.port;
        memcpy(&host->sin_addr, &in.addr, sizeof(in.addr));
        *out_len = sizeof(*host);
        return 0;
    }
    if (family == P2_NET_AF_INET6) {
        if (guest_len < P2_NET_SOCKADDR_IN6_SIZE || !p2_hle_guest_pointer(guest, P2_NET_SOCKADDR_IN6_SIZE))
            return P2_NET_EINVAL;
        p2_net_sockaddr_in6 in6;
        memcpy(&in6, (const void *)(uintptr_t)guest, sizeof(in6));
        struct sockaddr_in6 *host = (struct sockaddr_in6 *)out;
        host->sin6_family = AF_INET6;
        host->sin6_port = in6.port;
        host->sin6_flowinfo = in6.flowinfo;
        memcpy(&host->sin6_addr, in6.addr, sizeof(in6.addr));
        host->sin6_scope_id = in6.scope_id;
        *out_len = sizeof(*host);
        return 0;
    }
    return P2_NET_EAFNOSUPPORT;
}

/* A host sockaddr -> a guest sockaddr. `out_len` is the guest's u32 in/out value:
 * it is advanced to the guest structure's size, and the structure is truncated to
 * what the caller said it had room for (the API's own contract). */
static void to_guest_addr(const struct sockaddr *in, socklen_t in_len, uint64_t guest,
                          uint64_t guest_len_ptr)
{
    if (!guest || !guest_len_ptr || !p2_hle_guest_pointer(guest_len_ptr, 4))
        return;
    uint32_t room = *(const uint32_t *)(uintptr_t)guest_len_ptr;
    if (in->sa_family == AF_INET && in_len >= (socklen_t)sizeof(struct sockaddr_in)) {
        const struct sockaddr_in *host = (const struct sockaddr_in *)in;
        p2_net_sockaddr_in out;
        memset(&out, 0, sizeof(out));
        out.len = sizeof(out);
        out.family = P2_NET_AF_INET;
        out.port = host->sin_port;
        memcpy(&out.addr, &host->sin_addr, sizeof(out.addr));
        if (p2_hle_guest_writable(guest, room < sizeof(out) ? room : sizeof(out)))
            memcpy((void *)(uintptr_t)guest, &out, room < sizeof(out) ? room : sizeof(out));
        *(uint32_t *)(uintptr_t)guest_len_ptr = sizeof(out);
        return;
    }
    if (in->sa_family == AF_INET6 && in_len >= (socklen_t)sizeof(struct sockaddr_in6)) {
        const struct sockaddr_in6 *host = (const struct sockaddr_in6 *)in;
        p2_net_sockaddr_in6 out;
        memset(&out, 0, sizeof(out));
        out.len = sizeof(out);
        out.family = P2_NET_AF_INET6;
        out.port = host->sin6_port;
        out.flowinfo = host->sin6_flowinfo;
        memcpy(out.addr, &host->sin6_addr, sizeof(out.addr));
        out.scope_id = host->sin6_scope_id;
        if (p2_hle_guest_writable(guest, room < sizeof(out) ? room : sizeof(out)))
            memcpy((void *)(uintptr_t)guest, &out, room < sizeof(out) ? room : sizeof(out));
        *(uint32_t *)(uintptr_t)guest_len_ptr = sizeof(out);
        return;
    }
    *(uint32_t *)(uintptr_t)guest_len_ptr = 0;
}

/* A NUL-terminated guest string into `out`. Returns 0 or a PS4 errno. */
static int guest_string(uint64_t guest, char *out, size_t cap)
{
    if (!guest)
        return P2_NET_EFAULT;
    for (size_t i = 0; i + 1 < cap; i++) {
        if (!p2_hle_guest_pointer(guest + i, 1))
            return P2_NET_EFAULT;
        out[i] = *(const char *)(uintptr_t)(guest + i);
        if (!out[i])
            return 0;
    }
    out[cap - 1] = '\0';
    return 0;
}

/* The host descriptor behind a guest socket id, or -1. */
static int net_host(int fd) { return p2_guest_fd_host(fd); }

static int net_msg_flags(int orbis_flags, int for_send)
{
    int host = 0;
    if (orbis_flags & P2_NET_MSG_PEEK)
        host |= MSG_PEEK;
    if (orbis_flags & P2_NET_MSG_DONTWAIT)
        host |= MSG_DONTWAIT;
    if (!for_send && (orbis_flags & P2_NET_MSG_WAITALL))
        host |= MSG_WAITALL;
#ifdef MSG_NOSIGNAL
    if (for_send)
        host |= MSG_NOSIGNAL;
#else
    (void)for_send;
#endif
    return host;
}

/* ---- libSceNet ----------------------------------------------------------- */

/* sceNetInit(...) -> 0.
 *
 * Observed once per run (guest 0x39dba5) with no argument this port can honour: a
 * console allocates its own network stack memory here. The host stack allocates for
 * itself, so the answer is success and the arguments are recorded, not interpreted.
 */
static uint64_t h_net_init(uint64_t a1, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    if (net_log_here("init"))
        fprintf(stderr, "[net] sceNetInit(0x%llx, 0x%llx, 0x%llx, 0x%llx, 0x%llx) -> 0\n",
                (unsigned long long)a1, (unsigned long long)b, (unsigned long long)c,
                (unsigned long long)d, (unsigned long long)e);
    (void)f;
    g_net_inited = 1;
    return 0;
}

/* sceNetTerm() -> 0. Closing the stack does not close descriptors: the API leaves
 * that to the caller's own sceNetSocketClose calls. */
static uint64_t h_net_term(uint64_t a1, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    (void)a1; (void)b; (void)c; (void)d; (void)e; (void)f;
    g_net_inited = 0;
    return 0;
}

/* sceNetPoolCreate(name, size, flags) -> a pool id > 0, or -1.
 * The pool is the stack's own allocator on a console; ids are handed out and
 * validated so a caller that destroys the wrong one hears about it (Ryty). */
static uint64_t h_net_pool_create(uint64_t name, uint64_t size, uint64_t flags, uint64_t d,
                                  uint64_t e, uint64_t f)
{
    (void)d; (void)e; (void)f;
    if ((int)(int64_t)size <= 0)
        return net_fail(P2_NET_EINVAL);
    int id = -1;
    pthread_mutex_lock(&g_net_lock);
    for (int i = 1; i < P2_NET_POOL_MAX; i++)
        if (!(g_net_pool_busy & (1u << i))) {
            g_net_pool_busy |= 1u << i;
            id = i;
            break;
        }
    pthread_mutex_unlock(&g_net_lock);
    if (net_log_here("pool"))
        fprintf(stderr, "[net] sceNetPoolCreate(size 0x%llx, flags 0x%llx) -> %d\n",
                (unsigned long long)size, (unsigned long long)flags, id);
    if (id < 0)
        return net_fail(P2_NET_ENOMEM);
    (void)name;
    return (uint64_t)id;
}

static uint64_t h_net_pool_destroy(uint64_t pool, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                   uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    int id = (int)(int64_t)pool;
    if (id <= 0 || id >= P2_NET_POOL_MAX || !(g_net_pool_busy & (1u << id)))
        return net_fail(P2_NET_EBADF);
    pthread_mutex_lock(&g_net_lock);
    g_net_pool_busy &= ~(1u << id);
    pthread_mutex_unlock(&g_net_lock);
    return 0;
}

/* sceNetSocket(name, family, type, protocol) -> a guest descriptor, or -1.
 *
 * Observed at guest 0x63f539 with family 2 and type 6 (SOCK_DGRAM_P2P), measured
 * 2026-12-09. The family, type and protocol numbers this title passes are the host's
 * own for INET/INET6 stream and datagram sockets, which is what shadPS4's
 * ToHostSocketKind relies on too.
 *
 * The P2P types are served as plain host sockets. shadPS4 gives them a P2P transport
 * of its own (ToHostSocketKind's `p2p` flag, net_translate.cpp:45-60); this port has
 * no relay, so the socket is an ordinary UDP or TCP one and the guest's virtual port
 * (sockaddr's `vport`) is recorded but not used - traffic goes to the address and
 * port the guest itself names, which is what an unrelayed P2P connection is. Refusing
 * the type instead is a real incompatibility: the guest took the refusal as a failed
 * connection (fd -1), went on to `bind(-1, {port, vport})`, and the engine faulted
 * 18 s later on a freed object (2026-12-09, measured).
 */
static uint64_t h_net_socket(uint64_t name, uint64_t family, uint64_t type, uint64_t protocol,
                             uint64_t e, uint64_t f)
{
    (void)e; (void)f;
    int fam = (int)family, typ = (int)type, proto = (int)protocol;
    int host_family;
    switch (fam) {
    case P2_NET_AF_UNIX: host_family = AF_UNIX; break;
    case P2_NET_AF_INET: host_family = AF_INET; break;
    case P2_NET_AF_INET6: host_family = AF_INET6; break;
    default: return net_fail(P2_NET_EAFNOSUPPORT);
    }
    int host_type, p2p = 0;
    switch (typ) {
    case P2_NET_SOCK_STREAM: host_type = SOCK_STREAM; break;
    case P2_NET_SOCK_DGRAM: host_type = SOCK_DGRAM; break;
    case P2_NET_SOCK_RAW: host_type = SOCK_RAW; break;
    case P2_NET_SOCK_DGRAM_P2P: host_type = SOCK_DGRAM; p2p = 1; break;
    case P2_NET_SOCK_STREAM_P2P: host_type = SOCK_STREAM; p2p = 1; break;
    default: return net_fail(P2_NET_EPROTONOSUPPORT);
    }
    if (!p2p && typ != P2_NET_SOCK_RAW && proto != 0) {
        int natural = typ == P2_NET_SOCK_STREAM ? IPPROTO_TCP : IPPROTO_UDP;
        if (proto != natural)
            return net_fail(P2_NET_EPROTOTYPE);
    }
    char label[64];
    label[0] = '\0';
    if (name)
        (void)guest_string(name, label, sizeof(label));
    int host = socket(host_family, host_type, proto);
    if (host < 0)
        return net_fail_host();
    /* P2P sockets carry the title's fixed virtual port. On the console the title
     * owns that port alone; on this port two instances of the title, or another
     * host program, can hold the same UDP port. Make the socket shareable so the
     * guest's bind succeeds - see h_posix_bind and docs/BOOTLOG.md (po). */
    if (p2p) {
        int one = 1;
        (void)setsockopt(host, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#ifdef SO_REUSEPORT
        (void)setsockopt(host, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
#endif
    }
    int fd = p2_guest_fd_add(host, label[0] ? label : "socket");
    if (fd < 0) {
        close(host);
        return net_fail(P2_NET_EMFILE);
    }
    if (net_log_here("socket"))
        fprintf(stderr, "[net] sceNetSocket(\"%s\", family %d, type %d, protocol %d) -> fd %d\n",
                label, fam, typ, proto, fd);
    return (uint64_t)fd;
}

static uint64_t h_net_socket_close(uint64_t fd, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                   uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    int host = p2_guest_fd_drop((int)(int64_t)fd);
    if (host < 0)
        return net_fail(P2_NET_EBADF);
    shutdown(host, SHUT_RDWR);
    close(host);
    if (net_log_here("close"))
        fprintf(stderr, "[net] sceNetSocketClose(fd %d) -> 0\n", (int)(int64_t)fd);
    return 0;
}

/* sceNetSocketAbort(fd, flags) -> 0. The API stops transfers but keeps the
 * descriptor, so this is a shutdown, not a close. The preservation flags have no
 * host counterpart on a datagram socket; they are recorded, not acted on. */
static uint64_t h_net_socket_abort(uint64_t fd, uint64_t flags, uint64_t c, uint64_t d, uint64_t e,
                                   uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    int host = net_host((int)(int64_t)fd);
    if (host < 0)
        return net_fail(P2_NET_EBADF);
    if (net_log_here("abort"))
        fprintf(stderr, "[net] sceNetSocketAbort(fd %d, flags 0x%llx)\n", (int)(int64_t)fd,
                (unsigned long long)flags);
    shutdown(host, SHUT_RDWR);
    return 0;
}

/* sceNetSetsockopt(fd, level, optname, optval, optlen) -> 0 or -1.
 *
 * Observed twice per run at guest 0x63f561. `level` is SCE_NET_SOL_SOCKET (0xffff)
 * for the options a socket layer sets at startup; its numbers are not the host's,
 * so each one is mapped by name. TCP-level numbers are the host's (TCP_NODELAY 1,
 * TCP_MAXSEG 2), and the IP-level ones are not (PS4 IP_TOS 3 vs the host's 1), so an
 * IP-level option is refused with ENOPROTOOPT instead of being passed through
 * wrong. Every refusal prints the pair it saw.
 */
static uint64_t h_net_setsockopt(uint64_t fd, uint64_t level, uint64_t optname, uint64_t optval,
                                 uint64_t optlen, uint64_t f)
{
    (void)f;
    int host = net_host((int)(int64_t)fd);
    if (host < 0)
        return net_fail(P2_NET_EBADF);
    if (optval && optlen && !p2_hle_guest_pointer(optval, optlen))
        return net_fail(P2_NET_EFAULT);
    int lvl = (int)level, opt = (int)optname;
    int value = 0;
    int have_int = optval && optlen >= 4;
    if (have_int && p2_hle_guest_pointer(optval, 4))
        memcpy(&value, (const void *)(uintptr_t)optval, 4);
    if (net_log_here("setsockopt"))
        fprintf(stderr, "[net] sceNetSetsockopt(fd %d, level 0x%x, optname 0x%x, value %d, len %d)\n",
                (int)(int64_t)fd, lvl, opt, value, (int)optlen);

    if (lvl == P2_NET_SOL_SOCKET) {
        if (opt == P2_NET_SO_NBIO) {
            int flags = fcntl(host, F_GETFL, 0);
            if (flags < 0)
                return net_fail_host();
            int want = value ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
            if (want != flags && fcntl(host, F_SETFL, want) < 0)
                return net_fail_host();
            return 0;
        }
        int host_opt;
        switch (opt) {
        case P2_NET_SO_REUSEADDR: host_opt = SO_REUSEADDR; break;
        case P2_NET_SO_KEEPALIVE: host_opt = SO_KEEPALIVE; break;
        case P2_NET_SO_BROADCAST: host_opt = SO_BROADCAST; break;
        case P2_NET_SO_LINGER: host_opt = SO_LINGER; break;
        case P2_NET_SO_SNDBUF: host_opt = SO_SNDBUF; break;
        case P2_NET_SO_RCVBUF: host_opt = SO_RCVBUF; break;
#ifdef SO_REUSEPORT
        case P2_NET_SO_REUSEPORT: host_opt = SO_REUSEPORT; break;
#endif
        default:
            fprintf(stderr, "[net] sceNetSetsockopt: SOL_SOCKET option 0x%x is not mapped; ENOPROTOOPT\n",
                    opt);
            return net_fail(P2_NET_ENOPROTOOPT);
        }
        if (!optval || optlen < 4)
            return net_fail(P2_NET_EINVAL);
        if (setsockopt(host, SOL_SOCKET, host_opt, &value, sizeof(value)) < 0)
            return net_fail_host();
        return 0;
    }
    if (lvl == IPPROTO_TCP) {
        if (!optval || optlen < 4)
            return net_fail(P2_NET_EINVAL);
        if (opt != TCP_NODELAY && opt != TCP_MAXSEG) {
            fprintf(stderr, "[net] sceNetSetsockopt: TCP option 0x%x is not mapped; ENOPROTOOPT\n", opt);
            return net_fail(P2_NET_ENOPROTOOPT);
        }
        if (setsockopt(host, IPPROTO_TCP, opt, &value, sizeof(value)) < 0)
            return net_fail_host();
        return 0;
    }
    fprintf(stderr, "[net] sceNetSetsockopt: level 0x%x is not mapped; ENOPROTOOPT\n", lvl);
    return net_fail(P2_NET_ENOPROTOOPT);
}

/* sceNetSendto(fd, buf, len, flags, addr, addrlen) -> bytes sent or -1. */
static uint64_t h_net_sendto(uint64_t fd, uint64_t buf, uint64_t len, uint64_t flags, uint64_t addr,
                             uint64_t addrlen)
{
    int host = net_host((int)(int64_t)fd);
    if (host < 0)
        return net_fail(P2_NET_EBADF);
    if (len && !p2_hle_guest_pointer(buf, len))
        return net_fail(P2_NET_EFAULT);
    struct sockaddr_storage to;
    socklen_t to_len = 0;
    if (addr) {
        int e = to_host_addr(addr, (uint32_t)addrlen, &to, &to_len);
        if (e)
            return net_fail(e);
    }
    ssize_t sent = sendto(host, (const void *)(uintptr_t)buf, (size_t)len,
                          net_msg_flags((int)flags, 1),
                          addr ? (const struct sockaddr *)&to : NULL, to_len);
    if (sent < 0)
        return net_fail_host();
    if (net_log_here("sendto"))
        fprintf(stderr, "[net] sceNetSendto(fd %d, %llu byte(s), flags 0x%llx) -> %lld\n",
                (int)(int64_t)fd, (unsigned long long)len, (unsigned long long)flags,
                (long long)sent);
    return (uint64_t)(int64_t)sent;
}

/* sceNetInetNtop(af, src, dst, size) -> dst or NULL. */
static uint64_t h_net_inet_ntop(uint64_t af, uint64_t src, uint64_t dst, uint64_t size, uint64_t e,
                                uint64_t f)
{
    (void)e; (void)f;
    int family;
    size_t src_len;
    if ((int)af == P2_NET_AF_INET) {
        family = AF_INET;
        src_len = 4;
    } else if ((int)af == P2_NET_AF_INET6) {
        family = AF_INET6;
        src_len = 16;
    } else {
        return net_fail(P2_NET_EAFNOSUPPORT);
    }
    if (!src || !p2_hle_guest_pointer(src, src_len))
        return net_fail(P2_NET_EFAULT);
    if (!dst || !size || !p2_hle_guest_writable(dst, size))
        return net_fail(P2_NET_EFAULT);
    char text[64];
    if (!inet_ntop(family, (const void *)(uintptr_t)src, text, sizeof(text)))
        return net_fail_host();
    size_t need = strlen(text) + 1;
    if (need > size)
        return net_fail(28); /* ENOSPC */
    memcpy((void *)(uintptr_t)dst, text, need);
    if (net_log_here("ntop"))
        fprintf(stderr, "[net] sceNetInetNtop(af %d) -> \"%s\"\n", (int)af, text);
    return dst;
}

/* sceNetInetPton(af, src, dst) -> 1 on success, 0 for malformed text, -1 on error. */
static uint64_t h_net_inet_pton(uint64_t af, uint64_t src, uint64_t dst, uint64_t d, uint64_t e,
                                uint64_t f)
{
    (void)d; (void)e; (void)f;
    int family;
    size_t dst_len;
    if ((int)af == P2_NET_AF_INET) {
        family = AF_INET;
        dst_len = 4;
    } else if ((int)af == P2_NET_AF_INET6) {
        family = AF_INET6;
        dst_len = 16;
    } else {
        return net_fail(P2_NET_EAFNOSUPPORT);
    }
    char text[128];
    int e2 = guest_string(src, text, sizeof(text));
    if (e2)
        return net_fail(e2);
    if (!dst || !p2_hle_guest_writable(dst, dst_len))
        return net_fail(P2_NET_EFAULT);
    int r = inet_pton(family, text, (void *)(uintptr_t)dst);
    if (r < 0)
        return net_fail_host();
    if (net_log_here("pton"))
        fprintf(stderr, "[net] sceNetInetPton(af %d, \"%s\") -> %d\n", (int)af, text, r);
    return (uint64_t)r;
}

/* The MAC of the first up, non-loopback link: this machine's address, read from the
 * host. Shared with libnetctl's ETHER_ADDR answer so the two cannot disagree. */
int p2_host_mac(uint8_t mac[6])
{
#if defined(__linux__)
    struct ifaddrs *ifs = NULL;
    if (getifaddrs(&ifs) != 0)
        return 0;
    int found = 0;
    for (struct ifaddrs *i = ifs; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_PACKET)
            continue;
        if (!(i->ifa_flags & IFF_UP) || (i->ifa_flags & IFF_LOOPBACK))
            continue;
        const struct sockaddr_ll *ll = (const struct sockaddr_ll *)i->ifa_addr;
        if (ll->sll_halen != 6)
            continue;
        memcpy(mac, ll->sll_addr, 6);
        found = 1;
        break;
    }
    freeifaddrs(ifs);
    return found;
#else
    (void)mac;
    return 0;
#endif
}

/* sceNetGetMacAddress(addr, flags) -> 0 or -1. The address is this machine's: on a
 * console it is the console's, and inventing one would be a fabricated fact. */
static uint64_t h_net_get_mac(uint64_t addr, uint64_t flags, uint64_t c, uint64_t d, uint64_t e,
                              uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    (void)flags;
    if (!addr || !p2_hle_guest_writable(addr, 6))
        return net_fail(P2_NET_EFAULT);
    uint8_t mac[6];
    if (!p2_host_mac(mac))
        return net_fail(P2_NET_EADDRNOTAVAIL);
    memcpy((void *)(uintptr_t)addr, mac, 6);
    if (net_log_here("mac"))
        fprintf(stderr, "[net] sceNetGetMacAddress -> %02x:%02x:%02x:%02x:%02x:%02x\n", mac[0], mac[1],
                mac[2], mac[3], mac[4], mac[5]);
    return 0;
}

/* sceNetResolverCreate(name, param, flags) -> a resolver id > 0, or -1. */
static uint64_t h_net_resolver_create(uint64_t name, uint64_t param, uint64_t flags, uint64_t d,
                                      uint64_t e, uint64_t f)
{
    (void)name; (void)param; (void)flags; (void)d; (void)e; (void)f;
    int id = -1;
    pthread_mutex_lock(&g_net_lock);
    for (int i = 1; i < P2_NET_RESOLVER_MAX; i++)
        if (!(g_net_resolver_busy & (1u << i))) {
            g_net_resolver_busy |= 1u << i;
            id = i;
            break;
        }
    pthread_mutex_unlock(&g_net_lock);
    if (id < 0)
        return net_fail(P2_NET_ENOMEM);
    return (uint64_t)id;
}

static uint64_t h_net_resolver_destroy(uint64_t id, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                       uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    int i = (int)(int64_t)id;
    if (i <= 0 || i >= P2_NET_RESOLVER_MAX || !(g_net_resolver_busy & (1u << i)))
        return net_fail(P2_NET_EBADF);
    pthread_mutex_lock(&g_net_lock);
    g_net_resolver_busy &= ~(1u << i);
    pthread_mutex_unlock(&g_net_lock);
    return 0;
}

/* sceNetResolverStartNtoa(id, hostname, addr, timeout, retry, flags) -> 0 or -1.
 * A real resolution through the host's resolver, written into the guest's
 * OrbisNetInAddr (one u32, network byte order). No network is a failure, and it is
 * reported as one: EHOSTUNREACH is what the socket layer answers when no address is
 * available. */
static uint64_t h_net_resolver_ntoa(uint64_t id, uint64_t hostname, uint64_t addr, uint64_t timeout,
                                    uint64_t retry, uint64_t flags)
{
    (void)timeout; (void)retry; (void)flags;
    int i = (int)(int64_t)id;
    if (i <= 0 || i >= P2_NET_RESOLVER_MAX || !(g_net_resolver_busy & (1u << i)))
        return net_fail(P2_NET_EBADF);
    char host[256];
    int e = guest_string(hostname, host, sizeof(host));
    if (e)
        return net_fail(e);
    if (!addr || !p2_hle_guest_writable(addr, 4))
        return net_fail(P2_NET_EFAULT);
#if defined(__linux__)
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    struct addrinfo *res = NULL;
    int rc = getaddrinfo(host, NULL, &hints, &res);
    if (rc != 0 || !res) {
        if (net_log_here("ntoa"))
            fprintf(stderr, "[net] sceNetResolverStartNtoa(\"%s\") -> %s\n", host,
                    rc ? gai_strerror(rc) : "no address");
        if (res)
            freeaddrinfo(res);
        return net_fail(P2_NET_EHOSTUNREACH);
    }
    const struct sockaddr_in *in = (const struct sockaddr_in *)res->ai_addr;
    memcpy((void *)(uintptr_t)addr, &in->sin_addr, 4);
    char text[64] = "?";
    inet_ntop(AF_INET, &in->sin_addr, text, sizeof(text));
    freeaddrinfo(res);
    if (net_log_here("ntoa"))
        fprintf(stderr, "[net] sceNetResolverStartNtoa(\"%s\") -> %s\n", host, text);
    return 0;
#else
    return net_fail(P2_NET_EHOSTUNREACH);
#endif
}

/* sceNetErrnoLoc() -> the address of this thread's net errno. */
static uint64_t h_net_errno_loc(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
    return (uint64_t)(uintptr_t)&g_net_errno;
}

/* ---- libScePosix sockets ------------------------------------------------- *
 * These answer -1 on failure, the form the guest's own wrappers test (the (lg)
 * reading of its recvfrom loop: the result is stored and compared with `jle`). */

static uint64_t h_posix_bind(uint64_t fd, uint64_t addr, uint64_t addrlen, uint64_t d, uint64_t e,
                             uint64_t f)
{
    (void)d; (void)e; (void)f;
    int host = net_host((int)(int64_t)fd);
    if (host < 0)
        return (uint64_t)(int64_t)-1;
    struct sockaddr_storage sa;
    socklen_t len = 0;
    if (to_host_addr(addr, (uint32_t)addrlen, &sa, &len))
        return (uint64_t)(int64_t)-1;
    if (bind(host, (const struct sockaddr *)&sa, len) < 0) {
        if (errno == EADDRINUSE) {
            /* The console title owns its UDP port; here another instance or an
             * unrelated host program can hold it. Let a datagram bind complete as
             * it does on the console: share the port (SO_REUSEPORT) or, when the
             * holder does not share it, take an ephemeral host port. A failed bind
             * takes PopNet's startup-failure path, which deletes its wrapper without
             * clearing the global at 0x40c53270 and faults at guest 0x18317
             * (docs/BOOTLOG.md (po)). */
            int type = 0;
            socklen_t type_len = sizeof(type);
            if (getsockopt(host, SOL_SOCKET, SO_TYPE, &type, &type_len) == 0 &&
                type == SOCK_DGRAM) {
                int one = 1;
                (void)setsockopt(host, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#ifdef SO_REUSEPORT
                (void)setsockopt(host, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
#endif
                if (bind(host, (const struct sockaddr *)&sa, len) == 0) {
                    if (net_log_here("bind"))
                        fprintf(stderr, "[net] bind(fd %d) -> 0 (port shared)\n",
                                (int)(int64_t)fd);
                    return 0;
                }
                if (errno == EADDRINUSE) {
                    if (sa.ss_family == AF_INET)
                        ((struct sockaddr_in *)&sa)->sin_port = 0;
                    else if (sa.ss_family == AF_INET6)
                        ((struct sockaddr_in6 *)&sa)->sin6_port = 0;
                    if (bind(host, (const struct sockaddr *)&sa, len) == 0) {
                        if (net_log_here("bind"))
                            fprintf(stderr, "[net] bind(fd %d) -> 0 (ephemeral port)\n",
                                    (int)(int64_t)fd);
                        return 0;
                    }
                }
            }
        }
        if (net_log_here("bind"))
            fprintf(stderr, "[net] bind(fd %d) -> %s\n", (int)(int64_t)fd, strerror(errno));
        return (uint64_t)(int64_t)-1;
    }
    if (net_log_here("bind"))
        fprintf(stderr, "[net] bind(fd %d) -> 0\n", (int)(int64_t)fd);
    return 0;
}

static uint64_t h_posix_connect(uint64_t fd, uint64_t addr, uint64_t addrlen, uint64_t d, uint64_t e,
                                uint64_t f)
{
    (void)d; (void)e; (void)f;
    int host = net_host((int)(int64_t)fd);
    if (host < 0)
        return (uint64_t)(int64_t)-1;
    struct sockaddr_storage sa;
    socklen_t len = 0;
    if (to_host_addr(addr, (uint32_t)addrlen, &sa, &len))
        return (uint64_t)(int64_t)-1;
    if (connect(host, (const struct sockaddr *)&sa, len) < 0)
        return (uint64_t)(int64_t)-1;
    return 0;
}

static uint64_t h_posix_listen(uint64_t fd, uint64_t backlog, uint64_t c, uint64_t d, uint64_t e,
                               uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    int host = net_host((int)(int64_t)fd);
    if (host < 0)
        return (uint64_t)(int64_t)-1;
    if (listen(host, (int)(int64_t)backlog) < 0)
        return (uint64_t)(int64_t)-1;
    return 0;
}

static uint64_t h_posix_accept(uint64_t fd, uint64_t addr, uint64_t addrlen, uint64_t d, uint64_t e,
                               uint64_t f)
{
    (void)d; (void)e; (void)f;
    int host = net_host((int)(int64_t)fd);
    if (host < 0)
        return (uint64_t)(int64_t)-1;
    struct sockaddr_storage sa;
    socklen_t len = sizeof(sa);
    memset(&sa, 0, sizeof(sa));
    int accepted = accept(host, (struct sockaddr *)&sa, &len);
    if (accepted < 0)
        return (uint64_t)(int64_t)-1;
    int guest_fd = p2_guest_fd_add(accepted, "socket accept");
    if (guest_fd < 0) {
        close(accepted);
        return (uint64_t)(int64_t)-1;
    }
    to_guest_addr((const struct sockaddr *)&sa, len, addr, addrlen);
    return (uint64_t)guest_fd;
}

static uint64_t h_posix_getsockname(uint64_t fd, uint64_t addr, uint64_t addrlen, uint64_t d,
                                    uint64_t e, uint64_t f)
{
    (void)d; (void)e; (void)f;
    int host = net_host((int)(int64_t)fd);
    if (host < 0)
        return (uint64_t)(int64_t)-1;
    struct sockaddr_storage sa;
    socklen_t len = sizeof(sa);
    memset(&sa, 0, sizeof(sa));
    if (getsockname(host, (struct sockaddr *)&sa, &len) < 0)
        return (uint64_t)(int64_t)-1;
    to_guest_addr((const struct sockaddr *)&sa, len, addr, addrlen);
    return 0;
}

static uint64_t h_posix_recv(uint64_t fd, uint64_t buf, uint64_t len, uint64_t flags, uint64_t e,
                             uint64_t f)
{
    (void)e; (void)f;
    int host = net_host((int)(int64_t)fd);
    if (host < 0)
        return (uint64_t)(int64_t)-1;
    if (len && !p2_hle_guest_writable(buf, len))
        return (uint64_t)(int64_t)-1;
    ssize_t got = recv(host, (void *)(uintptr_t)buf, (size_t)len, net_msg_flags((int)flags, 0));
    if (got < 0)
        return (uint64_t)(int64_t)-1;
    return (uint64_t)(int64_t)got;
}

static uint64_t h_posix_recvfrom(uint64_t fd, uint64_t buf, uint64_t len, uint64_t flags,
                                 uint64_t addr, uint64_t addrlen)
{
    int host = net_host((int)(int64_t)fd);
    if (host < 0)
        return (uint64_t)(int64_t)-1;
    if (len && !p2_hle_guest_writable(buf, len))
        return (uint64_t)(int64_t)-1;
    struct sockaddr_storage sa;
    socklen_t sa_len = sizeof(sa);
    memset(&sa, 0, sizeof(sa));
    ssize_t got = recvfrom(host, (void *)(uintptr_t)buf, (size_t)len,
                           net_msg_flags((int)flags, 0), (struct sockaddr *)&sa, &sa_len);
    if (got < 0)
        return (uint64_t)(int64_t)-1;
    if (addr)
        to_guest_addr((const struct sockaddr *)&sa, sa_len, addr, addrlen);
    return (uint64_t)(int64_t)got;
}

static uint64_t h_posix_send(uint64_t fd, uint64_t buf, uint64_t len, uint64_t flags, uint64_t e,
                             uint64_t f)
{
    (void)e; (void)f;
    int host = net_host((int)(int64_t)fd);
    if (host < 0)
        return (uint64_t)(int64_t)-1;
    if (len && !p2_hle_guest_pointer(buf, len))
        return (uint64_t)(int64_t)-1;
    ssize_t sent = send(host, (const void *)(uintptr_t)buf, (size_t)len, net_msg_flags((int)flags, 1));
    if (sent < 0)
        return (uint64_t)(int64_t)-1;
    return (uint64_t)(int64_t)sent;
}

static uint64_t h_posix_shutdown(uint64_t fd, uint64_t how, uint64_t c, uint64_t d, uint64_t e,
                                 uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    int host = net_host((int)(int64_t)fd);
    if (host < 0)
        return (uint64_t)(int64_t)-1;
    int mode;
    switch ((int)(int64_t)how) {
    case P2_NET_SHUT_RD: mode = SHUT_RD; break;
    case P2_NET_SHUT_WR: mode = SHUT_WR; break;
    case P2_NET_SHUT_RDWR: mode = SHUT_RDWR; break;
    default: return (uint64_t)(int64_t)-1;
    }
    if (shutdown(host, mode) < 0)
        return (uint64_t)(int64_t)-1;
    return 0;
}

/* select(nfds, readfds, writefds, exceptfds, timeout).
 *
 * The guest's fd_set is 1024 bits (128 bytes) and a bit's position is the guest
 * descriptor, which is not the host's descriptor, so both directions are rebuilt
 * bit by bit instead of being copied. */
static uint64_t h_posix_select(uint64_t nfds, uint64_t readfds, uint64_t writefds, uint64_t exceptfds,
                               uint64_t timeout, uint64_t f)
{
    (void)f;
    int n = (int)(int64_t)nfds;
    if (n < 0 || n > P2_NET_FD_BITS)
        return (uint64_t)(int64_t)-1;
    uint8_t guest_sets[3][P2_NET_FD_SET_BYTES];
    uint64_t guest_ptr[3] = {readfds, writefds, exceptfds};
    fd_set host_sets[3];
    for (int k = 0; k < 3; k++) {
        memset(guest_sets[k], 0, sizeof(guest_sets[k]));
        FD_ZERO(&host_sets[k]);
        if (guest_ptr[k]) {
            if (!p2_hle_guest_pointer(guest_ptr[k], P2_NET_FD_SET_BYTES))
                return (uint64_t)(int64_t)-1;
            memcpy(guest_sets[k], (const void *)(uintptr_t)guest_ptr[k], P2_NET_FD_SET_BYTES);
        }
    }
    int max = 0;
    for (int fd = 0; fd < n; fd++) {
        for (int k = 0; k < 3; k++) {
            if (!guest_ptr[k] || !(guest_sets[k][fd >> 3] & (1u << (fd & 7))))
                continue;
            int host = p2_guest_fd_host(fd);
            if (host < 0)
                continue;
            FD_SET(host, &host_sets[k]);
            if (host >= max)
                max = host + 1;
        }
    }
    struct timeval tv;
    struct timeval *tvp = NULL;
    if (timeout) {
        if (!p2_hle_guest_pointer(timeout, sizeof(tv)))
            return (uint64_t)(int64_t)-1;
        memcpy(&tv, (const void *)(uintptr_t)timeout, sizeof(tv));
        tvp = &tv;
    }
    int ready = select(max, &host_sets[0], &host_sets[1], &host_sets[2], tvp);
    if (ready < 0)
        return (uint64_t)(int64_t)-1;
    for (int k = 0; k < 3; k++) {
        if (!guest_ptr[k])
            continue;
        if (!p2_hle_guest_writable(guest_ptr[k], P2_NET_FD_SET_BYTES))
            return (uint64_t)(int64_t)-1;
        memset(guest_sets[k], 0, sizeof(guest_sets[k]));
        for (int fd = 0; fd < n; fd++) {
            int host = p2_guest_fd_host(fd);
            if (host >= 0 && FD_ISSET(host, &host_sets[k]))
                guest_sets[k][fd >> 3] |= (uint8_t)(1u << (fd & 7));
        }
        memcpy((void *)(uintptr_t)guest_ptr[k], guest_sets[k], P2_NET_FD_SET_BYTES);
    }
    if (timeout && p2_hle_guest_writable(timeout, sizeof(tv)))
        memcpy((void *)(uintptr_t)timeout, &tv, sizeof(tv));
    return (uint64_t)ready;
}

const p2_hle_export p2_hle_libnet[] = {
    /* libSceNet, the sixteen exports this image imports. */
    {"libSceNet", 0x3657AFECB83C9370ull, "sceNetInit", h_net_init},
    {"libSceNet", 0x7131A473AFD30652ull, "sceNetTerm", h_net_term},
    {"libSceNet", 0x76024169E2671A9Aull, "sceNetPoolCreate", h_net_pool_create},
    {"libSceNet", 0x2BB465AD3908FE6Cull, "sceNetPoolDestroy", h_net_pool_destroy},
    {"libSceNet", 0x438A81B8DFDCD193ull, "sceNetSocket", h_net_socket},
    {"libSceNet", 0xE398201336A43C94ull, "sceNetSocketClose", h_net_socket_close},
    {"libSceNet", 0xCC919FF318C59D01ull, "sceNetSocketAbort", h_net_socket_abort},
    {"libSceNet", 0xDA6297D92A6CA3B2ull, "sceNetSetsockopt", h_net_setsockopt},
    {"libSceNet", 0x82F0F582B782BB40ull, "sceNetSendto", h_net_sendto},
    {"libSceNet", 0xF6F036696F821EE0ull, "sceNetInetNtop", h_net_inet_ntop},
    {"libSceNet", 0xF0A729E5DFEAD54Aull, "sceNetInetPton", h_net_inet_pton},
    {"libSceNet", 0xE8E7346CBB0861EDull, "sceNetGetMacAddress", h_net_get_mac},
    {"libSceNet", 0x0B85200C71CFBDDCull, "sceNetResolverCreate", h_net_resolver_create},
    {"libSceNet", 0x9099581F9B8C0162ull, "sceNetResolverDestroy", h_net_resolver_destroy},
    {"libSceNet", 0x35DF7559A5A61B6Cull, "sceNetResolverStartNtoa", h_net_resolver_ntoa},
    {"libSceNet", 0x1D03B09DF3068A94ull, "sceNetErrnoLoc", h_net_errno_loc},
    /* libScePosix, the socket half. */
    {"libScePosix", 0x2AE3A680AA2A09D6ull, "bind", h_posix_bind},
    {"libScePosix", 0x5D52FC4A8DD02549ull, "connect", h_posix_connect},
    {"libScePosix", 0xA719C299A82BB5AAull, "listen", h_posix_listen},
    {"libScePosix", 0xDDEFB822FEC827C5ull, "accept", h_posix_accept},
    {"libScePosix", 0x45E9C8D652F55859ull, "getsockname", h_posix_getsockname},
    {"libScePosix", 0x95493AC2B197C8CCull, "recvfrom", h_posix_recvfrom},
    {"libScePosix", 0x133F318E8F541781ull, "recv", h_posix_recv},
    {"libScePosix", 0x7D939E64838498BCull, "send", h_posix_send},
    {"libScePosix", 0x4D4BA2612DA413CBull, "shutdown", h_posix_shutdown},
    {"libScePosix", 0x4FC7C447EB481A09ull, "select", h_posix_select},
    {NULL, 0, NULL, NULL}};
