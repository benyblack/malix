/* static tables mixing strings and nested structs: the classic "driver
 * table" pattern with switch-based dispatch */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

enum HOp {
    H_ADD,
    H_SUB,
    H_MUL,
    H_NONE,
};

struct Handler {
    const char *name;
    int op;
    int min;
    int max;
    struct {
        int flag;
        const char *desc;
    } meta;
};

static const struct Handler handlers[4] = {
    { "add", H_ADD, 0, 10, { 1, "sum" } },
    { "sub", H_SUB, -10, 10, { 1, "diff" } },
    { "mul", H_MUL, 0, 12, { 0, "prod" } },
    { "nop", H_NONE, 0, 0, { 0, 0 } },
};

static const char *menu[3][2] = {
    { "open", "Open file" },
    { "save", "Save file" },
    { 0, 0 },
};

static struct Table {
    int k;
    const char *v;
} kv[] = {
    { 1, "one" },
    { 2, "two" },
    { 3, "three" },
};

static int apply(int op, int a, int b) {
    switch (op) {
    case H_ADD:
        return a + b;
    case H_SUB:
        return a - b;
    case H_MUL:
        return a * b;
    default:
        return 0;
    }
}

int main(void) {
    int i;
    for (i = 0; i < 4; i++) {
        const struct Handler *h = &handlers[i];
        if (h->op == H_NONE) {
            printf("%d=%s skipped\n", i, h->name);
            continue;
        }
        printf("h%d=%s(%d,%d)=%ld f=%s\n",
               i, h->name, h->min, h->max,
               (long)apply(h->op, h->min, h->max), h->meta.desc);
    }
    pi("meta", handlers[0].meta.flag * 10 + (handlers[2].meta.flag == 0));

    for (i = 0; i < 3; i++) {
        if (menu[i][0]) {
            printf("m%d=%s:%s\n", i, menu[i][0], menu[i][1]);
        } else {
            printf("m%d=end\n", i);
        }
    }

    int sum = 0;
    for (i = 0; i < 3; i++) {
        printf("k%d=%ld\n", kv[i].k, (long)strlen(kv[i].v));
        sum += kv[i].k;
    }
    pi("sum", sum);

    /* handler lookup by name */
    const char *want = "mul";
    int found = -1;
    for (i = 0; i < 4; i++) {
        if (handlers[i].op != H_NONE && strcmp(handlers[i].name, want) == 0) {
            found = i;
            break;
        }
    }
    pi("found", found);
    pi("found2", found >= 0 ? apply(handlers[found].op, 6, 7) : -1);
    return 0;
}
