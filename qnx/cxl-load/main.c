/*
 * cxl-load - CPU load generator for real-time latency experiments.
 *
 *   cxl-load [-t threads] [-p prio[f|r]] [-d seconds] [-u duty%] [-D /dev/canxl0]
 *
 * -D: instead of spinning, every thread floods the CAN resource manager with
 *     devctl requests (GET_STATS) at the load priority. dev-canxl handles them on
 *     its dispatch thread; QNX message passing runs that thread at the priority of
 *     the client it serves and boosts it when a higher-priority pulse or message
 *     (a CAN frame, or a read() from a real-time consumer) is waiting, so the
 *     real-time consumer is not delayed by the low-priority clients (priority
 *     inheritance).
 *
 * Starts N busy threads (default: one per CPU) at a normal application
 * priority (default 10r, the QNX default).  A CAN consumer at the same
 * priority waits for time slices; a consumer at a real-time priority (e.g.
 * 30f) preempts the load immediately.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <canxl/canxl.h>

static unsigned duty = 100;
static const char *flood_dev;
static volatile unsigned long long requests;
static volatile unsigned long long sink;

static void *flood(void *arg)
{
    (void)arg;
    int fd = cxl_open(flood_dev, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "cxl-load: open %s: %s\n", flood_dev, strerror(errno));
        return NULL;
    }
    struct cxl_stats st;
    for (;;) {
        cxl_get_stats(fd, &st, 0);
        requests++;
    }
    return NULL;
}

static void *busy(void *arg)
{
    (void)arg;
    for (;;) {
        uint64_t start = cxl_now_ns();
        /* busy for duty% of every 10 ms */
        while (cxl_now_ns() - start < duty * 100000ull) {
            for (int i = 0; i < 1000; i++) {
                sink += (unsigned long long)i * 2654435761u;
            }
        }
        if (duty < 100) {
            usleep((useconds_t)(100 - duty) * 100u);
        }
    }
    return NULL;
}

int main(int argc, char **argv)
{
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    const char *prio = "10r";
    unsigned seconds = 0;
    int opt;
    while ((opt = getopt(argc, argv, "t:p:d:u:D:h")) != -1) {
        switch (opt) {
        case 't': n = strtol(optarg, NULL, 0); break;
        case 'p': prio = optarg; break;
        case 'd': seconds = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'u': duty = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'D': flood_dev = optarg; break;
        default:
            fprintf(stderr, "usage: %s [-t threads] [-p prio[f|r]] [-d seconds, 0=forever] [-u duty%%] [-D /dev/canxl0]\n", argv[0]);
            return opt == 'h' ? 0 : 1;
        }
    }
    if (n < 1) n = 1;
    if (duty < 1 || duty > 100) duty = 100;
    int rc = cxl_set_sched(prio);
    if (rc) {
        fprintf(stderr, "cxl-load: priority %s: %s\n", prio, strerror(rc));
        return 1;
    }
    char b[16];
    fprintf(stderr, "cxl-load: %ld thread(s) at %s, %s, %s\n", n, cxl_sched_str(b, sizeof(b)),
            flood_dev ? "devctl flood" : (duty < 100 ? "partial duty" : "busy loop"), seconds ? "timed" : "until killed");
    for (long i = 0; i < n; i++) {
        pthread_t t;
        pthread_create(&t, NULL, flood_dev ? flood : busy, NULL);
    }
    if (seconds) {
        sleep(seconds);
        if (flood_dev) {
            fprintf(stderr, "cxl-load: %llu devctl requests (%.0f/s)\n", requests, (double)requests / seconds);
        }
        return 0;
    }
    for (;;) {
        pause();
    }
}
