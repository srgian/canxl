/* Fuzz the virtual CAN bus receive path as dev-canxl and can-consumer run it on a datagram
 * from any host on the LAN: magic check, wire decode, frame validation (the driver core drops
 * invalid frames), then the consumer's formatting and DLT frame trace encoding. */
#include <arpa/inet.h>
#include <string.h>
#include <canxl/canxl.h>
#include <canxl/dlt.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static struct cxl_frame f;
    uint32_t magic;
    if (size < 4 || (memcpy(&magic, data, 4), ntohl(magic) != CXL_VCAN_MAGIC) || size == 4) {
        return 0;
    }
    if (!cxl_wire_decode(data + 4, size - 4, &f) || cxl_frame_validate(&f) != 0) {
        return 0;
    }
    char hdr[160];
    cxl_frame_format(&f, hdr, sizeof(hdr), 0);
    struct cxl_dlt_msg m;
    cxl_dlt_msg_init(&m, CXL_DLT_DEBUG);
    cxl_dlt_add_str(&m, "RX");
    cxl_dlt_add_str(&m, hdr);
    cxl_dlt_add_raw(&m, f.data, f.len > 64 ? 64 : f.len);
    cxl_dlt_msg_finish(&m, 1, CXL_DLT_ECU_ID, 1, 1, "CRT", "FRM");
    return 0;
}
