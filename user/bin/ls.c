#include "ulibc.h"

static void list_dir(const char *path) {
    struct malix_stat st;
    if (stat(path, &st) < 0) {
        dprintf(STDERR_FILENO, "ls: %s: no such file or directory\n", path);
        return;
    }
    if (st.type != FT_DIR) {
        printf("%-6u %s\n", st.size, path);
        return;
    }

    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        dprintf(STDERR_FILENO, "ls: cannot open %s\n", path);
        return;
    }

    struct malix_dirent entries[64];
    int count = 0;
    while (count < 64) {
        int r = readdir(fd, (uint32_t)count, &entries[count]);
        if (r <= 0) {
            break;
        }
        count++;
    }
    close(fd);

    /* Simple insertion sort by name */
    for (int i = 1; i < count; i++) {
        struct malix_dirent key = entries[i];
        int j = i - 1;
        while (j >= 0 && strcmp(entries[j].name, key.name) > 0) {
            entries[j + 1] = entries[j];
            j--;
        }
        entries[j + 1] = key;
    }

    for (int i = 0; i < count; i++) {
        char kind = '-';
        if (entries[i].type == FT_DIR) kind = 'd';
        else if (entries[i].type == FT_DEV) kind = 'c';
        printf("%c %7u %s%s\n", kind, entries[i].size, entries[i].name,
               entries[i].type == FT_DIR ? "/" : "");
    }
}

int main(int argc, char **argv) {
    if (argc < 2) {
        list_dir(".");
        return 0;
    }
    for (int i = 1; i < argc; i++) {
        if (argc > 2) {
            printf("%s:\n", argv[i]);
        }
        list_dir(argv[i]);
    }
    return 0;
}
