#include "ulibc.h"

int main(void) {
    puts("Rebooting Malix...");
    reboot(MALIX_REBOOT_RESTART);
    return 0;
}
