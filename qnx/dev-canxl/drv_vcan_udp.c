/*
 * vcan-udp: virtual CAN CC/FD/XL bus over UDP.
 *
 * Every datagram carries one frame: 4-byte magic "CXL2" + wire frame (see
 * canxl.h).  Peers are configured statically (peer=ip[:port]) and/or learned
 * from incoming datagrams.  The node acts as the bus hub: a frame received
 * from one peer is forwarded to all other peers, and frames sent by local
 * clients go to all peers, so every participant sees every frame like on a
 * real shared bus.
 *
 * Options: port=<n>        UDP listen port (default 29536)
 *          bind=<ip>       local address (default any)
 *          peer=<ip[:port]> static peer, repeatable
 *          learn=0|1       learn peers from received datagrams (default 1)
 *          timeout=<s>     forget learned peers after s seconds idle (default 300)
 *          hub=0|1         forward between peers (default 1)
 *          types=cc+fd+xl  frame types the emulated controller supports
 *          rcvbuf=<bytes>  socket receive buffer (default 8 MiB; raise
 *                          kern.ipc.maxsockbuf to allow it)
 *
 * A datagram holding only the magic is a keepalive: it registers the sender
 * as a peer (listen-only participants) without putting a frame on the bus.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "cxl_driver.h"

#define MAX_PEERS 16
#define DGRAM_MAX (4 + CXL_WIRE_HDR_SIZE + CXL_XL_MAX_DLEN)

struct peer {
    struct sockaddr_in addr;
    uint64_t last_seen_ns;
    int is_static;
};

struct vcan {
    const struct cxl_host *host;
    int sock;
    struct sockaddr_in local;
    int learn, hub;
    uint64_t timeout_ns;
    uint32_t caps;
    uint32_t mode;
    int rcvbuf;

    pthread_mutex_t lock;
    struct peer peers[MAX_PEERS];
    unsigned npeers;

    pthread_t thr;
    volatile int run;
    uint8_t txbuf[DGRAM_MAX];
};

static int same_addr(const struct sockaddr_in *a, const struct sockaddr_in *b)
{
    return a->sin_addr.s_addr == b->sin_addr.s_addr && a->sin_port == b->sin_port;
}

static int parse_addr(const char *s, uint16_t defport, struct sockaddr_in *out)
{
    char ip[64];
    const char *colon = strchr(s, ':');
    size_t n = colon ? (size_t)(colon - s) : strlen(s);
    if (n >= sizeof(ip)) {
        return EINVAL;
    }
    memcpy(ip, s, n);
    ip[n] = '\0';
    memset(out, 0, sizeof(*out));
    out->sin_family = AF_INET;
    out->sin_len = sizeof(*out);
    out->sin_port = htons(colon ? (uint16_t)strtoul(colon + 1, NULL, 0) : defport);
    return inet_pton(AF_INET, ip, &out->sin_addr) == 1 ? 0 : EINVAL;
}

static void add_peer(struct vcan *v, const struct sockaddr_in *a, int is_static, uint64_t now)
{
    for (unsigned i = 0; i < v->npeers; i++) {
        if (same_addr(&v->peers[i].addr, a)) {
            v->peers[i].last_seen_ns = now;
            return;
        }
    }
    if (v->npeers == MAX_PEERS) {
        /* replace the oldest learned peer */
        unsigned victim = MAX_PEERS;
        for (unsigned i = 0; i < v->npeers; i++) {
            if (!v->peers[i].is_static &&
                (victim == MAX_PEERS || v->peers[i].last_seen_ns < v->peers[victim].last_seen_ns)) {
                victim = i;
            }
        }
        if (victim == MAX_PEERS) {
            return;
        }
        v->peers[victim] = v->peers[--v->npeers];
    }
    v->peers[v->npeers++] = (struct peer){.addr = *a, .last_seen_ns = now, .is_static = is_static};
    char ip[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &a->sin_addr, ip, sizeof(ip));
    v->host->log(CXL_LOG_INFO, "vcan-udp: peer %s:%u %s", ip, ntohs(a->sin_port), is_static ? "(static)" : "joined");
}

static void expire_peers(struct vcan *v, uint64_t now)
{
    for (unsigned i = 0; i < v->npeers;) {
        if (!v->peers[i].is_static && now - v->peers[i].last_seen_ns > v->timeout_ns) {
            v->peers[i] = v->peers[--v->npeers];
        } else {
            i++;
        }
    }
}

/* Send a datagram to all peers except 'skip'.  Caller holds v->lock. */
static void fanout(struct vcan *v, const uint8_t *buf, size_t n, const struct sockaddr_in *skip)
{
    for (unsigned i = 0; i < v->npeers; i++) {
        if (skip && same_addr(&v->peers[i].addr, skip)) {
            continue;
        }
        sendto(v->sock, buf, n, 0, (const struct sockaddr *)&v->peers[i].addr, sizeof(v->peers[i].addr));
    }
}

static void *rx_thread(void *arg)
{
    struct vcan *v = arg;
    static uint8_t buf[DGRAM_MAX + 64];
    static struct cxl_frame f;

    pthread_setname_np(0, "vcan-udp-rx");
    while (v->run) {
        struct sockaddr_in from;
        socklen_t flen = sizeof(from);
        ssize_t n = recvfrom(v->sock, buf, sizeof(buf), 0, (struct sockaddr *)&from, &flen);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (v->run) {
                v->host->log(CXL_LOG_ERR, "vcan-udp: recvfrom: %s", strerror(errno));
            }
            break;
        }
        uint32_t magic;
        if (n < 4 || (memcpy(&magic, buf, 4), ntohl(magic) != CXL_VCAN_MAGIC)) {
            continue;
        }
        uint64_t now = cxl_now_ns();
        if (n == 4) {
            /* keepalive: lets a listen-only peer join the bus without sending frames */
            if (v->learn) {
                pthread_mutex_lock(&v->lock);
                add_peer(v, &from, 0, now);
                pthread_mutex_unlock(&v->lock);
            }
            continue;
        }
        if (!cxl_wire_decode(buf + 4, (size_t)n - 4, &f)) {
            v->host->bus_error(v->host->ctx, 1);
            continue;
        }
        pthread_mutex_lock(&v->lock);
        if (v->learn) {
            add_peer(v, &from, 0, now);
        }
        if (v->hub) {
            fanout(v, buf, (size_t)n, &from);
        }
        pthread_mutex_unlock(&v->lock);

        if (!(v->caps & (1u << f.type))) {
            /* A controller without FD/XL support sees a protocol violation. */
            v->host->bus_error(v->host->ctx, 2);
            continue;
        }
        f.ts_ns = 0; /* sender's clock is meaningless here; the core stamps it */
        v->host->rx(v->host->ctx, &f);
    }
    return NULL;
}

static int vcan_init(void **priv, const struct cxl_host *host, const char *opts, uint32_t *caps)
{
    struct vcan *v = calloc(1, sizeof(*v));
    char key[32], val[128];
    uint16_t port = CXL_VCAN_PORT;
    int rc;

    if (!v) {
        return ENOMEM;
    }
    v->host = host;
    v->learn = 1;
    v->hub = 1;
    v->timeout_ns = 300ull * 1000000000ull;
    v->caps = *caps;
    v->rcvbuf = 8 << 20;
    pthread_mutex_init(&v->lock, NULL);
    memset(&v->local, 0, sizeof(v->local));
    v->local.sin_family = AF_INET;
    v->local.sin_len = sizeof(v->local);
    v->local.sin_addr.s_addr = htonl(INADDR_ANY);

    /* first pass: port (static peers default to it) */
    for (const char *cur = opts; cxl_opt_next(&cur, key, sizeof(key), val, sizeof(val));) {
        if (!strcmp(key, "port")) {
            port = (uint16_t)strtoul(val, NULL, 0);
        }
    }
    v->local.sin_port = htons(port);

    for (const char *cur = opts; cxl_opt_next(&cur, key, sizeof(key), val, sizeof(val));) {
        if (!strcmp(key, "port")) {
            continue;
        } else if (!strcmp(key, "bind")) {
            if (inet_pton(AF_INET, val, &v->local.sin_addr) != 1) {
                goto bad;
            }
        } else if (!strcmp(key, "peer")) {
            struct sockaddr_in a;
            if (parse_addr(val, port, &a) != 0) {
                goto bad;
            }
            add_peer(v, &a, 1, 0);
        } else if (!strcmp(key, "learn")) {
            v->learn = atoi(val);
        } else if (!strcmp(key, "hub")) {
            v->hub = atoi(val);
        } else if (!strcmp(key, "timeout")) {
            v->timeout_ns = strtoull(val, NULL, 0) * 1000000000ull;
        } else if (!strcmp(key, "rcvbuf")) {
            v->rcvbuf = (int)strtoul(val, NULL, 0);
        } else if (!strcmp(key, "types")) {
            v->caps &= ~(CXL_CAP_CC | CXL_CAP_FD | CXL_CAP_XL);
            if (strstr(val, "cc")) v->caps |= CXL_CAP_CC;
            if (strstr(val, "fd")) v->caps |= CXL_CAP_FD;
            if (strstr(val, "xl")) v->caps |= CXL_CAP_XL;
        } else {
            host->log(CXL_LOG_ERR, "vcan-udp: unknown option '%s'", key);
            goto bad;
        }
    }

    v->sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (v->sock < 0) {
        rc = errno;
        free(v);
        return rc;
    }
    int one = 1, bufsz = 1 << 20;
    setsockopt(v->sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    setsockopt(v->sock, SOL_SOCKET, SO_SNDBUF, &bufsz, sizeof(bufsz));
    /* The virtual bus has no flow control: a deep receive buffer absorbs bursts.
     * Fall back to smaller sizes if kern.ipc.maxsockbuf does not allow it. */
    for (bufsz = v->rcvbuf; bufsz >= 65536; bufsz /= 2) {
        if (setsockopt(v->sock, SOL_SOCKET, SO_RCVBUF, &bufsz, sizeof(bufsz)) == 0) {
            break;
        }
    }
    if (bufsz < v->rcvbuf) {
        host->log(CXL_LOG_WARN, "vcan-udp: receive buffer limited to %d bytes (kern.ipc.maxsockbuf)", bufsz);
    }
    if (bind(v->sock, (struct sockaddr *)&v->local, sizeof(v->local)) < 0) {
        rc = errno;
        host->log(CXL_LOG_ERR, "vcan-udp: bind port %u: %s", port, strerror(rc));
        close(v->sock);
        free(v);
        return rc;
    }
    *caps = v->caps;
    *priv = v;
    host->log(CXL_LOG_INFO, "vcan-udp: listening on UDP port %u, rcvbuf %d", port, bufsz);
    return 0;

bad:
    free(v);
    return EINVAL;
}

static int vcan_start(void *priv)
{
    struct vcan *v = priv;
    v->run = 1;
    return pthread_create(&v->thr, NULL, rx_thread, v);
}

static void vcan_stop(void *priv)
{
    struct vcan *v = priv;
    v->run = 0;
    shutdown(v->sock, SHUT_RDWR);
    pthread_join(v->thr, NULL);
}

static void vcan_fini(void *priv)
{
    struct vcan *v = priv;
    close(v->sock);
    free(v);
}

static int vcan_send(void *priv, const struct cxl_frame *f)
{
    struct vcan *v = priv;

    if (v->mode & CXL_MODE_LOOPBACK) {
        v->host->rx(v->host->ctx, f); /* internal loopback: frame never reaches the bus */
        return 0;
    }
    uint32_t magic = htonl(CXL_VCAN_MAGIC);
    memcpy(v->txbuf, &magic, 4);
    size_t n = cxl_wire_encode(f, v->txbuf + 4, sizeof(v->txbuf) - 4);
    if (!n) {
        return EMSGSIZE;
    }
    pthread_mutex_lock(&v->lock);
    expire_peers(v, cxl_now_ns());
    fanout(v, v->txbuf, n + 4, NULL);
    pthread_mutex_unlock(&v->lock);
    return 0;
}

static int vcan_set_bittiming(void *priv, const struct cxl_bittiming *bt)
{
    (void)priv;
    /* Virtual bus: accept anything sane, nothing to program. */
    if (bt->nominal.bitrate > 1000000 || bt->fd_data.bitrate > 12000000 || bt->xl_data.bitrate > 20000000) {
        return EINVAL;
    }
    return 0;
}

static int vcan_set_mode(void *priv, uint32_t mode)
{
    struct vcan *v = priv;
    v->mode = mode;
    return 0;
}

const struct cxl_driver_ops cxl_drv_vcan_udp = {
    .name = "vcan-udp",
    .help = "virtual CC/FD/XL bus over UDP: port=,bind=,peer=ip[:port],learn=,hub=,timeout=,types=cc+fd+xl,rcvbuf=",
    .caps = CXL_CAP_CC | CXL_CAP_FD | CXL_CAP_XL | CXL_CAP_LOOPBACK | CXL_CAP_LISTEN | CXL_CAP_BITTIMING |
            CXL_CAP_VIRTUAL,
    .init = vcan_init,
    .start = vcan_start,
    .stop = vcan_stop,
    .fini = vcan_fini,
    .send = vcan_send,
    .set_bittiming = vcan_set_bittiming,
    .set_mode = vcan_set_mode,
};
