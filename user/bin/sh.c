#include "ulibc.h"

#define MAX_LINE  256
#define MAX_ARGS  16
#define MAX_CMDS  6
#define MAX_JOBS  8

#define JOB_RUNNING 0
#define JOB_STOPPED 1

struct job {
    int    id;          /* job number (0 = unused slot) */
    pid_t  pgid;
    bool   bg;          /* launched with & */
    bool   notified;    /* completion notification already printed */
    int    state;       /* JOB_RUNNING / JOB_STOPPED */
    char   cmd[96];
};

static struct job jobs[MAX_JOBS];
static pid_t shell_pgid;

static bool prev_was_cr = false;

/* How the shell takes the terminal's signals at its prompt: none of them
 * stops or ends it */
static void ignore_tty_signals(void) {
    signal(SIGINT, SIG_IGN);
    signal(SIGTSTP, SIG_IGN);
    signal(SIGTTOU, SIG_IGN);
    signal(SIGQUIT, SIG_IGN);
}

/* A terminal signal that came while a job was starting.  Until the job has
 * the terminal, the terminal sends to the shell's group, so while a job
 * starts the shell takes those signals in place of ignoring them, to send
 * them on once it has started.  A child keeps this handler from fork until
 * exec_cmd has set a program's dispositions, and keeps what comes for it
 * the same way. */
static volatile int start_signal;

static void on_start_signal(int sig) {
    start_signal = sig;
}

static struct job *job_alloc(pid_t pgid, const char *cmd, bool bg) {
    int next_id = 1;
    for (int i = 0; i < MAX_JOBS; i++) {
        if (jobs[i].id >= next_id) {
            next_id = jobs[i].id + 1;
        }
    }
    for (int i = 0; i < MAX_JOBS; i++) {
        if (jobs[i].id == 0) {
            jobs[i].id = next_id;
            jobs[i].pgid = pgid;
            jobs[i].bg = bg;
            jobs[i].notified = false;
            jobs[i].state = JOB_RUNNING;
            strncpy(jobs[i].cmd, cmd, sizeof(jobs[i].cmd) - 1);
            jobs[i].cmd[sizeof(jobs[i].cmd) - 1] = '\0';
            return &jobs[i];
        }
    }
    return NULL;
}

static struct job *job_by_id(int id) {
    for (int i = 0; i < MAX_JOBS; i++) {
        if (jobs[i].id == id) {
            return &jobs[i];
        }
    }
    return NULL;
}

static struct job *job_by_pgid(pid_t pgid) {
    for (int i = 0; i < MAX_JOBS; i++) {
        if (jobs[i].id != 0 && jobs[i].pgid == pgid) {
            return &jobs[i];
        }
    }
    return NULL;
}

static void job_remove(struct job *j) {
    j->id = 0;
}

/* Report (and reap) finished/stopped background jobs asynchronously.  What
 * comes for a job after its first stop is dealt with as its first stop was:
 * until it was, a job the shell had told of kept its place when it died, and
 * after eight of them a new job got none.  A stop is told once, be the job
 * one process or a pipeline whose members stop one after the other. */
static void reap_jobs(void) {
    for (;;) {
        int st = 0;
        pid_t w = waitpid(-1, &st, WNOHANG | WUNTRACED | WCONTINUED);
        if (w <= 0) {
            break;
        }
        struct job *j = job_by_pgid(w);
        if (!j) {
            /* Foreground pipeline member: nothing to report here */
            continue;
        }
        if (WIFSTOPPED(st)) {
            if (j->state != JOB_STOPPED) {
                if (WSTOPSIG(st) == SIGTTIN) {
                    printf("[%d]+ Stopped (tty input) %s\n", j->id, j->cmd);
                } else {
                    printf("[%d]+ Stopped %s\n", j->id, j->cmd);
                }
            }
            j->state = JOB_STOPPED;
            j->notified = true;
        } else if (WIFCONTINUED(st)) {
            j->state = JOB_RUNNING;
        } else {
            /* Told of the end of a job the user knows to be there: one put
             * in the background, or one that was stopped and said so.  A job
             * that only ever ran in the foreground ends in silence */
            if (j->bg || j->notified) {
                printf("[%d]+ Done %s\n", j->id, j->cmd);
            }
            job_remove(j);
        }
    }
}

/* Control keys and decoded escape sequences (above the byte range) */
#define K_UP     0x100
#define K_DOWN   0x101
#define K_RIGHT  0x102
#define K_LEFT   0x103
#define K_HOME   0x104
#define K_END    0x105
#define K_DELETE 0x106

/* How long (ms) to wait for the rest of an escape sequence before the ESC
 * counts as a lone keypress of its own */
#define ESC_WAIT_MS 100

/* The shell never exits, so its pages are committed up front: the history
 * ring is permanent, and faulting it in at startup keeps the resident set
 * fixed instead of it creeping along as lines are executed */
#define HIST_MAX 32

/* Executed lines, oldest first, browsed with Up/Down while typing */
static char hist[HIST_MAX][MAX_LINE];
static int hist_count;

/* Remember an executed line; a repeat of the newest one is not kept */
static void hist_push(const char *line) {
    if (hist_count > 0 && strcmp(hist[hist_count - 1], line) == 0) {
        return;
    }
    if (hist_count == HIST_MAX) {
        /* full: drop the oldest entry and shift the rest down */
        memmove(hist[0], hist[1], (HIST_MAX - 1) * MAX_LINE);
        hist_count--;
    }
    strncpy(hist[hist_count], line, MAX_LINE - 1);
    hist[hist_count][MAX_LINE - 1] = '\0';
    hist_count++;
}

/* Read one byte, waiting at most timeout_ms; -1 when nothing arrives (the
 * next blocking read() reports end of file itself) */
static int wait_byte(int timeout_ms) {
    struct pollfd pfd;
    pfd.fd      = STDIN_FILENO;
    pfd.events  = POLLIN;
    pfd.revents = 0;
    if (poll(&pfd, 1, timeout_ms) <= 0 || !(pfd.revents & POLLIN)) {
        return -1;
    }
    char c = 0;
    if (read(STDIN_FILENO, &c, 1) != 1) {
        return -1;
    }
    return (int)(unsigned char)c;
}

/* Decode an escape sequence after the ESC byte: CSI (ESC [ params final)
 * maps to a K_* key, ESC O <final> (keypad keys) and any other pair are
 * swallowed.  Every byte is waited for with a bounded timeout, so a lone
 * ESC never eats the key typed after it.  Unknown sequences yield -1. */
static int read_escape(void) {
    int c = wait_byte(ESC_WAIT_MS);
    if (c < 0) {
        return -1; /* lone ESC */
    }
    if (c == 'O') {
        wait_byte(ESC_WAIT_MS); /* SS3 (ESC O <final>): swallow it whole */
        return -1;
    }
    if (c != '[') {
        return -1; /* ESC <other>: ignore the pair */
    }
    /* CSI: parameter bytes 0x30..0x3F then one final byte 0x40..0x7E; only
     * the first number matters (1 = Home, 3 = Delete, 4 = End) */
    int num = 0;
    for (;;) {
        c = wait_byte(ESC_WAIT_MS);
        if (c < 0x30 || c > 0x3F) {
            break;
        }
        if (c >= '0' && c <= '9' && num < 1000) {
            num = num * 10 + (c - '0');
        }
    }
    if (c < 0x40 || c > 0x7E) {
        return -1; /* the sequence never finished */
    }
    switch (c) {
    case 'A': return K_UP;
    case 'B': return K_DOWN;
    case 'C': return K_RIGHT;
    case 'D': return K_LEFT;
    case 'H': return K_HOME;
    case 'F': return K_END;
    case '~':
        if (num == 1) return K_HOME;
        if (num == 3) return K_DELETE;
        if (num == 4) return K_END;
        return -1; /* other ~ keys (Insert, F1..): ignored */
    default:
        return -1; /* e.g. ESC [ Z: swallowed silently */
    }
}

/* Move the cursor left n columns */
static void cursor_back(int n) {
    for (int i = 0; i < n; i++) {
        write(STDOUT_FILENO, "\b", 1);
    }
}

/* Move the cursor to the end of the line: what lies to its right is
 * printed again, column by column */
static void cursor_to_end(const char *buf, int len, int *posp) {
    while (*posp < len) {
        putchar(buf[*posp]);
        (*posp)++;
    }
}

/* Insert c at the cursor: echo it with the shifted tail, then walk the
 * cursor back to its place after the new character */
static void line_insert(char *buf, int *lenp, int *posp, char c) {
    int len = *lenp;
    int pos = *posp;
    memmove(buf + pos + 1, buf + pos, (size_t)(len - pos));
    buf[pos] = c;
    putchar(c);
    write(STDOUT_FILENO, buf + pos + 1, (size_t)(len - pos));
    cursor_back(len - pos);
    *lenp = len + 1;
    *posp = pos + 1;
}

/* Delete the character before the cursor and close the gap: reprint the
 * tail one column to the left, blank the old last column, then walk the
 * cursor back over the tail just printed */
static void line_backspace(char *buf, int *lenp, int *posp) {
    int len = *lenp;
    int pos = *posp;
    memmove(buf + pos - 1, buf + pos, (size_t)(len - pos));
    write(STDOUT_FILENO, "\b", 1);
    write(STDOUT_FILENO, buf + pos - 1, (size_t)(len - pos));
    write(STDOUT_FILENO, " \b", 2);
    cursor_back(len - pos);
    *lenp = len - 1;
    *posp = pos - 1;
}

/* Delete the character under the cursor, closing the gap the same way */
static void line_delete(char *buf, int *lenp, int *posp) {
    int len = *lenp;
    int pos = *posp;
    memmove(buf + pos, buf + pos + 1, (size_t)(len - pos - 1));
    write(STDOUT_FILENO, buf + pos, (size_t)(len - pos - 1));
    write(STDOUT_FILENO, " \b", 2);
    cursor_back(len - pos - 1);
    *lenp = len - 1;
}

/* Swap the displayed line for next (nlen characters): show the tail the
 * cursor has not passed yet so it sits at the end, erase the old text with
 * a "\b \b" per column, then print the new text */
static void line_replace(char *buf, int *lenp, int *posp, const char *next, int nlen) {
    int len = *lenp;
    int pos = *posp;
    write(STDOUT_FILENO, buf + pos, (size_t)(len - pos));
    for (int i = 0; i < len; i++) {
        write(STDOUT_FILENO, "\b \b", 3);
    }
    write(STDOUT_FILENO, next, (size_t)nlen);
    memcpy(buf, next, (size_t)nlen);
    *lenp = nlen;
    *posp = nlen;
}

static int read_line(char *buf, int max) {
    int len = 0;
    int pos = 0;
    /* Up/Down position in the history; hist_count is the line being typed
     * (the draft), saved when Up leaves it */
    int hist_idx = hist_count;
    char draft[MAX_LINE];
    int draft_len = 0;
    for (;;) {
        char c = 0;
        ssize_t n = read(STDIN_FILENO, &c, 1);
        if (n <= 0) {
            return -1;
        }
        if (c == '\n' && prev_was_cr) {
            prev_was_cr = false;
            continue;
        }
        prev_was_cr = (c == '\r');

        if (c == '\r' || c == '\n') {
            putchar('\n');
            buf[len] = '\0';
            /* a line run unchanged straight out of the history is already
             * in it, so recalling never reshuffles the entries */
            bool recalled = hist_idx < hist_count && strcmp(buf, hist[hist_idx]) == 0;
            if (len > 0 && !recalled) {
                hist_push(buf);
            }
            return len;
        }
        if (c == 0x03) { /* Ctrl-C */
            puts("^C");
            buf[0] = '\0';
            return 0;
        }
        if (c == 0x04 && len == 0) { /* Ctrl-D at line start: EOF */
            return -1;
        }
        if (c == 0x01) { /* Ctrl-A: column 0, like Home */
            cursor_back(pos);
            pos = 0;
            continue;
        }
        if (c == 0x05) { /* Ctrl-E: end of line, like End */
            cursor_to_end(buf, len, &pos);
            continue;
        }
        if (c == 0x7F || c == '\b') {
            if (pos > 0) {
                line_backspace(buf, &len, &pos);
            }
            continue;
        }
        if (c == 0x1b) {
            int k = read_escape();
            switch (k) {
            case K_LEFT:
                if (pos > 0) {
                    pos--;
                    write(STDOUT_FILENO, "\b", 1);
                }
                break;
            case K_RIGHT:
                if (pos < len) {
                    putchar(buf[pos]);
                    pos++;
                }
                break;
            case K_HOME:
                cursor_back(pos);
                pos = 0;
                break;
            case K_END:
                cursor_to_end(buf, len, &pos);
                break;
            case K_DELETE:
                if (pos < len) {
                    line_delete(buf, &len, &pos);
                }
                break;
            case K_UP:
            case K_DOWN: {
                if ((k == K_UP) ? hist_idx <= 0 : hist_idx >= hist_count) {
                    break; /* past either end: nothing to do */
                }
                if (hist_idx == hist_count) {
                    /* leaving the draft: remember it for the way back */
                    memcpy(draft, buf, (size_t)len);
                    draft_len = len;
                }
                hist_idx += (k == K_UP) ? -1 : 1;
                if (hist_idx == hist_count) {
                    /* past the newest entry: the draft comes back */
                    line_replace(buf, &len, &pos, draft, draft_len);
                } else {
                    int nlen = (int)strlen(hist[hist_idx]);
                    if (nlen > max - 1) {
                        nlen = max - 1; /* never write past buf[max - 1] */
                    }
                    line_replace(buf, &len, &pos, hist[hist_idx], nlen);
                }
                break;
            }
            default:
                break; /* unknown sequence: nothing on the line changes */
            }
            continue;
        }
        if (c >= 0x20 && c < 0x7F && len < max - 1) {
            line_insert(buf, &len, &pos, c);
        }
    }
}

static char *skip_ws(char *s) {
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    return s;
}

/* Parse a single token (supporting 'single' and "double" quotes) */
static char *next_token(char **cursor, char *out, int out_sz) {
    char *p = skip_ws(*cursor);
    if (*p == '\0') {
        *cursor = p;
        return NULL;
    }

    int len = 0;
    /* Handle single/double char operators */
    if (*p == '|' || *p == '<' || *p == '>' || *p == '&') {
        out[len++] = *p++;
        if (out[0] == '>' && *p == '>') {
            out[len++] = *p++;
        }
        out[len] = '\0';
        *cursor = p;
        return out;
    }

    while (*p && *p != ' ' && *p != '\t' &&
           *p != '|' && *p != '<' && *p != '>' && *p != '&') {
        if (*p == '\'' || *p == '"') {
            char q = *p++;
            while (*p && *p != q) {
                if (len < out_sz - 1) out[len++] = *p;
                p++;
            }
            if (*p == q) p++;
        } else {
            if (len < out_sz - 1) out[len++] = *p;
            p++;
        }
    }
    out[len] = '\0';
    *cursor = p;
    return out;
}

/* Resolve a "%n" job spec to its process group, or -1 */
static pid_t resolve_job_spec(const char *spec) {
    if (spec[0] != '%') {
        return -1;
    }
    int id = atoi(spec + 1);
    struct job *j = job_by_id(id);
    return j ? j->pgid : -1;
}

struct simple_cmd {
    char *argv[MAX_ARGS + 1];
    int   argc;
    char *redir_in;
    char *redir_out;
    bool  redir_append;
};

static int run_builtin(struct simple_cmd *cmd);

static void exec_cmd(struct simple_cmd *cmd) {
    /* The shell ignores terminal signals interactively; forked children must
     * run with the default dispositions restored (POSIX job control) */
    signal(SIGINT, SIG_DFL);
    signal(SIGQUIT, SIG_DFL);
    signal(SIGTSTP, SIG_DFL);
    signal(SIGTTOU, SIG_DFL);
    if (cmd->redir_in) {
        int fd = open(cmd->redir_in, O_RDONLY);
        if (fd < 0) {
            dprintf(STDERR_FILENO, "sh: cannot open %s\n", cmd->redir_in);
            exit(1);
        }
        dup2(fd, STDIN_FILENO);
        if (fd != STDIN_FILENO) close(fd);
    }
    if (cmd->redir_out) {
        uint32_t flags = O_WRONLY | O_CREAT | (cmd->redir_append ? O_APPEND : O_TRUNC);
        int fd = open(cmd->redir_out, flags);
        if (fd < 0) {
            dprintf(STDERR_FILENO, "sh: cannot open %s\n", cmd->redir_out);
            exit(1);
        }
        dup2(fd, STDOUT_FILENO);
        if (fd != STDOUT_FILENO) close(fd);
    }

    int b = run_builtin(cmd);
    if (b >= 0) {
        exit(b);
    }

    char path[PATH_MAX];
    if (strchr(cmd->argv[0], '/') != NULL) {
        strncpy(path, cmd->argv[0], sizeof(path) - 1);
        path[sizeof(path) - 1] = '\0';
    } else {
        strcpy(path, "/bin/");
        strncpy(path + 5, cmd->argv[0], sizeof(path) - 6);
        path[sizeof(path) - 1] = '\0';
    }

    /* A terminal signal that came on the way here is the program's: its
     * default action is taken here, at the program's door, where nothing of
     * the shell's is left to run should the job be continued later */
    if (start_signal) {
        kill(getpid(), start_signal);
    }
    /* No such file is a command that does not exist; anything else, a file
     * that is there and cannot be run */
    int rc = exec(path, cmd->argv);
    if (rc == -ENOENT) {
        dprintf(STDERR_FILENO, "sh: %s: command not found\n", cmd->argv[0]);
    } else {
        dprintf(STDERR_FILENO, "sh: %s: cannot execute\n", cmd->argv[0]);
    }
    exit(127);
}

static int run_pipeline(char *seg) {
    static char tok_storage[64][256];
    int tok_idx = 0;

    struct simple_cmd cmds[MAX_CMDS];
    memset(cmds, 0, sizeof(cmds));
    int ncmds = 1;
    bool background = false;

    char *cursor = seg;
    for (;;) {
        if (tok_idx >= 64) {
            break;
        }
        char *tok = next_token(&cursor, tok_storage[tok_idx], 256);
        if (!tok) {
            break;
        }
        tok_idx++;

        struct simple_cmd *cur = &cmds[ncmds - 1];
        if (strcmp(tok, "|") == 0) {
            if (cur->argc == 0 || ncmds >= MAX_CMDS) {
                dprintf(STDERR_FILENO, "sh: syntax error near '|'\n");
                return 2;
            }
            ncmds++;
        } else if (strcmp(tok, "<") == 0) {
            if (tok_idx >= 64) return 2;
            char *f = next_token(&cursor, tok_storage[tok_idx++], 256);
            if (!f) {
                dprintf(STDERR_FILENO, "sh: expected filename after '<'\n");
                return 2;
            }
            cur->redir_in = f;
        } else if (strcmp(tok, ">") == 0 || strcmp(tok, ">>") == 0) {
            bool append = (tok[1] == '>');
            if (tok_idx >= 64) return 2;
            char *f = next_token(&cursor, tok_storage[tok_idx++], 256);
            if (!f) {
                dprintf(STDERR_FILENO, "sh: expected filename after '>'\n");
                return 2;
            }
            cur->redir_out = f;
            cur->redir_append = append;
        } else if (strcmp(tok, "&") == 0) {
            background = true;
            break;
        } else {
            if (cur->argc < MAX_ARGS) {
                cur->argv[cur->argc++] = tok;
                cur->argv[cur->argc] = NULL;
            }
        }
    }

    if (cmds[0].argc == 0) {
        return 0;
    }

    /* Single command without redirection or background: handle builtins in-process */
    if (ncmds == 1 && !cmds[0].redir_in && !cmds[0].redir_out && !background) {
        int b = run_builtin(&cmds[0]);
        if (b >= 0) {
            return b;
        }
    }

    /* Rebuild the command line for the job table */
    char cmdline[96];
    size_t clen = 0;
    for (int i = 0; i < ncmds; i++) {
        for (int a = 0; a < cmds[i].argc; a++) {
            for (const char *q = cmds[i].argv[a]; *q && clen + 1 < sizeof(cmdline) - 1; q++) {
                cmdline[clen++] = *q;
            }
            if (clen + 1 < sizeof(cmdline) - 1) {
                cmdline[clen++] = ' ';
            }
        }
        if (i + 1 < ncmds && clen + 2 < sizeof(cmdline) - 1) {
            cmdline[clen++] = '|';
            cmdline[clen++] = ' ';
        }
    }
    while (clen > 0 && cmdline[clen - 1] == ' ') {
        clen--;
    }
    cmdline[clen] = '\0';

    int pipes[MAX_CMDS - 1][2];
    for (int i = 0; i < ncmds - 1; i++) {
        if (pipe(pipes[i]) < 0) {
            dprintf(STDERR_FILENO, "sh: pipe failed\n");
            return 1;
        }
    }

    pid_t pids[MAX_CMDS];
    pid_t pgid = 0;
    /* A Ctrl-C or Ctrl-Z typed from here on is the job's */
    start_signal = 0;
    signal(SIGINT, on_start_signal);
    signal(SIGQUIT, on_start_signal);
    signal(SIGTSTP, on_start_signal);
    for (int i = 0; i < ncmds; i++) {
        pid_t pid = fork();
        if (pid < 0) {
            dprintf(STDERR_FILENO, "sh: fork failed\n");
            ignore_tty_signals();
            return 1;
        }
        if (pid == 0) {
            /* Own process group for the whole pipeline (avoid the setpgid
             * race by doing it in the child AND the parent) */
            if (pgid == 0) {
                pgid = getpid();
            }
            setpgid(0, pgid);
            /* Foreground pipelines take the terminal in the child as well so
             * the first read cannot race the parent's tcsetpgrp (SIGTTIN) */
            if (!background) {
                tcsetpgrp(STDIN_FILENO, pgid);
            }
            if (i > 0) {
                dup2(pipes[i - 1][0], STDIN_FILENO);
            }
            if (i < ncmds - 1) {
                dup2(pipes[i][1], STDOUT_FILENO);
            }
            for (int j = 0; j < ncmds - 1; j++) {
                close(pipes[j][0]);
                close(pipes[j][1]);
            }
            exec_cmd(&cmds[i]);
        }
        if (pgid == 0) {
            pgid = pid;
        }
        /* Also set from the parent side to close the fork/setpgid race */
        setpgid(pid, pgid);
        pids[i] = pid;
    }

    for (int j = 0; j < ncmds - 1; j++) {
        close(pipes[j][0]);
        close(pipes[j][1]);
    }

    if (background) {
        /* Backward-compatible launch format: [<pid>] */
        printf("[%d]\n", pids[ncmds - 1]);
        job_alloc(pgid, cmdline, true);
    } else {
        /* Hand the terminal to the foreground pipeline */
        tcsetpgrp(STDIN_FILENO, pgid);
    }

    /* The shell takes the terminal's signals as at its prompt again, and
     * the job gets the one that came while it started */
    ignore_tty_signals();
    if (start_signal) {
        kill(-pgid, start_signal);
        start_signal = 0;
    }

    if (background) {
        return 0;
    }

    struct job *fj = job_alloc(pgid, cmdline, false);

    int last_status = 0;
    int stop_status = 0;
    bool stopped = false;
    for (int i = 0; i < ncmds; i++) {
        int st = 0;
        pid_t w = waitpid(pids[i], &st, WUNTRACED);
        if (w < 0) {
            break;
        }
        if (WIFSTOPPED(st)) {
            stopped = true;
            stop_status = st;
            break;
        }
        if (WIFCONTINUED(st)) {
            i--; /* keep waiting for this member */
            continue;
        }
        if (i == ncmds - 1) {
            last_status = st;
        }
    }

    /* Take the terminal back (shell ignores SIGTTOU so this cannot stop us) */
    tcsetpgrp(STDIN_FILENO, shell_pgid);

    if (stopped) {
        /* waitpid already reported the stop via reap below; keep the job */
        if (fj) {
            fj->state = JOB_STOPPED;
            fj->notified = true;
            if (WSTOPSIG(stop_status) == SIGTTIN) {
                printf("[%d]+ Stopped (tty input) %s\n", fj->id, fj->cmd);
            } else {
                printf("[%d]+ Stopped %s\n", fj->id, fj->cmd);
            }
        }
        return 128 + SIGTSTP;
    }

    if (fj) {
        job_remove(fj);
    }
    return last_status;
}

static int builtin_jobs(void) {
    for (int i = 0; i < MAX_JOBS; i++) {
        if (jobs[i].id == 0) {
            continue;
        }
        printf("[%d]  %-8s %s\n", jobs[i].id,
               jobs[i].state == JOB_STOPPED ? "Stopped" : "Running", jobs[i].cmd);
    }
    return 0;
}

static int builtin_fg(const char *spec) {
    pid_t pgid = resolve_job_spec(spec);
    struct job *j = job_by_pgid(pgid);
    if (!j) {
        pid_t pid = atoi(spec);
        if (pid > 0) {
            j = job_by_pgid(pid);
            pgid = pid;
        }
    }
    if (!j) {
        dprintf(STDERR_FILENO, "sh: fg: no such job %s\n", spec);
        return 1;
    }
    tcsetpgrp(STDIN_FILENO, j->pgid);
    if (j->state == JOB_STOPPED) {
        kill(-j->pgid, SIGCONT);
        j->state = JOB_RUNNING;
    }
    int last_status = 0;
    bool stopped = false;
    for (;;) {
        int st = 0;
        pid_t w = waitpid(-j->pgid, &st, WUNTRACED | WCONTINUED);
        if (w < 0) {
            break;
        }
        if (WIFSTOPPED(st)) {
            j->state = JOB_STOPPED;
            j->notified = true;
            printf("[%d]+ Stopped %s\n", j->id, j->cmd);
            stopped = true;
            break;
        }
        if (WIFCONTINUED(st)) {
            continue;
        }
        last_status = st;
        if (w == j->pgid || j->bg) {
            break;
        }
    }
    tcsetpgrp(STDIN_FILENO, shell_pgid);
    if (!stopped) {
        job_remove(j);
    }
    /* Until it kept a job stopped under it, `fg` took the job from the table
     * here whatever had come of it, and one stopped again could be reached
     * by neither `jobs` nor `%n` */
    return stopped ? 128 + SIGTSTP : last_status;
}

static int builtin_bg(const char *spec) {
    pid_t pgid = resolve_job_spec(spec);
    struct job *j = job_by_pgid(pgid);
    if (!j) {
        dprintf(STDERR_FILENO, "sh: bg: no such job %s\n", spec);
        return 1;
    }
    if (j->state == JOB_STOPPED) {
        kill(-j->pgid, SIGCONT);
        j->state = JOB_RUNNING;
        j->bg = true;
        printf("[%d] %s &\n", j->id, j->cmd);
    } else {
        dprintf(STDERR_FILENO, "sh: bg: job %s not stopped\n", spec);
        return 1;
    }
    return 0;
}

static int run_builtin(struct simple_cmd *cmd) {
    if (cmd->argc == 0) {
        return 0;
    }
    if (strcmp(cmd->argv[0], "exec") == 0) {
        /* Replace the shell process via the exec syscall: keeps pid, pgrp,
         * session and controlling terminal.  /bin/init respawns the shell
         * when the replacement exits. */
        if (cmd->argc < 2) {
            dprintf(STDERR_FILENO, "exec: missing command\n");
            return 1;
        }
        char path[PATH_MAX];
        if (strchr(cmd->argv[1], '/') != NULL) {
            strncpy(path, cmd->argv[1], sizeof(path) - 1);
            path[sizeof(path) - 1] = '\0';
        } else {
            strcpy(path, "/bin/");
            strncpy(path + 5, cmd->argv[1], sizeof(path) - 6);
            path[sizeof(path) - 1] = '\0';
        }
        exec(path, &cmd->argv[1]);
        dprintf(STDERR_FILENO, "exec: %s: command not found\n", cmd->argv[1]);
        return 127;
    }
    if (strcmp(cmd->argv[0], "cd") == 0) {
        const char *target = cmd->argc > 1 ? cmd->argv[1] : "/";
        if (chdir(target) < 0) {
            dprintf(STDERR_FILENO, "cd: %s: no such directory\n", target);
            return 1;
        }
        return 0;
    }
    if (strcmp(cmd->argv[0], "pwd") == 0) {
        char cwd[PATH_MAX];
        if (getcwd(cwd, sizeof(cwd)) == 0) {
            puts(cwd);
            return 0;
        }
        return 1;
    }
    if (strcmp(cmd->argv[0], "jobs") == 0) {
        return builtin_jobs();
    }
    if (strcmp(cmd->argv[0], "fg") == 0) {
        return builtin_fg(cmd->argc > 1 ? cmd->argv[1] : "%1");
    }
    if (strcmp(cmd->argv[0], "bg") == 0) {
        return builtin_bg(cmd->argc > 1 ? cmd->argv[1] : "%1");
    }
    if (strcmp(cmd->argv[0], "help") == 0) {
        puts("Malix shell builtins: cd, pwd, jobs, fg, bg, exec, help, exit");
        puts("Supports pipes (|), redirects (<, >, >>), chains (&&, ;), background (&)");
        puts("Job control: Ctrl-Z stops, 'jobs', 'fg %n', 'bg %n', 'kill -9 %n'");
        puts("Run 'ls /bin' to see installed commands.");
        return 0;
    }
    if (strcmp(cmd->argv[0], "exit") == 0) {
        int code = cmd->argc > 1 ? atoi(cmd->argv[1]) : 0;
        exit(code);
    }
    return -1; /* Not a builtin */
}

/* Split line by ';' and '&&' (outside quotes) and execute sequentially */
static void execute_line(char *line) {
    char *p = line;
    int last_status = 0;

    while (*p) {
        p = skip_ws(p);
        if (!*p || *p == '#') {
            break;
        }

        char *start = p;
        char quote = 0;
        int sep = 0; /* 0=end, 1=';', 2='&&' */

        while (*p) {
            if (quote) {
                if (*p == quote) quote = 0;
                p++;
                continue;
            }
            if (*p == '\'' || *p == '"') {
                quote = *p++;
                continue;
            }
            if (*p == ';') {
                *p++ = '\0';
                sep = 1;
                break;
            }
            if (*p == '&' && p[1] == '&') {
                *p = '\0';
                p += 2;
                sep = 2;
                break;
            }
            p++;
        }

        last_status = run_pipeline(start);
        if (sep == 2 && last_status != 0) {
            break;
        }
    }
    (void)last_status;
}

/* kill builtin with %job spec support: "kill -9 %1" or "kill -9 <pid>" */
static bool try_kill_job(const char *line) {
    char argv[4][64];
    int argc = 0;
    char *cursor = (char *)line;
    char tok[64];
    while (argc < 4) {
        char *t = next_token(&cursor, tok, sizeof(tok));
        if (!t) {
            break;
        }
        strncpy(argv[argc], t, sizeof(argv[argc]) - 1);
        argv[argc][sizeof(argv[argc]) - 1] = '\0';
        argc++;
    }
    if (argc == 0 || strcmp(argv[0], "kill") != 0) {
        return false;
    }
    int sig = SIGTERM;
    int target_idx = 1;
    if (argc >= 3 && argv[1][0] == '-') {
        if (strcmp(argv[1], "-9") == 0 || strcmp(argv[1], "-KILL") == 0) {
            sig = SIGKILL;
        } else if (strcmp(argv[1], "-CONT") == 0) {
            sig = SIGCONT;
        } else if (strcmp(argv[1], "-2") == 0 || strcmp(argv[1], "-INT") == 0) {
            sig = SIGINT;
        } else if (strcmp(argv[1], "-19") == 0 || strcmp(argv[1], "-STOP") == 0) {
            sig = SIGSTOP;
        } else {
            return false;
        }
        target_idx = 2;
    }
    if (target_idx >= argc || argv[target_idx][0] != '%') {
        return false; /* plain pid: handled by /bin/kill */
    }
    pid_t pgid = resolve_job_spec(argv[target_idx]);
    if (pgid <= 0) {
        dprintf(STDERR_FILENO, "sh: kill: no such job %s\n", argv[target_idx]);
        return true;
    }
    kill(-pgid, sig);
    return true;
}

int main(void) {
    char line[MAX_LINE];
    char cwd[PATH_MAX];

    /* Commit the history's pages now (see HIST_MAX): demand paging would
     * otherwise charge them one by one as lines get executed */
    memset(hist, 0, sizeof(hist));

    /* Classic interactive-shell signal posture: ignore terminal signals so
     * Ctrl-C / Ctrl-Z never kill or stop the shell itself */
    ignore_tty_signals();

    /* New session with this shell as its leader and controlling terminal */
    setsid();
    shell_pgid = getpgrp();
    tcsetpgrp(STDIN_FILENO, shell_pgid);

    for (;;) {
        /* Reap any completed/stopped background children without blocking */
        reap_jobs();

        if (getcwd(cwd, sizeof(cwd)) < 0) {
            strcpy(cwd, "?");
        }
        printf("malix:%s# ", cwd);

        int len = read_line(line, sizeof(line));
        if (len < 0) {
            break;
        }
        if (len == 0) {
            continue;
        }
        if (!try_kill_job(line)) {
            execute_line(line);
        }
    }
    return 0;
}
