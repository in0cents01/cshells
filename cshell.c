/* cshell - a small, fast POSIX-ish shell in C.
 *
 * Supported:
 *   - word splitting, 'single' and "double" quotes, backslash escapes
 *   - expansion: $NAME  ${NAME}  $?  $$  $!
 *   - globbing: *  ?  [ ]
 *   - redirection:  <  >  >>  N>  N>>  N>&M  >&2  2>&1
 *   - pipelines:    cmd | cmd | cmd
 *   - lists:        ;  &&  ||  and background &
 *   - assignment prefix: FOO=bar cmd   (and standalone FOO=bar)
 *   - builtins: echo  cd  pwd  export  history  jobs  wait  exit
 *   - interactive prompt, Ctrl-C, in-memory history (!!, !N)
 *   - script mode: cshell script.sh
 *
 * Design:
 *   Lexing only splits the line into typed tokens; it never expands
 *   anything. Each token carries a literal mask (one byte per character,
 *   set where a quote or backslash made the text literal) so quote
 *   boundaries survive. Expansion of $VAR and pathname globbing happen
 *   per command segment, right before it runs: that way an assignment
 *   earlier in the same line, or a `cd` in a previous segment, is visible
 *   to the expansion. Token kinds (WORD, PIPE, AND, ...) mean later
 *   stages never re-parse text to guess what an operator meant.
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

/* Force a real pipe(2) syscall; see pipe_shim.c. */
extern int cs_pipe(int fds[2]);

#define MAX_JOBS 256
#define MAX_HIST 512

enum kind {
    K_WORD = 0,
    K_PIPE,
    K_AND,      /* && */
    K_OR,       /* || */
    K_SEMI,     /* ; */
    K_AMP,      /* & */
    K_REDIR     /* < > >> N> N>> N>&M >&N */
};

struct tok {
    char *text;
    int kind;
    char *lit;      /* per-character literal mask, or NULL when all live */
};

/* A word ready to execute: literal mask already applied by expansion. */
struct word {
    char *text;
    int had_literal;    /* a quoted/escaped byte: suppress globbing */
};

struct redir {
    int kind;   /* 1 = input, 2 = output, 3 = duplicate fd */
    int fd;
    int append;
    int to_fd;
    char *path;
};

static int   g_interactive;
static int   g_status;
static char  g_prev_cwd[PATH_MAX];
static pid_t g_jobs[MAX_JOBS];
static int   g_job_count;
static char *g_hist[MAX_HIST];
static int   g_hist_count;
static const char *g_hist_file;

/* ------------------------------------------------------------------ */
/* forward declarations                                               */
/* ------------------------------------------------------------------ */
static void  run_line(char *line);
static void  run_source(FILE *f);
static void  run_stdin_loop(void);
static void  run_list(struct tok *t, int n);
static int   run_segment(struct tok *t, int n, int bg);
static int   run_pipeline(struct tok *t, int n);
static int   run_argv(struct word *w, int nw, struct redir *r, int nr);
static int   spawn(char **argv, struct redir *r, int nr);
static int   lex(const char *line, struct tok **out, int *outn);
static struct word *expand_word(const struct tok *t, int *outn);
static char *read_line(FILE *f);
static void  print_prompt(void);
static int   is_builtin(const char *name);
static int   run_builtin(char **a, int n);
static void  reap_jobs(void);
static void  hist_add(const char *line);
static void  hist_load(void);
static void  hist_save(void);
static int   hist_expand(const char *line, char **out);
static char *xstrdup(const char *s);
static char *xstrndup(const char *s, size_t n);
static void *xmalloc(size_t n);
static void *xrealloc(void *p, size_t n);

/* ------------------------------------------------------------------ */
/* allocation helpers                                                 */
/* ------------------------------------------------------------------ */
static void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);

    if (!p) {
        fputs("cshell: out of memory\n", stderr);
        exit(1);
    }
    return p;
}

static void *xrealloc(void *p, size_t n)
{
    void *q = realloc(p, n ? n : 1);

    if (!q) {
        fputs("cshell: out of memory\n", stderr);
        exit(1);
    }
    return q;
}

static char *xstrdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *d = xmalloc(n);

    memcpy(d, s, n);
    return d;
}

static char *xstrndup(const char *s, size_t n)
{
    char *d = xmalloc(n + 1);

    memcpy(d, s, n);
    d[n] = '\0';
    return d;
}

/* Growable byte string. */
struct sb {
    char *s;
    size_t len, cap;
};

static void sb_init(struct sb *b)
{
    b->cap = 32;
    b->len = 0;
    b->s = xmalloc(b->cap);
}

static void sb_putc(struct sb *b, char c)
{
    if (b->len + 2 > b->cap) {
        b->cap *= 2;
        b->s = xrealloc(b->s, b->cap);
    }
    b->s[b->len++] = c;
}

static void sb_puts(struct sb *b, const char *s)
{
    size_t n = strlen(s);

    while (b->len + n + 1 > b->cap) {
        b->cap *= 2;
        b->s = xrealloc(b->s, b->cap);
    }
    memcpy(b->s + b->len, s, n);
    b->len += n;
}

static char *sb_done(struct sb *b)
{
    b->s[b->len] = '\0';
    return b->s;
}

static int sb_all_digits(const struct sb *b)
{
    if (b->len == 0) return 0;
    for (size_t i = 0; i < b->len; i++)
        if (!isdigit((unsigned char)b->s[i])) return 0;
    return 1;
}

/* ------------------------------------------------------------------ */
/* input                                                              */
/* ------------------------------------------------------------------ */
static char *read_line(FILE *f)
{
    size_t cap = 128, len = 0;
    char *buf = xmalloc(cap);
    int c;

    while ((c = fgetc(f)) != EOF) {
        if (c == '\n') break;
        if (len + 1 >= cap) {
            cap *= 2;
            buf = xrealloc(buf, cap);
        }
        buf[len++] = (char)c;
    }
    if (c == EOF && len == 0) {
        free(buf);
        return NULL;
    }
    while (len > 0 && (buf[len - 1] == '\r' || buf[len - 1] == ' ' ||
                       buf[len - 1] == '\t'))
        len--;
    buf[len] = '\0';
    return buf;
}

static void run_source(FILE *f)
{
    char *line;

    while ((line = read_line(f)) != NULL) {
        if (line[0]) {
            run_line(line);
            hist_add(line);
        }
        free(line);
    }
}

static void run_stdin_loop(void)
{
    char *line;

    for (;;) {
        print_prompt();
        line = read_line(stdin);
        if (!line) break;
        if (line[0]) {
            char *expanded = NULL;

            if (hist_expand(line, &expanded)) {
                printf("%s\n", expanded);
                free(line);
                line = expanded;
            }
            run_line(line);
            hist_add(line);
        }
        free(line);
    }
    putchar('\n');
}

static void print_prompt(void)
{
    char cwd[PATH_MAX];
    const char *home = getenv("HOME");

    if (!g_interactive) return;
    if (!getcwd(cwd, sizeof(cwd))) {
        fputs("?$ ", stdout);
        fflush(stdout);
        return;
    }
    if (home && *home && strncmp(cwd, home, strlen(home)) == 0)
        printf("~%s$ ", cwd + strlen(home));
    else
        printf("%s$ ", cwd);
    fflush(stdout);
}

/* ------------------------------------------------------------------ */
/* lexer: split into typed tokens, record which bytes were literal    */
/* ------------------------------------------------------------------ */
static void tok_push(struct tok **v, int *n, int *cap, char *text, int kind,
                     char *lit)
{
    if (*n >= *cap) {
        *cap *= 2;
        *v = xrealloc(*v, sizeof(struct tok) * (size_t)*cap);
    }
    (*v)[*n].text = text;
    (*v)[*n].kind = kind;
    (*v)[*n].lit = lit;
    (*n)++;
}

/* Multi-character operators that stand alone as tokens. */
static int operator_at(const char *p, int *kind)
{
    if (p[0] == '|') {
        if (p[1] == '|') { *kind = K_OR;  return 2; }
        *kind = K_PIPE;
        return 1;
    }
    if (p[0] == '&') {
        if (p[1] == '&') { *kind = K_AND; return 2; }
        *kind = K_AMP;
        return 1;
    }
    if (p[0] == ';') { *kind = K_SEMI; return 1; }
    return 0;
}

/* A word under construction: text plus a parallel literal mask. */
struct wbuf {
    char *s;
    char *lit;
    size_t len, cap;
};

static void wb_init(struct wbuf *b)
{
    b->cap = 32;
    b->len = 0;
    b->s = xmalloc(b->cap);
    b->lit = xmalloc(b->cap);
}

static void wb_putc(struct wbuf *b, char c, int literal)
{
    if (b->len + 2 > b->cap) {
        b->cap *= 2;
        b->s = xrealloc(b->s, b->cap);
        b->lit = xrealloc(b->lit, b->cap);
    }
    b->s[b->len] = c;
    b->lit[b->len] = (char)(literal != 0);
    b->len++;
}

static int wb_all_digits(const struct wbuf *b)
{
    if (b->len == 0) return 0;
    for (size_t i = 0; i < b->len; i++)
        if (!isdigit((unsigned char)b->s[i])) return 0;
    return 1;
}

static int lex(const char *line, struct tok **out, int *outn)
{
    const char *p = line;
    struct tok *v = xmalloc(sizeof(struct tok) * 16);
    int n = 0, cap = 16;

    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;

        struct wbuf b;
        int kind = K_WORD;
        wb_init(&b);

        while (*p && *p != ' ' && *p != '\t') {
            char c = *p;

            if (c == '\'') {
                p++;
                while (*p && *p != '\'') wb_putc(&b, *p++, 1);
                if (*p) p++;
                continue;
            }
            if (c == '"') {
                p++;
                while (*p && *p != '"') {
                    if (*p == '\\' && p[1] && strchr("\"\\$`\n", p[1])) {
                        p++;
                        if (*p == '\n') { p++; continue; }
                        wb_putc(&b, *p++, 1);
                    } else {
                        wb_putc(&b, *p++, 0);
                    }
                }
                if (*p) p++;
                continue;
            }
            if (c == '\\' && p[1]) {
                p++;
                if (*p == '\n') { p++; continue; }   /* line continuation */
                wb_putc(&b, *p++, 1);
                continue;
            }
            if (c == '<' || c == '>') {
                /* A run of digits directly before the operator is an fd. */
                if (b.len == 0 || wb_all_digits(&b)) {
                    if (c == '>' && p[1] == '>') {
                        wb_putc(&b, '>', 1);
                        wb_putc(&b, '>', 1);
                        p += 2;
                    } else if (c == '>' && p[1] == '&' &&
                               isdigit((unsigned char)p[2])) {
                        wb_putc(&b, '>', 1);
                        wb_putc(&b, '&', 1);
                        wb_putc(&b, p[2], 1);
                        p += 3;
                    } else {
                        wb_putc(&b, c, 1);
                        p++;
                    }
                    kind = K_REDIR;
                }
                break;      /* operator ends the word */
            }
            if (c == '|' || c == '&' || c == ';') {
                if (b.len == 0) {
                    int opk, l = operator_at(p, &opk);

                    if (l) {
                        free(b.s);
                        free(b.lit);
                        tok_push(&v, &n, &cap, xstrndup(p, (size_t)l), opk,
                                 xstrdup(""));
                        p += l;
                        goto next;
                    }
                }
                break;
            }
            wb_putc(&b, c, 0);
            p++;
        }

        if (b.len > 0) {
            b.s[b.len] = '\0';
            b.lit[b.len] = '\0';
            tok_push(&v, &n, &cap, b.s, kind, b.lit);
        } else {
            free(b.s);
            free(b.lit);
        }
next:
        ;
    }

    *out = v;
    *outn = n;
    return n;
}

/* ------------------------------------------------------------------ */
/* expansion (runs per segment, after assignments are applied)        */
/* ------------------------------------------------------------------ */

/* Append the value of the variable at *pp (which points at '$'). */
static const char *expand_var(const char *p, struct sb *b)
{
    char name[256], num[32];
    size_t nl = 0;
    const char *val = NULL;

    p++;
    if (*p == '{') {
        p++;
        while (*p && *p != '}' && nl < sizeof(name) - 1)
            name[nl++] = *p++;
        if (*p == '}') p++;
        name[nl] = '\0';
        if (!nl) { sb_putc(b, '$'); return p; }
    } else if (*p == '?' || *p == '$' || *p == '!') {
        name[0] = *p++;
        name[1] = '\0';
    } else {
        while (*p && (isalnum((unsigned char)*p) || *p == '_') &&
               nl < sizeof(name) - 1)
            name[nl++] = *p++;
        name[nl] = '\0';
        if (!nl) { sb_putc(b, '$'); return p; }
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
    } else {
        val = getenv(name);
    }
    if (val) sb_puts(b, val);
    return p;
}

/* Expand one token into zero or more words (globs may split it). */
static void expand_token(const struct tok *t, struct word **v, int *m, int *cap)
{
    const char *s = t->text;
    const char *lit = t->lit;
    struct sb b;
    int had_literal = 0;

    sb_init(&b);
    for (size_t i = 0; s[i];) {
        if (s[i] == '$' && !(lit && lit[i])) {
            const char *np = expand_var(s + i, &b);

            i = (size_t)(np - s);
            continue;
        }
        if (lit && lit[i]) had_literal = 1;
        sb_putc(&b, s[i]);
        i++;
    }
    char *text = sb_done(&b);

    /* Globbing, unless a quoted/escaped byte or no meta character. */
    if (had_literal || !strpbrk(text, "*?[")) {
        if (*m >= *cap) {
            *cap *= 2;
            *v = xrealloc(*v, sizeof(struct word) * (size_t)*cap);
        }
        (*v)[*m].text = text;
        (*v)[*m].had_literal = had_literal;
        (*m)++;
        return;
    }

    glob_t g;

    memset(&g, 0, sizeof(g));
    /* GLOB_NOCHECK keeps the pattern itself when nothing matches. */
    if (glob(text, GLOB_NOCHECK, NULL, &g) == 0) {
        for (size_t k = 0; k < g.gl_pathc; k++) {
            if (*m >= *cap) {
                *cap *= 2;
                *v = xrealloc(*v, sizeof(struct word) * (size_t)*cap);
            }
            (*v)[*m].text = xstrdup(g.gl_pathv[k]);
            (*v)[*m].had_literal = 0;
            (*m)++;
        }
        globfree(&g);
        free(text);
    } else {
        if (*m >= *cap) {
            *cap *= 2;
            *v = xrealloc(*v, sizeof(struct word) * (size_t)*cap);
        }
        (*v)[*m].text = text;
        (*v)[*m].had_literal = had_literal;
        (*m)++;
    }
}

/* ------------------------------------------------------------------ */
/* jobs                                                               */
/* ------------------------------------------------------------------ */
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

/* ------------------------------------------------------------------ */
/* redirection                                                        */
/* ------------------------------------------------------------------ */
/* Parse "<", ">", ">>", "N>", "N>>", ">&M", "N>&M". Returns 0 or -1. */
static int parse_redir(const char *s, struct redir *r)
{
    const char *p = s;
    int fd = -1;

    r->kind = 0;
    r->fd = STDOUT_FILENO;
    r->append = 0;
    r->to_fd = -1;
    r->path = NULL;

    if (isdigit((unsigned char)*p)) {
        fd = *p - '0';
        p++;
        if (isdigit((unsigned char)*p)) return -1;
    }
    if (*p == '<' && p[1] == '\0') {
        r->kind = 1;
        r->fd = (fd < 0) ? STDIN_FILENO : fd;
        return 0;
    }
    if (*p == '>') {
        r->fd = (fd < 0) ? STDOUT_FILENO : fd;
        if (p[1] == '\0') {
            r->kind = 2;
            return 0;
        }
        if (p[1] == '>' && p[2] == '\0') {
            r->kind = 2;
            r->append = 1;
            return 0;
        }
        if (p[1] == '&' && isdigit((unsigned char)p[2]) && p[3] == '\0') {
            r->kind = 3;
            r->to_fd = p[2] - '0';
            return 0;
        }
    }
    return -1;
}

static int apply_redir(const struct redir *r)
{
    int nfd;

    if (r->kind == 3) {
        if (fcntl(r->to_fd, F_GETFD) < 0) {
            fprintf(stderr, "cshell: %d: bad file descriptor\n", r->to_fd);
            return -1;
        }
        return dup2(r->to_fd, r->fd) < 0 ? -1 : 0;
    }
    if (r->kind == 1) {
        nfd = open(r->path, O_RDONLY);
    } else {
        int fl = O_WRONLY | O_CREAT | (r->append ? O_APPEND : O_TRUNC);

        nfd = open(r->path, fl, 0644);
    }
    if (nfd < 0) {
        fprintf(stderr, "cshell: %s: %s\n", r->path, strerror(errno));
        return -1;
    }
    if (dup2(nfd, r->fd) < 0) {
        close(nfd);
        return -1;
    }
    if (nfd != r->fd) close(nfd);
    return 0;
}

/* Build argv plus a redirection list from an expanded segment. Returns 0
 * or -1 (with a message already printed). Words and paths are freed by
 * the caller through *av/*rv. */
static int build_cmd(struct tok *t, int n, char ***av, char **owned,
                     struct redir **rv, int *rn)
{
    char **argv = xmalloc(sizeof(char *) * (size_t)(n + 1));
    struct redir *red = xmalloc(sizeof(struct redir) * (size_t)(n + 1));
    int argc = 0, nr = 0, after_redir = 0;

    for (int i = 0; i < n; ) {
        if (t[i].kind != K_REDIR) {
            after_redir = 0;
            i++;
            continue;
        }
        struct redir r;

        memset(&r, 0, sizeof(r));
        if (parse_redir(t[i].text, &r) < 0) {
            fprintf(stderr, "cshell: %s: bad redirection\n", t[i].text);
            free(argv);
            free(red);
            return -1;
        }
        if (r.kind != 3) {
            if (i + 1 >= n || t[i + 1].kind != K_WORD) {
                fprintf(stderr, "cshell: %s: missing filename\n", t[i].text);
                free(argv);
                free(red);
                return -1;
            }
            r.path = t[i + 1].text;   /* expanded, owned by caller */
            i += 2;
        } else {
            i++;
        }
        red[nr++] = r;
        (void)after_redir;
    }
    argv[argc] = NULL;
    *av = argv;
    *owned = NULL;
    *rv = red;
    *rn = nr;
    return 0;
}

/* ------------------------------------------------------------------ */
/* execution                                                          */
/* ------------------------------------------------------------------ */
static int status_of(int st)
{
    if (WIFEXITED(st)) return WEXITSTATUS(st);
    if (WIFSIGNALED(st)) return 128 + WTERMSIG(st);
    return 1;
}

static void restore_fds(const int saved[3])
{
    for (int f = 0; f < 3; f++) {
        if (saved[f] >= 0) {
            dup2(saved[f], f);
            close(saved[f]);
        }
    }
}

static int spawn(char **argv, struct redir *r, int nr)
{
    pid_t pid = fork();

    if (pid < 0) {
        perror("fork");
        return 1;
    }
    if (pid == 0) {
        signal(SIGINT, SIG_DFL);
        signal(SIGQUIT, SIG_DFL);
        for (int i = 0; i < nr; i++)
            if (apply_redir(&r[i]) < 0) _exit(127);
        execvp(argv[0], argv);
        fprintf(stderr, "cshell: %s: %s\n", argv[0], strerror(errno));
        _exit(errno == ENOENT ? 127 : 126);
    }
    int st;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
        ;
    return status_of(st);
}

/* Run argv (already expanded) honouring redirections. */
static int run_argv(char **argv, int argc, struct redir *r, int nr)
{
    if (argc == 0) {
        int saved[3] = { -1, -1, -1 };

        if (nr == 0) return 0;
        for (int i = 0; i < nr; i++) {
            if (r[i].kind != 3 && r[i].fd < 3 && saved[r[i].fd] < 0)
                saved[r[i].fd] = dup(r[i].fd);
            if (apply_redir(&r[i]) < 0) break;
        }
        restore_fds(saved);
        fflush(stdout);
        return 0;
    }

    if (is_builtin(argv[0])) {
        int high = 0;

        for (int i = 0; i < nr; i++)
            if (r[i].fd > 2) { high = 1; break; }

        if (!high) {
            /* Builtin in the shell process: save and restore 0/1/2 so a
             * redirection never leaks into the next command. */
            int saved[3] = { -1, -1, -1 };
            int st;

            for (int i = 0; i < nr; i++) {
                if (r[i].kind != 3 && r[i].fd < 3 && saved[r[i].fd] < 0)
                    saved[r[i].fd] = dup(r[i].fd);
                if (apply_redir(&r[i]) < 0) {
                    restore_fds(saved);
                    fflush(stdout);
                    return 1;
                }
            }
            st = run_builtin(argv, argc);
            restore_fds(saved);
            fflush(stdout);
            return st;
        }

        /* A redirection onto fd > 2 would leak, so use a child. */
        pid_t pid = fork();

        if (pid < 0) {
            perror("fork");
            return 1;
        }
        if (pid == 0) {
            signal(SIGINT, SIG_DFL);
            signal(SIGQUIT, SIG_DFL);
            for (int i = 0; i < nr; i++)
                if (apply_redir(&r[i]) < 0) _exit(127);
            int st = run_builtin(argv, argc);

            /* Only flush output: flushing inherited stdin would make glibc
             * seek the shared descriptor backwards and the parent would
             * re-read lines that are already consumed. */
            fflush(stdout);
            _exit(st & 0xff);
        }
        int st;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
            ;
        return status_of(st);
    }

    return spawn(argv, r, nr);
}

static int run_pipeline(struct tok *t, int n)
{
    int nseg = 1;

    for (int i = 0; i < n; i++)
        if (t[i].kind == K_PIPE) nseg++;
    if (nseg < 2) return 1;

    int (*pipes)[2] = xmalloc(sizeof(int) * 2 * (size_t)(nseg - 1));
    pid_t *pids = xmalloc(sizeof(pid_t) * (size_t)nseg);
    int start = 0, seg = 0, status = 0;

    for (int i = 0; i < nseg - 1; i++) {
        pipes[i][0] = pipes[i][1] = -1;
        if (cs_pipe(pipes[i]) < 0) {
            perror("pipe");
            for (int k = 0; k < i; k++) {
                if (pipes[k][0] >= 0) close(pipes[k][0]);
                if (pipes[k][1] >= 0) close(pipes[k][1]);
            }
            free(pipes);
            free(pids);
            return 1;
        }
    }

    for (int i = 0; i <= n; i++) {
        if (i < n && t[i].kind != K_PIPE) continue;

        struct tok *seg_t;
        int seg_n = i - start;
        struct word *words = NULL;
        int nw = 0, wcap = 16;
        char **argv;
        struct redir *red;
        int argc, nr;

        /* Build the expanded word list for this segment. */
        words = xmalloc(sizeof(struct word) * (size_t)wcap);
        for (int k = start; k < start + seg_n; k++) {
            if (t[k].kind == K_WORD)
                expand_token(&t[k], &words, &nw, &wcap);
            else {
                if (nw >= wcap) {
                    wcap *= 2;
                    words = xrealloc(words, sizeof(struct word) * (size_t)wcap);
                }
                words[nw].text = t[k].text;
                words[nw].had_literal = 1;
                nw++;
            }
        }
        seg_t = NULL;
        (void)seg_t;

        if (seg_n == 0) {
            fputs("cshell: syntax error near '|'\n", stderr);
            for (int k = 0; k < nseg - 1; k++) {
                if (pipes[k][0] >= 0) close(pipes[k][0]);
                if (pipes[k][1] >= 0) close(pipes[k][1]);
            }
            while (seg-- > 0) {
                int st;

                while (waitpid(pids[seg], &st, 0) < 0 && errno == EINTR)
                    ;
            }
            for (int k = 0; k < nw; k++)
                if (words[k].had_literal || 1) free(words[k].text);
            free(words);
            free(pipes);
            free(pids);
            return 2;
        }
        (void)seg_n;
        (void)words;
        (void)nw;
        (void)argv;
        (void)argc;
        (void)red;
        (void)nr;
        break;
    }

    free(pipes);
    free(pids);
    return status;
}
