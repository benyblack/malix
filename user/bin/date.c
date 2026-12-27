#include "ulibc.h"

/* date: the time of day, and setting it.
 *
 *   date [-u] [+FORMAT]      the time as FORMAT says (strftime)
 *   date [-u] -s TIME        the clock set to TIME
 *
 * The kernel has the one zone, UTC, and -u is taken as the date of a C
 * library takes it, and changes nothing.  TIME is @SECONDS, the seconds
 * since the epoch, or a day of the calendar, YYYY-MM-DD, and a clock time
 * on it, HH:MM:SS, apart or joined by a T, which is midnight where it is
 * not written.  The clock of the machine is told as well where it has one,
 * and a day that no year has, or a year before 2000, is refused. */

static bool digits(const char *s, int n, int *out) {
    int v = 0;
    for (int i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return false;
        }
        v = v * 10 + (s[i] - '0');
    }
    *out = v;
    return true;
}

static bool parse_time(const char *s, uint64_t *ns) {
    if (s[0] == '@') {
        uint64_t v = 0;
        for (s++; *s != '\0'; s++) {
            if (*s < '0' || *s > '9') {
                return false;
            }
            v = v * 10U + (uint64_t)(*s - '0');
        }
        *ns = v * 1000000000UL;
        return true;
    }
    int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
    if (!digits(s, 4, &year) || s[4] != '-' || !digits(s + 5, 2, &month) || s[7] != '-' ||
        !digits(s + 8, 2, &day) || !civil_day_is(year, month, day)) {
        return false;
    }
    s += 10;
    if (*s == '\0') {
        hour = minute = second = 0;
    } else {
        if ((*s != ' ' && *s != 'T') || !digits(s + 1, 2, &hour) || s[3] != ':' ||
            !digits(s + 4, 2, &minute)) {
            return false;
        }
        s += 6;
        if (*s == ':') {
            if (!digits(s + 1, 2, &second)) {
                return false;
            }
            s += 3;
        }
        if (*s != '\0' || hour > 23 || minute > 59 || second > 59) {
            return false;
        }
    }
    int64_t days = days_from_civil(year, month, day);
    *ns = (uint64_t)days * 86400UL * 1000000000UL + time_of_day_ns(hour, minute, second);
    return true;
}

int main(int argc, char **argv) {
    const char *fmt = "%a %b %e %H:%M:%S UTC %Y";
    const char *set = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-u") == 0) {
            /* the one zone is UTC: the word is taken and does nothing */
        } else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) {
            set = argv[++i];
        } else if (argv[i][0] == '+') {
            fmt = argv[i] + 1;
        } else {
            dprintf(STDERR_FILENO, "usage: date [-u] [+FORMAT]\n");
            dprintf(STDERR_FILENO, "       date [-u] -s (@SECONDS | YYYY-MM-DD [HH:MM[:SS]])\n");
            return 2;
        }
    }
    if (set != NULL) {
        uint64_t ns = 0;
        if (!parse_time(set, &ns)) {
            dprintf(STDERR_FILENO, "date: invalid date `%s'\n", set);
            return 1;
        }
        if (settime_ns(ns) < 0) {
            dprintf(STDERR_FILENO, "date: cannot set the date to `%s': the year must be from 2000 to 2105\n",
                    set);
            return 1;
        }
    }
    struct tm tm;
    char buf[256];
    gmtime(walltime_ns(), &tm);
    if (strftime(buf, sizeof(buf), fmt, &tm) == 0) {
        dprintf(STDERR_FILENO, "date: the time does not fit the format\n");
        return 1;
    }
    printf("%s\n", buf);
    return 0;
}
