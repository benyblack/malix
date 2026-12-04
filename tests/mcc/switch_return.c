/* return inside switch inside loops; declarations inside switch bodies */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

/* return inside switch inside loop: loop must be abandoned cleanly */
static int find_pair(const int *data, int len) {
    int i;
    for (i = 0; i < len - 1; i++) {
        switch (data[i]) {
        case 7:
            if (data[i + 1] == 7) {
                return i;
            }
            break;
        case 13:
            return -2;
        default:
            break;
        }
    }
    return -1;
}

/* switch whose cases declare variables */
static int scoped(int x) {
    switch (x) {
    case 1: {
        int local = 10;
        local += x;
        return local;
    }
    case 2: {
        long wide = 20L;
        wide *= 3;
        return (int)wide;
    }
    default: {
        int dflt = -1;
        return dflt;
    }
    }
}

/* loop that calls the switch-return helper repeatedly */
static int scan(int *data, int len) {
    int hits = 0;
    int i;
    for (i = 0; i < len; i++) {
        switch (data[i]) {
        case 7:
        case 13:
            hits++;
            break;
        default:
            continue;
        }
        hits += 100;
    }
    return hits;
}

int main(void) {
    int d1[6] = {1, 7, 2, 7, 7, 3};
    pi("pair", find_pair(d1, 6));
    int d2[4] = {1, 2, 13, 4};
    pi("pair2", find_pair(d2, 4));
    int d3[3] = {1, 2, 3};
    pi("pair3", find_pair(d3, 3));

    pi("s1", scoped(1));
    pi("s2", scoped(2));
    pi("s3", scoped(3));

    int e1[5] = {7, 1, 13, 7, 5};
    pi("scan", scan(e1, 5));
    pi("scan2", scan(d3, 3));

    /* return from nested double loop with switch */
    static const int grid[3][3] = {
        {1, 2, 3},
        {4, 13, 6},
        {7, 8, 9},
    };
    int i, j;
    int found = -5;
    for (i = 0; i < 3; i++) {
        for (j = 0; j < 3; j++) {
            switch (grid[i][j]) {
            case 13:
                found = i * 10 + j;
                i = 3;
                break;
            default:
                break;
            }
            if (found >= 0) {
                break;
            }
        }
    }
    pi("grid_found", found);
    return 0;
}
