/* GNU ", ##__VA_ARGS__": the comma disappears with no variadic arguments */
#include <ulibc.h>

#define LOG(fmt, ...) printf("LOG: " fmt "\n", ##__VA_ARGS__)

int main(void) {
    LOG("plain");                    /* fine */
    LOG("v=%ld", 1L);
    return 0;
}
