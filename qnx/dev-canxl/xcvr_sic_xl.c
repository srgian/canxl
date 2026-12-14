/*
 * sic-xl: generic pin-controlled CAN SIC / SIC XL transceiver
 * (e.g. NXP TJA1465, TJA1463, Infineon TLE9371-class parts).
 *
 * Pins:  STB  (standby, active low on most parts)
 *        EN   (enable / normal mode)
 *        MODE (SIC XL: FAST mode select, driven by the controller's TMS output
 *              when the controller supports transceiver mode switching)
 *
 * Each pin is written through a path (for example a GPIO resource manager
 * node such as /dev/gpio/<n>/value).  Pins without a path are simulated and
 * only logged, which is what the QEMU image uses.
 *
 * Options: stb=<path>,en=<path>,mode=<path>,stb_active_low=0|1
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cxl_driver.h"

struct sic {
    const struct cxl_host *host;
    char stb[96], en[96], mode[96];
    int stb_active_low;
    enum cxl_xcvr_mode cur;
    int fast;
};

static int pin_write(struct sic *s, const char *name, const char *path, int v)
{
    if (!path[0]) {
        s->host->log(CXL_LOG_DEBUG, "sic-xl: (sim) %s=%d", name, v);
        return 0;
    }
    int fd = open(path, O_WRONLY);
    if (fd < 0) {
        int rc = errno;
        s->host->log(CXL_LOG_ERR, "sic-xl: %s (%s): %s", name, path, strerror(rc));
        return rc;
    }
    int rc = write(fd, v ? "1" : "0", 1) == 1 ? 0 : errno;
    close(fd);
    return rc;
}

static int sic_init(void **priv, const struct cxl_host *host, const char *opts)
{
    char key[32], val[96];
    struct sic *s = calloc(1, sizeof(*s));
    if (!s) {
        return ENOMEM;
    }
    s->host = host;
    s->stb_active_low = 1;
    for (const char *cur = opts; cxl_opt_next(&cur, key, sizeof(key), val, sizeof(val));) {
        if (!strcmp(key, "stb")) snprintf(s->stb, sizeof(s->stb), "%s", val);
        else if (!strcmp(key, "en")) snprintf(s->en, sizeof(s->en), "%s", val);
        else if (!strcmp(key, "mode")) snprintf(s->mode, sizeof(s->mode), "%s", val);
        else if (!strcmp(key, "stb_active_low")) s->stb_active_low = atoi(val);
        else {
            free(s);
            return EINVAL;
        }
    }
    s->cur = CXL_XCVR_STANDBY;
    *priv = s;
    return 0;
}

static int sic_set_mode(void *priv, enum cxl_xcvr_mode mode)
{
    static const char *const names[] = {"sleep", "standby", "normal", "listen-only"};
    struct sic *s = priv;
    int stb_asserted = (mode == CXL_XCVR_SLEEP || mode == CXL_XCVR_STANDBY);
    int en = (mode == CXL_XCVR_NORMAL || mode == CXL_XCVR_LISTEN_ONLY || mode == CXL_XCVR_SLEEP);
    int rc = pin_write(s, "STB", s->stb, s->stb_active_low ? !stb_asserted : stb_asserted);
    if (!rc) {
        rc = pin_write(s, "EN", s->en, en);
    }
    if (!rc) {
        s->cur = mode;
        s->host->log(CXL_LOG_INFO, "sic-xl: transceiver -> %s", names[mode & 3]);
    }
    return rc;
}

static int sic_set_xl_fast(void *priv, int enable)
{
    struct sic *s = priv;
    s->fast = !!enable;
    return pin_write(s, "MODE", s->mode, s->fast);
}

static void sic_fini(void *priv)
{
    free(priv);
}

const struct cxl_xcvr_ops cxl_xcvr_sic_xl = {
    .name = "sic-xl",
    .help = "pin-controlled SIC/SIC XL transceiver: stb=<path>,en=<path>,mode=<path>,stb_active_low=",
    .init = sic_init,
    .set_mode = sic_set_mode,
    .set_xl_fast = sic_set_xl_fast,
    .fini = sic_fini,
};
