/* A restore plan keeps the pair IDs, including when the live paths are
 * redirected. The exact intent in .step divides the durable prefix from
 * the untouched suffix. Only this one entry may be between rename and unlink. */
#ifndef RM_TRASH_RESTORE_BATCH_H
#define RM_TRASH_RESTORE_BATCH_H

static int probe_restore(journal_t *j, trash_move_t *m, bool current, enum restore_state *state) {
    /* A single-entry recovery must be resolved with its original target. */
    strcpy(m->id, m->intent.id);
    int error = log_path(j, m);
    if (error) return error;
    struct stat st;
    if (!lstat(m->log.path, &st)) return EBUSY;
    if (errno != ENOENT) return errno;
    entry_t *dirs[] = {&m->parent, &m->trash.files, &m->trash.info};
    for (size_t i = 0; i < 3; ++i) {
        int fd = -1;
        error = pin_directory(dirs[i], &fd);
        if (fd >= 0 && close(fd) && !error) error = errno;
        if (error) return error;
    }
    return restore_step(j, m, current ? PROBE_CURRENT : PROBE_NEW, state);
}

static int plan_restores(journal_t *j, batch_t *b, const char *destination, bool preview,
                         bool skip_conflicts) {
    unsigned *hits = calloc(b->count, sizeof(*hits));
    if (!hits) return ENOMEM;
    restore_search_t search = {.requests = b->items, .count = b->count, .hits = hits};
    int error = find_pairs(&search);
    enum { READY, SKIP, INVALID } status[BATCH_MAX] = {0};
    entry_t folder = {0};
    int folder_error = destination ? restore_folder(destination, &folder) : 0;
    if (folder_error) report("inspect restore directory", destination, folder_error);
    for (size_t i = 0; i < b->count; ++i) {
        intent_t *in = &b->items[i];
        int problem = 0;
        const char *reason = NULL;
        enum restore_state state = PAYLOAD_PENDING;
        if (!*in->id) {
            problem = EINVAL;
            reason = "invalid ID";
        } else if (hits[i] != 1) {
            problem = hits[i] ? EEXIST : ENOENT;
            reason = hits[i] ? "ambiguous ID" : "missing or changed pair";
        } else if (folder_error) problem = folder_error;
        else {
            trash_move_t m = {0};
            memcpy(&m.intent, in, sizeof(*in));
            problem = plan_restore(j, &m, search.home, destination ? &folder : NULL);
            if (preview && destination && strcmp(in->path, m.intent.path) &&
                batch_line(in->id, i, "original", in->path)) error = EIO;
            memcpy(in, &m.intent, sizeof(*in));
            if (!problem) problem = batch_paths(in->path, j->dir.path, search.home);
            if (!problem) problem = probe_restore(j, &m, false, &state);
            if (state == NAME_OCCUPIED) reason = "target exists";
            if (problem == ENOENT && !in->parent.filesystem) reason = "original directory unavailable";
            if (problem == EBUSY) reason = "pending single restore";
        }
        if (problem) {
            status[i] = skip_conflicts && state == NAME_OCCUPIED ? SKIP : INVALID;
            fprintf(stderr, "rm: restore record %zu (%s): %s: %s\n", i + 1, in->id,
                    status[i] == SKIP ? "skipping" : "conflict",
                    reason ? reason : strerror(problem));
            if (!error && status[i] == INVALID) error = problem;
        }
    }
    /* Check the entire selection before filtering. Even a skipped name may
     * be an ancestor of another target, or hide a repeated approval. */
    for (size_t i = 0; i < b->count; ++i) {
        intent_t *in = &b->items[i];
        if (!*in->id) continue;
        unsigned reported = 0;
        for (size_t k = 0; k < i; ++k) {
            intent_t *prev = &b->items[k];
            bool duplicate = !strcmp(in->id, prev->id);
            if (!duplicate && (hits[i] != 1 || hits[k] != 1 || !restore_collision(in, prev))) continue;
            bool alias = identity(in->files, prev->files) && !strcmp(in->leaf, prev->leaf);
            bool nested = strcmp(in->path, prev->path) &&
                          (inside(in->path, prev->path) || inside(prev->path, in->path));
            bool skippable = skip_conflicts && !duplicate && !alias && !nested;
            /* Bound diagnostics even for thousands of identical records. */
            unsigned kind = duplicate ? 1 : alias ? 2 : nested ? 4 : 8;
            if (!(reported & kind)) {
                fprintf(stderr, "rm: restore records %zu and %zu: %s%s\n", k + 1, i + 1,
                        duplicate ? "duplicate ID" : alias ? "same Trash payload" :
                        nested ? "unsupported directory dependency" : "same target name",
                        skippable ? "; skipping both" : "");
                reported |= kind;
            }
            if (!skippable) {
                status[i] = status[k] = INVALID;
                if (!error) error = nested ? EINVAL : EEXIST;
            } else {
                if (status[i] == READY) status[i] = SKIP;
                if (status[k] == READY) status[k] = SKIP;
            }
        }
    }
    /* Only approved, independent entries belong to the durable plan. Replay
     * must never reconsider a skipped name if it subsequently becomes free. */
    size_t kept = 0;
    for (size_t i = 0; i < b->count; ++i) {
        intent_t *in = &b->items[i];
        if ((preview || status[i] != READY) && batch_line(*in->id ? in->id : "invalid", i,
                status[i] == INVALID ? "conflict" : status[i] == SKIP ? "skipped" : "restore",
                in->path)) error = EIO;
        if (status[i] != READY) continue;
        if (kept != i) memcpy(&b->items[kept], in, sizeof(*in));
        ++kept;
    }
    b->count = kept;
    free(hits);
    return error;
}

static int run_restore_batch(journal_t *j, batch_t *b, trash_move_t *plan, trash_move_t *step,
                             size_t index, enum recovery_action action) {
    if (action == ROLLBACK) {
        fprintf(stderr, "rm: restore operation %s can only be resumed\n", b->id);
        return EINVAL;
    }
    /* Recheck the entire uncommitted suffix before advancing even one step.
     * Earlier targets may already have been edited or moved by their owner. */
    int error = 0;
    for (size_t i = 0; i < b->count; ++i) {
        intent_t *in = &b->items[i];
        int problem = 0;
        enum restore_state observed = PAYLOAD_PENDING;
        if (i >= index) {
            trash_move_t m = {0};
            memcpy(&m.intent, in, sizeof(*in));
            problem = reopen_move(&m);
            if (!problem) problem = probe_restore(j, &m, i == index, &observed);
        }
        if (problem) {
            report("resume Trash restore", in->id, problem);
            error = problem;
        }
        if (action == LIST || problem) {
            const char *state = problem ? "restore conflict" :
                                i < index || observed == RECORD_REMOVED ? "restored" :
                                observed == CLEANUP_PENDING ? "restored; metadata pending" :
                                i == index ? "restoring" : "restore pending";
            if (batch_line(b->id, i, state, in->path)) return EIO;
        }
    }
    if (error || action == LIST) return error;
    for (size_t i = index; i < b->count; ++i) {
        error = verify(&plan->log);
        if (!error) error = verify(&step->log);
        if (!error && i > index) {
            entry_t log = step->log;
            memset(step, 0, sizeof(*step));
            step->log = log;
            memcpy(&step->intent, &b->items[i], sizeof(step->intent));
            error = save_intent(j, step);
        }
        if (!error) error = reopen_move(step);
        if (!error) error = finish_restore(j, step, false, true);
        if (error) {
            report("restore Trash entry", b->items[i].id, error);
            batch_line(b->id, i, "restore interrupted", b->items[i].path);
            return error;
        }
        if (verbose && batch_line(b->id, i, "restored", step->intent.path)) return EIO;
    }
    error = update_log(j, plan, NULL);
    return error ? error : update_log(j, step, NULL);
}

static int trash_restore_batch(const char *file, const char *destination, bool preview,
                               bool skip_conflicts) {
    batch_t *b = calloc(1, sizeof(*b) + BATCH_MAX * sizeof(intent_t));
    journal_t j = {.fd = -1};
    trash_move_t plan = {0}, step = {0};
    int error = b ? read_batch(b, NULL, file) : ENOMEM;
    if (!error && b->count) {
        error = open_journal(&j, NULL, false);
        if (error == ENOENT && j.fd < 0) error = 0;
        if (!error) error = plan_restores(&j, b, destination, preview, skip_conflicts);
    }
    if (!error && b->count && !preview) {
        if (j.fd < 0) error = open_journal(&j, NULL, true);
        unsigned long key;
        if (!error && getentropy(&key, sizeof(key))) error = errno;
        if (!error) {
            snprintf(b->id, sizeof(b->id), "%016lx", key);
            b->checksum = strtoul(b->id, NULL, 16);
            for (size_t i = 0; i < b->count; ++i) {
                intent_t *in = &b->items[i];
                in->checksum = intent_checksum(in);
                b->checksum = (b->checksum ^ in->checksum) * 1099511628211UL;
            }
            error = publish_batch(&j, b, &plan, &step);
        }
        if (!error) {
            fprintf(stderr, "rm: Trash restore %s (%lu entries)\n", b->id, b->count);
            error = run_restore_batch(&j, b, &plan, &step, 0, RESUME);
        }
        if (error && plan.log.version.filesystem)
            fprintf(stderr, "rm: retry with rm --trash-resume %s\n", b->id);
    }
    if (j.fd >= 0 && close(j.fd) && !error) error = errno;
    free(b);
    if (error) report("process Trash restore list", file, error);
    return error || fflush(stdout) || ferror(stdout);
}

#endif
