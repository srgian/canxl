/*
 * cxl_driver.h - Driver interface between the dev-canxl core (resource
 * manager, client queues, filtering, statistics) and a CAN controller
 * back-end (virtual bus, QNX io-can bridge, or a real CAN CC/FD/XL controller)
 * plus an optional transceiver driver.
 *
 *            clients (open/read/write/devctl/poll on /dev/canxlN)
 *                                   |
 *                         +--------------------+
 *                         |   dev-canxl core   |   single-threaded dispatch
 *                         +--------------------+
 *              send/config  |               ^  host->rx() / host->state()
 *                           v               |  (any thread, any context
 *                  +---------------------------+  except an ISR)
 *                  |  struct cxl_driver_ops    |  controller back-end
 *                  +---------------------------+
 *                           |  struct cxl_xcvr_ops  (STB/EN/MODE pins, SPI, ...)
 *                           v
 *                      CAN transceiver  ===== bus =====
 *
 * Rules for driver writers (see docs/PORTING_HW_DRIVER.md):
 *  - init() parses options and maps the hardware; it must not go bus-on.
 *  - start() goes bus-on and starts the driver's own RX/IRQ thread(s).
 *  - send() is called from the core dispatch thread.  Queue the frame into a
 *    TX buffer/FIFO and return 0, or EAGAIN when full (the core reports it to
 *    the writer).  Never block for bus arbitration.
 *  - Every received frame is passed to host->rx(); the core copies it, so the
 *    driver may reuse its buffer right away.  Set ts_ns if the controller has
 *    timestamps, otherwise leave it 0 and the core stamps it.
 *  - Report bus state changes (error passive, bus-off, ...) via host->state().
 */
#ifndef CXL_DRIVER_H
#define CXL_DRIVER_H

#include <stdarg.h>
#include <stdint.h>
#include <canxl/canxl.h>

#define CXL_LOG_ERR   0
#define CXL_LOG_WARN  1
#define CXL_LOG_INFO  2
#define CXL_LOG_DEBUG 3

/* Services the core provides to the drivers. */
struct cxl_host {
    void *ctx;
    void (*rx)(void *ctx, const struct cxl_frame *f);
    void (*state)(void *ctx, uint32_t state);
    void (*bus_error)(void *ctx, uint32_t err_flags);
    void (*log)(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
};

/* ------------------------------------------------------- transceiver ----- */

enum cxl_xcvr_mode {
    CXL_XCVR_SLEEP = 0,
    CXL_XCVR_STANDBY,
    CXL_XCVR_NORMAL,
    CXL_XCVR_LISTEN_ONLY,
};

struct cxl_xcvr_ops {
    const char *name;
    const char *help;
    int  (*init)(void **priv, const struct cxl_host *host, const char *opts);
    int  (*set_mode)(void *priv, enum cxl_xcvr_mode mode);
    /*
     * CAN XL only: switch between SIC mode (arbitration, CC/FD compatible)
     * and FAST mode (PWM-coded XL data phase).  Controllers with transceiver
     * mode switching (TMS) toggle the MODE pin automatically per frame; this
     * hook is for transceivers where software must enable that feature.
     */
    int  (*set_xl_fast)(void *priv, int enable);
    void (*fini)(void *priv);
};

/* ------------------------------------------------- controller driver ----- */

struct cxl_driver_ops {
    const char *name;
    const char *help;     /* option summary printed by "dev-canxl -h" */
    uint32_t    caps;     /* CXL_CAP_* (may be refined by init via *caps_out) */

    int      (*init)(void **priv, const struct cxl_host *host, const char *opts, uint32_t *caps_out);
    int      (*start)(void *priv);
    void     (*stop)(void *priv);
    void     (*fini)(void *priv);

    int      (*send)(void *priv, const struct cxl_frame *f);
    int      (*set_bittiming)(void *priv, const struct cxl_bittiming *bt);  /* optional */
    int      (*set_mode)(void *priv, uint32_t mode);                       /* optional */
    uint32_t (*get_state)(void *priv);                                     /* optional */
};

/* Registered drivers (drivers.c). */
extern const struct cxl_driver_ops *const cxl_drivers[];
extern const struct cxl_xcvr_ops *const cxl_xcvrs[];

const struct cxl_driver_ops *cxl_driver_find(const char *name);
const struct cxl_xcvr_ops *cxl_xcvr_find(const char *name);

/*
 * Option parsing helper: iterates "key=value,key2=value2,flag" strings.
 * Returns 1 and fills key/val (val may be "") while items remain, else 0.
 */
int cxl_opt_next(const char **cursor, char *key, size_t klen, char *val, size_t vlen);

#endif /* CXL_DRIVER_H */
