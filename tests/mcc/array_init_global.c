/* global and static arrays with full/partial/nested initializers */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static int g_full[5] = {1, 2, 3, 4, 5};
static int g_partial[5] = {10, 20};
static int g_zero[5] = {0};
static int g_flat[2][3] = {{1, 2, 3}, {4, 5, 6}};
static long g_longs[3] = {-1L, 0x7fffffffffffffffL, 1234567890123L};
static char g_str[3][6] = {"ab", "cde", "f"};
static int g_sized[] = {9, 8, 7, 6};
static const char *g_strs[3] = {"AA", "BBB", "C"};

int g_pub[3] = {100, 200, 300};

static int counter_array[4];

int main(void) {
    pi("f", g_full[4]);
    pi("p", g_partial[0] * 10 + g_partial[1]);
    pi("p2", g_partial[4]);
    pi("z", g_zero[3]);
    pi("fl", g_flat[1][2] * 100 + g_flat[0][1] * 10 + g_flat[1][0]);
    pi("l", g_longs[1] == 0x7fffffffffffffffL);
    pi("l2", g_longs[2]);
    printf("s0=%s\n", g_str[0]);
    printf("s1=%s\n", g_str[1]);
    pi("s2", g_str[2][0]);
    pi("sized", (long)(sizeof(g_sized) / sizeof(g_sized[0])));
    pi("sized2", g_sized[3]);
    pi("strs", (long)(strlen(g_strs[0]) + strlen(g_strs[1]) + strlen(g_strs[2])));
    printf("s=%s\n", g_strs[1]);
    pi("pub", g_pub[1]);

    /* static array mutated across iterations */
    int i;
    for (i = 0; i < 4; i++) {
        counter_array[i] += i + 1;
    }
    pi("c", counter_array[0] + counter_array[3]);

    /* sizeof checks */
    pi("sz1", (long)sizeof(g_full));
    pi("sz2", (long)sizeof(g_flat));
    pi("sz3", (long)sizeof(g_str));
    pi("sz4", (long)sizeof(g_strs));

    /* static local array inside function (zeros once, keeps values) */
    static int memo[8];
    static int filled = 0;
    int j;
    for (; filled < 8; filled++) {
        memo[filled] = filled * filled;
    }
    int sum = 0;
    for (j = 0; j < 8; j++) {
        sum += memo[j];
    }
    pi("memo", sum);
    /* second block: same storage again */
    static int again[4] = {1, 1, 1, 1};
    again[0] += 1;
    pi("again", again[0] + again[1]);
    return 0;
}
