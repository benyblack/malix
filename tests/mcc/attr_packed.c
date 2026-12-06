/* __attribute__((packed)): no padding between the members, whatever their
 * natural alignment -- the offsets and sizes a wire format needs */
#include <ulibc.h>
#include <stddef.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

struct ip_hdr {
    uint8_t  ver_ihl;
    uint8_t  tos;
    uint16_t total_len;
    uint32_t saddr;
    uint32_t daddr;
} __attribute__((packed));

struct __attribute__((packed)) tail {
    char c;
    long l;
};

union __attribute__((packed)) pu {
    char c[5];
    long l;
};

struct plain { char c; int i; };

static struct ip_hdr gh = { 0x45, 0, 0x1234, 0x01020304, 0x05060708 };

int main(void) {
    pi("ip_size", (long)sizeof(struct ip_hdr));               /* 12 */
    pi("ip_tos", (long)offsetof(struct ip_hdr, tos));         /* 1 */
    pi("ip_len", (long)offsetof(struct ip_hdr, total_len));   /* 2 */
    pi("ip_saddr", (long)offsetof(struct ip_hdr, saddr));     /* 4 */
    pi("ip_daddr", (long)offsetof(struct ip_hdr, daddr));     /* 8 */
    pi("ip_align", (long)_Alignof(struct ip_hdr));            /* 1 */
    pi("tail_size", (long)sizeof(struct tail));               /* 9 */
    pi("tail_l", (long)offsetof(struct tail, l));             /* 1 */
    pi("union_size", (long)sizeof(union pu));                 /* 8 */
    pi("union_align", (long)_Alignof(union pu));              /* 1 */
    pi("plain_size", (long)sizeof(struct plain));             /* 8 */
    pi("plain_i", (long)offsetof(struct plain, i));           /* 4 */

    struct ip_hdr h;
    memset(&h, 0, sizeof(h));
    h.total_len = 0x1234;
    h.daddr = 0x0A0B0C0D;
    unsigned char *p = (unsigned char *)&h;
    pi("len_lo", p[2]);                                       /* 0x34 */
    pi("len_hi", p[3]);                                       /* 0x12 */
    pi("daddr_b0", p[8]);                                     /* 0x0D */
    pi("daddr_b3", p[11]);                                    /* 0x0A */

    unsigned char *g = (unsigned char *)&gh;
    pi("global_len", (long)(g[2] | (g[3] << 8)));             /* 0x1234 */
    pi("global_saddr", (long)(g[4] | (g[5] << 8) | (g[6] << 16) |
                              ((long)g[7] << 24)));           /* 0x01020304 */

    struct tail a[3];
    a[0].l = 1;
    a[1].c = 2;
    a[2].l = 3;
    pi("stride", (long)((char *)&a[1] - (char *)&a[0]));      /* 9 */
    pi("array_size", (long)sizeof(a));                       /* 27 */
    a[1].l = 0x1122334455667788L;
    pi("array_bytes", (long)((unsigned char *)a)[9]);         /* 0x88 */
    return 0;
}
