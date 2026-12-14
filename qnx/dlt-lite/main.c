/*
 * dlt-lite - minimal DLT collector for QNX.
 *
 *   applications --UDP 127.0.0.1:3491--> dlt-lite --TCP :3490--> dlt-viewer / dlt-receive
 *                                             \--> /data/var/log/canxl.dlt (optional, .dlt file)
 *
 * Applications (dev-canxl, can-consumer, ...) build complete DLT messages with
 * lib/dlt.c.  dlt-lite fans them out to every connected TCP client, keeps a
 * replay history for clients that connect later (the frame trace in its own ring,
 * so heavy traffic does not evict the boot and control-plane logs),
 * and optionally writes a DLT storage file that dlt-viewer can open.
 *
 * It runs at a low priority on purpose: tracing must never delay the CAN path.
 * Slow clients lose messages (counted) instead of applying back-pressure.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <canxl/canxl.h>
#include <canxl/dlt.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#define MAX_CLIENTS 8
#define RING_LEN    4096u /* per history: frame trace, and everything else */

struct rmsg {
    uint64_t seq;
    uint16_t len;
    uint8_t data[];
};

/* Replay history. The frame trace (context FRM) has its own ring so that heavy traffic cannot push
 * the boot and control-plane logs out of what a late viewer sees. */
struct ring {
    struct rmsg *m[RING_LEN];
    unsigned head, count;
};

static struct {
    int udp, tcp;
    int clients[MAX_CLIENTS];
    struct ring logs, trace;
    uint64_t seq;
    FILE *file;
    const char *file_path;
    long file_max;
    uint64_t rx, tx_drops, file_bytes;
    int verbose;
    volatile sig_atomic_t quit;
} g;

static void on_signal(int s) { (void)s; g.quit = 1; }

/* Context id of a DLT message with an extended header, or NULL. */
static const uint8_t *msg_ctid(const uint8_t *msg, size_t n)
{
    if (n < 4 || !(msg[0] & DLT_HTYP_UEH)) {
        return NULL;
    }
    size_t off = 4;
    off += (msg[0] & DLT_HTYP_WEID) ? 4 : 0;
    off += (msg[0] & DLT_HTYP_WSID) ? 4 : 0;
    off += (msg[0] & DLT_HTYP_WTMS) ? 4 : 0;
    /* extended header: msin, noar, apid[4], ctid[4] */
    return off + 10 <= n ? msg + off + 6 : NULL;
}

static void ring_push(const uint8_t *msg, size_t n)
{
    const uint8_t *ctid = msg_ctid(msg, n);
    struct ring *q = (ctid && memcmp(ctid, "FRM", 4) == 0) ? &g.trace : &g.logs;
    struct rmsg *r = malloc(sizeof(*r) + n);
    if (!r) {
        return;
    }
    r->seq = g.seq++;
    r->len = (uint16_t)n;
    memcpy(r->data, msg, n);
    if (q->count == RING_LEN) {
        free(q->m[q->head]);
        q->head = (q->head + 1) % RING_LEN;
        q->count--;
    }
    q->m[(q->head + q->count) % RING_LEN] = r;
    q->count++;
}

static void drop_client(int i)
{
    close(g.clients[i]);
    g.clients[i] = -1;
}

static void send_client(int i, const uint8_t *msg, size_t n)
{
    ssize_t w = send(g.clients[i], msg, n, MSG_DONTWAIT | MSG_NOSIGNAL);
    if (w == (ssize_t)n) {
        return;
    }
    if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        g.tx_drops++; /* slow client: drop, never block */
        return;
    }
    if (w >= 0) {
        /* partial write would desynchronise the stream: finish it blocking-ish */
        size_t off = (size_t)w;
        for (int tries = 0; off < n && tries < 100; tries++) {
            w = send(g.clients[i], msg + off, n - off, MSG_NOSIGNAL);
            if (w <= 0) {
                break;
            }
            off += (size_t)w;
        }
        if (off == n) {
            return;
        }
    }
    drop_client(i);
}

static void file_write(const uint8_t *msg, size_t n)
{
    if (!g.file) {
        return;
    }
    if (g.file_max && g.file_bytes + n > (uint64_t)g.file_max) {
        /* simple rotation: keep one previous file */
        char old[256];
        fclose(g.file);
        snprintf(old, sizeof(old), "%s.1", g.file_path);
        rename(g.file_path, old);
        g.file = fopen(g.file_path, "wb");
        g.file_bytes = 0;
        if (!g.file) {
            return;
        }
    }
    struct timeval tv;
    gettimeofday(&tv, NULL);
    uint8_t sh[CXL_DLT_STORAGE_HDR_SIZE];
    /* ECU id of the message itself (offset 4 of the standard header) */
    char ecu[5] = {0};
    if (n >= 8 && (msg[0] & DLT_HTYP_WEID)) {
        memcpy(ecu, msg + 4, 4);
    }
    cxl_dlt_storage_hdr(sh, (uint32_t)tv.tv_sec, (uint32_t)tv.tv_usec, ecu);
    fwrite(sh, 1, sizeof(sh), g.file);
    fwrite(msg, 1, n, g.file);
    fflush(g.file);
    g.file_bytes += sizeof(sh) + n;
}

static void dispatch(const uint8_t *msg, size_t n)
{
    g.rx++;
    ring_push(msg, n);
    file_write(msg, n);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (g.clients[i] >= 0) {
            send_client(i, msg, n);
        }
    }
}

/* own messages (apid DLTL) */
static void self_log(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void self_log(int level, const char *fmt, ...)
{
    static uint8_t mcnt;
    struct cxl_dlt_msg m;
    char text[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    if (g.verbose) {
        fprintf(stderr, "dlt-lite: %s\n", text);
    }
    cxl_dlt_msg_init(&m, level);
    cxl_dlt_add_str(&m, text);
    size_t n = cxl_dlt_msg_finish(&m, mcnt++, CXL_DLT_ECU_ID, (uint32_t)getpid(),
                                  (uint32_t)(cxl_now_ns() / 100000ull), "DLTL", "MAIN");
    dispatch(m.buf, n);
}

static int valid_dlt(const uint8_t *b, size_t n)
{
    if (n < 4) {
        return 0;
    }
    uint16_t len = (uint16_t)((b[2] << 8) | b[3]);
    return (b[0] & 0xE0u) == DLT_HTYP_VER1 && len == n;
}

static void accept_client(void)
{
    struct sockaddr_in a;
    socklen_t al = sizeof(a);
    int c = accept(g.tcp, (struct sockaddr *)&a, &al);
    if (c < 0) {
        return;
    }
    int slot = -1;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (g.clients[i] < 0) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        close(c);
        return;
    }
    int one = 1, sndbuf = 1 << 20;
    setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    setsockopt(c, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
    g.clients[slot] = c;
    char ip[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &a.sin_addr, ip, sizeof(ip));
    /* replay the history first so a late viewer still sees the boot log: both rings, merged back
     * into arrival order */
    unsigned il = 0, it = 0;
    while ((il < g.logs.count || it < g.trace.count) && g.clients[slot] >= 0) {
        struct rmsg *l = il < g.logs.count ? g.logs.m[(g.logs.head + il) % RING_LEN] : NULL;
        struct rmsg *t = it < g.trace.count ? g.trace.m[(g.trace.head + it) % RING_LEN] : NULL;
        struct rmsg *r;
        if (l && (!t || l->seq < t->seq)) {
            r = l;
            il++;
        } else {
            r = t;
            it++;
        }
        send_client(slot, r->data, r->len);
    }
    self_log(CXL_DLT_INFO, "client %s:%u connected (slot %d, replayed %u log + %u trace messages)", ip,
             ntohs(a.sin_port), slot, g.logs.count, g.trace.count);
}

static void set_prio(int prio)
{
    struct sched_param sp = {.sched_priority = prio};
    pthread_setschedparam(pthread_self(), SCHED_RR, &sp);
}

int main(int argc, char **argv)
{
    int opt, prio = 8;
    uint16_t port = CXL_DLT_TCP_PORT;
    g.file_max = 16L << 20;
    while ((opt = getopt(argc, argv, "p:f:m:P:vh")) != -1) {
        switch (opt) {
        case 'p': port = (uint16_t)strtoul(optarg, NULL, 0); break;
        case 'f': g.file_path = optarg; break;
        case 'm': g.file_max = strtol(optarg, NULL, 0) << 20; break;
        case 'P': prio = atoi(optarg); break;
        case 'v': g.verbose++; break;
        default:
            fprintf(stderr,
                    "usage: %s [-p tcp_port] [-f file.dlt] [-m max_MiB] [-P prio] [-v]\n"
                    "  collects DLT messages on UDP 127.0.0.1:%u, serves them on TCP (default %u)\n",
                    argv[0], CXL_DLT_LOCAL_PORT, CXL_DLT_TCP_PORT);
            return opt == 'h' ? 0 : 1;
        }
    }
    for (int i = 0; i < MAX_CLIENTS; i++) {
        g.clients[i] = -1;
    }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);
    set_prio(prio);

    g.udp = socket(AF_INET, SOCK_DGRAM, 0);
    int one = 1, rcv = 4 << 20;
    setsockopt(g.udp, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof(rcv));
    struct sockaddr_in ua = {.sin_family = AF_INET, .sin_port = htons(CXL_DLT_LOCAL_PORT),
                             .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
#ifdef __QNXNTO__
    ua.sin_len = sizeof(ua);
#endif
    if (bind(g.udp, (struct sockaddr *)&ua, sizeof(ua)) < 0) {
        fprintf(stderr, "dlt-lite: bind udp %u: %s\n", CXL_DLT_LOCAL_PORT, strerror(errno));
        return 1;
    }

    g.tcp = socket(AF_INET, SOCK_STREAM, 0);
    setsockopt(g.tcp, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in ta = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_ANY)};
#ifdef __QNXNTO__
    ta.sin_len = sizeof(ta);
#endif
    if (bind(g.tcp, (struct sockaddr *)&ta, sizeof(ta)) < 0 || listen(g.tcp, 4) < 0) {
        fprintf(stderr, "dlt-lite: listen tcp %u: %s\n", port, strerror(errno));
        return 1;
    }
    if (g.file_path) {
        g.file = fopen(g.file_path, "wb");
        if (!g.file) {
            fprintf(stderr, "dlt-lite: %s: %s\n", g.file_path, strerror(errno));
        }
    }
    self_log(CXL_DLT_INFO, "dlt-lite up: TCP %u, ingest udp 127.0.0.1:%u%s%s", port, CXL_DLT_LOCAL_PORT,
             g.file ? ", file " : "", g.file ? g.file_path : "");

    static uint8_t buf[65536];
    uint64_t last_stat = cxl_now_ns(), last_drops = 0;
    while (!g.quit) {
        struct pollfd pfd[2 + MAX_CLIENTS];
        int n = 0;
        pfd[n++] = (struct pollfd){.fd = g.udp, .events = POLLIN};
        pfd[n++] = (struct pollfd){.fd = g.tcp, .events = POLLIN};
        for (int i = 0; i < MAX_CLIENTS; i++) {
            pfd[n++] = (struct pollfd){.fd = g.clients[i], .events = POLLIN};
        }
        if (poll(pfd, (nfds_t)n, 1000) < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (pfd[0].revents & POLLIN) {
            for (int k = 0; k < 256; k++) {
                ssize_t r = recv(g.udp, buf, sizeof(buf), MSG_DONTWAIT);
                if (r <= 0) {
                    break;
                }
                if (valid_dlt(buf, (size_t)r)) {
                    dispatch(buf, (size_t)r);
                }
            }
        }
        if (pfd[1].revents & POLLIN) {
            accept_client();
        }
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (g.clients[i] >= 0 && (pfd[2 + i].revents & (POLLIN | POLLHUP | POLLERR))) {
                /* control requests from the viewer are read and ignored */
                ssize_t r = recv(g.clients[i], buf, sizeof(buf), MSG_DONTWAIT);
                if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
                    drop_client(i);
                    self_log(CXL_DLT_INFO, "client in slot %d disconnected", i);
                }
            }
        }
        uint64_t now = cxl_now_ns();
        if (now - last_stat > 30000000000ull && g.tx_drops != last_drops) {
            last_stat = now;
            last_drops = g.tx_drops;
            self_log(CXL_DLT_WARN, "%llu messages so far, %llu dropped for slow clients",
                     (unsigned long long)g.rx, (unsigned long long)g.tx_drops);
        }
    }
    if (g.file) {
        fclose(g.file);
    }
    return 0;
}
