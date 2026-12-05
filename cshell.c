/* cshell - a small, fast POSIX-ish shell in C.
 *
 * Features:
 *   - word splitting, single/double quotes, backslash escapes
 *   - variable expansion: $NAME  ${NAME}  $?  $$
 *   - globbing (* ? [ ])
 *   - redirection: <  >  >>  2>  2>>  >&2  2>&1  N>  N>>  N>&M
 *   - pipelines: cmd | cmd | cmd
 *   - lists: ;  &&  ||  and background &
 *   - variable assignment prefix: FOO=bar cmd   (and standalone FOO=bar)
 *   - builtins: cd  echo  exit  export  history  jobs  pwd  wait
 *   - interactive prompts, Ctrl-C handling, in-memory history (!!, !N)
 *   - script mode: ./cshell script.sh
 */

#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

/* Defined in pipe_shim.c so the optimizer cannot fold it into a no-op. */
extern int cs_pipe(int fds[2]);

#define CS_MAX_INPUT 8192
#define MAX_ARGS  2048
#define MAX_PIPE  64
#define MAX_JOBS  256
#define MAX_HIST  512
/* realloc that keeps the old block on failure so callers can bail safely. */
#define GROW(p) do { void *nb_ = realloc((p), cap); if (nb_) (p) = nb_; } while (0)

static int   g_interactive;
static int   g_status;
static char  g_prev_cwd[PATH_MAX];
static pid_t g_jobs[MAX_JOBS];
static int   g_job_count;
static char *g_hist[MAX_HIST];
static int   g_hist_count;
static const char *g_hist_file;
/* Per-argument flags, parallel to the argv passed to expand_vars/run_list so
 * quoting and redirection forms survive tokenization. */
#define ARG_QUOTED 0x01   /* token contained a quote: never glob it */
static unsigned char g_argflags[MAX_ARGS];

static void  run_list(char **args, int n);
static int   run_segment(char **args, int n, int bg);
static int   run_pipeline(char **args, int n);
static int   tokenize(const char *line, char **args, int max);
static char *read_line(FILE *f);
static void  run_source(FILE *f);
static void  run_stdin_loop(void);
static void  expand_vars(char **args, int *n);
static void  expand_globs(char **args, int *n);
static int   is_list_op(const char *s);
static int   is_redir_op(const char *s);
static int   redir_fd(const char *s);
static int   redir_kind(const char *s, int *append, int *to_fd);
static int   run_child(char **cmd, int ci, char **redir,
                       const unsigned char *has_operand, int nr);
static void  print_prompt(void);
static void  on_sigint(int sig);
static void  reap_jobs(void);
static int   builtin(char **args, int n);
static int   bi_cd(char **a, int n);
static int   bi_echo(char **a, int n);
static int   bi_export(char **a, int n);
static int   bi_history(void);
static int   bi_jobs(void);
static int   bi_pwd(void);
static int   bi_wait(void);
static void  hist_add(const char *line);
static void  hist_load(void);
static void  hist_save(void);
static int   hist_expand(const char *line, char **out);
static char *xstrdup(const char *s);
static char *xstrndup(const char *s, size_t n);
static void  close_fd(int fd);

int main(int argc, char **argv)
{
    struct sigaction sa;

    /* Jobs are done before the shell exits, so nothing is reparented. */
    g_hist_file = getenv("HISTFILE");

    g_interactive = isatty(STDIN_FILENO);
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sigint;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigaction(SIGINT, &sa, NULL);
    signal(SIGQUIT, SIG_IGN);
    signal(SIGTSTP, SIG_IGN);

    if (argc > 1) {
        FILE *f = fopen(argv[1], "r");

        if (!f) {
            fprintf(stderr, "cshell: %s: %s\n", argv[1], strerror(errno));
            return 1;
        }
        run_source(f);
        fclose(f);
        return g_status;
    }

    if (!g_interactive) {
        run_source(stdin);
        return g_status;
    }

    hist_load();
    run_stdin_loop();
    hist_save();
    return g_status;
}

static void run_stdin_loop(void)
{
    char *line;

    while ((line = read_line(stdin)) != NULL) {
        char *expanded = NULL;

        if (!line[0]) { free(line); continue; }
        if (hist_expand(line, &expanded)) {
            printf("%s\n", expanded);
            if (strlen(expanded) >= CS_MAX_INPUT) {
                fprintf(stderr, "cshell: history expansion too long\n");
                free(expanded);
                free(line);
                continue;
            }
            free(line);
            line = expanded;
        }
        hist_add(line);

        char **args = malloc(sizeof(char *) * MAX_ARGS);
        if (!args) { free(line); break; }
        int n = tokenize(line, args, MAX_ARGS);
        if (n > 0) {
            expand_vars(args, &n);
            expand_globs(args, &n);
            run_list(args, n);
        }
        for (int i = 0; i < n; i++) free(args[i]);
        free(args);
        free(line);
    }
    putchar('\n');
}

/* Read one line from a stream. Returns a malloc'd string without the
 * trailing newline, or NULL at EOF. */
static char *read_line(FILE *f)
{
    size_t cap = 256, len = 0;
    char *buf = malloc(cap);
    int c;

    if (!buf) return NULL;
    while ((c = fgetc(f)) != EOF) {
        if (c == '\n') break;
        if (len + 2 > cap) {
            cap *= 2;
            char *nb = realloc(buf, cap);
            if (!nb) { free(buf); return NULL; }
            buf = nb;
        }
        buf[len++] = (char)c;
    }
    if (c == EOF && len == 0) { free(buf); return NULL; }
    while (len > 0 && (buf[len - 1] == '\r' || buf[len - 1] == ' ' ||
                       buf[len - 1] == '\t'))
        buf[--len] = '\0';
    buf[len] = '\0';
    return buf;
}

/* Execute every non-empty line read from a stream. */
static void run_source(FILE *f)
{
    char *line;

    while ((line = read_line(f)) != NULL) {
        if (line[0]) {
            char **args = malloc(sizeof(char *) * MAX_ARGS);
            if (args) {
                int n = tokenize(line, args, MAX_ARGS);
                if (n > 0) {
                    expand_vars(args, &n);
                    expand_globs(args, &n);
                    run_list(args, n);
                }
                for (int i = 0; i < n; i++) free(args[i]);
                free(args);
            }
        }
        free(line);
    }
}

static void print_prompt(void)
{
    if (!g_interactive) return;
    char cwd[PATH_MAX];
    const char *home = getenv("HOME");
    if (!getcwd(cwd, sizeof(cwd))) strcpy(cwd, "?");
    if (home && *home && strncmp(cwd, home, strlen(home)) == 0)
        printf("~%s$ ", cwd + strlen(home));
    else
        printf("%s$ ", cwd);
    fflush(stdout);
}

static void on_sigint(int sig)
{
    (void)sig;
    if (g_interactive) {
        putchar('\n');
        print_prompt();
    }
}

static char *xstrdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *d = malloc(n);
    if (d) memcpy(d, s, n);
    return d;
}

static char *xstrndup(const char *s, size_t n)
{
    char *d = malloc(n + 1);
    if (d) { memcpy(d, s, n); d[n] = '\0'; }
    return d;
}

static void close_fd(int fd)
{
    if (fd > STDERR_FILENO) close(fd);
}

/* List operators terminate a command segment. */
static int is_list_op(const char *s)
{
    return !strcmp(s, ";") || !strcmp(s, "&&") || !strcmp(s, "||") ||
           !strcmp(s, "&");
}

/* Redirection operators, optionally with an fd prefix. */
static int is_redir_op(const char *s)
{
    int append = 0, to_fd = -1;
    return redir_kind(s, &append, &to_fd) > 0;
}

/* Source fd implied by a redirection token: 0, 1, or 2. */
static int redir_fd(const char *s)
{
    int fd = 0;
    if (isdigit((unsigned char)s[0])) {
        fd = s[0] - '0';
        if (isdigit((unsigned char)s[1])) fd = fd * 10 + (s[1] - '0');
    }
    return fd;
}

/* Classify a redirection token.
 * Returns 0 = not a redirection, 1 = input, 2 = output, 3 = duplicate fd.
 * Sets *append for >> and *to_fd for >&N. */
static int redir_kind(const char *s, int *append, int *to_fd)
{
    const char *p = s;
    int fd = STDIN_FILENO;

    if (append) *append = 0;
    if (to_fd) *to_fd = -1;

    if (isdigit((unsigned char)*p)) {
        while (isdigit((unsigned char)*p)) p++;
        if (p == s + 1) fd = s[0] - '0';
        else if (p == s + 2) fd = (s[0] - '0') * 10 + (s[1] - '0');
        else return 0;
    }
    if (*p == '<' && p[1] == '\0') return 1;
    if (*p == '>') {
        if (p[1] == '\0') return 2;
        if (p[1] == '>' && p[2] == '\0') { if (append) *append = 1; return 2; }
        if (p[1] == '&' && isdigit((unsigned char)p[2]) && p[3] == '\0') {
            if (to_fd) *to_fd = p[2] - '0';
            return 3;
        }
    }
    if (p == s && p[0] == '>' && p[1] == '&' &&
        isdigit((unsigned char)p[2]) && p[3] == '\0') {
        if (to_fd) *to_fd = p[2] - '0';
        return 3;
    }
    return 0;
}

/* Split line into tokens. Operators are their own tokens even without spaces. */
static int tokenize(const char *line, char **args, int max)
{
    int n = 0;
    const char *p = line;

#define TOK_PUSH()                                                          \
    do {                                                                    \
        tok[tl] = '\0';                                                     \
        if (n < max - 1) {                                                  \
            if (has_quote) g_argflags[n] |= ARG_QUOTED;                     \
            args[n++] = tok;                                                \
        } else free(tok);                                                   \
        tok = NULL;                                                         \
    } while (0)

/* Next byte arrives literally: no quote, operator or glob treatment. */
#define TOK_LIT(ch)                                                         \
    do {                                                                    \
        if (tl + 2 > tc) {                                                  \
            tc *= 2;                                                        \
            char *nb = realloc(tok, tc);                                    \
            if (!nb) { free(tok); return n; }                               \
            tok = nb;                                                       \
        }                                                                   \
        g_argflags[n] |= ARG_QUOTED;                                        \
        tok[tl++] = (ch);                                                   \
    } while (0)

    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;

        size_t tl = 0, tc = 16;
        char *tok = malloc(tc);
        int has_quote = 0;
        if (!tok) break;

#define TOK_PUT(ch)                                                         \
    do {                                                                    \
        if (tl + 2 > tc) {                                                  \
            tc *= 2;                                                        \
            char *nb = realloc(tok, tc);                                    \
            if (!nb) { free(tok); return n; }                               \
            tok = nb;                                                       \
        }                                                                   \
        tok[tl++] = (ch);                                                   \
    } while (0)

        /* A pure run of digits directly before > or < is an fd prefix. */
        while (*p && *p != ' ' && *p != '\t') {
            char c = *p;

            if (c == '\'' || c == '"') {
                char q = c;
                has_quote = 1;
                p++;
                while (*p && *p != q) {
                    /* Backslash is literal in single quotes. In double
                     * quotes it only escapes " \ $ ` and newline. */
                    if (q == '"' && *p == '\\' &&
                        (p[1] == '"' || p[1] == '\\' || p[1] == '$' ||
                         p[1] == '`' || p[1] == '\n')) {
                        p++;
                        if (*p == '\n') { p++; continue; }
                        TOK_LIT(*p++);
                    } else {
                        TOK_LIT(*p++);
                    }
                }
                if (*p == q) p++;
                continue;
            }
            if (c == '\\' && p[1]) {
                p++;
                if (*p == '\n') { p++; continue; }   /* line continuation */
                TOK_LIT(*p++);
                continue;
            }
            if (c == '|' || c == ';' || c == '&' || c == '<' || c == '>') {
                if (c == '>' && tl > 0) {
                    int alldig = 1;
                    for (size_t q = 0; q < tl; q++)
                        if (!isdigit((unsigned char)tok[q])) { alldig = 0; break; }
                    if (alldig) {
                        /* N> N>> N>&M  and  >&M */
                        if (p[1] == '&' && isdigit((unsigned char)p[2]) &&
                            p[3] != '&' && p[3] != '>') {
                            p += 3;
                            TOK_PUT('>');
                            TOK_PUT('&');
                            TOK_PUT(p[-1]);
                            TOK_PUSH();
                            goto next_token;
                        }
                        if (p[1] == '>') {
                            p += 2;
                            TOK_PUT('>');
                            TOK_PUT('>');
                            TOK_PUSH();
                            goto next_token;
                        }
                        p++;
                        TOK_PUT('>');
                        TOK_PUSH();
                        goto next_token;
                    }
                }
                if (c == '>' && tl == 0 && p[1] == '&' &&
                    isdigit((unsigned char)p[2]) && p[3] != '&' &&
                    p[3] != '>') {
                    p += 3;
                    TOK_PUT('>');
                    TOK_PUT('&');
                    TOK_PUT(p[-1]);
                    TOK_PUSH();
                    goto next_token;
                }
                if (c == '<' && tl > 0) {
                    int alldig = 1;
                    for (size_t q = 0; q < tl; q++)
                        if (!isdigit((unsigned char)tok[q])) { alldig = 0; break; }
                    if (alldig) {
                        p++;
                        TOK_PUT('<');
                        TOK_PUSH();
                        goto next_token;
                    }
                }
                if (tl > 0) TOK_PUSH();
                if (c == '|' && p[1] == '|') {
                    if (n < max - 1) args[n++] = xstrdup("||");
                    p += 2;
                } else if (c == '&' && p[1] == '&') {
                    if (n < max - 1) args[n++] = xstrdup("&&");
                    p += 2;
                } else if (c == '>' && p[1] == '>') {
                    if (n < max - 1) args[n++] = xstrdup(">>");
                    p += 2;
                } else {
                    char op[2] = { c, 0 };
                    if (n < max - 1) args[n++] = xstrdup(op);
                    p++;
                }
                goto next_token;
            }
            TOK_PUT(*p++);
        }

        if (tl > 0 || has_quote) TOK_PUSH();
        else free(tok);
next_token:
        continue;
#undef TOK_PUT
#undef TOK_PUSH
    }
    args[n] = NULL;
    return n;
}

/* Expand $NAME, ${NAME}, $? and $$ in place. Quoted '$' stays literal. */
static void expand_vars(char **args, int *n)
{
    char *out[MAX_ARGS];
    unsigned char flags[MAX_ARGS];
    int m = 0;

    for (int i = 0; i < *n; i++) {
        char *s = args[i];
        size_t cap = strlen(s) + 16, len = 0;
        char *buf = malloc(cap);
        int in_squote = 0, in_dquote = 0;

        /* Nothing to expand: skip the copy entirely (hot path). */
        if (!strpbrk(s, "$'\"\\") || !buf) {
            out[m++] = s;
            flags[m - 1] = g_argflags[i];
            free(buf);
            continue;
        }

        for (size_t j = 0; s[j]; ) {
            char c = s[j];

            if (c == '\'' && !in_dquote) { in_squote = !in_squote; j++; continue; }
            if (c == '"' && !in_squote) { in_dquote = !in_dquote; j++; continue; }
            if (c == '\\' && s[j + 1]) {
                if (len + 3 > cap) { cap *= 2; GROW(buf); if (!buf) goto keep; }
                buf[len++] = s[j++];
                buf[len++] = s[j++];
                continue;
            }
            if (c == '$' && !in_squote) {
                char name[256];
                size_t nl = 0;
                const char *val = NULL;
                char num[32];

                j++;
                if (s[j] == '{') {
                    j++;
                    while (s[j] && s[j] != '}' && nl < sizeof(name) - 1)
                        name[nl++] = s[j++];
                    if (s[j] == '}') j++;
                    if (!nl) {
                        /* $ or ${} with no name: literal '$'. */
                        if (len + 2 > cap) { cap *= 2; GROW(buf); if (!buf) goto keep; }
                        buf[len++] = '$';
                        continue;
                    }
                    name[nl] = '\0';
                } else if (s[j] == '?' || s[j] == '$' || s[j] == '!') {
                    name[0] = s[j++];
                    name[1] = '\0';
                } else {
                    while (s[j] && (isalnum((unsigned char)s[j]) || s[j] == '_') &&
                           nl < sizeof(name) - 1)
                        name[nl++] = s[j++];
                    name[nl] = '\0';
                }
                if (!strcmp(name, "?")) {
                    snprintf(num, sizeof(num), "%d", g_status);
                    val = num;
                } else if (!strcmp(name, "$")) {
                    snprintf(num, sizeof(num), "%d", (int)getpid());
                    val = num;
                } else if (!strcmp(name, "!")) {
                    snprintf(num, sizeof(num), "%d",
                             g_job_count ? (int)g_jobs[g_job_count - 1] : 0);
                    val = num;
                } else if (name[0]) {
                    val = getenv(name);
                } else {
                    if (len + 2 > cap) { cap *= 2; GROW(buf); if (!buf) goto keep; }
                    buf[len++] = '$';
                    continue;
                }
                if (val && *val) {
                    size_t vl = strlen(val);
                    while (len + vl + 2 > cap) { cap *= 2; }
                    GROW(buf);
                    if (!buf) goto keep;
                    memcpy(buf + len, val, vl);
                    len += vl;
                }
                continue;
            }
            if (len + 3 > cap) { cap *= 2; GROW(buf); if (!buf) goto keep; }
            buf[len++] = c;
            j++;
        }
        buf[len] = '\0';
        free(s);
        out[m++] = buf;
        flags[m - 1] = g_argflags[i];
        continue;
keep:
        /* Allocation failure: hand back the original owned pointer. */
        free(buf);
        out[m++] = s;
        flags[m - 1] = g_argflags[i];
    }
    out[m] = NULL;
    *n = m;
    memcpy(args, out, sizeof(char *) * (size_t)(m + 1));
    memcpy(g_argflags, flags, (size_t)m);
}

static void expand_globs(char **args, int *n)
{
    char *out[MAX_ARGS];
    unsigned char flags[MAX_ARGS];
    int m = 0;

    for (int i = 0; i < *n; i++) {
        char *s = args[i];
        if ((g_argflags[i] & ARG_QUOTED) || is_redir_op(s) ||
            !strpbrk(s, "*?[")) {
            out[m++] = s;
            flags[m - 1] = g_argflags[i];
            continue;
        }
        glob_t g;
        memset(&g, 0, sizeof(g));
        /* GLOB_NOCHECK keeps the pattern itself when nothing matches, so the
         * caller always has a heap pointer to free in every slot. */
        if (glob(s, GLOB_NOCHECK, NULL, &g) == 0) {
            for (size_t k = 0; k < g.gl_pathc && m < MAX_ARGS - 1; k++)
                out[m++] = xstrdup(g.gl_pathv[k]);
            globfree(&g);
            free(s);
        } else if (errno == GLOB_NOSPACE && m < MAX_ARGS - 1) {
            out[m++] = xstrdup(s);
            free(s);
        } else {
            globfree(&g);
            out[m++] = s;
        }
        flags[m - 1] = 0;
    }
    out[m] = NULL;
    *n = m;
    memcpy(args, out, sizeof(char *) * (size_t)(m + 1));
    memcpy(g_argflags, flags, (size_t)m);
}

static void reap_jobs(void)
{
    int st;
    pid_t pid;
    while ((pid = waitpid(-1, &st, WNOHANG)) > 0) {
        for (int i = 0; i < g_job_count; i++) {
            if (g_jobs[i] == pid) {
                g_jobs[i] = g_jobs[--g_job_count];
                break;
            }
        }
    }
}

/* status of a whole list: handles ; && || & */
static void run_list(char **args, int n)
{
    int i = 0;
    int status = 0;
    int pending = 0; /* 1 = &&, 2 = || */

    while (i < n) {
        int j = i;
        while (j < n && !is_list_op(args[j])) j++;

        int run = 1;
        if (pending == 1 && status != 0) run = 0;
        if (pending == 2 && status == 0) run = 0;
        if (run) {
            if (j > i) status = run_segment(args + i, j - i, 0);
        } else {
            /* A skipped segment still counts as a successful one from the
             * point of view of the operator that follows it. */
            status = 0;
        }
        if (j >= n) break;

        const char *op = args[j];
        if (!strcmp(op, "&&")) pending = 1;
        else if (!strcmp(op, "||")) pending = 2;
        else pending = 0;
        i = j + 1;
        if (j + 1 >= n) break;          /* trailing operator: nothing left */

        int k = j + 1;
        while (k < n && !is_list_op(args[k])) k++;
        if (k < n && !strcmp(args[k], "&")) {
            /* & backgrounds the whole && / || group in front of it. */
            status = run_segment(args + i, k - i, 1);
            i = k + 1;
            pending = 0;
        }
    }
    g_status = status;
}

/* Fork a child that applies redirections and runs cmd. */
static int run_segment(char **args, int n, int bg)
{
    /* leading NAME=value assignments */
    int first = 0;
    while (first < n) {
        char *eq = strchr(args[first], '=');
        if (!eq || eq == args[first]) break;
        int ok = 1;
        for (char *q = args[first]; q < eq; q++)
            if (!isalnum((unsigned char)*q) && *q != '_') { ok = 0; break; }
        if (!ok) break;
        if (is_redir_op(args[first]) || is_list_op(args[first])) break;
        setenv(xstrndup(args[first], (size_t)(eq - args[first])), eq + 1, 1);
        first++;
    }
    if (first > 0) {
        memmove(g_argflags, g_argflags + first, (size_t)(n - first));
        args += first;
        n -= first;
    }
    if (n <= 0) return 0;

    reap_jobs();

    /* Split off redirections so they apply to a non-pipeline command too.
     * A bare operator is only paired with a filename when it needs one and
     * something is actually left in the segment. */
    char *cmd[MAX_ARGS];
    char *redir[MAX_ARGS];
    unsigned char redir_has_operand[MAX_ARGS];
    int ci = 0, nr = 0;
    for (int i = 0; i < n; i++) {
        if (!is_redir_op(args[i])) {
            cmd[ci++] = args[i];
            continue;
        }
        int append = 0, to_fd = -1;
        int kind = redir_kind(args[i], &append, &to_fd);
        redir[nr] = args[i];
        redir_has_operand[nr] = 0;
        nr++;
        if (kind != 3 && i + 1 < n && !is_redir_op(args[i + 1])) {
            redir[nr] = args[++i];
            redir_has_operand[nr] = 1;
            nr++;
        }
    }
    cmd[ci] = NULL;

    if (ci == 0) {
        if (nr) {
            fprintf(stderr, "cshell: redirect with no command\n");
            return 1;
        }
        return 0;
    }

    int has_pipe = 0;
    for (int i = 0; i < ci; i++)
        if (!strcmp(cmd[i], "|")) { has_pipe = 1; break; }

    if (bg) {
        pid_t pid = fork();
        if (pid < 0) {
            perror("fork");
            return 1;
        }
        if (pid == 0) {
            signal(SIGINT, SIG_DFL);
            signal(SIGQUIT, SIG_DFL);
            int st = has_pipe ? run_pipeline(cmd, ci)
                              : run_child(cmd, ci, redir, redir_has_operand, nr);
            _exit(st & 0xff);
        }
        if (g_job_count < MAX_JOBS) g_jobs[g_job_count++] = pid;
        printf("[%d] %d\n", g_job_count, (int)pid);
        return 0;
    }

    if (has_pipe) return run_pipeline(cmd, ci);

    /* Builtins and external commands share the same redirection path so that
     * `echo hi > f` and `exit 3 > f` behave. */
    return run_child(cmd, ci, redir, redir_has_operand, nr);
}

static int run_pipeline(char **args, int n)
{
    int pipes[MAX_PIPE][2];
    pid_t pids[MAX_PIPE];
    int start = 0, seg = 0, status = 0;

    for (int k = 0; k < MAX_PIPE; k++) {
        pipes[k][0] = -1;
        pipes[k][1] = -1;
    }

    for (int i = 0; i <= n; i++) {
        if (i != n && strcmp(args[i], "|") != 0) continue;

        char *cmd[MAX_ARGS];
        int ci = 0;
        char *in_file = NULL, *out_file = NULL, *err_file = NULL;
        int append = 0, err_to_out = 0;

        for (int j = start; j < i; j++) {
            int kind = redir_kind(args[j], &append, NULL);
            if (kind == 1 && j + 1 < i) {
                in_file = args[++j];
            } else if (kind == 2 && j + 1 < i) {
                out_file = args[++j];
            } else if (kind == 3) {
                err_to_out = 1;
            } else if (!is_redir_op(args[j])) {
                cmd[ci++] = args[j];
            }
        }
        if (ci == 0) { start = i + 1; continue; }
        cmd[ci] = NULL;

        int has_next = (i < n);
        if (has_next && cs_pipe(pipes[seg]) < 0) {
            perror("pipe");
            return 1;
        }

        pid_t pid = fork();
        if (pid < 0) {
            perror("fork");
            return 1;
        }
        if (pid == 0) {
            signal(SIGINT, SIG_DFL);
            signal(SIGQUIT, SIG_DFL);

            if (seg > 0) dup2(pipes[seg - 1][0], STDIN_FILENO);
            if (has_next) dup2(pipes[seg][1], STDOUT_FILENO);

            if (in_file) {
                int fd = open(in_file, O_RDONLY);
                if (fd < 0) {
                    fprintf(stderr, "cshell: %s: %s\n", in_file, strerror(errno));
                    _exit(127);
                }
                dup2(fd, STDIN_FILENO);
                close(fd);
            }
            if (out_file) {
                int flags = O_WRONLY | O_CREAT | (append ? O_APPEND : O_TRUNC);
                int fd = open(out_file, flags, 0644);
                if (fd < 0) {
                    fprintf(stderr, "cshell: %s: %s\n", out_file, strerror(errno));
                    _exit(127);
                }
                dup2(fd, STDOUT_FILENO);
                close(fd);
            }
            if (err_file) {
                int fd = open(err_file, O_WRONLY | O_CREAT | O_TRUNC, 0644);
                if (fd < 0) {
                    fprintf(stderr, "cshell: %s: %s\n", err_file, strerror(errno));
                    _exit(127);
                }
                dup2(fd, STDERR_FILENO);
                close(fd);
            }
            if (err_to_out) dup2(STDOUT_FILENO, STDERR_FILENO);

            /* Close every inherited pipe descriptor, including the ends this
             * segment already dup2'd onto stdin/stdout. */
            for (int k = 0; k < MAX_PIPE; k++) {
                close_fd(pipes[k][0]);
                close_fd(pipes[k][1]);
            }

            /* Builtins run in the child when part of a pipeline. stdout is
             * block-buffered when it points at a pipe, so flush before
             * _exit or the output is discarded. */
            int bi = builtin(cmd, ci);
            fflush(NULL);
            if (bi == 1) _exit(g_status & 0xff);
            if (bi == 2) _exit(0);
            execvp(cmd[0], cmd);
            fprintf(stderr, "cshell: %s: %s\n", cmd[0], strerror(errno));
            _exit(errno == ENOENT ? 127 : 126);
        }

        pids[seg] = pid;
        if (seg > 0) close(pipes[seg - 1][0]);   /* my input end */
        if (has_next) close(pipes[seg][1]);      /* my output end */
        seg++;
        start = i + 1;
    }
    if (seg > 0) close(pipes[seg - 1][0]);

    for (int k = 0; k < seg; k++) {
        int st = 0;
        waitpid(pids[k], &st, 0);
        if (k == seg - 1) {
            if (WIFEXITED(st)) status = WEXITSTATUS(st);
            else if (WIFSIGNALED(st)) status = 128 + WTERMSIG(st);
            else status = 1;
        }
    }
    g_status = status;
    return status;
}

/* Apply redirections to a single (non-pipeline) command and run it.
 *
 * Everything that can fail (open, bad dup) happens before a child is forked,
 * and the parent's descriptors are always restored, so a failed redirect
 * never leaves the shell pointing at the wrong file. */
static int run_child(char **cmd, int ci, char **redir,
                     const unsigned char *has_operand, int nr)
{
    int saved[3] = { -1, -1, -1 };
    int to_fd = -1, append = 0;

    /* Save a descriptor once, the first time it is redirected. */
#define SAVE(fd)                                                            \
    do {                                                                    \
        if ((fd) < 3 && saved[(fd)] < 0) saved[(fd)] = dup(fd);             \
    } while (0)

    for (int i = 0; i < nr; i++) {
        int kind = redir_kind(redir[i], &append, &to_fd);
        int fd = redir_fd(redir[i]);
        int has_oper = has_operand[i];

        if (!kind) continue;
        if (kind != 3 && !has_oper) {
            fprintf(stderr, "cshell: %s: missing filename\n", redir[i]);
            goto fail;
        }
        if (kind == 3) {
            /* N>&M only works when M is still open in the shell. */
            if (to_fd > 2 || fcntl(to_fd, F_GETFD) < 0) {
                fprintf(stderr, "cshell: %d: bad file descriptor\n", to_fd);
                goto fail;
            }
            SAVE(fd);
            if (dup2(to_fd, fd) < 0) goto fail;
            continue;
        }
        if (fd > 2) {
            SAVE(3);
            if (fcntl(fd, F_GETFD) < 0) {
                fprintf(stderr, "cshell: %d: bad file descriptor\n", fd);
                goto fail;
            }
        }
        int nfd;
        if (kind == 1) {
            nfd = open(redir[i + 1], O_RDONLY);
        } else {
            int flags = O_WRONLY | O_CREAT | (append ? O_APPEND : O_TRUNC);
            nfd = open(redir[i + 1], flags, 0644);
        }
        if (nfd < 0) {
            fprintf(stderr, "cshell: %s: %s\n", redir[i + 1], strerror(errno));
            goto fail;
        }
        if (fd > 2) {
            if (dup2(nfd, fd) < 0) {
                close(nfd);
                goto fail;
            }
            close(nfd);
            continue;
        }
        SAVE(fd);
        if (dup2(nfd, fd) < 0) {
            close(nfd);
            goto fail;
        }
        close(nfd);
    }
#undef SAVE

    int st;
    if (builtin(cmd, ci)) {
        st = g_status;
    } else {
        pid_t pid = fork();
        if (pid < 0) {
            perror("fork");
            st = 1;
        } else if (pid == 0) {
            signal(SIGINT, SIG_DFL);
            signal(SIGQUIT, SIG_DFL);
            execvp(cmd[0], cmd);
            fprintf(stderr, "cshell: %s: %s\n", cmd[0], strerror(errno));
            _exit(errno == ENOENT ? 127 : 126);
        } else {
            int wst;
            while (waitpid(pid, &wst, -1) < 0 && errno == EINTR)
                ;
            if (WIFEXITED(wst)) st = WEXITSTATUS(wst);
            else if (WIFSIGNALED(wst)) st = 128 + WTERMSIG(wst);
            else st = 1;
        }
    }
    goto restore;

fail:
    st = 1;
restore:
    for (int f = 0; f < 3; f++)
        if (saved[f] >= 0) {
            dup2(saved[f], f);
            close(saved[f]);
        }
    /* Restoring stdout may have replaced a buffered stream target. */
    if (saved[1] >= 0) fflush(stdout);
    return st;
}

/* returns: 0 = not a builtin, 1 = ran (status in g_status), 2 = exit */
static int builtin(char **args, int n)
{
    if (!args[0]) return 0;
    if (!strcmp(args[0], "cd"))     { g_status = bi_cd(args, n); return 1; }
    if (!strcmp(args[0], "echo"))   { g_status = bi_echo(args, n); return 1; }
    if (!strcmp(args[0], "export")) { g_status = bi_export(args, n); return 1; }
    if (!strcmp(args[0], "history")){ g_status = bi_history(); return 1; }
    if (!strcmp(args[0], "jobs"))   { g_status = bi_jobs(); return 1; }
    if (!strcmp(args[0], "pwd"))    { g_status = bi_pwd(); return 1; }
    if (!strcmp(args[0], "wait"))   { g_status = bi_wait(); return 1; }
    if (!strcmp(args[0], "exit")) {
        int code = (n > 1) ? atoi(args[1]) : g_status;
        exit(code & 0xff);
    }
    return 0;
}

static int bi_cd(char **a, int n)
{
    const char *target = (n > 1) ? a[1] : getenv("HOME");
    if (!target || !*target) {
        fprintf(stderr, "cshell: cd: missing operand\n");
        return 1;
    }
    if (!strcmp(target, "-")) {
        if (!g_prev_cwd[0]) {
            fprintf(stderr, "cshell: cd: no previous directory\n");
            return 1;
        }
        target = g_prev_cwd;
    }
    char cur[PATH_MAX];
    if (!getcwd(cur, sizeof(cur))) cur[0] = '\0';
    if (chdir(target) != 0) {
        fprintf(stderr, "cshell: cd: %s: %s\n", target, strerror(errno));
        return 1;
    }
    if (cur[0]) snprintf(g_prev_cwd, sizeof(g_prev_cwd), "%s", cur);
    return 0;
}

static int bi_echo(char **a, int n)
{
    int i = 1, nl = 1;
    if (i < n && !strcmp(a[i], "-n")) { nl = 0; i++; }
    for (; i < n; i++) {
        fputs(a[i], stdout);
        if (i + 1 < n) putchar(' ');
    }
    if (nl) putchar('\n');
    return 0;
}

static int bi_export(char **a, int n)
{
    int st = 0;
    for (int i = 1; i < n; i++) {
        char *eq = strchr(a[i], '=');
        if (!eq || eq == a[i]) continue;
        char *name = xstrndup(a[i], (size_t)(eq - a[i]));
        if (setenv(name, eq + 1, 1) != 0) {
            fprintf(stderr, "cshell: export: %s: %s\n", name, strerror(errno));
            st = 1;
        }
        free(name);
    }
    return st;
}

static int bi_history(void)
{
    for (int i = 0; i < g_hist_count; i++)
        printf("%4d  %s\n", i + 1, g_hist[i]);
    return 0;
}

static int bi_jobs(void)
{
    reap_jobs();
    for (int i = 0; i < g_job_count; i++)
        printf("[%d]  running  %d\n", i + 1, (int)g_jobs[i]);
    return 0;
}

static int bi_pwd(void)
{
    char cwd[PATH_MAX];
    if (!getcwd(cwd, sizeof(cwd))) {
        fprintf(stderr, "cshell: pwd: %s\n", strerror(errno));
        return 1;
    }
    printf("%s\n", cwd);
    return 0;
}

static int bi_wait(void)
{
    while (g_job_count > 0) {
        int st;
        pid_t pid = waitpid(g_jobs[0], &st, 0);
        if (pid < 0 && errno == EINTR) continue;
        if (pid < 0) break;
        for (int i = 0; i < g_job_count; i++)
            if (g_jobs[i] == pid) { g_jobs[i] = g_jobs[--g_job_count]; break; }
    }
    return 0;
}

static void hist_add(const char *line)
{
    /* Only real input lines are history, not each line of a piped script. */
    if (!g_interactive) return;
    if (g_hist_count >= MAX_HIST) {
        free(g_hist[0]);
        memmove(g_hist, g_hist + 1, sizeof(char *) * (size_t)(MAX_HIST - 1));
        g_hist_count--;
    }
    g_hist[g_hist_count++] = xstrdup(line);
}

/* !N must keep referring to the same command across sessions. */
static void hist_load(void)
{
    if (!g_hist_file || !*g_hist_file) return;
    FILE *f = fopen(g_hist_file, "r");
    if (!f) return;
    char *line;
    while ((line = read_line(f)) != NULL) {
        if (line[0]) {
            g_hist[g_hist_count++] = line;
            if (g_hist_count >= MAX_HIST) {
                free(g_hist[0]);
                memmove(g_hist, g_hist + 1, sizeof(char *) * (size_t)(MAX_HIST - 1));
                g_hist_count--;
            }
        } else
            free(line);
    }
    fclose(f);
}

static void hist_save(void)
{
    if (!g_hist_file || !*g_hist_file || !g_hist_count) return;
    FILE *f = fopen(g_hist_file, "w");
    if (!f) return;
    for (int i = 0; i < g_hist_count; i++)
        fprintf(f, "%s\n", g_hist[i]);
    fclose(f);
}

static int hist_expand(const char *line, char **out)
{
    if (line[0] != '!') return 0;
    if (!line[1]) return 0;
    if (line[1] == '!') {
        if (g_hist_count == 0) return 0;
        *out = xstrdup(g_hist[g_hist_count - 1]);
        return 1;
    }
    if (isdigit((unsigned char)line[1])) {
        char *end = NULL;
        long idx = strtol(line + 1, &end, 10);
        if (*end) return 0;
        if (idx < 1 || idx > g_hist_count) {
            fprintf(stderr, "cshell: history: !%ld: not found\n", idx);
            *out = xstrdup("");
            return 1;
        }
        *out = xstrdup(g_hist[idx - 1]);
        return 1;
    }
    return 0;
}
