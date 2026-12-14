/*
 * dev-canxl - CAN CC / CAN FD / CAN XL resource manager for QNX 8.
 *
 * Exposes /dev/canxlN.  Every open() is an independent client with its own
 * receive queue, acceptance filters and statistics (SocketCAN-like
 * semantics): a frame received from the bus is delivered to every client
 * whose filters accept it, and a frame written by one client is sent on the
 * bus and also delivered to the other local clients (flag CXL_F_TX).
 *
 * Threading: the resource manager runs single-threaded, so all client/queue
 * state is touched by the dispatch thread only.  Drivers deliver received
 * frames from their own threads into an inbound FIFO and kick the dispatch
 * thread with a pulse.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct cxl_ocb;
#define IOFUNC_OCB_T struct cxl_ocb
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>

#include "cxl_driver.h"
#include <canxl/dlt.h>

#define DEFAULT_RXQ_LEN 512u
#define MAX_RXQ_LEN     65536u
#define INQ_LEN         8192u   /* driver -> dispatch FIFO */

/* A received or transmitted frame shared (ref-counted) by client queues. */
struct qframe {
    uint32_t refs;
    struct cxl_frame f; /* allocated only up to data[len] */
};

struct qent {
    struct qframe *qf;
    uint8_t xflags; /* CXL_F_TX / CXL_F_ECHO for this recipient */
};

typedef struct cxl_ocb {
    iofunc_ocb_t hdr;
    struct cxl_ocb *next, *prev;

    struct qent *q;
    unsigned qcap, qhead, qcount;

    struct cxl_filter_set filt;
    uint32_t recv_own;

    int     rd_pending;
    rcvid_t rd_rcvid;
    size_t  rd_nbytes;

    iofunc_notify_t notify[3];
    struct cxl_stats st;
} cxl_ocb_t;

static struct {
    const char *name;
    int verbose;

    const struct cxl_driver_ops *drv;
    void *drv_priv;
    const struct cxl_xcvr_ops *xcvr;
    void *xcvr_priv;
    struct cxl_host host;

    struct cxl_dev_info info;
    struct cxl_stats st;
    unsigned default_qlen;

    cxl_ocb_t *clients;

    /* inbound FIFO from driver threads */
    pthread_mutex_t in_lock;
    struct qframe *inq[INQ_LEN];
    unsigned in_head, in_count;
    int pulse_pending;
    int pulse_coid;
    int pulse_code;
    volatile uint64_t in_dropped;
} g = {
    .name = "canxl0",
    .default_qlen = DEFAULT_RXQ_LEN,
    .in_lock = PTHREAD_MUTEX_INITIALIZER,
};

/* stderr honours -v; DLT (apid CXLD, context DRV) gets ERR/WRN/INF, DBG only with -vv */
static void logmsg(int level, const char *fmt, ...)
{
    static const char *const lvl[] = {"ERR", "WRN", "INF", "DBG"};
    static const int dlt_lvl[] = {CXL_DLT_ERROR, CXL_DLT_WARN, CXL_DLT_INFO, CXL_DLT_DEBUG};
    int to_stderr = level <= g.verbose + CXL_LOG_WARN;
    int to_dlt = (level <= CXL_LOG_INFO || to_stderr) && cxl_dlt_enabled(dlt_lvl[level & 3]);
    if (!to_stderr && !to_dlt) {
        return;
    }
    char text[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    if (to_stderr) {
        fprintf(stderr, "dev-canxl[%s] %s: %s\n", g.name, lvl[level & 3], text);
    }
    if (to_dlt) {
        struct cxl_dlt_msg m;
        cxl_dlt_begin(&m, dlt_lvl[level & 3]);
        cxl_dlt_add_str(&m, g.name);
        cxl_dlt_add_str(&m, text);
        cxl_dlt_send(&m, "DRV");
    }
}

/* ------------------------------------------------------------ frames ---- */

static struct qframe *qframe_new(const struct cxl_frame *f)
{
    struct qframe *qf = malloc(offsetof(struct qframe, f) + CXL_HDR_SIZE + f->len);
    if (qf) {
        qf->refs = 1;
        memcpy(&qf->f, f, CXL_HDR_SIZE + f->len);
    }
    return qf;
}

static void qframe_unref(struct qframe *qf)
{
    if (qf && --qf->refs == 0) {
        free(qf);
    }
}

static int filter_match(const cxl_ocb_t *c, const struct cxl_frame *f)
{
    if (c->filt.count == 0) {
        return 1;
    }
    for (unsigned i = 0; i < c->filt.count; i++) {
        const struct cxl_filter *flt = &c->filt.f[i];
        if (flt->types && !(flt->types & (1u << f->type))) {
            continue;
        }
        if ((f->id & flt->mask) != (flt->id & flt->mask)) {
            continue;
        }
        if (flt->vcid_en && (f->type != CXL_TYPE_XL || f->vcid != flt->vcid)) {
            continue;
        }
        return 1;
    }
    return 0;
}

static void count_rx(struct cxl_stats *st, const struct cxl_frame *f)
{
    st->rx_frames[f->type < CXL_TYPE_COUNT ? f->type : 0]++;
    st->rx_bytes += f->len;
}

/* Reply one frame to a blocked/just-arrived read. */
static void reply_frame(rcvid_t rcvid, size_t nbytes, const struct qframe *qf, uint8_t xflags)
{
    struct cxl_frame hdr;
    iov_t iov[2];
    size_t dlen = qf->f.len;

    memcpy(&hdr, &qf->f, CXL_HDR_SIZE);
    hdr.flags |= xflags;
    if (nbytes < CXL_HDR_SIZE + dlen) {
        dlen = nbytes > CXL_HDR_SIZE ? nbytes - CXL_HDR_SIZE : 0; /* datagram semantics: truncate */
    }
    SETIOV(&iov[0], &hdr, CXL_HDR_SIZE);
    SETIOV(&iov[1], (void *)qf->f.data, dlen);
    MsgReplyv(rcvid, (long)(CXL_HDR_SIZE + dlen), iov, 2);
}

/* Deliver one frame to all matching clients.  origin = sending client or NULL (bus). */
static void deliver(struct qframe *qf, const cxl_ocb_t *origin)
{
    for (cxl_ocb_t *c = g.clients; c; c = c->next) {
        uint8_t xflags = 0;
        if (origin) {
            if (c == origin && !c->recv_own) {
                continue;
            }
            xflags = CXL_F_TX | (c == origin ? CXL_F_ECHO : 0);
        }
        if (!filter_match(c, &qf->f)) {
            continue;
        }
        count_rx(&c->st, &qf->f);

        if (c->rd_pending) {
            c->rd_pending = 0;
            reply_frame(c->rd_rcvid, c->rd_nbytes, qf, xflags);
            continue;
        }
        if (c->qcount == c->qcap) {
            c->st.rx_dropped++;
            g.st.rx_dropped++;
            continue;
        }
        struct qent *e = &c->q[(c->qhead + c->qcount) % c->qcap];
        e->qf = qf;
        e->xflags = xflags;
        qf->refs++;
        c->qcount++;
        if (IOFUNC_NOTIFY_INPUT_CHECK(c->notify, (int)c->qcount, 0)) {
            iofunc_notify_trigger(c->notify, (int)c->qcount, IOFUNC_NOTIFY_INPUT);
        }
    }
}

static void flush_queue(cxl_ocb_t *c)
{
    while (c->qcount) {
        qframe_unref(c->q[c->qhead].qf);
        c->qhead = (c->qhead + 1) % c->qcap;
        c->qcount--;
    }
    c->qhead = 0;
}

/* ------------------------------------------------- driver host services -- */

static void host_rx(void *ctx, const struct cxl_frame *f)
{
    (void)ctx;
    if (cxl_frame_validate(f) != 0) {
        g.st.bus_errors++;
        return;
    }
    struct qframe *qf = qframe_new(f);
    if (!qf) {
        g.in_dropped++;
        return;
    }
    qf->f.flags &= (uint8_t)~(CXL_F_TX | CXL_F_ECHO);
    if (!qf->f.ts_ns) {
        qf->f.ts_ns = cxl_now_ns();
    }

    pthread_mutex_lock(&g.in_lock);
    if (g.in_count == INQ_LEN) {
        pthread_mutex_unlock(&g.in_lock);
        g.in_dropped++;
        free(qf);
        return;
    }
    g.inq[(g.in_head + g.in_count) % INQ_LEN] = qf;
    g.in_count++;
    int kick = !g.pulse_pending;
    g.pulse_pending = 1;
    pthread_mutex_unlock(&g.in_lock);

    if (kick) {
        MsgSendPulse(g.pulse_coid, -1, g.pulse_code, 0);
    }
}

static void host_state(void *ctx, uint32_t state)
{
    (void)ctx;
    static const char *const names[] = {"stopped", "error-active", "error-warning", "error-passive", "bus-off"};
    if (g.info.state != state) {
        logmsg(state >= CXL_STATE_ERROR_PASSIVE ? CXL_LOG_WARN : CXL_LOG_INFO, "bus state %s",
               state < 5 ? names[state] : "?");
    }
    g.info.state = state;
    g.st.state = state;
}

static void host_bus_error(void *ctx, uint32_t err)
{
    (void)ctx;
    (void)err;
    g.st.bus_errors++;
}

static int rx_pulse(message_context_t *ctp, int code, unsigned flags, void *handle)
{
    (void)ctp;
    (void)code;
    (void)flags;
    (void)handle;
    for (;;) {
        pthread_mutex_lock(&g.in_lock);
        if (g.in_count == 0) {
            g.pulse_pending = 0;
            pthread_mutex_unlock(&g.in_lock);
            break;
        }
        struct qframe *qf = g.inq[g.in_head];
        g.in_head = (g.in_head + 1) % INQ_LEN;
        g.in_count--;
        pthread_mutex_unlock(&g.in_lock);

        count_rx(&g.st, &qf->f);
        deliver(qf, NULL);
        qframe_unref(qf);
    }
    g.st.rx_dropped += g.in_dropped;
    g.in_dropped = 0;
    return 0;
}

/* ------------------------------------------------------- OCB lifetime ---- */

static cxl_ocb_t *ocb_calloc(resmgr_context_t *ctp, iofunc_attr_t *attr)
{
    (void)ctp;
    (void)attr;
    cxl_ocb_t *c = calloc(1, sizeof(*c));
    if (!c) {
        return NULL;
    }
    c->qcap = g.default_qlen;
    c->q = calloc(c->qcap, sizeof(*c->q));
    if (!c->q) {
        free(c);
        return NULL;
    }
    IOFUNC_NOTIFY_INIT(c->notify);
    c->next = g.clients;
    if (g.clients) {
        g.clients->prev = c;
    }
    g.clients = c;
    g.st.clients++;
    return c;
}

static void ocb_free(cxl_ocb_t *c)
{
    if (c->prev) {
        c->prev->next = c->next;
    } else {
        g.clients = c->next;
    }
    if (c->next) {
        c->next->prev = c->prev;
    }
    g.st.clients--;
    flush_queue(c);
    free(c->q);
    free(c);
}

static int io_close_ocb(resmgr_context_t *ctp, void *reserved, cxl_ocb_t *c)
{
    if (c->rd_pending) {
        c->rd_pending = 0;
        MsgError(c->rd_rcvid, EBADF);
    }
    iofunc_notify_remove(ctp, c->notify);
    return iofunc_close_ocb_default(ctp, reserved, &c->hdr);
}

static int io_unblock(resmgr_context_t *ctp, io_pulse_t *msg, cxl_ocb_t *c)
{
    int st = iofunc_unblock_default(ctp, msg, &c->hdr);
    if (st != _RESMGR_DEFAULT) {
        return st;
    }
    if (c->rd_pending && c->rd_rcvid == ctp->rcvid) {
        c->rd_pending = 0;
        MsgError(ctp->rcvid, EINTR);
    }
    return _RESMGR_NOREPLY;
}

/* -------------------------------------------------------- read / write --- */

static int io_read(resmgr_context_t *ctp, io_read_t *msg, cxl_ocb_t *c)
{
    int nonblock = 0;
    int st = iofunc_read_verify(ctp, msg, &c->hdr, &nonblock);
    if (st != EOK) {
        return st;
    }
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) {
        return ENOSYS;
    }
    size_t nbytes = (size_t)_IO_READ_GET_NBYTES(msg);
    if (nbytes < CXL_HDR_SIZE) {
        return EMSGSIZE;
    }
    if (c->qcount) {
        struct qent e = c->q[c->qhead];
        c->qhead = (c->qhead + 1) % c->qcap;
        c->qcount--;
        reply_frame(ctp->rcvid, nbytes, e.qf, e.xflags);
        qframe_unref(e.qf);
        return _RESMGR_NOREPLY;
    }
    if (nonblock) {
        return EAGAIN;
    }
    if (c->rd_pending) {
        return EBUSY; /* one blocked reader per open() */
    }
    c->rd_pending = 1;
    c->rd_rcvid = ctp->rcvid;
    c->rd_nbytes = nbytes;
    return _RESMGR_NOREPLY;
}

static int io_write(resmgr_context_t *ctp, io_write_t *msg, cxl_ocb_t *c)
{
    int st = iofunc_write_verify(ctp, msg, &c->hdr, NULL);
    if (st != EOK) {
        return st;
    }
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) {
        return ENOSYS;
    }
    size_t nbytes = (size_t)_IO_WRITE_GET_NBYTES(msg);
    if (nbytes < CXL_HDR_SIZE || nbytes > CXL_MAX_FRAME_SIZE) {
        return EMSGSIZE;
    }
    if (g.info.mode & CXL_MODE_LISTEN_ONLY) {
        return EPERM;
    }

    struct qframe *qf = malloc(offsetof(struct qframe, f) + nbytes);
    if (!qf) {
        return ENOMEM;
    }
    qf->refs = 1;
    if (resmgr_msgget(ctp, &qf->f, nbytes, sizeof(msg->i)) != (ssize_t)nbytes) {
        free(qf);
        return EFAULT;
    }
    struct cxl_frame *f = &qf->f;
    if (CXL_HDR_SIZE + f->len != nbytes) {
        free(qf);
        return EINVAL;
    }
    f->flags &= (uint8_t)~(CXL_F_TX | CXL_F_ECHO);
    f->rsv = 0;
    if ((st = cxl_frame_validate(f)) != 0) {
        free(qf);
        c->st.tx_errors++;
        return st;
    }
    if (!(g.info.caps & (1u << f->type))) { /* CXL_CAP_CC/FD/XL == 1 << type */
        free(qf);
        c->st.tx_errors++;
        return ENOTSUP;
    }

    st = g.drv->send(g.drv_priv, f);
    if (st != 0) {
        c->st.tx_errors++;
        g.st.tx_errors++;
        free(qf);
        return st;
    }
    f->ts_ns = cxl_now_ns();
    c->st.tx_frames[f->type]++;
    c->st.tx_bytes += f->len;
    g.st.tx_frames[f->type]++;
    g.st.tx_bytes += f->len;

    deliver(qf, c);
    qframe_unref(qf);

    _IO_SET_WRITE_NBYTES(ctp, (long)nbytes);
    return _RESMGR_NPARTS(0);
}

static int io_notify(resmgr_context_t *ctp, io_notify_t *msg, cxl_ocb_t *c)
{
    int trig = _NOTIFY_COND_OUTPUT;
    if (c->qcount) {
        trig |= _NOTIFY_COND_INPUT;
    }
    return iofunc_notify(ctp, msg, c->notify, trig, NULL, NULL);
}

/* --------------------------------------------------------------- devctl -- */

static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, cxl_ocb_t *c)
{
    int st = iofunc_devctl_default(ctp, msg, &c->hdr);
    if (st != _RESMGR_DEFAULT) {
        return st;
    }

    void *data = _DEVCTL_DATA(msg->i);
    size_t in = msg->i.nbytes;
    size_t out = 0;

    switch ((unsigned)msg->i.dcmd) {
    case CXL_DEVCTL_SET_FILTERS: {
        struct cxl_filter_set set;
        if (in < sizeof(set)) {
            return EINVAL;
        }
        memcpy(&set, data, sizeof(set));
        if (set.count > CXL_MAX_FILTERS) {
            return E2BIG;
        }
        c->filt = set;
        break;
    }
    case CXL_DEVCTL_GET_STATS:
        g.st.state = g.drv->get_state ? g.drv->get_state(g.drv_priv) : g.info.state;
        memcpy(data, &g.st, sizeof(g.st));
        out = sizeof(g.st);
        break;
    case CXL_DEVCTL_GET_CSTATS:
        c->st.state = g.st.state;
        c->st.clients = g.st.clients;
        memcpy(data, &c->st, sizeof(c->st));
        out = sizeof(c->st);
        break;
    case CXL_DEVCTL_GET_INFO:
        if (g.drv->get_state) {
            g.info.state = g.drv->get_state(g.drv_priv);
        }
        memcpy(data, &g.info, sizeof(g.info));
        out = sizeof(g.info);
        break;
    case CXL_DEVCTL_SET_BITTIMING: {
        struct cxl_bittiming bt;
        if (in < sizeof(bt)) {
            return EINVAL;
        }
        if (!g.drv->set_bittiming) {
            return ENOTSUP;
        }
        memcpy(&bt, data, sizeof(bt));
        if ((st = g.drv->set_bittiming(g.drv_priv, &bt)) != 0) {
            return st;
        }
        if (bt.nominal.bitrate) g.info.bt.nominal = bt.nominal;
        if (bt.fd_data.bitrate) g.info.bt.fd_data = bt.fd_data;
        if (bt.xl_data.bitrate) g.info.bt.xl_data = bt.xl_data;
        break;
    }
    case CXL_DEVCTL_SET_MODE: {
        uint32_t mode;
        if (in < sizeof(mode)) {
            return EINVAL;
        }
        memcpy(&mode, data, sizeof(mode));
        if (!g.drv->set_mode) {
            return mode == CXL_MODE_NORMAL ? EOK : ENOTSUP;
        }
        if ((st = g.drv->set_mode(g.drv_priv, mode)) != 0) {
            return st;
        }
        if (g.xcvr && g.xcvr->set_mode) {
            g.xcvr->set_mode(g.xcvr_priv, (mode & CXL_MODE_LISTEN_ONLY) ? CXL_XCVR_LISTEN_ONLY : CXL_XCVR_NORMAL);
        }
        if (g.xcvr && g.xcvr->set_xl_fast) {
            g.xcvr->set_xl_fast(g.xcvr_priv, !!(mode & CXL_MODE_XL_TMS));
        }
        g.info.mode = mode;
        break;
    }
    case CXL_DEVCTL_SET_RECV_OWN: {
        uint32_t v;
        if (in < sizeof(v)) {
            return EINVAL;
        }
        memcpy(&v, data, sizeof(v));
        c->recv_own = !!v;
        break;
    }
    case CXL_DEVCTL_FLUSH_RX:
        flush_queue(c);
        break;
    case CXL_DEVCTL_SET_RXQ_LEN: {
        uint32_t len;
        if (in < sizeof(len)) {
            return EINVAL;
        }
        memcpy(&len, data, sizeof(len));
        if (len < 1 || len > MAX_RXQ_LEN) {
            return EINVAL;
        }
        struct qent *nq = calloc(len, sizeof(*nq));
        if (!nq) {
            return ENOMEM;
        }
        flush_queue(c);
        free(c->q);
        c->q = nq;
        c->qcap = len;
        break;
    }
    default:
        return ENOTTY;
    }

    memset(&msg->o, 0, sizeof(msg->o));
    msg->o.nbytes = (uint32_t)out;
    return _RESMGR_PTR(ctp, &msg->o, sizeof(msg->o) + out);
}

/* ----------------------------------------------------------------- main -- */

static void usage(const char *prog)
{
    fprintf(stderr,
            "usage: %s [options]\n"
            "  -n <name>         device name (default canxl0 -> /dev/canxl0)\n"
            "  -d <drv>[:opts]   controller driver (default vcan-udp)\n"
            "  -x <xcvr>[:opts]  transceiver driver (default none)\n"
            "  -b <bitrate>      nominal (arbitration) bit rate, default 500000\n"
            "  -f <bitrate>      CAN FD data phase bit rate, default 2000000\n"
            "  -X <bitrate>      CAN XL data phase bit rate, default 10000000\n"
            "  -q <len>          default per-client RX queue length (frames), default %u\n"
            "  -p <prio>         scheduling of the dispatch and RX threads, e.g. 30f (default: inherited)\n"
            "  -v                more verbose (repeatable)\n\n"
            "controller drivers:\n",
            prog, DEFAULT_RXQ_LEN);
    for (unsigned i = 0; cxl_drivers[i]; i++) {
        fprintf(stderr, "  %-10s %s\n", cxl_drivers[i]->name, cxl_drivers[i]->help);
    }
    fprintf(stderr, "transceiver drivers:\n");
    for (unsigned i = 0; cxl_xcvrs[i]; i++) {
        fprintf(stderr, "  %-10s %s\n", cxl_xcvrs[i]->name, cxl_xcvrs[i]->help);
    }
}

static const char *split_opts(char *spec)
{
    char *colon = strchr(spec, ':');
    if (!colon) {
        return "";
    }
    *colon = '\0';
    return colon + 1;
}

int main(int argc, char **argv)
{
    char *drv_spec = "vcan-udp";
    char *xcvr_spec = NULL;
    const char *sched = NULL;
    struct cxl_bittiming bt;
    int opt;

    memset(&bt, 0, sizeof(bt));
    bt.nominal.bitrate = 500000;
    bt.nominal.sample_pt = 800;
    bt.fd_data.bitrate = 2000000;
    bt.fd_data.sample_pt = 750;
    bt.xl_data.bitrate = 10000000;
    bt.xl_data.sample_pt = 700;

    while ((opt = getopt(argc, argv, "n:d:x:b:f:X:q:p:vh")) != -1) {
        switch (opt) {
        case 'n': g.name = optarg; break;
        case 'd': drv_spec = optarg; break;
        case 'x': xcvr_spec = optarg; break;
        case 'b': bt.nominal.bitrate = (uint32_t)strtoul(optarg, NULL, 0); break;
        case 'f': bt.fd_data.bitrate = (uint32_t)strtoul(optarg, NULL, 0); break;
        case 'X': bt.xl_data.bitrate = (uint32_t)strtoul(optarg, NULL, 0); break;
        case 'q': g.default_qlen = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'p': sched = optarg; break;
        case 'v': g.verbose++; break;
        default: usage(argv[0]); return opt == 'h' ? 0 : 1;
        }
    }
    if (g.default_qlen < 1 || g.default_qlen > MAX_RXQ_LEN) {
        g.default_qlen = DEFAULT_RXQ_LEN;
    }

    cxl_dlt_init("CXLD", "CAN CC/FD/XL resource manager /dev/canxlN");
    if (sched) {
        /* before the driver starts its threads: they inherit this priority */
        int src = cxl_set_sched(sched);
        if (src) {
            logmsg(CXL_LOG_ERR, "scheduling %s: %s", sched, strerror(src));
            return 1;
        }
    }

    g.host = (struct cxl_host){
        .ctx = NULL, .rx = host_rx, .state = host_state, .bus_error = host_bus_error, .log = logmsg,
    };

    /* controller driver */
    const char *drv_opts = split_opts(drv_spec);
    g.drv = cxl_driver_find(drv_spec);
    if (!g.drv) {
        logmsg(CXL_LOG_ERR, "unknown driver '%s'", drv_spec);
        usage(argv[0]);
        return 1;
    }
    uint32_t caps = g.drv->caps;
    int rc = g.drv->init(&g.drv_priv, &g.host, drv_opts, &caps);
    if (rc != 0) {
        logmsg(CXL_LOG_ERR, "driver %s init failed: %s", g.drv->name, strerror(rc));
        return 1;
    }

    /* transceiver driver */
    if (xcvr_spec) {
        const char *xopts = split_opts(xcvr_spec);
        g.xcvr = cxl_xcvr_find(xcvr_spec);
        if (!g.xcvr) {
            logmsg(CXL_LOG_ERR, "unknown transceiver '%s'", xcvr_spec);
            return 1;
        }
        if ((rc = g.xcvr->init(&g.xcvr_priv, &g.host, xopts)) != 0) {
            logmsg(CXL_LOG_ERR, "transceiver %s init failed: %s", g.xcvr->name, strerror(rc));
            return 1;
        }
        caps |= CXL_CAP_XCVR;
        snprintf(g.info.xcvr, sizeof(g.info.xcvr), "%s", g.xcvr->name);
    }

    snprintf(g.info.name, sizeof(g.info.name), "%s", g.name);
    snprintf(g.info.backend, sizeof(g.info.backend), "%s", g.drv->name);
    g.info.caps = caps;
    g.info.mode = CXL_MODE_NORMAL;
    if (g.drv->set_bittiming && (rc = g.drv->set_bittiming(g.drv_priv, &bt)) != 0) {
        logmsg(CXL_LOG_WARN, "bit timing rejected: %s", strerror(rc));
    }
    g.info.bt = bt;

    /* resource manager */
    dispatch_t *dpp = dispatch_create();
    if (!dpp) {
        logmsg(CXL_LOG_ERR, "dispatch_create: %s", strerror(errno));
        return 1;
    }

    static resmgr_connect_funcs_t connect_funcs;
    static resmgr_io_funcs_t io_funcs;
    static iofunc_funcs_t ocb_funcs = {
        _IOFUNC_NFUNCS, ocb_calloc, ocb_free, NULL, NULL, NULL,
    };
    static iofunc_mount_t mount = {.funcs = &ocb_funcs};
    static iofunc_attr_t attr;

    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs, _RESMGR_IO_NFUNCS, &io_funcs);
    io_funcs.read = io_read;
    io_funcs.read64 = io_read;
    io_funcs.write = io_write;
    io_funcs.write64 = io_write;
    io_funcs.devctl = io_devctl;
    io_funcs.notify = io_notify;
    io_funcs.notify64 = io_notify;
    io_funcs.close_ocb = io_close_ocb;
    io_funcs.unblock = io_unblock;

    iofunc_attr_init(&attr, S_IFCHR | 0666, NULL, NULL);
    attr.mount = &mount;

    resmgr_attr_t rattr;
    memset(&rattr, 0, sizeof(rattr));
    rattr.nparts_max = 4;
    rattr.msg_max_size = 4096;

    char path[64];
    snprintf(path, sizeof(path), "/dev/%s", g.name);
    if (resmgr_attach(dpp, &rattr, path, _FTYPE_ANY, 0, &connect_funcs, &io_funcs, &attr) == -1) {
        logmsg(CXL_LOG_ERR, "resmgr_attach(%s): %s", path, strerror(errno));
        return 1;
    }

    g.pulse_code = pulse_attach(dpp, MSG_FLAG_ALLOC_PULSE, 0, rx_pulse, NULL);
    g.pulse_coid = message_connect(dpp, MSG_FLAG_SIDE_CHANNEL);
    if (g.pulse_code == -1 || g.pulse_coid == -1) {
        logmsg(CXL_LOG_ERR, "pulse setup: %s", strerror(errno));
        return 1;
    }

    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    if (!ctp) {
        logmsg(CXL_LOG_ERR, "dispatch_context_alloc: %s", strerror(errno));
        return 1;
    }

    if (g.xcvr && g.xcvr->set_mode) {
        g.xcvr->set_mode(g.xcvr_priv, CXL_XCVR_NORMAL);
    }
    if ((rc = g.drv->start(g.drv_priv)) != 0) {
        logmsg(CXL_LOG_ERR, "driver %s start failed: %s", g.drv->name, strerror(rc));
        return 1;
    }
    host_state(NULL, CXL_STATE_ERROR_ACTIVE);
    char sb[16];
    logmsg(CXL_LOG_WARN, "%s up: driver=%s%s%s caps=0x%04x (%s%s%s) nominal=%u fd=%u xl=%u sched=%s",
           path, g.drv->name, g.xcvr ? " xcvr=" : "", g.xcvr ? g.xcvr->name : "", (unsigned)caps,
           (caps & CXL_CAP_CC) ? "CC " : "", (caps & CXL_CAP_FD) ? "FD " : "", (caps & CXL_CAP_XL) ? "XL" : "",
           (unsigned)bt.nominal.bitrate, (unsigned)bt.fd_data.bitrate, (unsigned)bt.xl_data.bitrate,
           cxl_sched_str(sb, sizeof(sb)));

    for (;;) {
        dispatch_context_t *c = dispatch_block(ctp);
        if (!c) {
            if (errno == EINTR) {
                continue;
            }
            logmsg(CXL_LOG_ERR, "dispatch_block: %s", strerror(errno));
            break;
        }
        ctp = c;
        dispatch_handler(ctp);
    }

    g.drv->stop(g.drv_priv);
    g.drv->fini(g.drv_priv);
    if (g.xcvr) {
        g.xcvr->set_mode(g.xcvr_priv, CXL_XCVR_STANDBY);
        g.xcvr->fini(g.xcvr_priv);
    }
    return 1;
}
