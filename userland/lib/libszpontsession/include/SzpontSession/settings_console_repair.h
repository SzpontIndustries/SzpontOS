#ifndef SZPONT_SETTINGS_CONSOLE_REPAIR_H
#define SZPONT_SETTINGS_CONSOLE_REPAIR_H

#include <SzpontSession/settings_recovery.h>

static inline int settings_answer(const char *prompt, const char *choices) {
    for (;;) {
        fputs(prompt, stderr);
        fflush(stderr);
        int c = getchar();
        if (c == EOF || c == '\n') return 'c';
        int end = getchar();
        if (end != '\n') {
            while (end != EOF && end != '\n') end = getchar();
            if (end == EOF) return 'c';
            continue;
        }
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if (c && strchr(choices, c)) return c;
    }
}

static inline int settings_review(const settings_plan_t *p, settings_repair_t *repair) {
    memset(repair, 0, sizeof(*repair));
    memcpy(repair->magic, "SZPREP03", 8);
    repair->count = p->count;
    fputs(p->repairing ? "Interrupted repair: review changed versions again.\n" :
                         "Interrupted save: review the account files.\n", stderr);
    int restores = 0;
    for (int i = 0; i < p->count; ++i) {
        const settings_record_t *r = &p->files[i];
        settings_decision_t *d = &repair->items[i];
        *d = p->observed[i];
        enum settings_file_state state = p->states[r->index];
        fprintf(stderr, "[%d/%d] ", i + 1, p->count);
        for (const unsigned char *s = (const unsigned char *)r->path; *s; ++s) {
            if (*s < 32 || *s >= 127 || *s == '\\') fprintf(stderr, "\\x%02x", (unsigned)*s);
            else fputc(*s, stderr);
        }
        fprintf(stderr, " — %s\n  Current: ", state == SETTINGS_CHANGED ? "external change" :
                state == SETTINGS_BASE ? "already at original version" : "written by interrupted save");
        if (d->target.filesystem) fprintf(stderr, "%lu bytes, mode %04o", (unsigned long)d->size, (unsigned)d->mode);
        else fputs("absent", stderr);
        if (r->base.filesystem) fprintf(stderr, "; original: %lu bytes, mode %04o\n", (unsigned long)r->size, (unsigned)r->mode);
        else fputs("; originally absent\n", stderr);
        if (state == SETTINGS_BASE) continue;
        int c = settings_answer(r->base.filesystem ?
            "  [k]eep current state, [r]estore original, [c]ancel review: " :
            "  [k]eep current state, [r]emove newly created file, [c]ancel review: ", "krc");
        if (c == 'c') return 0;
        d->restore = c == 'r';
        restores += c == 'r';
    }
    fprintf(stderr, "Restore/remove: %d; keep: %d. This will finish the transaction.\n", restores, p->count - restores);
    return settings_answer("[a]pply this plan, [c]ancel (default): ", "ac") == 'a';
}

typedef struct {
    settings_journal_t *journal;
    const settings_plan_t *plan;
} settings_review_guard_t;

static inline int settings_review_valid(void *arg, const file_version_t *staged) {
    (void)staged;
    settings_review_guard_t *guard = (settings_review_guard_t *)arg;
    const settings_plan_t *p = guard->plan;
    for (int i = 0; i < p->count; ++i) {
        file_version_t parent;
        if (!settings_guard_target(p, i, &parent) || (p->files[i].index >= SETTINGS_COUNT &&
            !settings_matches(p->files[i].sibling, &p->siblings[i]))) return 0;
    }
    return settings_unchanged(guard->journal, p);
}

/* Re-review replaces the envelope, never nests it. The old journal remains
 * authoritative until a single guarded rename publishes all choices. */
static inline int settings_publish_review(settings_journal_t *j, const settings_plan_t *p,
                                          const settings_repair_t *repair) {
    size_t offset = p->repairing ? settings_repair_size(p->repair.magic) : 0;
    size_t inner = p->log.st.st_size - offset - (p->repairing ? 8 : 0);
    size_t len = sizeof(*repair) + inner;
    char *data = (char *)malloc(len + 8);
    if (!data) return 0;
    memcpy(data, repair, sizeof(*repair));
    memcpy(data + sizeof(*repair), p->log.bytes + offset, inner);
    uint64_t checksum = settings_hash(data, len);
    memcpy(data + len, &checksum, 8);
    settings_review_guard_t guard = {j, p};
    int ok = settings_replace_in(j->active, data, len + 8, 0600, &p->log.version, &j->version,
                                 settings_review_valid, &guard, &p->directory) && settings_sync(j->active);
    free(data);
    return ok;
}

/* Do not hold the writer lock across terminal input. Re-decode the journal
 * and compare the entire reviewed snapshot after reacquiring it. */
static inline void settings_console_repair(const char *home) {
    char dir[256];
    if (session_profile_path(home, dir, 0)) return;
    settings_plan_t *p = (settings_plan_t *)malloc(sizeof(*p));
    if (!p) { fputs("Cannot allocate settings review.\n", stderr); return; }
    settings_journal_t j;
    memset(&j, 0, sizeof(j));
    j.lock = -1;
    enum settings_result state = settings_begin(&j, dir, home, p);
    if (j.lock >= 0) close(j.lock);
    j.lock = -1;
    settings_repair_t repair;
    if (state == SETTINGS_ACTIVE && settings_needs_review(p) && settings_review(p, &repair)) {
        free(p->log.bytes);
        p->log.bytes = NULL;
        settings_plan_t *fresh = (settings_plan_t *)malloc(sizeof(*fresh));
        int ok = fresh && settings_begin(&j, dir, home, fresh) == SETTINGS_ACTIVE &&
                 settings_unchanged(&j, p) && fresh->count == p->count &&
                 !memcmp(p->states, fresh->states, sizeof(p->states)) &&
                 !memcmp(p->observed, fresh->observed, sizeof(p->observed)) &&
                 !memcmp(p->siblings, fresh->siblings, sizeof(p->siblings)) &&
                 settings_publish_review(&j, fresh, &repair);
        if (fresh) { free(fresh->log.bytes); free(fresh); }
        if (j.lock >= 0) close(j.lock);
        fputs(ok ? "Repair plan saved. Resuming recovery.\n" :
                   "Profile changed or plan could not be saved. Checking again.\n", stderr);
    }
    free(p->log.bytes);
    free(p);
}

#endif
