#include "ulibc.h"

int main(int argc, char **argv) {
    bool newline = true;
    int start = 1;
    if (argc > 1 && strcmp(argv[1], "-n") == 0) {
        newline = false;
        start = 2;
    }
    for (int i = start; i < argc; i++) {
        if (i > start) {
            putchar(' ');
        }
        write(STDOUT_FILENO, argv[i], strlen(argv[i]));
    }
    if (newline) {
        putchar('\n');
    }
    return 0;
}
