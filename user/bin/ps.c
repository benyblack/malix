#include "ulibc.h"

static const char *state_name(uint32_t s) {
    switch (s) {
    case PSTATE_RUNNABLE: return "RUNNABLE";
    case PSTATE_RUNNING:  return "RUNNING";
    case PSTATE_SLEEPING: return "SLEEPING";
    case PSTATE_STOPPED:  return "STOPPED";
    case PSTATE_ZOMBIE:   return "ZOMBIE";
    default:              return "?";
    }
}

int main(void) {
    struct malix_procinfo list[32];
    int n = ps(list, 32);
    if (n < 0) {
        dprintf(STDERR_FILENO, "ps: syscall failed\n");
        return 1;
    }

    printf("%-5s %-5s %-5s %-4s %-9s %-7s %s\n", "PID", "PPID", "PGID", "CPU", "STATE", "TICKS", "NAME");
    for (int i = 0; i < n; i++) {
        printf("%-5d %-5d %-5d %-4u %-9s %-7lu %s\n",
               list[i].pid,
               list[i].ppid,
               list[i].pgrp,
               list[i].cpu_id,
               state_name(list[i].state),
               list[i].ticks,
               list[i].name);
    }
    return 0;
}
