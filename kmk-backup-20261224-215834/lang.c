/*
 * lang.c - KMakeScript front-end and the Makefile-compatible front-end.
 */
#include "kmk.h"

static int kmk_make_eval_text(Build *b, const char *text, char *err,
                              size_t errcap);

/* ================================================================== */
/* Shared path/glob helpers                                            */
/* ================================================================== */

char *kmk_strip_last_ext(const char *s)
{
    char *r = kmk_strdup(s);
    char *base = r;
    char *p;
    for (p = r; *p; p++)
        if (*p == '/' || *p == '\\') base = p + 1;
    p = strrchr(base, '.');
    if (p && p != base) *p = '\0';
    return r;
}

char *kmk_as_flat(const char *s)
{
    char *r = kmk_strdup(s);
    char *p;
    size_t i;
    for (i = 0; r[i]; i++)
        if (r[i] == '\\') r[i] = '/';
    for (p = r; *p; p++)
        if (*p == '/') *p = '.';
    p = strrchr(r, '.');
    if (p && p != r) *p = '\0';
    return r;
}

static int cmp_str_ptr(const void *a, const void *b)
{
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

int kmk_glob(const char *pattern, StrVec *out)
{
    char *pat = kmk_strdup(pattern);
    char *slash;
    size_t prefix_len = 0;
    int has_wild = 0;
    const char *scan;
    for (scan = pat; *scan; scan++)
        if (*scan == '*' || *scan == '?') has_wild = 1;
    kmk_normalize_slashes(pat);
    slash = strrchr(pat, '/');
    if (slash) prefix_len = (size_t)(slash - pat + 1);

    if (!has_wild) {
        if (kmk_os_path_exists(pat) && !kmk_os_path_is_dir(pat))
            sv_add_unique(out, pat);
        free(pat);
        return 1;
    }

    /* Wildcards in the final component are supported; a glob with no match
       is simply empty. */
    {
        KmkDirIter *it = kmk_os_dir_open(pat);
        KmkDirEntry entry;
        if (it) {
            while (kmk_os_dir_next(it, &entry)) {
                char *item;
                if (entry.is_dir) continue;
                if (strcmp(entry.name, ".") == 0 || strcmp(entry.name, "..") == 0)
                    continue;
                item = (char *)kmk_alloc(prefix_len + strlen(entry.name) + 1);
                memcpy(item, pat, prefix_len);
                strcpy(item + prefix_len, entry.name);
                if (sv_find(out, item) < 0) sv_push_own(out, item);
                else free(item);
            }
            kmk_os_dir_close(it);
        }
    }
    free(pat);
    if (out->count > 1)
        qsort(out->items, (size_t)out->count, sizeof(char *), cmp_str_ptr);
    return 1;
}

static int ks_is_pascal(const char *s)
{
    size_t i;
    if (!s || !*s) return 0;
    if (!(s[0] >= 'A' && s[0] <= 'Z')) return 0;
    for (i = 1; s[i]; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!(isalnum(c) || c == '_')) return 0;
    }
    return 1;
}

static int ks_starts_word(const char *s, const char *word)
{
    size_t n = strlen(word);
    if (strncmp(s, word, n) != 0) return 0;
    return s[n] == '\0' || isspace((unsigned char)s[n]) || s[n] == '{' ||
           s[n] == '}';
}

/* ================================================================== */
/* KMakeScript AST                                                     */
/* ================================================================== */

typedef enum StmtKind {
    ST_ASSIGN,
    ST_IF,
    ST_FOR,
    ST_PROCESS
} StmtKind;

typedef struct Stmt Stmt;

typedef struct StmtList {
    Stmt **items;
    int count;
    int cap;
} StmtList;

struct Stmt {
    StmtKind kind;
    int line;
    char *name;      /* assignment variable / loop variable */
    char *text;      /* RHS / condition / list operand / process line */
    StmtList then_list;
    StmtList else_list;
};

typedef struct KParser {
    Build *b;
    const char *path;
    char **lines;
    int line_count;
    char err[KMK_ERROR_MAX];
} KParser;

typedef struct Interp Interp; /* defined after the parser */

static void stmt_list_init(StmtList *l)
{
    l->items = NULL;
    l->count = l->cap = 0;
}

static void stmt_list_push(StmtList *l, Stmt *s)
{
    if (l->count == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 8;
        l->items = (Stmt **)kmk_realloc(l->items,
                                        (size_t)l->cap * sizeof(Stmt *));
    }
    l->items[l->count++] = s;
}

static void stmt_free(Stmt *s)
{
    int i;
    if (!s) return;
    free(s->name);
    free(s->text);
    for (i = 0; i < s->then_list.count; i++) stmt_free(s->then_list.items[i]);
    free(s->then_list.items);
    for (i = 0; i < s->else_list.count; i++) stmt_free(s->else_list.items[i]);
    free(s->else_list.items);
    free(s);
}

static void stmt_list_free(StmtList *l)
{
    int i;
    for (i = 0; i < l->count; i++) stmt_free(l->items[i]);
    free(l->items);
    l->items = NULL;
    l->count = l->cap = 0;
}

static Stmt *stmt_new(StmtKind kind, int line)
{
    Stmt *s = (Stmt *)kmk_alloc(sizeof(Stmt));
    memset(s, 0, sizeof(*s));
    s->kind = kind;
    s->line = line;
    return s;
}

static void kp_error(KParser *p, int line, const char *fmt, ...)
{
    char msg[1536];
    va_list ap;
    if (p->err[0]) return;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (line > 0)
        snprintf(p->err, sizeof(p->err), "%s:%d: %s", p->path, line, msg);
    else
        snprintf(p->err, sizeof(p->err), "%s: %s", p->path, msg);
}

static int kp_parse_stmt_list(KParser *p, int ctx, int *ip, StmtList *out);

static Stmt *kp_parse_assignment(KParser *p, int line_no, char *line,
                                 int allow_process)
{
    char *eq = strchr(line, '=');
    char *left;
    char *right;
    Stmt *s;
    if (!eq) return NULL;
    /* Reject relation arrows accidentally containing '=' (not used by the
       language, but keeps the diagnostic honest). */
    left = kmk_strndup(line, (size_t)(eq - line));
    {
        char *l = kmk_trim(left);
        if (!ks_is_pascal(l)) {
            /* In Processing a line that merely contains '=' in an odd place
               should be reported as a malformed relation instead of a bad
               variable name. */
            if (allow_process) {
                free(left);
                return NULL;
            }
            kp_error(p, line_no,
                     "invalid variable name '%s' (variables use PascalCase)",
                     l);
            free(left);
            return NULL;
        }
        right = kmk_strdup(kmk_trim(eq + 1));
        s = stmt_new(ST_ASSIGN, line_no);
        s->name = kmk_strdup(l);
        s->text = right;
    }
    free(left);
    return s;
}

static int kp_ends_with_open_brace(char *line)
{
    size_t n = strlen(line);
    if (n == 0 || line[n - 1] != '{') return 0;
    line[n - 1] = '\0';
    {
        char *t = kmk_trim(line);
        if (t != line) memmove(line, t, strlen(t) + 1);
    }
    return 1;
}

static int kp_parse_if(KParser *p, int ctx, int *ip, StmtList *out)
{
    char *line = kmk_trim(p->lines[*ip]);
    int line_no = *ip + 1;
    char *cond;
    Stmt *root;
    Stmt *cur;
    if (!kp_ends_with_open_brace(line)) {
        kp_error(p, line_no, "If must end with '{'");
        return 0;
    }
    cond = kmk_trim(line + 2);
    if (!*cond) {
        kp_error(p, line_no, "If requires a condition");
        return 0;
    }
    root = stmt_new(ST_IF, line_no);
    root->text = kmk_strdup(cond);
    cur = root;
    (*ip)++;
    if (!kp_parse_stmt_list(p, ctx, ip, &cur->then_list)) {
        stmt_free(root);
        return 0;
    }
    for (;;) {
        char *close, *rest;
        if (*ip >= p->line_count) {
            kp_error(p, line_no, "missing '}' for If block");
            stmt_free(root);
            return 0;
        }
        close = kmk_trim(p->lines[*ip]);
        if (close[0] != '}') {
            kp_error(p, *ip + 1, "expected '}' after If block");
            stmt_free(root);
            return 0;
        }
        rest = kmk_skip_ws(close + 1);
        if (!*rest) {
            (*ip)++;
            stmt_list_push(out, root);
            return 1;
        }
        if (strncmp(rest, "Else", 4) != 0 ||
            (rest[4] && !isspace((unsigned char)rest[4]) && rest[4] != '{')) {
            kp_error(p, *ip + 1, "unexpected text after '}': %s", rest);
            stmt_free(root);
            return 0;
        }
        rest = kmk_trim(rest + 4);
        if (strcmp(rest, "{") == 0) {
            /* Plain Else block. */
            char *cl;
            (*ip)++;
            if (!kp_parse_stmt_list(p, ctx, ip, &cur->else_list)) {
                stmt_free(root);
                return 0;
            }
            if (*ip >= p->line_count) {
                kp_error(p, line_no, "missing '}' for Else block");
                stmt_free(root);
                return 0;
            }
            cl = kmk_trim(p->lines[*ip]);
            if (cl[0] != '}' || *kmk_skip_ws(cl + 1) != '\0') {
                kp_error(p, *ip + 1, "expected '}' after Else block");
                stmt_free(root);
                return 0;
            }
            (*ip)++;
            stmt_list_push(out, root);
            return 1;
        }
        if (ks_starts_word(rest, "If")) {
            Stmt *nested;
            char *cond2;
            if (!kp_ends_with_open_brace(rest)) {
                kp_error(p, *ip + 1, "Else If must end with '{'");
                stmt_free(root);
                return 0;
            }
            cond2 = kmk_trim(rest + 2);
            if (!*cond2) {
                kp_error(p, *ip + 1, "Else If requires a condition");
                stmt_free(root);
                return 0;
            }
            nested = stmt_new(ST_IF, *ip + 1);
            nested->text = kmk_strdup(cond2);
            stmt_list_push(&cur->else_list, nested);
            cur = nested;
            (*ip)++;
            if (!kp_parse_stmt_list(p, ctx, ip, &cur->then_list)) {
                stmt_free(root);
                return 0;
            }
            continue;
        }
        kp_error(p, *ip + 1, "expected '{' or If after Else, got '%s'", rest);
        stmt_free(root);
        return 0;
    }
}

static int kp_parse_for(KParser *p, int ctx, int *ip, StmtList *out)
{
    char *line = kmk_trim(p->lines[*ip]);
    int line_no = *ip + 1;
    char *rest, *var, *operand;
    Stmt *s;
    if (!kp_ends_with_open_brace(line)) {
        kp_error(p, line_no, "For must end with '{'");
        return 0;
    }
    rest = kmk_trim(line + 3);
    var = rest;
    while (*rest && !isspace((unsigned char)*rest)) rest++;
    if (!*rest) {
        kp_error(p, line_no, "For requires: For Variable In {List}");
        return 0;
    }
    *rest++ = '\0';
    if (!ks_is_pascal(var)) {
        kp_error(p, line_no,
                 "invalid loop variable '%s' (variables use PascalCase)", var);
        return 0;
    }
    rest = kmk_trim(rest);
    if (strncmp(rest, "In", 2) != 0 || (rest[2] && !isspace((unsigned char)rest[2]))) {
        kp_error(p, line_no, "For syntax is: For Variable In {List}");
        return 0;
    }
    operand = kmk_trim(rest + 2);
    if (!*operand) {
        kp_error(p, line_no, "For requires a list operand after In");
        return 0;
    }
    s = stmt_new(ST_FOR, line_no);
    s->name = kmk_strdup(var);
    s->text = kmk_strdup(operand);
    (*ip)++;
    if (!kp_parse_stmt_list(p, ctx, ip, &s->then_list)) {
        stmt_free(s);
        return 0;
    }
    if (*ip >= p->line_count) {
        kp_error(p, line_no, "missing '}' for For block");
        stmt_free(s);
        return 0;
    }
    {
        char *cl = kmk_trim(p->lines[*ip]);
        if (cl[0] != '}' || *kmk_skip_ws(cl + 1) != '\0') {
            kp_error(p, *ip + 1, "expected '}' after For block");
            stmt_free(s);
            return 0;
        }
    }
    (*ip)++;
    stmt_list_push(out, s);
    return 1;
}

static int kp_parse_stmt_list(KParser *p, int ctx, int *ip, StmtList *out)
{
    while (*ip < p->line_count) {
        char *line = kmk_trim(p->lines[*ip]);
        int line_no = *ip + 1;
        Stmt *s;
        if (!*line || line[0] == '#') {
            (*ip)++;
            continue;
        }
        if (line[0] == '}') break;
        if (ks_starts_word(line, "If")) {
            if (!kp_parse_if(p, ctx, ip, out)) return 0;
            continue;
        }
        if (ks_starts_word(line, "For")) {
            if (!kp_parse_for(p, ctx, ip, out)) return 0;
            continue;
        }
        if (kmk_strnicmp(line, "switch", 6) == 0) {
            kp_error(p, line_no, "switch is not supported by KMakeScript");
            return 0;
        }
        if (ks_starts_word(line, "Else")) {
            kp_error(p, line_no, "Else without a matching If");
            return 0;
        }
        if (ctx == 1) { /* Collecting */
            s = kp_parse_assignment(p, line_no, line, 0);
            if (!s) {
                if (!p->err[0])
                    kp_error(p, line_no,
                             "expected a variable assignment in Collecting");
                return 0;
            }
            stmt_list_push(out, s);
            (*ip)++;
            continue;
        }
        if (ctx == 2) { /* Processing */
            s = kp_parse_assignment(p, line_no, line, 1);
            if (s) {
                stmt_list_push(out, s);
                (*ip)++;
                continue;
            }
            if (p->err[0]) return 0;
            s = stmt_new(ST_PROCESS, line_no);
            s->text = kmk_strdup(line);
            stmt_list_push(out, s);
            (*ip)++;
            continue;
        }
        kp_error(p, line_no, "unexpected statement: %s", line);
        return 0;
    }
    return 1;
}

static int kp_parse_working_block(KParser *p, int *ip)
{
    while (*ip < p->line_count) {
        char *line = kmk_trim(p->lines[*ip]);
        int line_no = *ip + 1;
        char *colon, *name, *cmd;
        int existing;
        if (!*line || line[0] == '#') {
            (*ip)++;
            continue;
        }
        if (line[0] == '}') {
            if (*kmk_skip_ws(line + 1) != '\0') {
                kp_error(p, line_no, "unexpected text after '}'");
                return 0;
            }
            (*ip)++;
            return 1;
        }
        colon = strchr(line, ':');
        if (!colon) {
            kp_error(p, line_no,
                     "Working entry must be 'RuleName : command template'");
            return 0;
        }
        *colon = '\0';
        name = kmk_trim(line);
        cmd = kmk_trim(colon + 1);
        if (!ks_is_pascal(name)) {
            kp_error(p, line_no,
                     "invalid Working rule name '%s' (use PascalCase)", name);
            return 0;
        }
        if (!*cmd) {
            kp_error(p, line_no, "Working rule '%s' has an empty command", name);
            return 0;
        }
        existing = build_find_rule(p->b, name);
        if (existing >= 0) {
            free(p->b->rule_templates.items[existing]);
            p->b->rule_templates.items[existing] = kmk_strdup(cmd);
        } else {
            sv_push(&p->b->rule_names, name);
            sv_push(&p->b->rule_templates, cmd);
        }
        (*ip)++;
    }
    kp_error(p, 0, "missing '}' for Working block");
    return 0;
}

/* ================================================================== */
/* KMakeScript evaluator                                               */
/* ================================================================== */

typedef struct KValue {
    int is_list;
    StrVec items;
} KValue;

typedef struct KVar {
    char *name;
    KValue value;
} KVar;

struct Interp {
    KParser *p;
    Build *b;
    KVar *vars;
    int count;
    int cap;
    StrVec loop_values;
};

static void kvalue_init(KValue *v, int is_list)
{
    v->is_list = is_list;
    sv_init(&v->items);
}

static void kvalue_free(KValue *v)
{
    sv_free(&v->items);
}

static KValue kvalue_copy(const KValue *v)
{
    KValue r;
    int i;
    r.is_list = v->is_list;
    sv_init(&r.items);
    for (i = 0; i < v->items.count; i++) sv_push(&r.items, v->items.items[i]);
    return r;
}

static KValue kvalue_scalar(const char *s)
{
    KValue r;
    r.is_list = 0;
    sv_init(&r.items);
    sv_push(&r.items, s);
    return r;
}

static void kvalue_to_string(const KValue *v, StrBuf *out)
{
    int i;
    for (i = 0; i < v->items.count; i++) {
        if (i) sb_putc(out, ' ');
        sb_puts(out, v->items.items[i]);
    }
}

static KVar *var_lookup(Interp *it, const char *name)
{
    int i;
    for (i = 0; i < it->count; i++)
        if (strcmp(it->vars[i].name, name) == 0) return &it->vars[i];
    return NULL;
}

static void var_set_take(Interp *it, const char *name, KValue value)
{
    KVar *v = var_lookup(it, name);
    if (v) {
        kvalue_free(&v->value);
        v->value = value;
        return;
    }
    if (it->count == it->cap) {
        it->cap = it->cap ? it->cap * 2 : 16;
        it->vars = (KVar *)kmk_realloc(it->vars,
                                       (size_t)it->cap * sizeof(KVar));
    }
    it->vars[it->count].name = kmk_strdup(name);
    it->vars[it->count].value = value;
    it->count++;
}

static void var_remove(Interp *it, const char *name)
{
    int i;
    for (i = 0; i < it->count; i++) {
        if (strcmp(it->vars[i].name, name) == 0) {
            free(it->vars[i].name);
            kvalue_free(&it->vars[i].value);
            memmove(&it->vars[i], &it->vars[i + 1],
                    (size_t)(it->count - i - 1) * sizeof(KVar));
            it->count--;
            return;
        }
    }
}

static void interp_error(Interp *it, int line, const char *fmt, ...)
{
    KParser *p = it->p;
    char msg[1536];
    va_list ap;
    if (p->err[0]) return;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (line > 0)
        snprintf(p->err, sizeof(p->err), "%s:%d: %s", p->path, line, msg);
    else
        snprintf(p->err, sizeof(p->err), "%s: %s", p->path, msg);
}

static int expand_text(Interp *it, const char *src, int line, char **out)
{
    StrBuf b;
    const char *s = src;
    sb_init(&b);
    while (*s) {
        if (*s == '{') {
            const char *close = strchr(s + 1, '}');
            char *name;
            KVar *v;
            if (!close) {
                interp_error(it, line, "unterminated '{' in '%s'", src);
                sb_free(&b);
                return 0;
            }
            name = kmk_strndup(s + 1, (size_t)(close - s - 1));
            if (strcmp(name, "AsFlat") == 0 && it->loop_values.count > 0) {
                char *flat = kmk_as_flat(
                    it->loop_values.items[it->loop_values.count - 1]);
                sb_puts(&b, flat);
                free(flat);
            } else {
                v = var_lookup(it, name);
                if (!v) {
                    interp_error(it, line, "undefined variable '{%s}'", name);
                    free(name);
                    sb_free(&b);
                    return 0;
                }
                kvalue_to_string(&v->value, &b);
            }
            free(name);
            s = close + 1;
        } else {
            sb_putc(&b, *s++);
        }
    }
    *out = sb_detach(&b);
    return 1;
}

static int list_add_word_or_glob(KValue *out, const char *word)
{
    if (strchr(word, '*') || strchr(word, '?')) {
        StrVec g;
        int i;
        sv_init(&g);
        kmk_glob(word, &g);
        for (i = 0; i < g.count; i++) sv_push_own(&out->items, g.items[i]);
        free(g.items);
        return 1;
    }
    sv_push(&out->items, word);
    return 1;
}

/*
 * Evaluate the body of List{...}.
 *
 * Whitespace separates items. Double quotes keep spaces inside one item.
 * An item that is exactly {Variable} splices in that variable's list.
 * Glob(pattern) and wildcard items are expanded in sorted order.
 */
static int eval_list_content(Interp *it, const char *content, int line,
                             KValue *out)
{
    size_t i = 0;
    size_t n = strlen(content);
    StrBuf tok;
    int in_tok = 0;
    int quoted_whole = 0;
    int quote = 0;
    int brace = 0, paren = 0;
    sb_init(&tok);
    while (i <= n) {
        int c = (i < n) ? (unsigned char)content[i] : ' ';
        if (quote) {
            if (c == quote) quote = 0;
            else sb_putc(&tok, (char)c);
            i++;
            continue;
        }
        if (in_tok && (c == '"' || c == '\'')) {
            if (tok.len == 0) quoted_whole = 1;
            quote = c;
            in_tok = 1;
            i++;
            continue;
        }
        if (in_tok) {
            if (c == '{') brace++;
            else if (c == '}' && brace > 0) brace--;
            else if (c == '(') paren++;
            else if (c == ')' && paren > 0) paren--;
        }
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || i == n) {
            if (!in_tok) {
                i++;
                continue;
            }
            if (brace > 0 || paren > 0) {
                sb_putc(&tok, (char)c);
                i++;
                continue;
            }
            {
                char *t = sb_detach(&tok);
                int ok = 1;
                /* Exact variable reference: preserve list item boundaries. */
                if (t[0] == '{' && t[strlen(t) - 1] == '}' &&
                    strchr(t + 1, '{') == NULL) {
                    char *inner = kmk_strndup(t + 1, strlen(t) - 2);
                    KVar *v = var_lookup(it, inner);
                    if (!v) {
                        interp_error(it, line, "undefined variable '%s'", t);
                        ok = 0;
                    } else if (v->value.is_list) {
                        int k;
                        for (k = 0; k < v->value.items.count; k++)
                            sv_push(&out->items, v->value.items.items[k]);
                    } else {
                        int k;
                        for (k = 0; k < v->value.items.count; k++) {
                            char *scalar = kmk_strdup(v->value.items.items[k]);
                            char *p = scalar;
                            while (*p) {
                                char *w;
                                while (*p && isspace((unsigned char)*p)) p++;
                                if (!*p) break;
                                w = p;
                                while (*p && !isspace((unsigned char)*p)) p++;
                                if (*p) *p++ = '\0';
                                list_add_word_or_glob(out, w);
                            }
                            free(scalar);
                        }
                    }
                    free(inner);
                } else if (strncmp(t, "Glob(", 5) == 0 &&
                           t[strlen(t) - 1] == ')') {
                    char *inner = kmk_strndup(t + 5, strlen(t) - 6);
                    char *expanded = NULL;
                    if (!expand_text(it, inner, line, &expanded)) {
                        ok = 0;
                    } else {
                        char *p = expanded;
                        while (*p) {
                            char *w;
                            while (*p && isspace((unsigned char)*p)) p++;
                            if (!*p) break;
                            w = p;
                            while (*p && !isspace((unsigned char)*p)) p++;
                            if (*p) *p++ = '\0';
                            {
                                StrVec g;
                                int k;
                                sv_init(&g);
                                kmk_glob(w, &g);
                                for (k = 0; k < g.count; k++)
                                    sv_push(&out->items, g.items[k]);
                                sv_free(&g);
                            }
                        }
                    }
                    free(inner);
                    free(expanded);
                } else {
                    char *expanded = NULL;
                    if (!expand_text(it, t, line, &expanded)) {
                        ok = 0;
                    } else if (quoted_whole) {
                        if (*expanded) list_add_word_or_glob(out, expanded);
                    } else {
                        char *p = expanded;
                        while (*p) {
                            char *w;
                            while (*p && isspace((unsigned char)*p)) p++;
                            if (!*p) break;
                            w = p;
                            while (*p && !isspace((unsigned char)*p)) p++;
                            if (*p) *p++ = '\0';
                            list_add_word_or_glob(out, w);
                        }
                    }
                    free(expanded);
                }
                free(t);
                sb_init(&tok);
                in_tok = quoted_whole = 0;
                brace = paren = 0;
                if (!ok) {
                    sb_free(&tok);
                    return 0;
                }
            }
            i++;
        } else {
            sb_putc(&tok, (char)c);
            in_tok = 1;
            i++;
        }
    }
    sb_free(&tok);
    return 1;
}

static int eval_stmt_list(Interp *it, StmtList *list);

static int ks_truthy(const char *s)
{
    while (*s && isspace((unsigned char)*s)) s++;
    if (!*s) return 0;
    if (strcmp(s, "0") == 0 || kmk_stricmp(s, "false") == 0 ||
        kmk_stricmp(s, "no") == 0 || kmk_stricmp(s, "off") == 0)
        return 0;
    return 1;
}

static int eval_condition(Interp *it, const char *raw, int line, int *result)
{
    char *cond = kmk_strdup(raw);
    char *trimmed = kmk_trim(cond);
    char *op = NULL;
    int brace = 0, paren = 0;
    char *p;
    char *expanded = NULL;
    /* Find == or != at top level. */
    for (p = trimmed; *p; p++) {
        if (*p == '{') brace++;
        else if (*p == '}' && brace > 0) brace--;
        else if (*p == '(') paren++;
        else if (*p == ')' && paren > 0) paren--;
        if (brace == 0 && paren == 0 &&
            ((p[0] == '=' && p[1] == '=') || (p[0] == '!' && p[1] == '='))) {
            op = p;
            break;
        }
    }
    if (op) {
        char *left = kmk_strndup(trimmed, (size_t)(op - trimmed));
        char *right = kmk_strdup(op + 2);
        char *l = kmk_trim(left);
        char *r = kmk_trim(right);
        char *el = NULL, *er = NULL;
        int ok = expand_text(it, l, line, &el) &&
                 expand_text(it, r, line, &er);
        if (ok) {
            int eq = strcmp(el, er) == 0;
            *result = (op[0] == '=') ? eq : !eq;
        }
        free(left);
        free(right);
        free(el);
        free(er);
        free(cond);
        return ok;
    }
    if (ks_starts_word(trimmed, "Exists") ||
        strncmp(trimmed, "Exists(", 7) == 0) {
        char *arg = trimmed + 6;
        size_t alen;
        char *a;
        char *ea = NULL;
        arg = kmk_trim(arg);
        if (*arg == '(') {
            alen = strlen(arg);
            if (alen < 2 || arg[alen - 1] != ')') {
                interp_error(it, line, "malformed Exists(...) condition");
                free(cond);
                return 0;
            }
            a = kmk_strndup(arg + 1, alen - 2);
        } else {
            a = kmk_strdup(arg);
        }
        if (!expand_text(it, a, line, &ea)) {
            free(a);
            free(cond);
            return 0;
        }
        *result = kmk_path_exists(kmk_trim(ea));
        free(a);
        free(ea);
        free(cond);
        return 1;
    }
    if (strncmp(trimmed, "Not ", 4) == 0 || trimmed[0] == '!') {
        const char *rest = (trimmed[0] == '!') ? trimmed + 1 : trimmed + 4;
        int inner = 0;
        if (!eval_condition(it, rest, line, &inner)) {
            free(cond);
            return 0;
        }
        *result = !inner;
        free(cond);
        return 1;
    }
    if (!expand_text(it, trimmed, line, &expanded)) {
        free(cond);
        return 0;
    }
    *result = ks_truthy(expanded);
    free(expanded);
    free(cond);
    return 1;
}

static int eval_assignment(Interp *it, Stmt *s)
{
    char *raw = kmk_strdup(s->text);
    char *t = kmk_trim(raw);
    size_t n = strlen(t);
    KValue value;
    if (strncmp(t, "List{", 5) == 0 && n > 0 && t[n - 1] == '}') {
        char *content = kmk_strndup(t + 5, n - 6);
        kvalue_init(&value, 1);
        if (!eval_list_content(it, content, s->line, &value)) {
            kvalue_free(&value);
            free(content);
            free(raw);
            return 0;
        }
        free(content);
    } else {
        char *exp = NULL;
        if (!expand_text(it, t, s->line, &exp)) {
            free(raw);
            return 0;
        }
        value = kvalue_scalar(exp);
        free(exp);
    }
    var_set_take(it, s->name, value);
    free(raw);
    return 1;
}

static int eval_for(Interp *it, Stmt *s)
{
    char *operand = kmk_strdup(kmk_trim(s->text));
    KValue list;
    KVar *old;
    KValue saved;
    int had_old = 0;
    int i;
    int ok = 1;
    size_t n = strlen(operand);
    memset(&saved, 0, sizeof(saved));
    kvalue_init(&list, 1);

    if (strncmp(operand, "List{", 5) == 0 && n > 0 &&
        operand[n - 1] == '}') {
        char *content = kmk_strndup(operand + 5, n - 6);
        ok = eval_list_content(it, content, s->line, &list);
        free(content);
    } else if (n >= 2 && operand[0] == '{' && operand[n - 1] == '}') {
        char *inner = kmk_strndup(operand + 1, n - 2);
        char *name = kmk_trim(inner);
        KVar *v = var_lookup(it, name);
        if (!v) {
            /* {VarName} is a variable reference. If it is not a simple
               PascalCase name, accept the example-style shorthand
               For Item In {a.c b.c} { ... } as an inline list. */
            if (ks_is_pascal(name)) {
                interp_error(it, s->line, "undefined variable '%s'", operand);
                ok = 0;
            } else {
                /* Reuse the already initialised empty list. */
                ok = eval_list_content(it, name, s->line, &list);
            }
        } else {
            kvalue_free(&list);
            list = kvalue_copy(&v->value);
        }
        free(inner);
    } else {
        KVar *v = var_lookup(it, operand);
        if (v) {
            kvalue_free(&list);
            list = kvalue_copy(&v->value);
        } else {
            char *exp = NULL;
            if (!expand_text(it, operand, s->line, &exp)) {
                ok = 0;
            } else {
                char *p = exp;
                while (*p) {
                    char *w;
                    while (*p && isspace((unsigned char)*p)) p++;
                    if (!*p) break;
                    w = p;
                    while (*p && !isspace((unsigned char)*p)) p++;
                    if (*p) *p++ = '\0';
                    sv_push(&list.items, w);
                }
                free(exp);
            }
        }
    }
    free(operand);
    if (!ok) {
        kvalue_free(&list);
        return 0;
    }

    old = var_lookup(it, s->name);
    if (old) {
        saved = kvalue_copy(&old->value);
        had_old = 1;
    }

    for (i = 0; i < list.items.count; i++) {
        const char *item = list.items.items[i];
        var_set_take(it, s->name, kvalue_scalar(item));
        sv_push(&it->loop_values, item);
        ok = eval_stmt_list(it, &s->then_list);
        sv_remove_at(&it->loop_values, it->loop_values.count - 1);
        if (!ok) break;
    }

    if (had_old) {
        var_set_take(it, s->name, saved);
    } else {
        var_remove(it, s->name);
        kvalue_free(&saved);
    }
    kvalue_free(&list);
    return ok;
}

static int eval_process_line(Interp *it, Stmt *s)
{
    char *expanded = NULL;
    char *arrow;
    char *left;
    char *right = NULL;
    StrVec lt, rt;
    int i, at = -1;
    char *rule = NULL;
    if (!expand_text(it, s->text, s->line, &expanded)) return 0;
    arrow = strstr(expanded, "<-");
    if (arrow) {
        left = kmk_strndup(expanded, (size_t)(arrow - expanded));
        right = kmk_strdup(arrow + 2);
    } else {
        left = kmk_strdup(expanded);
    }
    sv_init(&lt);
    sv_init(&rt);
    {
        char *p = left;
        while (*p) {
            char *w;
            while (*p && isspace((unsigned char)*p)) p++;
            if (!*p) break;
            w = p;
            while (*p && !isspace((unsigned char)*p)) p++;
            if (*p) *p++ = '\0';
            sv_push(&lt, w);
        }
        if (right) {
            p = right;
            while (*p) {
                char *w;
                while (*p && isspace((unsigned char)*p)) p++;
                if (!*p) break;
                w = p;
                while (*p && !isspace((unsigned char)*p)) p++;
                if (*p) *p++ = '\0';
                sv_push(&rt, w);
            }
        }
    }
    for (i = 0; i < lt.count; i++) {
        if (lt.items[i][0] == '@') {
            if (at >= 0) {
                interp_error(it, s->line,
                             "multiple @Rule annotations on one relation");
                goto fail;
            }
            at = i;
        }
    }
    if (at >= 0 && at != lt.count - 1) {
        interp_error(it, s->line,
                     "@Rule must follow the target name(s)");
        goto fail;
    }
    if (at == 0) {
        interp_error(it, s->line, "relation has no target before @Rule");
        goto fail;
    }
    if (lt.count == 0) {
        interp_error(it, s->line, "empty relation in Processing");
        goto fail;
    }
    if (at >= 0) {
        rule = lt.items[at] + 1;
        if (!*rule || build_find_rule(it->b, rule) < 0) {
            interp_error(it, s->line, "unknown Working rule '@%s'", rule);
            goto fail;
        }
    }
    {
        int target_count = (at >= 0) ? at : lt.count;
        for (i = 0; i < target_count; i++) {
        int target = build_get_node(it->b, lt.items[i]);
        int k;
        it->b->nodes[target].explicit_target = 1;
        if (rule) {
            if (it->b->nodes[target].rule_name &&
                strcmp(it->b->nodes[target].rule_name, rule) != 0) {
                interp_error(it, s->line,
                             "target '%s' already has a different rule '@%s'",
                             lt.items[i], it->b->nodes[target].rule_name);
                goto fail;
            }
            build_set_rule_name(it->b, target, rule);
        }
        for (k = 0; k < rt.count; k++)
            build_add_dep(it->b, target, rt.items[k]);
        }
    }
    sv_free(&lt);
    sv_free(&rt);
    free(left);
    free(right);
    free(expanded);
    return 1;
fail:
    sv_free(&lt);
    sv_free(&rt);
    free(left);
    free(right);
    free(expanded);
    return 0;
}

static int eval_stmt_list(Interp *it, StmtList *list)
{
    int i;
    for (i = 0; i < list->count; i++) {
        Stmt *s = list->items[i];
        switch (s->kind) {
        case ST_ASSIGN:
            if (!eval_assignment(it, s)) return 0;
            break;
        case ST_IF: {
            int truth = 0;
            if (!eval_condition(it, s->text, s->line, &truth)) return 0;
            if (!eval_stmt_list(it, truth ? &s->then_list : &s->else_list))
                return 0;
            break;
        }
        case ST_FOR:
            if (!eval_for(it, s)) return 0;
            break;
        case ST_PROCESS:
            if (!eval_process_line(it, s)) return 0;
            break;
        }
    }
    return 1;
}

/* Expand a Working command template for one concrete target. */
static int expand_working(Interp *it, Node *n, const char *tmpl,
                          int rule_index, int line, char **out)
{
    StrBuf b;
    const char *s = tmpl;
    const char *rule_name = (rule_index >= 0 && rule_index < it->b->rule_names.count)
                                ? it->b->rule_names.items[rule_index]
                                : "?";
    sb_init(&b);
    while (*s) {
        if (*s == '{') {
            const char *close = strchr(s + 1, '}');
            char *name;
            if (!close) {
                interp_error(it, line,
                             "Working rule '%s': unterminated '{'", rule_name);
                sb_free(&b);
                return 0;
            }
            name = kmk_strndup(s + 1, (size_t)(close - s - 1));
            if (strcmp(name, "Target") == 0) {
                sb_puts(&b, n->name);
            } else if (strcmp(name, "FirstDep") == 0) {
                if (n->deps.count > 0) sb_puts(&b, n->deps.items[0]);
            } else if (strcmp(name, "Deps") == 0) {
                char *j = sv_join(&n->deps, " ");
                sb_puts(&b, j);
                free(j);
            } else if (strcmp(name, "Stem") == 0) {
                char *st = kmk_strip_last_ext(n->name);
                sb_puts(&b, st);
                free(st);
            } else if (strcmp(name, "Dir") == 0) {
                char *d = kmk_dirname_dup(n->name);
                sb_puts(&b, d);
                free(d);
            } else if (strcmp(name, "AsFlat") == 0) {
                char *f = kmk_as_flat(n->name);
                sb_puts(&b, f);
                free(f);
            } else {
                KVar *v = var_lookup(it, name);
                if (!v) {
                    interp_error(it, line,
                                 "Working rule '%s': unknown placeholder '{%s}'",
                                 rule_name, name);
                    free(name);
                    sb_free(&b);
                    return 0;
                }
                kvalue_to_string(&v->value, &b);
            }
            free(name);
            s = close + 1;
        } else {
            sb_putc(&b, *s++);
        }
    }
    *out = sb_detach(&b);
    return 1;
}

static char **ks_load_lines(const char *text, int *out_count)
{
    int cap = 16, count = 0;
    char **lines = (char **)kmk_alloc((size_t)cap * sizeof(char *));
    const char *p = text;
    while (*p) {
        const char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        char *line;
        if (len > 0 && p[len - 1] == '\r') len--;
        line = kmk_strndup(p, len);
        if (count == 0 && (unsigned char)line[0] == 0xEF &&
            (unsigned char)line[1] == 0xBB && (unsigned char)line[2] == 0xBF)
            memmove(line, line + 3, strlen(line + 3) + 1);
        if (count == cap) {
            cap *= 2;
            lines = (char **)kmk_realloc(lines, (size_t)cap * sizeof(char *));
        }
        lines[count++] = line;
        if (!e) break;
        p = e + 1;
    }
    *out_count = count;
    return lines;
}

static void ks_free_lines(char **lines, int count)
{
    int i;
    for (i = 0; i < count; i++) free(lines[i]);
    free(lines);
}

static int ks_parse_program(KParser *p)
{
    int i = 0;
    StmtList collect, process;
    int have_collect = 0, have_processing = 0, have_working = 0;
    Interp it;
    int k;
    memset(&it, 0, sizeof(it));
    it.p = p;
    it.b = p->b;
    sv_init(&it.loop_values);
    stmt_list_init(&collect);
    stmt_list_init(&process);

    while (i < p->line_count) {
        char *line = kmk_trim(p->lines[i]);
        int line_no = i + 1;
        if (!*line || line[0] == '#') {
            i++;
            continue;
        }
        if (ks_starts_word(line, "Collecting") ||
            ks_starts_word(line, "Working") ||
            ks_starts_word(line, "Processing")) {
            int kind = (line[0] == 'C') ? 1 : (line[0] == 'W' ? 3 : 2);
            const char *word = (kind == 1) ? "Collecting"
                                          : (kind == 3 ? "Working" : "Processing");
            char *rest = kmk_trim(line + strlen(word));
            if (strcmp(rest, "{") != 0) {
                kp_error(p, line_no, "%s must be followed by '{' on the same line",
                         word);
                goto fail;
            }
            i++;
            if (kind == 3) {
                if (!kp_parse_working_block(p, &i)) goto fail;
                have_working = 1;
            } else {
                StmtList *dest = (kind == 1) ? &collect : &process;
                StmtList tmp;
                stmt_list_init(&tmp);
                if (!kp_parse_stmt_list(p, kind, &i, &tmp)) {
                    stmt_list_free(&tmp);
                    goto fail;
                }
                if (i >= p->line_count) {
                    kp_error(p, line_no, "missing '}' for %s block", word);
                    stmt_list_free(&tmp);
                    goto fail;
                }
                {
                    char *cl = kmk_trim(p->lines[i]);
                    if (cl[0] != '}' || *kmk_skip_ws(cl + 1) != '\0') {
                        kp_error(p, i + 1, "expected '}' after %s block", word);
                        stmt_list_free(&tmp);
                        goto fail;
                    }
                }
                i++;
                for (k = 0; k < tmp.count; k++) stmt_list_push(dest, tmp.items[k]);
                free(tmp.items);
                if (kind == 1) have_collect = 1;
                else have_processing = 1;
            }
            continue;
        }
        kp_error(p, line_no,
                 "top-level statement must be Collecting, Working or Processing");
        goto fail;
    }
    if (!have_collect) {
        kp_error(p, 0, "KMakeScript is missing the Collecting block");
        goto fail;
    }
    if (!have_processing) {
        kp_error(p, 0, "KMakeScript is missing the Processing block");
        goto fail;
    }
    (void)have_working;
    /* Evaluate in the documented order, independent of block order in file. */
    if (!eval_stmt_list(&it, &collect)) goto fail;
    if (!eval_stmt_list(&it, &process)) goto fail;

    /* Turn Working rule names into concrete commands. */
    for (k = 0; k < p->b->node_count; k++) {
        Node *n = &p->b->nodes[k];
        if (n->rule_name) {
            int ri = build_find_rule(p->b, n->rule_name);
            char *cmd = NULL;
            if (ri < 0) {
                kp_error(p, 0, "unknown Working rule '@%s'", n->rule_name);
                goto fail;
            }
            if (!expand_working(&it, n, p->b->rule_templates.items[ri], ri, 0,
                                &cmd))
                goto fail;
            if (!*kmk_trim(cmd)) {
                kp_error(p, 0, "rule '%s' produced an empty command for '%s'",
                         n->rule_name, n->name);
                free(cmd);
                goto fail;
            }
            n->command = cmd;
            n->has_recipe = 1;
        }
    }

    for (k = 0; k < it.count; k++) {
        free(it.vars[k].name);
        kvalue_free(&it.vars[k].value);
    }
    free(it.vars);
    sv_free(&it.loop_values);
    stmt_list_free(&collect);
    stmt_list_free(&process);
    return 1;

fail:
    for (k = 0; k < it.count; k++) {
        free(it.vars[k].name);
        kvalue_free(&it.vars[k].value);
    }
    free(it.vars);
    sv_free(&it.loop_values);
    stmt_list_free(&collect);
    stmt_list_free(&process);
    return 0;
}

/* ================================================================== */
/* Makefile-compatible front-end (implemented below)                   */
/* ================================================================== */

typedef struct MacroLocal {
    char *name;
    char *value;
    struct MacroLocal *prev;
} MacroLocal;

typedef struct MakeExpand {
    Build *b;
    Node *node;
    int recipe;
    int depth;
    MacroLocal *locals;
    const char *skip_target_name;
    char err[KMK_ERROR_MAX];
} MakeExpand;

static Macro *make_macro_find(Build *b, const char *name)
{
    int i;
    for (i = 0; i < b->macro_count; i++)
        if (strcmp(b->macros[i].name, name) == 0) return &b->macros[i];
    return NULL;
}

static void make_macro_set(Build *b, const char *name, const char *value,
                           int is_simple)
{
    Macro *m = make_macro_find(b, name);
    if (m) {
        if (m->is_cli) return;
        free(m->value);
        m->value = kmk_strdup(value ? value : "");
        m->is_simple = is_simple;
        return;
    }
    if (b->macro_count == b->macro_cap) {
        b->macro_cap = b->macro_cap ? b->macro_cap * 2 : 16;
        b->macros = (Macro *)kmk_realloc(
            b->macros, (size_t)b->macro_cap * sizeof(Macro));
    }
    b->macros[b->macro_count].name = kmk_strdup(name);
    b->macros[b->macro_count].value = kmk_strdup(value ? value : "");
    b->macros[b->macro_count].is_simple = is_simple;
    b->macros[b->macro_count].is_cli = 0;
    b->macro_count++;
}

static void me_error(MakeExpand *c, const char *fmt, ...)
{
    char msg[1536];
    va_list ap;
    if (c->err[0]) return;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    snprintf(c->err, sizeof(c->err), "%s", msg);
}

static int me_expand(MakeExpand *c, const char *src, StrBuf *out);

static void me_split_words(const char *s, StrVec *out)
{
    while (*s) {
        const char *w;
        while (*s && isspace((unsigned char)*s)) s++;
        if (!*s) break;
        w = s;
        while (*s && !isspace((unsigned char)*s)) s++;
        sv_push_own(out, kmk_strndup(w, (size_t)(s - w)));
    }
}

static int make_pattern_match(const char *pat, const char *word, char **stem)
{
    const char *pct = strchr(pat, '%');
    size_t plen, wlen, slen;
    if (stem) *stem = NULL;
    if (!pct) return strcmp(pat, word) == 0;
    plen = (size_t)(pct - pat);
    wlen = strlen(word);
    slen = strlen(pct + 1);
    if (wlen < plen + slen) return 0;
    if (strncmp(word, pat, plen) != 0) return 0;
    if (strcmp(word + wlen - slen, pct + 1) != 0) return 0;
    if (stem)
        *stem = kmk_strndup(word + plen, wlen - plen - slen);
    return 1;
}

static char *make_replace_percent(const char *repl, const char *stem)
{
    StrBuf b;
    const char *p;
    sb_init(&b);
    for (p = repl; *p; p++) {
        if (*p == '%' && stem) sb_puts(&b, stem);
        else sb_putc(&b, *p);
    }
    return sb_detach(&b);
}

static void me_patsubst_apply(const char *pat, const char *repl,
                              const char *text, StrBuf *out)
{
    StrVec words;
    int i;
    sv_init(&words);
    me_split_words(text, &words);
    for (i = 0; i < words.count; i++) {
        char *stem = NULL;
        int match = make_pattern_match(pat, words.items[i], &stem);
        if (i) sb_putc(out, ' ');
        if (match) {
            char *r = make_replace_percent(repl, stem);
            sb_puts(out, r);
            free(r);
        } else {
            sb_puts(out, words.items[i]);
        }
        free(stem);
    }
    sv_free(&words);
}

static void me_trim_collapse(const char *s, StrBuf *out)
{
    int pending_space = 0;
    while (*s && isspace((unsigned char)*s)) s++;
    while (*s) {
        if (isspace((unsigned char)*s)) {
            pending_space = 1;
        } else {
            if (pending_space && out->len > 0) sb_putc(out, ' ');
            sb_putc(out, *s);
            pending_space = 0;
        }
        s++;
    }
}

static int me_append_auto(MakeExpand *c, char code, char modifier, StrBuf *out)
{
    Node *n = c->node;
    StrBuf v;
    sb_init(&v);
    if (code == '@') {
        if (n) sb_puts(&v, n->name);
    } else if (code == '<') {
        if (n && n->deps.count > 0) sb_puts(&v, n->deps.items[0]);
    } else if (code == '^' || code == '+') {
        if (n) {
            char *j = sv_join(&n->deps, " ");
            sb_puts(&v, j);
            free(j);
        }
    } else if (code == '|') {
        if (n) {
            char *j = sv_join(&n->order_deps, " ");
            sb_puts(&v, j);
            free(j);
        }
    } else if (code == '?') {
        if (n) {
            int exists = 0;
            unsigned long long tm = kmk_file_mtime(n->name, &exists);
            int i;
            for (i = 0; i < n->deps.count; i++) {
                Node *dn = (n->deps.items[i] &&
                            build_find_node(c->b, n->deps.items[i]) >= 0)
                               ? &c->b->nodes[build_find_node(c->b, n->deps.items[i])]
                               : NULL;
                int dexists = 0;
                unsigned long long dtm = kmk_file_mtime(n->deps.items[i], &dexists);
                if (!exists || (dn && dn->was_updated) ||
                    (dexists && dtm > tm)) {
                    if (v.len) sb_putc(&v, ' ');
                    sb_puts(&v, n->deps.items[i]);
                }
            }
        }
    } else if (code == '*') {
        if (n) {
            if (n->stem) sb_puts(&v, n->stem);
            else {
                char *s = kmk_strip_last_ext(n->name);
                sb_puts(&v, s);
                free(s);
            }
        }
    }
    if (modifier) {
        StrVec words;
        int i;
        sv_init(&words);
        if (v.data) me_split_words(v.data, &words);
        sb_free(&v);
        for (i = 0; i < words.count; i++) {
            if (i) sb_putc(out, ' ');
            if (modifier == 'D') {
                char *d = kmk_dirname_dup(words.items[i]);
                sb_puts(out, d);
                free(d);
            } else {
                sb_puts(out, kmk_basename_ptr(words.items[i]));
            }
        }
        sv_free(&words);
        return 1;
    }
    if (v.data) sb_puts(out, v.data);
    sb_free(&v);
    return 1;
}

static TargetVar *target_var_lookup(Build *b, Node *n, const char *name, int depth)
{
    int i, j;
    TargetVar *pattern_hit = NULL;
    if (!n || depth > 64) return NULL;
    for (i = 0; i < b->target_var_count; i++) {
        TargetVar *tv = &b->target_vars[i];
        if (strcmp(tv->name, name) != 0) continue;
        if (strchr(tv->target, '%')) {
            if (make_pattern_match(tv->target, n->name, NULL)) pattern_hit = tv;
        } else if (strcmp(tv->target, n->name) == 0) {
            return tv;
        }
    }
    if (pattern_hit) return pattern_hit;
    /* A target-specific variable is inherited by prerequisites. */
    for (i = 0; i < b->node_count; i++) {
        Node *parent = &b->nodes[i];
        if (parent == n) continue;
        for (j = 0; j < parent->deps.count; j++) {
            if (strcmp(parent->deps.items[j], n->name) == 0) {
                TargetVar *tv = target_var_lookup(b, parent, name, depth + 1);
                if (tv) return tv;
            }
        }
    }
    return NULL;
}

static int me_append_variable(MakeExpand *c, const char *name, StrBuf *out)
{
    MacroLocal *l;
    Macro *m;
    for (l = c->locals; l; l = l->prev) {
        if (strcmp(l->name, name) == 0) {
            sb_puts(out, l->value);
            return 1;
        }
    }
    if (c->node && !(c->skip_target_name &&
                     strcmp(c->skip_target_name, name) == 0)) {
        TargetVar *tv = target_var_lookup(c->b, c->node, name, 0);
        if (tv) {
            int r;
            const char *old_skip = c->skip_target_name;
            if (tv->is_simple) {
                sb_puts(out, tv->value);
                return 1;
            }
            c->skip_target_name = name;
            r = me_expand(c, tv->value, out);
            c->skip_target_name = old_skip;
            return r;
        }
    }
    m = make_macro_find(c->b, name);
    if (!m) return 1;
    if (m->is_simple) {
        sb_puts(out, m->value);
        return 1;
    }
    return me_expand(c, m->value, out);
}

static int me_split_args(const char *s, StrVec *args)
{
    StrBuf cur;
    int paren = 0;
    int brace = 0;
    const char *p;
    sb_init(&cur);
    for (p = s;; p++) {
        int c = (unsigned char)*p;
        if (c == '(') paren++;
        else if (c == ')' && paren > 0) paren--;
        else if (c == '{') brace++;
        else if (c == '}' && brace > 0) brace--;
        if (c == ',' && paren == 0 && brace == 0) {
            sv_push_own(args, sb_detach(&cur));
            sb_init(&cur);
            continue;
        }
        if (c == '\0') break;
        sb_putc(&cur, (char)c);
    }
    sv_push_own(args, sb_detach(&cur));
    return 1;
}

static int me_expand_arg(MakeExpand *c, const char *raw, char **out)
{
    StrBuf b;
    sb_init(&b);
    if (!me_expand(c, raw, &b)) {
        sb_free(&b);
        return 0;
    }
    *out = sb_detach(&b);
    return 1;
}

static int me_is_function(const char *name)
{
    static const char *names[] = {
        "wildcard", "patsubst", "subst", "notdir", "dir", "basename",
        "suffix", "addprefix", "addsuffix", "filter", "filter-out",
        "foreach", "if", "or", "and", "strip", "sort", "words", "word",
        "firstword", "lastword", "shell", "info", "warning", "error",
        "call", "value", "origin", "flavor", "abspath", "realpath",
        "findstring", "join", "wordlist", "eval", NULL
    };
    int i;
    for (i = 0; names[i]; i++)
        if (strcmp(name, names[i]) == 0) return 1;
    return 0;
}

static int me_function(MakeExpand *c, const char *name, const char *rest,
                       StrBuf *out)
{
    StrVec args;
    int n;
    sv_init(&args);
    me_split_args(rest, &args);
    n = args.count;

    if (strcmp(name, "wildcard") == 0) {
        char *a = NULL;
        StrVec pats;
        int i;
        sv_init(&pats);
        if (!me_expand_arg(c, args.items[0], &a)) goto fail;
        me_split_words(a, &pats);
        for (i = 0; i < pats.count; i++) {
            StrVec g;
            int k;
            sv_init(&g);
            kmk_glob(pats.items[i], &g);
            for (k = 0; k < g.count; k++) {
                if (out->len) sb_putc(out, ' ');
                sb_puts(out, g.items[k]);
            }
            sv_free(&g);
        }
        sv_free(&pats);
        free(a);
    } else if (strcmp(name, "patsubst") == 0) {
        char *pat = NULL, *repl = NULL, *text = NULL;
        if (n < 3) {
            me_error(c, "patsubst expects 3 arguments");
            goto fail;
        }
        if (!me_expand_arg(c, args.items[0], &pat) ||
            !me_expand_arg(c, args.items[1], &repl) ||
            !me_expand_arg(c, args.items[2], &text))
            goto fail_patsub;
        me_patsubst_apply(kmk_trim(pat), kmk_trim(repl), text, out);
    fail_patsub:
        free(pat);
        free(repl);
        free(text);
        if (c->err[0]) goto fail;
    } else if (strcmp(name, "subst") == 0) {
        char *from = NULL, *to = NULL, *text = NULL;
        if (n < 3) {
            me_error(c, "subst expects 3 arguments");
            goto fail;
        }
        if (!me_expand_arg(c, args.items[0], &from) ||
            !me_expand_arg(c, args.items[1], &to) ||
            !me_expand_arg(c, args.items[2], &text))
            goto fail_subst;
        if (*from) {
            const char *p = text;
            size_t fl = strlen(from);
            while (*p) {
                const char *hit = strstr(p, from);
                if (!hit) {
                    sb_puts(out, p);
                    break;
                }
                sb_putn(out, p, (size_t)(hit - p));
                sb_puts(out, to);
                p = hit + fl;
            }
        } else {
            sb_puts(out, text);
        }
    fail_subst:
        free(from);
        free(to);
        free(text);
        if (c->err[0]) goto fail;
    } else if (strcmp(name, "notdir") == 0 || strcmp(name, "dir") == 0 ||
               strcmp(name, "basename") == 0 ||
               strcmp(name, "suffix") == 0) {
        char *text = NULL;
        StrVec words;
        int i;
        sv_init(&words);
        if (!me_expand_arg(c, args.items[0], &text)) goto fail;
        me_split_words(text, &words);
        for (i = 0; i < words.count; i++) {
            if (i) sb_putc(out, ' ');
            if (strcmp(name, "notdir") == 0) {
                sb_puts(out, kmk_basename_ptr(words.items[i]));
            } else if (strcmp(name, "dir") == 0) {
                char *d = kmk_dirname_dup(words.items[i]);
                if (strcmp(d, ".") == 0) {
                    sb_puts(out, "./");
                } else {
                    sb_puts(out, d);
                    sb_putc(out, '/');
                }
                free(d);
            } else if (strcmp(name, "basename") == 0) {
                char *b = kmk_strip_last_ext(words.items[i]);
                sb_puts(out, b);
                free(b);
            } else {
                const char *base = kmk_basename_ptr(words.items[i]);
                const char *dot = strrchr(base, '.');
                if (dot) sb_puts(out, dot);
            }
        }
        sv_free(&words);
        free(text);
    } else if (strcmp(name, "addprefix") == 0 ||
               strcmp(name, "addsuffix") == 0) {
        char *aff = NULL, *text = NULL;
        StrVec words;
        int i;
        sv_init(&words);
        if (n < 2) {
            me_error(c, "%s expects 2 arguments", name);
            goto fail;
        }
        if (!me_expand_arg(c, args.items[0], &aff) ||
            !me_expand_arg(c, args.items[1], &text))
            goto fail_aff;
        me_split_words(text, &words);
        for (i = 0; i < words.count; i++) {
            if (i) sb_putc(out, ' ');
            if (strcmp(name, "addprefix") == 0) {
                sb_puts(out, aff);
                sb_puts(out, words.items[i]);
            } else {
                sb_puts(out, words.items[i]);
                sb_puts(out, aff);
            }
        }
    fail_aff:
        sv_free(&words);
        free(aff);
        free(text);
        if (c->err[0]) goto fail;
    } else if (strcmp(name, "findstring") == 0) {
        char *needle = NULL, *text = NULL;
        if (n < 2) {
            me_error(c, "findstring expects 2 arguments");
            goto fail;
        }
        if (!me_expand_arg(c, args.items[0], &needle) ||
            !me_expand_arg(c, args.items[1], &text)) {
            free(needle);
            free(text);
            goto fail;
        }
        if (strstr(text, needle)) sb_puts(out, needle);
        free(needle);
        free(text);
    } else if (strcmp(name, "join") == 0) {
        char *a = NULL, *b = NULL;
        StrVec wa, wb;
        int i, max;
        sv_init(&wa);
        sv_init(&wb);
        if (n < 2) {
            me_error(c, "join expects 2 arguments");
            goto fail;
        }
        if (!me_expand_arg(c, args.items[0], &a) ||
            !me_expand_arg(c, args.items[1], &b)) {
            free(a);
            free(b);
            sv_free(&wa);
            sv_free(&wb);
            goto fail;
        }
        me_split_words(a, &wa);
        me_split_words(b, &wb);
        max = wa.count > wb.count ? wa.count : wb.count;
        for (i = 0; i < max; i++) {
            if (i) sb_putc(out, ' ');
            if (i < wa.count) sb_puts(out, wa.items[i]);
            if (i < wb.count) sb_puts(out, wb.items[i]);
        }
        sv_free(&wa);
        sv_free(&wb);
        free(a);
        free(b);
    } else if (strcmp(name, "wordlist") == 0) {
        char *s = NULL, *e = NULL, *text = NULL;
        StrVec words;
        int start, end, i;
        sv_init(&words);
        if (n < 3) {
            me_error(c, "wordlist expects 3 arguments");
            goto fail;
        }
        if (!me_expand_arg(c, args.items[0], &s) ||
            !me_expand_arg(c, args.items[1], &e) ||
            !me_expand_arg(c, args.items[2], &text)) {
            free(s);
            free(e);
            free(text);
            sv_free(&words);
            goto fail;
        }
        start = atoi(kmk_trim(s));
        end = atoi(kmk_trim(e));
        me_split_words(text, &words);
        if (start < 1) start = 1;
        if (end > words.count) end = words.count;
        for (i = start; i <= end; i++) {
            if (i > start) sb_putc(out, ' ');
            sb_puts(out, words.items[i - 1]);
        }
        sv_free(&words);
        free(s);
        free(e);
        free(text);
    } else if (strcmp(name, "strip") == 0) {
        char *text = NULL;
        if (!me_expand_arg(c, args.items[0], &text)) goto fail;
        me_trim_collapse(text, out);
        free(text);
    } else if (strcmp(name, "sort") == 0) {
        char *text = NULL;
        StrVec words;
        int i;
        sv_init(&words);
        if (!me_expand_arg(c, args.items[0], &text)) goto fail;
        me_split_words(text, &words);
        if (words.count > 1)
            qsort(words.items, (size_t)words.count, sizeof(char *), cmp_str_ptr);
        {
            int first = 1;
            for (i = 0; i < words.count; i++) {
                if (i > 0 && strcmp(words.items[i], words.items[i - 1]) == 0)
                    continue;
                if (!first) sb_putc(out, ' ');
                first = 0;
                sb_puts(out, words.items[i]);
            }
        }
        sv_free(&words);
        free(text);
    } else if (strcmp(name, "filter") == 0 ||
               strcmp(name, "filter-out") == 0) {
        char *pats = NULL, *text = NULL;
        StrVec patterns, words;
        int i, k;
        sv_init(&patterns);
        sv_init(&words);
        if (n < 2) {
            me_error(c, "%s expects 2 arguments", name);
            goto fail;
        }
        if (!me_expand_arg(c, args.items[0], &pats) ||
            !me_expand_arg(c, args.items[1], &text))
            goto fail_filt;
        me_split_words(pats, &patterns);
        me_split_words(text, &words);
        for (i = 0; i < words.count; i++) {
            int matched = 0;
            for (k = 0; k < patterns.count; k++) {
                if (make_pattern_match(patterns.items[k], words.items[i], NULL)) {
                    matched = 1;
                    break;
                }
            }
            if (strcmp(name, "filter-out") == 0) matched = !matched;
            if (matched) {
                if (out->len) sb_putc(out, ' ');
                sb_puts(out, words.items[i]);
            }
        }
    fail_filt:
        sv_free(&patterns);
        sv_free(&words);
        free(pats);
        free(text);
        if (c->err[0]) goto fail;
    } else if (strcmp(name, "words") == 0 ||
               strcmp(name, "firstword") == 0 ||
               strcmp(name, "lastword") == 0 ||
               strcmp(name, "word") == 0) {
        char *text = NULL;
        int want = 1;
        int is_word = strcmp(name, "word") == 0;
        const char *textarg = args.items[is_word ? 1 : 0];
        if (is_word) {
            char *nstr = NULL;
            if (n < 2) {
                me_error(c, "word expects 2 arguments");
                goto fail;
            }
            if (!me_expand_arg(c, args.items[0], &nstr)) goto fail;
            want = atoi(kmk_trim(nstr));
            free(nstr);
        }
        if (!me_expand_arg(c, textarg, &text)) goto fail;
        {
            StrVec words;
            sv_init(&words);
            me_split_words(text, &words);
            if (strcmp(name, "words") == 0)
                sb_printf(out, "%d", words.count);
            else if (strcmp(name, "firstword") == 0) {
                if (words.count > 0) sb_puts(out, words.items[0]);
            } else if (strcmp(name, "lastword") == 0) {
                if (words.count > 0) sb_puts(out, words.items[words.count - 1]);
            } else if (want >= 1 && want <= words.count) {
                sb_puts(out, words.items[want - 1]);
            }
            sv_free(&words);
        }
        free(text);
    } else if (strcmp(name, "foreach") == 0) {
        char *var = NULL, *list = NULL;
        StrVec words;
        MacroLocal local;
        int i, first = 1;
        if (n < 3) {
            me_error(c, "foreach expects 3 arguments");
            goto fail;
        }
        sv_init(&words);
        if (!me_expand_arg(c, args.items[0], &var) ||
            !me_expand_arg(c, args.items[1], &list)) {
            sv_free(&words);
            free(var);
            free(list);
            goto fail;
        }
        me_split_words(list, &words);
        local.name = kmk_trim(var);
        local.prev = c->locals;
        for (i = 0; i < words.count; i++) {
            local.value = words.items[i];
            c->locals = &local;
            if (!first) sb_putc(out, ' ');
            first = 0;
            if (!me_expand(c, args.items[2], out)) {
                c->locals = local.prev;
                break;
            }
            c->locals = local.prev;
        }
        c->locals = local.prev;
        sv_free(&words);
        free(var);
        free(list);
        if (c->err[0]) goto fail;
    } else if (strcmp(name, "if") == 0) {
        char *cond = NULL;
        if (n < 2) {
            me_error(c, "if expects at least 2 arguments");
            goto fail;
        }
        if (!me_expand_arg(c, args.items[0], &cond)) goto fail;
        {
            int truth = *kmk_trim(cond) != '\0';
            free(cond);
            if (truth) {
                if (!me_expand(c, args.items[1], out)) goto fail;
            } else if (n >= 3) {
                if (!me_expand(c, args.items[2], out)) goto fail;
            }
        }
    } else if (strcmp(name, "or") == 0 || strcmp(name, "and") == 0) {
        int i, is_or = strcmp(name, "or") == 0;
        char *last_and = NULL;
        for (i = 0; i < n; i++) {
            StrBuf tmp;
            int nonempty;
            sb_init(&tmp);
            if (!me_expand(c, args.items[i], &tmp)) {
                free(last_and);
                sb_free(&tmp);
                goto fail;
            }
            nonempty = *kmk_trim(tmp.data ? tmp.data : "") != '\0';
            if (is_or) {
                if (nonempty) {
                    sb_puts(out, tmp.data ? tmp.data : "");
                    sb_free(&tmp);
                    break;
                }
                sb_free(&tmp);
                continue;
            }
            if (!nonempty) {
                free(last_and);
                last_and = NULL;
                sb_free(&tmp);
                break;
            }
            free(last_and);
            last_and = tmp.data ? kmk_strdup(tmp.data) : kmk_strdup("");
            sb_free(&tmp);
        }
        if (!is_or && last_and) {
            sb_puts(out, last_and);
            free(last_and);
        } else {
            free(last_and);
        }
    } else if (strcmp(name, "shell") == 0) {
        char *cmd = NULL;
        FILE *pipe;
        if (!me_expand_arg(c, args.items[0], &cmd)) goto fail;
        pipe = kmk_os_popen(cmd, "r");
        if (!pipe) {
            free(cmd);
            me_error(c, "shell function could not start a command");
            goto fail;
        }
        {
            char buf[4096];
            size_t got;
            size_t total = 0;
            while ((got = fread(buf, 1, sizeof(buf), pipe)) > 0) {
                size_t i;
                if (total > 1024 * 1024) continue;
                for (i = 0; i < got; i++) {
                    char ch = buf[i];
                    if (ch == '\r') continue;
                    if (ch == '\n') ch = ' ';
                    sb_putc(out, ch);
                }
                total += got;
            }
            while (out->len > 0 && out->data[out->len - 1] == ' ') out->data[--out->len] = '\0';
        }
        kmk_os_pclose(pipe);
        free(cmd);
    } else if (strcmp(name, "info") == 0 ||
               strcmp(name, "warning") == 0 ||
               strcmp(name, "error") == 0) {
        char *text = NULL;
        if (!me_expand_arg(c, args.items[0], &text)) goto fail;
        if (strcmp(name, "info") != 0) {
            FILE *f = (strcmp(name, "error") == 0) ? stderr : stderr;
            fprintf(f, "kmk: %s%s\n", strcmp(name, "error") == 0 ? "error: " : "warning: ",
                    text);
        } else {
            printf("%s\n", text);
        }
        if (strcmp(name, "error") == 0) me_error(c, "%s", text);
        free(text);
        if (c->err[0]) goto fail;
    } else if (strcmp(name, "eval") == 0) {
        char *text = NULL;
        char errbuf[KMK_ERROR_MAX];
        if (!me_expand_arg(c, args.items[0], &text)) goto fail;
        errbuf[0] = '\0';
        if (!kmk_make_eval_text(c->b, text, errbuf, sizeof(errbuf))) {
            me_error(c, "eval: %s", errbuf[0] ? errbuf : "parse error");
            free(text);
            goto fail;
        }
        free(text);
    } else if (strcmp(name, "call") == 0) {
        char *fname = NULL;
        Macro *m;
        MacroLocal locals[32];
        char names[32][8];
        int i, depth_ok = 1;
        if (n < 1) {
            me_error(c, "call expects a function name");
            goto fail;
        }
        if (!me_expand_arg(c, args.items[0], &fname)) goto fail;
        m = make_macro_find(c->b, kmk_trim(fname));
        if (!m) {
            free(fname);
            goto call_done;
        }
        memset(locals, 0, sizeof(locals));
        snprintf(names[0], sizeof(names[0]), "0");
        locals[0].name = names[0];
        locals[0].value = kmk_trim(fname);
        locals[0].prev = c->locals;
        c->locals = &locals[0];
        for (i = 1; i < n && i < 32; i++) {
            char *av = NULL;
            if (!me_expand_arg(c, args.items[i], &av)) {
                depth_ok = 0;
                break;
            }
            snprintf(names[i], sizeof(names[i]), "%d", i);
            locals[i].name = names[i];
            locals[i].value = av;
            locals[i].prev = c->locals;
            c->locals = &locals[i];
        }
        if (depth_ok) {
            if (m->is_simple) sb_puts(out, m->value);
            else {
                StrBuf tmp;
                sb_init(&tmp);
                if (me_expand(c, m->value, &tmp)) sb_puts(out, tmp.data ? tmp.data : "");
                sb_free(&tmp);
            }
        }
        for (i = 1; i < n && i < 32; i++) free(locals[i].value);
        c->locals = locals[0].prev;
        free(fname);
        if (!depth_ok) goto fail;
        goto call_done;
    } else if (strcmp(name, "value") == 0) {
        char *vname = NULL;
        Macro *m;
        if (!me_expand_arg(c, args.items[0], &vname)) goto fail;
        m = make_macro_find(c->b, kmk_trim(vname));
        if (m) sb_puts(out, m->value);
        free(vname);
    } else if (strcmp(name, "origin") == 0) {
        char *vname = NULL;
        MacroLocal *l;
        Macro *m;
        if (!me_expand_arg(c, args.items[0], &vname)) goto fail;
        for (l = c->locals; l; l = l->prev)
            if (strcmp(l->name, kmk_trim(vname)) == 0) break;
        m = make_macro_find(c->b, kmk_trim(vname));
        if (l) sb_puts(out, "automatic");
        else if (m) sb_puts(out, "file");
        else sb_puts(out, "undefined");
        free(vname);
    } else if (strcmp(name, "flavor") == 0) {
        char *vname = NULL;
        MacroLocal *l;
        Macro *m;
        if (!me_expand_arg(c, args.items[0], &vname)) goto fail;
        for (l = c->locals; l; l = l->prev)
            if (strcmp(l->name, kmk_trim(vname)) == 0) break;
        m = make_macro_find(c->b, kmk_trim(vname));
        if (l) sb_puts(out, "simple");
        else if (m) sb_puts(out, m->is_simple ? "simple" : "recursive");
        else sb_puts(out, "undefined");
        free(vname);
    } else if (strcmp(name, "abspath") == 0 ||
               strcmp(name, "realpath") == 0) {
        char *text = NULL;
        StrVec words;
        int i;
        sv_init(&words);
        if (!me_expand_arg(c, args.items[0], &text)) goto fail;
        me_split_words(text, &words);
        for (i = 0; i < words.count; i++) {
            char full[KMK_PATH_MAX];
            if (i) sb_putc(out, ' ');
            if (kmk_os_full_path(words.items[i], full, sizeof(full))) sb_puts(out, full);
            else sb_puts(out, words.items[i]);
        }
        sv_free(&words);
        free(text);
    }

    sv_free(&args);
    return c->err[0] ? 0 : 1;
call_done:
    sv_free(&args);
    return 1;

fail:
    sv_free(&args);
    return 0;
}

static int me_expand(MakeExpand *c, const char *src, StrBuf *out)
{
    const char *s = src;
    if (++c->depth > 200) {
        c->depth--;
        me_error(c, "Make variable expansion is recursive or too deep");
        return 0;
    }
    while (*s) {
        if (*s != '$') {
            sb_putc(out, *s++);
            continue;
        }
        if (!s[1]) {
            sb_putc(out, '$');
            break;
        }
        if (s[1] == '$') {
            sb_putc(out, '$');
            s += 2;
            continue;
        }
        if (s[1] == '(' || s[1] == '{') {
            char open = s[1];
            char close = open == '(' ? ')' : '}';
            int depth = 1;
            const char *q = s + 2;
            char *inner;
            while (*q) {
                if (*q == open) depth++;
                else if (*q == close) {
                    depth--;
                    if (!depth) break;
                }
                q++;
            }
            if (!*q) {
                me_error(c, "unterminated variable reference in '%s'", src);
                c->depth--;
                return 0;
            }
            inner = kmk_strndup(s + 2, (size_t)(q - s - 2));
            if (strlen(inner) == 2 &&
                strchr("@<^*+?%|", inner[0]) != NULL &&
                (inner[1] == 'D' || inner[1] == 'F')) {
                me_append_auto(c, inner[0], inner[1], out);
            } else if (strlen(inner) == 1 &&
                       strchr("@<^*+?%|", inner[0]) != NULL) {
                me_append_auto(c, inner[0], 0, out);
            } else {
                /* Function name: leading word followed by whitespace. */
                {
                    const char *p2 = inner;
                    int isfn = 0;
                    char *fn = NULL;
                    while (isalnum((unsigned char)*p2) || *p2 == '-' || *p2 == '_') p2++;
                    if (p2 > inner && (*p2 == ' ' || *p2 == '\t')) {
                        fn = kmk_strndup(inner, (size_t)(p2 - inner));
                        isfn = me_is_function(fn);
                    }
                    if (isfn) {
                        int r = me_function(c, fn, p2 + 1, out);
                        free(fn);
                        free(inner);
                        if (!r) {
                            c->depth--;
                            return 0;
                        }
                        s = q + 1;
                        continue;
                    }
                    free(fn);
                }
                {
                    /* Substitution reference $(VAR:a=b). */
                    int col = -1, i;
                    int nest = 0;
                    for (i = 0; inner[i]; i++) {
                        if (inner[i] == '$' && (inner[i + 1] == '(' || inner[i + 1] == '{')) {
                            nest++;
                            i++;
                            continue;
                        }
                        if (nest > 0) {
                            if (inner[i] == ')' || inner[i] == '}') nest--;
                            continue;
                        }
                        if (inner[i] == ':') {
                            col = i;
                            break;
                        }
                    }
                    if (col > 0) {
                        char *eq = strchr(inner + col + 1, '=');
                        if (eq) {
                            char *vname = kmk_strndup(inner, (size_t)col);
                            char *pat = kmk_strndup(inner + col + 1,
                                                    (size_t)(eq - inner - col - 1));
                            char *repl = kmk_strdup(eq + 1);
                            StrBuf val;
                            StrBuf pbuf, rbuf;
                            char *vn = kmk_trim(vname);
                            sb_init(&val);
                            sb_init(&pbuf);
                            sb_init(&rbuf);
                            if (!me_expand(c, vn, &pbuf)) {
                                /* vn is a name, normally literal. */
                                sb_free(&pbuf);
                                sb_puts(&pbuf, vn);
                            }
                            if (!me_expand(c, pat, &rbuf)) {
                                sb_free(&rbuf);
                                sb_puts(&rbuf, pat);
                            }
                            me_append_variable(c, kmk_trim(pbuf.data ? pbuf.data : ""), &val);
                            pbuf.len = 0;
                            if (pbuf.data) pbuf.data[0] = '\0';
                            if (!me_expand(c, repl, &pbuf)) {
                                sb_free(&pbuf);
                                sb_puts(&pbuf, repl);
                            }
                            {
                                const char *pp = rbuf.data ? rbuf.data : "";
                                const char *rr = pbuf.data ? pbuf.data : "";
                                char *ppat, *rrep;
                                if (strchr(pp, '%')) {
                                    ppat = kmk_strdup(pp);
                                    rrep = kmk_strdup(rr);
                                } else {
                                    StrBuf tb;
                                    sb_init(&tb);
                                    sb_putc(&tb, '%');
                                    sb_puts(&tb, pp);
                                    ppat = sb_detach(&tb);
                                    sb_init(&tb);
                                    sb_putc(&tb, '%');
                                    sb_puts(&tb, rr);
                                    rrep = sb_detach(&tb);
                                }
                                me_patsubst_apply(ppat, rrep,
                                                  val.data ? val.data : "", out);
                                free(ppat);
                                free(rrep);
                            }
                            sb_free(&val);
                            sb_free(&pbuf);
                            sb_free(&rbuf);
                            free(vname);
                            free(pat);
                            free(repl);
                            free(inner);
                            s = q + 1;
                            continue;
                        }
                    }
                }
                {
                    char *name = NULL;
                    if (strchr(inner, '$')) {
                        StrBuf nb;
                        sb_init(&nb);
                        if (!me_expand(c, inner, &nb)) {
                            sb_free(&nb);
                            free(inner);
                            c->depth--;
                            return 0;
                        }
                        name = kmk_strdup(kmk_trim(nb.data ? nb.data : ""));
                        sb_free(&nb);
                    } else {
                        name = kmk_strdup(inner);
                    }
                    if (!me_append_variable(c, name, out)) {
                        free(name);
                        free(inner);
                        c->depth--;
                        return 0;
                    }
                    free(name);
                }
            }
            free(inner);
            s = q + 1;
        } else {
            char code = s[1];
            if (strchr("@<^*+?%|", code) != NULL)
                me_append_auto(c, code, 0, out);
            else {
                char nm[2];
                nm[0] = code;
                nm[1] = '\0';
                if (!me_append_variable(c, nm, out)) {
                    c->depth--;
                    return 0;
                }
            }
            s += 2;
        }
    }
    c->depth--;
    return c->err[0] ? 0 : 1;
}

char *kmk_make_expand_recipe(Build *b, Node *n)
{
    MakeExpand c;
    StrBuf out;
    memset(&c, 0, sizeof(c));
    c.b = b;
    c.node = n;
    c.recipe = 1;
    sb_init(&out);
    if (!me_expand(&c, n->command ? n->command : "", &out)) {
        build_set_error(b, "while expanding recipe for '%s': %s", n->name,
                        c.err[0] ? c.err : "unknown error");
        sb_free(&out);
        return NULL;
    }
    {
        /* GNU Make recipe-line prefixes: '@' (quiet), '-' (ignore errors),
           '+' (always run). kmk always shows commands, so @ and + are simply
           removed; '-' is recorded on the node and checked on failure. */
        char *expanded = sb_detach(&out);
        StrBuf clean;
        const char *p = expanded;
        sb_init(&clean);
        while (p && *p) {
            const char *nl = strchr(p, '\n');
            const char *end = nl ? nl : p + strlen(p);
            const char *q = p;
            const char *start;
            int had_modifier = 0;
            int ignore_line = 0;
            while (q < end && (*q == ' ' || *q == '\t')) q++;
            start = q;
            while (q < end && (*q == '@' || *q == '-' || *q == '+')) {
                if (*q == '-') ignore_line = 1;
                had_modifier = 1;
                q++;
            }
            start = had_modifier ? q : p;
            {
                const char *t = start;
                while (t < end && (*t == ' ' || *t == '\t')) t++;
                if (t < end) {
                    /* \x01 is an internal "ignore this line's exit status"
                       marker. TUI/plain display code skips control bytes and
                       compile.c strips it before spawning the shell. */
                    if (ignore_line) sb_putc(&clean, '\x01');
                    sb_putn(&clean, start, (size_t)(end - start));
                    sb_putc(&clean, '\n');
                }
            }
            if (!nl) break;
            p = nl + 1;
        }
        free(expanded);
        return sb_detach(&clean);
    }
}

char *kmk_make_expand_variable(Build *b, const char *name)
{
    Macro *m = make_macro_find(b, name);
    if (!m) return NULL;
    if (m->is_simple) return kmk_strdup(m->value);
    {
        MakeExpand c;
        StrBuf out;
        memset(&c, 0, sizeof(c));
        c.b = b;
        sb_init(&out);
        if (!me_expand(&c, m->value, &out)) {
            sb_free(&out);
            return NULL;
        }
        return sb_detach(&out);
    }
}

static void make_macro_set_cli(Build *b, const char *name, const char *value,
                               int is_simple)
{
    Macro *m = make_macro_find(b, name);
    if (!m) {
        make_macro_set(b, name, value, is_simple);
        m = make_macro_find(b, name);
    } else {
        free(m->value);
        m->value = kmk_strdup(value ? value : "");
        m->is_simple = is_simple;
    }
    if (m) m->is_cli = 1;
}

int kmk_make_apply_cli(Build *b, const char *assignment, char *err, size_t errcap)
{
    const char *eq = strchr(assignment, '=');
    char *name_raw, *name, *rhs, *value = NULL;
    int simple = 0, append = 0;
    size_t nlen;
    if (!eq || eq == assignment) {
        if (err && errcap) snprintf(err, errcap, "invalid variable override '%s'", assignment);
        return 0;
    }
    nlen = (size_t)(eq - assignment);
    if (nlen > 0 && eq[-1] == ':') { simple = 1; nlen--; }
    else if (nlen > 0 && eq[-1] == '+') { append = 1; nlen--; }
    name_raw = kmk_strndup(assignment, nlen);
    name = kmk_trim(name_raw);
    rhs = (char *)(eq + 1);
    if (simple) {
        MakeExpand c;
        StrBuf out;
        memset(&c, 0, sizeof(c));
        c.b = b;
        sb_init(&out);
        if (!me_expand(&c, rhs, &out)) {
            if (err && errcap) snprintf(err, errcap, "%s", c.err[0] ? c.err : "override expansion failed");
            sb_free(&out); free(name_raw);
            return 0;
        }
        value = sb_detach(&out);
    } else if (append) {
        Macro *old = make_macro_find(b, name);
        const char *base = old ? old->value : "";
        value = (char *)kmk_alloc(strlen(base) + strlen(rhs) + 2);
        sprintf(value, "%s%s%s", base, (*base && *rhs) ? " " : "", rhs);
    } else {
        value = kmk_strdup(rhs);
    }
    make_macro_set_cli(b, name, value, simple);
    free(value);
    free(name_raw);
    return 1;
}

void kmk_make_init_builtins(Build *b, const char *self_exe)
{
    char quoted[KMK_PATH_MAX + 8];
    const char *level = getenv("MAKELEVEL");
    if (self_exe && *self_exe)
        snprintf(quoted, sizeof(quoted), "\"%s\"", self_exe);
    else
        snprintf(quoted, sizeof(quoted), "kmk");
    make_macro_set(b, "MAKE", quoted, 1);
    make_macro_set(b, "MAKELEVEL", (level && *level) ? level : "0", 1);
}

/* ------------------------------------------------------------------ */
/* Makefile reader                                                     */
/* ------------------------------------------------------------------ */

typedef struct MakeParser {
    Build *b;
    const char *path;
    char **lines;
    int count;
    char err[KMK_ERROR_MAX];

    int *pending_nodes;
    int pending_count;
    int pending_cap;
    int pending_pattern; /* pattern rule index, or -1 */
    StrBuf recipe;
} MakeParser;

static void mp_error(MakeParser *p, int line, const char *fmt, ...)
{
    char msg[1536];
    va_list ap;
    if (p->err[0]) return;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (line > 0)
        snprintf(p->err, sizeof(p->err), "%s:%d: %s", p->path, line, msg);
    else
        snprintf(p->err, sizeof(p->err), "%s: %s", p->path, msg);
}

static void mp_clear_pending(MakeParser *p)
{
    p->pending_count = 0;
    p->pending_pattern = -1;
    p->recipe.len = 0;
    if (p->recipe.data) p->recipe.data[0] = '\0';
}

static void mp_flush_recipe(MakeParser *p)
{
    if (p->recipe.len > 0) {
        if (p->pending_pattern >= 0) {
            PatternRule *r = &p->b->patterns[p->pending_pattern];
            free(r->recipe);
            r->recipe = kmk_strdup(p->recipe.data);
        } else if (p->pending_count > 0) {
            int i;
            for (i = 0; i < p->pending_count; i++) {
                Node *n = &p->b->nodes[p->pending_nodes[i]];
                free(n->command);
                n->command = kmk_strdup(p->recipe.data);
                n->has_recipe = 1;
            }
        }
    }
    mp_clear_pending(p);
}

static int mp_add_pending_node(MakeParser *p, int idx)
{
    int i;
    for (i = 0; i < p->pending_count; i++)
        if (p->pending_nodes[i] == idx) return 1;
    if (p->pending_count == p->pending_cap) {
        p->pending_cap = p->pending_cap ? p->pending_cap * 2 : 4;
        p->pending_nodes = (int *)kmk_realloc(
            p->pending_nodes, (size_t)p->pending_cap * sizeof(int));
    }
    p->pending_nodes[p->pending_count++] = idx;
    return 1;
}

static int mp_ends_backslash(const char *s)
{
    size_t n = strlen(s);
    size_t k = 0;
    while (n > 0 && s[n - 1] == '\\') {
        k++;
        n--;
    }
    return (k % 2) == 1;
}

static void mp_strip_comment(char *line)
{
    int i;
    for (i = 0; line[i]; i++) {
        if (line[i] == '#' && (i == 0 || line[i - 1] != '\\')) {
            line[i] = '\0';
            return;
        }
    }
}

/*
 * Find an assignment operator at top level, stopping at a rule colon.
 * kind: '=' recursive, ':' simple, '+' append, '?' conditional, '!' shell.
 */
static int mp_detect_assignment(const char *line, int *pos, int *len, char *kind)
{
    int i;
    int nest = 0;
    for (i = 0; line[i]; i++) {
        if (line[i] == '$' && (line[i + 1] == '(' || line[i + 1] == '{')) {
            nest++;
            i++;
            continue;
        }
        if (nest > 0) {
            if (line[i] == ')' || line[i] == '}') nest--;
            continue;
        }
        if (line[i] == ':' && line[i + 1] == ':' && line[i + 2] == '=') {
            *pos = i;
            *len = 3;
            *kind = ':';
            return 1;
        }
        if (line[i] == ':' && line[i + 1] == '=') {
            *pos = i;
            *len = 2;
            *kind = ':';
            return 1;
        }
        if (line[i] == ':' && line[i + 1] == ':' && line[i + 2] != '=') {
            return 0; /* double-colon rule: treated like a normal rule */
        }
        if (line[i] == ':') return 0; /* this is a rule */
        if ((line[i] == '+' || line[i] == '?' || line[i] == '!') &&
            line[i + 1] == '=') {
            *pos = i;
            *len = 2;
            *kind = line[i];
            return 1;
        }
        if (line[i] == '=') {
            *pos = i;
            *len = 1;
            *kind = '=';
            return 1;
        }
    }
    return 0;
}

static int mp_find_rule_colon(const char *line)
{
    int i;
    int nest = 0;
    for (i = 0; line[i]; i++) {
        if (line[i] == '$' && (line[i + 1] == '(' || line[i + 1] == '{')) {
            nest++;
            i++;
            continue;
        }
        if (nest > 0) {
            if (line[i] == ')' || line[i] == '}') nest--;
            continue;
        }
        if (line[i] == ':') return i;
    }
    return -1;
}

static int mp_find_top_semicolon(const char *line)
{
    int i;
    int nest = 0;
    for (i = 0; line[i]; i++) {
        if (line[i] == '$' && (line[i + 1] == '(' || line[i + 1] == '{')) {
            nest++;
            i++;
            continue;
        }
        if (nest > 0) {
            if (line[i] == ')' || line[i] == '}') nest--;
            continue;
        }
        if (line[i] == ';') return i;
    }
    return -1;
}

static void mp_flush_simple_assignment(MakeParser *p, int line_no,
                                       char *lhs, int kind, char *rhs)
{
    char *name = kmk_trim(lhs);
    char *value = kmk_trim(rhs);
    /* Strip common variable modifiers from the name. */
    if (strncmp(name, "override ", 9) == 0) name = kmk_trim(name + 9);
    else if (strncmp(name, "override\t", 9) == 0) name = kmk_trim(name + 9);
    if (strncmp(name, "export ", 7) == 0) name = kmk_trim(name + 7);
    else if (strncmp(name, "export\t", 7) == 0) name = kmk_trim(name + 7);
    if (!*name) {
        mp_error(p, line_no, "variable assignment is missing a name");
        return;
    }
    {
        size_t i;
        for (i = 0; name[i]; i++) {
            if (isspace((unsigned char)name[i])) {
                mp_error(p, line_no,
                         "invalid variable name '%s' (spaces are not allowed)",
                         name);
                return;
            }
        }
    }
    if (kind == '=') {
        make_macro_set(p->b, name, value, 0);
    } else if (kind == ':') {
        MakeExpand c;
        StrBuf out;
        memset(&c, 0, sizeof(c));
        c.b = p->b;
        sb_init(&out);
        if (!me_expand(&c, value, &out)) {
            mp_error(p, line_no, "%s", c.err[0] ? c.err : "variable expansion failed");
            sb_free(&out);
            return;
        }
        make_macro_set(p->b, name, out.data ? out.data : "", 1);
        sb_free(&out);
    } else if (kind == '?') {
        if (!make_macro_find(p->b, name))
            make_macro_set(p->b, name, value, 0);
    } else if (kind == '+') {
        Macro *m = make_macro_find(p->b, name);
        if (!m) {
            make_macro_set(p->b, name, value, 0);
        } else if (m->is_simple) {
            MakeExpand c;
            StrBuf out;
            memset(&c, 0, sizeof(c));
            c.b = p->b;
            sb_init(&out);
            if (!me_expand(&c, value, &out)) {
                mp_error(p, line_no, "%s",
                         c.err[0] ? c.err : "variable expansion failed");
                sb_free(&out);
                return;
            }
            {
                StrBuf nb;
                sb_init(&nb);
                sb_puts(&nb, m->value);
                if (m->value[0] && out.len) sb_putc(&nb, ' ');
                sb_puts(&nb, out.data ? out.data : "");
                make_macro_set(p->b, name, nb.data ? nb.data : "", 1);
                sb_free(&nb);
                sb_free(&out);
            }
        } else {
            StrBuf nb;
            sb_init(&nb);
            sb_puts(&nb, m->value);
            if (m->value[0] && *value) sb_putc(&nb, ' ');
            sb_puts(&nb, value);
            make_macro_set(p->b, name, nb.data ? nb.data : "", 0);
            sb_free(&nb);
        }
    } else if (kind == '!') {
        /* Shell assignment: run the command and store its output as a
           recursively expanded-free (simple) variable. */
        char *res = NULL;
        FILE *pipe;
        StrBuf outb;
    pipe = kmk_os_popen(value, "r");
        sb_init(&outb);
        if (pipe) {
            char buf[1024];
            size_t got;
            while ((got = fread(buf, 1, sizeof(buf), pipe)) > 0) {
                size_t i;
                for (i = 0; i < got; i++) {
                    if (buf[i] == '\r') continue;
                    if (buf[i] == '\n') sb_putc(&outb, ' ');
                    else sb_putc(&outb, buf[i]);
                }
            }
            kmk_os_pclose(pipe);
        }
        res = sb_detach(&outb);
        make_macro_set(p->b, name, kmk_trim(res), 1);
        free(res);
    }
}

static int mp_condition_value(MakeParser *p, const char *raw, char **out)
{
    MakeExpand c;
    StrBuf b;
    memset(&c, 0, sizeof(c));
    c.b = p->b;
    sb_init(&b);
    if (!me_expand(&c, raw, &b)) {
        sb_free(&b);
        return 0;
    }
    *out = sb_detach(&b);
    return 1;
}

static TargetVar *target_var_exact(Build *b, const char *target, const char *name)
{
    int i;
    for (i = 0; i < b->target_var_count; i++)
        if (strcmp(b->target_vars[i].target, target) == 0 &&
            strcmp(b->target_vars[i].name, name) == 0)
            return &b->target_vars[i];
    return NULL;
}

static int mp_target_var_set(MakeParser *p, int line_no, const char *target,
                             const char *name, char kind, const char *rhs_raw)
{
    Build *b = p->b;
    TargetVar *tv = target_var_exact(b, target, name);
    Macro *gm = make_macro_find(b, name);
    char *rhs_copy = kmk_strdup(rhs_raw);
    char *rhs = kmk_trim(rhs_copy);
    char *value = NULL;
    int simple = 0;
    if (kind == '?') {
        if (tv || gm) { free(rhs_copy); return 1; }
        kind = '=';
    }
    if (kind == ':') {
        MakeExpand c;
        StrBuf out;
        memset(&c, 0, sizeof(c));
        c.b = b;
        sb_init(&out);
        if (!me_expand(&c, rhs, &out)) {
            mp_error(p, line_no, "%s", c.err[0] ? c.err : "target variable expansion failed");
            sb_free(&out);
            free(rhs_copy);
            return 0;
        }
        value = sb_detach(&out);
        simple = 1;
    } else if (kind == '+') {
        const char *base = tv ? tv->value : (gm ? gm->value : "");
        const char *add = rhs;
        int base_simple = tv ? tv->is_simple : (gm ? gm->is_simple : 0);
        if (base_simple) {
            MakeExpand c;
            StrBuf out;
            memset(&c, 0, sizeof(c));
            c.b = b;
            sb_init(&out);
            if (!me_expand(&c, rhs, &out)) {
                mp_error(p, line_no, "%s", c.err[0] ? c.err : "target variable expansion failed");
                sb_free(&out);
                free(rhs_copy);
                return 0;
            }
            add = out.data ? out.data : "";
            value = (char *)kmk_alloc(strlen(base) + strlen(add) + 2);
            sprintf(value, "%s%s%s", base, (*base && *add) ? " " : "", add);
            sb_free(&out);
        } else {
            value = (char *)kmk_alloc(strlen(base) + strlen(add) + 2);
            sprintf(value, "%s%s%s", base, (*base && *add) ? " " : "", add);
        }
        simple = base_simple;
    } else {
        value = kmk_strdup(rhs);
        simple = 0;
    }
    if (tv) {
        free(tv->value);
        tv->value = value;
        tv->is_simple = simple;
    } else {
        if (b->target_var_count == b->target_var_cap) {
            b->target_var_cap = b->target_var_cap ? b->target_var_cap * 2 : 8;
            b->target_vars = (TargetVar *)kmk_realloc(
                b->target_vars, (size_t)b->target_var_cap * sizeof(TargetVar));
        }
        tv = &b->target_vars[b->target_var_count++];
        tv->target = kmk_strdup(target);
        tv->name = kmk_strdup(name);
        tv->value = value;
        tv->is_simple = simple;
    }
    free(rhs_copy);
    return 1;
}

static int mp_eval_directive(MakeParser *p, int line_no, const char *trimmed,
                             int outer_active, int *active, int *pushed)
{
    if (strncmp(trimmed, "ifeq", 4) == 0 &&
        (isspace((unsigned char)trimmed[4]) || trimmed[4] == '(')) {
        char *rest = kmk_strdup(kmk_trim((char *)trimmed + 4));
        char *a = NULL, *b = NULL;
        int truth = 0;
        if (*rest == '(' && rest[strlen(rest) - 1] == ')') {
            StrVec args;
            sv_init(&args);
            size_t n = strlen(rest);
            char *inside = kmk_strndup(rest + 1, n - 2);
            me_split_args(inside, &args);
            if (args.count >= 2) {
                char *ea = NULL, *eb = NULL;
                if (mp_condition_value(p, kmk_trim(args.items[0]), &ea) &&
                    mp_condition_value(p, kmk_trim(args.items[1]), &eb)) {
                    truth = strcmp(kmk_trim(ea), kmk_trim(eb)) == 0;
                }
                free(ea);
                free(eb);
            }
            sv_free(&args);
            free(inside);
        } else {
            /* ifeq "a" "b" or ifeq 'a' 'b' */
            char *q1 = kmk_trim(rest);
            char *q2 = NULL;
            char quote = *q1;
            if (quote == '"' || quote == '\'') {
                q2 = strchr(q1 + 1, quote);
                if (q2) {
                    char *s1 = kmk_strndup(q1 + 1, (size_t)(q2 - q1 - 1));
                    char *q3 = kmk_trim(q2 + 1);
                    char quote2 = *q3;
                    char *end2 = NULL;
                    if (quote2 == '"' || quote2 == '\'')
                        end2 = strrchr(q3 + 1, quote2);
                    if (end2) {
                        char *s2 = kmk_strndup(q3 + 1, (size_t)(end2 - q3 - 1));
                        truth = strcmp(s1, s2) == 0;
                        free(s2);
                    }
                    free(s1);
                }
            }
        }
        free(a);
        free(b);
        free(rest);
        *active = outer_active && truth;
        *pushed = 1;
        return 0;
    }
    if (strncmp(trimmed, "ifneq", 5) == 0 &&
        (isspace((unsigned char)trimmed[5]) || trimmed[5] == '(')) {
        int t = 0, pushed2 = 0;
        char *fake = (char *)kmk_alloc(strlen(trimmed) + 8);
        sprintf(fake, "ifeq %s", trimmed + 5);
        mp_eval_directive(p, line_no, fake, 1, &t, &pushed2);
        free(fake);
        *active = outer_active && !t;
        *pushed = 1;
        return p->err[0] ? -1 : 0;
    }
    if (strncmp(trimmed, "ifdef", 5) == 0 &&
        isspace((unsigned char)trimmed[5])) {
        char *name = kmk_strdup(kmk_trim((char *)trimmed + 5));
        Macro *m = make_macro_find(p->b, name);
        int truth = 0;
        if (m) {
            char *v = NULL;
            if (mp_condition_value(p, m->value, &v)) truth = *kmk_trim(v) != '\0';
            free(v);
        }
        free(name);
        *active = outer_active && truth;
        *pushed = 1;
        return 0;
    }
    if (strncmp(trimmed, "ifndef", 6) == 0 &&
        isspace((unsigned char)trimmed[6])) {
        char *name = kmk_strdup(kmk_trim((char *)trimmed + 6));
        Macro *m = make_macro_find(p->b, name);
        int truth = 0;
        if (m) {
            char *v = NULL;
            if (mp_condition_value(p, m->value, &v)) truth = *kmk_trim(v) != '\0';
            free(v);
        }
        free(name);
        *active = outer_active && !truth;
        *pushed = 1;
        return 0;
    }
    (void)line_no;
    return 0;
}

/* ------------------------------------------------------------------ */
/* VPATH / vpath directory search (MakeMode)                           */
/* ------------------------------------------------------------------ */

static char *make_join_dir_file(const char *dir, const char *name)
{
    size_t dl = strlen(dir);
    int slash;
    if (!*dir || strcmp(dir, ".") == 0) return kmk_strdup(name);
    slash = (dl > 0 && (dir[dl - 1] == '/' || dir[dl - 1] == '\\'));
    {
        char *r = (char *)kmk_alloc(dl + (size_t)slash + strlen(name) + 2);
        memcpy(r, dir, dl);
        if (!slash) r[dl++] = '/';
        strcpy(r + dl, name);
        return r;
    }
}

static int make_try_vpath_dirs(const StrVec *dirs, const char *name,
                               char **found_out)
{
    int i;
    for (i = 0; i < dirs->count; i++) {
        char *candidate = make_join_dir_file(dirs->items[i], name);
        if (kmk_path_exists(candidate)) {
            *found_out = candidate;
            return 1;
        }
        free(candidate);
    }
    return 0;
}

/*
 * Return a newly allocated path to an existing file matching NAME through
 * vpath rules (in declaration order), then the VPATH variable.
 * The caller normally checks the current directory first.
 */
static int make_vpath_lookup(Build *b, const char *name, char **found_out)
{
    int i;
    char *vpath_value;
    if (found_out) *found_out = NULL;
    if (!name || !*name) return 0;
    for (i = 0; i < b->vpath_count; i++) {
        VPathRule *vr = &b->vpaths[i];
        if (vr->pattern[0] &&
            !make_pattern_match(vr->pattern, name, NULL))
            continue;
        if (make_try_vpath_dirs(&vr->dirs, name, found_out)) return 1;
    }
    vpath_value = kmk_make_expand_variable(b, "VPATH");
    if (vpath_value) {
        const char *p = vpath_value;
        while (*p) {
            char dirbuf[KMK_PATH_MAX];
            size_t di = 0;
            char *candidate;
            while (*p && (isspace((unsigned char)*p) || *p == ':')) p++;
            if (!*p) break;
            while (*p) {
                if (isspace((unsigned char)*p) || *p == ':') {
                    /* Keep the colon of a Windows drive prefix C:\ or C:/. */
                    if (*p == ':' && di == 1 &&
                        isalpha((unsigned char)dirbuf[0]) &&
                        (p[1] == '\\' || p[1] == '/')) {
                        dirbuf[di++] = *p++;
                        continue;
                    }
                    break;
                }
                if (di + 1 < sizeof(dirbuf)) dirbuf[di++] = *p;
                p++;
            }
            dirbuf[di] = '\0';
            if (di == 0) continue;
            candidate = make_join_dir_file(dirbuf, name);
            if (kmk_path_exists(candidate)) {
                if (found_out) *found_out = candidate;
                else free(candidate);
                free(vpath_value);
                return 1;
            }
            free(candidate);
        }
        free(vpath_value);
    }
    return 0;
}

static int mp_can_make(Build *b, const char *name, int depth)
{
    int idx, i, j;
    if (depth > 24) return 0;
    if (kmk_path_exists(name)) return 1;
    {
        char *found = NULL;
        if (make_vpath_lookup(b, name, &found)) {
            free(found);
            return 1;
        }
    }
    idx = build_find_node(b, name);
    if (idx >= 0) {
        Node *n = &b->nodes[idx];
        if (n->has_recipe || n->is_phony) return 1;
        if (n->explicit_target && n->deps.count > 0) return 1;
    }
    for (i = 0; i < b->pattern_count; i++) {
        PatternRule *r = &b->patterns[i];
        if (!r->recipe) continue;
        for (j = 0; j < r->targets.count; j++) {
            char *stem = NULL;
            if (make_pattern_match(r->targets.items[j], name, &stem)) {
                int k, ok = 1, pass;
                for (pass = 0; pass < 2 && ok; pass++) {
                    const StrVec *ps = pass ? &r->order_prereqs : &r->prereqs;
                    for (k = 0; k < ps->count && ok; k++) {
                        char *dep = make_replace_percent(ps->items[k], stem);
                        if (strcmp(dep, name) == 0 ||
                            !mp_can_make(b, dep, depth + 1))
                            ok = 0;
                        free(dep);
                    }
                }
                free(stem);
                if (ok) return 1;
            }
        }
    }
    return 0;
}

static void mp_resolve_implicit(Build *b)
{
    int i;
    for (i = 0; i < b->node_count; i++) {
        int p, j, applied = 0;
        char *name;
        if (b->nodes[i].has_recipe || b->nodes[i].is_phony) continue;
        name = kmk_strdup(b->nodes[i].name);
        for (p = 0; p < b->pattern_count && !applied; p++) {
            PatternRule *r = &b->patterns[p];
            if (!r->recipe) continue;
            for (j = 0; j < r->targets.count && !applied; j++) {
                char *stem = NULL;
                if (!make_pattern_match(r->targets.items[j], name, &stem)) continue;
                {
                    int k, ok = 1, pass;
                    for (pass = 0; pass < 2 && ok; pass++) {
                        const StrVec *ps = pass ? &r->order_prereqs : &r->prereqs;
                        for (k = 0; k < ps->count && ok; k++) {
                            char *dep = make_replace_percent(ps->items[k], stem);
                            if (strcmp(dep, name) == 0 ||
                                !mp_can_make(b, dep, 0))
                                ok = 0;
                            free(dep);
                        }
                    }
                    if (ok) {
                        int idx = build_find_node(b, name);
                        int k2;
                        Node *n;
                        if (idx < 0) {
                            free(stem);
                            continue;
                        }
                        n = &b->nodes[idx];
                        free(n->stem);
                        n->stem = kmk_strdup(stem);
                        free(n->command);
                        n->command = kmk_strdup(r->recipe);
                        n->has_recipe = 1;
                        for (pass = 0; pass < 2; pass++) {
                            const StrVec *ps = pass ? &r->order_prereqs : &r->prereqs;
                            for (k2 = 0; k2 < ps->count; k2++) {
                                char *dep = make_replace_percent(ps->items[k2], stem);
                                char *resolved = NULL;
                                if (!kmk_path_exists(dep) &&
                                    make_vpath_lookup(b, dep, &resolved)) {
                                    if (pass == 0)
                                        build_add_dep(b, idx, resolved);
                                    else
                                        build_add_order_dep(b, idx, resolved);
                                    free(resolved);
                                } else if (pass == 0) {
                                    build_add_dep(b, idx, dep);
                                } else {
                                    build_add_order_dep(b, idx, dep);
                                }
                                free(dep);
                            }
                        }
                        applied = 1;
                    }
                }
                free(stem);
            }
        }
        free(name);
    }
}

int kmk_make_ensure_target(Build *b, const char *name)
{
    int idx = build_get_node(b, name);
    /* An explicit -Target may name a file produced by an implicit pattern
       rule that was not part of the original dependency graph. */
    mp_resolve_implicit(b);
    return idx;
}

static int mp_parse(MakeParser *p)
{
    int i = 0;
    struct CondFrame {
        int outer_active;
        int active;
        int else_seen;
        int any_taken;
    } cond[64];
    int cdepth = 0;
    sb_init(&p->recipe);
    p->pending_pattern = -1;
    {
        char cwd[KMK_PATH_MAX];
        if (kmk_os_get_cwd(cwd, sizeof(cwd))) {
            kmk_normalize_slashes(cwd);
            make_macro_set(p->b, "CURDIR", cwd, 1);
        }
    }

    while (i < p->count) {
        char *raw = p->lines[i];
        int line_no = i + 1;
        int active = (cdepth == 0) ? 1 : cond[cdepth - 1].active;

        /* Recipe lines must start with a real TAB. */
        if (raw[0] == '\t') {
            if (!active) {
                i++;
                continue;
            }
            if (p->pending_pattern < 0 && p->pending_count == 0) {
                char *t = kmk_strdup(raw + 1);
                if (*kmk_trim(t) != '\0') {
                    mp_error(p, line_no,
                             "recipe starts with a TAB but no target precedes it");
                    free(t);
                    return 0;
                }
                free(t);
                i++;
                continue;
            }
            {
                StrBuf lineb;
                char *content = kmk_strdup(raw + 1);
                sb_init(&lineb);
                for (;;) {
                    char *cr = content + strlen(content);
                    while (cr > content && cr[-1] == '\r') *--cr = '\0';
                    sb_puts(&lineb, content);
                    if (mp_ends_backslash(content) && i + 1 < p->count) {
                        sb_putc(&lineb, '\n');
                        free(content);
                        content = kmk_strdup(p->lines[++i]);
                        if (content[0] == '\t')
                            memmove(content, content + 1, strlen(content));
                        continue;
                    }
                    break;
                }
                sb_putc(&lineb, '\n');
                sb_puts(&p->recipe, lineb.data ? lineb.data : "");
                sb_free(&lineb);
                free(content);
            }
            i++;
            continue;
        }

        /* GNU Make multi-line variable definitions: define NAME ... endef. */
        {
            char *dtmp = kmk_strdup(raw);
            char *dtr = kmk_trim(dtmp);
            if (strncmp(dtr, "define", 6) == 0 &&
                isspace((unsigned char)dtr[6])) {
                char *name = kmk_trim(dtr + 6);
                int kind = '=';
                size_t nlen = strlen(name);
                StrBuf val;
                int j;
                while (nlen > 0 && isspace((unsigned char)name[nlen - 1]))
                    name[--nlen] = '\0';
                if (nlen >= 3 && strcmp(name + nlen - 3, "::=") == 0) {
                    kind = ':';
                    name[nlen - 3] = '\0';
                } else if (nlen >= 2 && strcmp(name + nlen - 2, ":=") == 0) {
                    kind = ':';
                    name[nlen - 2] = '\0';
                } else if (nlen >= 2 && strcmp(name + nlen - 2, "+=") == 0) {
                    kind = '+';
                    name[nlen - 2] = '\0';
                } else if (nlen >= 2 && strcmp(name + nlen - 2, "?=") == 0) {
                    kind = '?';
                    name[nlen - 2] = '\0';
                } else if (nlen >= 1 && name[nlen - 1] == '=') {
                    name[nlen - 1] = '\0';
                }
                name = kmk_trim(name);
                sb_init(&val);
                for (j = i + 1; j < p->count; j++) {
                    char *et = kmk_strdup(p->lines[j]);
                    char *ett = kmk_trim(et);
                    int done = strncmp(ett, "endef", 5) == 0 &&
                               (ett[5] == '\0' || isspace((unsigned char)ett[5]));
                    free(et);
                    if (done) break;
                    if (val.len) sb_putc(&val, '\n');
                    {
                        char *ln = kmk_strdup(p->lines[j]);
                        size_t ll = strlen(ln);
                        while (ll > 0 && ln[ll - 1] == '\r') ln[--ll] = '\0';
                        sb_puts(&val, ln);
                        free(ln);
                    }
                }
                if (j >= p->count) {
                    mp_error(p, line_no, "define '%s' is missing endef", name);
                    sb_free(&val);
                    free(dtmp);
                    return 0;
                }
                if (active) {
                    mp_flush_recipe(p);
                    mp_flush_simple_assignment(p, line_no, name, kind,
                                               val.data ? val.data : "");
                }
                sb_free(&val);
                free(dtmp);
                i = j + 1;
                if (p->err[0]) return 0;
                continue;
            }
            free(dtmp);
        }

        {
            char *tmp = kmk_strdup(raw);
            char *tr = kmk_trim(tmp);
            if (!*tr || tr[0] == '#') {
                free(tmp);
                i++;
                continue;
            }
            if (strncmp(tr, "ifeq", 4) == 0 || strncmp(tr, "ifneq", 5) == 0 ||
                strncmp(tr, "ifdef", 5) == 0 || strncmp(tr, "ifndef", 6) == 0) {
                int outer = (cdepth == 0) ? 1 : cond[cdepth - 1].outer_active &&
                                                       cond[cdepth - 1].active;
                int act = 0, pushed = 0;
                int r;
                if (cdepth >= 64) {
                    mp_error(p, line_no, "conditional nesting is too deep");
                    free(tmp);
                    return 0;
                }
                r = mp_eval_directive(p, line_no, tr, outer, &act, &pushed);
                if (r < 0 || p->err[0]) {
                    free(tmp);
                    return 0;
                }
                cond[cdepth].outer_active = outer;
                cond[cdepth].active = act;
                cond[cdepth].else_seen = 0;
                cond[cdepth].any_taken = act ? 1 : 0;
                cdepth++;
                free(tmp);
                i++;
                continue;
            }
            if (strncmp(tr, "else", 4) == 0 &&
                (tr[4] == '\0' || isspace((unsigned char)tr[4]))) {
                if (cdepth == 0) {
                    mp_error(p, line_no, "else without a matching if");
                    free(tmp);
                    return 0;
                }
                {
                    char *rest = kmk_trim(tr + 4);
                    if (!*rest) {
                        if (cond[cdepth - 1].else_seen) {
                            mp_error(p, line_no, "duplicate else");
                            free(tmp);
                            return 0;
                        }
                        cond[cdepth - 1].else_seen = 1;
                        cond[cdepth - 1].active =
                            cond[cdepth - 1].outer_active &&
                            !cond[cdepth - 1].any_taken;
                        cond[cdepth - 1].any_taken = 1;
                    } else if (strncmp(rest, "ifeq", 4) == 0 ||
                               strncmp(rest, "ifneq", 5) == 0 ||
                               strncmp(rest, "ifdef", 5) == 0 ||
                               strncmp(rest, "ifndef", 6) == 0) {
                        int act = 0, pushed = 0, r;
                        if (cond[cdepth - 1].else_seen) {
                            mp_error(p, line_no, "else-if after final else");
                            free(tmp);
                            return 0;
                        }
                        r = mp_eval_directive(p, line_no, rest,
                                              cond[cdepth - 1].outer_active,
                                              &act, &pushed);
                        if (r < 0 || p->err[0]) {
                            free(tmp);
                            return 0;
                        }
                        cond[cdepth - 1].active =
                            act && !cond[cdepth - 1].any_taken;
                        if (act) cond[cdepth - 1].any_taken = 1;
                    } else {
                        mp_error(p, line_no, "unrecognized else directive: %s", tr);
                        free(tmp);
                        return 0;
                    }
                }
                free(tmp);
                i++;
                continue;
            }
            if (strncmp(tr, "endif", 5) == 0 &&
                (tr[5] == '\0' || isspace((unsigned char)tr[5]))) {
                if (cdepth == 0) {
                    mp_error(p, line_no, "endif without a matching if");
                    free(tmp);
                    return 0;
                }
                cdepth--;
                free(tmp);
                i++;
                continue;
            }
            if (!active) {
                free(tmp);
                i++;
                continue;
            }
            free(tmp);
        }

        /* Join make's backslash-newline continuations. */
        {
            StrBuf logical;
            sb_init(&logical);
            {
                char *cur = kmk_strdup(raw);
                for (;;) {
                    char *cr = cur + strlen(cur);
                    while (cr > cur && cr[-1] == '\r') *--cr = '\0';
                    if (mp_ends_backslash(cur) && i + 1 < p->count) {
                        cur[strlen(cur) - 1] = '\0';
                        sb_puts(&logical, cur);
                        sb_putc(&logical, ' ');
                        free(cur);
                        i++;
                        cur = kmk_strdup(p->lines[i]);
                        {
                            char *lead = cur;
                            while (*lead == ' ' || *lead == '\t') lead++;
                            if (lead != cur) memmove(cur, lead, strlen(lead) + 1);
                        }
                        continue;
                    }
                    sb_puts(&logical, cur);
                    free(cur);
                    break;
                }
            }
            mp_strip_comment(logical.data ? logical.data : "");
            {
                char *line = kmk_trim(logical.data ? logical.data : "");
                if (!*line) {
                    sb_free(&logical);
                    i++;
                    continue;
                }
                /* Any real non-recipe line ends a recipe block. */
                mp_flush_recipe(p);
                /* GNU Make expands a standalone function reference for its
                   side effects (most importantly $(eval ...), $(info ...)). */
                {
                    int side_effect_stmt = 0;
                    if (line[0] == '$' && (line[1] == '(' || line[1] == '{')) {
                        const char *fn = line + 2;
                        while (*fn == ' ' || *fn == '\t') fn++;
                        if ((strncmp(fn, "eval", 4) == 0 &&
                             (fn[4] == '\0' || isspace((unsigned char)fn[4]))) ||
                            (strncmp(fn, "info", 4) == 0 &&
                             (fn[4] == '\0' || isspace((unsigned char)fn[4]))) ||
                            (strncmp(fn, "warning", 7) == 0 &&
                             (fn[7] == '\0' || isspace((unsigned char)fn[7]))) ||
                            (strncmp(fn, "error", 5) == 0 &&
                             (fn[5] == '\0' || isspace((unsigned char)fn[5]))))
                            side_effect_stmt = 1;
                    }
                    if (side_effect_stmt) {
                    char *expanded = NULL;
                    if (!mp_condition_value(p, line, &expanded)) {
                        mp_error(p, line_no, "could not expand standalone statement");
                        sb_free(&logical);
                        return 0;
                    }
                    free(expanded);
                    sb_free(&logical);
                    i++;
                    continue;
                    }
                }
                {
                    int opos = 0, olen = 0;
                    char kind = 0;
                    if (mp_detect_assignment(line, &opos, &olen, &kind)) {
                        char *lhs = kmk_strndup(line, (size_t)opos);
                        char *rhs = kmk_strdup(line + opos + olen);
                        mp_flush_simple_assignment(p, line_no, lhs, kind, rhs);
                        free(lhs);
                        free(rhs);
                        sb_free(&logical);
                        i++;
                        if (p->err[0]) return 0;
                        continue;
                    }
                }
                /* Target-specific / pattern-specific variable assignment:
                   target(s): VAR = value | := | += | ?= */
                {
                    int tc = mp_find_rule_colon(line);
                    if (tc >= 0) {
                        char *rr = kmk_strdup(line + tc + 1);
                        int opos = 0, olen = 0;
                        char kind = 0;
                        if (mp_detect_assignment(rr, &opos, &olen, &kind)) {
                            char *targets_raw = kmk_strndup(line, (size_t)tc);
                            char *vname_raw = kmk_strndup(rr, (size_t)opos);
                            char *vname;
                            char *rhs = kmk_strdup(rr + opos + olen);
                            char *targets_exp = NULL;
                            StrVec targets;
                            int k, tv_ok = 1;
                            sv_init(&targets);
                            vname = kmk_trim(vname_raw);
                            if (!mp_condition_value(p, targets_raw, &targets_exp)) {
                                mp_error(p, line_no, "could not expand target-specific targets");
                                tv_ok = 0;
                            } else {
                                me_split_words(targets_exp, &targets);
                                for (k = 0; k < targets.count && tv_ok; k++)
                                    tv_ok = mp_target_var_set(p, line_no, targets.items[k],
                                                              vname, kind, rhs);
                            }
                            sv_free(&targets);
                            free(targets_exp);
                            free(rhs);
                            free(vname_raw);
                            free(targets_raw);
                            free(rr);
                            sb_free(&logical);
                            i++;
                            if (!tv_ok || p->err[0]) return 0;
                            continue;
                        }
                        free(rr);
                    }
                }
                /* include directives (single level is enough for common use) */
                if ((strncmp(line, "include ", 8) == 0 ||
                     strncmp(line, "-include ", 9) == 0 ||
                     strncmp(line, "sinclude ", 9) == 0)) {
                    const char *rest = line;
                    int optional = 0;
                    while (*rest && !isspace((unsigned char)*rest)) rest++;
                    optional = (line[0] == '-' || line[0] == 's');
                    rest = kmk_trim((char *)rest);
                    {
                        char *files = NULL;
                        if (mp_condition_value(p, rest, &files)) {
                            StrVec words;
                            int k;
                            sv_init(&words);
                            me_split_words(files, &words);
                            for (k = 0; k < words.count; k++) {
                                size_t fl;
                                char *data = kmk_read_entire_file(words.items[k], &fl);
                                if (!data) {
                                    if (!optional) {
                                        mp_error(p, line_no, "cannot read included file '%s'",
                                                 words.items[k]);
                                    }
                                } else {
                                    /* Best-effort: included Makefiles are parsed as
                                       independent files sharing the same Build. */
                                    MakeParser sub;
                                    char *e = NULL;
                                    (void)e;
                                    memset(&sub, 0, sizeof(sub));
                                    sub.b = p->b;
                                    sub.path = words.items[k];
                                    sub.lines = ks_load_lines(data, &sub.count);
                                    sub.pending_pattern = -1;
                                    sb_init(&sub.recipe);
                                    if (!mp_parse(&sub)) {
                                        mp_error(p, line_no, "%s", sub.err);
                                        free(data);
                                        sv_free(&words);
                                        free(files);
                                        sb_free(&logical);
                                        return 0;
                                    }
                                    sb_free(&sub.recipe);
                                    free(sub.pending_nodes);
                                    ks_free_lines(sub.lines, sub.count);
                                    free(data);
                                }
                                if (p->err[0]) {
                                    sv_free(&words);
                                    free(files);
                                    sb_free(&logical);
                                    return 0;
                                }
                            }
                            sv_free(&words);
                        }
                        free(files);
                    }
                    sb_free(&logical);
                    i++;
                    continue;
                }
                if (strncmp(line, "vpath", 5) == 0 &&
                    (line[5] == '\0' || isspace((unsigned char)line[5]))) {
                    char *rest = kmk_trim(line + 5);
                    if (!*rest) {
                        int vi;
                        for (vi = 0; vi < p->b->vpath_count; vi++) {
                            free(p->b->vpaths[vi].pattern);
                            sv_free(&p->b->vpaths[vi].dirs);
                        }
                        p->b->vpath_count = 0;
                    } else {
                        char *expanded = NULL;
                        if (!mp_condition_value(p, rest, &expanded)) {
                            mp_error(p, line_no, "failed to expand vpath directive");
                            sb_free(&logical);
                            return 0;
                        }
                        {
                            StrVec words;
                            int wi;
                            sv_init(&words);
                            me_split_words(expanded, &words);
                            if (words.count == 0) {
                                mp_error(p, line_no, "vpath needs a pattern");
                            } else if (words.count == 1) {
                                /* vpath pattern with no dirs clears that pattern. */
                                for (wi = p->b->vpath_count - 1; wi >= 0; wi--) {
                                    if (strcmp(p->b->vpaths[wi].pattern,
                                               words.items[0]) == 0) {
                                        free(p->b->vpaths[wi].pattern);
                                        sv_free(&p->b->vpaths[wi].dirs);
                                        memmove(&p->b->vpaths[wi],
                                                &p->b->vpaths[wi + 1],
                                                (size_t)(p->b->vpath_count - wi - 1) *
                                                    sizeof(VPathRule));
                                        p->b->vpath_count--;
                                    }
                                }
                            } else {
                                VPathRule vr;
                                memset(&vr, 0, sizeof(vr));
                                vr.pattern = kmk_strdup(words.items[0]);
                                sv_init(&vr.dirs);
                                for (wi = 1; wi < words.count; wi++)
                                    sv_push(&vr.dirs, words.items[wi]);
                                if (p->b->vpath_count == p->b->vpath_cap) {
                                    p->b->vpath_cap = p->b->vpath_cap
                                                          ? p->b->vpath_cap * 2
                                                          : 4;
                                    p->b->vpaths = (VPathRule *)kmk_realloc(
                                        p->b->vpaths,
                                        (size_t)p->b->vpath_cap *
                                            sizeof(VPathRule));
                                }
                                p->b->vpaths[p->b->vpath_count++] = vr;
                            }
                            sv_free(&words);
                        }
                        free(expanded);
                    }
                    if (p->err[0]) {
                        sb_free(&logical);
                        return 0;
                    }
                    sb_free(&logical);
                    i++;
                    continue;
                }
                if (strncmp(line, "export", 6) == 0 ||
                    strncmp(line, "unexport", 8) == 0 ||
                    strncmp(line, "undefine", 8) == 0 ||
                    strncmp(line, "private", 7) == 0) {
                    /* Bare export/export VAR directives do not affect kmk's
                       dependency graph. */
                    char *rest = line;
                    while (*rest && !isspace((unsigned char)*rest)) rest++;
                    if (strncmp(line, "undefine", 8) == 0) {
                        char *nm = kmk_trim(rest);
                        Macro *m = make_macro_find(p->b, nm);
                        if (m) {
                            free(m->name);
                            free(m->value);
                            memmove(m, m + 1, (size_t)(p->b->macro_count -
                                                       (int)(m - p->b->macros) - 1) *
                                                  sizeof(Macro));
                            p->b->macro_count--;
                        }
                    }
                    sb_free(&logical);
                    i++;
                    continue;
                }
                {
                    int colon = mp_find_rule_colon(line);
                    if (colon < 0) {
                        mp_error(p, line_no,
                                 "expected a rule or variable assignment: %s", line);
                        sb_free(&logical);
                        return 0;
                    }
                    {
                        char *left_raw = kmk_strndup(line, (size_t)colon);
                        char *right_raw = kmk_strdup(line + colon + 1);
                        char *right_core = right_raw;
                        char *inline_recipe = NULL;
                        MakeExpand c;
                        StrBuf leftb, rightb, tpb;
                        char *left_exp, *right_exp;
                        char *prereq_src = NULL;
                        char *static_tpat_raw = NULL;
                        char *static_tpat = NULL;
                        int is_static = 0;
                        int static_ok = 1;
                        StrVec targets, prereqs;
                        int k, order_start = -1;
                        int semi = mp_find_top_semicolon(right_raw);
                        if (semi >= 0) {
                            right_core = kmk_strndup(right_raw, (size_t)semi);
                            inline_recipe = kmk_strdup(right_raw + semi + 1);
                        }
                        prereq_src = right_core;
                        /* A second colon at top level introduces a static
                           pattern rule: targets: %.o: %.c */
                        {
                            int colon2 = mp_find_rule_colon(right_core);
                            if (colon2 > 0) {
                                char *before = kmk_strndup(right_core, (size_t)colon2);
                                char *bt = kmk_trim(before);
                                if (strchr(bt, '%') || strchr(bt, '$')) {
                                    is_static = 1;
                                    static_tpat_raw = kmk_strdup(bt);
                                    prereq_src = kmk_strdup(right_core + colon2 + 1);
                                }
                                free(before);
                            }
                        }
                        memset(&c, 0, sizeof(c));
                        c.b = p->b;
                        sb_init(&leftb);
                        sb_init(&rightb);
                        sb_init(&tpb);
                        if (!me_expand(&c, left_raw, &leftb) ||
                            !me_expand(&c, prereq_src, &rightb) ||
                            (is_static && !me_expand(&c, static_tpat_raw, &tpb))) {
                            mp_error(p, line_no, "%s", c.err[0] ? c.err : "expansion failed");
                            free(left_raw);
                            free(right_raw);
                            if (right_core != right_raw) free(right_core);
                            if (prereq_src != right_core) free(prereq_src);
                            free(static_tpat_raw);
                            free(inline_recipe);
                            sb_free(&leftb);
                            sb_free(&rightb);
                            sb_free(&tpb);
                            sb_free(&logical);
                            return 0;
                        }
                        left_exp = leftb.data ? leftb.data : "";
                        right_exp = rightb.data ? rightb.data : "";
                        sv_init(&targets);
                        sv_init(&prereqs);
                        me_split_words(left_exp, &targets);
                        me_split_words(right_exp, &prereqs);
                        for (k = 0; k < prereqs.count; k++) {
                            if (strcmp(prereqs.items[k], "|") == 0) {
                                order_start = k;
                                break;
                            }
                        }
                        if (is_static) {
                            static_tpat = kmk_strdup(kmk_trim(tpb.data ? tpb.data : ""));
                            if (!*static_tpat || !strchr(static_tpat, '%')) {
                                mp_error(p, line_no,
                                         "static pattern rule needs a target pattern containing '%%'");
                                free(static_tpat);
                                free(static_tpat_raw);
                                if (prereq_src != right_core) free(prereq_src);
                                free(left_raw);
                                free(right_raw);
                                if (right_core != right_raw) free(right_core);
                                free(inline_recipe);
                                sb_free(&leftb);
                                sb_free(&rightb);
                                sb_free(&tpb);
                                sv_free(&targets);
                                sv_free(&prereqs);
                                sb_free(&logical);
                                return 0;
                            }
                        }
                        free(left_raw);
                        free(right_raw);
                        if (right_core != right_raw) free(right_core);
                        if (prereq_src != right_core) free(prereq_src);
                        free(static_tpat_raw);
                        sb_free(&tpb);
                        if (targets.count == 0) {
                            mp_error(p, line_no, "rule has no target");
                            sv_free(&targets);
                            sv_free(&prereqs);
                            free(inline_recipe);
                            sb_free(&leftb);
                            sb_free(&rightb);
                            sb_free(&logical);
                            return 0;
                        }
                        if (strcmp(targets.items[0], ".PHONY") == 0) {
                            for (k = 1; k < targets.count; k++)
                                ;
                            for (k = 0; k < prereqs.count; k++) {
                                if (strcmp(prereqs.items[k], "|") == 0) continue;
                                build_mark_phony(p->b, prereqs.items[k]);
                            }
                            if (inline_recipe && *kmk_trim(inline_recipe)) {
                                /* A recipe on .PHONY is meaningless; ignore it. */
                            }
                            sv_free(&targets);
                            sv_free(&prereqs);
                            free(inline_recipe);
                            sb_free(&leftb);
                            sb_free(&rightb);
                            sb_free(&logical);
                            i++;
                            continue;
                        }
                        if (strcmp(targets.items[0], ".IGNORE") == 0)
                            p->b->opt_ignore = 1;
                        if (strcmp(targets.items[0], ".DELETE_ON_ERROR") == 0)
                            p->b->opt_delete_on_error = 1;
                        if (strcmp(targets.items[0], ".NOTPARALLEL") == 0)
                            p->b->opt_not_parallel = 1;
                        if (strcmp(targets.items[0], ".ONESHELL") == 0)
                            p->b->opt_oneshell = 1;
                        if (strcmp(targets.items[0], ".DEFAULT_GOAL") == 0 ||
                            (targets.items[0][0] == '.' &&
                             strchr(targets.items[0], '%') == NULL &&
                             (strcmp(targets.items[0], ".SUFFIXES") == 0 ||
                              strcmp(targets.items[0], ".DEFAULT") == 0 ||
                              strcmp(targets.items[0], ".PRECIOUS") == 0 ||
                              strcmp(targets.items[0], ".INTERMEDIATE") == 0 ||
                              strcmp(targets.items[0], ".SECONDARY") == 0 ||
                              strcmp(targets.items[0], ".DELETE_ON_ERROR") == 0 ||
                              strcmp(targets.items[0], ".NOTPARALLEL") == 0 ||
                              strcmp(targets.items[0], ".ONESHELL") == 0 ||
                              strcmp(targets.items[0], ".POSIX") == 0 ||
                              strcmp(targets.items[0], ".EXPORT_ALL_VARIABLES") == 0 ||
                              strcmp(targets.items[0], ".LOW_RESOLUTION_TIME") == 0 ||
                              strcmp(targets.items[0], ".SILENT") == 0 ||
                              strcmp(targets.items[0], ".IGNORE") == 0))) {
                            sv_free(&targets);
                            sv_free(&prereqs);
                            free(inline_recipe);
                            sb_free(&leftb);
                            sb_free(&rightb);
                            sb_free(&logical);
                            i++;
                            continue;
                        }
                        {
                            int is_pattern = 0;
                            for (k = 0; k < targets.count; k++)
                                if (strchr(targets.items[k], '%')) is_pattern = 1;
                            if (is_static) {
                                for (k = 0; k < targets.count && static_ok; k++) {
                                    int idx;
                                    int j;
                                    char *stem = NULL;
                                    if (!make_pattern_match(static_tpat, targets.items[k],
                                                            &stem)) {
                                        mp_error(p, line_no,
                                                 "target '%s' does not match static pattern '%s'",
                                                 targets.items[k], static_tpat);
                                        static_ok = 0;
                                        free(stem);
                                        break;
                                    }
                                    idx = build_get_node(p->b, targets.items[k]);
                                    p->b->nodes[idx].explicit_target = 1;
                                    if (p->b->default_goal < 0 &&
                                        targets.items[k][0] != '.')
                                        p->b->default_goal = idx;
                                    mp_add_pending_node(p, idx);
                                    free(p->b->nodes[idx].stem);
                                    p->b->nodes[idx].stem = stem;
                                    for (j = 0; j < prereqs.count; j++) {
                                        char *dep;
                                        if (strcmp(prereqs.items[j], "|") == 0) continue;
                                        dep = make_replace_percent(prereqs.items[j],
                                                                   p->b->nodes[idx].stem);
                                        if (order_start >= 0 && j > order_start)
                                            build_add_order_dep(p->b, idx, dep);
                                        else
                                            build_add_dep(p->b, idx, dep);
                                        free(dep);
                                    }
                                }
                                p->pending_pattern = -1;
                            } else if (is_pattern) {
                                PatternRule r;
                                memset(&r, 0, sizeof(r));
                                sv_init(&r.targets);
                                sv_init(&r.prereqs);
                                sv_init(&r.order_prereqs);
                                for (k = 0; k < targets.count; k++) {
                                    if (strchr(targets.items[k], '%'))
                                        sv_push(&r.targets, targets.items[k]);
                                }
                                for (k = 0; k < prereqs.count; k++) {
                                    if (strcmp(prereqs.items[k], "|") == 0) continue;
                                    if (order_start >= 0 && k > order_start)
                                        sv_push(&r.order_prereqs, prereqs.items[k]);
                                    else
                                        sv_push(&r.prereqs, prereqs.items[k]);
                                }
                                r.recipe = NULL;
                                if (p->b->pattern_count == p->b->pattern_cap) {
                                    p->b->pattern_cap = p->b->pattern_cap
                                                            ? p->b->pattern_cap * 2
                                                            : 8;
                                    p->b->patterns = (PatternRule *)kmk_realloc(
                                        p->b->patterns,
                                        (size_t)p->b->pattern_cap * sizeof(PatternRule));
                                }
                                p->b->patterns[p->b->pattern_count] = r;
                                p->pending_pattern = p->b->pattern_count;
                                p->b->pattern_count++;
                                p->pending_count = 0;
                            } else {
                                for (k = 0; k < targets.count; k++) {
                                    int idx = build_get_node(p->b, targets.items[k]);
                                    int j;
                                    p->b->nodes[idx].explicit_target = 1;
                                    if (p->b->default_goal < 0 &&
                                        targets.items[k][0] != '.')
                                        p->b->default_goal = idx;
                                    mp_add_pending_node(p, idx);
                                    for (j = 0; j < prereqs.count; j++) {
                                        if (strcmp(prereqs.items[j], "|") == 0) continue;
                                        if (order_start >= 0 && j > order_start)
                                            build_add_order_dep(p->b, idx, prereqs.items[j]);
                                        else
                                            build_add_dep(p->b, idx, prereqs.items[j]);
                                    }
                                }
                                p->pending_pattern = -1;
                            }
                        }
                        if (inline_recipe) {
                            char *ir = kmk_trim(inline_recipe);
                            if (*ir) {
                                sb_puts(&p->recipe, ir);
                                sb_putc(&p->recipe, '\n');
                            }
                        }
                        free(inline_recipe);
                        free(static_tpat);
                        sv_free(&targets);
                        sv_free(&prereqs);
                        sb_free(&leftb);
                        sb_free(&rightb);
                        if (!static_ok) {
                            sb_free(&logical);
                            return 0;
                        }
                    }
                }
            }
            sb_free(&logical);
        }
        i++;
    }
    if (cdepth != 0) {
        mp_error(p, 0, "missing endif (unterminated conditional)");
        return 0;
    }
    mp_flush_recipe(p);
    {
        Macro *dg = make_macro_find(p->b, ".DEFAULT_GOAL");
        if (dg && *kmk_trim(dg->value)) {
            char *v = NULL;
            if (mp_condition_value(p, dg->value, &v)) {
                int idx = build_find_node(p->b, kmk_trim(v));
                if (idx >= 0) p->b->default_goal = idx;
                else mp_error(p, 0, ".DEFAULT_GOAL names unknown target '%s'",
                              kmk_trim(v));
            }
            free(v);
            if (p->err[0]) return 0;
        }
    }
    mp_resolve_implicit(p->b);
    return 1;
}

/* ================================================================== */
/* Public entry point                                                  */
/* ================================================================== */

static int kmk_make_eval_text(Build *b, const char *text, char *err,
                              size_t errcap)
{
    MakeParser p;
    int ok;
    char *copy = kmk_strdup(text ? text : "");
    memset(&p, 0, sizeof(p));
    p.b = b;
    p.path = "<eval>";
    p.lines = ks_load_lines(copy, &p.count);
    free(copy);
    ok = mp_parse(&p);
    if (!ok && err && errcap) snprintf(err, errcap, "%s", p.err);
    sb_free(&p.recipe);
    free(p.pending_nodes);
    ks_free_lines(p.lines, p.count);
    return ok;
}

int kmk_parse_file(Build *b, const char *path, char *err, size_t errcap)
{
    size_t len = 0;
    char *text = kmk_read_entire_file(path, &len);
    if (!text) {
        if (err && errcap)
            snprintf(err, errcap, "cannot read '%s' (error %lu)", path,
                     kmk_os_last_error());
        return 0;
    }
    if (!b->make_mode) {
        KParser p;
        memset(&p, 0, sizeof(p));
        p.b = b;
        p.path = path;
        p.lines = ks_load_lines(text, &p.line_count);
        free(text);
        if (!ks_parse_program(&p)) {
            if (err && errcap) snprintf(err, errcap, "%s", p.err);
            ks_free_lines(p.lines, p.line_count);
            return 0;
        }
        ks_free_lines(p.lines, p.line_count);
        return 1;
    } else {
        MakeParser p;
        int ok;
        memset(&p, 0, sizeof(p));
        p.b = b;
        p.path = path;
        p.lines = ks_load_lines(text, &p.count);
        free(text);
        ok = mp_parse(&p);
        if (!ok) {
            if (err && errcap) snprintf(err, errcap, "%s", p.err);
        }
        sb_free(&p.recipe);
        free(p.pending_nodes);
        ks_free_lines(p.lines, p.count);
        return ok;
    }
}
