#include "ulibc.h"

int main(void) {
    puts("Powering off Malix...");
    reboot(MALIX_REBOOT_POWEROFF);
    return 0;
}
