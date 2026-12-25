/*
 * tui.c - the live tree renderer.
 *
 * The compile backend never calls printf. The renderer takes a snapshot of
 * the shared Build and emits a complete frame at the configured interval
 * (100 ms by default, adjustable with -Refresh).
 */
#include "kmk.h"

#define A_RESET   "\x1b[0m"
#define A_RUN     "\x1b[1;92m"  /* bright green: compiling */
#define A_WAIT    "\x1b[1;33m"  /* yellow: waiting */
#define A_FAIL    "\x1b[1;91m"  /* bright red: failed */
#define A_BLOCK   "\x1b[31m"    /* red: blocked by a failure */
#define A_DONE    "\x1b[2;37m"  /* dim: completed or up to date */
#define A_HEAD    "\x1b[1;36m"
#define A_CYAN    "\x1b[96m"
#define A_GREEN   "\x1b[92m"
#define A_RED     "\x1b[91m"
#define A_BOLD    "\x1b[1m"
#define A_BORDER  "\x1b[38;5;45m"   /* teal frame lines */
#define A_TITLE   "\x1b[1;97m"      /* bright title text */
#define A_MUTED   "\x1b[38;5;245m"  /* soft grey metadata */
#define A_SECTION "\x1b[1;96m"      /* section labels */
#define TUI_COMMAND_HISTORY 8       /* keep the newest N executed commands */

typedef struct LineList {
    char **items;
    int count;
    int cap;
} LineList;

static void lines_init(LineList *l)
{
    l->items = NULL;
    l->count = l->cap = 0;
}

static void lines_push_own(LineList *l, char *s)
{
    if (l->count == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 32;
        l->items = (char **)kmk_realloc(l->items,
                                        (size_t)l->cap * sizeof(char *));
    }
    l->items[l->count++] = s;
}

static void lines_push(LineList *l, const char *s)
{
    lines_push_own(l, kmk_strdup(s));
}

static void lines_free(LineList *l)
{
    int i;
    for (i = 0; i < l->count; i++) free(l->items[i]);
    free(l->items);
    l->items = NULL;
    l->count = l->cap = 0;
}

/* ------------------------------------------------------------------ */
/* UTF-8 display-width helpers                                         */
/* ------------------------------------------------------------------ */

static int utf8_decode(const unsigned char *s, unsigned int *cp)
{
    unsigned int c = s[0];
    int n;
    if (c < 0x80) {
        *cp = c;
        return 1;
    }
    if ((c & 0xE0) == 0xC0) {
        if (!s[1] || (s[1] & 0xC0) != 0x80) {
            *cp = c;
            return 1;
        }
        *cp = ((c & 0x1F) << 6) | (s[1] & 0x3F);
        n = 2;
    } else if ((c & 0xF0) == 0xE0) {
        if (!s[1] || !s[2] || (s[1] & 0xC0) != 0x80 ||
            (s[2] & 0xC0) != 0x80) {
            *cp = c;
            return 1;
        }
        *cp = ((c & 0x0F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F);
        n = 3;
    } else if ((c & 0xF8) == 0xF0) {
        if (!s[1] || !s[2] || !s[3] || (s[1] & 0xC0) != 0x80 ||
            (s[2] & 0xC0) != 0x80 || (s[3] & 0xC0) != 0x80) {
            *cp = c;
            return 1;
        }
        *cp = ((c & 0x07) << 18) | ((s[1] & 0x3F) << 12) |
              ((s[2] & 0x3F) << 6) | (s[3] & 0x3F);
        n = 4;
    } else {
        *cp = c;
        return 1;
    }
    return n;
}

static int cp_width(unsigned int cp)
{
    if (cp == 0) return 0;
    if (cp < 0x20 || cp == 0x7F) return 0;
    if (cp >= 0x0300 && cp <= 0x036F) return 0;
    if ((cp >= 0x1100 && cp <= 0x115F) ||
        (cp >= 0x2E80 && cp <= 0xA4CF) ||
        (cp >= 0xAC00 && cp <= 0xD7A3) ||
        (cp >= 0xF900 && cp <= 0xFAFF) ||
        (cp >= 0xFE30 && cp <= 0xFE6F) ||
        (cp >= 0xFF00 && cp <= 0xFF60) ||
        (cp >= 0xFFE0 && cp <= 0xFFE6) ||
        (cp >= 0x20000 && cp <= 0x3FFFD))
        return 2;
    return 1;
}

static int display_width(const char *s)
{
    int w = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        unsigned int cp;
        int n = utf8_decode(p, &cp);
        w += cp_width(cp);
        p += n;
    }
    return w;
}

/* Append at most max_width display cells of UTF-8 text. */
static int append_clipped(StrBuf *out, const char *s, int max_width)
{
    int used = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        unsigned int cp;
        int n = utf8_decode(p, &cp);
        int cw = cp_width(cp);
        if (max_width >= 0 && used + cw > max_width) break;
        sb_putn(out, (const char *)p, (size_t)n);
        used += cw;
        p += n;
    }
    return used;
}

static char *clip_dup(const char *s, int width)
{
    StrBuf b;
    sb_init(&b);
    if (width <= 0) return kmk_strdup("");
    append_clipped(&b, s, width);
    return sb_detach(&b);
}

/* ------------------------------------------------------------------ */
/* Tree rendering                                                      */
/* ------------------------------------------------------------------ */

static const char *node_color(NodeState st)
{
    switch (st) {
    case NODE_RUNNING: return A_RUN;
    case NODE_WAITING: return A_WAIT;
    case NODE_FAILED: return A_FAIL;
    case NODE_BLOCKED: return A_BLOCK;
    case NODE_DONE:
    default: return A_DONE;
    }
}

typedef struct TreeCtx {
    Build *b;
    int width;       /* 0 = unlimited */
    int color;
    LineList *lines;
    int line_limit;
    int truncated;
} TreeCtx;

static void tree_append_node(TreeCtx *tc, int idx, const char *lead)
{
    Node *n = &tc->b->nodes[idx];
    StrBuf line;
    int lead_w;
    int avail;
    sb_init(&line);
    lead_w = display_width(lead);
    if (tc->width > 0) {
        if (lead_w >= tc->width) {
            char *cut = clip_dup(lead, tc->width);
            sb_puts(&line, cut);
            free(cut);
            lines_push_own(tc->lines, sb_detach(&line));
            return;
        }
        avail = tc->width - lead_w;
    } else {
        avail = -1;
    }
    sb_puts(&line, lead);
    if (tc->color) sb_puts(&line, node_color(n->state));
    append_clipped(&line, n->name, avail);
    if (tc->color) sb_puts(&line, A_RESET);
    lines_push_own(tc->lines, sb_detach(&line));
}

static void tree_render_node(TreeCtx *tc, int idx, const char *prefix,
                             int is_last, int is_root, int depth)
{
    Node *n;
    char *lead;
    char *child_prefix;
    int j;
    if (tc->lines->count >= tc->line_limit || depth > 256) {
        tc->truncated = 1;
        return;
    }
    n = &tc->b->nodes[idx];
    if (is_root) {
        lead = kmk_strdup("");
        child_prefix = kmk_strdup("");
    } else {
        StrBuf lb, cb;
        sb_init(&lb);
        sb_init(&cb);
        sb_puts(&lb, prefix);
        if (tc->color) {
            sb_puts(&lb, is_last ? "\xE2\x94\x94\xE2\x94\x80\xE2\x94\x80 "   /* └── */
                                 : "\xE2\x94\x9C\xE2\x94\x80\xE2\x94\x80 "); /* ├── */
        } else {
            sb_puts(&lb, is_last ? "`-- " : "|-- ");
        }
        sb_puts(&cb, prefix);
        if (tc->color)
            sb_puts(&cb, is_last ? "    " : "\xE2\x94\x82   "); /* │   */
        else
            sb_puts(&cb, is_last ? "    " : "|   ");
        lead = sb_detach(&lb);
        child_prefix = sb_detach(&cb);
    }
    tree_append_node(tc, idx, lead);
    for (j = 0; j < n->deps.count + n->order_deps.count; j++) {
        const char *dep_name = (j < n->deps.count)
                                   ? n->deps.items[j]
                                   : n->order_deps.items[j - n->deps.count];
        int di = build_find_node(tc->b, dep_name);
        if (di < 0) continue;
        if (tc->lines->count >= tc->line_limit) {
            tc->truncated = 1;
            break;
        }
        tree_render_node(tc, di, child_prefix,
                         j == n->deps.count + n->order_deps.count - 1, 0,
                         depth + 1);
    }
    free(lead);
    free(child_prefix);
}

/* ------------------------------------------------------------------ */
/* Command log, error details and text helpers                         */
/* ------------------------------------------------------------------ */

/* Make captured output safe for a single terminal row. */
static char *plain_one_line(const char *src, size_t len)
{
    StrBuf out;
    size_t i = 0;
    int pending_space = 0;
    sb_init(&out);
    while (i < len) {
        unsigned char c = (unsigned char)src[i];
        if (c == 0x1b) {
            /* Skip common ANSI CSI sequences. */
            if (i + 1 < len && src[i + 1] == '[') {
                i += 2;
                while (i < len && !(src[i] >= '@' && src[i] <= '~')) i++;
                if (i < len) i++;
                continue;
            }
            i++;
            continue;
        }
        if (c == '\r') {
            i++;
            continue;
        }
        if (c == '\n') {
            pending_space = 1;
            i++;
            continue;
        }
        if (c == '\t') c = ' ';
        if (c < 32 && c != '\t') {
            i++;
            continue;
        }
        if (c == ' ') pending_space = 1;
        else if (pending_space) {
            if (out.len > 0 && out.data[out.len - 1] != ' ') sb_putc(&out, ' ');
            pending_space = 0;
            sb_putc(&out, (char)c);
        } else {
            sb_putc(&out, (char)c);
        }
        i++;
    }
    /* Remove trailing spaces. */
    while (out.len > 0 && out.data[out.len - 1] == ' ') out.data[--out.len] = '\0';
    return sb_detach(&out);
}

static char *command_on_one_line(const char *cmd)
{
    StrBuf out;
    const char *p;
    int prev_space = 0;
    sb_init(&out);
    for (p = cmd; p && *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '\r') continue;
        if (c == '\n') {
            if (out.len > 0) {
                sb_puts(&out, " ; ");
                prev_space = 0;
            }
            continue;
        }
        if (c == '\t') c = ' ';
        if (c < 32) continue;
        if (c == ' ' && prev_space) continue;
        sb_putc(&out, (char)c);
        prev_space = (c == ' ');
    }
    while (out.len > 0 && out.data[out.len - 1] == ' ') out.data[--out.len] = '\0';
    return sb_detach(&out);
}

typedef struct CmdRef {
    int idx;
    int order;
} CmdRef;

static int cmp_cmdref(const void *a, const void *b)
{
    const CmdRef *x = (const CmdRef *)a;
    const CmdRef *y = (const CmdRef *)b;
    if (x->order != y->order) return x->order < y->order ? -1 : 1;
    return x->idx - y->idx;
}

static void build_command_lines(Build *b, int width, int color, LineList *out)
{
    CmdRef *refs = (CmdRef *)kmk_alloc((size_t)(b->node_count + 1) * sizeof(CmdRef));
    int n = 0, i;
    for (i = 0; i < b->node_count; i++) {
        Node *nd = &b->nodes[i];
        if (!nd->reachable || !nd->was_run || !nd->command || !*nd->command)
            continue;
        refs[n].idx = i;
        refs[n].order = nd->order ? nd->order : 1000000000 + i;
        n++;
    }
    if (n > 1) qsort(refs, (size_t)n, sizeof(CmdRef), cmp_cmdref);
    /*
     * Commands is a rolling history, not just a list of running jobs.
     * Successful [done] entries stay visible until pushed out by newer ones;
     * completing the build never clears the section.
     */
    {
        int first = n > TUI_COMMAND_HISTORY ? n - TUI_COMMAND_HISTORY : 0;
        for (i = first; i < n; i++) {
        Node *nd = &b->nodes[refs[i].idx];
        const char *tag;
        const char *col;
        char *cmd = command_on_one_line(nd->command);
        StrBuf line;
        int avail;
        switch (nd->state) {
        case NODE_RUNNING: tag = "[run ] "; col = A_RUN; break;
        case NODE_FAILED: tag = "[fail] "; col = A_FAIL; break;
        case NODE_BLOCKED: tag = "[skip] "; col = A_BLOCK; break;
        case NODE_DONE:
        default: tag = "[done] "; col = A_DONE; break;
        }
        sb_init(&line);
        if (color) sb_puts(&line, col);
        sb_puts(&line, tag);
        avail = (width > 0) ? width - 7 : -1;
        append_clipped(&line, cmd, avail);
        if (color) sb_puts(&line, A_RESET);
        lines_push_own(out, sb_detach(&line));
        free(cmd);
        }
    }
    free(refs);
}

static void build_error_lines(Build *b, int width, int color, LineList *out)
{
    int i;
    for (i = 0; i < b->node_count; i++) {
        Node *nd = &b->nodes[i];
        const char *p;
        const char *end;
        int emitted = 0;
        int shown = 0;
        int is_fail;
        int visible = 0;
        size_t vi;
        StrBuf head;
        char *head_plain;
        if (!nd->reachable || !nd->output || nd->output_len == 0)
            continue;
        is_fail = nd->state == NODE_FAILED;
        if (!is_fail && !(nd->state == NODE_DONE && nd->was_run)) continue;
        for (vi = 0; vi < nd->output_len; vi++) {
            unsigned char c = (unsigned char)nd->output[vi];
            if (c != ' ' && c != '\t' && c != '\r' && c != '\n' && c != 0) {
                visible = 1;
                break;
            }
        }
        if (!visible) continue;
        head_plain = (char *)kmk_alloc(strlen(nd->name) + 96);
        if (is_fail && nd->exit_code > 0)
            sprintf(head_plain, "Error output from %s (exit code %d):", nd->name,
                    nd->exit_code);
        else if (is_fail)
            sprintf(head_plain, "Error output from %s:", nd->name);
        else
            sprintf(head_plain, "Output from %s:", nd->name);
        sb_init(&head);
        if (color) sb_puts(&head, is_fail ? A_RED : A_CYAN);
        append_clipped(&head, head_plain, width > 0 ? width : -1);
        if (color) sb_puts(&head, A_RESET);
        lines_push_own(out, sb_detach(&head));
        free(head_plain);

        p = nd->output;
        end = nd->output + nd->output_len;
        while (p < end && shown < 16) {
            const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
            const char *line_end = nl ? nl : end;
            size_t llen = (size_t)(line_end - p);
            if (llen > 0 && p[llen - 1] == '\r') llen--;
            {
                char *tmp = kmk_strndup(p, llen);
                char *plain = plain_one_line(tmp, strlen(tmp));
                free(tmp);
                if (*plain) {
                    StrBuf row;
                    sb_init(&row);
                    if (color && is_fail) sb_puts(&row, A_FAIL);
                    append_clipped(&row, plain, width > 0 ? width : -1);
                    if (color && is_fail) sb_puts(&row, A_RESET);
                    lines_push_own(out, sb_detach(&row));
                    shown++;
                    emitted++;
                }
                free(plain);
            }
            if (!nl) break;
            p = nl + 1;
        }
        if (nd->output_truncated) {
            StrBuf row;
            sb_init(&row);
            if (color) sb_puts(&row, A_DONE);
            append_clipped(&row, "... (output truncated by kmk)", width > 0 ? width : -1);
            if (color) sb_puts(&row, A_RESET);
            lines_push_own(out, sb_detach(&row));
        }
        if (shown == 16) {
            int more = 0;
            while (p < end) {
                const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
                if (nl) {
                    if (nl > p && !(nl == p + 1 && p[0] == '\r')) more++;
                    p = nl + 1;
                } else {
                    if (end > p) more++;
                    break;
                }
            }
            if (more > 0) {
                char msg[128];
                StrBuf row;
                sprintf(msg, "... (%d more line%s)", more, more == 1 ? "" : "s");
                sb_init(&row);
                if (color) sb_puts(&row, A_DONE);
                append_clipped(&row, msg, width > 0 ? width : -1);
                if (color) sb_puts(&row, A_RESET);
                lines_push_own(out, sb_detach(&row));
            }
        }
        (void)emitted;
    }
}

/* ------------------------------------------------------------------ */
/* Complete frame                                                      */
/* ------------------------------------------------------------------ */

static char *make_plain_header(Build *b, int finished, unsigned spinner,
                               int width)
{
    char plain[512];
    double secs;
    StrBuf bld;
    DWORD end = b->end_tick ? b->end_tick : GetTickCount();
    DWORD start = b->start_tick ? b->start_tick : end;
    static const char spin[] = "|/-\\";
    secs = (double)(end - start) / 1000.0;
    if (finished) {
        snprintf(plain, sizeof(plain), " kmk %s | %s | jobs %d | %.1fs | %s",
                 KMK_VERSION, b->make_mode ? "Makefile" : "KMakeScript",
                 b->jobs, secs, b->failed ? "FAILED" : "SUCCESS");
    } else {
        snprintf(plain, sizeof(plain), " kmk %s | %s | jobs %d | %.1fs | %c",
                 KMK_VERSION, b->make_mode ? "Makefile" : "KMakeScript",
                 b->jobs, secs, spin[spinner % 4]);
    }
    sb_init(&bld);
    append_clipped(&bld, plain, width > 0 ? width : -1);
    return sb_detach(&bld);
}

/*
 * Append text clipped to a display-cell budget while copying ANSI CSI
 * sequences through untouched (they consume no cells). Returns the number of
 * visible cells used.
 */
static int append_ansi_clipped(StrBuf *out, const char *s, int max_width)
{
    int used = 0;
    const unsigned char *p = (const unsigned char *)(s ? s : "");
    while (*p) {
        if (*p == 0x1b && p[1] == '[') {
            const unsigned char *start = p;
            p += 2;
            while (*p && !(*p >= 0x40 && *p <= 0x7e)) p++;
            if (*p) p++;
            sb_putn(out, (const char *)start, (size_t)(p - start));
            continue;
        }
        {
            unsigned int cp;
            int n = utf8_decode(p, &cp);
            int cw = cp_width(cp);
            if (max_width >= 0 && used + cw > max_width) break;
            sb_putn(out, (const char *)p, (size_t)n);
            used += cw;
            p += n;
        }
    }
    return used;
}

static void append_dashes(StrBuf *b, int count)
{
    int i;
    for (i = 0; i < count; i++) sb_puts(b, "\xE2\x94\x80"); /* ─ */
}

/* A content row inside the rounded outer frame. */
static char *make_frame_row(const char *content, int width, int color)
{
    int inner = width - 4;
    int used;
    StrBuf row;
    if (inner < 0) inner = 0;
    sb_init(&row);
    if (color) sb_puts(&row, A_BORDER);
    sb_puts(&row, "\xE2\x94\x82"); /* │ */
    if (color) sb_puts(&row, A_RESET);
    sb_putc(&row, ' ');
    used = append_ansi_clipped(&row, content, inner);
    if (color) sb_puts(&row, A_RESET);
    while (used < inner) {
        sb_putc(&row, ' ');
        used++;
    }
    sb_putc(&row, ' ');
    if (color) sb_puts(&row, A_BORDER);
    sb_puts(&row, "\xE2\x94\x82"); /* │ */
    if (color) sb_puts(&row, A_RESET);
    return sb_detach(&row);
}

static char *make_section_rule(const char *label, int count, int width,
                               int color)
{
    char full[160];
    char *shown;
    int lw, fill;
    StrBuf row;
    if (count >= 0) snprintf(full, sizeof(full), "%s (%d)", label, count);
    else snprintf(full, sizeof(full), "%s", label);
    shown = kmk_strdup(full);
    if (width > 0 && display_width(shown) > width - 5) {
        free(shown);
        shown = clip_dup(full, width - 5);
    }
    lw = display_width(shown);
    fill = width > 0 ? width - (3 + lw + 1 + 1) : 8;
    if (fill < 0) fill = 0;
    sb_init(&row);
    if (color) sb_puts(&row, A_BORDER);
    sb_puts(&row, "\xE2\x94\x9C\xE2\x94\x80 "); /* ├─ */
    if (color) sb_puts(&row, A_SECTION);
    sb_puts(&row, shown);
    if (color) sb_puts(&row, A_BORDER);
    sb_putc(&row, ' ');
    append_dashes(&row, fill);
    sb_puts(&row, "\xE2\x94\xA4"); /* ┤ */
    if (color) sb_puts(&row, A_RESET);
    free(shown);
    return sb_detach(&row);
}

static char *make_plain_rule(const char *left, const char *right, int width,
                             int color)
{
    StrBuf row;
    int fill = width > 0 ? width - 2 : 8;
    if (fill < 0) fill = 0;
    sb_init(&row);
    if (color) sb_puts(&row, A_BORDER);
    sb_puts(&row, left);
    append_dashes(&row, fill);
    sb_puts(&row, right);
    if (color) sb_puts(&row, A_RESET);
    return sb_detach(&row);
}

/*
 * Rounded title bar:
 *   ╭─ kmk 1.0.0 ─────────────── KMakeScript │ jobs 4 │ 0.7s │ ⠋ compiling ─╮
 */
static char *make_title_bar(Build *b, int finished, unsigned spinner,
                            int color, int width)
{
    static const char *spin_frames[] = {
        "\xE2\xA0\x8B", "\xE2\xA0\x99", "\xE2\xA0\xB9", "\xE2\xA0\xB8",
        "\xE2\xA0\xBC", "\xE2\xA0\xB4", "\xE2\xA0\xA6", "\xE2\xA0\xA7",
        "\xE2\xA0\x87", "\xE2\xA0\x8F"
    };
    char left_label[80];
    char info[320];
    char status[96];
    const char *status_color;
    const char *end_text = "  \xE2\x94\x80\xE2\x95\xAE"; /* "  ─╮" */
    double secs;
    DWORD end_tick = b->end_tick ? b->end_tick : GetTickCount();
    DWORD start_tick = b->start_tick ? b->start_tick : end_tick;
    int lw, iw, sw, ew, fill;
    StrBuf row;
    const char *mode = b->make_mode ? "Makefile" : "KMakeScript";
    secs = (double)(end_tick - start_tick) / 1000.0;

    if (finished) {
        if (b->failed) {
            snprintf(status, sizeof(status), "\xE2\x9C\x97 FAILED"); /* ✗ */
            status_color = A_RED;
        } else {
            snprintf(status, sizeof(status), "\xE2\x9C\x93 SUCCESS"); /* ✓ */
            status_color = A_GREEN;
        }
    } else {
        snprintf(status, sizeof(status), "%s compiling",
                 spin_frames[spinner % 10]);
        status_color = A_CYAN;
    }
    snprintf(left_label, sizeof(left_label), "kmk %s ", KMK_VERSION);
    snprintf(info, sizeof(info), "  %s  \xE2\x94\x82  jobs %d  \xE2\x94\x82  %.1fs  \xE2\x94\x82  ",
             mode, b->jobs, secs);

    lw = 3 + display_width(left_label); /* "╭─ " + label */
    iw = display_width(info);
    sw = display_width(status);
    ew = display_width(end_text);
    if (width > 0 && lw + iw + sw + ew > width) {
        snprintf(info, sizeof(info), "  jobs %d  \xE2\x94\x82  %.1fs  \xE2\x94\x82  ",
                 b->jobs, secs);
        iw = display_width(info);
    }
    if (width > 0 && lw + iw + sw + ew > width) {
        snprintf(left_label, sizeof(left_label), "kmk ");
        lw = 3 + display_width(left_label);
    }
    if (width > 0 && lw + iw + sw + ew > width) {
        snprintf(info, sizeof(info), "  ");
        iw = display_width(info);
    }
    fill = width > 0 ? width - lw - iw - sw - ew : 8;
    if (fill < 0) fill = 0;

    sb_init(&row);
    if (color) sb_puts(&row, A_BORDER);
    sb_puts(&row, "\xE2\x95\xAD\xE2\x94\x80 "); /* ╭─ */
    if (color) sb_puts(&row, A_TITLE);
    sb_puts(&row, left_label);
    if (color) sb_puts(&row, A_BORDER);
    append_dashes(&row, fill);
    if (color) sb_puts(&row, A_MUTED);
    sb_puts(&row, info);
    if (color) sb_puts(&row, status_color);
    sb_puts(&row, status);
    if (color) sb_puts(&row, A_BORDER);
    sb_puts(&row, end_text);
    if (color) sb_puts(&row, A_RESET);
    return sb_detach(&row);
}

static char *make_summary(Build *b, int finished, int color, int width)
{
    int running = 0, waiting = 0, done = 0, failed = 0, blocked = 0;
    int i;
    char plain[512];
    StrBuf out;
    for (i = 0; i < b->node_count; i++) {
        Node *n = &b->nodes[i];
        if (!n->reachable) continue;
        switch (n->state) {
        case NODE_RUNNING: running++; break;
        case NODE_WAITING: waiting++; break;
        case NODE_DONE: done++; break;
        case NODE_FAILED: failed++; break;
        case NODE_BLOCKED: blocked++; break;
        }
    }
    if (blocked > 0)
        snprintf(plain, sizeof(plain),
                 "%d in process, %d waiting | done %d, failed %d, skipped %d",
                 running, waiting, done, failed, blocked);
    else
        snprintf(plain, sizeof(plain),
                 "%d in process, %d waiting | done %d, failed %d",
                 running, waiting, done, failed);
    sb_init(&out);
    if (color) {
        if (finished) sb_puts(&out, b->failed ? A_RED : A_GREEN);
        else sb_puts(&out, running ? A_RUN : A_WAIT);
    }
    append_clipped(&out, plain, width > 0 ? width : -1);
    if (finished && b->strict && b->failed) {
        char extra[128];
        snprintf(extra, sizeof(extra), " | StrictMode removed %d file(s), %d dir(s)",
                 b->cleanup_files, b->cleanup_dirs);
        append_clipped(&out, extra, width > 0 ? width - display_width(plain) : -1);
    }
    if (color) sb_puts(&out, A_RESET);
    return sb_detach(&out);
}

static char *make_legend(int color, int width)
{
    const char *plain_legend =
        "green=compiling  yellow=waiting  red=failed  dim=done";
    StrBuf out;
    if (width > 0 && display_width(plain_legend) > width) {
        sb_init(&out);
        append_clipped(&out, plain_legend, width);
        return sb_detach(&out);
    }
    sb_init(&out);
    if (color) {
        sb_puts(&out, A_RUN "green=compiling" A_RESET "  " A_WAIT
                   "yellow=waiting" A_RESET "  " A_FAIL "red=failed" A_RESET
                   "  " A_DONE "dim=done" A_RESET);
    } else {
        sb_puts(&out, plain_legend);
    }
    return sb_detach(&out);
}

/*
 * Build one complete frame. width/height <= 0 mean unbounded (used for the
 * plain-text final report). The caller does not hold b->lock.
 */
static char *build_frame(Build *b, int width, int height, int color,
                         unsigned spinner, int *out_finished)
{
    LineList tree, cmds, errs, final;
    TreeCtx tc;
    int i;
    int finished;
    int show_tree, show_cmd, show_err;
    int truncated_tree = 0;
    int T, C, E;
    StrBuf frame;
    char *header = NULL, *summary = NULL, *legend = NULL;
    int framed = color ? 1 : 0;
    int content_width = framed ? (width > 0 ? width - 4 : 0) : width;
    int frame_fixed = framed ? 5 : 3;
    int reserved_heads;
    int total;

    if (framed && content_width < 1) content_width = 1;

    lines_init(&tree);
    lines_init(&cmds);
    lines_init(&errs);
    lines_init(&final);

    EnterCriticalSection(&b->lock);
    finished = b->finished;

    memset(&tc, 0, sizeof(tc));
    tc.b = b;
    tc.width = content_width;
    tc.color = color;
    tc.lines = &tree;
    tc.line_limit = 20000;
    for (i = 0; i < b->root_count; i++)
        tree_render_node(&tc, b->roots[i], "", 1, 1, 0);
    if (tc.truncated) {
        lines_push(&tree, "... (tree is too large to display completely)");
    }
    build_command_lines(b, content_width, color, &cmds);
    build_error_lines(b, content_width, color, &errs);
    if (framed)
        header = make_title_bar(b, finished, spinner, color, width);
    else
        header = make_plain_header(b, finished, spinner, width);
    summary = make_summary(b, finished, color, content_width);
    legend = make_legend(color, content_width);
    LeaveCriticalSection(&b->lock);

    T = tree.count;
    C = cmds.count;
    E = errs.count;
    reserved_heads = framed ? ((C > 0) ? 1 : 0) + ((E > 0) ? 1 : 0) : 0;
    total = frame_fixed + reserved_heads + T + C + E;
    if (height <= 0 || total <= height) {
        show_tree = T;
        show_cmd = C;
        show_err = E;
    } else {
        int budget = height - frame_fixed - reserved_heads;
        if (budget < 0) budget = 0;
        /* Keep the recent-command history visible even on a successful
           build: the last (up to) 8 commands win rows before extra tree
           lines. The tree, diagnostics and frame chrome still fit below. */
        show_cmd = C;
        if (show_cmd > budget) show_cmd = budget;
        budget -= show_cmd;
        show_err = (E > 0) ? (E / 3 > 1 ? E / 3 : 1) : 0;
        if (show_err > budget) show_err = budget;
        budget -= show_err;
        show_tree = T < budget ? T : budget;
        budget -= show_tree;
        if (show_tree < T && show_tree > 0) {
            show_tree--;
            truncated_tree = 1;
        } else if (show_tree < T) {
            if (budget > 0) {
                budget--;
                truncated_tree = 1;
            }
        }
        if (show_err < E) {
            int add = E - show_err < budget ? E - show_err : budget;
            show_err += add;
            budget -= add;
        }
    }

    if (!framed) {
        lines_push_own(&final, header);
        header = NULL;
        for (i = 0; i < show_tree && i < T; i++)
            lines_push(&final, tree.items[i]);
        if (truncated_tree && T > 0) {
            StrBuf hint;
            sb_init(&hint);
            sb_printf(&hint, "... (%d more tree line%s)", T - show_tree,
                      (T - show_tree) == 1 ? "" : "s");
            lines_push_own(&final, sb_detach(&hint));
        }
        for (i = C - show_cmd; i < C; i++) {
            if (i >= 0) lines_push(&final, cmds.items[i]);
        }
        for (i = E - show_err; i < E; i++) {
            if (i >= 0) lines_push(&final, errs.items[i]);
        }
        lines_push_own(&final, summary);
        summary = NULL;
        lines_push_own(&final, legend);
        legend = NULL;
    } else {
        /* Rounded, titled frame with labelled sections. */
        lines_push_own(&final, header);
        header = NULL;
        for (i = 0; i < show_tree && i < T; i++)
            lines_push_own(&final,
                           make_frame_row(tree.items[i], width, color));
        if (truncated_tree && T > 0) {
            StrBuf hint;
            sb_init(&hint);
            if (color) sb_puts(&hint, A_DONE);
            sb_printf(&hint, "... (%d more tree line%s)", T - show_tree,
                      (T - show_tree) == 1 ? "" : "s");
            if (color) sb_puts(&hint, A_RESET);
            lines_push_own(&final,
                           make_frame_row(hint.data ? hint.data : "", width,
                                          color));
            sb_free(&hint);
        }
        if (show_cmd > 0) {
            lines_push_own(&final, make_section_rule("Commands", C, width, color));
            for (i = C - show_cmd; i < C; i++) {
                if (i >= 0)
                    lines_push_own(&final,
                                   make_frame_row(cmds.items[i], width, color));
            }
        }
        if (show_err > 0) {
            lines_push_own(&final,
                           make_section_rule("Diagnostics", -1, width, color));
            for (i = E - show_err; i < E; i++) {
                if (i >= 0)
                    lines_push_own(&final,
                                   make_frame_row(errs.items[i], width, color));
            }
        }
        lines_push_own(&final,
                       make_plain_rule("\xE2\x94\x9C", "\xE2\x94\xA4", width,
                                       color));
        lines_push_own(&final, make_frame_row(summary, width, color));
        summary = NULL;
        lines_push_own(&final, make_frame_row(legend, width, color));
        legend = NULL;
        lines_push_own(&final,
                       make_plain_rule("\xE2\x95\xB0", "\xE2\x95\xAF", width,
                                       color));
    }

    /* Absolute safety: never emit more rows than the interactive window. */
    if (height > 0 && final.count > height) {
        int drop = final.count - height;
        /* Drop rows immediately after the header, never summary/legend. */
        for (i = 0; i < drop; i++) {
            if (final.count <= 2) break;
            free(final.items[1]);
            memmove(&final.items[1], &final.items[2],
                    (size_t)(final.count - 2) * sizeof(char *));
            final.count--;
        }
    }

    sb_init(&frame);
    for (i = 0; i < final.count; i++) {
        if (i) sb_puts(&frame, "\r\n");
        sb_puts(&frame, final.items[i]);
    }
    if (out_finished) *out_finished = finished;
    free(header);
    free(summary);
    free(legend);
    lines_free(&tree);
    lines_free(&cmds);
    lines_free(&errs);
    lines_free(&final);
    return sb_detach(&frame);
}

/* ------------------------------------------------------------------ */
/* Plain (redirected) mode                                             */
/* ------------------------------------------------------------------ */

static void plain_event_cmd(Node *n)
{
    char *cmd = command_on_one_line(n->command ? n->command : "");
    StrBuf line;
    sb_init(&line);
    if (n->state == NODE_RUNNING)
        sb_printf(&line, "[run ] %s", cmd);
    else if (n->state == NODE_FAILED)
        sb_printf(&line, "[fail] %s (exit %d)", cmd, n->exit_code);
    else if (n->state == NODE_BLOCKED)
        sb_printf(&line, "[skip] %s", n->name);
    else
        sb_printf(&line, "[done] %s", cmd);
    sb_putc(&line, '\n');
    kmk_write_stdout(line.data, line.len);
    sb_free(&line);
    free(cmd);
}

static int tui_plain(Build *b)
{
    int n = b->node_count;
    unsigned char *prev = (unsigned char *)kmk_alloc((size_t)n);
    int i;
    int finished = 0;
    {
        char startmsg[256];
        EnterCriticalSection(&b->lock);
        for (i = 0; i < n; i++) prev[i] = (unsigned char)b->nodes[i].state;
        LeaveCriticalSection(&b->lock);
        snprintf(startmsg, sizeof(startmsg),
                 "kmk: building %s with %d job(s)\n",
                 b->make_mode ? "Makefile" : "KMakeScript", b->jobs);
        kmk_write_stdout(startmsg, strlen(startmsg));
    }
    for (;;) {
        int changed = 0;
        EnterCriticalSection(&b->lock);
        finished = b->finished;
        for (i = 0; i < n; i++) {
            Node *nd = &b->nodes[i];
            unsigned char st = (unsigned char)nd->state;
            if (!nd->reachable) {
                prev[i] = st;
                continue;
            }
            if (prev[i] != st) {
                prev[i] = st;
                changed = 1;
                if (st == NODE_RUNNING ||
                    (st == NODE_FAILED && nd->was_run) ||
                    st == NODE_BLOCKED ||
                    (st == NODE_DONE && nd->was_run)) {
                    plain_event_cmd(nd);
                    if (st == NODE_DONE && nd->output && nd->output_len > 0) {
                        kmk_write_stdout(nd->output, nd->output_len);
                        if (nd->output[nd->output_len - 1] != '\n') {
                            const char nl = '\n';
                            kmk_write_stdout(&nl, 1);
                        }
                    }
                } else if (st == NODE_FAILED) {
                    StrBuf msg;
                    sb_init(&msg);
                    sb_printf(&msg, "[fail] %s\n", nd->name);
                    if (nd->output && nd->output_len)
                        sb_printf(&msg, "%s", nd->output);
                    if (msg.len == 0 || msg.data[msg.len - 1] != '\n') sb_putc(&msg, '\n');
                    kmk_write_stdout(msg.data, msg.len);
                    sb_free(&msg);
                }
            }
        }
        LeaveCriticalSection(&b->lock);
        (void)changed;
        if (finished) break;
        Sleep(10);
    }
    free(prev);
    {
        char *frame = build_frame(b, 0, 0, 0, 0, &finished);
        size_t len = strlen(frame);
        StrBuf end;
        sb_init(&end);
        sb_putc(&end, '\n');
        sb_putn(&end, frame, len);
        sb_putc(&end, '\n');
        kmk_write_stdout(end.data, end.len);
        sb_free(&end);
        free(frame);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Interactive ANSI mode                                               */
/* ------------------------------------------------------------------ */

typedef struct TuiConsole {
    HANDLE out;
    int is_win_console;
    int interactive;
    int color;
    DWORD old_mode;
    UINT old_cp;
} TuiConsole;

static int env_is_on(const char *name)
{
    char v[16];
    DWORD n = GetEnvironmentVariableA(name, v, sizeof(v));
    return n > 0 && n < sizeof(v) && strcmp(v, "0") != 0 &&
           _stricmp(v, "false") != 0;
}

static int detect_tui(TuiConsole *t)
{
    DWORD mode;
    const char *term;
    memset(t, 0, sizeof(*t));
    t->out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (env_is_on("KMK_PLAIN")) return 0;
    if (GetConsoleMode(t->out, &mode)) {
        DWORD want = mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING |
                     ENABLE_PROCESSED_OUTPUT;
        if (SetConsoleMode(t->out, want)) {
            t->is_win_console = 1;
            t->interactive = 1;
            t->color = 1;
            t->old_mode = mode;
            t->old_cp = GetConsoleOutputCP();
            SetConsoleOutputCP(CP_UTF8);
            return 1;
        }
    }
    term = getenv("TERM");
    if (env_is_on("KMK_TUI") ||
        (term && _stricmp(term, "dumb") != 0 &&
         (strstr(term, "xterm") || strstr(term, "msys") ||
          strstr(term, "cygwin") || strstr(term, "ansi") ||
          strstr(term, "screen") || strstr(term, "tmux") ||
          getenv("WT_SESSION") != NULL))) {
        t->interactive = 1;
        t->color = 1;
        return 1;
    }
    return 0;
}

static int env_int(const char *name, int fallback)
{
    char v[32];
    DWORD n = GetEnvironmentVariableA(name, v, sizeof(v));
    long x;
    char *end = NULL;
    if (n == 0 || n >= sizeof(v)) return fallback;
    x = strtol(v, &end, 10);
    if (end == v || (end && *end != '\0') || x < 5 || x > 1000) return fallback;
    return (int)x;
}

static void tui_get_size(TuiConsole *t, int *w, int *h)
{
    if (t->is_win_console) {
        CONSOLE_SCREEN_BUFFER_INFO ci;
        if (GetConsoleScreenBufferInfo(t->out, &ci)) {
            *w = ci.srWindow.Right - ci.srWindow.Left + 1;
            *h = ci.srWindow.Bottom - ci.srWindow.Top + 1;
            if (*w < 5) *w = 5;
            if (*h < 3) *h = 3;
            return;
        }
    }
    *w = env_int("KMK_COLS", env_int("COLUMNS", 100));
    *h = env_int("KMK_LINES", env_int("LINES", 32));
    if (*h < 8) *h = 8;
}

static int tui_interactive(Build *b, TuiConsole *t)
{
    unsigned frame_no = 0;
    static const char hide[] = "\x1b[?25l";
    static const char show[] = "\x1b[?25h";
    static const char clear_home[] = "\x1b[2J\x1b[H";
    kmk_write_stdout(clear_home, sizeof(clear_home) - 1);
    kmk_write_stdout(hide, sizeof(hide) - 1);
    for (;;) {
        int w, h, finished = 0;
        char *frame;
        tui_get_size(t, &w, &h);
        /* Leave one row spare so the final newline does not scroll the tree. */
        frame = build_frame(b, w, h > 1 ? h - 1 : h, 1, frame_no, &finished);
        {
            static const char home[] = "\x1b[H";
            static const char clear_below[] = "\x1b[0J";
            StrBuf out;
            sb_init(&out);
            sb_puts(&out, home);
            sb_puts(&out, frame);
            sb_puts(&out, clear_below);
            kmk_write_stdout(out.data, out.len);
            sb_free(&out);
        }
        free(frame);
        frame_no++;
        if (finished) break;
        {
            DWORD wait_ms = (DWORD)(b->refresh_ms > 0 ? b->refresh_ms : 100);
            /* Wake immediately for the final frame; otherwise sleep for the
               configured redraw interval (larger = slower, calmer TUI). */
            if (b->done_event)
                WaitForSingleObject(b->done_event, wait_ms);
            else
                Sleep(wait_ms);
        }
    }
    {
        const char *nl = t->is_win_console ? "\r\n" : "\n";
        kmk_write_stdout(show, sizeof(show) - 1);
        kmk_write_stdout(nl, strlen(nl));
    }
    if (t->is_win_console) {
        SetConsoleMode(t->out, t->old_mode);
        SetConsoleOutputCP(t->old_cp);
    }
    return 0;
}

int tui_run(Build *b)
{
    TuiConsole t;
    if (!detect_tui(&t)) return tui_plain(b);
    return tui_interactive(b, &t);
}
