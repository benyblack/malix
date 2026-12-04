/* multi-dimensional arrays: indexing, layout, sizeof, initialization */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static int g_grid[2][3] = {
    {1, 2, 3},
    {4, 5, 6},
};

static char g_names[3][9] = {
    "one",
    "two",
    "three333",
};

int main(void) {
    int m[3][4];
    int i, j;
    for (i = 0; i < 3; i++) {
        for (j = 0; j < 4; j++) {
            m[i][j] = i * 10 + j;
        }
    }
    pi("m01", m[0][1]);
    pi("m12", m[1][2]);
    pi("m23", m[2][3]);
    pi("sz", (long)sizeof(m));
    pi("szrow", (long)sizeof(m[0]));
    pi("szel", (long)m[2][1] * 0 + (long)sizeof(m[0][0]));

    /* flat walk proves row-major layout */
    int *flat = &m[0][0];
    int ok = 1;
    for (i = 0; i < 12; i++) {
        if (flat[i] != (i / 4) * 10 + (i % 4)) {
            ok = 0;
        }
    }
    pi("flat", ok);

    /* 3D array */
    int cube[2][3][2];
    int k;
    for (i = 0; i < 2; i++) {
        for (j = 0; j < 3; j++) {
            for (k = 0; k < 2; k++) {
                cube[i][j][k] = i * 100 + j * 10 + k;
            }
        }
    }
    pi("cube", cube[1][2][1]);
    pi("cubesz", (long)sizeof(cube));
    pi("cube_ptr", (long)(&cube[1][0][0] == &cube[0][0][0] + 6));

    /* partial initialization */
    int part[3][2] = {{1}, {2, 3}};
    pi("part", part[0][0] * 10000 + part[0][1] * 1000 + part[1][0] * 100
               + part[1][1] * 10 + part[2][0]);
    int flat2[2][3] = {1, 2, 3, 4, 5, 6};
    pi("flat2", flat2[1][0] * 100 + flat2[0][2] * 10 + flat2[1][2]);

    /* 2D char arrays with string initializers */
    printf("n0=%s\n", g_names[0]);
    printf("n1=%s\n", g_names[1]);
    pi("n2len", (long)strlen(g_names[2]));
    pi("n0c", g_names[0][2]);
    g_names[0][2] = '4';
    printf("n0=%s\n", g_names[0]);

    /* global 2D array */
    pi("gg", g_grid[1][2] * 10 + g_grid[0][0]);
    g_grid[0][1] = 20;
    pi("gg2", g_grid[0][1]);

    /* pointer arithmetic across rows */
    int *p = &m[1][0];
    pi("row1", p[3]);
    pi("nextrow", *(p + 4));
    pi("diff", (long)(&m[2][0] - &m[0][0]));
    return 0;
}
