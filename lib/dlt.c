/*
 * dlt.c - Minimal DLT producer (see include/canxl/dlt.h).
 */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <canxl/canxl.h>
#include <canxl/dlt.h>

/* ------------------------------------------------------------- encoder -- */

static void put16le(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32le(uint8_t *p, uint32_t v) { put16le(p, (uint16_t)v); put16le(p + 2, (uint16_t)(v >> 16)); }
static void put16be(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void put32be(uint8_t *p, uint32_t v) { put16be(p, (uint16_t)(v >> 16)); put16be(p + 2, (uint16_t)v); }

static void put_id(uint8_t *p, const char *id)
{
    /* DLT ids are 4 bytes, zero padded */
    memset(p, 0, 4);
    for (unsigned i = 0; id && i < 4 && id[i]; i++) {
        p[i] = (uint8_t)id[i];
    }
}

void cxl_dlt_msg_init(struct cxl_dlt_msg *m, int level)
{
    m->len = CXL_DLT_HDR_SIZE;
    m->nargs = 0;
    m->level = level;
    m->overflow = 0;
}

static uint8_t *arg_space(struct cxl_dlt_msg *m, size_t n)
{
    if (m->len + n > sizeof(m->buf)) {
        m->overflow = 1;
        return NULL;
    }
    uint8_t *p = m->buf + m->len;
    m->len += n;
    m->nargs++;
    return p;
}

static int add_var(struct cxl_dlt_msg *m, uint32_t type, const void *data, size_t n, int nul)
{
    size_t room = sizeof(m->buf) - m->len;
    if (room < 4 + 2 + (size_t)nul + 1) {
        m->overflow = 1;
        return -1;
    }
    if (4 + 2 + n + (size_t)nul > room) { /* truncate to fit */
        n = room - 4 - 2 - (size_t)nul;
        m->overflow = 1;
    }
    uint8_t *p = arg_space(m, 4 + 2 + n + (size_t)nul);
    put32le(p, type);
    put16le(p + 4, (uint16_t)(n + (size_t)nul));
    if (n) {
        memcpy(p + 6, data, n);
    }
    if (nul) {
        p[6 + n] = 0;
    }
    return 0;
}

int cxl_dlt_add_str(struct cxl_dlt_msg *m, const char *s)
{
    return add_var(m, DLT_TYPE_STRG | DLT_SCOD_UTF8, s, strlen(s), 1);
}

int cxl_dlt_add_raw(struct cxl_dlt_msg *m, const void *data, size_t n)
{
    return add_var(m, DLT_TYPE_RAWD, data, n, 0);
}

static int add_u32t(struct cxl_dlt_msg *m, uint32_t type, uint32_t v)
{
    uint8_t *p = arg_space(m, 8);
    if (!p) {
        return -1;
    }
    put32le(p, type);
    put32le(p + 4, v);
    return 0;
}

int cxl_dlt_add_u32(struct cxl_dlt_msg *m, uint32_t v) { return add_u32t(m, DLT_TYPE_UINT | DLT_TYLE_32, v); }
int cxl_dlt_add_u32_hex(struct cxl_dlt_msg *m, uint32_t v)
{
    return add_u32t(m, DLT_TYPE_UINT | DLT_TYLE_32 | DLT_SCOD_HEX, v);
}

int cxl_dlt_add_u64(struct cxl_dlt_msg *m, uint64_t v)
{
    uint8_t *p = arg_space(m, 12);
    if (!p) {
        return -1;
    }
    put32le(p, DLT_TYPE_UINT | DLT_TYLE_64);
    put32le(p + 4, (uint32_t)v);
    put32le(p + 8, (uint32_t)(v >> 32));
    return 0;
}

size_t cxl_dlt_msg_finish(struct cxl_dlt_msg *m, uint8_t mcnt, const char *ecu, uint32_t session_id,
                          uint32_t tmsp, const char *apid, const char *ctid)
{
    uint8_t *p = m->buf;
    p[0] = DLT_HTYP_UEH | DLT_HTYP_WEID | DLT_HTYP_WSID | DLT_HTYP_WTMS | DLT_HTYP_VER1;
    p[1] = mcnt;
    put16be(p + 2, (uint16_t)m->len);
    put_id(p + 4, ecu);
    put32be(p + 8, session_id);
    put32be(p + 12, tmsp);
    /* extended header: verbose, message type LOG (0), level as MTIN */
    p[16] = (uint8_t)(0x01u | (0u << 1) | ((unsigned)(m->level & 0x0F) << 4));
    p[17] = (uint8_t)(m->nargs > 255 ? 255 : m->nargs);
    put_id(p + 18, apid);
    put_id(p + 22, ctid);
    return m->len;
}

void cxl_dlt_storage_hdr(uint8_t out[CXL_DLT_STORAGE_HDR_SIZE], uint32_t sec, uint32_t usec, const char *ecu)
{
    out[0] = 'D';
    out[1] = 'L';
    out[2] = 'T';
    out[3] = 0x01;
    put32le(out + 4, sec);
    put32le(out + 8, usec);
    put_id(out + 12, ecu);
}

/* ------------------------------------------------------------ producer -- */

static struct {
    int sock;
    char apid[5];
    char ecu[5];
    uint8_t mcnt;
    uint32_t session;
    int max_level;
    uint64_t dropped;
    struct sockaddr_in to;
} d = {.sock = -1, .max_level = CXL_DLT_DEBUG};

int cxl_dlt_init(const char *apid, const char *description)
{
    snprintf(d.apid, sizeof(d.apid), "%s", apid);
    snprintf(d.ecu, sizeof(d.ecu), "%s", CXL_DLT_ECU_ID);
    d.session = (uint32_t)getpid();
    d.sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (d.sock < 0) {
        return -1;
    }
    memset(&d.to, 0, sizeof(d.to));
    d.to.sin_family = AF_INET;
    d.to.sin_port = htons(CXL_DLT_LOCAL_PORT);
    d.to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
#ifdef __QNXNTO__
    d.to.sin_len = sizeof(d.to);
#endif
    if (description) {
        cxl_dlt_log("INIT", CXL_DLT_INFO, "%s started (pid %u): %s", d.apid, (unsigned)d.session, description);
    }
    return 0;
}

void cxl_dlt_set_level(int max_level) { d.max_level = max_level; }

int cxl_dlt_enabled(int level) { return d.sock >= 0 && level <= d.max_level; }

uint64_t cxl_dlt_dropped(void) { return d.dropped; }

void cxl_dlt_begin(struct cxl_dlt_msg *m, int level) { cxl_dlt_msg_init(m, level); }

void cxl_dlt_send(struct cxl_dlt_msg *m, const char *ctid)
{
    if (!cxl_dlt_enabled(m->level)) {
        return;
    }
    uint32_t tmsp = (uint32_t)(cxl_now_ns() / 100000ull);
    size_t n = cxl_dlt_msg_finish(m, d.mcnt++, d.ecu, d.session, tmsp, d.apid, ctid);
    if (sendto(d.sock, m->buf, n, MSG_DONTWAIT, (struct sockaddr *)&d.to, sizeof(d.to)) < 0) {
        d.dropped++;
    }
}

void cxl_dlt_log(const char *ctid, int level, const char *fmt, ...)
{
    if (!cxl_dlt_enabled(level)) {
        return;
    }
    struct cxl_dlt_msg m;
    char text[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    cxl_dlt_msg_init(&m, level);
    cxl_dlt_add_str(&m, text);
    cxl_dlt_send(&m, ctid);
}
