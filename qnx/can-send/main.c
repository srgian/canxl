/*
 * can-send - send CAN CC/FD/XL frames from QNX through /dev/canxlN.
 *
 *   can-send cc 0x123 11223344
 *   can-send cc -e 0x1ABCDE00 DEADBEEF       29-bit id
 *   can-send fd -b 0x456 00112233445566778899AABB
 *   can-send xl -s 0x01 -V 2 -a 0xCAFE 0x100 -l 1500     1500 byte XL frame (counter pattern)
 *   can-send cc 0x100 01 -n 100 -i 10        100 frames, 10 ms apart
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <canxl/canxl.h>

static void usage(const char *prog)
{
    fprintf(stderr,
            "usage: %s <cc|fd|xl> [options] <id> [hexdata]\n"
            "  -d <dev>    device (default /dev/canxl0)\n"
            "  -e          29-bit extended id (CC/FD)\n"
            "  -r          remote frame (CC)\n"
            "  -b          bit rate switch (FD)\n"
            "  -s <sdt>    SDU type (XL, default 0x01)\n"
            "  -V <vcid>   virtual CAN network id (XL)\n"
            "  -a <af>     acceptance field (XL)\n"
            "  -S          simple extended content flag (XL)\n"
            "  -l <len>    payload length, filled with a counter pattern if no hexdata\n"
            "  -n <count>  number of frames (default 1); id is kept, byte 0 counts\n"
            "  -i <ms>     interval between frames\n",
            prog);
}

static int parse_hex(const char *s, uint8_t *out, unsigned max)
{
    unsigned n = 0;
    while (*s) {
        if (*s == ' ' || *s == '.' || *s == ':') {
            s++;
            continue;
        }
        if (!s[1] || n == max) {
            return -1;
        }
        char b[3] = {s[0], s[1], 0};
        char *end;
        out[n++] = (uint8_t)strtoul(b, &end, 16);
        if (*end) {
            return -1;
        }
        s += 2;
    }
    return (int)n;
}

int main(int argc, char **argv)
{
    static struct cxl_frame f;
    const char *dev = NULL;
    int len = -1, opt;
    unsigned long count = 1, interval_ms = 0;

    if (argc < 2) {
        usage(argv[0]);
        return 1;
    }
    memset(&f, 0, sizeof(f));
    if (!strcmp(argv[1], "cc")) f.type = CXL_TYPE_CC;
    else if (!strcmp(argv[1], "fd")) f.type = CXL_TYPE_FD;
    else if (!strcmp(argv[1], "xl")) { f.type = CXL_TYPE_XL; f.sdt = CXL_SDT_CONTENT_BASED; }
    else { usage(argv[0]); return 1; }
    optind = 2;

    /* QNX getopt() stops at the first operand: collect operands manually so
     * options may follow the id / data. */
    const char *operands[2];
    int nops = 0;
    while (optind < argc) {
        if ((opt = getopt(argc, argv, "d:erbs:V:a:Sl:n:i:h")) == -1) {
            if (nops == 2) {
                usage(argv[0]);
                return 1;
            }
            operands[nops++] = argv[optind++];
            continue;
        }
        switch (opt) {
        case 'd': dev = optarg; break;
        case 'e': f.flags |= CXL_F_EFF; break;
        case 'r': f.flags |= CXL_F_RTR; break;
        case 'b': f.flags |= CXL_F_BRS; break;
        case 's': f.sdt = (uint8_t)strtoul(optarg, NULL, 0); break;
        case 'V': f.vcid = (uint8_t)strtoul(optarg, NULL, 0); break;
        case 'a': f.af = (uint32_t)strtoul(optarg, NULL, 0); break;
        case 'S': f.flags |= CXL_F_XL_SEC; break;
        case 'l': len = atoi(optarg); break;
        case 'n': count = strtoul(optarg, NULL, 0); break;
        case 'i': interval_ms = strtoul(optarg, NULL, 0); break;
        default: usage(argv[0]); return 1;
        }
    }
    if (nops == 0) {
        usage(argv[0]);
        return 1;
    }
    f.id = (uint32_t)strtoul(operands[0], NULL, 0);
    if (nops > 1) {
        int n = parse_hex(operands[1], f.data, CXL_XL_MAX_DLEN);
        if (n < 0) {
            fprintf(stderr, "bad hex data '%s'\n", operands[1]);
            return 1;
        }
        f.len = (uint16_t)n;
    }
    if (len >= 0) {
        if (len > (int)CXL_XL_MAX_DLEN) {
            fprintf(stderr, "length too large\n");
            return 1;
        }
        for (int i = f.len; i < len; i++) {
            f.data[i] = (uint8_t)i;
        }
        f.len = (uint16_t)len;
    }
    if (f.type == CXL_TYPE_XL && f.len == 0) {
        f.len = 1;
    }
    int err = cxl_frame_validate(&f);
    if (err) {
        fprintf(stderr, "invalid frame: %s%s\n", strerror(err),
                f.type == CXL_TYPE_FD && err == EMSGSIZE ? " (FD lengths: 0-8,12,16,20,24,32,48,64)" : "");
        return 1;
    }

    int fd = cxl_open(dev, O_WRONLY);
    if (fd < 0) {
        fprintf(stderr, "open %s: %s\n", dev ? dev : "/dev/canxl0", strerror(errno));
        return 1;
    }
    uint8_t first = f.len ? f.data[0] : 0;
    for (unsigned long i = 0; i < count; i++) {
        if (count > 1 && f.len) {
            f.data[0] = (uint8_t)(first + i);
        }
        if (cxl_write(fd, &f) != 0) {
            fprintf(stderr, "write: %s\n", strerror(errno));
            return 1;
        }
        if (interval_ms && i + 1 < count) {
            usleep((useconds_t)(interval_ms * 1000));
        }
    }
    char line[256];
    cxl_frame_format(&f, line, sizeof(line), 16);
    printf("sent %lu x %s\n", count, line);
    close(fd);
    return 0;
}
