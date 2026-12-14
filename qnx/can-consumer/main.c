/*
 * can-consumer - CAN CC/FD/XL consumer application for /dev/canxlN, and the
 * latency probe of the stack.
 *
 * Opens its own client session on the CAN device, installs acceptance
 * filters, and prints (candump-like) or logs received frames, with periodic
 * per-type throughput statistics.  Uses poll(), so it shows how to integrate
 * the device into an event loop.
 *
 * Latency (-L): for every frame received from the bus, the consumer measures
 * the time from the driver's RX timestamp (f.ts_ns, stamped by dev-canxl when
 * the frame arrives from the controller) to the moment read() returns in this
 * application:  driver RX -> resource manager queue -> read() reply -> consumer
 * thread running.  Several consumers at different priorities (-p) measure the
 * same frames side by side, which shows what real-time scheduling buys under
 * load.  Results go to DLT (context LAT, one summary per -R interval) and, with
 * -j, as JSON to stdout when the consumer exits.
 *
 *   can-consumer                          print all frames
 *   can-consumer -t xl -V 3               only CAN XL frames on VCID 3
 *   can-consumer -f 0x100:0x7F0           ids 0x100..0x10F (any type)
 *   can-consumer -q -s 5                  statistics only, every 5 s
 *   can-consumer -o /tmp/can.log          append frames to a log file
 *   can-consumer -q -L -p 30f -N rt       real-time latency probe, reports to DLT
 *   can-consumer -q -L -p 10r -T 5 -j     5 s measurement at app priority, JSON result
 *   can-consumer -H -n 10                 print 10 frames as wire-format hex (tests)
 *
 * The consumer survives a restart of the driver: a dead resource manager does
 * not wake poll(), so the session is probed every 100 ms and reopened when
 * /dev/canxlN is back.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <canxl/canxl.h>
#include <canxl/dlt.h>

#define TRACE_DATA_MAX 64u /* payload bytes copied into a DLT frame trace */

static volatile sig_atomic_t quit;

static void on_signal(int sig)
{
    (void)sig;
    quit = 1;
}

static void usage(const char *prog)
{
    fprintf(stderr,
            "usage: %s [options]\n"
            "  -d <dev>        CAN device (default /dev/canxl0)\n"
            "  -t <types>      frame types to accept: cc,fd,xl (e.g. cc+fd)\n"
            "  -f <id>:<mask>  acceptance filter, repeatable (max %u)\n"
            "  -V <vcid>       CAN XL: accept only this virtual CAN network id\n"
            "  -n <count>      exit after <count> frames\n"
            "  -T <sec>        exit after <sec> seconds\n"
            "  -x <bytes>      max payload bytes to print (default 64)\n"
            "  -q              quiet: do not print frames\n"
            "  -H              print every frame as wire-format hex (one line per frame)\n"
            "  -s <sec>        print statistics every <sec> seconds\n"
            "  -o <file>       append frames to <file> instead of stdout\n"
            "  -e              also receive frames sent by local applications (default)\n"
            "  -E              ignore frames sent by local applications\n"
            "  -p <prio>       scheduling, e.g. 30f (SCHED_FIFO 30) or 10r (default: inherited)\n"
            "  -L              measure latency: driver RX timestamp -> read() returned here\n"
            "  -N <name>       name in reports; DLT application id 'C' + first 3 chars (default CONS)\n"
            "  -R <sec>        latency/statistics summary to DLT every <sec> s (default 1 with -L)\n"
            "  -r <rate>       trace up to <rate> frames/s to DLT, with their latency (default 0)\n"
            "  -Q <frames>     RX queue length of this session in the driver\n"
            "  -j              print a JSON latency summary on exit\n"
            "  -i              print device info and exit\n",
            prog, CXL_MAX_FILTERS);
}

static uint8_t parse_types(const char *s)
{
    uint8_t t = 0;
    if (strstr(s, "cc")) t |= 1u << CXL_TYPE_CC;
    if (strstr(s, "fd")) t |= 1u << CXL_TYPE_FD;
    if (strstr(s, "xl")) t |= 1u << CXL_TYPE_XL;
    return t;
}

static void print_info(int fd)
{
    struct cxl_dev_info in;
    struct cxl_stats st;
    if (cxl_get_info(fd, &in) != 0 || cxl_get_stats(fd, &st, 0) != 0) {
        perror("devctl");
        return;
    }
    static const char *const states[] = {"stopped", "error-active", "error-warning", "error-passive", "bus-off"};
    printf("device     %s\n", in.name);
    printf("backend    %s%s\n", in.backend, (in.caps & CXL_CAP_VIRTUAL) ? " (virtual)" : "");
    printf("xcvr       %s\n", in.xcvr[0] ? in.xcvr : "-");
    printf("protocols  %s%s%s\n", (in.caps & CXL_CAP_CC) ? "CC " : "", (in.caps & CXL_CAP_FD) ? "FD " : "",
           (in.caps & CXL_CAP_XL) ? "XL" : "");
    printf("state      %s\n", in.state < 5 ? states[in.state] : "?");
    printf("bitrate    nominal %u, FD data %u, XL data %u bit/s\n", (unsigned)in.bt.nominal.bitrate,
           (unsigned)in.bt.fd_data.bitrate, (unsigned)in.bt.xl_data.bitrate);
    printf("clients    %u\n", (unsigned)st.clients);
    printf("rx frames  CC %llu  FD %llu  XL %llu  (%llu bytes, %llu dropped)\n",
           (unsigned long long)st.rx_frames[0], (unsigned long long)st.rx_frames[1],
           (unsigned long long)st.rx_frames[2], (unsigned long long)st.rx_bytes, (unsigned long long)st.rx_dropped);
    printf("tx frames  CC %llu  FD %llu  XL %llu  (%llu bytes, %llu errors)\n",
           (unsigned long long)st.tx_frames[0], (unsigned long long)st.tx_frames[1],
           (unsigned long long)st.tx_frames[2], (unsigned long long)st.tx_bytes, (unsigned long long)st.tx_errors);
}

/* ------------------------------------------------------------- state ---- */

static struct {
    const char *dev;
    struct cxl_filter flt[CXL_MAX_FILTERS];
    unsigned nflt;
    unsigned rxq_len;
    int recv_local;
    int fd;
    uint64_t lost_ns;           /* when the driver was lost (0 = attached) */
    char name[16];
    char sched[16];
    struct cxl_lat total;       /* whole run (JSON summary) */
    struct cxl_lat window;      /* since the last DLT report */
    unsigned long rx[CXL_TYPE_COUNT], win_rx[CXL_TYPE_COUNT];
    struct {
        unsigned rate;          /* frames/s traced to DLT, 0 = off */
        double tokens;
        uint64_t last_ns;
        uint64_t suppressed;
    } trace;
} g = {.fd = -1, .recv_local = 1};

static void logmsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logmsg(const char *fmt, ...)
{
    char text[300];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    fprintf(stderr, "can-consumer[%s]: %s\n", g.name, text);
    cxl_dlt_log("MAIN", CXL_DLT_INFO, "%s", text);
}

static int attach(void)
{
    g.fd = cxl_open(g.dev, O_RDWR | O_NONBLOCK);
    if (g.fd < 0) {
        return -1;
    }
    if (g.nflt && cxl_set_filters(g.fd, g.flt, g.nflt) != 0) {
        int e = errno;
        close(g.fd);
        g.fd = -1;
        errno = e;
        return -1;
    }
    if (g.rxq_len) {
        cxl_set_rxq_len(g.fd, g.rxq_len);
    }
    return 0;
}

static void lost(const char *why)
{
    logmsg("%s: %s - driver lost, waiting to reattach", g.dev ? g.dev : "/dev/canxl0", why);
    close(g.fd);
    g.fd = -1;
    g.lost_ns = cxl_now_ns();
}

/* Token bucket: at most trace.rate frame traces per second reach DLT. */
static int trace_allowed(void)
{
    if (!g.trace.rate || !cxl_dlt_enabled(CXL_DLT_DEBUG)) {
        return 0;
    }
    uint64_t now = cxl_now_ns();
    g.trace.tokens += (double)(now - g.trace.last_ns) * g.trace.rate / 1e9;
    if (g.trace.tokens > g.trace.rate) {
        g.trace.tokens = g.trace.rate;
    }
    g.trace.last_ns = now;
    if (g.trace.tokens < 1.0) {
        g.trace.suppressed++;
        return 0;
    }
    g.trace.tokens -= 1.0;
    if (g.trace.suppressed) {
        cxl_dlt_log("FRM", CXL_DLT_WARN, "%llu frames not traced (rate limit %u/s)",
                    (unsigned long long)g.trace.suppressed, g.trace.rate);
        g.trace.suppressed = 0;
    }
    return 1;
}

/* DLT frame trace: "RX" "<type id len [xl: sdt vcid af]>" "latency_us=<n>" data(raw, first 64 bytes) */
static void trace_frame(const struct cxl_frame *f, uint64_t lat_ns)
{
    if (!trace_allowed()) {
        return;
    }
    struct cxl_dlt_msg m;
    char hdr[160], l[40];
    cxl_frame_format(f, hdr, sizeof(hdr), 0);
    cxl_dlt_begin(&m, CXL_DLT_DEBUG);
    cxl_dlt_add_str(&m, (f->flags & CXL_F_TX) ? "LOCAL" : "RX");
    cxl_dlt_add_str(&m, hdr);
    if (lat_ns) {
        snprintf(l, sizeof(l), "latency_us=%.1f", (double)lat_ns / 1000.0);
        cxl_dlt_add_str(&m, l);
    }
    cxl_dlt_add_raw(&m, f->data, f->len > TRACE_DATA_MAX ? TRACE_DATA_MAX : f->len);
    cxl_dlt_send(&m, "FRM");
}

/* One DLT line per interval, parsed by the host tools (key=value, microseconds). */
static void report_window(void)
{
    struct cxl_lat_summary s;
    struct cxl_stats dev;
    char hist[200];
    int n = 0;
    cxl_lat_summary(&g.window, &s);
    for (unsigned i = 0; i < CXL_LAT_BUCKETS; i++) {
        n += snprintf(hist + n, sizeof(hist) - (size_t)n, i ? ",%u" : "%u", (unsigned)s.hist[i]);
    }
    unsigned long long dev_drop = 0, clients = 0;
    if (g.fd >= 0 && cxl_get_stats(g.fd, &dev, 0) == 0) {
        dev_drop = dev.rx_dropped;
        clients = dev.clients;
    }
    struct cxl_stats mine;
    unsigned long long my_drop = 0;
    if (g.fd >= 0 && cxl_get_stats(g.fd, &mine, 1) == 0) {
        my_drop = mine.rx_dropped;
    }
    cxl_dlt_log("LAT", CXL_DLT_INFO,
                "lat name=%s sched=%s n=%llu p50=%.1f p99=%.1f p999=%.1f max=%.1f avg=%.1f "
                "cc=%lu fd=%lu xl=%lu drop=%llu dev_drop=%llu clients=%llu attached=%d hist=%s",
                g.name, g.sched, (unsigned long long)s.count, s.p50_ns / 1e3, s.p99_ns / 1e3, s.p999_ns / 1e3,
                s.max_ns / 1e3, s.avg_ns / 1e3, g.win_rx[0], g.win_rx[1], g.win_rx[2], my_drop, dev_drop, clients,
                g.fd >= 0, hist);
    cxl_lat_reset(&g.window);
    memset(g.win_rx, 0, sizeof(g.win_rx));
}

static void print_json(double secs)
{
    struct cxl_lat_summary s;
    cxl_lat_summary(&g.total, &s);
    printf("{\"name\":\"%s\",\"sched\":\"%s\",\"seconds\":%.2f,\"count\":%llu,\"rx\":[%lu,%lu,%lu],"
           "\"min_us\":%.2f,\"avg_us\":%.2f,\"p50_us\":%.2f,\"p90_us\":%.2f,\"p99_us\":%.2f,\"p999_us\":%.2f,"
           "\"max_us\":%.2f,\"hist\":[",
           g.name, g.sched, secs, (unsigned long long)s.count, g.rx[0], g.rx[1], g.rx[2], s.min_ns / 1e3,
           s.avg_ns / 1e3, s.p50_ns / 1e3, s.p90_ns / 1e3, s.p99_ns / 1e3, s.p999_ns / 1e3, s.max_ns / 1e3);
    for (unsigned i = 0; i < CXL_LAT_BUCKETS; i++) {
        printf(i ? ",%u" : "%u", (unsigned)s.hist[i]);
    }
    printf("]}\n");
    fflush(stdout);
}

int main(int argc, char **argv)
{
    const char *outfile = NULL, *sched = NULL;
    uint8_t types = 0;
    int vcid = -1, quiet = 0, info = 0, measure = 0, json = 0, hex = 0;
    unsigned long max_count = 0;
    unsigned max_data = 64, stat_interval = 0, report_interval = 0, duration = 0;
    int opt;

    snprintf(g.name, sizeof(g.name), "cons");
    while ((opt = getopt(argc, argv, "d:t:f:V:n:T:x:qHs:o:eEp:LN:R:r:Q:jih")) != -1) {
        switch (opt) {
        case 'd': g.dev = optarg; break;
        case 't': types = parse_types(optarg); break;
        case 'f': {
            char *colon = strchr(optarg, ':');
            if (g.nflt == CXL_MAX_FILTERS) {
                fprintf(stderr, "too many filters\n");
                return 1;
            }
            memset(&g.flt[g.nflt], 0, sizeof(g.flt[g.nflt]));
            g.flt[g.nflt].id = (uint32_t)strtoul(optarg, NULL, 0);
            g.flt[g.nflt].mask = colon ? (uint32_t)strtoul(colon + 1, NULL, 0) : CXL_EFF_MASK;
            g.nflt++;
            break;
        }
        case 'V': vcid = atoi(optarg); break;
        case 'n': max_count = strtoul(optarg, NULL, 0); break;
        case 'T': duration = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'x': max_data = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'q': quiet = 1; break;
        case 'H': hex = 1; break;
        case 's': stat_interval = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'o': outfile = optarg; break;
        case 'e': g.recv_local = 1; break;
        case 'E': g.recv_local = 0; break;
        case 'p': sched = optarg; break;
        case 'L': measure = 1; break;
        case 'N': snprintf(g.name, sizeof(g.name), "%s", optarg); break;
        case 'R': report_interval = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'r': g.trace.rate = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'Q': g.rxq_len = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'j': json = 1; break;
        case 'i': info = 1; break;
        default: usage(argv[0]); return opt == 'h' ? 0 : 1;
        }
    }
    if (measure && !report_interval) {
        report_interval = 1;
    }

    /* DLT application id: 'C' + the first three characters of the name, upper case ("rt" -> "CRT") */
    char apid[5] = "CONS";
    if (strcmp(g.name, "cons") != 0) {
        apid[0] = 'C';
        for (unsigned i = 0; i < 3; i++) {
            char c = g.name[i];
            apid[1 + i] = c ? (char)(c >= 'a' && c <= 'z' ? c - 32 : c) : '\0';
            if (!c) break;
        }
    }
    char desc[80];
    snprintf(desc, sizeof(desc), "CAN consumer '%s'%s", g.name, measure ? ", latency probe" : "");
    cxl_dlt_init(apid, desc);

    if (sched) {
        int rc = cxl_set_sched(sched);
        if (rc) {
            fprintf(stderr, "scheduling %s: %s\n", sched, strerror(rc));
            return 1;
        }
    }
    cxl_sched_str(g.sched, sizeof(g.sched));

    /* types / vcid without explicit ids: one pass-all filter carrying them */
    if (g.nflt == 0 && (types || vcid >= 0)) {
        memset(&g.flt[0], 0, sizeof(g.flt[0]));
        g.nflt = 1;
    }
    for (unsigned i = 0; i < g.nflt; i++) {
        g.flt[i].types = types;
        if (vcid >= 0) {
            g.flt[i].vcid = (uint8_t)vcid;
            g.flt[i].vcid_en = 1;
        }
    }

    if (attach() != 0) {
        fprintf(stderr, "open %s: %s\n", g.dev ? g.dev : "/dev/canxl0", strerror(errno));
        return 1;
    }
    if (info) {
        print_info(g.fd);
        return 0;
    }

    FILE *out = stdout;
    if (outfile) {
        out = fopen(outfile, "a");
        if (!out) {
            fprintf(stderr, "%s: %s\n", outfile, strerror(errno));
            return 1;
        }
        setvbuf(out, NULL, _IOLBF, 0);
    } else if (hex) {
        setvbuf(out, NULL, _IOLBF, 0);
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    cxl_lat_reset(&g.total);
    cxl_lat_reset(&g.window);
    logmsg("started on %s, sched %s%s, DLT trace %u/s", g.dev ? g.dev : "/dev/canxl0", g.sched,
           measure ? ", measuring latency (driver RX -> read)" : "", g.trace.rate);

    static struct cxl_frame f;
    static uint8_t wire[CXL_WIRE_HDR_SIZE + CXL_XL_MAX_DLEN];
    char line[8192];
    unsigned long total = 0, last_cnt[CXL_TYPE_COUNT] = {0};
    unsigned long long bytes = 0, last_bytes = 0;
    uint64_t t0 = cxl_now_ns(), last_stat = t0, last_report = t0, next_probe = t0;
    uint64_t end = duration ? t0 + (uint64_t)duration * 1000000000ull : 0;
    g.trace.last_ns = t0;

    while (!quit && (!max_count || total < max_count)) {
        uint64_t now = cxl_now_ns();
        if (end && now >= end) {
            break;
        }
        if (g.fd >= 0 && now >= next_probe) {
            /* A dead resource manager does not wake poll(): probe it (one devctl round trip). */
            next_probe = now + 100000000ull;
            struct cxl_stats probe;
            if (cxl_get_stats(g.fd, &probe, 1) != 0 && errno != EINTR) {
                lost(strerror(errno));
            }
        }
        if (g.fd < 0) {
            static uint64_t next_try;
            if (now >= next_try) {
                next_try = now + 20000000ull; /* retry every 20 ms */
                if (attach() == 0) {
                    logmsg("reattached to %s (driver restarted, %.0f ms after the loss was detected)",
                           g.dev ? g.dev : "/dev/canxl0", (cxl_now_ns() - g.lost_ns) / 1e6);
                    g.lost_ns = 0;
                }
            }
        }

        int timeout = 250;
        if (g.fd < 0) timeout = 20;
        else if (!stat_interval && !report_interval && !end) timeout = 100;
        struct pollfd pfd = {.fd = g.fd, .events = POLLIN};
        int rc = poll(&pfd, g.fd >= 0 ? 1 : 0, timeout);
        if (rc < 0 && errno != EINTR) {
            perror("poll");
            break;
        }
        while (rc > 0 && g.fd >= 0 && (!max_count || total < max_count)) {
            ssize_t n = cxl_read(g.fd, &f);
            if (n < 0) {
                if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                    lost(strerror(errno));
                }
                break;
            }
            uint64_t lat = 0;
            if (measure && !(f.flags & CXL_F_TX) && f.ts_ns) {
                lat = cxl_now_ns() - f.ts_ns;
                cxl_lat_add(&g.total, lat);
                cxl_lat_add(&g.window, lat);
            }
            if ((f.flags & CXL_F_TX) && !g.recv_local) {
                continue;
            }
            total++;
            if (f.type < CXL_TYPE_COUNT) {
                g.rx[f.type]++;
                g.win_rx[f.type]++;
            }
            bytes += f.len;
            if (hex) {
                size_t w = cxl_wire_encode(&f, wire, sizeof(wire));
                for (size_t i = 0; i < w; i++) {
                    fprintf(out, "%02x", wire[i]);
                }
                fputc('\n', out);
            } else if (!quiet) {
                cxl_frame_format(&f, line, sizeof(line), max_data);
                fprintf(out, "(%llu.%06llu) %s %s%s\n", (unsigned long long)(f.ts_ns / 1000000000ull),
                        (unsigned long long)(f.ts_ns % 1000000000ull) / 1000, g.dev ? g.dev + 5 : "canxl0", line,
                        (f.flags & CXL_F_TX) ? "  <local>" : "");
            }
            trace_frame(&f, lat);
        }
        now = cxl_now_ns();
        if (stat_interval && now - last_stat >= (uint64_t)stat_interval * 1000000000ull) {
            double dt = (double)(now - last_stat) / 1e9;
            fprintf(out, "[stats] CC %lu (%.0f/s)  FD %lu (%.0f/s)  XL %lu (%.0f/s)  %.1f kB/s\n", g.rx[0],
                    (double)(g.rx[0] - last_cnt[0]) / dt, g.rx[1], (double)(g.rx[1] - last_cnt[1]) / dt, g.rx[2],
                    (double)(g.rx[2] - last_cnt[2]) / dt, (double)(bytes - last_bytes) / dt / 1024.0);
            memcpy(last_cnt, g.rx, sizeof(last_cnt));
            last_bytes = bytes;
            last_stat = now;
        }
        if (report_interval && now - last_report >= (uint64_t)report_interval * 1000000000ull) {
            last_report = now;
            report_window(); /* sorts at most one interval of samples (about 1000 at 1000 frames/s) */
        }
    }

    double secs = (double)(cxl_now_ns() - t0) / 1e9;
    if (json) {
        print_json(secs);
    } else if (!hex) {
        struct cxl_stats cs;
        unsigned long long dropped = 0;
        if (g.fd >= 0 && cxl_get_stats(g.fd, &cs, 1) == 0) {
            dropped = cs.rx_dropped;
        }
        fprintf(out, "[done] received %lu frames (CC %lu, FD %lu, XL %lu) in %.1f s, dropped %llu\n", total,
                g.rx[0], g.rx[1], g.rx[2], secs, dropped);
    }
    if (g.fd >= 0) {
        close(g.fd);
    }
    return 0;
}
