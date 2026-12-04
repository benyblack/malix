/* dereferencing an inline pointer cast from void*: *(int *)p and the same
 * through an assigned pointer variable must agree */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static void *pid(void *p) {
    return p;
}

int main(void) {
    int arr[3] = {1, 2, 3};
    void *p = pid(&arr[1]);
    pi("inline", (long)(*(int *)p == 2));    /* 1 */
    int *ip = (int *)p;
    pi("split", (long)(*ip == 2));           /* both 1 */
    pi("addr", (long)(*(int *)&arr[2] == 3));/* both 1 */
    return 0;
}
