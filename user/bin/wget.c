#include "ulibc.h"

int main(int argc, char **argv) {
    if (argc < 3) {
        dprintf(STDERR_FILENO, "usage: wget <ipv4> <port> [path]\n");
        return 1;
    }

    uint32_t ip = 0;
    if (!parse_ipv4(argv[1], &ip)) {
        dprintf(STDERR_FILENO, "wget: invalid IPv4 '%s'\n", argv[1]);
        return 1;
    }
    uint16_t port = (uint16_t)atoi(argv[2]);
    const char *path = (argc >= 4) ? argv[3] : "/";

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        dprintf(STDERR_FILENO, "wget: socket failed\n");
        return 1;
    }
    if (connect(fd, ip, port) < 0) {
        dprintf(STDERR_FILENO, "wget: connect to %s:%u failed\n", argv[1], port);
        close(fd);
        return 1;
    }

    dprintf(fd, "GET %s HTTP/1.0\r\nHost: %s\r\nConnection: close\r\n\r\n", path, argv[1]);

    static char buf[4096]; /* a page: what one recv brings through the kernel */
    ssize_t n;
    while ((n = recv(fd, buf, sizeof(buf))) > 0) {
        write(STDOUT_FILENO, buf, (size_t)n);
    }
    close(fd);
    return 0;
}
