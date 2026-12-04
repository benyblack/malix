/* pointer-to-pointer and argv-style traversal */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    int x = 42;
    int *p = &x;
    int **pp = &p;
    int ***ppp = &pp;

    pi("d1", *p);
    pi("d2", **pp);
    pi("d3", ***ppp);
    ***ppp = 55;
    pi("set", x);
    **pp = **pp + 1;
    pi("set2", x);

    /* re-point through double indirection */
    int y = 100;
    *pp = &y;
    pi("rep", **pp);
    pi("rep2", *p);
    pi("same", (long)(p == &y));

    /* argv-style: array of strings walked with char** */
    static char row0[] = "first";
    static char row1[] = "second";
    static char row2[] = "third";
    char *rows[3];
    rows[0] = row0;
    rows[1] = row1;
    rows[2] = row2;
    char **rp = rows;
    pi("cnt", 3);
    int total = 0;
    char **rp_end = rows + 3;
    while (rp < rp_end) {
        total += (int)strlen(*rp);
        printf("row=%s\n", *rp);
        rp++;
    }
    pi("total", total);

    /* modify through char** */
    rp = rows;
    (*rp)[0] = 'F';
    printf("row0=%s\n", row0);
    rp[1][1] = 'E';
    printf("row1=%s\n", row1);

    /* double pointer into malloc'd grid */
    int **grid = (int **)malloc(3 * sizeof(int *));
    int i, j;
    for (i = 0; i < 3; i++) {
        grid[i] = (int *)malloc(4 * sizeof(int));
        for (j = 0; j < 4; j++) {
            grid[i][j] = i * 10 + j;
        }
    }
    int gsum = 0;
    for (i = 0; i < 3; i++) {
        for (j = 0; j < 4; j++) {
            gsum += grid[i][j];
        }
    }
    pi("gsum", gsum);
    pi("cell", grid[2][3]);
    grid[1][1] = 99;
    pi("cell2", grid[1][1]);
    /* free the rows and the table (runtime no-ops, but must link) */
    for (i = 0; i < 3; i++) {
        free(grid[i]);
    }
    free(grid);
    pi("done", 1);
    return 0;
}
