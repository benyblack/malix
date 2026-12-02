#include "ulibc.h"

static void send_http(int fd, const char *status, const char *ctype,
                      const char *body, size_t body_len) {
    dprintf(fd,
            "HTTP/1.0 %s\r\n"
            "Server: Malix/0.1.0\r\n"
            "Content-Type: %s\r\n"
            "Content-Length: %lu\r\n"
            "Connection: close\r\n"
            "\r\n",
            status, ctype, (uint64_t)body_len);
    if (body_len > 0) {
        send(fd, body, body_len);
    }
}

static void handle_client(int cfd) {
    char req[1024];
    ssize_t n = recv(cfd, req, sizeof(req) - 1);
    if (n <= 0) {
        return;
    }
    req[n] = '\0';

    /* Parse "GET <path> HTTP/..." */
    if (strncmp(req, "GET ", 4) != 0) {
        const char *msg = "Method Not Allowed\n";
        send_http(cfd, "405 Method Not Allowed", "text/plain", msg, strlen(msg));
        return;
    }

    char *path = req + 4;
    char *sp = strchr(path, ' ');
    if (sp) *sp = '\0';
    char *cr = strchr(path, '\r');
    if (cr) *cr = '\0';

    if (strcmp(path, "/") == 0) {
        struct malix_utsname u;
        struct malix_meminfo mi;
        uname(&u);
        meminfo(&mi);
        int64_t up = uptime_ms();

        /* Format simple HTML status page into a buffer */
        char body[512];
        int fd_pipe[2];
        if (pipe(fd_pipe) == 0) {
            dprintf(fd_pipe[1],
                    "<!doctype html><html><body>"
                    "<h1>Hello from Malix OS!</h1>"
                    "<p>Kernel: %s %s (%s)</p>"
                    "<p>Uptime: %ld ms | Free RAM: %lu KiB</p>"
                    "</body></html>\n",
                    u.sysname, u.release, u.machine, up, mi.free_bytes / 1024UL);
            close(fd_pipe[1]);
            ssize_t blen = read(fd_pipe[0], body, sizeof(body) - 1);
            close(fd_pipe[0]);
            if (blen < 0) blen = 0;
            body[blen] = '\0';
            send_http(cfd, "200 OK", "text/html", body, (size_t)blen);
        } else {
            const char *fb = "Hello from Malix OS!\n";
            send_http(cfd, "200 OK", "text/plain", fb, strlen(fb));
        }
        return;
    }

    if (strcmp(path, "/motd") == 0) {
        int f = open("/etc/motd", O_RDONLY);
        if (f >= 0) {
            char buf[512];
            ssize_t r = read(f, buf, sizeof(buf));
            close(f);
            if (r > 0) {
                send_http(cfd, "200 OK", "text/plain", buf, (size_t)r);
                return;
            }
        }
    }

    const char *nf = "404 Not Found\n";
    send_http(cfd, "404 Not Found", "text/plain", nf, strlen(nf));
}

int main(int argc, char **argv) {
    uint16_t port = (argc >= 2) ? (uint16_t)atoi(argv[1]) : 80U;
    if (port == 0) port = 80U;

    int sfd = socket(AF_INET, SOCK_STREAM, 0);
    if (sfd < 0) {
        dprintf(STDERR_FILENO, "httpd: socket failed (%d)\n", sfd);
        return 1;
    }
    if (bind(sfd, 0, port) < 0) {
        dprintf(STDERR_FILENO, "httpd: bind port %u failed\n", port);
        close(sfd);
        return 1;
    }
    if (listen(sfd, 8) < 0) {
        dprintf(STDERR_FILENO, "httpd: listen failed\n");
        close(sfd);
        return 1;
    }

    printf("[httpd] listening on 10.0.2.15:%u\n", port);

    for (;;) {
        uint32_t pip = 0;
        uint16_t pport = 0;
        int cfd = accept(sfd, &pip, &pport);
        if (cfd < 0) {
            if (cfd == -EINTR) {
                break;
            }
            continue;
        }
        handle_client(cfd);
        close(cfd);
    }

    close(sfd);
    return 0;
}
