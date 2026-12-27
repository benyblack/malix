#include "ulibc.h"

/* ln: a link, a name which stands for the path it names.
 *
 *     ln -s <target> <link>
 *
 * A symbolic link only, as `ln -s` makes one: a file of the kind of a link
 * whose content is the path of what it names, and whoever goes through the
 * name goes to what it names.  A hard link, a second name of one inode, is
 * not made: Malix's own interface has no call for it.  Where the link is to
 * be and something is there already, nothing is replaced. */

int main(int argc, char **argv) {
    if (argc != 4 || strcmp(argv[1], "-s") != 0) {
        dprintf(STDERR_FILENO, "usage: ln -s <target> <link>\n");
        return 2;
    }
    const char *target = argv[2];
    const char *link = argv[3];
    if (symlink(target, link) < 0) {
        struct malix_stat st;
        if (lstat(link, &st) == 0) {
            dprintf(STDERR_FILENO, "ln: %s: something is there already\n", link);
        } else {
            dprintf(STDERR_FILENO, "ln: cannot make the link %s\n", link);
        }
        return 1;
    }
    return 0;
}
