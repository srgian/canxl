/*
 * Driver registry.  To add a driver for a real controller, implement a
 * struct cxl_driver_ops (start from drv_template.c) and list it here.
 */
#include <string.h>

#include "cxl_driver.h"

extern const struct cxl_driver_ops cxl_drv_vcan_udp;
extern const struct cxl_driver_ops cxl_drv_iocan;
extern const struct cxl_driver_ops cxl_drv_template;

extern const struct cxl_xcvr_ops cxl_xcvr_sic_xl;

const struct cxl_driver_ops *const cxl_drivers[] = {
    &cxl_drv_vcan_udp,
    &cxl_drv_iocan,
    &cxl_drv_template,
    NULL,
};

const struct cxl_xcvr_ops *const cxl_xcvrs[] = {
    &cxl_xcvr_sic_xl,
    NULL,
};

const struct cxl_driver_ops *cxl_driver_find(const char *name)
{
    for (unsigned i = 0; cxl_drivers[i]; i++) {
        if (strcmp(cxl_drivers[i]->name, name) == 0) {
            return cxl_drivers[i];
        }
    }
    return NULL;
}

const struct cxl_xcvr_ops *cxl_xcvr_find(const char *name)
{
    for (unsigned i = 0; cxl_xcvrs[i]; i++) {
        if (strcmp(cxl_xcvrs[i]->name, name) == 0) {
            return cxl_xcvrs[i];
        }
    }
    return NULL;
}

int cxl_opt_next(const char **cursor, char *key, size_t klen, char *val, size_t vlen)
{
    const char *p = *cursor;
    while (*p == ',') {
        p++;
    }
    if (!*p) {
        return 0;
    }
    const char *end = strchr(p, ',');
    if (!end) {
        end = p + strlen(p);
    }
    const char *eq = memchr(p, '=', (size_t)(end - p));
    const char *kend = eq ? eq : end;

    size_t n = (size_t)(kend - p) < klen - 1 ? (size_t)(kend - p) : klen - 1;
    memcpy(key, p, n);
    key[n] = '\0';
    if (eq) {
        n = (size_t)(end - eq - 1) < vlen - 1 ? (size_t)(end - eq - 1) : vlen - 1;
        memcpy(val, eq + 1, n);
        val[n] = '\0';
    } else {
        val[0] = '\0';
    }
    *cursor = end;
    return 1;
}
