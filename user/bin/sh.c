#include "ulibc.h"

#define MAX_LINE  256
#define MAX_ARGS  16
#define MAX_CMDS  6

struct simple_cmd {
    char *argv[MAX_ARGS + 1];
    int   argc;
    char *redir_in;
    char *redir_out;
    bool  redir_append;
};

static bool prev_was_cr = false;

static int read_line(char *buf, int max) {
    int len = 0;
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
            return len;
        }
        if (c == 0x03) { /* Ctrl-C */
            puts("^C");
            buf[0] = '\0';
            return 0;
        }
        if (c == 0x7F || c == '\b') {
            if (len > 0) {
                len--;
                write(STDOUT_FILENO, "\b \b", 3);
            }
            continue;
        }
        if (c >= 0x20 && c < 0x7F && len < max - 1) {
            buf[len++] = c;
            putchar(c);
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

static int run_builtin(struct simple_cmd *cmd) {
    if (cmd->argc == 0) {
        return 0;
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
    if (strcmp(cmd->argv[0], "help") == 0) {
        puts("Malix shell builtins: cd, pwd, help, exit");
        puts("Supports pipes (|), redirects (<, >, >>), chains (&&, ;), background (&)");
        puts("Run 'ls /bin' to see installed commands.");
        return 0;
    }
    if (strcmp(cmd->argv[0], "exit") == 0) {
        int code = cmd->argc > 1 ? atoi(cmd->argv[1]) : 0;
        exit(code);
    }
    return -1; /* Not a builtin */
}

static void exec_cmd(struct simple_cmd *cmd) {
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

    exec(path, cmd->argv);
    dprintf(STDERR_FILENO, "sh: %s: command not found\n", cmd->argv[0]);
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

    int pipes[MAX_CMDS - 1][2];
    for (int i = 0; i < ncmds - 1; i++) {
        if (pipe(pipes[i]) < 0) {
            dprintf(STDERR_FILENO, "sh: pipe failed\n");
            return 1;
        }
    }

    pid_t pids[MAX_CMDS];
    for (int i = 0; i < ncmds; i++) {
        pid_t pid = fork();
        if (pid < 0) {
            dprintf(STDERR_FILENO, "sh: fork failed\n");
            return 1;
        }
        if (pid == 0) {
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
        pids[i] = pid;
    }

    for (int j = 0; j < ncmds - 1; j++) {
        close(pipes[j][0]);
        close(pipes[j][1]);
    }

    if (background) {
        printf("[%d]\n", pids[ncmds - 1]);
        return 0;
    }

    tcsetpgrp(pids[ncmds - 1]);
    int last_status = 0;
    for (int i = 0; i < ncmds; i++) {
        int st = 0;
        waitpid(pids[i], &st, 0);
        if (i == ncmds - 1) {
            last_status = st;
        }
    }
    tcsetpgrp(0);
    return last_status;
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
}

int main(void) {
    char line[MAX_LINE];
    char cwd[PATH_MAX];

    for (;;) {
        /* Reap any completed background children without blocking */
        int bg_st = 0;
        while (waitpid(-1, &bg_st, WNOHANG) > 0) {
        }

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
        execute_line(line);
    }
    return 0;
}
