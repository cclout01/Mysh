/*
 * mysh - A lightweight Unix shell with command history
 *
 * Features:
 *   - Character-by-character raw terminal input
 *   - Dynamic input buffer with automatic resizing
 *   - Backspace and DEL key support
 *   - Command history navigation (up/down arrows)
 *   - Built-in commands: help, echo, cd, history, prompt, exit
 *   - External program execution via fork/execvp
 *   - Foreground process management with waitpid
 *   - Graceful error handling throughout
 */

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <termios.h>
#include <ctype.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <errno.h>

/* ─── Constants ─────────────────────────────────────────────── */

#define INIT_BUF_SIZE   128
#define MAX_ARGS         64
#define HISTORY_LIMIT    50

/* ─── Terminal raw-mode helpers ──────────────────────────────── */

static struct termios saved_termios;

static void restore_terminal(void) {
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &saved_termios);
}

static void enter_raw_mode(void) {
    tcgetattr(STDIN_FILENO, &saved_termios);
    atexit(restore_terminal);

    struct termios raw = saved_termios;
    raw.c_lflag &= ~(ECHO | ICANON | IEXTEN | ISIG);
    raw.c_cc[VMIN]  = 1;
    raw.c_cc[VTIME] = 0;
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
}

/* ─── Output helpers ─────────────────────────────────────────── */

static void out(const char *s) {
    write(STDOUT_FILENO, s, strlen(s));
}

static void err_out(const char *s) {
    write(STDERR_FILENO, s, strlen(s));
}

/* ─── Command history ────────────────────────────────────────── */

typedef struct {
    char  *entries[HISTORY_LIMIT];
    int    count;   /* total entries stored (capped at HISTORY_LIMIT) */
    int    head;    /* index of oldest entry in circular buffer       */
} History;

static void history_init(History *h) {
    memset(h, 0, sizeof(*h));
}

static void history_push(History *h, const char *line) {
    if (strlen(line) == 0) return;

    /* avoid consecutive duplicates */
    if (h->count > 0) {
        int last = (h->head + h->count - 1) % HISTORY_LIMIT;
        if (strcmp(h->entries[last], line) == 0) return;
    }

    int slot;
    if (h->count < HISTORY_LIMIT) {
        slot = (h->head + h->count) % HISTORY_LIMIT;
        h->count++;
    } else {
        /* overwrite oldest */
        slot  = h->head;
        h->head = (h->head + 1) % HISTORY_LIMIT;
        free(h->entries[slot]);
    }
    h->entries[slot] = strdup(line);
}

/* Return entry at logical index i (0 = oldest), or NULL */
static const char *history_get(const History *h, int i) {
    if (i < 0 || i >= h->count) return NULL;
    return h->entries[(h->head + i) % HISTORY_LIMIT];
}

static void history_free(History *h) {
    for (int i = 0; i < h->count; i++) {
        free(h->entries[(h->head + i) % HISTORY_LIMIT]);
    }
    memset(h, 0, sizeof(*h));
}

/* ─── Input reading ──────────────────────────────────────────── */

/*
 * read_line – reads one line of input from stdin in raw mode.
 *
 * Supports:
 *   - Printable characters appended to a dynamic buffer
 *   - Backspace (\b, 0x08) and DEL (0x7f) for character deletion
 *   - Arrow-key escape sequences (consumed silently)
 *   - Up/Down arrows to walk command history
 *   - Ctrl-D (0x04) to signal EOF
 *   - Enter (\n or \r) to finish the line
 *
 * Returns a heap-allocated null-terminated string (caller must free),
 * or NULL on EOF / fatal error.
 */
static char *read_line(const char *prompt, int prompt_len, History *h) {

    int   cap   = INIT_BUF_SIZE;
    char *buf   = malloc(cap);
    int   len   = 0;           /* characters currently in buf          */
    int   hist_pos = h->count; /* points past the last entry = "new"   */
    char  saved[INIT_BUF_SIZE]; /* saves the in-progress line           */
    saved[0] = '\0';

    if (!buf) { err_out("mysh: out of memory\n"); return NULL; }

    write(STDOUT_FILENO, prompt, prompt_len);

    unsigned char c;
    while (read(STDIN_FILENO, &c, 1) == 1) {

        /* ── Ctrl-D ── */
        if (c == 0x04) {
            free(buf);
            return NULL;
        }

        /* ── Enter ── */
        if (c == '\n' || c == '\r') {
            write(STDOUT_FILENO, "\n", 1);
            buf[len] = '\0';
            return buf;
        }

        /* ── Backspace / DEL ── */
        if (c == '\b' || c == 0x7f) {
            if (len > 0) {
                len--;
                write(STDOUT_FILENO, "\b \b", 3);
            }
            continue;
        }

        /* ── Escape sequence (arrow keys etc.) ── */
        if (c == 0x1b) {
            unsigned char seq[2];
            if (read(STDIN_FILENO, &seq[0], 1) != 1) continue;
            if (read(STDIN_FILENO, &seq[1], 1) != 1) continue;

            if (seq[0] != '[') continue; /* not a CSI sequence – ignore */

            int new_pos = hist_pos;

            if (seq[1] == 'A') {          /* Up arrow – older entry */
                if (hist_pos == h->count) {
                    /* save whatever the user had typed so far */
                    buf[len] = '\0';
                    strncpy(saved, buf, sizeof(saved) - 1);
                }
                if (hist_pos > 0) new_pos = hist_pos - 1;
            } else if (seq[1] == 'B') {   /* Down arrow – newer entry */
                if (hist_pos < h->count) new_pos = hist_pos + 1;
            } else {
                continue; /* left/right/other – ignore */
            }

            if (new_pos == hist_pos) continue;
            hist_pos = new_pos;

            /* Erase the current line on the terminal */
            for (int i = 0; i < len; i++) write(STDOUT_FILENO, "\b \b", 3);

            const char *src;
            if (hist_pos == h->count) {
                src = saved;
            } else {
                src = history_get(h, hist_pos);
                if (!src) src = "";
            }

            len = strlen(src);

            /* Grow buffer if needed */
            if (len + 1 > cap) {
                cap = len + 1;
                buf = realloc(buf, cap);
                if (!buf) { err_out("mysh: out of memory\n"); return NULL; }
            }

            memcpy(buf, src, len);
            write(STDOUT_FILENO, buf, len);
            continue;
        }

        /* ── Printable character ── */
        if (isprint(c)) {
            if (len >= cap - 1) {
                cap *= 2;
                buf = realloc(buf, cap);
                if (!buf) { err_out("mysh: out of memory\n"); return NULL; }
            }
            buf[len++] = c;
            write(STDOUT_FILENO, &c, 1);
        }
        /* All other control characters are silently discarded */
    }

    /* read() returned 0 or -1 */
    free(buf);
    return NULL;
}

/* ─── Tokenizer ──────────────────────────────────────────────── */

/*
 * tokenize – splits line into an argv-style array.
 * Returns the number of tokens; argv is null-terminated.
 * Tokens point into a copy of line (caller must free *copy_out).
 */
static int tokenize(const char *line, char *argv[], char **copy_out) {
    char *copy = strdup(line);
    if (!copy) return 0;
    *copy_out = copy;

    int argc = 0;
    char *tok = strtok(copy, " \t");
    while (tok && argc < MAX_ARGS - 1) {
        argv[argc++] = tok;
        tok = strtok(NULL, " \t");
    }
    argv[argc] = NULL;
    return argc;
}

/* ─── Process launcher ───────────────────────────────────────── */

static void launch(char **argv) {
    pid_t pid = fork();

    if (pid < 0) {
        err_out("mysh: fork failed: ");
        err_out(strerror(errno));
        err_out("\n");
        return;
    }

    if (pid == 0) {
        /* ── child ── */
        char info[128];
        int n = snprintf(info, sizeof(info),
                         "[child  pid=%d] execvp: %s\n", getpid(), argv[0]);
        write(STDOUT_FILENO, info, n);

        execvp(argv[0], argv);

        /* execvp only returns on failure */
        err_out(argv[0]);
        err_out(": ");
        err_out(strerror(errno));
        err_out("\n");
        exit(1);
    }

    /* ── parent ── */
    char info[128];
    int n = snprintf(info, sizeof(info),
                     "[parent pid=%d] forked child pid=%d\n", getpid(), pid);
    write(STDOUT_FILENO, info, n);

    int status;
    waitpid(pid, &status, 0);

    n = snprintf(info, sizeof(info),
                 "[parent pid=%d] child %d exited\n", getpid(), pid);
    write(STDOUT_FILENO, info, n);
}

/* ─── Built-in: prompt (needs access to shell state) ────────── */
/* Handled inline in main() since it mutates prompt/prompt_len.  */

/* ─── Command dispatcher ─────────────────────────────────────── */

/*
 * execute – runs a parsed command.
 *
 * Returns 1 if the shell should keep running, 0 to quit.
 * prompt / prompt_len are passed in so built-in 'prompt' can update them.
 */
static int execute(char **argv, int argc,
                   char **prompt_ptr, int *prompt_len_ptr,
                   History *h)
{
    if (!argv[0]) return 1;

    /* ── exit ── */
    if (strcmp(argv[0], "exit") == 0) return 0;

    /* ── help ── */
    if (strcmp(argv[0], "help") == 0) {
        out("mysh – available built-in commands:\n"
            "  help               show this message\n"
            "  echo [args...]     print arguments to stdout\n"
            "  cd <dir>           change working directory\n"
            "  history            list command history\n"
            "  prompt <text>      change the shell prompt\n"
            "  exit               quit mysh\n"
            "Any other input is treated as an external program.\n");
        return 1;
    }

    /* ── echo ── */
    if (strcmp(argv[0], "echo") == 0) {
        for (int i = 1; i < argc; i++) {
            write(STDOUT_FILENO, argv[i], strlen(argv[i]));
            if (i < argc - 1) write(STDOUT_FILENO, " ", 1);
        }
        write(STDOUT_FILENO, "\n", 1);
        return 1;
    }

    /* ── cd ── */
    if (strcmp(argv[0], "cd") == 0) {
        const char *dir = (argc >= 2) ? argv[1] : getenv("HOME");
        if (!dir) { err_out("cd: no home directory\n"); return 1; }
        if (chdir(dir) != 0) {
            err_out("cd: ");
            err_out(strerror(errno));
            err_out("\n");
        }
        return 1;
    }

    /* ── history ── */
    if (strcmp(argv[0], "history") == 0) {
        if (h->count == 0) {
            out("(no history yet)\n");
        } else {
            for (int i = 0; i < h->count; i++) {
                char line[16];
                int n = snprintf(line, sizeof(line), "%3d  ", i + 1);
                write(STDOUT_FILENO, line, n);
                out(history_get(h, i));
                write(STDOUT_FILENO, "\n", 1);
            }
        }
        return 1;
    }

    /* ── prompt ── */
    if (strcmp(argv[0], "prompt") == 0) {
        if (argc < 2) {
            err_out("prompt: usage: prompt <new prompt text>\n");
            return 1;
        }
        /* Reconstruct multi-word prompt from remaining tokens */
        int need = 2; /* trailing '>' and '\0' */
        for (int i = 1; i < argc; i++) need += strlen(argv[i]) + 1;

        char *np = malloc(need);
        if (!np) { err_out("mysh: out of memory\n"); return 1; }
        np[0] = '\0';
        for (int i = 1; i < argc; i++) {
            strcat(np, argv[i]);
            if (i < argc - 1) strcat(np, " ");
        }
        strcat(np, ">");

        free(*prompt_ptr);
        *prompt_ptr    = np;
        *prompt_len_ptr = strlen(np);
        return 1;
    }

    /* ── external program ── */
    launch(argv);
    return 1;
}

/* ─── Entry point ────────────────────────────────────────────── */

int main(void) {
    enter_raw_mode();

    out("mysh – type 'help' for available commands\n");

    History hist;
    history_init(&hist);

    char *prompt     = strdup("mysh> ");
    int   prompt_len = strlen(prompt);

    char *line;
    while ((line = read_line(prompt, prompt_len, &hist)) != NULL) {

        /* skip blank lines */
        int blank = 1;
        for (int i = 0; line[i]; i++) {
            if (!isspace((unsigned char)line[i])) { blank = 0; break; }
        }
        if (blank) { free(line); continue; }

        history_push(&hist, line);

        char  *argv[MAX_ARGS];
        char  *copy = NULL;
        int    argc = tokenize(line, argv, &copy);
        free(line);

        if (argc == 0) { free(copy); continue; }

        int keep = execute(argv, argc, &prompt, &prompt_len, &hist);
        free(copy);
        if (!keep) break;
    }

    out("\n");
    history_free(&hist);
    free(prompt);
    return 0;
}