/*
 * template: starting point for a driver for a real memory-mapped CAN CC/FD/XL
 * controller (e.g. Bosch X_CAN, a CAN XL IP core in an FPGA/SoC, M_CAN for
 * CC/FD only).  The QNX plumbing (register mapping, interrupt thread, TX
 * flow control, bus state reporting) is complete; the controller-specific
 * register accesses are marked HW: and must be filled in from the IP manual.
 *
 * It refuses to start until HW_TEMPLATE_IMPLEMENTED is defined, so it can't
 * poke random memory by accident.
 *
 * Options: base=<phys addr>  register block physical address
 *          size=<bytes>      register block size (default 0x1000)
 *          irq=<n>           interrupt vector
 *          clock=<Hz>        controller core clock (for bit timing)
 */
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <hw/inout.h>

#include "cxl_driver.h"

/* HW: register offsets of the controller (placeholders). */
#define REG_MODE       0x000
#define REG_STATUS     0x004
#define REG_IRQ_STATUS 0x008
#define REG_IRQ_ENABLE 0x00C
#define REG_NBTP       0x010 /* nominal bit timing */
#define REG_DBTP_FD    0x014 /* FD data bit timing */
#define REG_DBTP_XL    0x018 /* XL data bit timing */
#define REG_PWM        0x01C /* XL FAST mode PWM config */
#define REG_TXFIFO     0x100
#define REG_RXFIFO     0x800

#define IRQ_RX         0x01
#define IRQ_TX_DONE    0x02
#define IRQ_BUS_ERR    0x04
#define IRQ_STATE      0x08

struct hwdrv {
    const struct cxl_host *host;
    uint64_t base;
    size_t size;
    int irq;
    uint32_t clock;
    volatile uint8_t *regs;
    int iid;
    struct sigevent ev;
    pthread_t thr;
    volatile int run;
    pthread_mutex_t txlock;
    uint32_t state;
};

static inline uint32_t rd(struct hwdrv *d, unsigned off) { return in32((uintptr_t)(d->regs + off)); }
static inline void wr(struct hwdrv *d, unsigned off, uint32_t v) { out32((uintptr_t)(d->regs + off), v); }

/* HW: pop one frame from the RX FIFO into f. Return 1 if a frame was read. */
static int hw_rx_pop(struct hwdrv *d, struct cxl_frame *f)
{
    (void)d;
    (void)f;
    /*
     * Typical sequence:
     *   if (!(rd(d, REG_STATUS) & RX_FIFO_NOT_EMPTY)) return 0;
     *   header words -> f->type (FDF/XLF bits), f->id, f->flags, f->len (DLC),
     *                   XL: f->sdt, f->vcid, f->af, SEC
     *   payload words -> f->data
     *   hardware timestamp -> f->ts_ns
     *   acknowledge FIFO element
     */
    return 0;
}

/* HW: push one frame into the TX FIFO. Return EAGAIN if full. */
static int hw_tx_push(struct hwdrv *d, const struct cxl_frame *f)
{
    (void)d;
    (void)f;
    /*
     *   if (TX FIFO full) return EAGAIN;
     *   write header (XLF/FDF/BRS/IDE/RTR, id, DLC or XL length-1, SDT, VCID, AF, SEC)
     *   write payload words
     *   request transmission
     */
    return ENOTSUP;
}

/* HW: map controller error counters / status to CXL_STATE_*. */
static uint32_t hw_bus_state(struct hwdrv *d)
{
    (void)d;
    return CXL_STATE_ERROR_ACTIVE;
}

static void *irq_thread(void *arg)
{
    struct hwdrv *d = arg;
    struct cxl_frame f;

    pthread_setname_np(0, "canxl-irq");
    /* Raise priority above normal application threads. */
    pthread_setschedprio(pthread_self(), 21);

    /* SIGEV_INTR events are delivered to the attaching thread, so attach here. */
    ThreadCtl(_NTO_TCTL_IO, 0);
    SIGEV_INTR_INIT(&d->ev);
    d->iid = InterruptAttachEvent(d->irq, &d->ev, _NTO_INTR_FLAGS_TRK_MSK);
    if (d->iid == -1) {
        d->host->log(CXL_LOG_ERR, "template: InterruptAttachEvent(%d): %s", d->irq, strerror(errno));
        d->host->state(d->host->ctx, CXL_STATE_STOPPED);
        return NULL;
    }
    wr(d, REG_IRQ_ENABLE, IRQ_RX | IRQ_TX_DONE | IRQ_BUS_ERR | IRQ_STATE);
    /* HW: leave configuration mode -> bus integration (11 recessive bits) -> error active */

    while (d->run) {
        if (InterruptWait(0, NULL) == -1) {
            continue;
        }
        uint32_t st = rd(d, REG_IRQ_STATUS);
        wr(d, REG_IRQ_STATUS, st); /* HW: write-1-to-clear assumed */

        if (st & IRQ_RX) {
            while (hw_rx_pop(d, &f)) {
                d->host->rx(d->host->ctx, &f);
            }
        }
        if (st & IRQ_BUS_ERR) {
            d->host->bus_error(d->host->ctx, st);
        }
        if (st & IRQ_STATE) {
            d->state = hw_bus_state(d);
            d->host->state(d->host->ctx, d->state);
        }
        InterruptUnmask(d->irq, d->iid);
    }
    return NULL;
}

static int hw_init(void **priv, const struct cxl_host *host, const char *opts, uint32_t *caps)
{
    char key[32], val[64];
    struct hwdrv *d = calloc(1, sizeof(*d));
    if (!d) {
        return ENOMEM;
    }
    d->host = host;
    d->size = 0x1000;
    d->irq = -1;
    d->iid = -1;
    pthread_mutex_init(&d->txlock, NULL);

    for (const char *cur = opts; cxl_opt_next(&cur, key, sizeof(key), val, sizeof(val));) {
        if (!strcmp(key, "base")) d->base = strtoull(val, NULL, 0);
        else if (!strcmp(key, "size")) d->size = strtoul(val, NULL, 0);
        else if (!strcmp(key, "irq")) d->irq = atoi(val);
        else if (!strcmp(key, "clock")) d->clock = (uint32_t)strtoul(val, NULL, 0);
        else {
            free(d);
            return EINVAL;
        }
    }

#ifndef HW_TEMPLATE_IMPLEMENTED
    host->log(CXL_LOG_ERR, "template: register access not implemented - see docs/PORTING_HW_DRIVER.md");
    free(d);
    return ENOTSUP;
#endif

    if (!d->base || d->irq < 0) {
        free(d);
        return EINVAL;
    }
    d->regs = mmap_device_memory(NULL, d->size, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, d->base);
    if (d->regs == MAP_FAILED) {
        int rc = errno;
        free(d);
        return rc;
    }
    /* HW: soft reset, enter configuration mode, read the IP version register. */
    wr(d, REG_IRQ_ENABLE, 0);
    *caps = CXL_CAP_CC | CXL_CAP_FD | CXL_CAP_XL | CXL_CAP_LISTEN | CXL_CAP_LOOPBACK | CXL_CAP_BITTIMING;
    *priv = d;
    return 0;
}

static int hw_start(void *priv)
{
    struct hwdrv *d = priv;
    d->run = 1;
    return pthread_create(&d->thr, NULL, irq_thread, d);
}

static void hw_stop(void *priv)
{
    struct hwdrv *d = priv;
    wr(d, REG_IRQ_ENABLE, 0);
    /* HW: request bus-off / configuration mode */
    d->run = 0;
    pthread_cancel(d->thr);
    pthread_join(d->thr, NULL);
    if (d->iid != -1) {
        InterruptDetach(d->iid);
    }
}

static void hw_fini(void *priv)
{
    struct hwdrv *d = priv;
    munmap_device_memory((void *)d->regs, d->size);
    free(d);
}

static int hw_send(void *priv, const struct cxl_frame *f)
{
    struct hwdrv *d = priv;
    pthread_mutex_lock(&d->txlock);
    int rc = hw_tx_push(d, f);
    pthread_mutex_unlock(&d->txlock);
    return rc;
}

static int hw_set_bittiming(void *priv, const struct cxl_bittiming *bt)
{
    struct hwdrv *d = priv;
    (void)bt;
    if (!d->clock) {
        return EINVAL;
    }
    /*
     * HW: for each phase, if brp==0 derive (brp, tseg1, tseg2, sjw) from
     * clock, bitrate and sample point, then program REG_NBTP / REG_DBTP_FD /
     * REG_DBTP_XL, TDC offsets, and the PWM short/long/offset for XL FAST
     * mode.  Must be done in configuration mode.
     */
    return 0;
}

static int hw_set_mode(void *priv, uint32_t mode)
{
    struct hwdrv *d = priv;
    (void)d;
    (void)mode; /* HW: listen-only (bus monitoring), internal loopback, TMS enable */
    return 0;
}

static uint32_t hw_get_state(void *priv)
{
    return ((struct hwdrv *)priv)->state;
}

const struct cxl_driver_ops cxl_drv_template = {
    .name = "template",
    .help = "skeleton for a memory-mapped CC/FD/XL controller: base=,size=,irq=,clock=",
    .caps = CXL_CAP_CC | CXL_CAP_FD | CXL_CAP_XL,
    .init = hw_init,
    .start = hw_start,
    .stop = hw_stop,
    .fini = hw_fini,
    .send = hw_send,
    .set_bittiming = hw_set_bittiming,
    .set_mode = hw_set_mode,
    .get_state = hw_get_state,
};
