/* Fuzz the frame wire format (virtual bus datagrams from any host on the LAN):
 * decode must never crash, and decode -> encode must reproduce the input bytes exactly. */
#include <assert.h>
#include <string.h>
#include <canxl/canxl.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static struct cxl_frame f;
    static uint8_t out[CXL_WIRE_HDR_SIZE + CXL_XL_MAX_DLEN];
    size_t used = cxl_wire_decode(data, size, &f);
    if (used) {
        assert(used <= size && f.len <= CXL_XL_MAX_DLEN);
        size_t n = cxl_wire_encode(&f, out, sizeof(out));
        assert(n == used && memcmp(out, data, used) == 0);
        (void)cxl_frame_validate(&f);
        char line[256];
        cxl_frame_format(&f, line, sizeof(line), 64);
    }
    return 0;
}
