#include "ulibc.h"

/* ln: a link, another name for a file.
 *
 *     ln <file> <link>
 *     ln -s <target> <link>
 *
 * The first is a hard link: a second name of the one file, made on a disk of
 * ext2.  The two names are one file then, and what is written through one is
 * read through the other, until the last of the names goes.  The tree in RAM
 * keeps none, and the link is not made there.  The second is a symbolic link,
 * as `ln -s` makes one: a file of the kind of a link whose content is the path
 * of what it names, and whoever goes through the name goes to what it names.
 * Where the link is to be and something is there already, nothing is
 * replaced. */

int main(int argc, char **argv) {
    int symbolic = (argc == 4 && strcmp(argv[1], "-s") == 0);
    if (argc != 3 && !symbolic) {
        dprintf(STDERR_FILENO, "usage: ln <file> <link>\n       ln -s <target> <link>\n");
        return 2;
    }
    const char *target = argv[argc - 2];
    const char *linkpath = argv[argc - 1];
    if ((symbolic ? symlink(target, linkpath) : link(target, linkpath)) < 0) {
        struct malix_stat st;
        if (lstat(linkpath, &st) == 0) {
            dprintf(STDERR_FILENO, "ln: %s: something is there already\n", linkpath);
        } else if (!symbolic && lstat(target, &st) < 0) {
            dprintf(STDERR_FILENO, "ln: %s: no such file\n", target);
        } else {
            dprintf(STDERR_FILENO, "ln: cannot make the link %s\n", linkpath);
        }
        return 1;
    }
    return 0;
}
