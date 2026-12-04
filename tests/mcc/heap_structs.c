/* heap-allocated linked structures: list, table, string copies */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

struct Item {
    struct Item *next;
    int value;
};

struct Pair {
    char *key;
    int val;
};

static char *dup_str(const char *s) {
    char *p = (char *)malloc(strlen(s) + 1);
    strcpy(p, s);
    return p;
}

int main(void) {
    /* build a linked list */
    struct Item *head = 0;
    int i;
    for (i = 5; i >= 1; i--) {
        struct Item *it = (struct Item *)malloc(sizeof(struct Item));
        it->value = i * i;
        it->next = head;
        head = it;
    }
    long total = 0;
    struct Item *walk = head;
    int count = 0;
    while (walk) {
        total += walk->value;
        count++;
        walk = walk->next;
    }
    pi("total", total);
    pi("count", count);
    /* pop everything */
    while (head) {
        struct Item *nx = head->next;
        free(head);
        head = nx;
    }
    pi("empty", (long)(head == 0));

    /* small table of key/value pairs */
    struct Pair table[4];
    const char *keys[4] = {"aa", "bbb", "c", "dddd"};
    for (i = 0; i < 4; i++) {
        table[i].key = dup_str(keys[i]);
        table[i].val = (int)strlen(keys[i]);
    }
    int keysum = 0;
    for (i = 0; i < 4; i++) {
        keysum += table[i].val;
        if (strcmp(table[i].key, keys[i]) != 0) {
            keysum = -1;
        }
        free(table[i].key);
    }
    pi("keysum", keysum);

    /* array on heap filled with computed values */
    int *data = (int *)malloc(16 * sizeof(int));
    for (i = 0; i < 16; i++) {
        data[i] = (i * 7) % 13;
    }
    int check = 1;
    for (i = 0; i < 16; i++) {
        if (data[i] != (i * 7) % 13) {
            check = 0;
        }
    }
    pi("check", check);
    free(data);
    pi("end", 1);
    return 0;
}
