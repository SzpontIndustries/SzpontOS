/* SzpontOS - bounded, restartable NUL collections for rm --trash.
 * The immutable plan and a single replaceable intent share the Trash lock.
 * Advancing the intent commits the preceding prefix, after both barriers. */
#ifndef RM_TRASH_BATCH_H
#define RM_TRASH_BATCH_H

enum { BATCH_MAX = 4096, BATCH_BYTES = 512 * 1024, BATCH_FORMAT = 3 };

typedef struct {
    unsigned long count, checksum;
    char id[17];
    intent_t items[];
} batch_t;

static int batch_line(const char *id, size_t index, const char *status, const char *path) {
    char quoted[PATH_CAP * 4 + 1], *out = quoted;
    static const char hex[] = "0123456789ABCDEF";
    while (*path) {
        unsigned char c = *path++;
        if (c < 32 || c == 127 || c == '\\' || c == '\'') {
            *out++ = '\\'; *out++ = 'x';
            *out++ = hex[c >> 4]; *out++ = hex[c & 15];
        } else *out++ = c;
    }
    *out = 0;
    return printf("%s  %zu  %s  '%s'\n", id, index + 1, status, quoted) < 0 ? EIO : 0;
}

static int batch_paths(const char *path, const char *journal, const char *home) {
    char token[64];
    snprintf(token, sizeof(token), "/tmp/.szponter-boot-%u", (unsigned)geteuid());
    if (!canonical(path) || !path[1] || reserved(path) || inside(token, path) ||
        inside(path, journal) || inside(journal, path) || inside(path, home) || inside(home, path))
        return EINVAL;
    return 0;
}

static int batch_home(char *home) {
    char data[PATH_CAP];
    int error = xdg_path(data, "XDG_DATA_HOME", ".local/share");
    return error ? error : join_path(home, data, "Trash");
}

static int add_document(batch_t *b, entry_t *parents, const char *arg,
                        const char *journal, const char *home) {
    if (b->count == BATCH_MAX) return E2BIG;
    if (!*arg || !strncmp(arg, "../", 3) || strstr(arg, "/../")) return EINVAL;
    entry_t src = {0}, *parent = &parents[b->count];
    if (inspect_operand(arg, &src, parent)) return EINVAL;
    normalize(src.path);
    normalize(parent->path);
    int error = batch_paths(src.path, journal, home);
    if (!error && src.directory) {
        char cwd[PATH_CAP];
        if (!getcwd(cwd, sizeof(cwd))) return errno;
        if (inside(cwd, src.path)) return EINVAL;
    }
    if (!error) error = verify_chain(&src);
    if (!error && access(parent->path, W_OK | X_OK)) error = errno;
    if (error) return error;
    for (size_t i = 0; i < b->count; ++i) {
        const char *other = b->items[i].path;
        if (inside(other, src.path) || inside(src.path, other)) return EINVAL;
    }
    intent_t *in = &b->items[b->count++];
    in->format = BATCH_FORMAT;
    strcpy(in->path, src.path);
    in->source = src.version;
    in->directory = src.directory;
    return 0;
}

static int read_batch(batch_t *b, entry_t *parents, const char *file) {
    char state[PATH_CAP], journal[PATH_CAP], home[PATH_CAP];
    int error = xdg_path(state, "XDG_STATE_HOME", ".local/state");
    if (!error) error = join_path(journal, state, "szponter");
    if (!error) error = batch_home(home);
    if (error) return error;
    bool pipe = !strcmp(file, "-");
    int fd = pipe ? STDIN_FILENO : open(file, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return errno;
    file_version_t before, after;
    struct stat st;
    if (fstat(fd, &st)) error = errno;
    bool regular = !error && S_ISREG(st.st_mode);
    if (regular && fversion(fd, &before)) error = errno;
    char buf[4096], path[PATH_CAP];
    size_t len = 0, total = 0;
    while (!error) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            if (n < 0) error = errno;
            else if (len && !parents && b->count < BATCH_MAX) {
                /* An unterminated final ID is invalid even if all 16 digits arrived. */
                ++b->count;
            } else if (len) error = EINVAL;
            break;
        }
        for (ssize_t i = 0; i < n && !error; ++i) {
            if (++total > BATCH_BYTES) error = E2BIG;
            else if (!buf[i]) {
                path[len] = 0;
                if (parents) error = add_document(b, parents, path, journal, home);
                else if (b->count == BATCH_MAX) error = E2BIG;
                else {
                    /* Keep malformed slots so preview can diagnose later records too. */
                    if (valid_id(path)) strcpy(b->items[b->count].id, path);
                    ++b->count;
                }
                len = 0;
            } else if (len == PATH_CAP - 1) {
                /* Oversized IDs are invalid; drain through NUL for further diagnostics. */
                if (parents) error = ENAMETOOLONG;
            }
            else path[len++] = buf[i];
        }
    }
    if (!error && regular && fversion(fd, &after)) error = errno;
    if (!error && regular && !same(&before, &after)) error = EAGAIN;
    if (!pipe && close(fd) && !error) error = errno;
    if (error) fprintf(stderr, "rm: invalid NUL list at record %lu\n", b->count + 1);
    return error;
}

static int verify_batch(batch_t *b, entry_t *parents) {
    for (size_t i = 0; i < b->count; ++i) {
        entry_t src = {.version = b->items[i].source, .parent = &parents[i]};
        strcpy(src.path, b->items[i].path);
        int error = verify_chain(&src);
        if (error) return error;
    }
    return 0;
}

static int plan_batch(batch_t *b, entry_t *parents, journal_t *j) {
    for (size_t i = 1; i < b->count; ++i) parents[i - 1].next = &parents[i];
    entry_t src = {.parent = parents};
    strcpy(src.path, b->items[0].path);
    int error = open_journal(j, &src, true);
    if (error) return error;
    entry_t tmp = {0};
    strcpy(tmp.path, "/tmp");
    unsigned suffix[BATCH_MAX];
    for (size_t i = 0; i < b->count; ++i) {
        intent_t *in = &b->items[i];
        error = check_boot(in, &tmp);
        if (error) return error;
        trash_t t = {0};
        src.version = in->source;
        strcpy(src.path, in->path);
        /* select_trash starts volume lookup at this document's parent;
         * include every parent when accounting for mkdir during setup. */
        entry_t head = parents[i];
        head.next = parents;
        src.parent = &head;
        error = select_trash(&t, &src);
        if (error) return error;
        in->root = t.root.version;
        in->files = t.files.version;
        in->info = t.info.version;
        in->shared = !!*t.shared;
        strcpy(in->volume, t.volume);
        const char *name = strrchr(src.path, '/') + 1;
        unsigned next = 0;
        /* Collections from several folders often repeat the same basename.
         * Skip candidates already probed for that name on this volume. */
        for (size_t k = i; k; --k) {
            intent_t *prev = &b->items[k - 1];
            if (identity(prev->files, in->files) && !strcmp(strrchr(prev->path, '/') + 1, name)) {
                next = suffix[k - 1];
                break;
            }
        }
        for (;;) {
            entry_t record = {0};
            char dst[PATH_CAP];
            error = reserve_candidate(&t, name, dst, &record, &next);
            if (error) return error;
            strcpy(in->leaf, strrchr(dst, '/') + 1);
            size_t k = 0;
            for (; k < i; ++k)
                if (identity(b->items[k].files, in->files) && !strcmp(b->items[k].leaf, in->leaf)) break;
            if (k == i) break;
        }
        suffix[i] = next;
    }
    for (size_t i = 0; i < b->count; ++i) {
        if (!strcmp(parents[i].path, tmp.path)) parents[i].version.changes += tmp.version.changes;
        intent_t *in = &b->items[i];
        in->parent = parents[i].version;
        /* Each preceding cross-directory rename increments the old parent once. */
        for (size_t k = 0; k < i; ++k)
            if (identity(in->parent, b->items[k].parent)) ++in->parent.changes;
        strcpy(in->id, b->id);
        in->checksum = intent_checksum(in);
        b->checksum = (b->checksum ^ in->checksum) * 1099511628211UL;
    }
    return verify_batch(b, parents);
}

static int batch_names(journal_t *j, const char *id, trash_move_t *plan, trash_move_t *step) {
    char name[40];
    snprintf(name, sizeof(name), "batch-%s.plan", id);
    int error = join_path(plan->log.path, j->dir.path, name);
    snprintf(name, sizeof(name), "batch-%s.step", id);
    return error ? error : join_path(step->log.path, j->dir.path, name);
}

static int save_batch(journal_t *j, trash_move_t *plan, batch_t *b) {
    entry_t temp = {0};
    char name[40];
    snprintf(name, sizeof(name), ".batch-%s.tmp", b->id);
    int error = join_path(temp.path, j->dir.path, name);
    if (error) return error;
    int fd = open(temp.path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) return errno;
    error = private_file(fd, 0);
    if (!error) error = transfer_bytes(fd, b, sizeof(*b) + b->count * sizeof(intent_t), true);
    if (!error && fsync(fd)) error = errno;
    if (fversion(fd, &temp.version) && !error) error = errno;
    if (close(fd) && !error) error = errno;
    if (!error) error = update_log(j, plan, &temp);
    if (error && temp.version.filesystem) szpont_publish_file(temp.path, NULL, 0, &temp.version, NULL);
    return error;
}

static int read_private(entry_t *log, void *out, size_t size) {
    int fd = open(log->path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return errno;
    int error = private_file(fd, size);
    if (!error && fversion(fd, &log->version)) error = errno;
    if (!error) error = transfer_bytes(fd, out, size, false);
    if (close(fd) && !error) error = errno;
    return error ? error : verify(log);
}

static bool restore_collision(const intent_t *a, const intent_t *b) {
    return !strcmp(a->id, b->id) || inside(a->path, b->path) || inside(b->path, a->path) ||
           (identity(a->parent, b->parent) && !strcmp(strrchr(a->path, '/'), strrchr(b->path, '/'))) ||
           (identity(a->files, b->files) && !strcmp(a->leaf, b->leaf));
}

static int load_batch(journal_t *j, const char *id, trash_move_t *plan, trash_move_t *step,
                      batch_t **result, size_t *index) {
    int error = batch_names(j, id, plan, step);
    if (error) return error;
    struct stat st;
    if (lstat(plan->log.path, &st)) return errno;
    if (!S_ISREG(st.st_mode) || st.st_size < (off_t)sizeof(batch_t) ||
        st.st_size > (off_t)(sizeof(batch_t) + BATCH_MAX * sizeof(intent_t))) return EINVAL;
    batch_t *b = *result = malloc(st.st_size);
    if (!b) return ENOMEM;
    error = read_private(&plan->log, b, st.st_size);
    if (error) return error;
    if (!b->count || b->count > BATCH_MAX || memcmp(id, b->id, 17) ||
        sizeof(*b) + b->count * sizeof(intent_t) != (size_t)st.st_size) return EINVAL;
    char home[PATH_CAP];
    error = batch_home(home);
    if (error) return error;
    bool restore = b->items[0].format == 2;
    unsigned long sum = restore ? strtoul(id, NULL, 16) : 0;
    for (size_t i = 0; i < b->count; ++i) {
        intent_t *in = &b->items[i];
        if (in->format != (restore ? 2 : BATCH_FORMAT) || in->checksum != intent_checksum(in) ||
            (restore ? in->id[16] || !valid_id(in->id) : memcmp(in->id, id, 17)) ||
            batch_paths(in->path, j->dir.path, home) || (*in->volume && !canonical(in->volume)) ||
            !memchr(in->leaf, 0, NAME_CAP) || !*in->leaf || dot(in->leaf) || strchr(in->leaf, '/') ||
            (restore ? in->metadata.filesystem != in->source.filesystem : !!in->metadata.filesystem) ||
            !in->source.filesystem || in->source.filesystem != in->parent.filesystem ||
            in->directory > 1 || in->shared > 1) return EINVAL;
        if (restore)
            for (size_t k = 0; k < i; ++k)
                if (restore_collision(in, &b->items[k])) return EINVAL;
        sum = (sum ^ in->checksum) * 1099511628211UL;
    }
    if (sum != b->checksum) return EINVAL;
    intent_t *cursor = &step->intent;
    error = read_private(&step->log, cursor, sizeof(*cursor));
    if (error) return error;
    if (cursor->checksum != intent_checksum(cursor) || cursor->id[16] || !valid_id(cursor->id)) return EINVAL;
    /* Staging adds a private temporary name and the metadata version. */
    intent_t original;
    memcpy(&original, cursor, sizeof(original));
    if (!restore) {
        strcpy(original.id, id);
        original.metadata = (file_version_t){0};
        original.checksum = intent_checksum(&original);
    }
    for (*index = 0; *index < b->count; ++*index)
        if (!memcmp(&original, &b->items[*index], sizeof(original))) return 0;
    return EINVAL;
}

/* Keep the cursor until the next intent is durable. Unlike finish_move,
 * completing a document must not unlink the only progress record. */
static int commit_document(trash_move_t *m, bool published) {
    int from = -1, to = -1;
    int error = sync_directory(&m->trash.info);
    if (!error) error = pin_directory(&m->parent, &from);
    if (!error) error = pin_directory(&m->trash.files, &to);
    if (!error && !published) error = publish_trash(&m->src, &m->trash, &m->record, m->dst);
    if (to >= 0 && fsync(to) && !error) error = errno;
    if (from >= 0 && fsync(from) && !error) error = errno;
    if (to >= 0 && close(to) && !error) error = errno;
    if (from >= 0 && close(from) && !error) error = errno;
    return error;
}

/* A source replacement blocks publication, but need not strand our private
 * reservation. Only release an exactly matching sidecar with no payload. */
static int cancel_document(trash_move_t *m) {
    if (!m->intent.metadata.filesystem) return 0;
    int error = reopen_move(m);
    if (error) return error;
    bool record, stage;
    error = slot(m->record.path, &m->record.version, &record);
    if (!error) error = slot(m->stage.path, &m->stage.version, &stage);
    if (error) return error;
    if (record && stage) return EAGAIN;
    if (record || stage) {
        /* Guard the source directory, not the changed document. discard_info
         * independently checks the payload slot under the publication epoch. */
        error = discard_info(stage ? &m->stage : &m->record, m->dst, &m->parent, &m->trash);
        if (error) return error;
        ++m->trash.info.version.changes;
    }
    return sync_directory(&m->trash.info);
}

static int run_batch(journal_t *j, batch_t *b, trash_move_t *plan, trash_move_t *step,
                     size_t index, enum recovery_action action) {
    static const char *const labels[] = {"planned", "staged", "reserved", "moved", "restored", "removed"};
    int error = 0;
    if (action != LIST && fsync(j->fd)) return errno;
    for (size_t i = 0; i < b->count; ++i) {
        if (i < index || (action == LIST && i > index)) {
            if (action == LIST && batch_line(b->id, i, i < index ? "completed" : "pending", b->items[i].path))
                return EIO;
            continue;
        }
        if (i > index) {
            entry_t log = step->log;
            memset(step, 0, sizeof(*step));
            step->log = log;
            memcpy(&step->intent, &b->items[i], sizeof(step->intent));
            error = save_intent(j, step);
            if (error) return error;
        }
        /* A crash before stage_info saved its version can leave an unowned
         * .part. Never adopt or remove it, even if the contents match. */
        if (!step->intent.metadata.filesystem && action == RESUME) {
            unsigned long key;
            if (getentropy(&key, sizeof(key))) return errno;
            snprintf(step->intent.id, sizeof(step->intent.id), "%016lx", key);
        }
        strcpy(step->id, step->intent.id);
        enum move_state state = PLANNED;
        error = verify(&plan->log);
        if (!error) error = verify(&step->log);
        if (error) return error;
        error = inspect_move(step, &state);
        if (!error && action != ROLLBACK && state < MOVED &&
            !same(&step->parent.version, &step->intent.parent)) error = EAGAIN;
        if (action == LIST || error) {
            if (batch_line(b->id, i, error ? "conflict" : labels[state], step->intent.path)) return EIO;
            if (action == LIST) continue;
        }
        if (action == ROLLBACK && (error || state < MOVED)) {
            error = cancel_document(step);
            if (error) return error;
            break;
        }
        if (error) return error;
        if (state == PLANNED) error = stage_info(j, step);
        if (!error && state <= STAGED) error = expose_info(step);
        if (!error) error = commit_document(step, state >= MOVED);
        if (error) return error;
        if (action == ROLLBACK) break;
        if (verbose && batch_line(b->id, i, state >= RESTORED ? labels[state] : "moved", step->intent.path))
            return EIO;
    }
    if (action == LIST) return error;
    error = update_log(j, plan, NULL);
    return error ? error : update_log(j, step, NULL);
}

static int publish_batch(journal_t *j, batch_t *b, trash_move_t *plan, trash_move_t *step) {
    int error = batch_names(j, b->id, plan, step);
    if (error) return error;
    memcpy(&step->intent, &b->items[0], sizeof(step->intent));
    error = save_intent(j, step);
    if (!error) error = save_batch(j, plan, b);
    if (error && !plan->log.version.filesystem && step->log.version.filesystem)
        update_log(j, step, NULL);
    return error;
}

#include "rm_trash_restore_batch.h"

static int trash_batch(const char *file, bool preview) {
    batch_t *b = calloc(1, sizeof(*b) + BATCH_MAX * sizeof(intent_t));
    entry_t *parents = calloc(BATCH_MAX, sizeof(*parents));
    journal_t j = {.fd = -1};
    trash_move_t plan = {0}, step = {0};
    int error = b && parents ? read_batch(b, parents, file) : ENOMEM;
    if (!error) error = verify_batch(b, parents);
    if (!error && preview) {
        for (size_t i = 0; !error && i < b->count; ++i)
            error = batch_line("preview", i, "move to Trash", b->items[i].path);
    } else if (!error && b->count) {
        unsigned long key;
        if (getentropy(&key, sizeof(key))) error = errno;
        if (!error) {
            snprintf(b->id, sizeof(b->id), "%016lx", key);
            error = plan_batch(b, parents, &j);
        }
        if (!error) error = publish_batch(&j, b, &plan, &step);
        if (!error) {
            fprintf(stderr, "rm: Trash operation %s (%lu entries)\n", b->id, b->count);
            error = run_batch(&j, b, &plan, &step, 0, RESUME);
        }
        if (error && plan.log.version.filesystem)
            fprintf(stderr, "rm: --trash-resume %s or --trash-rollback %s\n", b->id, b->id);
    }
    if (j.fd >= 0 && close(j.fd) && !error) error = errno;
    free(parents);
    free(b);
    if (error) report("process Trash list", file, error);
    return error || fflush(stdout) || ferror(stdout);
}

static int recover_batch(journal_t *j, const char *id, enum recovery_action action) {
    trash_move_t plan = {0}, step = {0};
    batch_t *b = NULL;
    size_t index = 0;
    int error = load_batch(j, id, &plan, &step, &b, &index);
    if (error == ENOENT && !b && action != LIST) return recover_one(j, id, action);
    if (!error && b->items[0].format == 2)
        error = run_restore_batch(j, b, &plan, &step, index, action);
    else if (!error) error = run_batch(j, b, &plan, &step, index, action);
    free(b);
    return error ? report("resolve Trash batch", id, error) : 0;
}

static int recover_operations(enum recovery_action action, int count, char **ids) {
    int status = action == LIST ? recover_trash(LIST, 0, NULL) : 0;
    journal_t j = {.fd = -1};
    int error = open_journal(&j, NULL, false);
    if (error) {
        if (action != LIST || error != ENOENT) status = report("open Trash journal", j.dir.path, error);
    } else if (action != LIST) {
        for (int i = 0; i < count; ++i)
            if (recover_batch(&j, ids[i], action)) status = 1;
    } else {
        DIR *dir = fdopendir(j.fd);
        if (!dir) status = report("list Trash journal", j.dir.path, errno);
        else {
            for (;;) {
                errno = 0;
                struct dirent *d = readdir(dir);
                if (!d) {
                    if (errno == EINTR) continue;
                    if (errno) status = report("list Trash journal", j.dir.path, errno);
                    break;
                }
                const char *name = d->d_name;
                if (strlen(name) != 27 || strncmp(name, "batch-", 6) || strcmp(name + 22, ".plan")) continue;
                char id[17] = {0};
                memcpy(id, name + 6, 16);
                if (!valid_id(id) || recover_batch(&j, id, LIST)) status = 1;
            }
            if (closedir(dir)) status = 1;
            j.fd = -1;
        }
    }
    if (j.fd >= 0 && close(j.fd)) status = 1;
    return status || fflush(stdout) || ferror(stdout);
}

#endif
