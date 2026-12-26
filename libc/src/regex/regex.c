/* SzpontOS libc - BRE/ERE compiler and ordered Thompson machine. */
#include <regex.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <wctype.h>

/* Relative branches let interval expansion copy an entire subexpression. */
enum opcode {
    CHAR, ANY, SET, NEGSET, BOL, EOL, WORD_START, WORD_END, BOUNDARY, NONBOUNDARY,
    OPEN, CLOSE, REF, FORK, LOOP, JUMP, ACCEPT
};
typedef struct { enum opcode op; int arg; } instruction;
typedef struct { int lo, hi; wctype_t type; bool last; } member;
typedef struct {
    instruction *code;
    member *sets;
    int count, capacity, used, setcap, flags, refs;
} program;
typedef struct {
    program *r;
    const char *p, *end;
    int groups, closed;
    bool ere;
} parser;

enum { MAX_CODE = 65536, MAX_DEPTH = 128, MAX_REPEAT = 32767 };

/* Invalid bytes are distinct non-scalars; always advance, never read past
 * REG_STARTEND, and keep all externally visible offsets in bytes. */
static int decode(const char **cursor, const char *end) {
    const unsigned char *s = (const unsigned char *)*cursor;
    int c = *s++;
    ++*cursor;
    if (c < 128) return c;
    int n = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
    int bad = 0x110000 + c;
    if (c < 0xc2 || c > 0xf4 || end - *cursor < n) return bad;
    c &= 0x7f >> (n + 1);
    for (int i = 0; i < n; ++i) {
        if ((s[i] & 0xc0) != 0x80) return bad;
        c = (c << 6) | (s[i] & 63);
    }
    if ((n == 2 && c < 0x800) || (n == 3 && c < 0x10000) ||
        (c >= 0xd800 && c <= 0xdfff) || c > 0x10ffff) return bad;
    *cursor += n;
    return c;
}

static bool reserve(program *r, int extra) {
    if (extra > MAX_CODE - r->count) return false;
    if (r->count + extra <= r->capacity) return true;
    int n = r->capacity ? r->capacity : 16;
    while (n < r->count + extra) n *= 2;
    instruction *v = realloc(r->code, n * sizeof(*v));
    if (!v) return false;
    r->code = v;
    r->capacity = n;
    return true;
}

static int emit(program *r, enum opcode op, int arg) {
    if (!reserve(r, 1)) return REG_ESPACE;
    r->code[r->count++] = (instruction){op, arg};
    return 0;
}

static int element(parser *p, member *m) {
    const char *s = p->p;
    if (!*s) return REG_EBRACK;
    if (*s == '[' && (s[1] == ':' || s[1] == '=' || s[1] == '.')) {
        char delim = s[1];
        s += 2;
        const char *q = s;
        while (*q && !(q[0] == delim && q[1] == ']')) ++q;
        if (!*q) return REG_EBRACK;
        if (delim == ':') {
            char name[16];
            if (q - s >= (int)sizeof(name)) return REG_ECTYPE;
            memcpy(name, s, q - s);
            name[q - s] = 0;
            if (!(m->type = wctype(name))) return REG_ECTYPE;
        } else {
            if (q == s) return REG_ECOLLATE;
            m->lo = m->hi = decode(&s, q);
            if (s != q) return REG_ECOLLATE;
        }
        p->p = q + 2;
    } else {
        m->lo = m->hi = decode(&p->p, p->end);
    }
    return 0;
}

static int bracket(parser *p) {
    program *r = p->r;
    bool neg = *p->p == '^';
    p->p += neg;
    int start = r->used;
    do {
        member m = {0};
        int error = element(p, &m);
        if (error) return error;
        if (*p->p == '-' && p->p[1] != ']') {
            ++p->p;
            member upper = {0};
            error = element(p, &upper);
            if (error) return error;
            if (m.type || upper.type || m.lo > upper.lo) return REG_ERANGE;
            m.hi = upper.lo;
            if (*p->p == '-' && p->p[1] != ']') return REG_ERANGE;
        }
        if (r->used == r->setcap) {
            if (r->used == MAX_CODE) return REG_ESPACE;
            int cap = r->setcap ? 2 * r->setcap : 8;
            member *v = realloc(r->sets, cap * sizeof(*v));
            if (!v) return REG_ESPACE;
            r->sets = v;
            r->setcap = cap;
        }
        r->sets[r->used++] = m;
    } while (*p->p != ']');
    ++p->p;
    r->sets[r->used - 1].last = true;
    return emit(r, neg ? NEGSET : SET, start);
}

/* Operators which require a backslash in basic syntax. */
static bool special(const parser *p, char c) {
    return p->ere ? *p->p == c : p->p[0] == '\\' && p->p[1] == c;
}

static bool quantifier(const parser *p) {
    return *p->p == '*' || special(p, '+') || special(p, '?') || special(p, '{');
}

static int number(parser *p) {
    int value = 0;
    if (*p->p < '0' || *p->p > '9') return -1;
    do {
        value = value * 10 + *p->p++ - '0';
        if (value > MAX_REPEAT) return -1;
    } while (*p->p >= '0' && *p->p <= '9');
    return value;
}

static int repeat(parser *p, int start) {
    program *r = p->r;
    if (!p->ere && *p->p != '*') ++p->p;
    char op = *p->p++;
    int min = op == '+', max = op == '?' ? 1 : -1;
    if (op == '{') {
        min = max = number(p);
        if (min < 0) return *p->p ? REG_BADBR : REG_EBRACE;
        if (*p->p == ',') {
            ++p->p;
            max = -1;
            if (!special(p, '}')) {
                max = number(p);
                if (max < min) return *p->p ? REG_BADBR : REG_EBRACE;
            }
        }
        if (!special(p, '}')) return *p->p ? REG_BADBR : REG_EBRACE;
        p->p += p->ere ? 1 : 2;
    }
    if (quantifier(p)) return REG_BADRPT;
    int len = r->count - start;
    if (!max) {
        r->count = start;
        return 0;
    }
    int copies = max < 0 ? (min ? min : 1) : max;
    int optional = copies - min;
    if (!len) return 0;
    if (copies > MAX_CODE / len || !reserve(r, (copies - 1) * len + optional + (max < 0)))
        return REG_ESPACE;
    if (!min) memmove(r->code + start + 1, r->code + start, len * sizeof(instruction));
    r->count = start;
    int end = start + copies * len + optional + (max < 0);
    for (int i = 0; i < copies; ++i) {
        if (i >= min) {
            r->code[r->count] = (instruction){FORK, end - r->count};
            ++r->count;
        }
        if (i) memcpy(r->code + r->count, r->code + start + (!min), len * sizeof(instruction));
        r->count += len;
    }
    if (max < 0) return emit(r, LOOP, -len);
    return 0;
}

static int expression(parser *p, int depth);

static int atom(parser *p, int depth, bool first) {
    program *r = p->r;
    if (special(p, '(')) {
        if (depth == MAX_DEPTH) return REG_ESPACE;
        p->p += p->ere ? 1 : 2;
        int id = ++p->groups;
        int error = emit(r, OPEN, id);
        if (!error) error = expression(p, depth + 1);
        if (error) return error;
        if (!special(p, ')')) return REG_EPAREN;
        p->p += p->ere ? 1 : 2;
        if (id <= 9) p->closed |= 1 << id;
        return emit(r, CLOSE, id);
    }
    if (quantifier(p) && !(!p->ere && first && *p->p == '*')) return REG_BADRPT;
    int c = decode(&p->p, p->end);
    if (c == '[') return bracket(p);
    if (c == '.') return emit(r, ANY, 0);
    if (c == '^' && (p->ere || first)) return emit(r, BOL, 0);
    if (c == '$' && (p->ere || !*p->p || special(p, ')') || special(p, '|'))) return emit(r, EOL, 0);
    if (c == '\\') {
        if (!*p->p) return REG_EESCAPE;
        c = decode(&p->p, p->end);
        if (c >= '1' && c <= '9') {
            int id = c - '0';
            if (!(p->closed & (1 << id))) return REG_ESUBREG;
            if (id > r->refs) r->refs = id;
            return emit(r, REF, id);
        }
        if (c == '<') return emit(r, WORD_START, 0);
        if (c == '>') return emit(r, WORD_END, 0);
        if (c == 'b') return emit(r, BOUNDARY, 0);
        if (c == 'B') return emit(r, NONBOUNDARY, 0);
        if (c == 'w' || c == 'W' || c == 's' || c == 'S') {
            const char *s = c == 'w' ? "_[:alnum:]]" : c == 'W' ? "^_[:alnum:]]" :
                            c == 's' ? "[:space:]]" : "^[:space:]]";
            parser sub = {.r = r, .p = s, .end = s + strlen(s)};
            return bracket(&sub);
        }
    }
    return emit(r, CHAR, c);
}

static int expression(parser *p, int depth) {
    program *r = p->r;
    int jumps = -1;
    for (;;) {
        int branch = r->count;
        if (emit(r, JUMP, 1)) return REG_ESPACE;
        bool first = true;
        while (*p->p && !special(p, ')') && !special(p, '|')) {
            int start = r->count;
            int error = atom(p, depth, first);
            if (error) return error;
            if (quantifier(p)) {
                enum opcode op = r->code[start].op;
                if (op >= BOL && op <= NONBOUNDARY) return REG_BADRPT;
                error = repeat(p, start);
                if (error) return error;
            }
            first = false;
        }
        if (!special(p, '|')) break;
        p->p += p->ere ? 1 : 2;
        if (emit(r, JUMP, jumps)) return REG_ESPACE;
        jumps = r->count - 1;
        r->code[branch] = (instruction){FORK, r->count - branch};
    }
    while (jumps >= 0) {
        int prev = r->code[jumps].arg;
        r->code[jumps].arg = r->count - jumps;
        jumps = prev;
    }
    return 0;
}

void regfree(regex_t *preg) {
    if (!preg || !preg->re_g) return;
    program *r = preg->re_g;
    free(r->code);
    free(r->sets);
    free(r);
    *preg = (regex_t){0};
}

int regcomp(regex_t *preg, const char *pattern, int flags) {
    if (!preg) return REG_BADPAT;
    *preg = (regex_t){0};
    if (!pattern || (flags & ~(REG_ICASE | REG_EXTENDED | REG_NEWLINE | REG_NOSUB))) return REG_BADPAT;
    program *r = calloc(1, sizeof(*r));
    if (!r) return REG_ESPACE;
    preg->re_g = r;
    r->flags = flags;
    parser p = {.r = r, .p = pattern, .end = pattern + strlen(pattern), .ere = flags & REG_EXTENDED};
    int error = expression(&p, 0);
    if (!error && *p.p) error = REG_EPAREN;
    if (!error) error = emit(r, ACCEPT, 0);
    if (error) regfree(preg);
    else preg->re_nsub = p.groups;
    return error;
}

static bool equal(int a, int b, bool icase) {
    return a == b || (icase && towlower(a) == towlower(b));
}

static bool contains(const member *m, int c, bool icase) {
    do {
        if (m->type) {
            if (iswctype(c, m->type) || (icase && (iswctype(towlower(c), m->type) ||
                                                   iswctype(towupper(c), m->type)))) return true;
        } else {
            if (c >= m->lo && c <= m->hi) return true;
            if (icase) {
                int lower = towlower(c), upper = towupper(c);
                if ((lower >= m->lo && lower <= m->hi) || (upper >= m->lo && upper <= m->hi)) return true;
            }
        }
    } while (!(m++)->last);
    return false;
}

static bool word(int c) {
    return c >= 0 && (c == '_' || iswalnum(c));
}

/* The active lists contain byte offsets, never pointers into reallocatable
 * storage. Only backreferences make future transitions depend on captures. */
typedef struct {
    int pc, link;
    regoff_t refpos;
    regmatch_t match[];
} state;
typedef struct { char *data; int count, capacity; } list;
typedef struct { size_t generation; int head; } visit;

static state *item(list *l, int i, size_t stride) {
    return (state *)(l->data + i * stride);
}

static bool push(list *l, const state *s, size_t stride) {
    if (l->count == l->capacity) {
        int n = l->capacity ? 2 * l->capacity : 4;
        if ((size_t)n > (8 * 1024 * 1024) / stride) return false;
        char *data = realloc(l->data, n * stride);
        if (!data) return false;
        l->capacity = n;
        l->data = data;
    }
    memcpy(item(l, l->count++, stride), s, stride);
    return true;
}

/* With the same overall span, earlier parenthesized subexpressions take
 * precedence. An empty participating group outranks an unmatched group. */
static bool preferred(const state *s, const state *old, size_t slots) {
    if (s->match[0].rm_so != old->match[0].rm_so)
        return s->match[0].rm_so < old->match[0].rm_so;
    for (size_t i = 1; i < slots; ++i) {
        regmatch_t a = s->match[i], b = old->match[i];
        if (a.rm_so < 0 || b.rm_so < 0) {
            if (a.rm_so != b.rm_so) return a.rm_so >= 0;
        } else if (a.rm_so != b.rm_so) return a.rm_so < b.rm_so;
        else if (a.rm_eo != b.rm_eo) return a.rm_eo > b.rm_eo;
    }
    return false;
}

int regexec(const regex_t *preg, const char *text, size_t nmatch, regmatch_t pmatch[], int flags) {
    if (!preg || !preg->re_g || !text || (flags & ~(REG_NOTBOL | REG_NOTEOL | REG_STARTEND)))
        return REG_BADPAT;
    const program *r = preg->re_g;
    regoff_t pos = 0, end;
    if (flags & REG_STARTEND) {
        if (!pmatch || pmatch[0].rm_so < 0 || pmatch[0].rm_eo < pmatch[0].rm_so) return REG_BADPAT;
        pos = pmatch[0].rm_so;
        end = pmatch[0].rm_eo;
    } else end = strlen(text);
    if (r->flags & REG_NOSUB) nmatch = 0;
    if (nmatch && !pmatch) return REG_BADPAT;
    bool icase = r->flags & REG_ICASE, newline = r->flags & REG_NEWLINE;
    size_t slots = nmatch > preg->re_nsub + 1 ? preg->re_nsub + 1 : nmatch;
    if (slots < (size_t)r->refs + 1) slots = r->refs + 1;
    size_t stride = sizeof(state) + slots * sizeof(regmatch_t);
    state *s = malloc(stride);
    visit *seen = calloc(r->count, sizeof(*seen));
    list current = {0}, next = {0}, pending = {0}, history = {0};
    int result = REG_ESPACE;
    if (!s || !seen) goto done;
    regoff_t best = -1;
    int prev = -1;
    if (pos) {
        regoff_t i = pos - 1;
        while (i && pos - i < 4 && (text[i] & 0xc0) == 0x80) --i;
        const char *q = text + i;
        prev = decode(&q, text + end);
        if (q > text + pos) pos = q - text;
    }
    /* Backreferences can generate many distinct histories at one pc. Bound
     * their aggregate work independently of ordinary linear NFA scans. */
    size_t budget = 16000000;
    for (;;) {
        const char *q = text + pos;
        int c = pos < end ? decode(&q, text + end) : -1;
        history.count = 0;
        /* Earlier starts precede later ones. Exhaust each epsilon closure in
         * branch order before processing the next seed, including a fresh
         * unanchored start. Never replace an equal-length preferred path. */
        for (int seed = 0; seed <= current.count; ++seed) {
            if (seed < current.count) {
                memcpy(s, item(&current, seed, stride), stride);
                if (best >= 0 && s->match[0].rm_so > best) break;
            } else {
                if (best >= 0) break;
                memset(s, 0, sizeof(*s));
                memset(s->match, -1, slots * sizeof(regmatch_t));
                s->match[0].rm_so = pos;
            }
            for (;;) {
                visit *v = &seen[s->pc];
                if (v->generation != (size_t)pos + 1) {
                    v->generation = (size_t)pos + 1;
                    v->head = -1;
                } else if (slots == 1) goto resume;
                /* At ACCEPT even backreferences no longer affect the future. */
                if (slots > 1 && (!r->refs || r->code[s->pc].op == ACCEPT)) {
                    if (v->head < 0) {
                        v->head = history.count;
                        if (!push(&history, s, stride)) goto done;
                    } else {
                        state *old = item(&history, v->head, stride);
                        if (!preferred(s, old, slots)) goto resume;
                        if (!budget--) goto done;
                        memcpy(old, s, stride);
                    }
                } else if (r->refs) {
                    if (!budget--) goto done;
                    for (int i = v->head; i >= 0;) {
                        if (!budget--) goto done;
                        state *old = item(&history, i, stride);
                        if (old->refpos == s->refpos && !memcmp(old->match + 1, s->match + 1,
                                                               r->refs * sizeof(regmatch_t))) goto resume;
                        i = old->link;
                    }
                    s->link = v->head;
                    v->head = history.count;
                    if (!push(&history, s, stride)) goto done;
                }
                instruction ins = r->code[s->pc];
                int arg = ins.arg;
                switch (ins.op) {
                case JUMP:
                    s->pc += arg;
                    continue;
                case FORK:
                case LOOP:
                    if (!push(&pending, s, stride)) goto done;
                    item(&pending, pending.count - 1, stride)->pc += ins.op == FORK ? arg : 1;
                    s->pc += ins.op == FORK ? 1 : arg;
                    continue;
                case OPEN:
                case CLOSE:
                    if ((size_t)arg < slots) {
                        if (ins.op == OPEN) s->match[arg] = (regmatch_t){pos, -1};
                        else s->match[arg].rm_eo = pos;
                    }
                    break;
                case BOL:
                    if (!((!pos && !(flags & REG_NOTBOL)) || (newline && prev == '\n'))) goto resume;
                    break;
                case EOL:
                    if (!((pos == end && !(flags & REG_NOTEOL)) || (newline && c == '\n'))) goto resume;
                    break;
                case WORD_START:
                    if (word(prev) || !word(c)) goto resume;
                    break;
                case WORD_END:
                    if (!word(prev) || word(c)) goto resume;
                    break;
                case BOUNDARY:
                case NONBOUNDARY:
                    if ((word(prev) != word(c)) != (ins.op == BOUNDARY)) goto resume;
                    break;
                case REF: {
                    regmatch_t group = s->match[arg];
                    if (group.rm_eo < 0) goto resume;
                    if (group.rm_so == group.rm_eo) break;
                    const char *from = text + group.rm_so + s->refpos;
                    if (c < 0 || !equal(c, decode(&from, text + group.rm_eo), icase)) goto resume;
                    if (from == text + group.rm_eo) {
                        s->refpos = 0;
                        ++s->pc;
                    } else s->refpos = from - (text + group.rm_so);
                    if (!push(&next, s, stride)) goto done;
                    goto resume;
                }
                case CHAR:
                case ANY:
                case SET:
                case NEGSET:
                    if (c < 0 || (newline && c == '\n' && (ins.op == ANY || ins.op == NEGSET))) goto resume;
                    if (ins.op == CHAR && !equal(c, arg, icase)) goto resume;
                    if ((ins.op == SET || ins.op == NEGSET) &&
                        contains(r->sets + arg, c, icase) != (ins.op == SET)) goto resume;
                    ++s->pc;
                    if (!push(&next, s, stride)) goto done;
                    goto resume;
                case ACCEPT:
                    if (!nmatch) {
                        result = 0;
                        goto done;
                    }
                    best = s->match[0].rm_so;
                    s->match[0].rm_eo = pos;
                    memcpy(pmatch, s->match, (nmatch < slots ? nmatch : slots) * sizeof(*pmatch));
                    for (size_t i = slots; i < nmatch; ++i) pmatch[i] = (regmatch_t){-1, -1};
                    goto resume;
                }
                ++s->pc;
                continue;
            resume:
                if (!pending.count) break;
                memcpy(s, item(&pending, --pending.count, stride), stride);
            }
        }
        if (pos == end || (best >= 0 && !next.count)) break;
        prev = c;
        pos = q - text;
        list tmp = current;
        current = next;
        next = tmp;
        next.count = 0;
    }
    result = best >= 0 ? 0 : REG_NOMATCH;
done:
    free(current.data);
    free(next.data);
    free(pending.data);
    free(history.data);
    free(seen);
    free(s);
    return result;
}

size_t regerror(int code, const regex_t *preg, char *buf, size_t size) {
    (void)preg;
    static const char *const messages[] = {
        "Success", "No match", "Invalid regular expression", "Invalid collating element",
        "Invalid character class", "Trailing backslash", "Invalid backreference",
        "Unmatched bracket", "Unmatched parenthesis", "Unmatched brace",
        "Invalid repetition count", "Invalid character range", "Regex memory or complexity limit exceeded",
        "Invalid repetition operator"
    };
    const char *msg = (unsigned)code < sizeof(messages) / sizeof(*messages) ? messages[code] : "Unknown regex error";
    size_t len = strlen(msg);
    if (buf && size) {
        size_t copy = len < size ? len : size - 1;
        memcpy(buf, msg, copy);
        buf[copy] = 0;
    }
    return len + 1;
}
