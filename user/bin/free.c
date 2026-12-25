#include "ulibc.h"

int main(void) {
    struct malix_meminfo mi;
    if (meminfo(&mi) < 0) {
        dprintf(STDERR_FILENO, "free: syscall failed\n");
        return 1;
    }

    uint64_t used_pages = mi.total_pages - mi.free_pages;
    uint64_t total_kb   = mi.total_bytes / 1024UL;
    uint64_t free_kb    = mi.free_bytes / 1024UL;
    uint64_t used_kb    = total_kb - free_kb;
    uint64_t cached_kb  = (mi.cached_pages * mi.page_size) / 1024UL;

    printf("%-10s %10s %10s %10s\n", "", "total", "used", "free");
    printf("%-10s %8lu K %8lu K %8lu K\n", "Mem:", total_kb, used_kb, free_kb);
    printf("%-10s %10lu %10lu %10lu\n", "Pages(4K):",
           mi.total_pages, used_pages, mi.free_pages);
    printf("%-10s %18lu K\n", "Cached:", cached_kb);
    printf("%-10s %10lu reads %10lu writes\n", "Disk:", mi.disk_reads, mi.disk_writes);
    return 0;
}
