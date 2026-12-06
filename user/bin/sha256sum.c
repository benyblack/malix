#include "ulibc.h"

/* sha256sum: the SHA-256 of files, in the form coreutils prints it:
 *
 *     sha256sum out/malix.img
 *     3fd1...e2  out/malix.img
 *
 * The hash is FIPS 180-4.  A build made on Malix is compared with one made
 * on the host by this line: the same bytes, the same number.
 *
 *     sha256sum -o out/malix.img.sha256 out/malix.img
 *
 * writes the lines to a file instead of the terminal.  A kernel is installed
 * on the disk with that file beside it (selfhost/Makefile, install), and
 * make has no shell here to redirect with. */

static const uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
    0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
    0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
    0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
    0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

struct sha256 {
    uint32_t h[8];
    uint64_t len;      /* bytes so far */
    uint8_t  buf[64];  /* a block that is not complete yet */
    uint32_t n;
};

static uint32_t ror(uint32_t x, int n) {
    return (x >> n) | (x << (32 - n));
}

static void sha256_init(struct sha256 *s) {
    s->h[0] = 0x6a09e667; s->h[1] = 0xbb67ae85;
    s->h[2] = 0x3c6ef372; s->h[3] = 0xa54ff53a;
    s->h[4] = 0x510e527f; s->h[5] = 0x9b05688c;
    s->h[6] = 0x1f83d9ab; s->h[7] = 0x5be0cd19;
    s->len = 0;
    s->n = 0;
}

static void sha256_block(struct sha256 *s, const uint8_t *p) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)p[4 * i] << 24) | ((uint32_t)p[4 * i + 1] << 16) |
               ((uint32_t)p[4 * i + 2] << 8) | (uint32_t)p[4 * i + 3];
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3];
    uint32_t e = s->h[4], f = s->h[5], g = s->h[6], h = s->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = ror(e, 6) ^ ror(e, 11) ^ ror(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + S1 + ch + K[i] + w[i];
        uint32_t S0 = ror(a, 2) ^ ror(a, 13) ^ ror(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d;
    s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}

static void sha256_update(struct sha256 *s, const uint8_t *p, size_t n) {
    s->len += n;
    while (n > 0) {
        uint32_t take = 64 - s->n;
        if ((size_t)take > n) {
            take = (uint32_t)n;
        }
        memcpy(s->buf + s->n, p, take);
        s->n += take;
        p += take;
        n -= take;
        if (s->n == 64) {
            sha256_block(s, s->buf);
            s->n = 0;
        }
    }
}

static void sha256_final(struct sha256 *s, uint8_t out[32]) {
    uint64_t bits = s->len * 8;
    uint8_t pad = 0x80;
    uint8_t zero = 0;
    sha256_update(s, &pad, 1);
    while (s->n != 56) {
        sha256_update(s, &zero, 1);
    }
    uint8_t tail[8];
    for (int i = 0; i < 8; i++) {
        tail[i] = (uint8_t)(bits >> (56 - 8 * i));
    }
    sha256_update(s, tail, 8);
    for (int i = 0; i < 8; i++) {
        out[4 * i] = (uint8_t)(s->h[i] >> 24);
        out[4 * i + 1] = (uint8_t)(s->h[i] >> 16);
        out[4 * i + 2] = (uint8_t)(s->h[i] >> 8);
        out[4 * i + 3] = (uint8_t)(s->h[i]);
    }
}

static void hex(const uint8_t digest[32], char out[65]) {
    static const char digits[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out[2 * i] = digits[digest[i] >> 4];
        out[2 * i + 1] = digits[digest[i] & 15];
    }
    out[64] = '\0';
}

static void print_hex(int out, const uint8_t digest[32], const char *name) {
    char h[65];
    hex(digest, h);
    dprintf(out, "%s  %s\n", h, name);
}

/* hash of a file; -1 when it cannot be read (the reason is printed) */
static int hash_file(const char *path, uint8_t digest[32]) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        dprintf(STDERR_FILENO, "sha256sum: %s: cannot open\n", path);
        return -1;
    }
    static uint8_t buf[64 * 1024];
    struct sha256 s;
    sha256_init(&s);
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0) {
            dprintf(STDERR_FILENO, "sha256sum: %s: read error\n", path);
            close(fd);
            return -1;
        }
        if (n == 0) {
            break;
        }
        sha256_update(&s, buf, (size_t)n);
    }
    close(fd);
    sha256_final(&s, digest);
    return 0;
}

int main(int argc, char **argv) {
    /* The numbers of the standard's examples: the tool checks itself
     * before it is trusted with a comparison */
    struct sha256 s;
    uint8_t d[32];
    char h[65];
    sha256_init(&s);
    sha256_final(&s, d);
    hex(d, h);
    if (strcmp(h, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") != 0) {
        dprintf(STDERR_FILENO, "sha256sum: self-test failed (empty)\n");
        return 2;
    }
    sha256_init(&s);
    sha256_update(&s, (const uint8_t *)"abc", 3);
    sha256_final(&s, d);
    hex(d, h);
    if (strcmp(h, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") != 0) {
        dprintf(STDERR_FILENO, "sha256sum: self-test failed (abc)\n");
        return 2;
    }

    /* -o FILE: the lines go there, made afresh, in place of the terminal */
    const char *usage = "usage: sha256sum [-o FILE] <file>...\n";
    int first = 1;
    const char *out_path = NULL;
    if (argc > 1 && strcmp(argv[1], "-o") == 0) {
        if (argc < 4) {
            dprintf(STDERR_FILENO, "%s", usage);
            return 2;
        }
        out_path = argv[2];
        first = 3;
    }
    if (argc <= first) {
        dprintf(STDERR_FILENO, "%s", usage);
        return 2;
    }
    int out = STDOUT_FILENO;
    if (out_path) {
        out = open_mode(out_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (out < 0) {
            dprintf(STDERR_FILENO, "sha256sum: %s: cannot create\n", out_path);
            return 2;
        }
    }
    int rc = 0;
    for (int i = first; i < argc; i++) {
        if (hash_file(argv[i], d) == 0) {
            print_hex(out, d, argv[i]);
        } else {
            rc = 1;
        }
    }
    if (out_path) {
        close(out);
    }
    return rc;
}
