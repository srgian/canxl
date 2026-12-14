/*
 * Host-side unit tests for the portable parts: frame validation, wire
 * format, DLT message encoding and latency statistics.
 *   make hosttest
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <stdlib.h>

#include <canxl/canxl.h>
#include <canxl/dlt.h>

static int failures, checks;
#define CHECK(c)                                                               \
    do {                                                                       \
        checks++;                                                              \
        if (!(c)) {                                                            \
            failures++;                                                        \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
        }                                                                      \
    } while (0)

static void test_validate(void)
{
    struct cxl_frame f;
    memset(&f, 0, sizeof(f));
    f.type = CXL_TYPE_CC; f.id = 0x7FF; f.len = 8;
    CHECK(cxl_frame_validate(&f) == 0);
    f.id = 0x800;
    CHECK(cxl_frame_validate(&f) == EINVAL);
    f.flags = CXL_F_EFF; f.id = 0x1FFFFFFF;
    CHECK(cxl_frame_validate(&f) == 0);
    f.len = 9;
    CHECK(cxl_frame_validate(&f) == EMSGSIZE);

    f.type = CXL_TYPE_FD; f.flags = CXL_F_BRS; f.id = 0x123; f.len = 12;
    CHECK(cxl_frame_validate(&f) == 0);
    f.len = 13;
    CHECK(cxl_frame_validate(&f) == EMSGSIZE);
    f.len = 64;
    CHECK(cxl_frame_validate(&f) == 0);
    f.flags |= CXL_F_RTR;
    CHECK(cxl_frame_validate(&f) == EINVAL);

    f.type = CXL_TYPE_XL; f.flags = 0; f.id = 0x7FF; f.len = 2048;
    CHECK(cxl_frame_validate(&f) == 0);
    f.len = 0;
    CHECK(cxl_frame_validate(&f) == EMSGSIZE);
    f.len = 2049;
    CHECK(cxl_frame_validate(&f) == EMSGSIZE);
    f.len = 1; f.flags = CXL_F_EFF;
    CHECK(cxl_frame_validate(&f) == EINVAL);

    CHECK(cxl_fd_len_round(9) == 12);
    CHECK(cxl_fd_len_round(33) == 48);
    CHECK(cxl_fd_len2dlc(64) == 15);
    CHECK(CXL_HDR_SIZE == 24);
}

static void test_wire(void)
{
    static struct cxl_frame a, b;
    static uint8_t buf[CXL_WIRE_HDR_SIZE + CXL_XL_MAX_DLEN];
    memset(&a, 0, sizeof(a));
    a.type = CXL_TYPE_XL; a.flags = CXL_F_XL_SEC; a.id = 0x2A5; a.sdt = 0x05; a.vcid = 7;
    a.af = 0xDEADBEEF; a.ts_ns = 0x0102030405060708ull; a.len = 2048;
    for (unsigned i = 0; i < a.len; i++) a.data[i] = (uint8_t)(i * 7);
    size_t n = cxl_wire_encode(&a, buf, sizeof(buf));
    CHECK(n == CXL_WIRE_HDR_SIZE + 2048);
    /* v2 layout: type flags sdt vcid | id | af | ts_ns | len (u32, right before data) | data */
    CHECK(buf[0] == 2 && buf[1] == CXL_F_XL_SEC && buf[2] == 0x05 && buf[3] == 7);
    CHECK(buf[4] == 0 && buf[6] == 0x02 && buf[7] == 0xA5 && buf[8] == 0xDE && buf[11] == 0xEF);
    CHECK(buf[12] == 0x01 && buf[19] == 0x08);
    CHECK(buf[20] == 0 && buf[21] == 0 && buf[22] == 0x08 && buf[23] == 0x00 && buf[24] == 0 && buf[25] == 7);
    CHECK(cxl_wire_decode(buf, n, &b) == n);
    CHECK(memcmp(&a, &b, CXL_HDR_SIZE + a.len) == 0);
    CHECK(cxl_wire_decode(buf, n - 1, &b) == 0);
    CHECK(cxl_wire_encode(&a, buf, 100) == 0);
    buf[21] = 0x01; /* length 0x10800 > 2048: rejected even if enough bytes follow */
    CHECK(cxl_wire_decode(buf, n, &b) == 0);
}

static void test_dlt(void)
{
    struct cxl_dlt_msg m;
    cxl_dlt_msg_init(&m, CXL_DLT_INFO);
    CHECK(cxl_dlt_add_str(&m, "hi") == 0);
    CHECK(cxl_dlt_add_u32_hex(&m, 0x123) == 0);
    const uint8_t raw[3] = {0xAA, 0xBB, 0xCC};
    CHECK(cxl_dlt_add_raw(&m, raw, 3) == 0);
    size_t n = cxl_dlt_msg_finish(&m, 7, "QCXL", 0x01020304, 0x0A0B0C0D, "CRT", "FRM");
    /* 26 header + str(4+2+3) + u32(4+4) + raw(4+2+3) */
    CHECK(n == 26 + 9 + 8 + 9);
    const uint8_t *b = m.buf;
    CHECK(b[0] == 0x3D && b[1] == 7 && b[2] == 0 && b[3] == n);
    CHECK(!memcmp(b + 4, "QCXL", 4));
    CHECK(b[8] == 1 && b[11] == 4 && b[12] == 0x0A && b[15] == 0x0D);
    CHECK(b[16] == (0x01 | (CXL_DLT_INFO << 4)) && b[17] == 3);
    CHECK(!memcmp(b + 18, "CRT\0", 4) && !memcmp(b + 22, "FRM\0", 4));
    /* string arg: type 0x00008200 LE, len 3, "hi\0" */
    CHECK(b[26] == 0x00 && b[27] == 0x82 && b[28] == 0x00 && b[29] == 0x00 && b[30] == 3 && b[31] == 0);
    CHECK(!memcmp(b + 32, "hi", 3));
    /* uint32 hex: type 0x00010043, value LE */
    CHECK(b[35] == 0x43 && b[36] == 0x00 && b[37] == 0x01 && b[39] == 0x23 && b[40] == 0x01);
    /* raw: type 0x400 */
    CHECK(b[43] == 0x00 && b[44] == 0x04 && b[47] == 3 && b[49] == 0xAA && b[51] == 0xCC);

    /* oversize string is truncated, never overflows */
    char big[2000];
    memset(big, 'x', sizeof(big) - 1);
    big[sizeof(big) - 1] = 0;
    cxl_dlt_msg_init(&m, CXL_DLT_WARN);
    cxl_dlt_add_str(&m, big);
    CHECK(m.overflow && m.len <= CXL_DLT_MAX_MSG && m.nargs == 1);
    CHECK(cxl_dlt_add_u32(&m, 1) == -1);

    uint8_t sh[CXL_DLT_STORAGE_HDR_SIZE];
    cxl_dlt_storage_hdr(sh, 0x11223344, 5, "QCXL");
    CHECK(!memcmp(sh, "DLT\x01", 4) && sh[4] == 0x44 && sh[7] == 0x11 && sh[8] == 5 && !memcmp(sh + 12, "QCXL", 4));
}

static void test_latency(void)
{
    static struct cxl_lat l;
    struct cxl_lat_summary s;
    cxl_lat_reset(&l);
    cxl_lat_summary(&l, &s);
    CHECK(s.count == 0 && s.max_ns == 0);
    for (unsigned i = 1; i <= 1000; i++) {
        cxl_lat_add(&l, i * 1000ull); /* 1..1000 us */
    }
    cxl_lat_summary(&l, &s);
    CHECK(s.count == 1000 && s.min_ns == 1000 && s.max_ns == 1000000);
    CHECK(s.avg_ns == 500500 && s.p50_ns == 500000 && s.p99_ns == 990000);
    CHECK(s.hist[0] == 1 && s.hist[1] == 2 && s.hist[9] == 489); /* [512,1024) us */
    /* ring wraps: only the newest CXL_LAT_RING samples count for percentiles */
    for (unsigned i = 0; i < CXL_LAT_RING; i++) {
        cxl_lat_add(&l, 7000);
    }
    cxl_lat_summary(&l, &s);
    CHECK(s.p999_ns == 7000 && s.max_ns == 1000000);
    CHECK(cxl_set_sched("abc") == EINVAL && cxl_set_sched("10x") == EINVAL);
}

int main(void)
{
    test_validate();
    test_wire();
    test_dlt();
    test_latency();
    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
