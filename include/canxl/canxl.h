/*
 * canxl.h - Public API of the CAN / CAN FD / CAN XL stack for QNX.
 *
 * One frame structure carries all three CAN generations:
 *   - CAN CC (classic, ISO 11898-1:2015 "CBFF/CEFF"): 11/29-bit id, 0..8 bytes
 *   - CAN FD: 11/29-bit id, 0..64 bytes (DLC-quantised), BRS/ESI flags
 *   - CAN XL (CiA 610-1): 11-bit priority id, 1..2048 bytes, SDT, VCID, AF, SEC
 *
 * Applications talk to the resource manager /dev/canxlN with plain
 * open/read/write/devctl/poll.  One read() returns one frame, one write()
 * sends one frame.  The byte layout seen by read()/write() is exactly
 * struct cxl_frame truncated to CXL_HDR_SIZE + len.
 */
#ifndef CANXL_CANXL_H
#define CANXL_CANXL_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifdef __QNXNTO__
#include <devctl.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------- frame -- */

#define CXL_TYPE_CC 0u /* classic CAN */
#define CXL_TYPE_FD 1u /* CAN FD */
#define CXL_TYPE_XL 2u /* CAN XL */
#define CXL_TYPE_COUNT 3u

#define CXL_CC_MAX_DLEN 8u
#define CXL_FD_MAX_DLEN 64u
#define CXL_XL_MIN_DLEN 1u
#define CXL_XL_MAX_DLEN 2048u

#define CXL_SFF_MASK 0x000007FFu /* 11-bit base id / XL priority id */
#define CXL_EFF_MASK 0x1FFFFFFFu /* 29-bit extended id */

/* cxl_frame.flags */
#define CXL_F_EFF    0x01u /* CC/FD: 29-bit extended identifier */
#define CXL_F_RTR    0x02u /* CC:    remote transmission request */
#define CXL_F_BRS    0x04u /* FD:    bit rate switch */
#define CXL_F_ESI    0x08u /* FD:    error state indicator */
#define CXL_F_XL_SEC 0x10u /* XL:    simple extended content */
#define CXL_F_XL_RRS 0x20u /* XL:    remote request substitution */
#define CXL_F_ECHO   0x40u /* RX:    echo of a frame this client sent */
#define CXL_F_TX     0x80u /* RX:    frame originated on this node (any client) */

/* Well-known CAN XL SDU types (CiA 611-1) */
#define CXL_SDT_CONTENT_BASED  0x01u /* content-based addressing */
#define CXL_SDT_CC_FD          0x03u /* CAN CC / CAN FD (mapped tunnelling) */
#define CXL_SDT_ETH_FRAME      0x04u /* IEEE 802.3 MAC frame */
#define CXL_SDT_ETH_FRAME_EXT  0x05u /* IEEE 802.3 MAC frame, extended */
#define CXL_SDT_CC             0x06u /* CAN CC tunnelling */
#define CXL_SDT_FD             0x07u /* CAN FD tunnelling */
#define CXL_SDT_MULTI_PDU      0x08u /* CiA 611-2 multi-PDU */
#define CXL_SDT_AUTOSAR_PDU    0x09u /* AUTOSAR multi-PDU */
#define CXL_SDT_CANSEC_KAP     0x0Au /* CiA 613-2 CANsec key agreement */

struct cxl_frame {
    uint8_t  type;   /* CXL_TYPE_* */
    uint8_t  flags;  /* CXL_F_* */
    uint16_t len;    /* payload length in bytes */
    uint32_t id;     /* CC/FD: 11/29-bit id. XL: 11-bit priority id */
    uint8_t  sdt;    /* XL: SDU type */
    uint8_t  vcid;   /* XL: virtual CAN network id */
    uint16_t rsv;    /* must be zero */
    uint32_t af;     /* XL: acceptance field */
    uint64_t ts_ns;  /* RX timestamp (CLOCK_MONOTONIC ns), set by the driver */
    uint8_t  data[CXL_XL_MAX_DLEN];
};

#define CXL_HDR_SIZE offsetof(struct cxl_frame, data) /* 24 bytes */
#define CXL_MAX_FRAME_SIZE sizeof(struct cxl_frame)

static inline size_t cxl_frame_size(const struct cxl_frame *f)
{
    return CXL_HDR_SIZE + f->len;
}

/* Returns 0 if the frame is well formed, otherwise an errno value. */
int cxl_frame_validate(const struct cxl_frame *f);

/* Round a payload length up to the next valid CAN FD length. */
unsigned cxl_fd_len_round(unsigned len);

/* CAN FD DLC <-> length */
unsigned cxl_fd_dlc2len(unsigned dlc);
unsigned cxl_fd_len2dlc(unsigned len);

const char *cxl_type_name(unsigned type);

/* Human readable one-liner, e.g. "XL  prio=0x123 sdt=0x01 vcid=0 af=0x0 len=100 ...". */
int cxl_frame_format(const struct cxl_frame *f, char *buf, size_t cap, unsigned max_data);

/* ------------------------------------------------------------ wire form -- */
/*
 * Big-endian, packed serialisation of a frame used on the network
 * (virtual CAN UDP bus, test tools, Wireshark dissector), version 2:
 *
 *   0  u8  type      1 u8 flags   2 u8 sdt   3 u8 vcid
 *   4  u32 id
 *   8  u32 af
 *   12 u64 ts_ns
 *   20 u32 len       \ length-prefixed payload (see docs/FORMATS.md)
 *   24 data[len]     /
 */
#define CXL_WIRE_HDR_SIZE 24u

/* Returns encoded size, or 0 if cap is too small. */
size_t cxl_wire_encode(const struct cxl_frame *f, uint8_t *buf, size_t cap);
/* Returns consumed bytes, or 0 on malformed/short input. */
size_t cxl_wire_decode(const uint8_t *buf, size_t n, struct cxl_frame *f);

/* Virtual CAN bus datagram: 4-byte magic followed by one wire frame. */
#define CXL_VCAN_MAGIC   0x43584C32u /* "CXL2" (wire format version 2) */
#define CXL_VCAN_PORT    29536u

/* ---------------------------------------------------------- capabilities -- */

#define CXL_CAP_CC        0x0001u
#define CXL_CAP_FD        0x0002u
#define CXL_CAP_XL        0x0004u
#define CXL_CAP_LOOPBACK  0x0010u
#define CXL_CAP_LISTEN    0x0020u /* listen-only / monitoring mode */
#define CXL_CAP_BITTIMING 0x0040u /* bit timing is configurable */
#define CXL_CAP_XCVR      0x0080u /* transceiver control available */
#define CXL_CAP_VIRTUAL   0x8000u /* not real hardware */

/* controller modes (CXL_DEVCTL_SET_MODE) */
#define CXL_MODE_NORMAL      0x0000u
#define CXL_MODE_LISTEN_ONLY 0x0001u
#define CXL_MODE_LOOPBACK    0x0002u
#define CXL_MODE_FD_NON_ISO  0x0004u
#define CXL_MODE_XL_TMS      0x0008u /* XL transceiver mode switching (FAST mode / PWM) */

/* bus/controller state */
#define CXL_STATE_STOPPED       0u
#define CXL_STATE_ERROR_ACTIVE  1u
#define CXL_STATE_ERROR_WARNING 2u
#define CXL_STATE_ERROR_PASSIVE 3u
#define CXL_STATE_BUS_OFF       4u

/* Bit timing of one phase. Either bitrate (driver computes segments) or explicit segments. */
struct cxl_bt_phase {
    uint32_t bitrate;    /* bit/s, 0 = keep */
    uint16_t sample_pt;  /* per mille, e.g. 800; 0 = driver default */
    uint16_t brp;        /* explicit prescaler, 0 = derive from bitrate */
    uint16_t tseg1;
    uint16_t tseg2;
    uint16_t sjw;
    uint16_t tdco;       /* transmitter delay compensation offset (data phases) */
};

struct cxl_bittiming {
    struct cxl_bt_phase nominal; /* arbitration phase, CC/FD/XL */
    struct cxl_bt_phase fd_data; /* FD data phase */
    struct cxl_bt_phase xl_data; /* XL data phase */
    uint32_t pwm_short;          /* XL FAST mode PWM: short phase (clock ticks), 0 = default */
    uint32_t pwm_long;
    uint32_t pwm_offset;
};

/* ------------------------------------------------------------- devctl ---- */

#define CXL_MAX_FILTERS 16u

struct cxl_filter {
    uint32_t id;
    uint32_t mask;      /* frame passes if (frame.id & mask) == (id & mask) */
    uint8_t  types;     /* bitmask of (1u << CXL_TYPE_*); 0 = all types */
    uint8_t  vcid;      /* XL only: required VCID when vcid_en */
    uint8_t  vcid_en;
    uint8_t  rsv;
};

struct cxl_filter_set {
    uint32_t count;     /* 0 = receive everything */
    struct cxl_filter f[CXL_MAX_FILTERS];
};

struct cxl_stats {
    uint64_t rx_frames[CXL_TYPE_COUNT];
    uint64_t tx_frames[CXL_TYPE_COUNT];
    uint64_t rx_bytes;
    uint64_t tx_bytes;
    uint64_t rx_dropped;   /* queue overflow (this client for client stats) */
    uint64_t tx_errors;
    uint64_t bus_errors;
    uint32_t state;        /* CXL_STATE_* */
    uint32_t clients;
};

struct cxl_dev_info {
    char     name[32];     /* device name, e.g. "canxl0" */
    char     backend[32];  /* backend driver, e.g. "vcan-udp" */
    char     xcvr[32];     /* transceiver driver, "" if none */
    uint32_t caps;         /* CXL_CAP_* */
    uint32_t mode;         /* CXL_MODE_* */
    uint32_t state;        /* CXL_STATE_* */
    uint32_t rsv;
    struct cxl_bittiming bt;
};

#ifdef __QNXNTO__
#define CXL_DCMD_BASE 0x40
#define CXL_DEVCTL_SET_FILTERS   __DIOT(_DCMD_MISC, CXL_DCMD_BASE + 0, struct cxl_filter_set)
#define CXL_DEVCTL_GET_STATS     __DIOF(_DCMD_MISC, CXL_DCMD_BASE + 1, struct cxl_stats)   /* device totals */
#define CXL_DEVCTL_GET_CSTATS    __DIOF(_DCMD_MISC, CXL_DCMD_BASE + 2, struct cxl_stats)   /* this client */
#define CXL_DEVCTL_GET_INFO      __DIOF(_DCMD_MISC, CXL_DCMD_BASE + 3, struct cxl_dev_info)
#define CXL_DEVCTL_SET_BITTIMING __DIOT(_DCMD_MISC, CXL_DCMD_BASE + 4, struct cxl_bittiming)
#define CXL_DEVCTL_SET_MODE      __DIOT(_DCMD_MISC, CXL_DCMD_BASE + 5, uint32_t)
#define CXL_DEVCTL_SET_RECV_OWN  __DIOT(_DCMD_MISC, CXL_DCMD_BASE + 6, uint32_t)
#define CXL_DEVCTL_FLUSH_RX      __DION(_DCMD_MISC, CXL_DCMD_BASE + 7)
#define CXL_DEVCTL_SET_RXQ_LEN   __DIOT(_DCMD_MISC, CXL_DCMD_BASE + 8, uint32_t)
#endif

/* ------------------------------------------------------ client library --- */

int     cxl_open(const char *path, int oflags);                /* path NULL = /dev/canxl0 */
ssize_t cxl_read(int fd, struct cxl_frame *f);                 /* bytes, -1 on error */
int     cxl_write(int fd, const struct cxl_frame *f);          /* 0 / -1 */
int     cxl_set_filters(int fd, const struct cxl_filter *f, unsigned n);
int     cxl_get_stats(int fd, struct cxl_stats *st, int client);
int     cxl_get_info(int fd, struct cxl_dev_info *info);
int     cxl_set_bittiming(int fd, const struct cxl_bittiming *bt);
int     cxl_set_mode(int fd, uint32_t mode);
int     cxl_set_recv_own(int fd, int enable);
int     cxl_set_rxq_len(int fd, uint32_t frames);               /* per-client RX queue */

uint64_t cxl_now_ns(void);

/*
 * Scheduling: spec "<prio>[f|r|o]" e.g. "30f" (SCHED_FIFO 30), "10r" (SCHED_RR 10).
 * Applies to the calling thread; threads created afterwards inherit it.
 * Returns 0, or an errno value.
 */
int cxl_set_sched(const char *spec);
/* Human readable "prio/policy" of the calling thread, e.g. "30f". */
const char *cxl_sched_str(char *buf, size_t cap);

/* ------------------------------------------------------- latency stats --- */
/*
 * Records latencies (ns) into a ring of recent samples plus log2 histogram.
 * Percentiles are computed over the last CXL_LAT_RING samples.
 */
#define CXL_LAT_RING    16384u
#define CXL_LAT_BUCKETS 16u /* bucket i: [2^i, 2^(i+1)) microseconds, bucket 0 includes < 1 us */

struct cxl_lat {
    uint64_t count, sum_ns;
    uint32_t min_ns, max_ns;
    uint32_t idx;
    uint32_t hist[CXL_LAT_BUCKETS];
    uint32_t ring[CXL_LAT_RING];
};

struct cxl_lat_summary {
    uint64_t count;
    uint64_t min_ns, avg_ns, p50_ns, p90_ns, p99_ns, p999_ns, max_ns;
    uint32_t hist[CXL_LAT_BUCKETS];
};

void cxl_lat_reset(struct cxl_lat *l);
void cxl_lat_add(struct cxl_lat *l, uint64_t ns);
void cxl_lat_summary(const struct cxl_lat *l, struct cxl_lat_summary *s);

#ifdef __cplusplus
}
#endif
#endif /* CANXL_CANXL_H */
