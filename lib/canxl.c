/*
 * libcanxl - frame helpers, wire (de)serialisation and the client API for
 * the /dev/canxlN resource manager.  The non-devctl parts are portable so the
 * same code can be unit tested on a POSIX host.
 */
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <canxl/canxl.h>

static const uint8_t fd_dlc_len[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 12, 16, 20, 24, 32, 48, 64};

unsigned cxl_fd_dlc2len(unsigned dlc)
{
    return fd_dlc_len[dlc & 0x0F];
}

unsigned cxl_fd_len2dlc(unsigned len)
{
    for (unsigned dlc = 0; dlc < 16; dlc++) {
        if (fd_dlc_len[dlc] >= len) {
            return dlc;
        }
    }
    return 15;
}

unsigned cxl_fd_len_round(unsigned len)
{
    return cxl_fd_dlc2len(cxl_fd_len2dlc(len));
}

const char *cxl_type_name(unsigned type)
{
    switch (type) {
    case CXL_TYPE_CC: return "CC";
    case CXL_TYPE_FD: return "FD";
    case CXL_TYPE_XL: return "XL";
    default:          return "??";
    }
}

int cxl_frame_validate(const struct cxl_frame *f)
{
    switch (f->type) {
    case CXL_TYPE_CC:
        if (f->len > CXL_CC_MAX_DLEN) return EMSGSIZE;
        if (f->flags & (CXL_F_BRS | CXL_F_ESI | CXL_F_XL_SEC | CXL_F_XL_RRS)) return EINVAL;
        if (f->id & ~((f->flags & CXL_F_EFF) ? CXL_EFF_MASK : CXL_SFF_MASK)) return EINVAL;
        return 0;
    case CXL_TYPE_FD:
        if (f->len > CXL_FD_MAX_DLEN || cxl_fd_len_round(f->len) != f->len) return EMSGSIZE;
        if (f->flags & (CXL_F_RTR | CXL_F_XL_SEC | CXL_F_XL_RRS)) return EINVAL;
        if (f->id & ~((f->flags & CXL_F_EFF) ? CXL_EFF_MASK : CXL_SFF_MASK)) return EINVAL;
        return 0;
    case CXL_TYPE_XL:
        if (f->len < CXL_XL_MIN_DLEN || f->len > CXL_XL_MAX_DLEN) return EMSGSIZE;
        if (f->flags & (CXL_F_EFF | CXL_F_RTR | CXL_F_BRS | CXL_F_ESI)) return EINVAL;
        if (f->id & ~CXL_SFF_MASK) return EINVAL;
        return 0;
    default:
        return EINVAL;
    }
}

int cxl_frame_format(const struct cxl_frame *f, char *buf, size_t cap, unsigned max_data)
{
    int n;
    if (f->type == CXL_TYPE_XL) {
        n = snprintf(buf, cap, "XL prio=0x%03X sdt=0x%02X vcid=%u af=0x%08X%s len=%-4u",
                     (unsigned)f->id, f->sdt, f->vcid, (unsigned)f->af,
                     (f->flags & CXL_F_XL_SEC) ? " SEC" : "", f->len);
    } else {
        n = snprintf(buf, cap, "%s id=%0*X%s%s%s len=%-4u", cxl_type_name(f->type),
                     (f->flags & CXL_F_EFF) ? 8 : 3, (unsigned)f->id,
                     (f->flags & CXL_F_RTR) ? " RTR" : "",
                     (f->flags & CXL_F_BRS) ? " BRS" : "",
                     (f->flags & CXL_F_ESI) ? " ESI" : "", f->len);
    }
    if (n < 0 || (size_t)n >= cap) {
        return n;
    }
    unsigned shown = f->len < max_data ? f->len : max_data;
    if (shown) {
        n += snprintf(buf + n, cap - n, " [");
        for (unsigned i = 0; i < shown && (size_t)n + 4 < cap; i++) {
            n += snprintf(buf + n, cap - n, i ? " %02X" : "%02X", f->data[i]);
        }
        if ((size_t)n + 8 < cap) {
            n += snprintf(buf + n, cap - n, "%s]", shown < f->len ? " ..." : "");
        }
    }
    return n;
}

/* --------------------------------------------------------- wire format --- */

static void put16(uint8_t *p, uint16_t v) { p[0] = v >> 8; p[1] = (uint8_t)v; }
static void put32(uint8_t *p, uint32_t v) { put16(p, v >> 16); put16(p + 2, (uint16_t)v); }
static void put64(uint8_t *p, uint64_t v) { put32(p, v >> 32); put32(p + 4, (uint32_t)v); }
static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t get32(const uint8_t *p) { return (uint32_t)get16(p) << 16 | get16(p + 2); }
static uint64_t get64(const uint8_t *p) { return (uint64_t)get32(p) << 32 | get32(p + 4); }

size_t cxl_wire_encode(const struct cxl_frame *f, uint8_t *buf, size_t cap)
{
    size_t need = CXL_WIRE_HDR_SIZE + f->len;
    if (cap < need || f->len > CXL_XL_MAX_DLEN) {
        return 0;
    }
    buf[0] = f->type;
    buf[1] = f->flags;
    buf[2] = f->sdt;
    buf[3] = f->vcid;
    put32(buf + 4, f->id);
    put32(buf + 8, f->af);
    put64(buf + 12, f->ts_ns);
    put32(buf + 20, f->len); /* length field, right before the data */
    memcpy(buf + CXL_WIRE_HDR_SIZE, f->data, f->len);
    return need;
}

size_t cxl_wire_decode(const uint8_t *buf, size_t n, struct cxl_frame *f)
{
    if (n < CXL_WIRE_HDR_SIZE) {
        return 0;
    }
    uint32_t len = get32(buf + 20);
    if (len > CXL_XL_MAX_DLEN || n < CXL_WIRE_HDR_SIZE + len) {
        return 0;
    }
    f->type = buf[0];
    f->flags = buf[1];
    f->sdt = buf[2];
    f->vcid = buf[3];
    f->len = (uint16_t)len;
    f->id = get32(buf + 4);
    f->rsv = 0;
    f->af = get32(buf + 8);
    f->ts_ns = get64(buf + 12);
    memcpy(f->data, buf + CXL_WIRE_HDR_SIZE, len);
    return CXL_WIRE_HDR_SIZE + len;
}

uint64_t cxl_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* ------------------------------------------------------- client library -- */

int cxl_open(const char *path, int oflags)
{
    return open(path ? path : "/dev/canxl0", oflags);
}

ssize_t cxl_read(int fd, struct cxl_frame *f)
{
    ssize_t n = read(fd, f, sizeof(*f));
    if (n >= 0 && (size_t)n < CXL_HDR_SIZE) {
        errno = EIO;
        return -1;
    }
    return n;
}

int cxl_write(int fd, const struct cxl_frame *f)
{
    ssize_t n = write(fd, f, cxl_frame_size(f));
    if (n < 0) {
        return -1;
    }
    if ((size_t)n != cxl_frame_size(f)) {
        errno = EIO;
        return -1;
    }
    return 0;
}

#ifdef __QNXNTO__
static int do_devctl(int fd, int cmd, void *data, size_t n)
{
    int rc = devctl(fd, cmd, data, n, NULL);
    if (rc != EOK) {
        errno = rc;
        return -1;
    }
    return 0;
}

int cxl_set_filters(int fd, const struct cxl_filter *f, unsigned n)
{
    struct cxl_filter_set set;
    if (n > CXL_MAX_FILTERS) {
        errno = E2BIG;
        return -1;
    }
    memset(&set, 0, sizeof(set));
    set.count = n;
    if (n) {
        memcpy(set.f, f, n * sizeof(*f));
    }
    return do_devctl(fd, CXL_DEVCTL_SET_FILTERS, &set, sizeof(set));
}

int cxl_get_stats(int fd, struct cxl_stats *st, int client)
{
    return do_devctl(fd, client ? CXL_DEVCTL_GET_CSTATS : CXL_DEVCTL_GET_STATS, st, sizeof(*st));
}

int cxl_get_info(int fd, struct cxl_dev_info *info)
{
    return do_devctl(fd, CXL_DEVCTL_GET_INFO, info, sizeof(*info));
}

int cxl_set_bittiming(int fd, const struct cxl_bittiming *bt)
{
    return do_devctl(fd, CXL_DEVCTL_SET_BITTIMING, (void *)bt, sizeof(*bt));
}

int cxl_set_mode(int fd, uint32_t mode)
{
    return do_devctl(fd, CXL_DEVCTL_SET_MODE, &mode, sizeof(mode));
}

int cxl_set_recv_own(int fd, int enable)
{
    uint32_t v = enable ? 1 : 0;
    return do_devctl(fd, CXL_DEVCTL_SET_RECV_OWN, &v, sizeof(v));
}

int cxl_set_rxq_len(int fd, uint32_t frames)
{
    return do_devctl(fd, CXL_DEVCTL_SET_RXQ_LEN, &frames, sizeof(frames));
}
#endif

/* ---------------------------------------------------------- scheduling --- */

int cxl_set_sched(const char *spec)
{
    char *end;
    long prio = strtol(spec, &end, 10);
    int policy = SCHED_RR;
    if (end == spec || prio < 1 || prio > 255) {
        return EINVAL;
    }
    switch (*end) {
    case 'f': case 'F': policy = SCHED_FIFO; break;
    case 'r': case 'R': case '\0': policy = SCHED_RR; break;
    case 'o': case 'O': policy = SCHED_OTHER; break;
    default: return EINVAL;
    }
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = (int)prio;
    return pthread_setschedparam(pthread_self(), policy, &sp);
}

const char *cxl_sched_str(char *buf, size_t cap)
{
    int policy;
    struct sched_param sp;
    if (pthread_getschedparam(pthread_self(), &policy, &sp) != 0) {
        snprintf(buf, cap, "?");
        return buf;
    }
    snprintf(buf, cap, "%d%c", sp.sched_priority, policy == SCHED_FIFO ? 'f' : policy == SCHED_RR ? 'r' : 'o');
    return buf;
}

/* ------------------------------------------------------- latency stats --- */

void cxl_lat_reset(struct cxl_lat *l)
{
    memset(l, 0, offsetof(struct cxl_lat, ring));
    l->min_ns = UINT32_MAX;
}

void cxl_lat_add(struct cxl_lat *l, uint64_t ns)
{
    uint32_t v = ns > UINT32_MAX ? UINT32_MAX : (uint32_t)ns;
    if (l->count == 0) {
        l->min_ns = UINT32_MAX;
    }
    l->count++;
    l->sum_ns += v;
    if (v < l->min_ns) l->min_ns = v;
    if (v > l->max_ns) l->max_ns = v;
    uint32_t us = v / 1000u;
    unsigned b = 0;
    while (us > 1 && b < CXL_LAT_BUCKETS - 1) {
        us >>= 1;
        b++;
    }
    l->hist[b]++;
    l->ring[l->idx] = v;
    l->idx = (l->idx + 1) % CXL_LAT_RING;
}

static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

void cxl_lat_summary(const struct cxl_lat *l, struct cxl_lat_summary *s)
{
    memset(s, 0, sizeof(*s));
    s->count = l->count;
    memcpy(s->hist, l->hist, sizeof(s->hist));
    if (!l->count) {
        return;
    }
    s->min_ns = l->min_ns;
    s->max_ns = l->max_ns;
    s->avg_ns = l->sum_ns / l->count;
    size_t n = l->count < CXL_LAT_RING ? (size_t)l->count : CXL_LAT_RING;
    uint32_t *tmp = malloc(n * sizeof(*tmp));
    if (!tmp) {
        return;
    }
    memcpy(tmp, l->ring, n * sizeof(*tmp)); /* ring fills from index 0 */
    qsort(tmp, n, sizeof(*tmp), cmp_u32);
    s->p50_ns = tmp[(n - 1) * 50 / 100];
    s->p90_ns = tmp[(n - 1) * 90 / 100];
    s->p99_ns = tmp[(n - 1) * 99 / 100];
    s->p999_ns = tmp[(n - 1) * 999 / 1000];
    free(tmp);
}
