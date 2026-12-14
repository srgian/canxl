/*
 * dlt.h - Minimal DLT (COVESA / AUTOSAR Diagnostic Log and Trace) producer.
 *
 * Applications build complete DLT v1 messages (standard header with ECU id,
 * session id and timestamp, extended header, verbose-mode arguments) and send
 * them as UDP datagrams to the local collector `dlt-lite` (127.0.0.1:3491),
 * which serves them to DLT clients such as dlt-viewer or dlt-receive on
 * TCP port 3490 - the standard dlt-daemon port.
 *
 *   cxl_dlt_init("CRT", "CAN consumer");
 *   cxl_dlt_log("MAIN", CXL_DLT_INFO, "reattached to %s", dev);
 *
 *   struct cxl_dlt_msg m;                       // structured message
 *   cxl_dlt_begin(&m, "FRM", CXL_DLT_DEBUG);
 *   cxl_dlt_add_str(&m, "RX");
 *   cxl_dlt_add_u32_hex(&m, frame.id);
 *   cxl_dlt_add_raw(&m, frame.data, frame.len);
 *   cxl_dlt_send(&m);
 *
 * Logging never blocks: if the collector is not running, messages are dropped.
 * The encoder (cxl_dlt_*_encode) is portable and unit tested on the host.
 */
#ifndef CANXL_DLT_H
#define CANXL_DLT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CXL_DLT_TCP_PORT   3490u  /* clients (dlt-viewer) connect here */
#define CXL_DLT_LOCAL_PORT 3491u  /* local UDP ingest of the collector */
#define CXL_DLT_ECU_ID     "QCXL" /* default ECU id */
#define CXL_DLT_MAX_MSG    1400u

/* log levels (DLT MTIN for message type LOG) */
#define CXL_DLT_FATAL   1
#define CXL_DLT_ERROR   2
#define CXL_DLT_WARN    3
#define CXL_DLT_INFO    4
#define CXL_DLT_DEBUG   5
#define CXL_DLT_VERBOSE 6

/* standard header type flags */
#define DLT_HTYP_UEH  0x01u
#define DLT_HTYP_MSBF 0x02u
#define DLT_HTYP_WEID 0x04u
#define DLT_HTYP_WSID 0x08u
#define DLT_HTYP_WTMS 0x10u
#define DLT_HTYP_VER1 0x20u

/* verbose argument type info */
#define DLT_TYPE_BOOL 0x00000010u
#define DLT_TYPE_SINT 0x00000020u
#define DLT_TYPE_UINT 0x00000040u
#define DLT_TYPE_STRG 0x00000200u
#define DLT_TYPE_RAWD 0x00000400u
#define DLT_TYLE_8    1u
#define DLT_TYLE_16   2u
#define DLT_TYLE_32   3u
#define DLT_TYLE_64   4u
#define DLT_SCOD_UTF8 0x00008000u
#define DLT_SCOD_HEX  0x00010000u

/* Offset of the first verbose argument in an encoded message. */
#define CXL_DLT_HDR_SIZE (4u + 4u + 4u + 4u + 10u)

struct cxl_dlt_msg {
    uint8_t  buf[CXL_DLT_MAX_MSG];
    size_t   len;      /* bytes used, including headers */
    unsigned nargs;
    int      level;
    int      overflow; /* an argument did not fit and was truncated/dropped */
};

/* -- portable encoder ------------------------------------------------------ */

/* Starts a verbose LOG message. ctid: context id, up to 4 chars. */
void cxl_dlt_msg_init(struct cxl_dlt_msg *m, int level);
int  cxl_dlt_add_str(struct cxl_dlt_msg *m, const char *s);
int  cxl_dlt_add_u32(struct cxl_dlt_msg *m, uint32_t v);
int  cxl_dlt_add_u32_hex(struct cxl_dlt_msg *m, uint32_t v);
int  cxl_dlt_add_u64(struct cxl_dlt_msg *m, uint64_t v);
int  cxl_dlt_add_raw(struct cxl_dlt_msg *m, const void *data, size_t n);

/* Fills in the headers. tmsp: 0.1 ms units since boot. Returns total length. */
size_t cxl_dlt_msg_finish(struct cxl_dlt_msg *m, uint8_t mcnt, const char *ecu, uint32_t session_id,
                          uint32_t tmsp, const char *apid, const char *ctid);

/* Storage header ("DLT\1" + seconds + microseconds + ECU) used by .dlt files. */
#define CXL_DLT_STORAGE_HDR_SIZE 16u
void cxl_dlt_storage_hdr(uint8_t out[CXL_DLT_STORAGE_HDR_SIZE], uint32_t sec, uint32_t usec, const char *ecu);

/* -- producer API (talks to the local collector) ------------------------- */

/* Returns 0 on success. apid: application id (up to 4 chars). */
int  cxl_dlt_init(const char *apid, const char *description);
void cxl_dlt_set_level(int max_level);      /* default CXL_DLT_DEBUG */
int  cxl_dlt_enabled(int level);
void cxl_dlt_log(const char *ctid, int level, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
void cxl_dlt_begin(struct cxl_dlt_msg *m, int level);
void cxl_dlt_send(struct cxl_dlt_msg *m, const char *ctid);
uint64_t cxl_dlt_dropped(void);

#ifdef __cplusplus
}
#endif
#endif /* CANXL_DLT_H */
