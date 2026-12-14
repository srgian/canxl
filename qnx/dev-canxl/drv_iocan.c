/*
 * iocan: bridge to an existing QNX io-can driver (dev-can-*), e.g.
 * dev-can-flexcan / dev-can-mx8x / dev-can-mcp2515, started in raw-frame mode.
 * Lets any controller that already has a QNX driver appear as /dev/canxlN.
 * io-can carries CAN CC and (driver permitting) CAN FD payloads up to 64
 * bytes; CAN XL is not representable.
 *
 * Options: dev=/dev/can1   io-can device (uses <dev>/rx0 and <dev>/tx0)
 *          rx=<path> tx=<path>  explicit mailbox paths
 *          sff_shift=<n>   bit position of 11-bit ids in the io-can MID
 *                          (18 for most QNX drivers, 0 if the driver uses raw ids)
 *          fd=0|1          driver supports CAN FD payloads (default 0)
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/can_dcmd.h>

#include "cxl_driver.h"

struct iocan {
    const struct cxl_host *host;
    int rxfd, txfd;
    unsigned sff_shift;
    pthread_t thr;
    volatile int run;
};

static void *rx_thread(void *arg)
{
    struct iocan *d = arg;
    struct can_msg m;
    struct cxl_frame f;

    pthread_setname_np(0, "iocan-rx");
    while (d->run) {
        memset(&m, 0, sizeof(m));
        int rc = devctl(d->rxfd, CAN_DEVCTL_RX_FRAME_RAW_BLOCK, &m, sizeof(m), NULL);
        if (rc != EOK) {
            if (rc == EINTR) {
                continue;
            }
            if (d->run) {
                d->host->log(CXL_LOG_ERR, "iocan: rx devctl: %s", strerror(rc));
                d->host->state(d->host->ctx, CXL_STATE_STOPPED);
            }
            break;
        }
        memset(&f, 0, CXL_HDR_SIZE);
        f.len = m.len > CAN_MSG_DATA_MAX ? CAN_MSG_DATA_MAX : m.len;
        f.type = f.len > CXL_CC_MAX_DLEN ? CXL_TYPE_FD : CXL_TYPE_CC;
        if (m.ext.is_extended_mid) {
            f.flags |= CXL_F_EFF;
            f.id = m.mid & CXL_EFF_MASK;
        } else {
            f.id = (m.mid >> d->sff_shift) & CXL_SFF_MASK;
        }
        if (m.ext.is_remote_frame && f.type == CXL_TYPE_CC) {
            f.flags |= CXL_F_RTR;
        }
        memcpy(f.data, m.dat, f.len);
        d->host->rx(d->host->ctx, &f);
    }
    return NULL;
}

static int iocan_init(void **priv, const struct cxl_host *host, const char *opts, uint32_t *caps)
{
    char key[32], val[96], dev[96] = "/dev/can1", rx[128] = "", tx[128] = "";
    struct iocan *d = calloc(1, sizeof(*d));
    if (!d) {
        return ENOMEM;
    }
    d->host = host;
    d->sff_shift = 18;
    *caps = CXL_CAP_CC;

    for (const char *cur = opts; cxl_opt_next(&cur, key, sizeof(key), val, sizeof(val));) {
        if (!strcmp(key, "dev")) snprintf(dev, sizeof(dev), "%s", val);
        else if (!strcmp(key, "rx")) snprintf(rx, sizeof(rx), "%s", val);
        else if (!strcmp(key, "tx")) snprintf(tx, sizeof(tx), "%s", val);
        else if (!strcmp(key, "sff_shift")) d->sff_shift = (unsigned)strtoul(val, NULL, 0) & 31;
        else if (!strcmp(key, "fd")) { if (atoi(val)) *caps |= CXL_CAP_FD; }
        else {
            host->log(CXL_LOG_ERR, "iocan: unknown option '%s'", key);
            free(d);
            return EINVAL;
        }
    }
    if (!rx[0]) snprintf(rx, sizeof(rx), "%s/rx0", dev);
    if (!tx[0]) snprintf(tx, sizeof(tx), "%s/tx0", dev);

    d->rxfd = open(rx, O_RDWR);
    d->txfd = open(tx, O_RDWR);
    if (d->rxfd < 0 || d->txfd < 0) {
        int rc = errno;
        host->log(CXL_LOG_ERR, "iocan: open %s / %s: %s", rx, tx, strerror(rc));
        if (d->rxfd >= 0) close(d->rxfd);
        if (d->txfd >= 0) close(d->txfd);
        free(d);
        return rc;
    }
    *priv = d;
    return 0;
}

static int iocan_start(void *priv)
{
    struct iocan *d = priv;
    d->run = 1;
    return pthread_create(&d->thr, NULL, rx_thread, d);
}

static void iocan_stop(void *priv)
{
    struct iocan *d = priv;
    d->run = 0;
    pthread_cancel(d->thr); /* blocked in devctl */
    pthread_join(d->thr, NULL);
}

static void iocan_fini(void *priv)
{
    struct iocan *d = priv;
    close(d->rxfd);
    close(d->txfd);
    free(d);
}

static int iocan_send(void *priv, const struct cxl_frame *f)
{
    struct iocan *d = priv;
    struct can_msg m;

    if (f->type == CXL_TYPE_XL) {
        return ENOTSUP;
    }
    memset(&m, 0, sizeof(m));
    m.len = (uint8_t)f->len;
    memcpy(m.dat, f->data, f->len);
    if (f->flags & CXL_F_EFF) {
        m.mid = f->id;
        m.ext.is_extended_mid = 1;
    } else {
        m.mid = f->id << d->sff_shift;
    }
    m.ext.is_remote_frame = !!(f->flags & CXL_F_RTR);
    return devctl(d->txfd, CAN_DEVCTL_TX_FRAME_RAW, &m, sizeof(m), NULL);
}

static int iocan_set_bittiming(void *priv, const struct cxl_bittiming *bt)
{
    struct iocan *d = priv;
    if (!bt->nominal.brp) {
        return 0; /* io-can only takes explicit segments; keep the driver's command-line bitrate */
    }
    struct can_devctl_timing t = {
        .ref_clock_freq = 0,
        .bit_rate_prescaler = bt->nominal.brp,
        .sync_jump_width = (uint8_t)bt->nominal.sjw,
        .time_segment_1 = (uint8_t)bt->nominal.tseg1,
        .time_segment_2 = (uint8_t)bt->nominal.tseg2,
    };
    return devctl(d->txfd, CAN_DEVCTL_SET_TIMING, &t, sizeof(t), NULL);
}

const struct cxl_driver_ops cxl_drv_iocan = {
    .name = "iocan",
    .help = "bridge to a QNX io-can driver in raw mode: dev=/dev/can1,sff_shift=18,fd=0|1",
    .caps = CXL_CAP_CC,
    .init = iocan_init,
    .start = iocan_start,
    .stop = iocan_stop,
    .fini = iocan_fini,
    .send = iocan_send,
    .set_bittiming = iocan_set_bittiming,
};
